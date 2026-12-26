/*
 * Trace refcount simplification (_PyTracePass_Refcount), running after
 * allocation sinking (sink.c) and before dead-code elimination (dce.c) in
 * passes/pass.c using ROOTS, FACTS, USES, and WRITES.
 *
 * Eliminates own.Dup, own.Close, and trace.Phi operations on uncounted
 * values, and cancels matched own.Dup / own.Close pairs in two forward sweeps
 * when WRITES and owned_slot_map prove the value stays alive across the span
 * in O(n log n) time. Dead duplicates left behind are erased by dce.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* Open-addressed table recording ALL OWNED frame.LoadSlot positions per
 * (frame, slot), stored in ascending instruction order in a flat array so
 * borrow_holds() never misses a later owned load (e.g. inside the loop body
 * of a peeled trace after an earlier owned load in the peel). */
typedef struct {
    _PyJitRef frame;
    int64_t slot;
    uint32_t start;
    uint32_t len;
    uint8_t used;
} owned_slot_entry;

typedef struct {
    owned_slot_entry *entries;
    uint32_t *positions;
    uint32_t cap;
} owned_slot_map;

static uint32_t
owned_slot_hash(_PyJitRef frame, int64_t slot)
{
    uint64_t h = ((uint64_t)frame * 0x9E3779B97F4A7C15ULL) ^ (uint64_t)slot;
    h *= 0x100000001B3ULL;
    return (uint32_t)(h ^ (h >> 29));
}

static inline int
is_owned_frame_slot_load(const _PyJitIns *ins)
{
    return ins->op == _PyJIT_OP_frame_LoadSlot &&
           ins->own == _PyJIT_OWN_OWNED &&
           ins->nargs == 1;
}

static int
owned_slots_build(owned_slot_map *m, const _PyTracePass *p)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    _PyJitZone *zone = _PyJitIR_Zone(ir);
    uint32_t count = 0;
    _PyTracePass_ForIns(p, k) {
        count += is_owned_frame_slot_load(&sp.ins[k]);
    }
    m->entries = NULL;
    m->positions = NULL;
    m->cap = 0;
    if (count == 0) {
        return 0;
    }
    uint32_t cap = 16;
    while (cap < count * 2) {
        cap *= 2;
    }
    m->entries = _PyJitZone_Alloc(zone, cap * sizeof(owned_slot_entry));
    m->positions = _PyJitZone_Alloc(zone, count * sizeof(uint32_t));
    if (m->entries == NULL || m->positions == NULL) {
        return -1;
    }
    memset(m->entries, 0, cap * sizeof(owned_slot_entry));
    m->cap = cap;
    /* Pass 1: count occurrences per (frame, slot). */
    _PyTracePass_ForIns(p, k) {
        if (!is_owned_frame_slot_load(&sp.ins[k])) {
            continue;
        }
        _PyJitV_frame_LoadSlot ld = _PyJitV_frame_LoadSlot_sp(sp, k);
        uint32_t h = owned_slot_hash(ld.frame, ld.slot) & (cap - 1);
        while (m->entries[h].used &&
               (m->entries[h].frame != ld.frame || m->entries[h].slot != ld.slot)) {
            h = (h + 1) & (cap - 1);
        }
        if (!m->entries[h].used) {
            m->entries[h] = (owned_slot_entry){ld.frame, ld.slot, 0, 1, 1};
        }
        else {
            m->entries[h].len++;
        }
    }
    /* Compute prefix sums into start, resetting len to 0 as a write cursor. */
    uint32_t offset = 0;
    for (uint32_t h = 0; h < cap; h++) {
        if (m->entries[h].used) {
            uint32_t n = m->entries[h].len;
            m->entries[h].start = offset;
            m->entries[h].len = 0;
            offset += n;
        }
    }
    /* Pass 2: populate sorted positions per (frame, slot). */
    _PyTracePass_ForIns(p, k) {
        if (!is_owned_frame_slot_load(&sp.ins[k])) {
            continue;
        }
        _PyJitV_frame_LoadSlot ld = _PyJitV_frame_LoadSlot_sp(sp, k);
        uint32_t h = owned_slot_hash(ld.frame, ld.slot) & (cap - 1);
        while (m->entries[h].frame != ld.frame || m->entries[h].slot != ld.slot) {
            h = (h + 1) & (cap - 1);
        }
        owned_slot_entry *e = &m->entries[h];
        m->positions[e->start + e->len++] = k;
    }
    return 0;
}

static int
owned_slot_taken(const owned_slot_map *m, _PyJitRef frame, int64_t slot,
                 uint32_t v, uint32_t to, uint32_t loop)
{
    _PyTrace_Work.queries++;
    if (m->cap == 0) {
        return 0;
    }
    uint32_t h = owned_slot_hash(frame, slot) & (m->cap - 1);
    while (m->entries[h].used) {
        if (m->entries[h].frame == frame && m->entries[h].slot == slot) {
            const uint32_t *pos = m->positions + m->entries[h].start;
            uint32_t len = m->entries[h].len;
            /* Binary search for the first owned load strictly after v. */
            uint32_t lo = 0, hi = len;
            while (lo < hi) {
                uint32_t mid = lo + (hi - lo) / 2;
                if (pos[mid] <= v) {
                    lo = mid + 1;
                }
                else {
                    hi = mid;
                }
            }
            if (lo < len && pos[lo] < to) {
                return 1;
            }
            /* If the span crosses trace.Loop, any owned load in the loop body
             * executes on subsequent iterations before reaching `to` again. */
            if (loop != UINT32_MAX && v < loop && to >= loop &&
                len > 0 && pos[len - 1] >= loop)
            {
                return 1;
            }
            return 0;
        }
        h = (h + 1) & (m->cap - 1);
    }
    return 0;
}

/* Whether a live trace.Const (pointer or borrowed word) stays alive across
 * (from, to): no non-erased instruction strictly between from and to can
 * release any object or run Python/GC. */
static int
const_holds(const _PyTracePass *p, uint32_t from, uint32_t to)
{
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    uint32_t loop = _PyTracePass_Loop(p);
    uint32_t end = to;
    if (loop != UINT32_MAX && from < loop && to >= loop) {
        end = sp.n;
    }
    for (uint32_t j = from + 1; j < end; j++) {
        if (!_PyJitRw_IsErased(rw, j) &&
            sp.ins[j].op != _PyJIT_OP_own_DrainFence &&
            _PyJitOp_MayRelease(sp.ins[j].op))
        {
            return 0;
        }
    }
    return 1;
}

static inline int
ins_moves_frame_homes(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    return info->dead_frame != 0 ||
           _PyJitOp_TransfersCallHomes(ins->op) ||
           ins->op == _PyJIT_OP_own_ReleaseCallable ||
           ins->op == _PyJIT_OP_own_RetireSources ||
           ins->op == _PyJIT_OP_own_RetireFailedArgs ||
           ins->op == _PyJIT_OP_own_RetireFailedHeldEx ||
           ins->op == _PyJIT_OP_own_RetireFailedOperand ||
           ins->op == _PyJIT_OP_own_RetireFailedCall ||
           ins->op == _PyJIT_OP_frame_RotateHomes;
}

/* Whether the borrow v stays alive and unwritten from its definition to
 * instruction to: each link of its keeper chain is a load of a field that
 * nothing may write in between, and the chain ends at the root frame, an
 * unretired pushed frame (new_frame), a kernel's argument, an uncounted
 * value, or an owner that nothing takes or moves in between */
static int
borrow_holds(_PyTracePass *p, const _PyTraceWrites *writes, const uint32_t *moves,
             const uint32_t *retired_at, const owned_slot_map *owned_slots,
             _PyJitRef v, uint32_t from, uint32_t to)
{
    /* RC borrow proofs depend on skip_home_keepers=1 (not _PyTracePass_Writes()'s
     * skip_home_keepers=0 table), paired with owned_slots for taken frame slots. */
    assert(writes->skip_home_keepers == 1);
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    uint32_t loop = _PyTracePass_Loop(p);
    for (int depth = 0; depth < 16; depth++) {
        const _PyJitIns *ins = &sp.ins[v];
        switch (ins->op) {
            case _PyJIT_OP_core_Frame:
            case _PyJIT_OP_trace_Arg:
                return 1;
            case _PyJIT_OP_core_Const:
                if (ins->rep == _PyJIT_REP_WORD &&
                    (ins->own == _PyJIT_OWN_UNCOUNTED ||
                     _PyJitFacts_Uncounted(_PyTracePass_Facts(p), v, from))) {
                    return 1;
                }
                return const_holds(p, from, to);
            case _PyJIT_OP_val_AsObject:
                v = _PyJitV_val_AsObject_sp(sp, v).v;
                continue;
            case _PyJIT_OP_val_FromObject:
                v = _PyJitV_val_FromObject_sp(sp, v).o;
                continue;
            case _PyJIT_OP_obj_AddressAt:
                v = _PyJitV_obj_AddressAt_sp(sp, v).obj;
                continue;
        }
        if (_PyJit_Ops[ins->op].new_frame) {
            return retired_at[v] >= to &&
                   (loop == UINT32_MAX || (v < loop) == (to < loop));
        }
        if (ins->rep == _PyJIT_REP_WORD && (ins->own == _PyJIT_OWN_UNCOUNTED ||
                                              _PyJitFacts_Uncounted(_PyTracePass_Facts(p),
                                                                      v, from))) {
            return 1;
        }
        if (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_OWNED) {
            /* A cancelled/replaced owner (e.g. an erased own.Dup rewritten to
             * its source) no longer holds a count of its own; continue walking
             * the replacement's keeper chain instead. */
            _PyJitRef resolved = _PyJitRw_Resolve(rw, v);
            if (resolved != v) {
                v = resolved;
                continue;
            }
            /* A frame retirement, call-home binder, or own.ReleaseCallable in
             * between can close or move an owned frame-slot keeper without
             * naming its SSA value directly. */
            uint32_t move_start = v < from ? v : from;
            if (moves[to] != moves[move_start] ||
                (loop != UINT32_MAX && v < loop && to >= loop &&
                 moves[sp.n] != moves[loop])) {
                return 0;
            }
            _PyTraceUsesOf it;
            _PyTraceUseOf u;
            _PyTracePass_UsesOf(p, &it, v);
            while (_PyTracePass_NextUse(&it, &u)) {
                if (u.takes && u.ins > v &&
                    (u.ins < to ||
                     (loop != UINT32_MAX && v < loop && to >= loop &&
                      u.ins >= loop))) {
                    return 0;
                }
            }
            return 1;
        }
        _PyJitMemAccess ma;
        if (!_PyJitIR_MemAccess(ir, v, &ma) || ma.role != _PyJIT_MEM_LOAD) {
            return 0;
        }
        if (ma.kind == _PyJIT_MEMKIND_RAW &&
            ma.base < sp.n && sp.ins[ma.base].op == _PyJIT_OP_core_Slot) {
            return 1;
        }
        if (ins->op == _PyJIT_OP_frame_LoadSlot && ins->nargs == 1) {
            _PyTraceAccess a = _PyJitIR_Access(ir, v);
            if (owned_slot_taken(owned_slots, a.obj, a.at, v, to, loop)) {
                return 0;
            }
        }
        uint32_t start = v < from ? v : from;
        if (_PyTraceWrites_MemBetween(writes, &ma, v, start, to, loop,
                                      _PyJitRw_ErasedMask(rw)) != UINT32_MAX) {
            return 0;
        }
        v = ma.base;
    }
    return 0;
}

/* A pair d = own.Dup s ... own.Close d whose s holds in between: both go
 * and d becomes s.  A borrowed s holds while its keeper chain does.  An
 * owned s holds while nothing takes it and no retirement or binder may
 * close or move it from a frame's slot; no flush may have stored d, and a
 * snapshot home of d becomes a counted home of s (the commit's DUP),
 * since s keeps its one count where it is.  d has one consumer, the
 * close, nothing names it after the close, no continuation before it
 * disposes of it, and the pair lies on one side of the loop header. */
static int
cancel_pair(_PyTracePass *p, const _PyTraceWrites *writes, const uint32_t *moves,
            const uint32_t *retired_at, const owned_slot_map *owned_slots, uint32_t dup)
{
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    uint32_t loop = _PyTracePass_Loop(p);
    _PyJitRef s = _PyJitRw_Resolve(rw, _PyJitV_own_Dup_sp(sp, dup).value);
    const _PyJitIns *src = &sp.ins[s];
    if (src->rep != _PyJIT_REP_WORD ||
        (src->own != _PyJIT_OWN_BORROWED && src->own != _PyJIT_OWN_OWNED)) {
        return 0;
    }
    uint32_t close = UINT32_MAX;
    _PyTraceUsesOf it;
    _PyTraceUseOf u;
    _PyTracePass_UsesOf(p, &it, (_PyJitRef)dup);
    while (_PyTracePass_NextUse(&it, &u)) {
        if (u.ins <= dup || !u.takes) {
            continue;
        }
        if (sp.ins[u.ins].op != _PyJIT_OP_own_Close ||
            (close != UINT32_MAX && close != u.ins)) {
            return 0;
        }
        close = u.ins;
    }
    if (close == UINT32_MAX) {
        return 0;
    }
    _PyTracePass_UsesOf(p, &it, (_PyJitRef)dup);
    while (_PyTracePass_NextUse(&it, &u)) {
        if (u.ins <= dup) {
            continue;
        }
        /* A continuation there disposes of the duplicate itself; a frame
         * slot that a flush gave the duplicate's count holds it (committed)
         * where an owned source has its own; a flush stores words, so the
         * counted home that s would take there is not one it can store */
        if (u.ins > close ||
            u.role == _PyTRACE_USE_PAYLOAD || u.role == _PyTRACE_USE_CAPTURE ||
            (u.role == _PyTRACE_USE_COMMITTED && src->own == _PyJIT_OWN_OWNED) ||
            (u.role == _PyTRACE_USE_HOME && sp.ins[u.ins].op == _PyJIT_OP_trace_Flush)) {
            return 0;
        }
    }
    if (loop != UINT32_MAX && dup < loop && close > loop) {
        return 0;
    }
    /* A retirement or a binder in between may close or move an owner that a
     * frame's slot holds, which no use of it shows */
    if (src->own == _PyJIT_OWN_OWNED && moves[close] != moves[dup]) {
        return 0;
    }
    if (!borrow_holds(p, writes, moves, retired_at, owned_slots, s, dup, close)) {
        return 0;
    }
    _PyJitRw_Erase(rw, dup);
    _PyJitRw_Erase(rw, close);
    _PyJitRw_Replace(rw, (_PyJitRef)dup, s);
    return 1;
}

/* An own.Dup s whose value is later proven uncounted (e.g. a GlobalRead or
 * GetAttr followed by ExactBool / BothInlineInt / ExactNone, so no own.Close
 * was emitted): on the fast path the dup is a no-op, and on any guard exit
 * before the proof the snapshot stores s counted (RESTORE_DUP) while s stays
 * alive. */
static int
cancel_uncounted_dup(_PyTracePass *p, const _PyJitFacts *facts,
                     const _PyTraceWrites *writes, const uint32_t *moves,
                     const uint32_t *retired_at, const owned_slot_map *owned_slots,
                     uint32_t dup)
{
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    uint32_t loop = _PyTracePass_Loop(p);
    uint32_t u_from = _PyJitFacts_UncountedFrom(facts, (_PyJitRef)dup);
    if (u_from >= sp.n) {
        return 0;
    }
    _PyJitRef s = _PyJitRw_Resolve(rw, _PyJitV_own_Dup_sp(sp, dup).value);
    const _PyJitIns *src = &sp.ins[s];
    if (src->rep != _PyJIT_REP_WORD ||
        (src->own != _PyJIT_OWN_BORROWED && src->own != _PyJIT_OWN_OWNED)) {
        return 0;
    }
    uint32_t last_use = u_from;
    _PyTraceUsesOf it;
    _PyTraceUseOf u;
    _PyTracePass_UsesOf(p, &it, (_PyJitRef)dup);
    while (_PyTracePass_NextUse(&it, &u)) {
        if (u.ins <= dup) {
            continue;
        }
        if (u.takes ||
            u.role == _PyTRACE_USE_PAYLOAD || u.role == _PyTRACE_USE_CAPTURE ||
            u.role == _PyTRACE_USE_COMMITTED ||
            sp.ins[u.ins].op == _PyJIT_OP_trace_Flush ||
            sp.ins[u.ins].op == _PyJIT_OP_core_Phi) {
            return 0;
        }
        if (u.ins > last_use) {
            last_use = u.ins;
        }
    }
    if (loop != UINT32_MAX && (dup < loop) != (last_use < loop)) {
        return 0;
    }
    if (src->own == _PyJIT_OWN_OWNED && moves[last_use] != moves[dup]) {
        return 0;
    }
    if (!borrow_holds(p, writes, moves, retired_at, owned_slots, s, dup, last_use)) {
        return 0;
    }
    _PyJitRw_Erase(rw, dup);
    _PyJitRw_Replace(rw, (_PyJitRef)dup, s);
    return 1;
}

int
_PyTracePass_Refcount(_PyTracePass *p)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyTraceOptStats *stats = _PyTracePass_Stats(p);
    const _PyTraceRoots *roots = _PyTracePass_Roots(p);
    const _PyJitFacts *facts = _PyTracePass_Facts(p);
    if (roots == NULL || facts == NULL || _PyTracePass_DefUse(p) == NULL) {
        return -1;
    }
    /* _PyTracePass_Writes(p) builds WRITES with skip_home_keepers = 0 so load
     * CSE and forwarding treat trace.Flush and Python-reentrant calls as
     * Frame.slots writers. Refcount elision MUST NOT share that cached table:
     * it requires skip_home_keepers = 1 (matching trace/passes/verify.c) so
     * borrows of untouched Frame.slots survive flushes and keeps_homes calls,
     * guarded by owned_slots for any slot whose ownership was explicitly taken. */
    _PyTraceWrites writes_rc;
    owned_slot_map owned_slots;
    if (_PyTraceWrites_Build(&writes_rc, ir, roots, 1) < 0 ||
        owned_slots_build(&owned_slots, p) < 0) {
        return -1;
    }
    assert(writes_rc.skip_home_keepers == 1);
    assert(!_PyTracePass_HasAnalysis(p, _PyTRACE_AN_WRITES));
    _PyTracePass_ForIns(p, k) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_core_Phi && ins->rep == _PyJIT_REP_WORD) {
            _PyJitV_core_Phi phi = _PyJitV_core_Phi_sp(sp, k);
            if (phi.entry == phi.back && _PyJitFacts_Uncounted(facts, phi.entry, k)) {
                _PyJitRw_Erase(rw, k);
                _PyJitRw_Replace(rw, (_PyJitRef)k, phi.entry);
            }
            continue;
        }
        if (!_PyJitOp_IsRc(ins->op)) {
            continue;
        }
        _PyJitRef v = _PyJitRw_Resolve(rw, ins->op == _PyJIT_OP_own_Dup
                                           ? _PyJitV_own_Dup_sp(sp, k).value
                                           : _PyJitV_own_Close_sp(sp, k).value);
        if (_PyJitFacts_Uncounted(facts, v, k)) {
            _PyJitRw_Erase(rw, k);
            if (ins->op == _PyJIT_OP_own_Dup) {
                _PyJitRw_Replace(rw, (_PyJitRef)k, v);
                stats->dups++;
            }
            else {
                stats->closes++;
            }
        }
    }
    /* moves[k]: the retirements and binders before k;
     * retired_at[f]: the earliest dead_frame op retiring pushed frame f */
    _PyJitZone *zone = _PyJitIR_Zone(ir);
    uint32_t *moves = _PyJitZone_Alloc(zone, (sp.n + 1) * sizeof(uint32_t));
    uint32_t *retired_at = _PyJitZone_Alloc(zone, (sp.n + 1) * sizeof(uint32_t));
    if (moves == NULL || retired_at == NULL) {
        return -1;
    }
    memset(retired_at, 0xFF, (sp.n + 1) * sizeof(uint32_t));
    uint32_t nmoves = 0;
    _PyTracePass_ForIns(p, k) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        moves[k] = nmoves;
        nmoves += ins_moves_frame_homes(ins);
        if (info->dead_frame) {
            _PyJitRef f = _PyJitSpan_Operands(sp, ins)[info->dead_frame - 1];
            if (f < sp.n && retired_at[f] == UINT32_MAX) {
                retired_at[f] = k;
            }
        }
    }
    moves[sp.n] = nmoves;
    /* Walk forward so chained own.Dup(own.Dup(x)) cancels outside-in; repeat
     * once if any pair cancelled so newly erased own.Close instructions can
     * unblock enclosing trace.Const-keeper pairs. */
    for (int pass = 0; pass < 2; pass++) {
        uint32_t before_pairs = stats->pairs;
        uint32_t before_dups = stats->dups;
        _PyTracePass_ForIns(p, k) {
            if (_PyJitRw_IsErased(rw, k) || sp.ins[k].op != _PyJIT_OP_own_Dup) {
                continue;
            }
            if (cancel_pair(p, &writes_rc, moves, retired_at, &owned_slots, k)) {
                stats->pairs++;
            }
            else if (cancel_uncounted_dup(p, facts, &writes_rc, moves, retired_at,
                                          &owned_slots, k)) {
                stats->dups++;
            }
        }
        if (stats->pairs == before_pairs && stats->dups == before_dups) {
            break;
        }
    }
    /* Confirm RC never populated or mixed in _PyTracePass_Writes()'s
     * skip_home_keepers = 0 cache. */
    assert(!_PyTracePass_HasAnalysis(p, _PyTRACE_AN_WRITES));
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
