/*
 * Method-JIT aliases over the shared canonical saturating frame-slot bitset
 * (JitSlot / JitSlotSet in Python/jit/ir/api/jit_effects.h) and thin inline
 * delegates over the shared IR frame-effect queries (_PyJitIR_InsMayReadFrame,
 * _PyJitIR_InsMayWriteFrame, _PyJitIR_InsEffects).
 */

#ifndef Py_JIT_METHOD_EFFECTS_H
#define Py_JIT_METHOD_EFFECTS_H

#include "jit_ir.h"
#include "jit_effects.h"
#include "jit_method_target.h"
#include "policy.h"

#ifdef _PY_JIT_SUPPORTED

typedef JitSlotSet MJSlotSet;

static inline MJSlotSet
mj_slotset_empty(void)
{
    return jit_slotset_empty();
}

static inline MJSlotSet
mj_slotset_all(void)
{
    return jit_slotset_all();
}

static inline MJSlotSet
mj_slotset_from_nfixed(int nfixed)
{
    return jit_slotset_from_nfixed(nfixed);
}

static inline void
mj_slotset_add(MJSlotSet *s, JitSlot slot)
{
    jit_slotset_add(s, slot);
}

static inline void
mj_slotset_add_i64(MJSlotSet *s, int64_t slot)
{
    jit_slotset_add_i64(s, slot);
}

static inline void
mj_slotset_clear(MJSlotSet *s, JitSlot slot)
{
    jit_slotset_clear(s, slot);
}

static inline int
mj_slotset_contains(const MJSlotSet *s, JitSlot slot)
{
    return jit_slotset_contains(s, slot);
}

static inline int
mj_slotset_is_all(const MJSlotSet *s)
{
    return jit_slotset_is_all(s);
}

static inline int
mj_slotset_is_empty(const MJSlotSet *s)
{
    return jit_slotset_is_empty(s);
}

static inline void
mj_slotset_union(MJSlotSet *dst, const MJSlotSet *src)
{
    jit_slotset_union(dst, src);
}

static inline void
mj_slotset_intersect(MJSlotSet *dst, const MJSlotSet *src)
{
    jit_slotset_intersect(dst, src);
}

static inline int
mj_slotset_eq(const MJSlotSet *a, const MJSlotSet *b)
{
    return jit_slotset_eq(a, b);
}

static inline uint64_t
mj_slotset_lo_mask(const MJSlotSet *s)
{
    return jit_slotset_lo_mask(s);
}

/* Frame-slot read/write/observation queries delegating directly to the single
 * shared IR analysis in Python/jit/ir/analysis.c. */
static inline int
mj_ins_may_read_frame_slots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return _PyJitIR_InsMayReadFrame(ir, ins);
}

static inline int
mj_ins_may_write_frame_slots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return _PyJitIR_InsMayWriteFrame(ir, ins);
}

static inline int
mj_ins_may_observe_frame(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (ins->snap != _PyJIT_NO_SNAP) {
        return 1;
    }
    return _PyJitIR_InsMayReadFrame(ir, ins);
}

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_EFFECTS_H */
