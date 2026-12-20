/*
 * x86-64 DWARF/ELF unwind descriptor (_PyJitUnwind_Target) and executable
 * code-reservation sizing (_PyJIT_CODE_RESERVATION_SIZE, _PyJIT_CODE_MAX_SPAN)
 * consumed by core/unwind.c and core/memory.c.
 *
 * The 512 MiB reservation and < 2 GiB max span keep all JIT-to-text calls
 * within signed rel32 reach; ELF/DWARF FDE serialization and virtual memory
 * management live in Python/jit/core/{unwind,memory}.c.
 */

#include "Python.h"
#include "pycore_jit_unwind.h"

#if defined(PY_HAVE_PERF_TRAMPOLINE) || defined(_PY_JIT_SUPPORTED)

const _PyJitUnwindTarget _PyJitUnwind_Target = {
    .code_align_factor = 1,
    .sp_reg = DWRF_REG_SP,
    .ra_reg = DWRF_REG_RA,
    .initial_cfa_offset = (uint8_t)sizeof(uintptr_t),
    .ra_saved_offset_words = 1,
    .elf_machine = 62,  /* EM_X86_64 */
};

#endif  /* PY_HAVE_PERF_TRAMPOLINE || _PY_JIT_SUPPORTED */

#ifdef _PY_JIT_SUPPORTED

/* Every call from the reservation to the text must stay below 2 GiB.  The
 * slack covers the rel32 field's own offset and rounding. */
const size_t _PyJIT_CODE_RESERVATION_SIZE = (size_t)512 << 20;
const uintptr_t _PyJIT_CODE_MAX_SPAN = ((uintptr_t)1 << 31) - ((uintptr_t)1 << 20);
const int _PyJIT_CODE_SPAN_REQUIRED = 1;

#endif  /* _PY_JIT_SUPPORTED */
