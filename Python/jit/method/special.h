/*
 * Thin compatibility header forwarding Method-JIT specialization declarations
 * to Python/jit/method/lower/lower.h so existing callers (expand.c,
 * inline_call.c, codegen.c) require no include-path changes.
 */

#ifndef Py_JIT_METHOD_SPECIAL_H
#define Py_JIT_METHOD_SPECIAL_H

#include "lower/lower.h"

#endif /* !Py_JIT_METHOD_SPECIAL_H */
