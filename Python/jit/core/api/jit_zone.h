/*
 * Owns compilation-scoped bump-pointer zone allocators and disownable heap blocks.
 * Layer 2 — provides transient scratch memory across IR building, passes, verification, and backends.
 * Invariant — zone allocations are zeroed, 16-byte aligned, and released together on reset up to the retain cap.
 * Excludes long-lived executable code pages and data pages, which live in core/memory.c.
 */

#ifndef Py_JIT_CORE_API_ZONE_H
#define Py_JIT_CORE_API_ZONE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "Python.h"

/* A compilation's memory has one lifetime, from the closed log to the
   installed trace: the log compiler's two walks, the emitter, the passes and
   their analyses, the verifier and the backend's scratch allocate from its
   zone, and nothing is freed one by one.  The zone is a chain of chunks that
   a bump pointer fills; a request larger than a chunk gets a chunk of its
   own.  Memory is zeroed and 16-byte aligned.  Reset gives it all back at
   once and keeps the chunks up to a high-water bound, so that a steady
   state does not call malloc.

   What outlives the compilation (_PyCompiledTrace and its exit
   information) is not in the zone.  A block that the trace is to keep
   (the callee records that its code reads, _PyJitIR.callees) is allocated
   with _PyJitZone_AllocOwned(): the zone frees it at Reset or Fini unless
   the backend has taken it (_PyJitZone_Disown()), after which the trace's
   free releases it (_PyTraceOwned_Free()). */

#define _PyTRACE_ZONE_CHUNK (64 * 1024)
/* Reset frees the chunks beyond this many bytes (the first stays) */
#define _PyTRACE_ZONE_RETAIN (1024 * 1024)

typedef struct _PyTraceChunk _PyTraceChunk;

typedef struct _PyJitZone {
    _PyTraceChunk *first;   // the chain; first is never freed by Reset
    _PyTraceChunk *cur;     // the chunk the bump pointer fills
    void *last;             // the latest allocation, which Grow extends
    size_t last_size;
    size_t used;            // bytes handed out since the last Reset
    size_t retained;        // the chunks' bytes
    uint32_t nchunks;
    struct _PyTraceOwned *owned;    // the blocks AllocOwned made and no one took
} _PyJitZone;

/* The zone owns no chunk until its first allocation */
PyAPI_FUNC(void) _PyJitZone_Init(_PyJitZone *z);

/* size bytes of zeroed memory, or NULL */
PyAPI_FUNC(void *) _PyJitZone_Alloc(_PyJitZone *z, size_t size);

/* size bytes of uninitialized 16-byte aligned memory, or NULL */
PyAPI_FUNC(void *) _PyJitZone_AllocRaw(_PyJitZone *z, size_t size);

/* A vector's growth: p, of old bytes, becomes new bytes with the old
 * contents and zeroed tail.  In place when p is the zone's last allocation
 * and fits its chunk, else a copy (the old block stays until Reset).  NULL
 * on failure, with p intact. */
PyAPI_FUNC(void *) _PyJitZone_Grow(_PyJitZone *z, void *p, size_t old, size_t new);

/* size bytes of zeroed memory outside the chunks, for something that outlives
 * the compilation, or NULL */
PyAPI_FUNC(void *) _PyJitZone_AllocOwned(_PyJitZone *z, size_t size);

/* The caller takes block, which AllocOwned made: it is no longer the zone's
 * to free, and the caller releases it with _PyTraceOwned_Free() */
PyAPI_FUNC(void) _PyJitZone_Disown(_PyJitZone *z, void *block);
PyAPI_FUNC(void) _PyTraceOwned_Free(void *block);

/* Every allocation goes; the first chunk stays, and so do the others up to
 * _PyTRACE_ZONE_RETAIN bytes */
PyAPI_FUNC(void) _PyJitZone_Reset(_PyJitZone *z);

/* Free every chunk */
PyAPI_FUNC(void) _PyJitZone_Fini(_PyJitZone *z);

/* Make room for n more items of size bytes in the vector *items (len used,
 * *cap allocated), doubling from 16; -1 on failure */
static inline int
_PyJitZone_Reserve(_PyJitZone *z, void **items, uint32_t *cap, uint32_t len,
                     uint32_t n, size_t size)
{
    if (len + n <= *cap) {
        return 0;
    }
    uint32_t want = *cap ? *cap : 16;
    while (want < len + n) {
        want *= 2;
    }
    void *more = _PyJitZone_Grow(z, *items, (size_t)*cap * size, (size_t)want * size);
    if (more == NULL) {
        return -1;
    }
    *items = more;
    *cap = want;
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_ZONE_H */
