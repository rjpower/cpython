#ifndef Py_INTERNAL_TRACE_FACTS_H
#define Py_INTERNAL_TRACE_FACTS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_trace_ir.h"        // _PyTraceIR, _PyTraceRef

/* The facts of a trace's values (Python/trace_facts.c; jit.md 3.2, 4.6).

   One analysis states what is known of each value, and every consumer asks
   it: the compiler as it emits (Add after each instruction it appends), the
   passes and the verifier after (Build), the backend for its exits.  No
   instruction annotation is a fact.

   A fact is of a value's word, so it is of its root: an own.Dup is its
   operand's word.  The facts are the op table's (_PyTRACE_FACT_*: tag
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

/* A set of facts: bit f is _PyTRACE_FACT_f */
typedef uint32_t _PyTraceFactSet;
#define _PyTRACE_FACT_BIT(f) ((_PyTraceFactSet)(1u << (f)))

/* What is known of one root, and where each fact starts */
typedef struct {
    _PyTraceFactSet facts;
    uint8_t truth;                          // a Bool: 0 unknown, 1 false, 2 true
    uint32_t at[_PyTRACE_FACT_COUNT];       // the instruction that establishes fact f
    uint32_t truth_at;
    const void *type;                       // EXACT: the type object
} _PyTraceFactRoot;

typedef struct _PyTraceFacts {
    const _PyTraceIR *ir;
    uint32_t n, cap;            // the instructions added, the capacity
    _PyTraceRef *root;          // each value's root
    _PyTraceFactRoot *of;       // by root
    uint32_t loop;              // trace.Loop, or UINT32_MAX
} _PyTraceFacts;

/* An empty analysis of ir, whose instructions Add() takes in order (the
 * compiler's), or one that has added every instruction (Build).  -1 on no
 * memory. */
PyAPI_FUNC(int) _PyTraceFacts_Init(_PyTraceFacts *f, const _PyTraceIR *ir);
PyAPI_FUNC(int) _PyTraceFacts_Build(_PyTraceFacts *f, const _PyTraceIR *ir);
/* Apply instruction k, the next one; -1 on no memory */
PyAPI_FUNC(int) _PyTraceFacts_Add(_PyTraceFacts *f, uint32_t k);

/* The root of v (own.Dup chains) */
PyAPI_FUNC(_PyTraceRef) _PyTraceFacts_Root(const _PyTraceFacts *f, _PyTraceRef v);
/* Whether every fact of facts holds of v at at */
PyAPI_FUNC(int) _PyTraceFacts_Has(const _PyTraceFacts *f, _PyTraceRef v, _PyTraceFactSet facts,
                                  uint32_t at);
/* Whether v owns no count at at: not a word, or a word of an uncounted fact
 * (_PyTRACE_FACTS_UNCOUNTED) */
PyAPI_FUNC(int) _PyTraceFacts_Uncounted(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at);
/* The first position at which _PyTraceFacts_Uncounted(v) holds, or
 * UINT32_MAX (the verifier's buckets) */
PyAPI_FUNC(uint32_t) _PyTraceFacts_UncountedFrom(const _PyTraceFacts *f, _PyTraceRef v);
/* v's exact type at at, or NULL */
PyAPI_FUNC(const void *) _PyTraceFacts_Type(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at);
/* The truth of Bool v at at: 1, 0, or -1 if unknown */
PyAPI_FUNC(int) _PyTraceFacts_Truth(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at);
/* The kind (jit.md 4.6) of v at at: a tag class, IMMORTAL, or ANY */
PyAPI_FUNC(_PyTraceKind) _PyTraceFacts_Kind(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at);
/* Whether fact (of type, for EXACT) holds of v at at: 1, 0 when v's facts
 * exclude it (the tag classes are disjoint; an exact type is one type), or
 * -1 if unknown */
PyAPI_FUNC(int) _PyTraceFacts_Decide(const _PyTraceFacts *f, int fact, const void *type,
                                     _PyTraceRef v, uint32_t at);
/* Whether Bool cond, the result of a row with test facts, is true at at by
 * its operands' facts: 1, 0, or -1 if unknown (the log compiler's fold, an
 * elided guard's proof) */
PyAPI_FUNC(int) _PyTraceFacts_Test(const _PyTraceFacts *f, _PyTraceRef cond, uint32_t at);

/* The verifier's proofs (pycore_trace_ir.h, _PyTraceIR_VerifyPasses):
 * every row's required facts hold of its operands (in a frame trace: a
 * kernel's caller supplies its operands), every phi's facts hold of its
 * back value at the backedge, and every double a snapshot stores in a home
 * is not NaN.  Returns 0, or -1 with a message naming the instruction and
 * the fact. */
PyAPI_FUNC(int) _PyTraceFacts_Verify(const _PyTraceFacts *f, char *msg, size_t size);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_FACTS_H */
