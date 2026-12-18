/*
 * Owns the ordered umbrella include of all domain ROP leaf headers.
 * Layer 1 — shared by the interpreter evaluator and Python/jit/ir/ir.c via generated_jit_ops.c.h.
 * Invariant — domain extern headers are included in strict dependency order with zero circularity.
 * Excludes individual leaf definitions, which live in Python/rop_externs_*.c and pycore_rop_externs_*.h.
 */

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
