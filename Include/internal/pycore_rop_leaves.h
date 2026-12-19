/*
 * Ordered umbrella include of the four domain ROP leaf headers
 * (pycore_rop_externs_{frame,call,attr,ops}.h), shared by the interpreter
 * evaluator and Python/jit/ir/ir.c via generated_jit_ops.c.h.
 *
 * Keep the include order acyclic; individual leaf declarations and bodies live
 * in pycore_rop_externs_*.h and Python/rop_externs_*.c.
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
