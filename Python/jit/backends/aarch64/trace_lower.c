/* AArch64 Trace-JIT MACHINE-op lowering placeholder (compiled as empty TU
 * while _PY_JIT_SUPPORTED is unset on AArch64). */

#include "Python.h"
#include "pycore_jit_memory.h"

#ifdef _PY_JIT_SUPPORTED
#include "masm.h"
#  error "AArch64 JIT backend is not yet implemented"
#endif
