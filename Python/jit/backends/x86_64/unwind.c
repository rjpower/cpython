/* x86-64 DWARF/ELF unwind target descriptor
 * (Include/internal/pycore_jit_unwind.h, Python/jit_unwind.c). */

#include "Python.h"
#include "pycore_jit_unwind.h"

#if defined(PY_HAVE_PERF_TRAMPOLINE) || defined(_PY_JIT_SUPPORTED)

#if defined(_PY_JIT_SUPPORTED) && defined(__linux__)
#include <elf.h>
#define X64_ELF_MACHINE EM_X86_64
#else
#define X64_ELF_MACHINE 62  /* EM_X86_64 */
#endif

const _PyJitUnwindTarget _PyJitUnwind_Target = {
    .code_align_factor = 1,
    .sp_reg = DWRF_REG_SP,
    .ra_reg = DWRF_REG_RA,
    .initial_cfa_offset = (uint8_t)sizeof(uintptr_t),
    .ra_saved_offset_words = 1,
    .elf_machine = X64_ELF_MACHINE,
};

#endif  /* PY_HAVE_PERF_TRAMPOLINE || _PY_JIT_SUPPORTED */
