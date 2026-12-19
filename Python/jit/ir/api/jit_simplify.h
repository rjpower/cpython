/*
 * Target-agnostic constant folding, pure-op evaluation, comparison
 * inversion, and declarative pattern matching (_PyJitSimplify_Pattern)
 * shared by Method JIT and Trace JIT.
 *
 * Evaluates constant arithmetic and pure single-case ops matching backend
 * semantics, evaluates test ops against an optional _PyJitFactQueryFn
 * oracle (_PyJitFold_TestByFacts), and matches generated rules from
 * lib/rules.rop without mutating the IR or overwriting *out on a miss.
 *
 * Applying rewrites to CFGs or trace rewrite queues lives in method/ and
 * trace/passes/.
 */

#ifndef Py_JIT_IR_API_SIMPLIFY_H
#define Py_JIT_IR_API_SIMPLIFY_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "jit_facts.h"
#include "jit_ir.h"

/* Sentinel ref in _PyJitRewriteOp.args[]: refers to the result of ops[0]
 * (only valid inside ops[1] when nops == 2). */
#define _PyJIT_REWRITE_TEMP0  (_PyJIT_NO_REF - 1u)

/* Sentinel ref in _PyJitRewriteOp.args[]: refers to an inline constant
 * stored in const_rep[i] / const_val[i]. */
#define _PyJIT_REWRITE_IMM    (_PyJIT_NO_REF - 2u)

typedef struct {
    uint16_t  op;
    uint8_t   rep;
    uint8_t   nargs;
    _PyJitRef args[2];
    uint8_t   const_rep[2];
    int64_t   const_val[2];
} _PyJitRewriteOp;

/* Result of a shared-IR pattern match (_PyJitSimplify_Pattern in
 * Python/jit/ir/simplify.c). */
typedef enum {
    _PyJIT_REWRITE_NONE  = 0,
    _PyJIT_REWRITE_REF   = 1, /* replace with existing SSA ref */
    _PyJIT_REWRITE_CONST = 2, /* replace with constant (rep, imm) */
    _PyJIT_REWRITE_OPS   = 3, /* emit nops (1..2) chained pure ops */
} _PyJitRewriteKind;

typedef struct {
    uint8_t         kind;
    uint8_t         rep;
    uint8_t         nops;     /* 1 or 2 when kind == _PyJIT_REWRITE_OPS */
    _PyJitRef       ref;
    int64_t         imm;
    _PyJitRewriteOp ops[2];
} _PyJitRewrite;

/* Fact oracle callback for _PyJitFold_TestByFacts() and
 * _PyJitSimplify_Pattern():
 *   returns  1 if `fact` (with optional exact `type`) holds for `ref`,
 *            0 if it is proven false,
 *           -1 if unknown.
 * When `out_from_in != NULL`, the oracle may set `*out_from_in = 1` if the
 * deciding fact originated from a cross-block input. */
typedef int (*_PyJitFactQueryFn)(const void *ctx, uint8_t fact,
                                 const void *type, _PyJitRef ref,
                                 int *out_from_in);

typedef struct {
    _PyJitFactQueryFn query;
    const void *ctx;
    int *out_from_in;
} _PyJitFactQuery;

/* Builtin integer/boolean arithmetic on constants, matching backend semantics:
 * returns 1 with *out, or 0 for other ops. */
PyAPI_FUNC(int) _PyJitFold_Builtin(int op, int64_t a, int64_t b, int64_t *out);

/* Call an op's evaluation adapter on constant args: 0 with *ret, or -1. */
PyAPI_FUNC(int) _PyJitFold_CallRow(int op, const uint64_t *args,
                                   _PyTraceRet *ret);

/* Evaluate a pure single-case op on constant operands (verifying preconditions
 * for checked tag/untag ops): returns 1 and writes *out, or 0 if not foldable. */
PyAPI_FUNC(int) _PyJitFold_EvalPureOp(uint16_t op, const uint64_t *args,
                                      int nargs, int64_t *out);

/* Whether `ref` is provably a non-negative signed 64-bit integer in `ir`. */
PyAPI_FUNC(int) _PyJitSimplify_IsNonNeg(const _PyJitIR *ir, _PyJitRef ref);

/* 1-bit fast-reject table generated from lib/rules.rop: bit `op` is set iff
 * `_PyJitSimplify_Pattern` has at least one pattern rule rooted at `op`. */
PyAPI_DATA(const uint64_t) _PyJit_OpHasPatternRule[(_PyJIT_OP_COUNT + 63) / 64];

static inline int
_PyJitSimplify_OpHasPattern(uint16_t op)
{
    return op < _PyJIT_OP_COUNT &&
           ((_PyJit_OpHasPatternRule[op >> 6] >> (op & 63)) & 1ULL) != 0;
}

/* Shared declarative pattern matcher (compiled from lib/rules.rop): supports
 * optional fact queries (`fq` may be NULL) and 0..2 chained pure RHS ops.
 * Returns 1 and writes `*out` on match, or 0 leaving `*out` untouched. */
PyAPI_FUNC(int) _PyJitSimplify_Pattern(const _PyJitIR *ir,
                                       const _PyJitIns *proto,
                                       const _PyJitRef *args,
                                       const _PyJitFactQuery *fq,
                                       _PyJitRewrite *out);

/* Whether op is a signed integer/pointer comparison eligible for EBB CSE. */
PyAPI_FUNC(int) _PyJitFold_IsCompareOp(uint16_t op);

/* Logical negation of an integer comparison op (Eq<->Ne, Lt<->Le with swap;
 * never float *Doubles because NaN violates trichotomy).  Returns 1 with
 * *inv_op, *swap, *comm filled, or 0 if op is not an invertible integer cmp. */
PyAPI_FUNC(int) _PyJitFold_InvertCompareOp(uint16_t op, uint16_t *inv_op,
                                           int *swap, int *comm);

/* Match arith.SameBool(bool_ref, 0/1) or arith.{Eq,Ne}(bool_ref, 0/1) where
 * bool_ref has _PyJIT_REP_BOOL (or any rep for SameBool).  Sets *out_neg = 1
 * iff the op logically negates bool_ref. */
PyAPI_FUNC(int) _PyJitSimplify_MatchBoolConstCmp(const _PyJitIR *ir,
                                                 const _PyJitIns *ins,
                                                 _PyJitRef bool_ref,
                                                 int *out_neg);

/* Evaluate a test op's _PyJitOpInfo.tests[] and .sufficient[] against `query`:
 *   returns  1 if proven true,
 *            0 if proven false,
 *           -1 if undecided.
 * Optional `out_from_in` receives 1 iff a deciding fact came from a cross-block
 * input. Optional `out_known_arg` receives 0 or 1 when undecided on a 2-arg
 * symmetric `tests_decide` op where exactly one operand's tests already hold
 * (else -1). */
PyAPI_FUNC(int) _PyJitFold_TestByFacts(const _PyJitOpInfo *info,
                                       const _PyJitRef *args, int nargs,
                                       _PyJitFactQueryFn query,
                                       const void *ctx,
                                       int *out_from_in,
                                       int *out_known_arg);

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_SIMPLIFY_H */
