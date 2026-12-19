/*
 * OS abstraction boundary for JIT virtual memory reservations, W^X page
 * protection, icache invalidation, THP promotion, .eh_frame unwind
 * registration, and gdb JIT symbol registration.
 *
 * Consumed by core/memory.c and core/unwind.c and implemented per OS in
 * core/platform/linux.c and core/platform/darwin.c.
 *
 * On platforms with per-thread hardware W^X (Apple Silicon MAP_JIT), write
 * scopes nest per thread via _PyJitOs_CodeWriteBegin() /
 * _PyJitOs_CodeWriteEnd() and must pair symmetrically on the same thread;
 * data pages use separate RW mappings outside MAP_JIT.
 */

#ifndef Py_JIT_CORE_PLATFORM_H
#define Py_JIT_CORE_PLATFORM_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED, _PyJitCode
#include "pycore_jit_unwind.h"      // _PyJitUnwindEntry

#ifdef _PY_JIT_SUPPORTED

#include <stddef.h>
#include <stdint.h>

/* Protection flags passed to _PyJitOs_Protect(). */
enum {
    _PyJIT_OS_PROT_NONE  = 0,
    _PyJIT_OS_PROT_READ  = 1 << 0,
    _PyJIT_OS_PROT_WRITE = 1 << 1,
    _PyJIT_OS_PROT_EXEC  = 1 << 2,
};

struct jit_code_entry;

/* ---- Text and virtual-memory primitives ---- */

/* Return the OS virtual memory page size in bytes, or 0 on failure. */
extern size_t _PyJitOs_PageSize(void);

/* Locate the [lo, hi) address bounds of the loaded image (executable or
 * libpython) containing the interpreter.  Returns 0 on success, -1 on error. */
extern int _PyJitOs_FindTextRange(uintptr_t *lo, uintptr_t *hi);

/* Reserve a contiguous virtual address range of `size` bytes.
 * When `for_code` is non-zero on Apple Silicon (MAP_JIT), allocates the
 * process's RWX MAP_JIT code region (ignoring `hint`) and leaves per-thread
 * W^X write protection enabled (RX).  Elsewhere, attempts a PROT_NONE
 * reservation at exact address `hint` (when non-NULL) without replacing
 * existing mappings.  Returns the mapped base address, or NULL on failure. */
extern void *_PyJitOs_ReserveRange(void *hint, size_t size, int for_code);

/* Release a mapping previously returned by _PyJitOs_ReserveRange(). */
extern void _PyJitOs_UnmapRange(void *addr, size_t size);

/* Change page protections on [addr, addr + len) using _PyJIT_OS_PROT_* bits.
 * No-op returning 0 on Apple Silicon MAP_JIT pages (which enforce per-thread
 * W^X via _PyJitOs_CodeWriteBegin / _PyJitOs_CodeWriteEnd).
 * Returns 0 on success, -1 on failure. */
extern int _PyJitOs_Protect(void *addr, size_t len, int prot);

/* Advise the OS to discard physical pages backing [addr, addr + len).
 * Returns 0 on success, -1 on failure. */
extern int _PyJitOs_DiscardPages(void *addr, size_t len);

/* Bracket writes to JIT code memory on platforms with per-thread hardware W^X
 * (e.g. Apple Silicon MAP_JIT).  Nesting depth is tracked per thread, so each
 * Begin MUST be paired with a matching End on the same thread (Alloc/Unseal
 * paired with Seal/Free, and Patch bracketed internally).  No-ops on platforms
 * using per-page mprotect(). */
extern void _PyJitOs_CodeWriteBegin(void);
extern void _PyJitOs_CodeWriteEnd(void);

/* Ensure instruction-cache coherency for newly written or patched code in
 * [start, start + size). */
extern void _PyJitOs_FlushIcache(void *start, size_t size);

/* Return non-zero if 2 MiB transparent huge page (THP) chunk promotion is
 * supported on this OS, and advise/collapse a chunk to THP. */
extern int _PyJitOs_SupportsThp(void);
extern int _PyJitOs_PromoteThp(void *addr, size_t len);

/* Permanently read-write data pages (e.g. trace loop counters).  Platforms
 * with per-thread hardware W^X on code pages (Apple Silicon MAP_JIT) return 1
 * from _PyJitOs_NeedsSeparateDataPages() so counters live in normal RW memory
 * outside the MAP_JIT region. */
extern int _PyJitOs_NeedsSeparateDataPages(void);
extern void *_PyJitOs_AllocDataPages(size_t size);
extern void _PyJitOs_FreeDataPages(void *addr, size_t size);

/* ---- Unwind and debugger primitives ---- */

/* Register / deregister a zero-terminated CIE+FDE .eh_frame buffer with the
 * platform unwinder (libgcc table pointer on Linux; Apple libunwind FDE
 * pointer on Darwin). */
extern void __register_frame(const void *);
extern void __deregister_frame(const void *);
extern void _PyJitOs_RegisterEhFrame(const uint8_t *eh_frame);
extern void _PyJitOs_DeregisterEhFrame(const uint8_t *eh_frame);

/* Register / deregister a JIT unit with the platform debugger interface
 * (gdb ELF JIT interface on Linux; no-op on Darwin). */
extern struct jit_code_entry *_PyJitOs_GdbRegister(
    const _PyJitCode *hot, const _PyJitCode *cold,
    const _PyJitUnwindEntry *entry, const char *name);
extern void _PyJitOs_GdbDeregister(struct jit_code_entry *entry);
extern void _PyJitOs_GdbAfterForkChild(void);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_PLATFORM_H */
