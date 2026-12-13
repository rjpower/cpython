/* Shared pure-IR simplification, constant folding, algebraic identities,
 * and fact-driven test evaluation for both Method JIT and Trace JIT
 * (Python/jit/ir/simplify.c). */

#ifndef Py_INTERNAL_JIT_SIMPLIFY_H
#define Py_INTERNAL_JIT_SIMPLIFY_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "jit_facts.h"
#include "jit_ir.h"

/* Result of a pure-IR pattern match (_PyJitSimplify_Pattern in
 * generated_jit_patterns.c.h). */
typedef enum {
    _PyJIT_REWRITE_NONE  = 0,
    _PyJIT_REWRITE_REF   = 1, /* replace with existing SSA ref */
    _PyJIT_REWRITE_CONST = 2, /* replace with constant (rep, imm) */
    _PyJIT_REWRITE_OP    = 3, /* rebuild single pure op (op, rep, nargs, args[]) */
} _PyJitRewriteKind;

typedef struct {
    uint8_t   kind, rep, nargs;
    uint16_t  op;
    _PyJitRef ref;
    int64_t   imm;
    _PyJitRef args[2];
} _PyJitRewrite;

/* Fact oracle callback for _PyJitFold_TestByFacts():
 *   returns  1 if `fact` (with optional exact `type`) holds for `ref`,
 *            0 if it is proven false,
 *           -1 if unknown.
 * When `out_from_in != NULL`, the oracle may set `*out_from_in = 1` if the
 * deciding fact originated from a cross-block input. */
typedef int (*_PyJitFactQueryFn)(const void *ctx, uint8_t fact,
                                 const void *type, _PyJitRef ref,
                                 int *out_from_in);

/* Builtin integer/boolean arithmetic on constants, matching backend semantics:
 * returns 1 with *out, or 0 for other ops. */
PyAPI_FUNC(int) _PyJitFold_Builtin(int op, int64_t a, int64_t b, int64_t *out);

/* Call an op's evaluation adapter on constant args: 0 with *ret, or -1. */
PyAPI_FUNC(int) _PyJitFold_CallRow(int op, const uint64_t *args,
                                   _PyTraceRet *ret);

/* Evaluate a pure single-case op with no required facts on constant operands:
 * returns 1 and writes *out, or 0 if not foldable. */
PyAPI_FUNC(int) _PyJitFold_EvalPureOp(uint16_t op, const uint64_t *args,
                                      int nargs, int64_t *out);

/* Algebraic and identity folds for pure binary ops: returns 0 (no fold),
 * 1 (folded to existing *out_ref), or 2 (folded to constant *out_const_val
 * of rep *out_const_rep). */
PyAPI_FUNC(int) _PyJitFold_Algebraic(const _PyJitIR *ir, uint16_t op,
                                     uint8_t rep, const _PyJitRef *args,
                                     int nargs, int exact_rep,
                                     _PyJitRef *out_ref,
                                     uint8_t *out_const_rep,
                                     int64_t *out_const_val);

/* Whether op is a signed integer/pointer comparison eligible for EBB CSE. */
PyAPI_FUNC(int) _PyJitFold_IsCompareOp(uint16_t op);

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
#endif /* !Py_INTERNAL_JIT_SIMPLIFY_H */
