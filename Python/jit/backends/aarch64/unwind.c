/* AArch64 DWARF/ELF unwind and code-memory target descriptors
 * (Include/internal/pycore_jit_unwind.h, Include/internal/pycore_jit_memory.h). */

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

/* AArch64 direct B/BL reach is +-128 MiB; keep the reservation within 64 MiB
 * so hot<->cold branches always fit in a single B instruction. */
const size_t _PyJIT_CODE_RESERVATION_SIZE = (size_t)64 << 20;
const uintptr_t _PyJIT_CODE_MAX_SPAN = ((uintptr_t)1 << 27) - ((uintptr_t)1 << 20);

#endif  /* _PY_JIT_SUPPORTED */
