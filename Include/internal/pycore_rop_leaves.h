/* Shared ROP leaf declarations and minimal inline leaf helpers used by both
 * the evaluator (Python/ceval_shared.h) and the trace IR op table
 * (Python/trace_ir.c -> Python/generated_trace_ops.c.h).
 *
 * Domain extern headers are included in dependency order. */
#ifndef Py_INTERNAL_ROP_LEAVES_H
#define Py_INTERNAL_ROP_LEAVES_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_rop_externs_frame.h"
#include "pycore_rop_externs_call.h"
#include "pycore_rop_externs_attr.h"
#include "pycore_rop_externs_ops.h"

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_LEAVES_H */
