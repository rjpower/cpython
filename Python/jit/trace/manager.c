/*
 * Trace manager lifecycle, backedge counter slab allocation, hash lookup,
 * per-_PyCodeExec entry chains, OSR gate/site patching, trace installation
 * (_PyTrace_Install), unlinking (_PyTrace_Unlink), and dead-list reclamation
 * (_PyTrace_Reclaim, _PyTrace_CodeDied, _PyTrace_UnitTransition).
 *
 * Maintains single-owner state transitions across counting, recording,
 * compiled, and blacklisted _PyTraceEntry records. Admission, budget, and
 * thrash policy decisions live in policy.c, side-trace trees in tree.c, and
 * summaries in telemetry.c.
 */

#include "Python.h"
#include "pycore_initconfig.h"      // _PyStatus_NO_MEMORY()
#include "pycore_interpframe.h"     // _PyFrame_Exec()
#include "pycore_jit.h"             // _PyJIT_OFF, _PyJit_ThreadsMayRun()
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#define PYJIT_ALLOW_TRACE_MANAGER_IMPL 1
#include "manager_impl.h"
#include "jit_log.h"                // _PyJitLog_ChannelOn(), _PyJitLog_Sink()
#include "jit_osr.h"                // _PyJit_RepublishExec()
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

static inline int
entry_is_permanently_blacklisted(const _PyTraceEntry *e)
{
    return e->state == _PyTRACE_BLACKLISTED &&
           e->blacklist_state == _PyTRACE_BL_PERM;
}

static inline int
entry_should_bypass_osr_gate(const _PyTraceEntry *e)
{
    return e->state == _PyTRACE_BLACKLISTED &&
           (e->blacklist_state == _PyTRACE_BL_PERM ||
            e->blacklist_state == _PyTRACE_BL_RETURN_REPRIEVE);
}

int
_PyTrace_EntryIsPermanentlyBlacklisted(const _PyTraceEntry *e)
{
    return entry_is_permanently_blacklisted(e);
}

int
_PyTrace_EntryShouldBypassOsrGate(const _PyTraceEntry *e)
{
    return entry_should_bypass_osr_gate(e);
}

int
_PyJitOsr_BackedgeIsPermanentlyBlacklisted(const _PyCodeExec *exec,
                                           uint32_t word)
{
    for (const _PyTraceEntry *e = exec->trace_entries;
         e != NULL; e = e->code_next)
    {
        if (e->word == word) {
            return entry_is_permanently_blacklisted(e);
        }
    }
    return 0;
}

int
_PyJitOsr_LoopIsPermanentlyBlacklisted(const _PyCodeExec *exec,
                                       uint32_t header_word,
                                       uint32_t done_word)
{
    (void)done_word;
    for (const _PyTraceEntry *e = exec->trace_entries;
         e != NULL; e = e->code_next)
    {
        if (!entry_is_permanently_blacklisted(e)) {
            continue;
        }
        uint32_t eh = e->header;
        if (eh == UINT32_MAX && e->word < exec->nwords) {
            int tgt = _PyIR_StaticTarget(exec->words, e->word);
            if (tgt >= 0) {
                eh = (uint32_t)tgt;
            }
        }
        if (eh == header_word) {
            return 1;
        }
    }
    return 0;
}

int
_PyJitOsr_HeatGateEnabled(const PyInterpreterState *interp)
{
    if (interp == NULL || interp->ceval.trace == NULL) {
        return 0;
    }
    return interp->ceval.trace->use_heat_gate != 0;
}

void
_PyTrace_SyncOsrGate(_PyTraceEntry *entry)
{
    if (entry->site.gate == NULL) {
        return;
    }
    if (entry_should_bypass_osr_gate(entry)) {
        if (!entry->linked && !entry->gate_bypassed &&
            entry->site.bypass != NULL &&
            entry->site.bypass != entry->site.gate)
        {
            if (_PyJitTarget_BypassOsrGate(entry->site.gate,
                                           entry->site.bypass) == 0) {
                entry->gate_bypassed = 1;
            }
        }
    }
    else if (entry->gate_bypassed) {
        assert(!entry->linked);
        _PyJitTarget_RestoreOsrGate(entry->site.gate, &entry->saved_osr);
        entry->gate_bypassed = 0;
    }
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
    _PyTraceManager *mgr = PyMem_RawCalloc(1, sizeof(*mgr));
    if (mgr == NULL) {
        return _PyStatus_NO_MEMORY();
    }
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

#ifndef NDEBUG
static int
slot_in_slabs(const _PyTraceManager *mgr, const _PyTraceSlot *slot)
{
    const uint8_t *p = (const uint8_t *)slot;
    for (const _PyTraceSlab *s = mgr->slabs; s != NULL; s = s->next) {
        if (p >= s->page.start &&
            p + sizeof(_PyTraceSlot) <= s->page.start + s->page.size &&
            ((size_t)(p - s->page.start) % sizeof(_PyTraceSlot)) == 0)
        {
            return 1;
        }
    }
    return 0;
}
#endif

static void
slot_push(_PyTraceManager *mgr, _PyTraceSlot *slot)
{
    /* A free slot's 8 bytes hold the next free slot */
    static_assert(sizeof(_PyTraceSlot) >= sizeof(void *),
                  "_PyTraceSlot must hold a freelist pointer");
    assert(slot_in_slabs(mgr, slot));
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
        if (_PyJitMemory_AllocData(stats.page_size, &slab->page) < 0) {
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
    assert(slot_in_slabs(mgr, slot));
    memcpy(&mgr->free_slots, (const void *)slot, sizeof(void *));
    assert(mgr->free_slots == NULL || slot_in_slabs(mgr, mgr->free_slots));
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
        _PyJitMemory_FreeData(&slab->page);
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
    _PyTrace_SetState(e, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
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

/* ---- OSR state & site contract verifier (asserts builds) ---- */

#ifndef NDEBUG
static int
ptr_in_unit_rx(const _PyJitUnit *unit, const uint8_t *p)
{
    if (p == NULL) {
        return 0;
    }
    return (unit->code.start != NULL &&
            p >= unit->code.start &&
            p < unit->code.start + unit->code.size) ||
           (unit->cold_code.start != NULL &&
            p >= unit->cold_code.start &&
            p < unit->cold_code.start + unit->cold_code.size);
}

void
_PyTrace_VerifyOsrState(const PyInterpreterState *interp,
                        const _PyCodeExec *exec)
{
    if (interp == NULL || interp->ceval.trace == NULL || exec == NULL) {
        return;
    }
    const _PyTraceManager *mgr = interp->ceval.trace;
    const _PyJitUnit *unit = exec->jit_unit;
    if (unit != NULL) {
        /* V82: every live _PyTraceSite on unit has valid slab slot, word
         * bounds, static header agreement, RX pointers, and trip_source. */
        for (uint32_t i = 0; i < unit->nsites; i++) {
            const _PyTraceSite *s = &unit->sites[i];
            assert(s->slot != NULL && slot_in_slabs(mgr, s->slot));
            assert(s->slot->word < unit->nwords);
            if (s->slot->header != UINT32_MAX && exec->words != NULL) {
                int tgt = _PyIR_StaticTarget(exec->words, s->slot->word);
                assert(tgt >= 0 && (uint32_t)tgt == s->slot->header);
            }
            assert(ptr_in_unit_rx(unit, s->gate));
            assert(ptr_in_unit_rx(unit, s->jump));
            assert(ptr_in_unit_rx(unit, s->trampoline));
            assert(ptr_in_unit_rx(unit, s->bypass));
            assert(s->bypass != s->gate);
            assert(s->trip_source <= _PyJIT_TRIP_COUNTER);
            assert((s->trip_source == _PyJIT_TRIP_COUNTER) ==
                   (s->has_entry_counter != 0));
        }
    }

    /* V83: every _PyTraceEntry on exec->trace_entries has exact agreement
     * between explicit (state, blacklist_state), linked, gate_bypassed,
     * trace pointer, and armed_count / slot->count. */
    uint16_t linked_count = 0;
    for (const _PyTraceEntry *e = exec->trace_entries;
         e != NULL; e = e->code_next)
    {
        assert(e->exec == exec);
        assert(e->word < exec->nwords);
        assert(e->state <= _PyTRACE_BLACKLISTED);
        assert(e->blacklist_state <= _PyTRACE_BL_PERM);
        if (e->state == _PyTRACE_BLACKLISTED) {
            assert(e->blacklist_state != _PyTRACE_BL_NONE);
        }
        else if (e->state != _PyTRACE_RECORDING) {
            assert(e->blacklist_state == _PyTRACE_BL_NONE);
        }

        if (e->state == _PyTRACE_COMPILED) {
            assert(e->trace != NULL);
            assert(e->armed_count == INT32_MAX);
        }
        else {
            assert(e->trace == NULL);
        }

        if (e->state == _PyTRACE_BLACKLISTED &&
            (e->blacklist_state == _PyTRACE_BL_PERM ||
             e->blacklist_state == _PyTRACE_BL_RETURN_REPRIEVE ||
             e->blacklist_state == _PyTRACE_BL_OBSERVED_PAUSED))
        {
            assert(e->armed_count == INT32_MAX);
        }

        int expect_linked = (e->state == _PyTRACE_COMPILED &&
                             e->trace != NULL &&
                             e->site.jump != NULL &&
                             e->site.gate != NULL);
        assert((e->linked != 0) == expect_linked);
        assert(!(e->gate_bypassed && e->linked));
        if (e->linked) {
            linked_count++;
        }

        if (e->site.slot == NULL) {
            assert(e->site.jump == NULL && e->site.gate == NULL);
            assert(!e->linked && !e->gate_bypassed);
        }
        else {
            assert(slot_in_slabs(mgr, e->site.slot));
            assert(e->site.slot->word == e->word);
            if (e->site.gate != NULL && e->site.bypass != NULL &&
                e->site.bypass != e->site.gate)
            {
                int expect_bypass = entry_should_bypass_osr_gate(e) && !e->linked;
                assert((e->gate_bypassed != 0) == expect_bypass);
            }
            else {
                assert(!e->gate_bypassed);
            }
            if (e->state != _PyTRACE_RECORDING) {
                assert(e->site.slot->count <= e->armed_count ||
                       (e->state == _PyTRACE_COUNTING &&
                        e->site.slot->count <= e->threshold));
            }
        }
    }
    if (unit != NULL) {
        assert(unit->nlinked_traces == linked_count);
    }
}
#endif

/* The backedge OSR site patch */

static void
link_trace(_PyTraceEntry *entry)
{
    assert(entry->trace != NULL && !entry->linked && entry->site.jump != NULL);
    assert(entry->site.gate != NULL && entry->site.trampoline != NULL);
    if (entry->gate_bypassed) {
        _PyJitTarget_RestoreOsrGate(entry->site.gate, &entry->saved_osr);
        entry->gate_bypassed = 0;
    }
    /* Trace memory is in the JIT's reservation, as the unit is */
    if (_PyJitTarget_LinkOsrSite(entry->site.jump, entry->site.gate,
                                 entry->site.trampoline,
                                 entry->trace->entry) < 0) {
        Py_FatalError("trace manager: OSR site cannot be linked");
    }
    entry->linked = 1;
    /* Frameless leaf_entry loops do not dispatch OSR trace sites: increment
     * unit->nlinked_traces and republish exec so exec->jit_leaf_entry is
     * derived as NULL while unit->leaf_entry stays immutable. */
    if (entry->exec != NULL) {
        if (entry->exec->jit_unit != NULL) {
            assert(entry->exec->jit_unit->nlinked_traces < UINT16_MAX);
            entry->exec->jit_unit->nlinked_traces++;
        }
        _PyJit_RepublishExec(entry->exec);
    }
}

static void
unlink_jump(_PyTraceEntry *entry)
{
    if (!entry->linked) {
        return;
    }
    assert(entry->site.gate != NULL && entry->site.jump != NULL);
    _PyJitTarget_UnlinkOsrSite(entry->site.jump, entry->site.gate,
                               &entry->saved_osr);
    entry->linked = 0;
    if (entry->exec != NULL) {
        if (entry->exec->jit_unit != NULL) {
            assert(entry->exec->jit_unit->nlinked_traces > 0);
            entry->exec->jit_unit->nlinked_traces--;
        }
        _PyJit_RepublishExec(entry->exec);
    }
}

static void
unlink_method_exits_for_exec(_PyCodeExec *exec)
{
    _PyTraceEntry *e;
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        for (_PyTrace *tr = e->trace; tr != NULL;
             tr = (tr == e->trace) ? tr->sides : tr->next_side)
        {
            _PyCompiledTrace *ct = (_PyCompiledTrace *)tr;
            for (uint32_t ex = 0; ex < ct->nexits; ex++) {
                if (ct->exits[ex].link == NULL &&
                    ct->exits[ex].fast_link.start != NULL)
                {
                    _PyTraceTarget_UnlinkExit(ct, ex);
                }
            }
        }
    }
}

void
_PyTrace_UnlinkMethodExits(PyInterpreterState *interp, _PyCodeExec *exec)
{
    if (interp == NULL || interp->ceval.trace == NULL || exec == NULL) {
        return;
    }
    unlink_method_exits_for_exec(exec);
}

/* Recording abort delegation (policy in Python/jit/trace/policy.c) */

void
_PyTrace_Abort(PyInterpreterState *interp, _PyTraceEntry *entry,
               _PyTraceStatus cause, _PyCodeExec *residual)
{
    _PyTracePolicy_OnRootAbort(_PyTrace_ManagerOf(interp), entry, cause, residual);
    _PyTrace_VerifyOsrState(interp, entry->exec);
}

/* Installation and unlinking */

int
_PyTrace_Install(PyInterpreterState *interp, _PyTraceEntry *entry, _PyTrace *trace)
{
    assert(entry->state == _PyTRACE_RECORDING && entry->trace == NULL);
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    size_t cb = _PyTrace_OwnCodeBytes((_PyCompiledTrace *)trace);
    if (_PyTracePolicy_GlobalBudgetFull(mgr, cb)) {
        trace->free(trace);
        if (mgr->code_budget == 0) {
            _PyTrace_SetState(entry, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
            _PyTrace_Arm(entry, INT32_MAX);
        }
        else {
            entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
            _PyTrace_SetState(entry, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
            _PyTrace_ArmEntry(entry);
        }
        _PyTrace_VerifyOsrState(interp, entry->exec);
        return -1;
    }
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
    trace->mat_frames = 0;
    trace->method_links = 0;
    trace->side_eligible_exits = 0;
    trace->evict_epoch = ++mgr->evict_epoch;
    _PyList_InsertHead(&mgr->active_roots, &trace->active_node);
    trace->tree_code_bytes = cb;
    _PyTrace_NoteCodeBytes(mgr, cb);
    mgr->roots_compiled++;
    entry->tree++;
    entry->return_aborts = 0;
    _PyTracePolicy_ArmExits(mgr, (_PyCompiledTrace *)trace);
    _PyTracePolicy_OnRootInstalled(mgr, trace);
    entry->trace = trace;
    _PyTrace_SetState(entry, _PyTRACE_COMPILED, _PyTRACE_BL_NONE);
    if (entry->site.jump != NULL) {
        link_trace(entry);
    }
    _PyTrace_ArmEntry(entry);
    _PyTrace_VerifyOsrState(interp, entry->exec);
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
    _PyTracePolicy_OnTreeUnlinked(mgr, entry->trace, cause);
    unlink_jump(entry);
    unlink_tree(mgr, entry->trace);
    _PyTrace *trace = entry->trace;
    entry->trace = NULL;
    _PyTrace_SetState(entry, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
    dead_push(mgr, trace);
    _PyTrace_ArmEntry(entry);
    _PyTrace_VerifyOsrState(interp, entry->exec);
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
            if (entry->armed_count > 0 && entry->armed_count < INT32_MAX) {
                uint32_t took = (uint32_t)entry->armed_count;
                entry->window_backedges = (UINT32_MAX - entry->window_backedges < took)
                    ? UINT32_MAX : (entry->window_backedges + took);
            }
            uint32_t seen_entries = slot->entries;
            slot->entries = 0;
            entry->window_entries = (UINT32_MAX - entry->window_entries < seen_entries)
                ? UINT32_MAX : (entry->window_entries + seen_entries);
            _PyTrace_DrainDead(interp);
            _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
            if (!_PyTracePolicy_CanAdmitRoot(interp, mgr, entry, frame, target)) {
                return _PyTRACE_RESUME;
            }
            /* A trace inlines the in-place calls that a PEP 523 hook
             * forbids */
            if (!_PyInterpreterState_CallsHooked(interp) &&
                _PyTrace_StartRecording(tstate, frame, target, slot->word) == 0) {
                _PyTrace_SetState(entry, _PyTRACE_RECORDING, _PyTRACE_BL_NONE);
                _PyTrace_ArmEntry(entry);
                _PyTrace_VerifyOsrState(interp, entry->exec);
                return _PyTRACE_RECORD;
            }
            _PyTrace_Abort(interp, entry, _PyTrace_ABORT_DECLINED, NULL);
            return _PyTRACE_RESUME;
        }
        case _PyTRACE_COMPILED:
            /* The slot ran out while the trace is linked (it counts
             * entries from the copy: 2**31 of them) */
            _PyTrace_ArmEntry(entry);
            *trace = entry->trace;
            return _PyTRACE_ENTER;
        case _PyTRACE_RECORDING:
            _PyTrace_ArmEntry(entry);
            return _PyTRACE_RESUME;
        case _PyTRACE_BLACKLISTED: {
            switch ((_PyTraceBlacklistState)entry->blacklist_state) {
                case _PyTRACE_BL_COOLDOWN_THRASH: {
                    /* Thrash exponential-backoff cooldown expired: re-enter
                     * admission so phase-change loops can recover while
                     * retaining temp_resamples for continued backoff if thrash
                     * recurs. */
                    _PyTrace_DrainDead(interp);
                    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
                    _PyTrace_SetState(entry, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
                    entry->reject_reason = _PyTRACE_REJECT_NONE;
                    entry->short_trip_probing = 0;
                    entry->threshold = mgr->t_loop;
                    entry->window_backedges = 0;
                    entry->window_entries = 0;
                    if (entry->site.slot != NULL) {
                        entry->site.slot->entries = 0;
                    }
                    if (!_PyTracePolicy_CanAdmitRoot(interp, mgr, entry,
                                                     frame, target))
                    {
                        return _PyTRACE_RESUME;
                    }
                    if (!_PyInterpreterState_CallsHooked(interp) &&
                        _PyTrace_StartRecording(tstate, frame, target,
                                                slot->word) == 0)
                    {
                        _PyTrace_SetState(entry, _PyTRACE_RECORDING,
                                          _PyTRACE_BL_NONE);
                        _PyTrace_ArmEntry(entry);
                        _PyTrace_VerifyOsrState(interp, entry->exec);
                        return _PyTRACE_RECORD;
                    }
                    _PyTrace_Abort(interp, entry, _PyTrace_ABORT_DECLINED, NULL);
                    return _PyTRACE_RESUME;
                }
                case _PyTRACE_BL_COOLDOWN_SHORT_TRIP: {
                    _PyTrace_DrainDead(interp);
                    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
                    if (_PyTracePolicy_TryRecoverShortTrip(interp, mgr, entry,
                                                           frame, target))
                    {
                        if (!_PyTracePolicy_CanAdmitRoot(interp, mgr, entry,
                                                         frame, target)) {
                            return _PyTRACE_RESUME;
                        }
                        if (!_PyInterpreterState_CallsHooked(interp) &&
                            _PyTrace_StartRecording(tstate, frame, target,
                                                    slot->word) == 0)
                        {
                            _PyTrace_SetState(entry, _PyTRACE_RECORDING,
                                              _PyTRACE_BL_NONE);
                            _PyTrace_ArmEntry(entry);
                            _PyTrace_VerifyOsrState(interp, entry->exec);
                            return _PyTRACE_RECORD;
                        }
                        _PyTrace_Abort(interp, entry, _PyTrace_ABORT_DECLINED,
                                       NULL);
                        return _PyTRACE_RESUME;
                    }
                    return _PyTRACE_RESUME;
                }
                case _PyTRACE_BL_RETURN_REPRIEVE:
                case _PyTRACE_BL_OBSERVED_PAUSED:
                case _PyTRACE_BL_PERM:
                    _PyTrace_ArmEntry(entry);
                    return _PyTRACE_RESUME;
                case _PyTRACE_BL_NONE:
                    break;
            }
            Py_UNREACHABLE();
        }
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
    unlink_method_exits_for_exec(exec);
    if (exec->jit_unit != NULL) {
        exec->jit_unit->nlinked_traces = 0;
    }
    _PyTraceEntry *e;
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        e->site = (_PyTraceSite){0};
        e->linked = 0;
        e->gate_bypassed = 0;
    }
    /* 2. Bind each OSR site of the newly published unit. */
    for (uint32_t i = 0; i < nsites; i++) {
        if (sites[i].slot == NULL || sites[i].gate == NULL ||
            sites[i].bypass == NULL || sites[i].bypass == sites[i].gate)
        {
            continue;
        }
        if (!_PyTracePolicy_IsEnabled(mgr)) {
            /* Slots stay armed at their largest count; bypass the dead
             * backedge counter while preserving eval-breaker polling. */
            sites[i].slot->count = INT32_MAX;
            if (_PyJitTarget_BypassOsrGate(sites[i].gate,
                                           sites[i].bypass) < 0)
            {
                /* Pre-write failure leaves the gate intact; slot->count
                 * stays at INT32_MAX so the OSR gate remains inert. */
                sites[i].slot->count = INT32_MAX;
            }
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
        if (mgr->mode == _PyTRACE_ON && mgr->use_heat_gate &&
            (entry->site.mj_loop_flags & _PyJIT_OSR_LOOP_OPT_BUFFER) != 0)
        {
            if (entry->trace != NULL) {
                _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_SUPERSEDED);
            }
            _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
            entry->reject_reason = _PyTRACE_REJECT_SEMANTIC_BARRIER;
            entry->short_trip_probing = 0;
        }
        else if (entry->trace != NULL &&
                 mgr->mode == _PyTRACE_ON &&
                 !_PyTracePolicy_AcceptFramelessInlineL3(
                     entry,
                     (uint32_t)entry->trace->l3_trace_frames,
                     (uint32_t)entry->trace->l3_residual_calls))
        {
            _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_SUPERSEDED);
            _PyTracePolicy_OnRootUnprofitable(interp, entry);
        }
        else if (entry->trace != NULL) {
            link_trace(entry);
        }
        else if (mgr->mode == _PyTRACE_ON && mgr->use_heat_gate) {
            uint32_t hdr = entry->header;
            if (hdr == UINT32_MAX && entry->word < exec->nwords) {
                int tgt = _PyIR_StaticTarget(exec->words, entry->word);
                if (tgt >= 0) {
                    hdr = (uint32_t)tgt;
                }
            }
            if (hdr != UINT32_MAX &&
                _PyTracePolicy_LoopStaticallyDeclined(interp, exec, hdr,
                                                      entry->word))
            {
                entry->header = hdr;
                _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
                entry->reject_reason = _PyTRACE_REJECT_UNSUPPORTED;
                entry->short_trip_probing = 0;
            }
        }
        _PyTrace_ArmEntry(entry);
    }
    /* 3. Withdraw any trace whose backedge no longer has a site in the new unit. */
    _Py_DLIST_FOR_EACH(e, exec->trace_entries, code_next) {
        assert(e->exec == exec);
        if (e->trace != NULL && e->site.jump == NULL) {
            _PyTrace_Unlink(interp, e, _PyTRACE_UNLINK_SUPERSEDED);
        }
    }
    _PyTrace_VerifyOsrState(interp, exec);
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
            _PyTrace_Unlink(interp, e, _PyTRACE_UNLINK_ROOT_OBSERVED);
        }
    }
    unlink_inlined_users(interp, mgr, exec->words, _PyTRACE_UNLINK_INLINED_OBSERVED);
}

void
_PyTrace_CodeUnobserved(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL || mgr->buckets == NULL) {
        return;
    }
    for (Py_ssize_t i = 0; i < mgr->nbuckets; i++) {
        for (_PyTraceEntry *e = mgr->buckets[i]; e != NULL; e = e->next) {
            if (((e->state == _PyTRACE_BLACKLISTED &&
                  e->blacklist_state == _PyTRACE_BL_OBSERVED_PAUSED) ||
                 e->observed_aborted) &&
                e->trace == NULL)
            {
                e->observed_aborted = 0;
                e->aborts = 0;
                e->return_aborts = 0;
                e->reject_reason = _PyTRACE_REJECT_NONE;
                e->temp_resamples = 0;
                e->short_trip_probing = 0;
                e->threshold = mgr->t_loop;
                _PyTrace_SetState(e, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
                _PyTrace_ArmEntry(e);
                _PyTrace_VerifyOsrState(interp, e->exec);
            }
        }
    }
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
        _PyTrace_DumpSummary(_PyJitLog_Sink(interp), mgr);
        _PyTracePolicy_DumpRetirements(_PyJitLog_Sink(interp), mgr);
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
    _PyTracePolicy_Fini(mgr);
    slabs_free_all(mgr);
    PyMem_RawFree(mgr);
}

/* ---- Opaque manager accessors ---- */

void
_PyTrace_NoteExitLinked(_PyTraceManager *mgr)
{
    mgr->exits_linked++;
}

void
_PyTrace_NoteSideInlined(_PyTraceManager *mgr)
{
    mgr->side_inlined++;
}

_PyTraceTestArmed *
_PyTrace_TestArmed(_PyTraceManager *mgr)
{
    return &mgr->test_armed;
}

int
_PyTrace_Mode(const _PyTraceManager *mgr)
{
    return mgr != NULL ? mgr->mode : 0;
}

void
_PyTrace_GetInfo(const _PyTraceManager *mgr, int *mode,
                 int32_t *t_loop, Py_ssize_t *dead)
{
    if (mgr == NULL) {
        if (mode != NULL) {
            *mode = 0;
        }
        if (t_loop != NULL) {
            *t_loop = 0;
        }
        if (dead != NULL) {
            *dead = 0;
        }
        return;
    }
    if (mode != NULL) {
        *mode = mgr->mode;
    }
    if (t_loop != NULL) {
        *t_loop = mgr->t_loop;
    }
    if (dead != NULL) {
        Py_ssize_t n = 0;
        for (const _PyTrace *t = mgr->dead; t != NULL; t = t->older) {
            n++;
        }
        *dead = n;
    }
}

void
_PyTrace_GetSideStats(const _PyTraceManager *mgr,
                      uint64_t *exits_to_copy,
                      uint64_t *exits_linked,
                      uint64_t *sides_installed,
                      uint64_t *side_inlined)
{
    if (mgr == NULL) {
        if (exits_to_copy != NULL) {
            *exits_to_copy = 0;
        }
        if (exits_linked != NULL) {
            *exits_linked = 0;
        }
        if (sides_installed != NULL) {
            *sides_installed = 0;
        }
        if (side_inlined != NULL) {
            *side_inlined = 0;
        }
        return;
    }
    if (exits_to_copy != NULL) {
        *exits_to_copy = mgr->exits_to_copy;
    }
    if (exits_linked != NULL) {
        *exits_linked = mgr->exits_linked;
    }
    if (sides_installed != NULL) {
        *sides_installed = mgr->sides_installed;
    }
    if (side_inlined != NULL) {
        *side_inlined = mgr->side_inlined;
    }
}

uint64_t
_PyTrace_GetAbortCount(const _PyTraceManager *mgr, int cause)
{
    if (mgr == NULL || cause < 0 || cause >= _PyTrace_STATUS_COUNT) {
        return 0;
    }
    return mgr->aborts[cause];
}

_PyTraceEntry *
_PyTrace_FindBestLinked(PyInterpreterState *interp, _PyCodeExec *exec)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL) {
        return NULL;
    }
    _PyTraceEntry *best = NULL;
    uint64_t best_iters = 0;
    for (Py_ssize_t i = 0; i < mgr->nbuckets; i++) {
        for (_PyTraceEntry *e = mgr->buckets[i]; e != NULL; e = e->next) {
            if (e->exec != exec || e->trace == NULL || !e->linked) {
                continue;
            }
            const _PyCompiledTrace *ct = (const _PyCompiledTrace *)e->trace;
            uint64_t iters = (ct->iterations != NULL)
                ? (uint64_t)(uint32_t)ct->iterations->count : 0;
            if (best == NULL ||
                iters > best_iters ||
                (iters == best_iters && e->word < best->word))
            {
                best = e;
                best_iters = iters;
            }
        }
    }
    return best;
}

int
_PyTrace_ForEachEntry(PyInterpreterState *interp, _PyCodeExec *exec,
                      _PyTraceEntryVisitFn visit, void *ctx)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL || visit == NULL) {
        return 0;
    }
    for (Py_ssize_t i = 0; i < mgr->nbuckets; i++) {
        for (_PyTraceEntry *e = mgr->buckets[i]; e != NULL; e = e->next) {
            if (e->exec != exec) {
                continue;
            }
            int rc = visit(e, ctx);
            if (rc != 0) {
                return rc;
            }
        }
    }
    return 0;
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
