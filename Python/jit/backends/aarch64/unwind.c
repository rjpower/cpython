/*
 * AArch64 DWARF/ELF unwind descriptor (_PyJitUnwind_Target) and executable
 * code-reservation sizing (_PyJIT_CODE_RESERVATION_SIZE, _PyJIT_CODE_MAX_SPAN)
 * consumed by core/unwind.c and core/memory.c.
 *
 * The 128 MiB reservation guarantees every intra-reservation hot<->cold branch
 * fits in a single +-128 MiB B/BL; ELF/DWARF FDE serialization and virtual
 * memory management live in Python/jit/core/{unwind,memory}.c.
 */

#include "Python.h"
#include "pycore_jit_unwind.h"

#if defined(PY_HAVE_PERF_TRAMPOLINE) || defined(_PY_JIT_SUPPORTED)

const _PyJitUnwindTarget _PyJitUnwind_Target = {
    .code_align_factor = 4,
    .sp_reg = DWRF_REG_SP,
    .ra_reg = DWRF_REG_RA,
    .initial_cfa_offset = 0,
    .ra_saved_offset_words = 0,
    .elf_machine = 183,  /* EM_AARCH64 */
};

#endif  /* PY_HAVE_PERF_TRAMPOLINE || _PY_JIT_SUPPORTED */

#ifdef _PY_JIT_SUPPORTED

/* AArch64 direct B/BL reach is +-128 MiB: a 128 MiB reservation guarantees
 * every intra-reservation hot<->cold branch fits in a single 4-byte B/BL
 * (max span 128 MiB - 4 = +0x07FFFFFC).  Prefer placing the reservation near
 * .text, but do not fail if the OS maps it farther away (e.g. Darwin MAP_JIT):
 * out-of-range C calls automatically use MOVZ/MOVK + BLR. */
const size_t _PyJIT_CODE_RESERVATION_SIZE = (size_t)128 << 20;
const uintptr_t _PyJIT_CODE_MAX_SPAN = ((uintptr_t)1 << 31) - ((uintptr_t)1 << 20);
const int _PyJIT_CODE_SPAN_REQUIRED = 0;

#endif  /* _PY_JIT_SUPPORTED */
