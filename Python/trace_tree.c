/* Trace trees and side-trace policy (Include/internal/pycore_trace.h):
 * exit arming, thrash and heat gating, per-tree and global code-byte budget
 * enforcement, cold-tree eviction, and side-trace recording/installation
 * (jit.md 6.11). */

#include "Python.h"
#include "trace_manager_internal.h"
#include "pycore_ceval.h"           // IR_COMPLETE_HEAD
#include "pycore_code.h"            // _PyCode_IsObserved(), _PyCode_GetExec()
#include "pycore_interpframe.h"     // _PyFrame_Exec(), _PyFrame_GetCode()
#include "pycore_trace_target.h"    // _PyTraceTarget_LinkExit()

#ifdef _PY_JIT_SUPPORTED

static inline uint16_t
max_sides_of(const _PyTraceManager *mgr)
{
    return mgr->mode == _PyTRACE_ON ? _PyTRACE_MAX_SIDES : _PyTRACE_TEST_MAX_SIDES;
}

static inline uint8_t
max_side_depth_of(const _PyTraceManager *mgr)
{
    return mgr->mode == _PyTRACE_ON ? _PyTRACE_MAX_SIDE_DEPTH : _PyTRACE_TEST_MAX_SIDE_DEPTH;
}

size_t
_PyTrace_OwnCodeBytes(const _PyCompiledTrace *ct)
{
    size_t bytes = ct->code.size;
    for (uint32_t e = 0; e < ct->nexits; e++) {
        bytes += ct->exits[e].fast_link.size;
    }
    return bytes;
}

/* Arm the exits of trace, a new node of a tree, for side recordings: none
 * from a raise, complete, or continuation exit, an end exit, a trace at
 * the depth limit, or (in default mode) a peeled-prefix loop-header exit
 * (which fires before even one steady-state iteration).  Other peeled-prefix
 * duplicates of steady-state body guards use a 2x higher threshold in default
 * mode so cold/warm peeled copies do not duplicate steady-state side trees,
 * while dominant peeled paths (e.g. polymorphic consecutive-item dispatch)
 * can still link. */
void
_PyTrace_ArmExits(_PyTraceManager *mgr, _PyCompiledTrace *trace)
{
    int32_t t_side = mgr->mode == _PyTRACE_OFF ? 0 : mgr->t_side;
    int default_t_side = (mgr->mode == _PyTRACE_ON && t_side == _PyTRACE_T_SIDE);
    if (default_t_side && trace->base.depth > 0) {
        int mult = 1 + (trace->base.depth > 4 ? 4 : trace->base.depth);
        t_side = t_side <= (INT32_MAX / mult) ? (t_side * mult) : INT32_MAX;
    }
    uint8_t max_depth = max_side_depth_of(mgr);
    for (uint32_t e = 0; e < trace->nexits; e++) {
        _PyTraceExitInfo *info = &trace->exits[e];
        int32_t thresh = t_side;
        if (default_t_side && info->peeled_dup) {
            thresh = thresh <= (INT32_MAX / 2) ? thresh * 2 : INT32_MAX;
        }
        info->side_threshold = thresh;
        int skip = info->kind == _PyTRACE_SNAP_RAISE ||
                   info->kind == _PyTRACE_SNAP_COMPLETE ||
                   info->kind == _PyTRACE_SNAP_CONT ||
                   info->end ||
                   trace->base.depth >= max_depth ||
                   (mgr->mode == _PyTRACE_ON && info->peeled_dup &&
                    info->word == trace->anchor);
        info->side_count = skip ? 0 : thresh;
    }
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
            if (cs->exits[e].end) {
                total += cs->exits[e].count;
            }
        }
    }
    return total;
}

static uint64_t
tree_linked_exits(const _PyTrace *root)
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

/* Thrash rule */

int
_PyTrace_TreeExit(PyInterpreterState *interp, _PyCompiledTrace *root)
{
    if (++root->window_exits < _PyTRACE_THRASH_WINDOW) {
        return 0;
    }
    root->window_exits = 0;
    if (root->iterations == NULL) {
        return 0;
    }
    uint64_t now = _PyTrace_TreeCompletedIterations(&root->base);
    uint64_t iterations = now - root->seen_iters;
    root->seen_iters = now;
    if (iterations >= _PyTRACE_THRASH_ITERS * _PyTRACE_THRASH_WINDOW) {
        return 0;
    }
    _PyTraceEntry *entry = root->base.owner;
    _PyTrace_ManagerOf(interp)->aborts[_PyTrace_ABORT_THRASH]++;
    _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_EXITS);
    if (++entry->retired >= _PyTRACE_MAX_RETIREMENTS) {
        entry->state = _PyTRACE_BLACKLISTED;
    }
    else {
        entry->threshold = _PyTrace_BackedOff(entry->threshold);
    }
    _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
    return 1;
}

/* Cold-tree eviction under the global code-byte budget */

#define _PyTRACE_MAX_EVICT_PER_CALL 2

/* Evict the coldest active root tree (excluding exclude_root) to make room
 * under mgr->code_budget.  Scores each tree by recent activity per KiB of
 * code (favoring cold, large, low-iteration-per-byte trees while avoiding
 * trees compiled/active in the immediate burst unless no colder tree exists).
 * Evicted entries are re-armed with a backed-off threshold (not blacklisted)
 * so they can recompile if they become hot again. */
static int
evict_coldest_tree(PyInterpreterState *interp, _PyTraceManager *mgr,
                   const _PyTrace *exclude_root, uint64_t now_epoch)
{
    _PyTrace *best = NULL;
    int best_burst = 1;
    uint64_t best_rate = UINT64_MAX;
    size_t best_bytes = 0;
    uint64_t best_epoch = UINT64_MAX;

    _PyListNode *node;
    _Py_LIST_FOR_EACH(node, &mgr->active_roots) {
        _PyTrace *t = _Py_LIST_ENTRY(node, _PyTrace, active_node);
        if (t == exclude_root || t->owner == NULL) {
            continue;
        }
        uint64_t now_iters = _PyTrace_TreeCompletedIterations(t);
        uint64_t now_exits = tree_linked_exits(t);
        uint64_t d_iters = now_iters >= t->last_iters ? now_iters - t->last_iters : 0;
        uint64_t d_exits = now_exits >= t->last_exits ? now_exits - t->last_exits : 0;
        uint64_t delta = d_iters + d_exits;

        size_t bytes = t->tree_code_bytes > 0 ? t->tree_code_bytes : 1;
        uint64_t rate = delta <= (UINT64_MAX / 1024u)
                        ? (delta * 1024u) / bytes
                        : delta / (bytes / 1024u + 1u);
        uint64_t epoch = t->evict_epoch;
        int in_burst = (now_epoch - epoch) <= 1;

        int better = 0;
        if (best == NULL) {
            better = 1;
        }
        else if (in_burst != best_burst) {
            better = !in_burst;
        }
        else if (rate != best_rate) {
            better = rate < best_rate;
        }
        else if (bytes != best_bytes) {
            better = bytes > best_bytes;
        }
        else {
            better = epoch < best_epoch;
        }
        if (better) {
            best = t;
            best_burst = in_burst;
            best_rate = rate;
            best_bytes = bytes;
            best_epoch = epoch;
        }
    }
    if (best == NULL) {
        return 0;
    }
    _PyTraceEntry *entry = best->owner;
    _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_EVICT);
    entry->threshold = _PyTrace_BackedOff(entry->threshold);
    _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
    mgr->trees_evicted++;
    _PyTrace_DrainDead(interp);
    return 1;
}

int
_PyTrace_EvictForBudget(PyInterpreterState *interp, _PyTraceManager *mgr,
                        const _PyTrace *exclude_root, int allow_equal)
{
    if (mgr->code_budget == 0) {
        return 0;
    }
    uint64_t now_epoch = ++mgr->evict_epoch;
    int evicted = 0;
    for (int attempt = 0;
         attempt < _PyTRACE_MAX_EVICT_PER_CALL &&
         (allow_equal ? _PyTrace_CodeBudgetOver(mgr)
                      : _PyTrace_CodeBudgetExceeded(mgr));
         attempt++)
    {
        if (!evict_coldest_tree(interp, mgr, exclude_root, now_epoch)) {
            break;
        }
        evicted++;
    }
    if (evicted > 0) {
        _PyListNode *node;
        _Py_LIST_FOR_EACH(node, &mgr->active_roots) {
            _PyTrace *t = _Py_LIST_ENTRY(node, _PyTrace, active_node);
            uint64_t now_iters = _PyTrace_TreeCompletedIterations(t);
            uint64_t now_exits = tree_linked_exits(t);
            uint64_t d_iters = now_iters >= t->last_iters ? now_iters - t->last_iters : 0;
            uint64_t d_exits = now_exits >= t->last_exits ? now_exits - t->last_exits : 0;
            t->last_iters = now_iters;
            t->last_exits = now_exits;
            if (d_iters + d_exits > 0) {
                t->evict_epoch = now_epoch;
            }
        }
    }
    return allow_equal ? !_PyTrace_CodeBudgetOver(mgr)
                       : !_PyTrace_CodeBudgetExceeded(mgr);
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
            !_PyTrace_IsCallWord(caller_exec->code, (uint32_t)call_off)) {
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
            info->homes[h].kind != _PyTRACE_KIND_ANY) {
            log->kinds[log->nkinds].slot = info->homes[h].slot;
            log->kinds[log->nkinds].frame = info->homes[h].frame;
            log->kinds[log->nkinds].kind = info->homes[h].kind;
            log->nkinds++;
        }
    }
}

int
_PyTrace_SideHot(PyThreadState *tstate, _PyInterpreterFrame *const *frames,
                 uint32_t nframes, _PyCompiledTrace *trace, uint32_t exit)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(tstate->interp);
    _PyTraceExitInfo *info = &trace->exits[exit];
    _PyTrace *root = trace->base.tree;
    if (root == NULL || mgr->mode == _PyTRACE_OFF || root->nsides >= max_sides_of(mgr) ||
        (mgr->mode == _PyTRACE_ON && root->tree_code_bytes >= _PyTRACE_TREE_CODE_BUDGET) ||
        (_PyTrace_CodeBudgetExceeded(mgr) && mgr->code_budget == 0) ||
        nframes < 1 || nframes > _PyTrace_MAX_DEPTH + 1 ||
        _PyFrame_Exec(frames[0]) != root->owner->exec ||
        _PyInterpreterState_CallsHooked(tstate->interp)) {
        /* An unlinked tree, a full/over-budget one, or a mismatched root frame:
         * no side trace from this exit */
        return 0;
    }
    /* In default mode (unless a test overrode t_side via trace_configure),
     * gate side recordings on exit heat: require at least a 0.25% exit rate
     * (2% for peeled-prefix duplicates) relative to the tree's completed
     * iterations and progressively more hits as the tree grows. */
    if (mgr->mode == _PyTRACE_ON && mgr->t_side == _PyTRACE_T_SIDE) {
        uint64_t iters = _PyTrace_TreeCompletedIterations(root);
        uint64_t need = (uint64_t)info->side_threshold * (1u + (uint64_t)(root->nsides / 4));
        uint64_t ratio_mul = info->peeled_dup ? 50u : 400u;
        if (info->count < need || (iters > 0 && info->count * ratio_mul < iters)) {
            info->side_count = info->side_threshold;
            return 0;
        }
    }
    _PyTraceSideFrame side_frames[_PyTrace_MAX_DEPTH];
    if (!validate_side_frames(frames, nframes, info, side_frames)) {
        return 0;
    }
    _PyTrace_DrainDead(tstate->interp);
    if (_PyTrace_CodeBudgetExceeded(mgr) &&
        !_PyTrace_EvictForBudget(tstate->interp, mgr, root, 0)) {
        info->side_threshold = _PyTrace_BackedOff(info->side_threshold);
        info->side_count = info->side_threshold;
        return 0;
    }
    _PyTraceEntry *entry = root->owner;
    _PyInstr *header = frames[0]->ir_words + ((_PyCompiledTrace *)root)->anchor;
    _PyTraceLog *log = _PyTrace_StartSide(tstate, frames, nframes, header, entry->word);
    if (log == NULL) {
        /* The thread records already (an activation nested in the
         * recording one), or a code is observed */
        info->side_count = info->side_threshold;
        return 0;
    }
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
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    assert(cause > _PyTrace_CLOSED && cause < _PyTrace_STATUS_COUNT);
    mgr->aborts[cause]++;
    _PyTraceExitInfo *info = &parent->exits[exit];
    /* A generator ends the exit's recordings at the first, as a loop's */
    info->side_aborts = mgr->mode == _PyTRACE_ON && _PyTrace_AbortRules[cause].at_first
                        ? _PyTRACE_MAX_ABORTS : info->side_aborts + 1;
    if (info->side_aborts >= _PyTRACE_MAX_ABORTS) {
        /* Blacklisted: the exit goes to the copy from now on */
        info->side_count = 0;
        return;
    }
    /* Doubled, without the loops' random part: side recordings leave the
     * loops' penalty sequence as it is */
    info->side_threshold = _PyTrace_BackedOff(info->side_threshold);
    info->side_count = info->side_threshold;
}

void
_PyTrace_SideInstall(PyInterpreterState *interp, _PyCompiledTrace *parent, uint32_t exit,
                     _PyCompiledTrace *side)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    _PyTrace *root = parent->base.tree;
    assert(root != NULL && parent->exits[exit].link == NULL);
    side->base.tree = root;
    side->base.owner = NULL;
    side->base.depth = (uint8_t)(parent->base.depth + 1);
    side->base.next_side = root->sides;
    root->sides = &side->base;
    root->nsides++;
    if (side->base.nwords > 1 && !root->has_inlined) {
        root->has_inlined = 1;
        mgr->inlined_trees++;
    }
    root->evict_epoch = ++mgr->evict_epoch;
    _PyTrace_ArmExits(mgr, side);
    size_t parent_fl_before = parent->exits[exit].fast_link.size;
    for (uint32_t e = 0; e < side->nexits; e++) {
        if (side->exits[e].end) {
            side->exits[e].link = root->entry;
            _PyTraceTarget_LinkExit(mgr, side, e, root->entry);
        }
    }
    /* Last: the parent's exit enters the side trace from now on */
    parent->exits[exit].link = side->base.entry;
    _PyTraceTarget_LinkExit(mgr, parent, exit, side->base.entry);
    size_t added = _PyTrace_OwnCodeBytes(side) +
                   (parent->exits[exit].fast_link.size - parent_fl_before);
    root->tree_code_bytes += added;
    _PyTrace_NoteCodeBytes(mgr, added);
    mgr->sides_compiled++;
    mgr->sides_installed++;
    /* Installing a side trace changes the tree's exit profile; reset the
     * thrash window so warmup exits spent growing a polymorphic tree do not
     * retire it before its hot arms finish linking. */
    _PyCompiledTrace *ct_root = (_PyCompiledTrace *)root;
    ct_root->window_exits = 0;
    ct_root->seen_iters = _PyTrace_TreeCompletedIterations(root);
    if (_PyTrace_CodeBudgetOver(mgr)) {
        _PyTrace_EvictForBudget(interp, mgr, root, 1);
    }
}

#endif  /* _PY_JIT_SUPPORTED */
