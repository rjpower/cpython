#ifndef Py_INTERNAL_MIMALLOC_H
#define Py_INTERNAL_MIMALLOC_H

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#if defined(MIMALLOC_H) || defined(MIMALLOC_TYPES_H)
#  error "pycore_mimalloc.h must be included before mimalloc.h"
#endif

typedef enum {
    _Py_MIMALLOC_HEAP_MEM = 0,      // PyMem_Malloc() and friends
    _Py_MIMALLOC_HEAP_OBJECT = 1,   // non-GC objects
    _Py_MIMALLOC_HEAP_GC = 2,       // GC objects without pre-header
    _Py_MIMALLOC_HEAP_GC_PRE = 3,   // GC objects with 16B pre-header
    _Py_MIMALLOC_HEAP_GC_PRE8 = 4,  // GC objects with 8B pre-header (pure-Python managed dict)
    _Py_MIMALLOC_HEAP_COUNT
} _Py_mimalloc_heap_id;

#include "pycore_pymem.h"

#ifdef WITH_MIMALLOC
#  ifdef Py_GIL_DISABLED
#    define MI_PRIM_THREAD_ID   _Py_ThreadId
#  else
#    ifdef __cplusplus
extern "C" {
#    endif
#    ifndef Py_BUILD_CORE_MODULE
extern _Py_thread_local uintptr_t _Py_tss_mi_tid;
static inline uintptr_t
_Py_MimallocThreadId(void)
{
    uintptr_t tid = _Py_tss_mi_tid;
    if (tid != 0) {
        return tid;
    }
    return (uintptr_t)&_Py_tss_mi_tid & ~(uintptr_t)3u;
}
#    else
PyAPI_FUNC(uintptr_t) _Py_MimallocThreadIdFunc(void);
static inline uintptr_t
_Py_MimallocThreadId(void)
{
    return _Py_MimallocThreadIdFunc();
}
#    endif
#    ifdef __cplusplus
}
#    endif
#    define MI_PRIM_THREAD_ID   _Py_MimallocThreadId
#  endif
// Both collectors visit the blocks of exited threads' abandoned segments:
// the free-threaded one, and the tracing verifier (Python/gc_verify.c).
#  define MI_VISIT_ABANDONED  1
#  define MI_DEBUG_UNINIT     PYMEM_CLEANBYTE
#  define MI_DEBUG_FREED      PYMEM_DEADBYTE
#  define MI_DEBUG_PADDING    PYMEM_FORBIDDENBYTE
// Do not use transparent huge pages (THP). They increase RSS on Linux.
// See https://github.com/microsoft/mimalloc/blob/v2.5.2/readme.md#environment-options
#  define MI_NO_THP 1
// Do not use guarded allocations. The free-threaded GC does not support their block layout.
#  define MI_GUARDED 0
#ifdef Py_DEBUG
#  define MI_DEBUG 2
#else
#  define MI_DEBUG 0
#endif

#ifdef _Py_THREAD_SANITIZER
#  define MI_TSAN 1
#endif

#ifdef __cplusplus
extern "C++" {
#endif

#include "mimalloc/mimalloc.h"
#include "mimalloc/mimalloc/types.h"
#include "mimalloc/mimalloc/internal.h"
#include "mimalloc/mimalloc/prim.h"   // _mi_prim_thread_id()

#ifdef __cplusplus
}
#endif

#endif

#ifdef WITH_MIMALLOC
// Each thread state allocates objects from its own mimalloc heaps, one per
// _Py_mimalloc_heap_id, so that a collector can enumerate every object by
// visiting the heaps and knows from the heap where the object starts in its
// block.  PyMem_RawMalloc() uses mimalloc's per-OS-thread default heap.
struct _mimalloc_interp_state {
    // When exiting, threads abandon any segments with live blocks. The
    // abandoned segments are tracked per mimalloc sub-process so that other
    // threads of the same interpreter can claim and reuse them, and so that
    // the GC can visit them.
    mi_subproc_t *subproc;
#ifndef Py_GIL_DISABLED
    // Under the GIL, a single bound thread state owns the interpreter's
    // active mimalloc heaps; all GIL-holding threads share it via TLS and
    // _Py_tss_mi_tid without initializing or abandoning per-thread heaps.
    struct _PyThreadStateImpl *owner_tstate;
#endif
};

struct _mimalloc_thread_state {
    mi_heap_t *current_object_heap;
    mi_heap_t heaps[_Py_MIMALLOC_HEAP_COUNT];
    mi_tld_t tld;
    int initialized;
    struct llist_node page_list;
};

#if !defined(Py_GIL_DISABLED) && !defined(Py_BUILD_CORE_MODULE)
/* Thread-local fast pointers to the attached thread state's mimalloc heaps
   when bound to the current OS thread (NULL if detached, unbound, or
   attached on a foreign OS thread). Maintained by Python/pystate.c on
   attach/detach/bind and temporarily updated by _PyObject_MallocWithTypeHooked
   / _PyObject_ReallocWithType so _PyObject_MiMalloc and _PyMem_MiMalloc need
   only a single TLS load + NULL check on the hot path. */
extern _Py_thread_local mi_heap_t *_Py_tss_object_heap;
extern _Py_thread_local mi_heap_t *_Py_tss_mi_heaps;
#endif
#endif

#endif // Py_INTERNAL_MIMALLOC_H
