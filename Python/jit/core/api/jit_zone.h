/*
 * Compilation-scoped bump-pointer scratch zones and disownable heap blocks.
 *
 * _PyJitZone supplies 16-byte aligned scratch storage for IR construction,
 * optimization passes, verification, and code generation.  Alloc, Grow,
 * Reserve, and ReserveArray zero-fill new storage; AllocRaw, GrowRaw, and
 * ReserveArrayRaw leave new storage uninitialized.  Reset frees excess
 * chunks beyond _PyTRACE_ZONE_RETAIN while retaining regular chunks for reuse
 * across compilations, invalidating every prior zone pointer.
 *
 * Allocate metadata referenced by published traces via AllocOwned; the zone
 * frees it on failure, and Disown transfers ownership to the compiled trace.
 * Long-lived executable and data pages are managed in core/memory.c.
 */

#ifndef Py_JIT_CORE_API_ZONE_H
#define Py_JIT_CORE_API_ZONE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdbool.h>
#include "Python.h"

/* Enforce return-value checking at compile time (GCC rejects even (void)
 * casts under -Werror=unused-result). */
#ifndef JIT_MUST_USE
#  if defined(__GNUC__) || defined(__clang__)
#    define JIT_MUST_USE __attribute__((warn_unused_result))
#  else
#    define JIT_MUST_USE
#  endif
#endif

/* Strong convergence result for fixed-point analyses (dominator idom, frame
 * and template liveness, cyclic dataflow, LICM). Solvers return JIT_MUST_USE
 * JitConvergence so callers must inspect `.converged` and fail closed. */
typedef struct {
    bool converged;
} JitConvergence;

static inline JitConvergence
jit_convergence(bool converged)
{
    JitConvergence c = {converged};
    return c;
}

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

/* Like _PyJitZone_Grow, but leaves the extended tail [old, new) uninitialized
 * for callers whose element constructors initialize every newly-live entry. */
PyAPI_FUNC(void *) _PyJitZone_GrowRaw(_PyJitZone *z, void *p, size_t old, size_t new);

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

/* Overflow-checked zeroed array allocation of n items of elem_size bytes.
 * Returns NULL on size_t multiplication overflow or allocation failure. */
static inline void *
_PyJitZone_ReserveArray(_PyJitZone *z, size_t n, size_t elem_size)
{
    if (elem_size != 0 && n > SIZE_MAX / elem_size) {
        return NULL;
    }
    return _PyJitZone_Alloc(z, n * elem_size);
}

/* Overflow-checked uninitialized array allocation of n items of elem_size
 * bytes.  Returns NULL on size_t multiplication overflow or allocation failure. */
static inline void *
_PyJitZone_ReserveArrayRaw(_PyJitZone *z, size_t n, size_t elem_size)
{
    if (elem_size != 0 && n > SIZE_MAX / elem_size) {
        return NULL;
    }
    return _PyJitZone_AllocRaw(z, n * elem_size);
}

/* Make room for n more items of size bytes in the vector *items (len used,
 * *cap allocated), doubling from 16 with checked uint32_t and size_t
 * arithmetic; leaves *items and *cap intact and returns -1 on failure. */
static inline int
_PyJitZone_Reserve(_PyJitZone *z, void **items, uint32_t *cap, uint32_t len,
                     uint32_t n, size_t size)
{
    if (n > UINT32_MAX - len) {
        return -1;
    }
    uint32_t need = len + n;
    if (need <= *cap) {
        return 0;
    }
    uint32_t want = *cap ? *cap : 16u;
    while (want < need) {
        if (want > UINT32_MAX / 2u) {
            want = need;
            break;
        }
        want *= 2u;
    }
    if (size != 0 &&
        ((size_t)*cap > SIZE_MAX / size || (size_t)want > SIZE_MAX / size))
    {
        return -1;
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
