/*
 * Bump-pointer chunk allocator, vector growth, and disownable heap blocks
 * backing _PyJitZone (core/api/jit_zone.h).
 *
 * Regular allocations bump-allocate 16-byte aligned slices inside 64 KiB
 * chunks; oversized requests receive a dedicated chunk inserted behind cur so
 * regular chunk filling continues uninterrupted.  Reset reclaims un-disowned
 * AllocOwned blocks, oversized chunks, and regular chunks beyond
 * _PyTRACE_ZONE_RETAIN while retaining the remaining regular chunks for reuse.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_zone.h"

#ifdef _PY_JIT_SUPPORTED

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ALIGN 16
#define ROUND(n) (((n) + ALIGN - 1) & ~(size_t)(ALIGN - 1))

static inline int
zone_round_size(size_t n, size_t *out)
{
    if (n == 0) {
        n = 1;
    }
    if (n > SIZE_MAX - (ALIGN - 1)) {
        return 0;
    }
    *out = ROUND(n);
    return 1;
}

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
_PyJitZone_AllocOwned(_PyJitZone *z, size_t size)
{
    if (size > SIZE_MAX - OWNED_HEADER) {
        return NULL;
    }
    struct _PyTraceOwned *o = calloc(1, OWNED_HEADER + size);
    if (o == NULL) {
        return NULL;
    }
    o->next = z->owned;
    z->owned = o;
    return (char *)o + OWNED_HEADER;
}

void
_PyJitZone_Disown(_PyJitZone *z, void *block)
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
        free((char *)block - OWNED_HEADER);
    }
}

static void
free_owned(_PyJitZone *z)
{
    while (z->owned != NULL) {
        struct _PyTraceOwned *o = z->owned;
        z->owned = o->next;
        free(o);
    }
}

void
_PyJitZone_Init(_PyJitZone *z)
{
    memset(z, 0, sizeof(*z));
}

static _PyTraceChunk *
new_chunk(_PyJitZone *z, size_t size)
{
    if (size > SIZE_MAX - HEADER) {
        return NULL;
    }
    _PyTraceChunk *c = malloc(HEADER + size);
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
_PyJitZone_AllocRaw(_PyJitZone *z, size_t size)
{
    if (!zone_round_size(size, &size)) {
        return NULL;
    }
    if (size > _PyTRACE_ZONE_CHUNK) {
        /* Its own chunk, behind the current one, which keeps filling; the
           first chunk is a regular one */
        if (z->cur == NULL && _PyJitZone_AllocRaw(z, ALIGN) == NULL) {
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
        return chunk_data(c);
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
    return p;
}

void *
_PyJitZone_Alloc(_PyJitZone *z, size_t size)
{
    size_t rounded;
    if (!zone_round_size(size, &rounded)) {
        return NULL;
    }
    void *p = _PyJitZone_AllocRaw(z, rounded);
    if (p == NULL) {
        return NULL;
    }
    return memset(p, 0, rounded);
}

static void *
zone_grow_impl(_PyJitZone *z, void *p, size_t old, size_t new, int zero_tail)
{
    if (p == NULL || old == 0) {
        return zero_tail ? _PyJitZone_Alloc(z, new) : _PyJitZone_AllocRaw(z, new);
    }
    if (new <= old) {
        return p;
    }
    size_t rounded;
    if (!zone_round_size(new, &rounded)) {
        return NULL;
    }
    if (p == z->last) {
        _PyTraceChunk *c = z->cur;
        size_t more = rounded - z->last_size;
        if (c->size - c->used >= more) {
            c->used += more;
            z->used += more;
            z->last_size = rounded;
            if (zero_tail) {
                memset((char *)p + old, 0, rounded - old);
            }
            return p;
        }
    }
    void *q = zero_tail ? _PyJitZone_Alloc(z, new) : _PyJitZone_AllocRaw(z, new);
    if (q == NULL) {
        return NULL;
    }
    return memcpy(q, p, old);
}

void *
_PyJitZone_Grow(_PyJitZone *z, void *p, size_t old, size_t new)
{
    return zone_grow_impl(z, p, old, new, 1);
}

void *
_PyJitZone_GrowRaw(_PyJitZone *z, void *p, size_t old, size_t new)
{
    return zone_grow_impl(z, p, old, new, 0);
}

void
_PyJitZone_Reset(_PyJitZone *z)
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
        free(c);
    }
    free_owned(z);
    z->cur = z->first;
    z->last = NULL;
    z->last_size = 0;
    z->used = 0;
}

void
_PyJitZone_Fini(_PyJitZone *z)
{
    free_owned(z);
    _PyTraceChunk *c = z->first;
    while (c != NULL) {
        _PyTraceChunk *next = c->next;
        free(c);
        c = next;
    }
    memset(z, 0, sizeof(*z));
}

#endif
