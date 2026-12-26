/*
 * Monotonic value-fact analysis (_PyJitFacts), root resolution, and fact
 * verification declarations for shared SSA IR (implemented in ir/facts.c).
 *
 * Builders feed instructions incrementally via _PyJitFacts_Add(), while
 * passes, ir/verify.c, and trace backends materialize facts via
 * _PyJitFacts_Build(). Facts track tag classes, exact types, guarded
 * Type.version values, non-NaN doubles, inline-int range, immortal/NULL
 * bits, and Bool truth per value root.
 *
 * Facts are purely value-word properties established at j < at and never
 * die from memory stores; heap-version CSE lives in trace/passes/, and
 * structural IR verification lives in ir/verify.c.
 */

#ifndef Py_JIT_IR_API_FACTS_H
#define Py_JIT_IR_API_FACTS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "jit_ir.h"                 // _PyJitIR, _PyJitRef

/* The facts of a trace's values (Python/jit/ir/facts.c; jit.md 3.2, 4.6).

   One analysis states what is known of each value, and every consumer asks
   it: the compiler as it emits (Add after each instruction it appends), the
   passes and the verifier after (Build), the backend for its exits.  No
   instruction annotation is a fact.

   A fact is of a value's word, so it is of its root: an own.Dup is its
   operand's word.  The facts are the op table's (_PyJIT_FACT_*: tag
   classes, an exact type, a double that is not NaN, an integer outside the
   inline range, an immortal object or NULL, an object word with clear tag
   bits) and a Bool's truth.  None is of
   memory, so a fact never dies: it holds from the instruction that
   establishes it to the end of the trace.  Heap facts (type versions,
   shapes, bounds) are not facts here; their guards are CSE'd.

   Instruction k establishes, of the values it names:
   - its results: what the op table ensures of the followed case's payload
     (imm), and a constant's facts, from its bits (a word's tag class, an
     integer outside the inline range, a double that is not NaN, a Bool's
     truth, an object word with clear tag bits: COUNTED);
   - val.FromObject of a new object (case 0 of an op the table declares
     fresh): COUNTED, since no new object is immortal;
   - a fused case's guarded facts: what the op table ensures of an operand
     on the followed case;
   - a trace.Guard on c: c is true, and c's row's test facts of its
     operands; on arith.Eq(b, 0) of a Bool b: b is false; on
     arith.Eq(obj.LoadField(val.AsObject(v), Object.type), T) for a static
     type T (obj.IsExact's definition, lib/facts.rop): v is exactly T;
   - a trace.Phi: its entry value's tag class at trace.Loop (a class and
     what it implies, or an inline number).  The phi's back value must prove
     it at the backedge, which the verifier checks and the compiler's
     backedge guards provide; other facts of the entry value (a heap type,
     a double's, a truth) are not carried round the loop.

   Every query names a position: a fact that instruction j establishes holds
   at `at` when j < at.  A query after the last instruction passes
   ir->nins. */

/* A set of facts: bit f is _PyJIT_FACT_f */
typedef uint32_t _PyJitFactSet;
#define _PyJIT_FACT_BIT(f) ((_PyJitFactSet)(1u << (f)))

/* Opaque value-fact analysis state; concrete layout lives in private
 * ir/facts_impl.h (owned by Python/jit/ir/facts.c). */
typedef struct _PyJitFacts _PyJitFacts;

/* Opaque unit-scoped LIFO scratch pool for _PyJitFacts leases; concrete
 * layout lives in private ir/facts_impl.h. Amortizes root/fact-table
 * allocations across blocks with O(1) reset between leases. */
typedef struct _PyJitFactsScratch _PyJitFactsScratch;

/* Zone-allocated constructors (allocated in ir->zone; no separate free).
 * New() returns an empty analysis for incremental Add(); BuildNew() adds
 * every instruction in ir.  NULL on no memory. */
PyAPI_FUNC(_PyJitFacts *) _PyJitFacts_New(const _PyJitIR *ir);
PyAPI_FUNC(_PyJitFacts *) _PyJitFacts_BuildNew(const _PyJitIR *ir);

/* Allocate a reusable facts scratch arena in `zone` (NULL on no memory).
 * Acquire a block-scoped _PyJitFacts via _PyJitFactsScratch_Build() and
 * release it LIFO via _PyJitFactsScratch_Release(); nested acquisitions
 * fall back to _PyJitFacts_BuildNew(). */
PyAPI_FUNC(_PyJitFactsScratch *) _PyJitFactsScratch_New(_PyJitZone *zone);
PyAPI_FUNC(_PyJitFacts *) _PyJitFactsScratch_Build(_PyJitFactsScratch *scratch,
                                                   const _PyJitIR *ir);
PyAPI_FUNC(void) _PyJitFactsScratch_Release(_PyJitFactsScratch *scratch,
                                            _PyJitFacts *f);

/* An empty analysis of ir, whose instructions Add() takes in order (the
 * compiler's), or one that has added every instruction (Build).  -1 on no
 * memory. */
PyAPI_FUNC(int) _PyJitFacts_Init(_PyJitFacts *f, const _PyJitIR *ir);
PyAPI_FUNC(int) _PyJitFacts_Build(_PyJitFacts *f, const _PyJitIR *ir);
/* Apply instruction k, the next one; -1 on no memory */
PyAPI_FUNC(int) _PyJitFacts_Add(_PyJitFacts *f, uint32_t k);
/* Seed a cross-block proven fact (e.g. INLINE_INT / INLINE_FLOAT) on v from k=0. */
PyAPI_FUNC(void) _PyJitFacts_SeedFact(_PyJitFacts *f, _PyJitRef v, int fact);
/* Whether f has been initialized against an IR instance */
PyAPI_FUNC(int) _PyJitFacts_IsReady(const _PyJitFacts *f);

/* The root of v (own.Dup chains) */
PyAPI_FUNC(_PyJitRef) _PyJitFacts_Root(const _PyJitFacts *f, _PyJitRef v);
/* Bitmask of every fact of v established strictly before position `at` */
PyAPI_FUNC(_PyJitFactSet) _PyJitFacts_MaskAt(const _PyJitFacts *f, _PyJitRef v, uint32_t at);
/* Whether every fact of facts holds of v at at */
PyAPI_FUNC(int) _PyJitFacts_Has(const _PyJitFacts *f, _PyJitRef v, _PyJitFactSet facts,
                                  uint32_t at);
/* Whether v owns no count at at: not a word, or a word of an uncounted fact
 * (_PyJIT_FACTS_UNCOUNTED) */
PyAPI_FUNC(int) _PyJitFacts_Uncounted(const _PyJitFacts *f, _PyJitRef v, uint32_t at);
/* The first position at which _PyJitFacts_Uncounted(v) holds, or
 * UINT32_MAX (the verifier's buckets) */
PyAPI_FUNC(uint32_t) _PyJitFacts_UncountedFrom(const _PyJitFacts *f, _PyJitRef v);
/* v's exact type at at, or NULL */
PyAPI_FUNC(const void *) _PyJitFacts_Type(const _PyJitFacts *f, _PyJitRef v, uint32_t at);
/* v's guarded nonzero Type.version at at, or 0 */
PyAPI_FUNC(uint32_t) _PyJitFacts_TypeVersion(const _PyJitFacts *f, _PyJitRef v, uint32_t at);
/* The truth of Bool v at at: 1, 0, or -1 if unknown */
PyAPI_FUNC(int) _PyJitFacts_Truth(const _PyJitFacts *f, _PyJitRef v, uint32_t at);
/* The kind (jit.md 4.6) of v at at: a tag class, IMMORTAL, or ANY */
PyAPI_FUNC(_PyJitKind) _PyJitFacts_Kind(const _PyJitFacts *f, _PyJitRef v, uint32_t at);
/* Whether fact (of type, for EXACT) holds of v at at: 1, 0 when v's facts
 * exclude it (the tag classes are disjoint; an exact type is one type), or
 * -1 if unknown */
PyAPI_FUNC(int) _PyJitFacts_Decide(const _PyJitFacts *f, int fact, const void *type,
                                     _PyJitRef v, uint32_t at);
/* Whether Bool cond, the result of a row with test facts, is true at at by
 * its operands' facts: 1, 0, or -1 if unknown (the log compiler's fold, an
 * elided guard's proof) */
PyAPI_FUNC(int) _PyJitFacts_Test(const _PyJitFacts *f, _PyJitRef cond, uint32_t at);

/* Verify that all non-home `requires(...)` facts of `info` hold on `args`
 * before position `at`.  Returns 0 on success, -1 with diagnostic in msg. */
PyAPI_FUNC(int) _PyJitFacts_CheckOperands(const _PyJitFacts *f,
                                          const _PyJitOpInfo *info,
                                          const _PyJitRef *args, uint32_t at,
                                          char *msg, size_t size);

/* The verifier's proofs (Python/jit/ir/api/jit_ir.h, _PyJitIR_VerifyPasses):
 * every row's required facts hold of its operands (in a frame trace: a
 * kernel's caller supplies its operands), every phi's facts hold of its
 * back value at the backedge, and every double a snapshot stores in a home
 * is not NaN.  Returns 0, or -1 with a message naming the instruction and
 * the fact. */
PyAPI_FUNC(int) _PyJitFacts_Verify(const _PyJitFacts *f, char *msg, size_t size);

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_FACTS_H */
