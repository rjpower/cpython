/* Single-source frame-slot bitset (MJSlotSet) and instruction/terminator
 * frame-effect query API (MJEffects) for the method JIT.
 *
 * Included via internal.h so codegen.c and all passes/{opt,dom,licm,rc,verify}.c
 * share one authoritative definition of slot-set saturation and frame-slot
 * observation/mutation semantics (A1, Opus B2, P0-16, P1-10). */

#ifndef Py_METHOD_JIT_EFFECTS_H
#define Py_METHOD_JIT_EFFECTS_H

#include "jit_ir.h"
#include "jit_method_target.h"
#include "policy.h"

#ifdef _PY_JIT_SUPPORTED

/* Saturating frame-slot set (Opus B2).
 * Tracks exact membership for slots 0..127 (lo: 0..63, hi: 64..127).
 * Any slot outside [0, 128) or wildcard write saturates (`saturated = 1`),
 * meaning "may contain ANY slot" — eliminating silent drops on slots >= 64. */
typedef struct {
    uint64_t lo;
    uint64_t hi;
    uint8_t  saturated;
} MJSlotSet;

static inline MJSlotSet
mj_slotset_empty(void)
{
    MJSlotSet s = {0, 0, 0};
    return s;
}

static inline MJSlotSet
mj_slotset_all(void)
{
    MJSlotSet s = {~UINT64_C(0), ~UINT64_C(0), 1};
    return s;
}

static inline MJSlotSet
mj_slotset_from_nfixed(int nfixed)
{
    if (nfixed <= 0) {
        return mj_slotset_empty();
    }
    if (nfixed < 64) {
        MJSlotSet s = {(UINT64_C(1) << nfixed) - UINT64_C(1), 0, 0};
        return s;
    }
    if (nfixed == 64) {
        MJSlotSet s = {~UINT64_C(0), 0, 0};
        return s;
    }
    if (nfixed < 128) {
        MJSlotSet s = {~UINT64_C(0), (UINT64_C(1) << (nfixed - 64)) - UINT64_C(1), 0};
        return s;
    }
    if (nfixed == 128) {
        MJSlotSet s = {~UINT64_C(0), ~UINT64_C(0), 0};
        return s;
    }
    return mj_slotset_all();
}

static inline void
mj_slotset_add(MJSlotSet *s, int slot)
{
    if (s->saturated) {
        return;
    }
    if (slot < 0 || slot >= 128) {
        s->lo = ~UINT64_C(0);
        s->hi = ~UINT64_C(0);
        s->saturated = 1;
    }
    else if (slot < 64) {
        s->lo |= UINT64_C(1) << slot;
    }
    else {
        s->hi |= UINT64_C(1) << (slot - 64);
    }
}

static inline void
mj_slotset_add_i64(MJSlotSet *s, int64_t slot)
{
    if (slot < 0 || slot >= 128) {
        s->lo = ~UINT64_C(0);
        s->hi = ~UINT64_C(0);
        s->saturated = 1;
        return;
    }
    mj_slotset_add(s, (int)slot);
}

static inline void
mj_slotset_clear(MJSlotSet *s, int slot)
{
    if (s->saturated || slot < 0 || slot >= 128) {
        return;
    }
    if (slot < 64) {
        s->lo &= ~(UINT64_C(1) << slot);
    }
    else {
        s->hi &= ~(UINT64_C(1) << (slot - 64));
    }
}

static inline int
mj_slotset_contains(const MJSlotSet *s, int slot)
{
    if (s->saturated || slot < 0) {
        return 1;
    }
    if (slot < 64) {
        return (s->lo & (UINT64_C(1) << slot)) != 0;
    }
    if (slot < 128) {
        return (s->hi & (UINT64_C(1) << (slot - 64))) != 0;
    }
    return 0;
}

static inline int
mj_slotset_is_all(const MJSlotSet *s)
{
    return s->saturated != 0;
}

static inline int
mj_slotset_is_empty(const MJSlotSet *s)
{
    return !s->saturated && (s->lo | s->hi) == 0;
}

static inline void
mj_slotset_union(MJSlotSet *dst, const MJSlotSet *src)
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
mj_slotset_intersect(MJSlotSet *dst, const MJSlotSet *src)
{
    if (dst->saturated) {
        *dst = *src;
    }
    else if (!src->saturated) {
        dst->lo &= src->lo;
        dst->hi &= src->hi;
    }
}

static inline uint64_t
mj_slotset_lo_mask(const MJSlotSet *s)
{
    return s->saturated ? ~UINT64_C(0) : s->lo;
}

/* Unified instruction frame-visibility & effect summary (A1). */
typedef struct {
    MJSlotSet reads;
    MJSlotSet writes;
    uint8_t   observes_frame;
    uint8_t   writes_frame;
    uint8_t   may_run_python;
    uint8_t   may_dealloc;
    uint8_t   may_exit;
    uint8_t   drains_finalizers;
} MJEffects;

/* Single-source frame-slot provenance and effect queries (defined in passes/opt.c). */
extern int _PyMethodEffects_PtrMayAliasCurFrameSlots(const _PyJitIR *ir,
                                                     _PyJitRef r);
extern int _PyMethodEffects_RawMemCanWriteFrameSlots(const _PyJitIR *ir,
                                                     const _PyJitIns *ins);
extern int _PyMethodEffects_OpMayObserveFrameSlots(const _PyJitIns *ins);
extern int _PyMethodEffects_InsMayReadFrameSlots(const _PyJitIR *ir,
                                                 const _PyJitIns *ins);
extern int _PyMethodEffects_InsMayWriteFrameSlots(const _PyJitIR *ir,
                                                  const _PyJitIns *ins);
extern int _PyMethodEffects_InsMayObserveFrame(const _PyJitIR *ir,
                                               const _PyJitIns *ins);
extern void _PyMethodEffects_SummarizeIns(const _PyJitIR *ir,
                                          const _PyJitIns *ins,
                                          MJEffects *out);

static inline int
mj_ins_may_read_frame_slots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return _PyMethodEffects_InsMayReadFrameSlots(ir, ins);
}

static inline int
mj_ins_may_write_frame_slots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return _PyMethodEffects_InsMayWriteFrameSlots(ir, ins);
}

static inline int
mj_ins_may_observe_frame(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return _PyMethodEffects_InsMayObserveFrame(ir, ins);
}

static inline void
mj_ins_effects(const _PyJitIR *ir, const _PyJitIns *ins, MJEffects *out)
{
    _PyMethodEffects_SummarizeIns(ir, ins, out);
}

#endif  /* _PY_JIT_SUPPORTED */
#endif  /* !Py_METHOD_JIT_EFFECTS_H */
