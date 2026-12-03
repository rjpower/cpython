/* The zone of one trace compilation (Include/internal/pycore_trace_zone.h) */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_zone.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#define ALIGN 16
#define ROUND(n) (((n) + ALIGN - 1) & ~(size_t)(ALIGN - 1))

struct _PyTraceChunk {
    _PyTraceChunk *next;
    size_t size;            // bytes after the header
    size_t used;
    size_t pad;             // the header is a multiple of ALIGN
};

#define HEADER ROUND(sizeof(_PyTraceChunk))

static inline char *
chunk_data(_PyTraceChunk *c)
{
    return (char *)c + HEADER;
}

/* A block that outlives the compilation: its header links it into the zone
 * until the backend takes it */
struct _PyTraceOwned {
    struct _PyTraceOwned *next;
    size_t pad;             // the header is a multiple of ALIGN
};

#define OWNED_HEADER ROUND(sizeof(struct _PyTraceOwned))

void *
_PyTraceZone_AllocOwned(_PyTraceZone *z, size_t size)
{
    struct _PyTraceOwned *o = PyMem_RawCalloc(1, OWNED_HEADER + size);
    if (o == NULL) {
        return NULL;
    }
    o->next = z->owned;
    z->owned = o;
    return (char *)o + OWNED_HEADER;
}

void
_PyTraceZone_Disown(_PyTraceZone *z, void *block)
{
    struct _PyTraceOwned *o = (struct _PyTraceOwned *)((char *)block - OWNED_HEADER);
    for (struct _PyTraceOwned **link = &z->owned; *link != NULL; link = &(*link)->next) {
        if (*link == o) {
            *link = o->next;
            return;
        }
    }
    Py_UNREACHABLE();
}

void
_PyTraceOwned_Free(void *block)
{
    if (block != NULL) {
        PyMem_RawFree((char *)block - OWNED_HEADER);
    }
}

static void
free_owned(_PyTraceZone *z)
{
    while (z->owned != NULL) {
        struct _PyTraceOwned *o = z->owned;
        z->owned = o->next;
        PyMem_RawFree(o);
    }
}

void
_PyTraceZone_Init(_PyTraceZone *z)
{
    memset(z, 0, sizeof(*z));
}

static _PyTraceChunk *
new_chunk(_PyTraceZone *z, size_t size)
{
    _PyTraceChunk *c = PyMem_RawMalloc(HEADER + size);
    if (c == NULL) {
        return NULL;
    }
    c->next = NULL;
    c->size = size;
    c->used = 0;
    z->retained += size;
    z->nchunks++;
    return c;
}

void *
_PyTraceZone_Alloc(_PyTraceZone *z, size_t size)
{
    size = ROUND(size ? size : 1);
    if (size > _PyTRACE_ZONE_CHUNK) {
        /* Its own chunk, behind the current one, which keeps filling; the
           first chunk is a regular one */
        if (z->cur == NULL && _PyTraceZone_Alloc(z, ALIGN) == NULL) {
            return NULL;
        }
        _PyTraceChunk *c = new_chunk(z, size);
        if (c == NULL) {
            return NULL;
        }
        c->next = z->cur->next;
        z->cur->next = c;
        c->used = size;
        z->used += size;
        z->last = NULL;
        return memset(chunk_data(c), 0, size);
    }
    _PyTraceChunk *c = z->cur;
    if (c == NULL || c->size - c->used < size) {
        /* The next chunk that has room (one kept by Reset), else a new one */
        _PyTraceChunk *prev = c;
        c = c == NULL ? z->first : c->next;
        while (c != NULL && c->size - c->used < size) {
            prev = c;
            c = c->next;
        }
        if (c == NULL) {
            c = new_chunk(z, _PyTRACE_ZONE_CHUNK);
            if (c == NULL) {
                return NULL;
            }
            if (prev == NULL) {
                z->first = c;
            }
            else {
                c->next = prev->next;
                prev->next = c;
            }
        }
        z->cur = c;
    }
    void *p = chunk_data(c) + c->used;
    c->used += size;
    z->used += size;
    z->last = p;
    z->last_size = size;
    return memset(p, 0, size);
}

void *
_PyTraceZone_Grow(_PyTraceZone *z, void *p, size_t old, size_t new)
{
    if (p == NULL || old == 0) {
        return _PyTraceZone_Alloc(z, new);
    }
    if (new <= old) {
        return p;
    }
    size_t rounded = ROUND(new);
    if (p == z->last) {
        _PyTraceChunk *c = z->cur;
        size_t more = rounded - z->last_size;
        if (c->size - c->used >= more) {
            c->used += more;
            z->used += more;
            z->last_size = rounded;
            memset((char *)p + old, 0, rounded - old);
            return p;
        }
    }
    void *q = _PyTraceZone_Alloc(z, new);
    if (q == NULL) {
        return NULL;
    }
    return memcpy(q, p, old);
}

void
_PyTraceZone_Reset(_PyTraceZone *z)
{
    /* Keep chunks of the regular size up to the bound; free the rest,
       the large ones among them */
    _PyTraceChunk **link = &z->first;
    size_t kept = 0;
    while (*link != NULL) {
        _PyTraceChunk *c = *link;
        int keep = c == z->first ||
                   (c->size == _PyTRACE_ZONE_CHUNK &&
                    kept + c->size <= _PyTRACE_ZONE_RETAIN);
        if (keep) {
            c->used = 0;
            kept += c->size;
            link = &c->next;
            continue;
        }
        *link = c->next;
        z->retained -= c->size;
        z->nchunks--;
        PyMem_RawFree(c);
    }
    free_owned(z);
    z->cur = z->first;
    z->last = NULL;
    z->last_size = 0;
    z->used = 0;
}

void
_PyTraceZone_Fini(_PyTraceZone *z)
{
    free_owned(z);
    _PyTraceChunk *c = z->first;
    while (c != NULL) {
        _PyTraceChunk *next = c->next;
        PyMem_RawFree(c);
        c = next;
    }
    memset(z, 0, sizeof(*z));
}

#endif
