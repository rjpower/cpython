#ifndef Py_INTERNAL_TRACE_ZONE_H
#define Py_INTERNAL_TRACE_ZONE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "Python.h"

/* The memory of one trace compilation (Python/trace_zone.c).

   A compilation's memory has one lifetime, from the closed log to the
   installed trace: the log compiler's two walks, the emitter, the passes and
   their analyses, the verifier and the backend's scratch allocate from its
   zone, and nothing is freed one by one.  The zone is a chain of chunks that
   a bump pointer fills; a request larger than a chunk gets a chunk of its
   own.  Memory is zeroed and 16-byte aligned.  Reset gives it all back at
   once and keeps the chunks up to a high-water bound, so that a steady
   state does not call malloc.

   What outlives the compilation (_PyCompiledTrace and its exit
   information) is not in the zone. */

#define _PyTRACE_ZONE_CHUNK (64 * 1024)
/* Reset frees the chunks beyond this many bytes (the first stays) */
#define _PyTRACE_ZONE_RETAIN (1024 * 1024)

typedef struct _PyTraceChunk _PyTraceChunk;

typedef struct _PyTraceZone {
    _PyTraceChunk *first;   // the chain; first is never freed by Reset
    _PyTraceChunk *cur;     // the chunk the bump pointer fills
    void *last;             // the latest allocation, which Grow extends
    size_t last_size;
    size_t used;            // bytes handed out since the last Reset
    size_t retained;        // the chunks' bytes
    uint32_t nchunks;
} _PyTraceZone;

/* The zone owns no chunk until its first allocation */
PyAPI_FUNC(void) _PyTraceZone_Init(_PyTraceZone *z);

/* size bytes of zeroed memory, or NULL */
PyAPI_FUNC(void *) _PyTraceZone_Alloc(_PyTraceZone *z, size_t size);

/* A vector's growth: p, of old bytes, becomes new bytes with the old
 * contents and zeroed tail.  In place when p is the zone's last allocation
 * and fits its chunk, else a copy (the old block stays until Reset).  NULL
 * on failure, with p intact. */
PyAPI_FUNC(void *) _PyTraceZone_Grow(_PyTraceZone *z, void *p, size_t old, size_t new);

/* Every allocation goes; the first chunk stays, and so do the others up to
 * _PyTRACE_ZONE_RETAIN bytes */
PyAPI_FUNC(void) _PyTraceZone_Reset(_PyTraceZone *z);

/* Free every chunk */
PyAPI_FUNC(void) _PyTraceZone_Fini(_PyTraceZone *z);

/* Make room for n more items of size bytes in the vector *items (len used,
 * *cap allocated), doubling from 16; -1 on failure */
static inline int
_PyTraceZone_Reserve(_PyTraceZone *z, void **items, uint32_t *cap, uint32_t len,
                     uint32_t n, size_t size)
{
    if (len + n <= *cap) {
        return 0;
    }
    uint32_t want = *cap ? *cap : 16;
    while (want < len + n) {
        want *= 2;
    }
    void *more = _PyTraceZone_Grow(z, *items, (size_t)*cap * size, (size_t)want * size);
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
#endif /* !Py_INTERNAL_TRACE_ZONE_H */
