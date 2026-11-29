#ifndef Py_INTERNAL_JIT_SUPPORT_H
#define Py_INTERNAL_JIT_SUPPORT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED, _PyJitCode

/* The stencil image (Python/jit_support.c): the baseline JIT's table of
   stencils, the support image that the stencils reach (their local
   functions and constants), which is copied once per process into the JIT's
   code region with a PLT entry for every symbol a stencil calls, and the
   patching of holes.  Units (Python/jit.c) and traces share it: generated
   code calls C by rel32, and through the image's PLT where that does not
   reach. */

#ifdef _PY_JIT_SUPPORTED

#include "pycore_jit_stencils.h"    // _PyJitStencil, _PyJitHole, _PyJitPart
#include "pycore_jit_unwind.h"      // _PyJitUnwind

/* The stencil of each handler, by handler id (Python/generated_jit_stencils.h) */
extern const _PyJitStencil *const _PyJit_StencilTable;

/* Copy the support image, once per process; returns 0 when it is there, -1
   if there is no code memory or a hole of the image does not reach */
extern int _PyJitSupport_Init(void);

/* After _PyJitSupport_Init(): the image's first byte, the offset from the
   thread pointer of the stencils' thread-local i, and the address of
   symbol's PLT entry, or 0 if no stencil calls the symbol */
extern uintptr_t _PyJitSupport_Base(void);
extern intptr_t _PyJitSupport_Tpoff(int i);
extern uintptr_t _PyJitSupport_PltEntry(uint16_t symbol);

/* Write hole h of a part copied to base, bound to S.  Returns -1 if a rel32
   does not reach or an immediate does not fit. */
extern int _PyJit_PatchHole(uint8_t *base, const _PyJitHole *h, uintptr_t S);

/* Bind an EXTERN hole of a part at base: the symbol, or for a call or a jump
   that does not reach it, the symbol's PLT entry.  Returns -1 if neither
   reaches; *via_plt counts the PLT's uses. */
extern int _PyJit_PatchExtern(uint8_t *base, const _PyJitHole *h, uint64_t *via_plt);

/* One part's rows of call frame information, from the stencil's own, at
   offset base of the code, up to limit bytes of it (a trimmed copy).  Each
   part's rows start from the CIE's rule; the registers that the parts
   before left saved are restored first.  saved is the set of those, by
   DWARF number. */
extern void _PyJit_PartRows(_PyJitUnwind *u, size_t *at, uint32_t *saved,
                            size_t base, const _PyJitPart *part, uint32_t limit);

/* The bytes of a frame for parts with ncfa ops in all */
extern size_t _PyJit_FrameBound(size_t nparts, size_t ncfa);

#endif  // _PY_JIT_SUPPORTED

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_SUPPORT_H */
