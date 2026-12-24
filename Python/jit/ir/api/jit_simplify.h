/*
 * Target-agnostic constant folding, pure-op evaluation, comparison
 * inversion, declarative pattern matching (_PyJitSimplify_Pattern),
 * atomic rewrite application (_PyJitSimplify_ApplyRewrite), and shared
 * open-addressed pure-op CSE hashing (JitCseTable) for Method and Trace JIT.
 *
 * Evaluates constant arithmetic and pure single-case ops matching backend
 * semantics, evaluates test ops against an optional _PyJitFactQueryFn
 * oracle (_PyJitFold_TestByFacts), matches generated rules from
 * lib/rules.rop without mutating the IR or overwriting *out on a miss,
 * and applies _PyJitRewrite descriptors through a zero-allocation
 * JitRewriteSink with pre-flight validation and optional rollback so
 * multi-op rewrites are atomic.
 *
 * Pass scheduling and frontend-specific sink adapters live in method/
 * and trace/passes/.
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
 * for checked tag/untag/domain ops): returns 1 and writes *out, or 0 if not foldable. */
PyAPI_FUNC(int) _PyJitFold_EvalPureOp(uint16_t op, const uint64_t *args,
                                      int nargs, int64_t *out);

/* Evaluate any pure op (single-case or multi-case) on constant operands,
 * enforcing operand domain preconditions before invoking _PyJitFold_CallRow:
 * returns 1 with *out_case and *out_val, or 0 if not foldable. */
PyAPI_FUNC(int) _PyJitFold_EvalPureCases(uint16_t op, const uint64_t *args,
                                         int nargs, int64_t *out_case,
                                         int64_t *out_val);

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

/* JitRewriteSink capability flags. */
#define _PyJIT_REWRITE_F_NO_IMM     (1u << 0) /* reject _PyJIT_REWRITE_IMM in OPS */
#define _PyJIT_REWRITE_F_REF_LIMIT  (1u << 1) /* require existing SSA refs < ref_limit */

/* Zero-allocation consumer sink for _PyJitSimplify_ApplyRewrite().
 * Unneeded optional callbacks and fields may be left zero-initialized. */
typedef struct {
    void *ctx;
    /* Emit or materialize a constant of (rep, value); NULL if unsupported. */
    _PyJitRef (*constant)(void *ctx, uint8_t rep, int64_t value);
    /* Emit or materialize one pure op with args[0..ins->nargs-1]; NULL if unsupported. */
    _PyJitRef (*emit)(void *ctx, const _PyJitIns *ins, const _PyJitRef *args);
    /* Optional hook for _PyJIT_REWRITE_REF (e.g. in-place replacement).
     * When NULL, _PyJIT_REWRITE_REF yields the resolved ref directly.
     * Returns 1 applied (writing *out_ref), 0 declined, -1 error. */
    int (*replace_ref)(void *ctx, _PyJitRef ref, _PyJitRef *out_ref);
    /* Optional pre-flight check invoked BEFORE any mutation with the exact
     * number of constant + op emissions required (`need_ins`).
     * Returns 1 allowed, 0 declined (zero mutation), -1 error. */
    int (*can_apply)(void *ctx, const _PyJitRewrite *rw, uint32_t need_ins);
    /* Optional checkpoint/rollback pair restoring consumer state if a later
     * constant/emit callback fails mid-rewrite. */
    uint32_t (*checkpoint)(void *ctx);
    void (*rollback)(void *ctx, uint32_t mark);
    /* Optional remapping table for existing SSA refs (requires ref_limit). */
    const _PyJitRef *ref_map;
    /* Exclusive upper bound for existing SSA refs when ref_map != NULL or
     * _PyJIT_REWRITE_F_REF_LIMIT is set. */
    uint32_t ref_limit;
    /* Maximum rw->nops accepted for _PyJIT_REWRITE_OPS (0 defaults to 2). */
    uint8_t max_ops;
    /* Bitmask of _PyJIT_REWRITE_F_* flags. */
    uint8_t flags;
    /* Optional consumer IR-form legality filter checked against
     * _PyJit_OpLegality[] in _PyJitSimplify_ValidateRewrite():
     *   allowed_mode:  0 = unchecked, else _PyJIT_MODE_* bitmask.
     *   allowed_stage: 0 = unchecked, else _PyJIT_STAGE_* bitmask.
     * Rewrites materializing any op illegal for the caller's mode or stage
     * are atomically declined (return 0, zero mutation). */
    uint8_t allowed_mode;
    uint8_t allowed_stage;
} JitRewriteSink;

static inline int
_pyjit_rewrite_op_allowed(uint16_t op, const JitRewriteSink *sink)
{
    if (sink->allowed_mode == 0 && sink->allowed_stage == 0) {
        return 1;
    }
    if (op >= _PyJIT_OP_COUNT) {
        return 0;
    }
    const _PyJitOpLegality *leg = _PyJitOp_Legality(op);
    if (sink->allowed_mode != 0 &&
        (leg->allowed_modes & sink->allowed_mode) == 0) {
        return 0;
    }
    if (sink->allowed_stage != 0 &&
        (leg->allowed_stages & sink->allowed_stage) == 0) {
        return 0;
    }
    return 1;
}

/* Validate a _PyJitRewrite against `sink` capabilities and ref bounds without
 * mutating IR or invoking mutating callbacks.  On return 1, writes the exact
 * count of constant + op emissions to `*out_need_ins` (when non-NULL).
 * Returns: 1 = supported, 0 = declined/unsupported, -1 = malformed. */
PyAPI_FUNC(int) _PyJitSimplify_ValidateRewrite(const _PyJitRewrite *rw,
                                               const JitRewriteSink *sink,
                                               uint32_t *out_need_ins);

/* Atomically apply `rw` through `sink`.  Validates structure, sink limits,
 * ref bounds, and `can_apply` BEFORE mutating IR, and invokes `rollback` if
 * a multi-op emission fails partway through.
 * Returns: 1 = applied (*out_ref set), 0 = declined (zero mutation), -1 = error. */
PyAPI_FUNC(int) _PyJitSimplify_ApplyRewrite(const _PyJitRewrite *rw,
                                            const JitRewriteSink *sink,
                                            _PyJitRef *out_ref);

/* In-place JitRewriteSink adapter over _PyJitSimplify_ApplyRewrite() for passes
 * that rewrite instruction `k` of `ir` without inserting new instructions:
 *   - REF: validates ref < k and matching rep, then invokes `replace_ref`.
 *   - CONST: validates matching rep and overwrites ir->ins[k] as trace.Const.
 *   - OPS: validates 1-op without inline IMM, matching rep, nargs <= ins->nargs,
 *     args < k, and non-identity (setting *out_was_same = 1 on identity), then
 *     rewrites ir->ins[k] and its operands in place.
 * Rejects 2-op and inline-IMM rewrites atomically (returns 0, zero mutation). */
PyAPI_FUNC(int) _PyJitSimplify_ApplyInPlace(_PyJitIR *ir, uint32_t k,
                                            const _PyJitRewrite *rw,
                                            int (*replace_ref)(void *ctx,
                                                               _PyJitRef ref,
                                                               _PyJitRef *out_ref),
                                            void *ctx,
                                            int *out_was_same,
                                            _PyJitRef *out_ref);

/* Inline hot-path wrapper avoiding indirect-call overhead for single-ref and
 * constant rewrites when `sink` is a local constant literal; delegates
 * multi-op rewrites and error cases to _PyJitSimplify_ApplyRewrite(). */
static inline int
_PyJitSimplify_ApplyRewriteInline(const _PyJitRewrite *rw,
                                  const JitRewriteSink *sink,
                                  _PyJitRef *out_ref)
{
    if (rw == NULL || sink == NULL || out_ref == NULL) {
        return -1;
    }
    if (rw->kind == _PyJIT_REWRITE_REF) {
        if (rw->ref >= _PyJIT_REWRITE_IMM) {
            return -1;
        }
        if (((sink->flags & _PyJIT_REWRITE_F_REF_LIMIT) != 0 ||
             sink->ref_map != NULL) && rw->ref >= sink->ref_limit)
        {
            return 0;
        }
        if (sink->can_apply != NULL) {
            int ok = sink->can_apply(sink->ctx, rw, 0);
            if (ok <= 0) {
                return ok;
            }
        }
        _PyJitRef mapped = (sink->ref_map != NULL) ? sink->ref_map[rw->ref] : rw->ref;
        if (mapped == _PyJIT_NO_REF) {
            return -1;
        }
        if (sink->replace_ref != NULL) {
            return sink->replace_ref(sink->ctx, mapped, out_ref);
        }
        *out_ref = mapped;
        return 1;
    }
    if (rw->kind == _PyJIT_REWRITE_CONST) {
        if (sink->constant == NULL ||
            !_pyjit_rewrite_op_allowed(_PyJIT_OP_core_Const, sink)) {
            return 0;
        }
        if (sink->can_apply != NULL) {
            int ok = sink->can_apply(sink->ctx, rw, 1);
            if (ok <= 0) {
                return ok;
            }
        }
        _PyJitRef r = sink->constant(sink->ctx, rw->rep, rw->imm);
        if (r == _PyJIT_NO_REF) {
            return -1;
        }
        *out_ref = r;
        return 1;
    }
    return _PyJitSimplify_ApplyRewrite(rw, sink, out_ref);
}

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

/* ---- Shared open-addressed pure-op CSE hash table ---- */

#define _PyJIT_CSE_F_COMMUTATIVE (1u << 0) /* canonicalize 2-arg commutative ops */

typedef struct {
    _PyJitRef *slots;
    uint32_t cap, used;
} JitCseTable;

PyAPI_FUNC(_PyJitRef) _PyJitCse_Find(const JitCseTable *t, const _PyJitIR *ir,
                                     const _PyJitIns *proto, const _PyJitRef *args,
                                     const _PyJitRef *canon, uint32_t canon_n,
                                     uint8_t flags);
PyAPI_FUNC(_PyJitRef *) _PyJitCse_Slot(JitCseTable *t, _PyJitZone *zone,
                                       const _PyJitIR *ir, const _PyJitIns *proto,
                                       const _PyJitRef *args, const _PyJitRef *canon,
                                       uint32_t canon_n, uint8_t flags);

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_SIMPLIFY_H */
