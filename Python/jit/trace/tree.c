/*
 * Trace-tree code-byte accounting (_PyTrace_OwnCodeBytes,
 * _PyTrace_AccountExitCode, _PyTrace_TreeCompletedIterations), pre-existing
 * frame validation, side-trace recording setup (_PyTrace_SideHot), parent
 * resolution (_PyTrace_SideParent), and exit linking (_PyTrace_SideInstall).
 *
 * Side traces link only to validated parent exits within global and per-tree
 * code-byte budgets enforced by policy.c. Admission, heat, abort, and thrash
 * policy live in policy.c.
 */

#include "Python.h"
#include "pycore_ceval.h"           // IR_COMPLETE_HEAD
#include "pycore_code.h"            // _PyCode_IsObserved(), _PyCode_GetExec()
#include "pycore_interpframe.h"     // _PyFrame_Exec(), _PyFrame_GetCode()
#include "pycore_jit.h"             // _PyJitUnit_CanRejoin()
#define PYJIT_ALLOW_TRACE_MANAGER_IMPL 1
#include "manager_impl.h"
#include "jit_target.h"    // _PyTraceTarget_LinkExit()

#ifdef _PY_JIT_SUPPORTED

size_t
_PyTrace_OwnCodeBytes(const _PyCompiledTrace *ct)
{
    size_t bytes = ct->code.size + ct->cold_code.size;
    for (uint32_t e = 0; e < ct->nexits; e++) {
        bytes += ct->exits[e].fast_link.size;
    }
    return bytes;
}

void
_PyTrace_AccountExitCode(_PyTraceManager *mgr, _PyCompiledTrace *trace, size_t added)
{
    if (added == 0 || mgr == NULL || trace->base.tree == NULL) {
        return;
    }
    trace->base.tree->tree_code_bytes += added;
    _PyTrace_NoteCodeBytes(mgr, added);
}

/* Completed compiled iterations of a tree: steady-state passes of the root's
 * trace.Loop plus completed side-trace iterations (trace.Link end exits).
 * Peeled-prefix exits that bail out before trace.Loop credit zero iterations. */
uint64_t
_PyTrace_TreeCompletedIterations(const _PyTrace *root)
{
    const _PyCompiledTrace *ct_root = (const _PyCompiledTrace *)root;
    uint64_t total = ct_root->iterations != NULL
                     ? (uint32_t)ct_root->iterations->count : 0;
    for (const _PyTrace *s = root->sides; s != NULL; s = s->next_side) {
        const _PyCompiledTrace *cs = (const _PyCompiledTrace *)s;
        for (uint32_t e = 0; e < cs->nexits; e++) {
            if (cs->exits[e].end && cs->exits[e].link != NULL) {
                total += cs->exits[e].count;
            }
        }
    }
    return total;
}

uint64_t
_PyTrace_TreeLinkedExits(const _PyTrace *root)
{
    uint64_t total = 0;
    for (const _PyTrace *t = root; t != NULL;
         t = t == root ? root->sides : t->next_side) {
        const _PyCompiledTrace *ct = (const _PyCompiledTrace *)t;
        for (uint32_t e = 0; e < ct->nexits; e++) {
            if (ct->exits[e].link != NULL) {
                total += ct->exits[e].count;
            }
        }
    }
    return total;
}

/* Count linked non-end exits (guard exits entering a side trace, excluding
 * side-trace loop-back completion jumps) so retirement can measure true
 * per-iteration exit rate across both unlinked and linked side transitions. */
uint64_t
_PyTrace_TreeLinkedSideEntries(const _PyTrace *root)
{
    uint64_t total = 0;
    for (const _PyTrace *t = root; t != NULL;
         t = t == root ? root->sides : t->next_side) {
        const _PyCompiledTrace *ct = (const _PyCompiledTrace *)t;
        for (uint32_t e = 0; e < ct->nexits; e++) {
            if (ct->exits[e].link != NULL && !ct->exits[e].end) {
                total += ct->exits[e].count;
            }
        }
    }
    return total;
}

/* Side traces */

/* Validate any pre-existing inlined frames and their waiting callers'
 * call sites before arming the recorder. */
static int
validate_side_frames(_PyInterpreterFrame *const *frames, uint32_t nframes,
                     const _PyTraceExitInfo *info,
                     _PyTraceSideFrame *side_frames)
{
    for (uint32_t i = 0; i < nframes; i++) {
        if (frames[i]->owner == FRAME_OWNED_BY_INTERPRETER ||
            frames[i]->owner == FRAME_OWNED_BY_GENERATOR ||
            _PyCode_IsObserved(_PyFrame_GetCode(frames[i]))) {
            return 0;
        }
        if (i == 0) {
            continue;
        }
        _PyInterpreterFrame *caller = frames[i - 1];
        _PyCodeExec *caller_exec = _PyFrame_Exec(caller);
        ptrdiff_t call_off = caller->instr_ptr - caller->ir_words;
        if (call_off < 0 || (uint32_t)call_off >= caller_exec->nwords ||
            !_PyJitIR_IsCallWord(caller_exec->code, (uint32_t)call_off)) {
            return 0;
        }
        uint16_t complete = 0;
        uint32_t ret_word = 0;
        if (caller->return_pc == IR_COMPLETE_HEAD) {
            if (info->frames[i].complete == 0) {
                return 0;
            }
            complete = info->frames[i].complete;
        }
        else {
            if (info->frames[i].complete != 0) {
                return 0;
            }
            ptrdiff_t ret_off = caller->return_pc - caller->ir_words;
            if (ret_off < 0 || (uint32_t)ret_off >= caller_exec->nwords) {
                return 0;
            }
            ret_word = (uint32_t)ret_off;
        }
        if (caller->return_slot >= _PyFrame_NumSlotsForCodeObject(caller_exec->code)) {
            return 0;
        }
        side_frames[i - 1] = (_PyTraceSideFrame){
            .code = 0,
            .complete = complete,
            .return_slot = (uint16_t)caller->return_slot,
            .call_word = (uint32_t)call_off,
            .ret_word = ret_word,
        };
    }
    return 1;
}

static void
copy_exit_entry_facts(_PyTraceLog *log, const _PyTraceExitInfo *info)
{
    log->nkinds = 0;
    for (uint32_t h = 0; h < info->nhomes && log->nkinds < _PyTrace_MAX_KINDS; h++) {
        if (info->homes[h].slot != _PyTRACE_SLOT_FUNC &&
            info->homes[h].kind != _PyJIT_KIND_ANY) {
            log->kinds[log->nkinds].slot = info->homes[h].slot;
            log->kinds[log->nkinds].frame = info->homes[h].frame;
            log->kinds[log->nkinds].kind = info->homes[h].kind;
            log->nkinds++;
        }
    }
}

static inline void
rearm_side_exit(_PyTraceExitInfo *info)
{
    info->side_state = _PyTRACE_SIDE_COUNTING;
    info->side_count = info->side_threshold;
}

int
_PyTrace_SideHot(PyThreadState *tstate, _PyInterpreterFrame *const *frames,
                 uint32_t nframes, _PyCompiledTrace *trace, uint32_t exit)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(tstate->interp);
    _PyTraceExitInfo *info = &trace->exits[exit];
    if (!_PyTracePolicy_CanAdmitSideExit(mgr, trace, exit)) {
        return 0;
    }
    _PyTrace *root = trace->base.tree;
    if (nframes < 1 || nframes > _PyTrace_MAX_DEPTH + 1 ||
        _PyFrame_Exec(frames[0]) != root->owner->exec) {
        /* Structural mismatch: this exit can never record a side trace. */
        info->side_state = _PyTRACE_SIDE_INELIGIBLE;
        info->side_count = 0;
        return 0;
    }
    _PyTraceSideFrame side_frames[_PyTrace_MAX_DEPTH];
    if (_PyInterpreterState_CallsHooked(tstate->interp) ||
        !validate_side_frames(frames, nframes, info, side_frames)) {
        /* Transient condition (PEP 523 hook, observed callee, generator frame):
         * re-arm instead of leaving side_count stranded at 0. */
        rearm_side_exit(info);
        return 0;
    }
    _PyTrace_DrainDead(tstate->interp);
    if (!_PyTracePolicy_CheckSideGlobalBudget(tstate->interp, mgr, root, info)) {
        return 0;
    }
    _PyTraceEntry *entry = root->owner;
    _PyInstr *header = frames[0]->ir_words + ((_PyCompiledTrace *)root)->anchor;
    _PyTraceLog *log = _PyTrace_StartSide(tstate, frames, nframes, header, entry->word);
    if (log == NULL) {
        /* The thread records already (an activation nested in the
         * recording one), or a code is observed */
        rearm_side_exit(info);
        return 0;
    }
    info->side_state = _PyTRACE_SIDE_RECORDING;
    info->side_count = 0;
    log->side = 1;
    log->side_exit = exit;
    log->side_tree = entry->tree;
    log->side_parent = trace;
    for (uint32_t i = 1; i < nframes; i++) {
        /* _PyTrace_StartSide populated side_frames[i - 1].code */
        uint8_t code_idx = log->side_frames[i - 1].code;
        log->side_frames[i - 1] = side_frames[i - 1];
        log->side_frames[i - 1].code = code_idx;
    }
    copy_exit_entry_facts(log, info);
    return 1;
}

_PyCompiledTrace *
_PyTrace_SideParent(PyInterpreterState *interp, const _PyTraceLog *log)
{
    assert(log->side);
    if (interp->ceval.trace == NULL) {
        return NULL;
    }
    _PyCodeExec *exec = _PyCode_GetExec(log->codes[0].code);
    if (exec == NULL) {
        return NULL;
    }
    _PyTraceEntry *entry = _PyTrace_Lookup(interp, exec, log->backedge);
    /* The same installation of the root: its tree is the one the recording
     * started in, and every trace of it is alive */
    if (entry == NULL || entry->trace == NULL || entry->tree != log->side_tree) {
        return NULL;
    }
    _PyCompiledTrace *parent = log->side_parent;
    assert(parent->base.tree == entry->trace);
    if (parent->exits[log->side_exit].link != NULL) {
        return NULL;
    }
    return parent;
}

void
_PyTrace_SideAbort(PyInterpreterState *interp, _PyCompiledTrace *parent, uint32_t exit,
                   _PyTraceStatus cause)
{
    _PyTracePolicy_OnSideAbort(_PyTrace_ManagerOf(interp),
                               &parent->exits[exit], cause);
}

void
_PyTrace_SideInstall(PyInterpreterState *interp, _PyCompiledTrace *parent, uint32_t exit,
                     _PyCompiledTrace *side)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    _PyTrace *root = parent->base.tree;
    assert(root != NULL && parent->exits[exit].link == NULL);
    size_t side_bytes = _PyTrace_OwnCodeBytes(side);
    if (!_PyTracePolicy_CanInstallSide(mgr, root, side_bytes)) {
        /* Per-tree side cap or per-tree byte budget would be exceeded: drop
         * the unlinked side trace immediately and mark the exit ineligible. */
        parent->exits[exit].side_state = _PyTRACE_SIDE_INELIGIBLE;
        parent->exits[exit].side_count = 0;
        side->base.free(&side->base);
        return;
    }
    side->base.tree = root;
    side->base.owner = NULL;
    side->base.depth = (uint8_t)(parent->base.depth + 1);
    side->base.from_peeled =
        (parent->exits[exit].peel_incomplete || parent->base.from_peeled) ? 1 : 0;
    if (parent->base.depth > 0) {
        for (int w = 0; w < _PyJIT_FIELD_WORDS; w++) {
            side->base.writes_mask[w] |= parent->base.writes_mask[w];
        }
        side->base.slot_writes |= parent->base.slot_writes;
    }
    side->base.next_side = root->sides;
    root->sides = &side->base;
    root->nsides++;
    if (side->base.nwords > 1 && !root->has_inlined) {
        root->has_inlined = 1;
        mgr->inlined_trees++;
    }
    root->evict_epoch = ++mgr->evict_epoch;
    _PyTracePolicy_ArmExits(mgr, side);
    int can_reenter_loop = (root->loop_reentry != NULL &&
                            !side->base.from_peeled &&
                            (root->peel_slot_reads & side->base.slot_writes) == 0);
    if (can_reenter_loop) {
        for (int w = 0; w < _PyJIT_FIELD_WORDS; w++) {
            if ((root->peel_deps[w] & side->base.writes_mask[w]) != 0) {
                can_reenter_loop = 0;
                break;
            }
        }
    }
    const void *reentry_target = can_reenter_loop ? root->loop_reentry : root->entry;
    size_t parent_fl_before = parent->exits[exit].fast_link.size;
    uint32_t root_anchor = ((_PyCompiledTrace *)root)->anchor;
    _PyCodeExec *root_exec = root->owner != NULL ? root->owner->exec : NULL;
    for (uint32_t e = 0; e < side->nexits; e++) {
        if (!side->exits[e].end) {
            continue;
        }
        if (side->exits[e].word == root_anchor) {
            side->exits[e].link = reentry_target;
            side->exits[e].side_state = _PyTRACE_SIDE_LINKED;
            side->exits[e].side_count = 0;
            _PyTraceTarget_LinkExit(mgr, side, e, reentry_target);
        }
        else {
            /* Side trace closed at an enclosing or sibling loop header: link
             * its end exit directly to that header's Method-JIT entry. */
            side->exits[e].side_state = _PyTRACE_SIDE_INELIGIBLE;
            side->exits[e].side_count = 0;
            uint32_t tw = side->exits[e].word;
            if (!side->kernel && side->stress_state == NULL &&
                side->exits[e].nframes == 1 && side->exits[e].nreleases == 0 &&
                root_exec != NULL && root_exec->jit_entries != NULL &&
                root_exec->jit_unit != NULL &&
                _PyJitUnit_CanRejoin(root_exec->jit_unit, tw) &&
                root_exec->jit_entries[tw] != NULL)
            {
                _PyTraceTarget_LinkMethodExit(mgr, side, e, root_exec,
                                              root_exec->jit_entries[tw]);
                if (side->exits[e].fast_link.size > 0) {
                    root->method_links++;
                }
            }
        }
    }
    /* Last: the parent's exit enters the side trace from now on */
    parent->exits[exit].link = side->base.entry;
    parent->exits[exit].side_state = _PyTRACE_SIDE_LINKED;
    parent->exits[exit].side_count = 0;
    _PyTraceTarget_LinkExit(mgr, parent, exit, side->base.entry);
    size_t added = _PyTrace_OwnCodeBytes(side) +
                   (parent->exits[exit].fast_link.size - parent_fl_before);
    root->tree_code_bytes += added;
    _PyTrace_NoteCodeBytes(mgr, added);
    mgr->sides_compiled++;
    mgr->sides_installed++;
    _PyTracePolicy_OnSideInstalled(mgr, root, parent, exit, side);
    _PyTracePolicy_OnPostInstallBudget(interp, mgr, root);
}

#endif  /* _PY_JIT_SUPPORTED */
