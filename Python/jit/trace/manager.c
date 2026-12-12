/* The trace manager (Include/internal/pycore_trace.h): interpreter lifecycle,
 * backedge counter slab pool, O(1) entry hash table & per-code entry chains,
 * backedge OSR site patching, trace installation, unlinking, invalidation, and
 * reclamation.  Policy lives in Python/trace_policy.c, tree/side-trace
 * mechanics live in Python/trace_tree.c, and summary/observability lives in
 * Python/trace_telemetry.c. */

#include "Python.h"
#include "manager.h"
#include "pycore_initconfig.h"      // _PyStatus_NO_MEMORY()
#include "pycore_interpframe.h"     // _PyFrame_Exec()
#include "pycore_jit.h"             // _PyJIT_OFF, _PyJit_ThreadsMayRun()
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "jit_log.h"                // _PyJitLog_ChannelOn(), _PyJitLog_Sink()
#include "jit_osr.h"                // _PyJit_SyncCallSites()
#include "jit_target.h"             // _PyJitTarget_LinkOsrSite()
#include "jit_trace_target.h"       // _PyTraceTarget_UnlinkExit()

#include <stdlib.h>
#include <string.h>

_PyTraceMode
_PyTrace_RequestedMode(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (interp == NULL) {
        return _PyTRACE_OFF;
    }
    return (_PyTraceMode)interp->ceval.jit_config.trace_mode;
}

#ifdef _PY_JIT_SUPPORTED

#define NBUCKETS_INITIAL    16
#define FE_NBUCKETS_INITIAL 16

/* Per-exec snapshot of a live unit's direct-call entry points saved at
 * _PyTrace_UnitTransition().  When Jump.Warm triggers fast_osr_bail from
 * fast_entry (demoting fast_entry/leaf_entry so the next call enters in
 * tail-call mode for OSR), and _PyTrace_Hot subsequently rejects/backoffs/
 * blacklists or retires every trace on that code object, we restore the
 * unit's fast/leaf entry points so short-trip loops never permanently lose
 * Method-JIT direct-call performance under PYTHON_TRACE=on. */
typedef struct _PyTraceFastEntry {
    struct _PyTraceFastEntry *next;
    _PyCodeExec *exec;
    _PyJitUnit *unit;
    const void *fast_entry;
    const void *fast_entry_tuple2;
    const void *leaf_entry;
    uint8_t leaf_pure;
} _PyTraceFastEntry;

typedef struct {
    _PyTraceManager base;
    _PyTraceFastEntry **fe_buckets;
    Py_ssize_t fe_nbuckets;
    Py_ssize_t fe_nentries;
} _PyTraceManagerFull;

static inline _PyTraceManagerFull *
mgr_full(_PyTraceManager *mgr)
{
    return (_PyTraceManagerFull *)mgr;
}

static size_t
fe_bucket_of(const _PyTraceManagerFull *fm, const _PyCodeExec *exec)
{
    uint64_t h = ((uint64_t)(uintptr_t)exec >> 4) * 0x9E3779B1u;
    h ^= h >> 17;
    return (size_t)h & (size_t)(fm->fe_nbuckets - 1);
}

static _PyTraceFastEntry *
fe_lookup(_PyTraceManager *mgr, const _PyCodeExec *exec)
{
    _PyTraceManagerFull *fm = mgr_full(mgr);
    if (fm->fe_nbuckets == 0) {
        return NULL;
    }
    for (_PyTraceFastEntry *e = fm->fe_buckets[fe_bucket_of(fm, exec)];
         e != NULL; e = e->next)
    {
        if (e->exec == exec) {
            return e;
        }
    }
    return NULL;
}

static void
fe_remove(_PyTraceManager *mgr, const _PyCodeExec *exec)
{
    _PyTraceManagerFull *fm = mgr_full(mgr);
    if (fm->fe_nbuckets == 0) {
        return;
    }
    _PyTraceFastEntry **link = &fm->fe_buckets[fe_bucket_of(fm, exec)];
    while (*link != NULL) {
        if ((*link)->exec == exec) {
            _PyTraceFastEntry *dead = *link;
            *link = dead->next;
            fm->fe_nentries--;
            PyMem_RawFree(dead);
            return;
        }
        link = &(*link)->next;
    }
}

static int
fe_grow(_PyTraceManagerFull *fm)
{
    Py_ssize_t n = fm->fe_nbuckets ? fm->fe_nbuckets * 2 : FE_NBUCKETS_INITIAL;
    _PyTraceFastEntry **buckets = PyMem_RawCalloc((size_t)n, sizeof(*buckets));
    if (buckets == NULL) {
        return -1;
    }
    Py_ssize_t old_n = fm->fe_nbuckets;
    _PyTraceFastEntry **old = fm->fe_buckets;
    fm->fe_buckets = buckets;
    fm->fe_nbuckets = n;
    for (Py_ssize_t i = 0; i < old_n; i++) {
        _PyTraceFastEntry *e = old[i];
        while (e != NULL) {
            _PyTraceFastEntry *next = e->next;
            size_t b = fe_bucket_of(fm, e->exec);
            e->next = fm->fe_buckets[b];
            fm->fe_buckets[b] = e;
            e = next;
        }
    }
    PyMem_RawFree(old);
    return 0;
}

static void
fe_save(_PyTraceManager *mgr, _PyCodeExec *exec, _PyJitUnit *unit)
{
    fe_remove(mgr, exec);
    if (unit == NULL || unit->invalid != 0 || unit->superseded ||
        exec->jit_unit != unit || exec->jit_entries != unit->entries ||
        (unit->fast_entry == NULL && unit->fast_entry_tuple2 == NULL &&
         unit->leaf_entry == NULL))
    {
        return;
    }
    _PyTraceManagerFull *fm = mgr_full(mgr);
    if (fm->fe_nbuckets == 0 || fm->fe_nentries >= 2 * fm->fe_nbuckets) {
        if (fe_grow(fm) < 0) {
            return;
        }
    }
    _PyTraceFastEntry *e = PyMem_RawMalloc(sizeof(*e));
    if (e == NULL) {
        return;
    }
    e->exec = exec;
    e->unit = unit;
    e->fast_entry = unit->fast_entry;
    e->fast_entry_tuple2 = unit->fast_entry_tuple2;
    e->leaf_entry = unit->leaf_entry;
    e->leaf_pure = unit->leaf_pure;
    size_t b = fe_bucket_of(fm, exec);
    e->next = fm->fe_buckets[b];
    fm->fe_buckets[b] = e;
    fm->fe_nentries++;
}

static void
fe_free_all(_PyTraceManager *mgr)
{
    _PyTraceManagerFull *fm = mgr_full(mgr);
    for (Py_ssize_t i = 0; i < fm->fe_nbuckets; i++) {
        _PyTraceFastEntry *e = fm->fe_buckets[i];
        while (e != NULL) {
            _PyTraceFastEntry *next = e->next;
            PyMem_RawFree(e);
            e = next;
        }
    }
    PyMem_RawFree(fm->fe_buckets);
    fm->fe_buckets = NULL;
    fm->fe_nbuckets = 0;
    fm->fe_nentries = 0;
}

extern void _PyTrace_MaybeRestoreFastEntry(PyInterpreterState *interp,
                                           _PyCodeExec *exec);

void
_PyTrace_MaybeRestoreFastEntry(PyInterpreterState *interp, _PyCodeExec *exec)
{
    _PyTraceManager *mgr = interp != NULL ? interp->ceval.trace : NULL;
    if (mgr == NULL || mgr->mode != _PyTRACE_ON || exec == NULL) {
        return;
    }
    _PyTraceFastEntry *fe = fe_lookup(mgr, exec);
    if (fe == NULL) {
        return;
    }
    _PyJitUnit *unit = exec->jit_unit;
    if (unit == NULL || unit != fe->unit ||
        unit->invalid != 0 || unit->superseded ||
        exec->jit_entries != unit->entries)
    {
        fe_remove(mgr, exec);
        return;
    }
    if (exec->jit_fast_entry == fe->fast_entry &&
        exec->jit_fast_entry_tuple2 == fe->fast_entry_tuple2 &&
        exec->jit_leaf_entry == fe->leaf_entry)
    {
        return;
    }
    _PyTraceEntry *e;
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        if (e->trace != NULL || e->state == _PyTRACE_RECORDING) {
            return;
        }
        /* Keep tail-call entry while any backedge is armed for an immediate
         * next-backedge deferral (count <= 1) so it does not ping-pong through
         * fast_osr_bail on the very next iteration, without letting a cold
         * mid-warmup sibling loop permanently block fast_entry recovery. */
        if (e->site.slot != NULL && e->site.slot->count <= 1) {
            return;
        }
    }
    for (uint32_t w = 0; w < unit->nwords; w++) {
        if (_PyJit_IsDiverted(unit, w)) {
            fe_remove(mgr, exec);
            return;
        }
    }
    unit->fast_entry = fe->fast_entry;
    unit->fast_entry_tuple2 = fe->fast_entry_tuple2;
    unit->leaf_entry = fe->leaf_entry;
    unit->leaf_pure = fe->leaf_pure;
    exec->jit_fast_entry = fe->fast_entry;
    exec->jit_fast_entry_tuple2 = fe->fast_entry_tuple2;
    exec->jit_leaf_entry = fe->leaf_entry;
    exec->jit_leaf_pure = fe->leaf_pure;
    /* _PyJit_SyncCallSites is declared in core/api/jit_osr.h to re-link
     * direct call rel32 sites after restoring fast/leaf entry points. */
    _PyJit_SyncCallSites(exec);
}

int
_PyJitOsr_BackedgeHasActiveTrace(const _PyCodeExec *exec, uint32_t word)
{
    for (const _PyTraceEntry *e = exec->trace_entries;
         e != NULL; e = e->code_next)
    {
        if (e->word == word &&
            (e->state == _PyTRACE_COMPILED || e->state == _PyTRACE_RECORDING)) {
            return 1;
        }
    }
    return 0;
}

void
_PyTrace_AccountCompileNs(PyInterpreterState *interp, uint64_t ns)
{
    if (interp != NULL && interp->ceval.trace != NULL) {
        interp->ceval.trace->compile_ns += ns;
    }
}

void
_PyTrace_GetLinkCounters(_PyTraceManager *mgr, int *mode,
                         uint64_t **exits_to_copy, uint64_t **exits_linked)
{
    *mode = mgr->mode;
    *exits_to_copy = &mgr->exits_to_copy;
    *exits_linked = &mgr->exits_linked;
}

PyStatus
_PyTrace_InitInterpreter(PyInterpreterState *interp)
{
    const _PyJitConfig *cfg = &interp->ceval.jit_config;
    _PyTraceManagerFull *full = PyMem_RawCalloc(1, sizeof(*full));
    if (full == NULL) {
        return _PyStatus_NO_MEMORY();
    }
    _PyTraceManager *mgr = &full->base;
    _PyList_Init(&mgr->active_roots);
    _PyTracePolicy_Init(mgr, cfg);
    mgr->dump_summary = (uint8_t)_PyJitLog_ChannelOn(interp, _PyJIT_LOG_TRACE_SUMMARY);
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
        if (_PyJitMemory_Alloc(stats.page_size, _PyJIT_MEM_COLD, &slab->page) < 0) {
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
    e->header = UINT32_MAX;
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

/* The backedge OSR site patch */

static void
link_trace(_PyTraceEntry *entry)
{
    assert(entry->trace != NULL && !entry->linked && entry->site.jump != NULL);
    assert(entry->site.gate != NULL && entry->site.trampoline != NULL);
    /* Trace memory is in the JIT's reservation, as the unit is */
    if (_PyJitTarget_LinkOsrSite(entry->site.jump, entry->site.gate,
                                 entry->site.trampoline,
                                 entry->trace->entry) < 0) {
        Py_FatalError("trace manager: OSR site cannot be linked");
    }
    entry->linked = 1;
    /* Frameless leaf_entry loops do not dispatch OSR trace sites: demote
     * leaf_entry when any loop trace is linked so callers enter the trace. */
    if (entry->exec->jit_unit != NULL) {
        entry->exec->jit_unit->leaf_entry = NULL;
    }
    entry->exec->jit_leaf_entry = NULL;
}

static void
unlink_jump(_PyTraceEntry *entry)
{
    if (entry->linked) {
        assert(entry->site.gate != NULL && entry->site.jump != NULL);
        _PyJitTarget_UnlinkOsrSite(entry->site.jump, entry->site.gate,
                                   &entry->saved_osr);
        entry->linked = 0;
    }
}

/* Recording abort delegation (policy in Python/trace_policy.c) */

void
_PyTrace_Abort(PyInterpreterState *interp, _PyTraceEntry *entry,
               _PyTraceStatus cause, _PyCodeExec *residual)
{
    _PyTracePolicy_OnRootAbort(_PyTrace_ManagerOf(interp), entry, cause, residual);
    _PyTrace_MaybeRestoreFastEntry(interp, entry->exec);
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
    _PyTracePolicy_ArmExits(mgr, (_PyCompiledTrace *)trace);
    entry->trace = trace;
    entry->state = _PyTRACE_COMPILED;
    if (entry->site.jump != NULL) {
        link_trace(entry);
    }
    _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
    _PyTracePolicy_OnPostInstallBudget(interp, mgr, trace);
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
    _PyTrace *t = root;
    while (t != NULL) {
        _PyCompiledTrace *ct = (_PyCompiledTrace *)t;
        for (uint32_t e = 0; e < ct->nexits; e++) {
            _PyTraceTarget_UnlinkExit(ct, e);
            ct->exits[e].link = NULL;
            ct->exits[e].side_state = _PyTRACE_SIDE_UNLINKED;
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
    if (entry->trace == NULL) {
        return;
    }
    _PyTracePolicy_RecordUnlink(mgr, cause);
    unlink_jump(entry);
    unlink_tree(mgr, entry->trace);
    _PyTrace *trace = entry->trace;
    entry->trace = NULL;
    entry->state = _PyTRACE_COUNTING;
    dead_push(mgr, trace);
    _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
    if (cause == _PyTRACE_UNLINK_EXITS ||
        cause == _PyTRACE_UNLINK_EVICT ||
        cause == _PyTRACE_UNLINK_INLINED_OBSERVED)
    {
        _PyTrace_MaybeRestoreFastEntry(interp, entry->exec);
    }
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
    if (entry->header == UINT32_MAX) {
        entry->header = (uint32_t)(target - frame->ir_words);
    }
    switch ((_PyTraceState)entry->state) {
        case _PyTRACE_COUNTING: {
            _PyTrace_DrainDead(interp);
            _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
            if (!_PyTracePolicy_CanAdmitRoot(interp, mgr, entry, frame, target)) {
                _PyTrace_MaybeRestoreFastEntry(interp, entry->exec);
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
            if ((_PyTraceState)entry->state == _PyTRACE_BLACKLISTED) {
                _PyTrace_MaybeRestoreFastEntry(interp, entry->exec);
            }
            return _PyTRACE_RESUME;
    }
    Py_UNREACHABLE();
}

/* Method-JIT unit transitions and invalidation */

void
_PyTrace_UnitTransition(PyInterpreterState *interp, _PyCodeExec *exec,
                        const _PyTraceSite *sites, uint32_t nsites)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL) {
        return;
    }
    /* 1. Detach any previous unit's OSR sites from exec's trace entries and
     *    unlink any fast-link exits targeting the superseded unit's entries. */
    if (_PyTracePolicy_IsEnabled(mgr) && nsites > 0) {
        fe_save(mgr, exec, exec->jit_unit);
    }
    else {
        fe_remove(mgr, exec);
    }
    _PyTraceEntry *e;
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        for (_PyTrace *tr = e->trace; tr != NULL;
             tr = (tr == e->trace) ? tr->sides : tr->next_side) {
            _PyCompiledTrace *ct = (_PyCompiledTrace *)tr;
            for (uint32_t ex = 0; ex < ct->nexits; ex++) {
                if (ct->exits[ex].link == NULL &&
                    ct->exits[ex].fast_link.start != NULL) {
                    _PyTraceTarget_UnlinkExit(ct, ex);
                }
            }
        }
        e->site.slot = NULL;
        e->site.jump = NULL;
        e->site.gate = NULL;
        e->site.trampoline = NULL;
        e->linked = 0;
    }
    /* 2. Bind each OSR site of the newly published unit. */
    for (uint32_t i = 0; i < nsites; i++) {
        if (!_PyTracePolicy_IsEnabled(mgr)) {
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
        _PyTracePolicy_OnUnitRepublished(entry);
        entry->site = sites[i];
        (void)_PyJitTarget_SaveOsrSite(sites[i].jump, sites[i].gate,
                                       &entry->saved_osr);
        if (entry->trace != NULL) {
            link_trace(entry);
        }
        _PyTrace_Arm(entry, _PyTrace_ArmedCount(entry));
    }
    /* 3. Withdraw any trace whose backedge no longer has a site in the new unit. */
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
    fe_remove(mgr, exec);
    _PyTraceEntry *e;
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        if (e->trace != NULL) {
            _PyTrace_Unlink(interp, e, _PyTRACE_UNLINK_ROOT_OBSERVED);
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
    fe_remove(mgr, exec);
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
        _PyTrace_DumpSummary(_PyJitLog_Sink(interp), mgr);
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
    fe_free_all(mgr);
    slabs_free_all(mgr);
    PyMem_RawFree(mgr);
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
