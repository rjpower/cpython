/* AArch64 DWARF/ELF unwind target descriptor
 * (Include/internal/pycore_jit_unwind.h, Python/jit/core/unwind.c). */

#include "Python.h"
#include "pycore_jit_unwind.h"

#if defined(PY_HAVE_PERF_TRAMPOLINE) || defined(_PY_JIT_SUPPORTED)

#if defined(_PY_JIT_SUPPORTED) && defined(__linux__)
#include <elf.h>
#define AARCH64_ELF_MACHINE EM_AARCH64
#else
#define AARCH64_ELF_MACHINE 183  /* EM_AARCH64 */
#endif

const _PyJitUnwindTarget _PyJitUnwind_Target = {
    .code_align_factor = 4,
    .sp_reg = DWRF_REG_SP,
    .ra_reg = DWRF_REG_RA,
    .initial_cfa_offset = 0,
    .ra_saved_offset_words = 0,
    .elf_machine = AARCH64_ELF_MACHINE,
};

#endif  /* PY_HAVE_PERF_TRAMPOLINE || _PY_JIT_SUPPORTED */
