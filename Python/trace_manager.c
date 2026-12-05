/* The trace manager (Include/internal/pycore_trace.h): interpreter lifecycle,
 * backedge counter slab pool, O(1) entry hash table & per-code entry chains,
 * backedge jump patching, trace installation, unlinking, invalidation, and
 * reclamation.  Tree/side-trace policy lives in Python/trace_tree.c and
 * summary/observability lives in Python/trace_telemetry.c. */

#include "Python.h"
#include "trace_manager_internal.h"
#include "pycore_initconfig.h"      // _PyStatus_ERR(), _Py_GetEnv()
#include "pycore_interpframe.h"     // _PyFrame_Exec()
#include "pycore_jit.h"             // _PyJIT_OFF, _PyJit_ThreadsMayRun()
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_trace_target.h"    // _PyTraceTarget_UnlinkExit()

#include <stdlib.h>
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
    _PyList_Init(&mgr->active_roots);
    mgr->mode = mode;
    mgr->t_loop = mode >= _PyTRACE_ALWAYS ? 1 : _PyTRACE_T_LOOP;
    mgr->t_side = mode >= _PyTRACE_ALWAYS ? 1 : _PyTRACE_T_SIDE;
    mgr->rng = 0x9E3779B9u;
    mgr->perf_map = (uint8_t)_PyTrace_ReadPerfMapEnabled(&interp->config);
    const wchar_t *dump = _Py_get_xoption(&interp->config.xoptions, L"trace_dump");
    mgr->dump_summary = (dump != NULL && wcscmp(dump, L"trace_dump=summary") == 0) ? 1 : 0;
    mgr->code_budget = _PyTRACE_CODE_BUDGET;
    const char *budget_env = _Py_GetEnv(interp->config.use_environment,
                                        "PYTHON_TRACE_CODE_BUDGET");
    if (budget_env != NULL && budget_env[0] != '\0') {
        char *end = NULL;
        unsigned long long val = strtoull(budget_env, &end, 10);
        if (end != budget_env && *end == '\0') {
            mgr->code_budget = (size_t)val;
            mgr->code_budget_explicit = 1;
        }
    }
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
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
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

static void
slabs_free_all(_PyTraceManager *mgr)
{
    while (mgr->slabs != NULL) {
        _PyTraceSlab *slab = mgr->slabs;
        mgr->slabs = slab->next;
        _PyJitMemory_Free(&slab->page);
        PyMem_RawFree(slab);
    }
    mgr->free_slots = NULL;
}

/* The O(1) entry hash table and per-_PyCodeExec doubly-linked chains */

static size_t
bucket_of(const _PyTraceManager *mgr, const _PyCodeExec *exec, uint32_t word)
{
    uint64_t h = ((uint64_t)(uintptr_t)exec >> 4) ^ ((uint64_t)word * 0x9E3779B1u);
    h ^= h >> 17;
    return (size_t)h & (size_t)(mgr->nbuckets - 1);
}

static inline void
table_insert_bucket(_PyTraceManager *mgr, _PyTraceEntry *entry)
{
    size_t b = bucket_of(mgr, entry->exec, entry->word);
    entry->next = mgr->buckets[b];
    mgr->buckets[b] = entry;
}

static inline void
table_remove_bucket(_PyTraceManager *mgr, _PyTraceEntry *entry)
{
    _PyTraceEntry **link = &mgr->buckets[bucket_of(mgr, entry->exec, entry->word)];
    while (*link != entry) {
        assert(*link != NULL);
        link = &(*link)->next;
    }
    *link = entry->next;
    entry->next = NULL;
}

_PyTraceEntry *
_PyTrace_Lookup(PyInterpreterState *interp, _PyCodeExec *exec, uint32_t word)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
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
table_grow(_PyTraceManager *mgr)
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
            table_insert_bucket(mgr, e);
            e = next;
        }
    }
    PyMem_RawFree(old);
    return 0;
}

static _PyTraceEntry *
entry_create(_PyTraceManager *mgr, _PyCodeExec *exec, uint32_t word)
{
    if (mgr->nbuckets == 0 || mgr->nentries >= 2 * mgr->nbuckets) {
        if (table_grow(mgr) < 0) {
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
    table_insert_bucket(mgr, e);
    _Py_DLIST_INSERT_HEAD(exec->trace_entries, e, code_prev, code_next);
    mgr->nentries++;
    return e;
}

static void
entry_remove(_PyTraceManager *mgr, _PyTraceEntry *entry)
{
    _Py_DLIST_REMOVE(entry->exec->trace_entries, entry, code_prev, code_next);
    table_remove_bucket(mgr, entry);
    mgr->nentries--;
    PyMem_RawFree(entry);
}

static void
table_clear_exec_chains(_PyTraceManager *mgr)
{
    for (Py_ssize_t i = 0; i < mgr->nbuckets; i++) {
        for (_PyTraceEntry *e = mgr->buckets[i]; e != NULL; e = e->next) {
            _Py_DLIST_INIT(e->exec->trace_entries);
            _Py_DLIST_NODE_INIT(e, code_prev, code_next);
        }
    }
}

static void
table_free_all(_PyTraceManager *mgr)
{
    for (Py_ssize_t i = 0; i < mgr->nbuckets; i++) {
        _PyTraceEntry *e = mgr->buckets[i];
        while (e != NULL) {
            _PyTraceEntry *next = e->next;
            if (e->trace != NULL) {
                _PyTrace *side = e->trace->sides;
                while (side != NULL) {
                    _PyTrace *next_s = side->next_side;
                    side->free(side);
                    side = next_s;
                }
                e->trace->free(e->trace);
            }
            PyMem_RawFree(e);
            e = next;
        }
    }
    PyMem_RawFree(mgr->buckets);
    mgr->buckets = NULL;
    mgr->nbuckets = 0;
    mgr->nentries = 0;
}

static inline void
dead_push(_PyTraceManager *mgr, _PyTrace *trace)
{
    trace->older = mgr->dead;
    mgr->dead = trace;
}

/* The copy's backedge jump */

static const uint8_t GATE_NOP5[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};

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
    if (entry->site.gate != NULL) {
        assert(entry->site.trampoline != NULL);
        uint8_t *gate = entry->site.gate;
        int64_t grel = (int64_t)((uintptr_t)entry->site.trampoline - (uintptr_t)(gate + 5));
        if (grel != (int32_t)grel) {
            Py_FatalError("trace manager: M8 OSR trampoline out of reach");
        }
        uint8_t jmp[5];
        int32_t grel32 = (int32_t)grel;
        jmp[0] = 0xE9;
        memcpy(jmp + 1, &grel32, sizeof(grel32));
        if (_PyJitMemory_Patch(gate, jmp, sizeof(jmp)) < 0) {
            Py_FatalError("trace manager: M8 OSR gate cannot be patched");
        }
    }
    entry->linked = 1;
}

static void
unlink_jump(_PyTraceEntry *entry)
{
    if (entry->linked) {
        if (entry->site.gate != NULL) {
            if (_PyJitMemory_Patch(entry->site.gate, GATE_NOP5, sizeof(GATE_NOP5)) < 0) {
                Py_FatalError("trace manager: M8 OSR gate cannot be restored");
            }
        }
        write_jump(entry->site.jump, entry->plain_rel);
        entry->linked = 0;
    }
}

/* Abort penalty and per-cause blacklist rules */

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
const _PyTraceAbortRule _PyTrace_AbortRules[_PyTrace_STATUS_COUNT] = {
    [_PyTrace_ABORT_GENERATOR] = {.at_first = 1},
    [_PyTrace_ABORT_RETURN] = {.streak = _PyTRACE_MAX_RETURN_ABORTS},
};

void
_PyTrace_Abort(PyInterpreterState *interp, _PyTraceEntry *entry,
               _PyTraceStatus cause, _PyCodeExec *residual)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    assert(entry->trace == NULL);
    assert(cause > _PyTrace_CLOSED && cause < _PyTrace_STATUS_COUNT);
    mgr->aborts[cause]++;
    if (residual != NULL) {
        residual->trace_flags |= _PyTRACE_F_RESIDUAL;
    }
    int on = mgr->mode == _PyTRACE_ON;
    const _PyTraceAbortRule *rule = &_PyTrace_AbortRules[cause];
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
    _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
}

/* Installation and unlinking */

int
_PyTrace_Install(PyInterpreterState *interp, _PyTraceEntry *entry, _PyTrace *trace)
{
    assert(entry->state == _PyTRACE_RECORDING && entry->trace == NULL);
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    trace->tree = trace;
    trace->owner = entry;
    trace->sides = NULL;
    trace->nsides = 0;
    trace->depth = 0;
    trace->has_inlined = trace->nwords > 1 ? 1 : 0;
    if (trace->has_inlined) {
        mgr->inlined_trees++;
    }
    trace->last_iters = 0;
    trace->last_exits = 0;
    trace->evict_epoch = ++mgr->evict_epoch;
    _PyList_InsertHead(&mgr->active_roots, &trace->active_node);
    size_t cb = _PyTrace_OwnCodeBytes((_PyCompiledTrace *)trace);
    trace->tree_code_bytes = cb;
    _PyTrace_NoteCodeBytes(mgr, cb);
    mgr->roots_compiled++;
    entry->tree++;
    entry->return_aborts = 0;
    _PyTrace_ArmExits(mgr, (_PyCompiledTrace *)trace);
    entry->trace = trace;
    entry->state = _PyTRACE_COMPILED;
    if (entry->site.jump != NULL) {
        link_trace(entry);
    }
    _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
    if (_PyTrace_CodeBudgetOver(mgr)) {
        _PyTrace_EvictForBudget(interp, mgr, trace, 1);
    }
    return 0;
}

/* The tree's traces leave it: no exit follows a link or starts a recording,
 * and the side traces wait for reclamation (the root is the caller's) */
static void
unlink_tree(_PyTraceManager *mgr, _PyTrace *root)
{
    if (mgr->dump_summary) {
        _PyTrace_RecordRetiredSummary(mgr, root);
    }
    _PyList_Remove(&mgr->active_roots, &root->active_node);
    if (root->has_inlined) {
        assert(mgr->inlined_trees > 0);
        mgr->inlined_trees--;
        root->has_inlined = 0;
    }
    assert(mgr->trace_code_bytes >= root->tree_code_bytes);
    mgr->trace_code_bytes -= root->tree_code_bytes;
    root->tree_code_bytes = 0;
    mgr->trees_unlinked++;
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
        dead_push(mgr, t);
        t = next;
    }
    root->sides = NULL;
    root->nsides = 0;
    root->owner = NULL;
}

void
_PyTrace_Unlink(PyInterpreterState *interp, _PyTraceEntry *entry, _PyTraceUnlink cause)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    (void)cause;
    if (entry->trace == NULL) {
        return;
    }
    unlink_jump(entry);
    unlink_tree(mgr, entry->trace);
    _PyTrace *trace = entry->trace;
    entry->trace = NULL;
    entry->state = _PyTRACE_COUNTING;
    dead_push(mgr, trace);
    _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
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
        case _PyTRACE_COUNTING: {
            _PyTrace_DrainDead(interp);
            _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
            if (_PyTrace_CodeBudgetExceeded(mgr) &&
                !_PyTrace_EvictForBudget(interp, mgr, NULL, 0)) {
                if (mgr->code_budget == 0) {
                    _PyTrace_Arm(entry, INT32_MAX);
                }
                else {
                    entry->threshold = _PyTrace_BackedOff(entry->threshold);
                    _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
                }
                return _PyTRACE_RESUME;
            }
            /* A trace inlines the in-place calls that a PEP 523 hook
             * forbids */
            if (!_PyInterpreterState_CallsHooked(interp) &&
                _PyTrace_StartRecording(tstate, frame, target, slot->word) == 0) {
                entry->state = _PyTRACE_RECORDING;
                _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
                return _PyTRACE_RECORD;
            }
            _PyTrace_Abort(interp, entry, _PyTrace_ABORT_DECLINED, NULL);
            return _PyTRACE_RESUME;
        }
        case _PyTRACE_COMPILED:
            /* The slot ran out while the trace is linked (it counts
             * entries from the copy: 2**31 of them) */
            _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
            *trace = entry->trace;
            return _PyTRACE_ENTER;
        case _PyTRACE_RECORDING:
        case _PyTRACE_BLACKLISTED:
            _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
            return _PyTRACE_RESUME;
    }
    Py_UNREACHABLE();
}

/* The baseline's events and invalidation */

void
_PyTrace_UnitPublished(PyInterpreterState *interp, _PyCodeExec *exec,
                       const _PyTraceSite *sites, uint32_t nsites)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    for (uint32_t i = 0; i < nsites; i++) {
        if (mgr->mode == _PyTRACE_OFF) {
            /* Slots stay armed at their largest count; no entry */
            sites[i].slot->count = INT32_MAX;
            continue;
        }
        _PyTraceEntry *entry = _PyTrace_Lookup(interp, exec, sites[i].slot->word);
        if (entry == NULL) {
            entry = entry_create(mgr, exec, sites[i].slot->word);
            if (entry == NULL) {
                /* No entry: the slot never reaches zero */
                sites[i].slot->count = INT32_MAX;
                continue;
            }
        }
        assert(!entry->linked);
        if (entry->state == _PyTRACE_BLACKLISTED &&
            entry->return_aborts >= _PyTRACE_MAX_RETURN_ABORTS &&
            entry->aborts < _PyTRACE_MAX_ABORTS) {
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
        _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
    }
}

/* The unit that exec's copies belong to is superseded: the copies are not
 * patched again, and the next unit binds the entries */
void
_PyTrace_UnitSuperseded(PyInterpreterState *interp, _PyCodeExec *exec)
{
    if (interp->ceval.trace == NULL) {
        return;
    }
    _PyTraceEntry *e;
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        e->site.slot = NULL;
        e->site.jump = NULL;
        e->site.gate = NULL;
        e->site.trampoline = NULL;
        e->linked = 0;
    }
}

void
_PyTrace_UnitBound(PyInterpreterState *interp, _PyCodeExec *exec)
{
    if (interp->ceval.trace == NULL) {
        return;
    }
    /* After the next unit bound its backedges: a trace whose backedge the
     * unit no longer has as a counted copy is withdrawn */
    _PyTraceEntry *e;
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        if (e->trace != NULL && e->site.jump == NULL) {
            _PyTrace_Unlink(interp, e, _PyTRACE_UNLINK_SUPERSEDED);
        }
    }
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
unlink_inlined_users(PyInterpreterState *interp, _PyTraceManager *mgr,
                     const _PyIRWord *words, _PyTraceUnlink cause)
{
    if (mgr->inlined_trees == 0) {
        return;
    }
    _PyListNode *node, *next;
    _Py_LIST_FOR_EACH_SAFE(node, next, &mgr->active_roots) {
        _PyTrace *root = _Py_LIST_ENTRY(node, _PyTrace, active_node);
        if (root->has_inlined && tree_has_words(root, words)) {
            _PyTrace_Unlink(interp, root->owner, cause);
        }
    }
}

void
_PyTrace_CodeObserved(PyInterpreterState *interp, _PyCodeExec *exec)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL) {
        return;
    }
    _PyTraceEntry *e;
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        if (e->trace != NULL) {
            _PyTrace_Unlink(interp, e, _PyTRACE_UNLINK_INLINED_OBSERVED);
        }
    }
    unlink_inlined_users(interp, mgr, exec->words, _PyTRACE_UNLINK_INLINED_OBSERVED);
}

void
_PyTrace_UnlinkAll(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL) {
        return;
    }
    _PyListNode *node, *next;
    _Py_LIST_FOR_EACH_SAFE(node, next, &mgr->active_roots) {
        _PyTrace *root = _Py_LIST_ENTRY(node, _PyTrace, active_node);
        _PyTrace_Unlink(interp, root->owner, _PyTRACE_UNLINK_HOOKED);
    }
}

void
_PyTrace_CodeDied(PyInterpreterState *interp, _PyCodeExec *exec)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL) {
        return;
    }
    _PyTraceEntry *e, *next;
    _Py_DLIST_FOR_EACH_SAFE(e, next, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        _PyTrace_Unlink(interp, e, _PyTRACE_UNLINK_ROOT_DEAD);
        entry_remove(mgr, e);
    }
    assert(_Py_DLIST_EMPTY(exec->trace_entries));
    unlink_inlined_users(interp, mgr, exec->words, _PyTRACE_UNLINK_ROOT_DEAD);
}

/* Reclamation and interpreter finalization */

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
    if (mgr->dump_summary) {
        _PyTrace_DumpSummary(stderr, mgr);
    }
    if (mgr->perf_map && interp->config.perf_profiling != 1) {
        PyUnstable_PerfMapState_Fini();
    }
    /* No thread runs code any more; a code that dies as a trace drops it
     * finds no manager.  Clear per-exec entry chains before freeing any
     * trace (which may deallocate an inlined code object whose entries sit
     * in another bucket). */
    interp->ceval.trace = NULL;
    table_clear_exec_chains(mgr);
    while (_PyList_PopHead(&mgr->active_roots) != NULL) {
    }
    mgr->inlined_trees = 0;
    table_free_all(mgr);
    while (mgr->dead != NULL) {
        _PyTrace *trace = mgr->dead;
        mgr->dead = trace->older;
        trace->free(trace);
    }
    _PyTrace_FreeRetiredSummary(mgr);
    slabs_free_all(mgr);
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
