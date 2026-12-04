/* The trace manager (Include/internal/pycore_trace.h): the table of
 * backedges, the thresholds and penalties, and the linking, unlinking and
 * reclamation of traces and of the trees of side traces that grow from
 * their exits (jit.md 6.11).  Recording and compilation are other units';
 * the manager sees a loop's trace as the header _PyTrace, and a tree's
 * traces as compiled traces, whose exits it arms and links. */

#include "Python.h"
#include "pycore_ceval.h"           // IR_COMPLETE_HEAD
#include "pycore_code.h"            // _PyCode_IsObserved()
#include "pycore_interp.h"          // PyInterpreterState
#include "pycore_initconfig.h"      // _PyStatus_ERR(), _Py_GetEnv()
#include "pycore_interpframe.h"     // _PyFrame_Exec()
#include "pycore_jit.h"             // _PyJIT_OFF
#include "pycore_pystate.h"         // _PyThreadState_GET()
#include "pycore_trace.h"           // _PyTraceManager
#include "pycore_trace_target.h"    // _PyTraceTarget_LinkExit()

#include <ctype.h>
#include <string.h>
#include <wchar.h>

/* PYTHON_TRACE and -X trace */

static int
trace_mode_named(const char *value)
{
    static const struct {
        const char *name;
        _PyTraceMode mode;
    } modes[] = {
        {"off", _PyTRACE_OFF},
        {"on", _PyTRACE_ON},
        {"always", _PyTRACE_ALWAYS},
        {"exits", _PyTRACE_EXITS},
        {"deopt", _PyTRACE_DEOPT},
    };
    for (size_t i = 0; i < Py_ARRAY_LENGTH(modes); i++) {
        if (strcmp(value, modes[i].name) == 0) {
            return modes[i].mode;
        }
    }
    return -1;
}

PyStatus
_PyTrace_ReadMode(const PyConfig *config, _PyTraceMode *mode)
{
    /* Tracing is on by default; the baseline's off mode turns it off */
    *mode = _PyTRACE_ON;
    const wchar_t *option = _Py_get_xoption(&config->xoptions, L"trace");
    if (option != NULL) {
        const wchar_t *sep = wcschr(option, L'=');
        char value[8] = "";
        if (sep != NULL && wcslen(sep + 1) < sizeof(value)) {
            for (size_t i = 0; sep[1 + i] != L'\0'; i++) {
                value[i] = sep[1 + i] < 128 ? (char)sep[1 + i] : '?';
            }
        }
        int named = trace_mode_named(value);
        if (named < 0) {
            return _PyStatus_ERR("-X trace: expected off, on, always, exits or deopt");
        }
        *mode = (_PyTraceMode)named;
        return _PyStatus_OK();
    }
    const char *env = _Py_GetEnv(config->use_environment, "PYTHON_TRACE");
    if (env != NULL) {
        int named = trace_mode_named(env);
        if (named < 0) {
            return _PyStatus_ERR("PYTHON_TRACE: expected off, on, always, exits or deopt");
        }
        *mode = (_PyTraceMode)named;
    }
    return _PyStatus_OK();
}

_PyTraceMode
_PyTrace_RequestedMode(void)
{
    static int mode = -1;
    if (mode < 0) {
        _PyTraceMode read;
        mode = _PyStatus_EXCEPTION(_PyTrace_ReadMode(&_PyInterpreterState_GET()->config,
                                                     &read))
               ? _PyTRACE_OFF : read;
    }
    return (_PyTraceMode)mode;
}

#ifdef _PY_JIT_SUPPORTED

#define NBUCKETS_INITIAL    16

static _PyTraceManager *
manager_of(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    assert(mgr != NULL);
    return mgr;
}

PyStatus
_PyTrace_InitInterpreter(PyInterpreterState *interp)
{
    _PyTraceMode mode;
    PyStatus status = _PyTrace_ReadMode(&interp->config, &mode);
    if (_PyStatus_EXCEPTION(status)) {
        return status;
    }
    if (interp->ceval.jit == _PyJIT_OFF) {
        mode = _PyTRACE_OFF;
    }
    _PyTraceManager *mgr = PyMem_RawCalloc(1, sizeof(*mgr));
    if (mgr == NULL) {
        return _PyStatus_NO_MEMORY();
    }
    mgr->mode = mode;
    mgr->t_loop = mode >= _PyTRACE_ALWAYS ? 1 : _PyTRACE_T_LOOP;
    mgr->t_side = mode >= _PyTRACE_ALWAYS ? 1 : _PyTRACE_T_SIDE;
    mgr->rng = 0x9E3779B9u;
    interp->ceval.trace = mgr;
    return _PyStatus_OK();
}

/* The counter slots */

typedef struct _PyTraceSlab {
    _PyJitCode page;
    struct _PyTraceSlab *next;
} _PyTraceSlab;

static void
slot_push(_PyTraceManager *mgr, _PyTraceSlot *slot)
{
    /* A free slot's 8 bytes hold the next free slot */
    static_assert(sizeof(_PyTraceSlot) >= sizeof(void *),
                  "_PyTraceSlot must hold a freelist pointer");
    memcpy((void *)slot, &mgr->free_slots, sizeof(void *));
    mgr->free_slots = slot;
}

_PyTraceSlot *
_PyTrace_SlotAlloc(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = manager_of(interp);
    if (mgr->free_slots == NULL) {
        _PyTraceSlab *slab = PyMem_RawMalloc(sizeof(*slab));
        if (slab == NULL) {
            return NULL;
        }
        _PyJitMemoryStats stats;
        _PyJitMemory_GetStats(&stats);
        if (_PyJitMemory_Alloc(stats.page_size, &slab->page) < 0) {
            PyMem_RawFree(slab);
            return NULL;
        }
        slab->next = mgr->slabs;
        mgr->slabs = slab;
        _PyTraceSlot *slots = (_PyTraceSlot *)slab->page.start;
        for (size_t i = slab->page.size / sizeof(_PyTraceSlot); i > 0; i--) {
            slot_push(mgr, &slots[i - 1]);
        }
    }
    _PyTraceSlot *slot = mgr->free_slots;
    memcpy(&mgr->free_slots, (const void *)slot, sizeof(void *));
    return slot;
}

void
_PyTrace_SlotFree(PyInterpreterState *interp, _PyTraceSlot *slot)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr != NULL) {
        slot_push(mgr, slot);
    }
}

/* The table */

static size_t
bucket_of(const _PyTraceManager *mgr, const _PyCodeExec *exec, uint32_t word)
{
    uint64_t h = ((uint64_t)(uintptr_t)exec >> 4) ^ ((uint64_t)word * 0x9E3779B1u);
    h ^= h >> 17;
    return (size_t)h & (size_t)(mgr->nbuckets - 1);
}

_PyTraceEntry *
_PyTrace_Lookup(PyInterpreterState *interp, _PyCodeExec *exec, uint32_t word)
{
    _PyTraceManager *mgr = manager_of(interp);
    if (mgr->nbuckets == 0) {
        return NULL;
    }
    for (_PyTraceEntry *e = mgr->buckets[bucket_of(mgr, exec, word)];
         e != NULL; e = e->next)
    {
        if (e->exec == exec && e->word == word) {
            return e;
        }
    }
    return NULL;
}

static int
grow(_PyTraceManager *mgr)
{
    Py_ssize_t n = mgr->nbuckets ? mgr->nbuckets * 2 : NBUCKETS_INITIAL;
    _PyTraceEntry **buckets = PyMem_RawCalloc((size_t)n, sizeof(*buckets));
    if (buckets == NULL) {
        return -1;
    }
    Py_ssize_t old_n = mgr->nbuckets;
    _PyTraceEntry **old = mgr->buckets;
    mgr->buckets = buckets;
    mgr->nbuckets = n;
    for (Py_ssize_t i = 0; i < old_n; i++) {
        _PyTraceEntry *e = old[i];
        while (e != NULL) {
            _PyTraceEntry *next = e->next;
            size_t b = bucket_of(mgr, e->exec, e->word);
            e->next = buckets[b];
            buckets[b] = e;
            e = next;
        }
    }
    PyMem_RawFree(old);
    return 0;
}

static _PyTraceEntry *
entry_for(_PyTraceManager *mgr, _PyCodeExec *exec, uint32_t word)
{
    if (mgr->nbuckets == 0 || mgr->nentries >= 2 * mgr->nbuckets) {
        if (grow(mgr) < 0) {
            return NULL;
        }
    }
    _PyTraceEntry *e = PyMem_RawCalloc(1, sizeof(*e));
    if (e == NULL) {
        return NULL;
    }
    e->exec = exec;
    e->word = word;
    e->state = _PyTRACE_COUNTING;
    e->threshold = mgr->t_loop;
    size_t b = bucket_of(mgr, exec, word);
    e->next = mgr->buckets[b];
    mgr->buckets[b] = e;
    mgr->nentries++;
    return e;
}

static void
remove_entry(_PyTraceManager *mgr, _PyTraceEntry *entry)
{
    _PyTraceEntry **link = &mgr->buckets[bucket_of(mgr, entry->exec, entry->word)];
    while (*link != entry) {
        link = &(*link)->next;
    }
    *link = entry->next;
    mgr->nentries--;
    PyMem_RawFree(entry);
}

/* Visit every entry; fn may remove the entry that it is given */
static void
for_each_entry(_PyTraceManager *mgr, void (*fn)(PyInterpreterState *, _PyTraceEntry *, void *),
               PyInterpreterState *interp, void *arg)
{
    for (Py_ssize_t i = 0; i < mgr->nbuckets; i++) {
        _PyTraceEntry *e = mgr->buckets[i];
        while (e != NULL) {
            _PyTraceEntry *next = e->next;
            fn(interp, e, arg);
            e = next;
        }
    }
}

/* Counters and the copy's jump */

static void
arm(_PyTraceEntry *entry, int32_t count)
{
    if (entry->site.slot != NULL) {
        entry->site.slot->count = count;
    }
}

static int32_t
armed_count(const _PyTraceEntry *entry)
{
    switch ((_PyTraceState)entry->state) {
        case _PyTRACE_COUNTING:
            return entry->threshold;
        case _PyTRACE_RECORDING:
        case _PyTRACE_COMPILED:
        case _PyTRACE_BLACKLISTED:
            return INT32_MAX;
    }
    Py_UNREACHABLE();
}

static void
write_jump(uint8_t *jump, int32_t rel)
{
    if (_PyJitMemory_Patch(jump, &rel, sizeof(rel)) < 0) {
        Py_FatalError("trace manager: a backedge copy cannot be patched");
    }
}

static void
link_trace(_PyTraceEntry *entry)
{
    assert(entry->trace != NULL && !entry->linked && entry->site.jump != NULL);
    uint8_t *jump = entry->site.jump;
    int64_t rel = (int64_t)((uintptr_t)entry->trace->entry - (uintptr_t)(jump + 4));
    /* Trace memory is in the JIT's reservation, as the copy is */
    if (rel != (int32_t)rel) {
        Py_FatalError("trace manager: a trace is out of reach of its backedge copy");
    }
    write_jump(jump, (int32_t)rel);
    entry->linked = 1;
}

static void
unlink_jump(_PyTraceEntry *entry)
{
    if (entry->linked) {
        write_jump(entry->site.jump, entry->plain_rel);
        entry->linked = 0;
    }
}

/* The policy */

/* The threshold after an abort: doubled, plus up to half of the old one at
 * random (a xorshift with a fixed seed: runs repeat) */
static int32_t
penalised(_PyTraceManager *mgr, int32_t threshold)
{
    uint32_t x = mgr->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    mgr->rng = x;
    int64_t t = 2 * (int64_t)threshold + (int64_t)(x % ((uint32_t)threshold / 2 + 1));
    return t > INT32_MAX / 2 ? INT32_MAX / 2 : (int32_t)t;
}

/* What an abort of each cause says about the loop in the default mode, in
 * one place.  Every abort counts toward _PyTRACE_MAX_ABORTS; a cause may
 * also be a streak (the aborts of that cause in a row, which any other cause
 * or a compile resets) or blacklist at the first.
 *
 * A call never aborts a recording: an exact call, a call of a callee that
 * the log's classification admits and a bound method of either are inlined,
 * and every other call is opaque (its callee runs unrecorded and the trace
 * calls it residually).  What remains repeats only when the loop's shape
 * does:
 * - generator: every attempt meets the generator frame again, and leaves
 *   the frames in the observing evaluator (nqueens: 22 aborts, 1.03 times
 *   the instructions of tracing off);
 * - return: the loop ends before its header is reached again (a loop of a
 *   few iterations), as it will on the next recording. */
typedef struct {
    uint8_t at_first;           // the first abort blacklists
    uint8_t streak;             // the aborts of this cause in a row that blacklist (0: none)
} abort_rule;

static const abort_rule abort_rules[_PyTrace_STATUS_COUNT] = {
    [_PyTrace_ABORT_GENERATOR] = {.at_first = 1},
    [_PyTrace_ABORT_RETURN] = {.streak = _PyTRACE_MAX_RETURN_ABORTS},
};

void
_PyTrace_Abort(PyInterpreterState *interp, _PyTraceEntry *entry,
               _PyTraceStatus cause, _PyCodeExec *residual)
{
    _PyTraceManager *mgr = manager_of(interp);
    assert(entry->trace == NULL);
    assert(cause > _PyTrace_CLOSED && cause < _PyTrace_STATUS_COUNT);
    mgr->aborts[cause]++;
    if (residual != NULL) {
        residual->trace_flags |= _PyTRACE_F_RESIDUAL;
    }
    int on = mgr->mode == _PyTRACE_ON;
    const abort_rule *rule = &abort_rules[cause];
    entry->aborts += on && rule->at_first ? _PyTRACE_MAX_ABORTS : 1;
    entry->return_aborts = rule->streak ? entry->return_aborts + 1 : 0;
    if (entry->aborts >= _PyTRACE_MAX_ABORTS ||
        (on && rule->streak && entry->return_aborts >= rule->streak)) {
        /* The jump is already the plain one: no trace was linked */
        entry->state = _PyTRACE_BLACKLISTED;
    }
    else {
        entry->threshold = penalised(mgr, entry->threshold);
        entry->state = _PyTRACE_COUNTING;
    }
    arm(entry, armed_count(entry));
}

/* Arm the exits of trace, a new node of a tree, for side recordings: none
 * from a raise, complete, or continuation exit, an end exit, or a trace at
 * the depth limit.  Exits inside inlined frames (info->nframes > 1) are
 * armed so polymorphic/branching callees grow side traces too. */
static void
arm_exits(_PyTraceManager *mgr, _PyCompiledTrace *trace)
{
    int32_t t_side = mgr->mode == _PyTRACE_OFF ? 0 : mgr->t_side;
    for (uint32_t e = 0; e < trace->nexits; e++) {
        _PyTraceExitInfo *info = &trace->exits[e];
        info->side_threshold = t_side;
        info->side_count = info->kind == _PyTRACE_SNAP_RAISE ||
                           info->kind == _PyTRACE_SNAP_COMPLETE ||
                           info->kind == _PyTRACE_SNAP_CONT || info->end ||
                           trace->base.depth >= _PyTRACE_MAX_SIDE_DEPTH ? 0 : t_side;
    }
}

int
_PyTrace_Install(PyInterpreterState *interp, _PyTraceEntry *entry, _PyTrace *trace)
{
    assert(entry->state == _PyTRACE_RECORDING && entry->trace == NULL);
    trace->tree = trace;
    trace->owner = entry;
    trace->sides = NULL;
    trace->nsides = 0;
    trace->depth = 0;
    entry->tree++;
    entry->return_aborts = 0;
    arm_exits(manager_of(interp), (_PyCompiledTrace *)trace);
    entry->trace = trace;
    entry->state = _PyTRACE_COMPILED;
    if (entry->site.jump != NULL) {
        link_trace(entry);
    }
    arm(entry, armed_count(entry));
    return 0;
}

/* The tree's traces leave it: no exit follows a link or starts a recording,
 * and the side traces wait for reclamation (the root is the caller's) */
static void
unlink_tree(_PyTraceManager *mgr, _PyTrace *root)
{
    _PyTrace *t = root;
    while (t != NULL) {
        _PyCompiledTrace *ct = (_PyCompiledTrace *)t;
        for (uint32_t e = 0; e < ct->nexits; e++) {
            _PyTraceTarget_UnlinkExit(ct, e);
            ct->exits[e].link = NULL;
            ct->exits[e].side_count = 0;
        }
        t->tree = NULL;
        t = t == root ? root->sides : t->next_side;
    }
    t = root->sides;
    while (t != NULL) {
        _PyTrace *next = t->next_side;
        t->older = mgr->dead;
        mgr->dead = t;
        t = next;
    }
    root->sides = NULL;
    root->nsides = 0;
    root->owner = NULL;
}

void
_PyTrace_Unlink(PyInterpreterState *interp, _PyTraceEntry *entry, _PyTraceUnlink cause)
{
    _PyTraceManager *mgr = manager_of(interp);
    (void)cause;
    if (entry->trace == NULL) {
        return;
    }
    unlink_jump(entry);
    unlink_tree(mgr, entry->trace);
    _PyTrace *trace = entry->trace;
    entry->trace = NULL;
    entry->state = _PyTRACE_COUNTING;
    trace->older = mgr->dead;
    mgr->dead = trace;
    arm(entry, armed_count(entry));
}

/* The warm-up of a retired loop's next recording: twice its last */
static int32_t
backed_off(int32_t threshold)
{
    return threshold > INT32_MAX / 4 ? INT32_MAX / 2 : 2 * threshold;
}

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
    uint32_t now = (uint32_t)root->iterations->count;
    uint32_t iterations = now - root->seen_iters;
    root->seen_iters = now;
    if (iterations >= _PyTRACE_THRASH_ITERS * _PyTRACE_THRASH_WINDOW) {
        return 0;
    }
    _PyTraceEntry *entry = root->base.owner;
    manager_of(interp)->aborts[_PyTrace_ABORT_THRASH]++;
    _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_EXITS);
    if (++entry->retired >= _PyTRACE_MAX_RETIREMENTS) {
        entry->state = _PyTRACE_BLACKLISTED;
    }
    else {
        entry->threshold = backed_off(entry->threshold);
    }
    arm(entry, armed_count(entry));
    return 1;
}

/* Traces are made only by recordings, and a recording starts here or at a
 * side exit's: draining the dead list at both bounds it by the recording
 * rate, as a compile bounds the dead units (Python/jit.c).  A thread that
 * never leaves its outermost activation never reaches the other point at
 * which the list drains (_PyJit_Reclaim()). */
static void
drain_dead(PyInterpreterState *interp)
{
    if (manager_of(interp)->dead != NULL) {
        _PyTrace_Reclaim(interp);
    }
}

/* Side traces */

int
_PyTrace_SideHot(PyThreadState *tstate, _PyInterpreterFrame *const *frames,
                 uint32_t nframes, _PyCompiledTrace *trace, uint32_t exit)
{
    _PyTraceManager *mgr = manager_of(tstate->interp);
    _PyTraceExitInfo *info = &trace->exits[exit];
    _PyTrace *root = trace->base.tree;
    if (root == NULL || mgr->mode == _PyTRACE_OFF || root->nsides >= _PyTRACE_MAX_SIDES ||
        nframes < 1 || nframes > _PyTrace_MAX_DEPTH + 1 ||
        _PyFrame_Exec(frames[0]) != root->owner->exec ||
        _PyInterpreterState_CallsHooked(tstate->interp)) {
        /* An unlinked tree, a full one, or a mismatched root frame: no side
         * trace from this exit */
        return 0;
    }
    /* Validate any pre-existing inlined frames and their waiting callers'
     * call sites before arming the recorder */
    _PyTraceSideFrame side_frames[_PyTrace_MAX_DEPTH];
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
    drain_dead(tstate->interp);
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
    _PyTraceManager *mgr = manager_of(interp);
    assert(cause > _PyTrace_CLOSED && cause < _PyTrace_STATUS_COUNT);
    mgr->aborts[cause]++;
    _PyTraceExitInfo *info = &parent->exits[exit];
    /* A generator ends the exit's recordings at the first, as a loop's */
    info->side_aborts = mgr->mode == _PyTRACE_ON && abort_rules[cause].at_first
                        ? _PyTRACE_MAX_ABORTS : info->side_aborts + 1;
    if (info->side_aborts >= _PyTRACE_MAX_ABORTS) {
        /* Blacklisted: the exit goes to the copy from now on */
        info->side_count = 0;
        return;
    }
    /* Doubled, without the loops' random part: side recordings leave the
     * loops' penalty sequence as it is */
    int32_t t = info->side_threshold;
    info->side_threshold = t > INT32_MAX / 4 ? INT32_MAX / 2 : 2 * t;
    info->side_count = info->side_threshold;
}

void
_PyTrace_SideInstall(PyInterpreterState *interp, _PyCompiledTrace *parent, uint32_t exit,
                     _PyCompiledTrace *side)
{
    _PyTraceManager *mgr = manager_of(interp);
    _PyTrace *root = parent->base.tree;
    assert(root != NULL && parent->exits[exit].link == NULL);
    side->base.tree = root;
    side->base.owner = NULL;
    side->base.depth = (uint8_t)(parent->base.depth + 1);
    side->base.next_side = root->sides;
    root->sides = &side->base;
    root->nsides++;
    arm_exits(mgr, side);
    for (uint32_t e = 0; e < side->nexits; e++) {
        if (side->exits[e].end) {
            side->exits[e].link = root->entry;
            _PyTraceTarget_LinkExit(mgr, side, e, root->entry);
        }
    }
    /* Last: the parent's exit enters the side trace from now on */
    parent->exits[exit].link = side->base.entry;
    _PyTraceTarget_LinkExit(mgr, parent, exit, side->base.entry);
    mgr->sides_installed++;
}

/* The evaluator's decision (_PyEval_JitTraceHot(), Python/ceval_evaluator.h) */
_PyTraceAction
_PyTrace_Hot(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *target,
             _PyTraceSlot *slot, _PyTrace **trace)
{
    PyInterpreterState *interp = tstate->interp;
    _PyTraceEntry *entry = _PyTrace_Lookup(interp, _PyFrame_Exec(frame), slot->word);
    if (entry == NULL || entry->site.slot != slot) {
        /* PYTHON_TRACE=off, or the copy of a superseded unit that a frame
         * runs to its end: it counts no more */
        slot->count = INT32_MAX;
        return _PyTRACE_RESUME;
    }
    switch ((_PyTraceState)entry->state) {
        case _PyTRACE_COUNTING:
            drain_dead(interp);
            /* A trace inlines the in-place calls that a PEP 523 hook
             * forbids */
            if (!_PyInterpreterState_CallsHooked(interp) &&
                _PyTrace_StartRecording(tstate, frame, target, slot->word) == 0) {
                entry->state = _PyTRACE_RECORDING;
                arm(entry, armed_count(entry));
                return _PyTRACE_RECORD;
            }
            _PyTrace_Abort(interp, entry, _PyTrace_ABORT_DECLINED, NULL);
            return _PyTRACE_RESUME;
        case _PyTRACE_COMPILED:
            /* The slot ran out while the trace is linked (it counts
             * entries from the copy: 2**31 of them) */
            arm(entry, armed_count(entry));
            *trace = entry->trace;
            return _PyTRACE_ENTER;
        case _PyTRACE_RECORDING:
        case _PyTRACE_BLACKLISTED:
            arm(entry, armed_count(entry));
            return _PyTRACE_RESUME;
    }
    Py_UNREACHABLE();
}

/* The baseline's events */

void
_PyTrace_UnitPublished(PyInterpreterState *interp, _PyCodeExec *exec,
                       const _PyTraceSite *sites, uint32_t nsites)
{
    _PyTraceManager *mgr = manager_of(interp);
    for (uint32_t i = 0; i < nsites; i++) {
        if (mgr->mode == _PyTRACE_OFF) {
            /* Slots stay armed at their largest count; no entry */
            sites[i].slot->count = INT32_MAX;
            continue;
        }
        _PyTraceEntry *entry = _PyTrace_Lookup(interp, exec, sites[i].slot->word);
        if (entry == NULL) {
            entry = entry_for(mgr, exec, sites[i].slot->word);
            if (entry == NULL) {
                /* No entry: the slot never reaches zero */
                sites[i].slot->count = INT32_MAX;
                continue;
            }
        }
        assert(!entry->linked);
        if (entry->state == _PyTRACE_BLACKLISTED &&
            entry->return_aborts >= _PyTRACE_MAX_RETURN_ABORTS && entry->aborts < _PyTRACE_MAX_ABORTS) {
            /* The code was re-specialised: its calls and returns may differ */
            entry->state = _PyTRACE_COUNTING;
            entry->return_aborts = 0;
            entry->aborts = 0;
        }
        entry->site = sites[i];
        memcpy(&entry->plain_rel, sites[i].jump, sizeof(entry->plain_rel));
        if (entry->trace != NULL) {
            link_trace(entry);
        }
        arm(entry, armed_count(entry));
    }
}

/* The unit that entry's copy belongs to is superseded: the copy is not
 * patched again, and the next unit binds the entry */
static void
supersede_entry(PyInterpreterState *interp, _PyTraceEntry *entry, void *exec)
{
    if (entry->exec == exec) {
        entry->site.slot = NULL;
        entry->site.jump = NULL;
        entry->linked = 0;
    }
}

void
_PyTrace_UnitSuperseded(PyInterpreterState *interp, _PyCodeExec *exec)
{
    if (interp->ceval.trace == NULL) {
        return;
    }
    for_each_entry(manager_of(interp), supersede_entry, interp, exec);
}

static void
check_bound(PyInterpreterState *interp, _PyTraceEntry *entry, void *exec)
{
    /* After the next unit bound its backedges: a trace whose backedge the
     * unit no longer has as a counted copy is withdrawn */
    if (entry->exec == exec && entry->trace != NULL && entry->site.jump == NULL) {
        _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_SUPERSEDED);
    }
}

void
_PyTrace_UnitBound(PyInterpreterState *interp, _PyCodeExec *exec)
{
    if (interp->ceval.trace == NULL) {
        return;
    }
    for_each_entry(manager_of(interp), check_bound, interp, exec);
}

static int
trace_has_words(const _PyTrace *trace, const _PyIRWord *words)
{
    for (Py_ssize_t i = 0; i < trace->nwords; i++) {
        if (trace->words[i] == words) {
            return 1;
        }
    }
    return 0;
}

static int
tree_has_words(const _PyTrace *root, const _PyIRWord *words)
{
    for (const _PyTrace *t = root; t != NULL;
         t = t == root ? root->sides : t->next_side) {
        if (trace_has_words(t, words)) {
            return 1;
        }
    }
    return 0;
}

static void
observe_entry(PyInterpreterState *interp, _PyTraceEntry *entry, void *exec_arg)
{
    _PyCodeExec *exec = exec_arg;
    if (entry->trace != NULL && tree_has_words(entry->trace, exec->words)) {
        _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_INLINED_OBSERVED);
    }
}

void
_PyTrace_CodeObserved(PyInterpreterState *interp, _PyCodeExec *exec)
{
    if (interp->ceval.trace == NULL) {
        return;
    }
    for_each_entry(manager_of(interp), observe_entry, interp, exec);
}

static void
death_entry(PyInterpreterState *interp, _PyTraceEntry *entry, void *exec)
{
    if (entry->exec == exec) {
        _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_ROOT_DEAD);
        remove_entry(manager_of(interp), entry);
    }
}

static void
hooked_entry(PyInterpreterState *interp, _PyTraceEntry *entry, void *arg)
{
    (void)arg;
    _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_HOOKED);
}

void
_PyTrace_UnlinkAll(PyInterpreterState *interp)
{
    if (interp->ceval.trace == NULL) {
        return;
    }
    for_each_entry(manager_of(interp), hooked_entry, interp, NULL);
}

void
_PyTrace_CodeDied(PyInterpreterState *interp, _PyCodeExec *exec)
{
    if (interp->ceval.trace == NULL) {
        return;
    }
    for_each_entry(manager_of(interp), death_entry, interp, exec);
}

/* Reclamation */

void
_PyTrace_Reclaim(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL) {
        return;
    }
    _PyTrace **link = &mgr->dead;
    while (*link != NULL) {
        _PyTrace *trace = *link;
        if (_PyJit_ThreadsMayRun(interp, trace->words, trace->nwords)) {
            link = &trace->older;
            continue;
        }
        *link = trace->older;
        trace->free(trace);
    }
}

void
_PyTrace_FiniInterpreter(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL) {
        return;
    }
    /* No thread runs code any more; a code that dies as a trace drops it
     * finds no manager */
    interp->ceval.trace = NULL;
    for (Py_ssize_t i = 0; i < mgr->nbuckets; i++) {
        _PyTraceEntry *e = mgr->buckets[i];
        while (e != NULL) {
            _PyTraceEntry *next = e->next;
            if (e->trace != NULL) {
                _PyTrace *side = e->trace->sides;
                while (side != NULL) {
                    _PyTrace *next = side->next_side;
                    side->free(side);
                    side = next;
                }
                e->trace->free(e->trace);
            }
            PyMem_RawFree(e);
            e = next;
        }
    }
    while (mgr->dead != NULL) {
        _PyTrace *trace = mgr->dead;
        mgr->dead = trace->older;
        trace->free(trace);
    }
    PyMem_RawFree(mgr->buckets);
    while (mgr->slabs != NULL) {
        _PyTraceSlab *slab = mgr->slabs;
        mgr->slabs = slab->next;
        _PyJitMemory_Free(&slab->page);
        PyMem_RawFree(slab);
    }
    PyMem_RawFree(mgr);
    interp->ceval.trace = NULL;
}

#else  // !_PY_JIT_SUPPORTED

PyStatus
_PyTrace_InitInterpreter(PyInterpreterState *interp)
{
    return _PyStatus_OK();
}

void
_PyTrace_FiniInterpreter(PyInterpreterState *interp)
{
}

void
_PyTrace_Reclaim(PyInterpreterState *interp)
{
}

#endif
