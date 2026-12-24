/*
 * Canonical saturating frame-slot bitset (JitSlotSet), strong frame-slot
 * handle (JitSlot), and unified instruction effect summary (JitInsEffects)
 * shared across Method and Trace IR analyses.
 *
 * JitSlotSet tracks Frame.slots[0..127] exactly and saturates conservatively
 * for any slot >= 128 or wildcard/raw-memory write so analyses never silently
 * drop high slots. _PyJitIR_SummarizeIns() (implemented in ir/analysis.c) is
 * the single effect summary over _PyJitIR instructions, deriving frame-slot
 * reads/writes, heap write classes, reentry, deallocation, and finalizer-drain
 * effects uniformly from JitCloseMode and the op schema.
 */

#ifndef Py_JIT_IR_API_EFFECTS_H
#define Py_JIT_IR_API_EFFECTS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdint.h>
#include "jit_ir.h"

#define _PyJIT_SLOTSET_MAX_EXACT 128u

/* Strong frame-slot handle so raw integers cannot be shifted into 64-bit
 * masks or mixed with block or template-slot indices. */
#ifndef _PyJIT_SLOT_TYPE_DEFINED
#define _PyJIT_SLOT_TYPE_DEFINED
typedef struct {
    uint16_t v;
} JitSlot;

static_assert(sizeof(JitSlot) == sizeof(uint16_t),
              "JitSlot must remain a zero-cost 16-bit register handle");

#define JIT_SLOT_INVALID ((JitSlot){UINT16_MAX})

static inline JitSlot
jit_slot(uint16_t v)
{
    JitSlot s = {v};
    return s;
}

static inline int
jit_slot_is_valid(JitSlot s)
{
    return s.v != UINT16_MAX;
}

static inline JitSlot
jit_slot_from_int(int slot)
{
    if (slot < 0 || slot >= (int)UINT16_MAX) {
        return JIT_SLOT_INVALID;
    }
    return jit_slot((uint16_t)slot);
}
#endif

/* Saturating frame-slot set.
 * Tracks exact membership for slots 0..127 (lo: 0..63, hi: 64..127).
 * Any slot outside [0, 128) or wildcard write sets `saturated = 1`
 * ("may contain any slot"), eliminating silent drops on slots >= 64. */
typedef struct {
    uint64_t lo;
    uint64_t hi;
    uint8_t  saturated;
} JitSlotSet;

static inline JitSlotSet
jit_slotset_empty(void)
{
    JitSlotSet s = {0, 0, 0};
    return s;
}

static inline JitSlotSet
jit_slotset_all(void)
{
    JitSlotSet s = {~UINT64_C(0), ~UINT64_C(0), 1};
    return s;
}

static inline JitSlotSet
jit_slotset_from_nfixed(int nfixed)
{
    if (nfixed <= 0) {
        return jit_slotset_empty();
    }
    if (nfixed < 64) {
        JitSlotSet s = {(UINT64_C(1) << nfixed) - UINT64_C(1), 0, 0};
        return s;
    }
    if (nfixed == 64) {
        JitSlotSet s = {~UINT64_C(0), 0, 0};
        return s;
    }
    if (nfixed < 128) {
        JitSlotSet s = {~UINT64_C(0), (UINT64_C(1) << (nfixed - 64)) - UINT64_C(1), 0};
        return s;
    }
    if (nfixed == 128) {
        JitSlotSet s = {~UINT64_C(0), ~UINT64_C(0), 0};
        return s;
    }
    return jit_slotset_all();
}

static inline void
jit_slotset_add(JitSlotSet *s, JitSlot slot)
{
    if (s->saturated) {
        return;
    }
    if (slot.v >= _PyJIT_SLOTSET_MAX_EXACT) {
        s->lo = ~UINT64_C(0);
        s->hi = ~UINT64_C(0);
        s->saturated = 1;
    }
    else if (slot.v < 64u) {
        s->lo |= UINT64_C(1) << slot.v;
    }
    else {
        s->hi |= UINT64_C(1) << (slot.v - 64u);
    }
}

static inline void
jit_slotset_add_i64(JitSlotSet *s, int64_t slot)
{
    if (slot < 0 || slot >= (int64_t)_PyJIT_SLOTSET_MAX_EXACT) {
        s->lo = ~UINT64_C(0);
        s->hi = ~UINT64_C(0);
        s->saturated = 1;
        return;
    }
    jit_slotset_add(s, jit_slot((uint16_t)slot));
}

static inline void
jit_slotset_clear(JitSlotSet *s, JitSlot slot)
{
    if (s->saturated || slot.v >= _PyJIT_SLOTSET_MAX_EXACT) {
        return;
    }
    if (slot.v < 64u) {
        s->lo &= ~(UINT64_C(1) << slot.v);
    }
    else {
        s->hi &= ~(UINT64_C(1) << (slot.v - 64u));
    }
}

static inline int
jit_slotset_contains(const JitSlotSet *s, JitSlot slot)
{
    if (s->saturated || !jit_slot_is_valid(slot)) {
        return 1;
    }
    if (slot.v < 64u) {
        return (s->lo & (UINT64_C(1) << slot.v)) != 0;
    }
    if (slot.v < _PyJIT_SLOTSET_MAX_EXACT) {
        return (s->hi & (UINT64_C(1) << (slot.v - 64u))) != 0;
    }
    return 0;
}

static inline int
jit_slotset_is_all(const JitSlotSet *s)
{
    return s->saturated != 0;
}

static inline int
jit_slotset_is_empty(const JitSlotSet *s)
{
    return !s->saturated && (s->lo | s->hi) == 0;
}

static inline void
jit_slotset_union(JitSlotSet *dst, const JitSlotSet *src)
{
    if (src->saturated) {
        dst->lo = ~UINT64_C(0);
        dst->hi = ~UINT64_C(0);
        dst->saturated = 1;
    }
    else if (!dst->saturated) {
        dst->lo |= src->lo;
        dst->hi |= src->hi;
    }
}

static inline void
jit_slotset_intersect(JitSlotSet *dst, const JitSlotSet *src)
{
    if (dst->saturated) {
        *dst = *src;
    }
    else if (!src->saturated) {
        dst->lo &= src->lo;
        dst->hi &= src->hi;
    }
}

static inline int
jit_slotset_eq(const JitSlotSet *a, const JitSlotSet *b)
{
    return a->lo == b->lo && a->hi == b->hi && a->saturated == b->saturated;
}

static inline uint64_t
jit_slotset_lo_mask(const JitSlotSet *s)
{
    return s->saturated ? ~UINT64_C(0) : s->lo;
}

/* Unified instruction frame-visibility, heap, and reentry effect summary. */
typedef struct {
    JitSlotSet reads;
    JitSlotSet writes;
    uint16_t   flags;             /* _PyJitInsnEffectFlags bitmask */
    uint8_t    heap_writes;       /* _PyJitHeapClass bitmask */
    uint8_t    observes_frame;    /* may_exit || (_PyJIT_IEFF_READS_FRAME) */
    uint8_t    writes_frame;      /* (_PyJIT_IEFF_WRITES_FRAME) != 0 */
    uint8_t    may_run_python;    /* (_PyJIT_IEFF_RUNS_PYTHON) != 0 */
    uint8_t    may_dealloc;       /* may invoke C tp_dealloc (refines own.Close) */
    uint8_t    may_exit;          /* ins->snap != _PyJIT_NO_SNAP */
    uint8_t    drains_finalizers; /* may drain finalizer queue (refines own.Close) */
} JitInsEffects;

/* Compute unified frame-slot, heap, reentry, deallocation, and drain effects
 * for `ins`. Optional `ir` enables exact Frame.slots indexing and pointer
 * provenance refinement; raw memory stores that may touch frame slots always
 * saturate `out->writes` to jit_slotset_all(). */
PyAPI_FUNC(void) _PyJitIR_SummarizeIns(const _PyJitIR *ir,
                                       const _PyJitIns *ins,
                                       JitInsEffects *out);

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_EFFECTS_H */
