/*
 * Private concrete layout of _PyTracePass shared exclusively by the
 * Trace-JIT pass driver (Python/jit/trace/passes/pass.c).
 *
 * Whole-trace passes see _PyTracePass as an incomplete opaque type through
 * trace/api/jit_trace_pass.h, read instructions via hoisted JitInsSpan views,
 * query lazy analyses through _PyTracePass_{Roots,Facts,Writes,DefUse}, and
 * record all IR edits through the unified JitRewriter (_PyJitRw_*).
 */

#ifndef Py_JIT_TRACE_PASS_IMPL_H
#define Py_JIT_TRACE_PASS_IMPL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef PYJIT_ALLOW_TRACE_PASS_IMPL
#  error "trace/pass_impl.h is private to trace/passes/pass.c"
#endif

#include "jit_trace_pass.h"

struct _PyTracePass {
    const _PyJitIR *ir;
    JitInsSpan span;
    uint32_t n;
    uint32_t loop;              /* trace.Loop index, or UINT32_MAX */
    unsigned mask;              /* enabled optional pass bits */
    _PyTraceOptStats *stats;
    JitRewriter *rw;            /* unified deferred rewriter (ir/rewrite.c) */
    _PyJitIR *out_ir;           /* commit target populated by _PyJitRw_Commit */
    /* Why the pass failed: memory failure or verifier diagnostic */
    char *why;
    size_t whysize;
    /* Lazy analyses (epoch-stamped against ir_epoch) */
    uint32_t ir_epoch;
    unsigned built;
    uint32_t roots_epoch;
    uint32_t facts_epoch;
    uint32_t uses_epoch;
    uint32_t writes_epoch;
    _PyTraceRoots roots;
    _PyJitFacts *facts;
    _PyTraceDefUse uses;
    _PyTraceWrites writes;
};

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TRACE_PASS_IMPL_H */
