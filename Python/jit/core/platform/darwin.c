/*
 * Darwin (macOS) implementation of the _PyJitOs_* primitives declared in
 * core/platform.h, consumed by core/memory.c and core/unwind.c.
 *
 * Locates __TEXT via dladdr/getsegmentdata, manages mmap/mprotect/madvise
 * and sys_icache_invalidate, and passes the inner FDE pointer to Apple
 * libunwind's __register_frame/__deregister_frame.
 *
 * On Apple Silicon (__aarch64__), code pages use a single MAP_JIT region
 * guarded per thread by map_jit_rw_depth and pthread_jit_write_protect_np(),
 * while data pages allocate separate RW mappings outside MAP_JIT; gdb
 * symbol hooks are no-ops.
 */

#include "Python.h"
#include "platform.h"

#ifdef _PY_JIT_SUPPORTED

#include <dlfcn.h>                      // dladdr()
#include <libkern/OSCacheControl.h>     // sys_icache_invalidate()
#include <mach-o/getsect.h>             // getsegmentdata()
#include <mach-o/loader.h>              // struct mach_header_64
#include <pthread.h>                    // pthread_jit_write_protect_np()
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---- Text and virtual-memory primitives ---- */

size_t
_PyJitOs_PageSize(void)
{
    long page_size = sysconf(_SC_PAGESIZE);
    return page_size > 0 ? (size_t)page_size : 0;
}

int
_PyJitOs_FindTextRange(uintptr_t *lo, uintptr_t *hi)
{
    Dl_info dli;
    if (!dladdr((const void *)&_PyJitOs_FindTextRange, &dli) ||
        dli.dli_fbase == NULL)
    {
        return -1;
    }
    unsigned long seg_size = 0;
    uint8_t *seg = getsegmentdata((const struct mach_header_64 *)dli.dli_fbase,
                                  "__TEXT", &seg_size);
    if (seg == NULL || seg_size == 0) {
        return -1;
    }
    *lo = (uintptr_t)seg;
    *hi = *lo + (uintptr_t)seg_size;
    return 0;
}

#if defined(__aarch64__)

/* Per-thread nested unsealed code-block depth for Apple Silicon MAP_JIT.
 * Hardware W^X (pthread_jit_write_protect_np) is per-thread, so each thread
 * maintains its own nesting counter and must pair Begin/End on the same thread. */
static _Thread_local size_t map_jit_rw_depth;

void *
_PyJitOs_ReserveRange(void *hint, size_t size, int for_code)
{
    if (for_code) {
        /* Apple Silicon permits a single MAP_JIT region per process with
         * hardware-enforced per-thread W^X (pthread_jit_write_protect_np). */
        void *p = mmap(NULL, size,
                       PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            return NULL;
        }
        pthread_jit_write_protect_np(1);
        return p;
    }
    void *p = mmap(hint, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return NULL;
    }
    if (hint != NULL && p != hint) {
        munmap(p, size);
        return NULL;
    }
    return p;
}

int
_PyJitOs_Protect(void *addr, size_t len, int prot)
{
    /* Apple Silicon MAP_JIT pages remain mapped RWX and enforce W^X
     * per-thread via pthread_jit_write_protect_np(); mprotect() is not
     * used on them. */
    (void)addr;
    (void)len;
    (void)prot;
    return 0;
}

void
_PyJitOs_CodeWriteBegin(void)
{
    if (map_jit_rw_depth++ == 0) {
        pthread_jit_write_protect_np(0);
    }
}

void
_PyJitOs_CodeWriteEnd(void)
{
    assert(map_jit_rw_depth > 0);
    if (--map_jit_rw_depth == 0) {
        pthread_jit_write_protect_np(1);
    }
}

int
_PyJitOs_NeedsSeparateDataPages(void)
{
    return 1;
}

#else  /* x86_64-apple-darwin */

void *
_PyJitOs_ReserveRange(void *hint, size_t size, int for_code)
{
    (void)for_code;
    void *p = mmap(hint, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return NULL;
    }
    if (hint != NULL && p != hint) {
        munmap(p, size);
        return NULL;
    }
    return p;
}

int
_PyJitOs_Protect(void *addr, size_t len, int prot)
{
    int os_prot = PROT_NONE;
    if (prot & _PyJIT_OS_PROT_READ) {
        os_prot |= PROT_READ;
    }
    if (prot & _PyJIT_OS_PROT_WRITE) {
        os_prot |= PROT_WRITE;
    }
    if (prot & _PyJIT_OS_PROT_EXEC) {
        os_prot |= PROT_EXEC;
    }
    return mprotect(addr, len, os_prot);
}

void
_PyJitOs_CodeWriteBegin(void)
{
}

void
_PyJitOs_CodeWriteEnd(void)
{
}

int
_PyJitOs_NeedsSeparateDataPages(void)
{
    return 0;
}

#endif  /* __aarch64__ */

void
_PyJitOs_UnmapRange(void *addr, size_t size)
{
    (void)munmap(addr, size);
}

int
_PyJitOs_DiscardPages(void *addr, size_t len)
{
#ifdef MADV_FREE
    return madvise(addr, len, MADV_FREE);
#else
    return madvise(addr, len, MADV_DONTNEED);
#endif
}

void
_PyJitOs_FlushIcache(void *start, size_t size)
{
    sys_icache_invalidate(start, size);
}

int
_PyJitOs_SupportsThp(void)
{
    return 0;
}

int
_PyJitOs_PromoteThp(void *addr, size_t len)
{
    (void)addr;
    (void)len;
    return 0;
}

void *
_PyJitOs_AllocDataPages(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

void
_PyJitOs_FreeDataPages(void *addr, size_t size)
{
    (void)munmap(addr, size);
}

/* ---- Unwind and debugger primitives ---- */

/* Unlike libgcc, Apple libunwind's __register_frame / __deregister_frame
 * expect a pointer to a single FDE rather than a zero-terminated CIE+FDE
 * table. */
static const void *
darwin_fde_ptr(const uint8_t *eh_frame)
{
    uint32_t cie_len = 0;
    memcpy(&cie_len, eh_frame, sizeof(cie_len));
    return eh_frame + 4 + cie_len;
}

void
_PyJitOs_RegisterEhFrame(const uint8_t *eh_frame)
{
    __register_frame(darwin_fde_ptr(eh_frame));
}

void
_PyJitOs_DeregisterEhFrame(const uint8_t *eh_frame)
{
    __deregister_frame(darwin_fde_ptr(eh_frame));
}

struct jit_code_entry *
_PyJitOs_GdbRegister(const _PyJitCode *hot, const _PyJitCode *cold,
                     const _PyJitUnwindEntry *entry, const char *name)
{
    (void)hot;
    (void)cold;
    (void)entry;
    (void)name;
    return NULL;
}

void
_PyJitOs_GdbDeregister(struct jit_code_entry *entry)
{
    (void)entry;
}

void
_PyJitOs_GdbAfterForkChild(void)
{
}

#endif  /* _PY_JIT_SUPPORTED */
