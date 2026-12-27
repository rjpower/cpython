#ifndef Py_INTERNAL_OBJECT_H
#define Py_INTERNAL_OBJECT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_wasm_trampoline.h" // _PyCFunction_TrampolineCall()
#include "pycore_gc.h"            // _PyObject_GC_TRACK()
#include "pycore_honesty.h"       // _PyHonesty_CHECK()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_PTR_ACQUIRE()
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_runtime.h"       // _PyRuntime
#include "pycore_typeobject.h"    // _PyStaticType_GetState()
#include "pycore_uniqueid.h"      // _PyObject_ThreadIncrefSlow()

#include <stdbool.h>              // bool


// This value is added to `ob_ref_shared` for objects that use deferred
// reference counting so that they are not immediately deallocated when the
// non-deferred reference count drops to zero.
//
// The value is half the maximum shared refcount because the low two bits of
// `ob_ref_shared` are used for flags.
#define _Py_REF_DEFERRED (PY_SSIZE_T_MAX / 8)

/* For backwards compatibility -- Do not use this */
#define _Py_IsImmortalLoose(op) _Py_IsImmortal


/* Check if an object is consistent. For example, ensure that the reference
   counter is greater than or equal to 1, and ensure that ob_type is not NULL.

   Call _PyObject_AssertFailed() if the object is inconsistent.

   If check_content is zero, only check header fields: reduce the overhead.

   The function always return 1. The return value is just here to be able to
   write:

   assert(_PyObject_CheckConsistency(obj, 1)); */
extern int _PyObject_CheckConsistency(PyObject *op, int check_content);

/* Raise TypeError unless name is a str. The public attribute entries call it;
   the generic value slots assume it, so a value slot reached by a direct
   tp_getattro call (module, super) calls it itself. Return 0 or -1. */
extern int _PyObject_CheckAttributeName(PyObject *name);

extern void _PyDebugAllocatorStats(FILE *out, const char *block_name,
                                   int num_blocks, size_t sizeof_block);

extern void _PyObject_DebugTypeStats(FILE *out);

#ifdef Py_TRACE_REFS
// Forget a reference registered by _Py_NewReference(). Function called by
// _Py_Dealloc().
//
// On a free list, the function can be used before modifying an object to
// remove the object from traced objects. Then _Py_NewReference() or
// _Py_NewReferenceNoTotal() should be called again on the object to trace
// it again.
extern void _Py_ForgetReference(PyObject *);
#endif

// Export for shared _testinternalcapi extension
PyAPI_FUNC(int) _PyObject_IsFreed(PyObject *);

/* We need to maintain an internal copy of Py{Var}Object_HEAD_INIT to avoid
   designated initializer conflicts in C++20. If we use the definition in
   object.h, we will be mixing designated and non-designated initializers in
   pycore objects which is forbiddent in C++20. However, if we then use
   designated initializers in object.h then Extensions without designated break.
   Furthermore, we can't use designated initializers in Extensions since these
   are not supported pre-C++20. Thus, keeping an internal copy here is the most
   backwards compatible solution */
#if defined(Py_GIL_DISABLED)
#define _PyObject_HEAD_INIT(type)                   \
    {                                               \
        .ob_ref_local = _Py_IMMORTAL_REFCNT_LOCAL,  \
        .ob_flags = _Py_STATICALLY_ALLOCATED_FLAG,  \
        .ob_gc_bits = _PyGC_BITS_DEFERRED,          \
        .ob_type = (type)                           \
    }
#else
#if SIZEOF_VOID_P > 4
#define _PyObject_HEAD_INIT_FLAGS(type, extra_flags)            \
    {                                                           \
        .ob_refcnt = _Py_IMMORTAL_INITIAL_REFCNT,               \
        .ob_flags = (uint16_t)(_Py_STATIC_FLAG_BITS | (extra_flags)), \
        .ob_type = (type)                                       \
    }
#define _PyObject_HEAD_INIT(type) _PyObject_HEAD_INIT_FLAGS(type, 0)
#else
#define _PyObject_HEAD_INIT(type)         \
    {                                     \
        .ob_refcnt = _Py_STATIC_IMMORTAL_INITIAL_REFCNT, \
        .ob_type = (type)                 \
    }
#endif
#endif
#ifdef _Py_COMPACT_ASCII_OBJECT
#define _PyUnicode_ASCII_STATIC_INIT(LEN, KIND, COMPACT, ASCII) \
    {                                                           \
        .ob_base = _PyObject_HEAD_INIT_FLAGS(&PyUnicode_Type,   \
            _PyUnicode_STATE_PACK(0, (KIND), (COMPACT), (ASCII))), \
        .length = (LEN),                                        \
        .hash = -1,                                             \
    }
#else
#define _PyUnicode_ASCII_STATIC_INIT(LEN, KIND, COMPACT, ASCII) \
    {                                                           \
        .ob_base = _PyObject_HEAD_INIT(&PyUnicode_Type),        \
        .length = (LEN),                                        \
        .hash = -1,                                             \
        .state = {                                              \
            .kind = (KIND),                                     \
            .compact = (COMPACT),                               \
            .ascii = (ASCII),                                   \
            .statically_allocated = 1,                          \
        },                                                      \
    }
#endif
#define _PyVarObject_HEAD_INIT(type, size)    \
    {                                         \
        .ob_base = _PyObject_HEAD_INIT(type), \
        .ob_size = size                       \
    }

PyAPI_FUNC(void) _Py_NO_RETURN _Py_FatalRefcountErrorFunc(
    const char *func,
    const char *message);

#define _Py_FatalRefcountError(message) \
    _Py_FatalRefcountErrorFunc(__func__, (message))

/* The release contract (see "Release contract" in pycore_value.h):
   allocator hooks and reference tracers never run Python, never raise and
   leave the current exception unchanged. Debug builds check the calling
   thread's current exception and current frame around each call.
   _PyReleaseCheck_END takes the block that the call freed, or NULL, so that
   it does not read a thread state that the call itself freed. A thread
   without an attached thread state (raw allocations) is not checked. */
#ifdef Py_DEBUG
typedef struct {
    PyThreadState *tstate;
    PyObject *exception;
    struct _PyInterpreterFrame *frame;
} _PyReleaseCheck;

static inline _PyReleaseCheck
_PyReleaseCheck_Begin(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate == NULL) {
        return (_PyReleaseCheck){NULL, NULL, NULL};
    }
    return (_PyReleaseCheck){tstate, tstate->current_exception,
                             tstate->current_frame};
}

static inline void
_PyReleaseCheck_End(_PyReleaseCheck check, const void *freed)
{
    if (check.tstate != NULL && (const void *)check.tstate != freed
        && _PyThreadState_GET() == check.tstate)
    {
        assert(check.tstate->current_exception == check.exception);
        assert(check.tstate->current_frame == check.frame);
    }
}

#  define _PyReleaseCheck_BEGIN(NAME) \
    _PyReleaseCheck NAME = _PyReleaseCheck_Begin()
#  define _PyReleaseCheck_END(NAME, FREED) _PyReleaseCheck_End((NAME), (FREED))
#else
#  define _PyReleaseCheck_BEGIN(NAME) ((void)0)
#  define _PyReleaseCheck_END(NAME, FREED) ((void)0)
#endif

#define _PyReftracerTrack(obj, operation) \
    do { \
        struct _reftracer_runtime_state *tracer = &_PyRuntime.ref_tracer; \
        if (tracer->tracer_func != NULL) { \
            void *data = tracer->tracer_data; \
            _PyReleaseCheck_BEGIN(reftracer_check); \
            tracer->tracer_func((obj), (operation), data); \
            _PyReleaseCheck_END(reftracer_check, NULL); \
        } \
    } while(0)

#ifdef Py_REF_DEBUG
/* The symbol is only exposed in the API for the sake of extensions
   built against the pre-3.12 stable ABI. */
PyAPI_DATA(Py_ssize_t) _Py_RefTotal;

extern void _Py_AddRefTotal(PyThreadState *, Py_ssize_t);
extern PyAPI_FUNC(void) _Py_IncRefTotal(PyThreadState *);
extern PyAPI_FUNC(void) _Py_DecRefTotal(PyThreadState *);

#  define _Py_DEC_REFTOTAL(interp) \
    interp->object_state.reftotal--
#endif

// Increment reference count by n
static inline void _Py_RefcntAdd(PyObject* op, Py_ssize_t n)
{
    if (_Py_IsImmortal(op)) {
        _Py_INCREF_IMMORTAL_STAT_INC();
        return;
    }
#ifndef Py_GIL_DISABLED
    Py_ssize_t refcnt = _Py_REFCNT(op);
    Py_ssize_t new_refcnt = refcnt + n;
    if (new_refcnt >= (Py_ssize_t)_Py_IMMORTAL_MINIMUM_REFCNT) {
        new_refcnt = _Py_IMMORTAL_INITIAL_REFCNT;
    }
#  if SIZEOF_VOID_P > 4
    op->ob_refcnt = (uint32_t)new_refcnt;
#  else
    op->ob_refcnt = new_refcnt;
#  endif
#  ifdef Py_REF_DEBUG
    _Py_AddRefTotal(_PyThreadState_GET(), new_refcnt - refcnt);
#  endif
#else
    if (_Py_IsOwnedByCurrentThread(op)) {
        uint32_t local = op->ob_ref_local;
        Py_ssize_t refcnt = (Py_ssize_t)local + n;
#  if PY_SSIZE_T_MAX > UINT32_MAX
        if (refcnt > (Py_ssize_t)UINT32_MAX) {
            // Make the object immortal if the 32-bit local reference count
            // would overflow.
            refcnt = _Py_IMMORTAL_REFCNT_LOCAL;
        }
#  endif
        _Py_atomic_store_uint32_relaxed(&op->ob_ref_local, (uint32_t)refcnt);
    }
    else {
        _Py_atomic_add_ssize(&op->ob_ref_shared, (n << _Py_REF_SHARED_SHIFT));
    }
#  ifdef Py_REF_DEBUG
    _Py_AddRefTotal(_PyThreadState_GET(), n);
#  endif
#endif
    // Although the ref count was increased by `n` (which may be greater than 1)
    // it is only a single increment (i.e. addition) operation, so only 1 refcnt
    // increment operation is counted.
    _Py_INCREF_STAT_INC();
}
#define _Py_RefcntAdd(op, n) _Py_RefcntAdd(_PyObject_CAST(op), n)

// Checks if an object has a single, unique reference. If the caller holds a
// unique reference, it may be able to safely modify the object in-place.
static inline int
_PyObject_IsUniquelyReferenced(PyObject *ob)
{
#if !defined(Py_GIL_DISABLED)
    return Py_REFCNT(ob) == 1;
#else
    // NOTE: the entire ob_ref_shared field must be zero, including flags, to
    // ensure that other threads cannot concurrently create new references to
    // this object.
    return (_Py_IsOwnedByCurrentThread(ob) &&
            _Py_atomic_load_uint32_relaxed(&ob->ob_ref_local) == 1 &&
            _Py_atomic_load_ssize_relaxed(&ob->ob_ref_shared) == 0);
#endif
}

PyAPI_FUNC(void) _Py_SetImmortal(PyObject *op);
PyAPI_FUNC(void) _Py_SetImmortalUntracked(PyObject *op);

// Makes an immortal object mortal again with the specified refcnt. Should only
// be used during runtime finalization.
static inline void _Py_SetMortal(PyObject *op, short refcnt)
{
    if (op) {
        assert(_Py_IsImmortal(op));
#ifdef Py_GIL_DISABLED
        op->ob_tid = _Py_UNOWNED_TID;
        op->ob_ref_local = 0;
        op->ob_ref_shared = _Py_REF_SHARED(refcnt, _Py_REF_MERGED);
#else
        op->ob_refcnt = refcnt;
#endif
    }
}

/* _Py_ClearImmortal() should only be used during runtime finalization. */
static inline void _Py_ClearImmortal(PyObject *op)
{
    if (op) {
        _Py_SetMortal(op, 1);
        Py_DECREF(op);
    }
}
#define _Py_ClearImmortal(op) \
    do { \
        _Py_ClearImmortal(_PyObject_CAST(op)); \
        op = NULL; \
    } while (0)

#if !defined(Py_GIL_DISABLED)
static inline void
_Py_DECREF_SPECIALIZED(PyObject *op, const destructor destruct)
{
    if (_Py_IsImmortal(op)) {
        _Py_DECREF_IMMORTAL_STAT_INC();
        return;
    }
    _Py_DECREF_STAT_INC();
#ifdef Py_REF_DEBUG
    _Py_DEC_REFTOTAL(PyInterpreterState_Get());
#endif
    if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
#ifdef Py_TRACE_REFS
        _Py_ForgetReference(op);
#endif
        _PyReftracerTrack(op, PyRefTracer_DESTROY);
        destruct(op);
    }
    else {
        assert(op->ob_refcnt > 0);
    }
}

#else
// TODO: implement Py_DECREF specializations for Py_GIL_DISABLED build
static inline void
_Py_DECREF_SPECIALIZED(PyObject *op, const destructor destruct)
{
    Py_DECREF(op);
}

static inline int
_Py_REF_IS_MERGED(Py_ssize_t ob_ref_shared)
{
    return (ob_ref_shared & _Py_REF_SHARED_FLAG_MASK) == _Py_REF_MERGED;
}

// Merge the local and shared reference count fields and add `extra` to the
// refcount when merging.
Py_ssize_t _Py_ExplicitMergeRefcount(PyObject *op, Py_ssize_t extra);
#endif // !defined(Py_GIL_DISABLED)

#ifdef Py_REF_DEBUG
#  undef _Py_DEC_REFTOTAL
#endif


extern int _PyType_CheckConsistency(PyTypeObject *type);
extern int _PyDict_CheckConsistency(PyObject *mp, int check_content);

// Fast inlined version of PyType_HasFeature()
static inline int
_PyType_HasFeature(PyTypeObject *type, unsigned long feature) {
    return ((type->tp_flags) & feature) != 0;
}

extern PyStatus _PyObject_InitState(PyInterpreterState *interp);
extern void _PyObject_FiniState(PyInterpreterState *interp);
extern bool _PyRefchain_IsTraced(PyInterpreterState *interp, PyObject *obj);

// Macros used for per-thread reference counting in the free threading build.
// They resolve to normal Py_INCREF/DECREF calls in the default build.
//
// The macros are used for only a few references that would otherwise cause
// scaling bottlenecks in the free threading build:
// - The reference from an object to `ob_type`.
// - The reference from a function to `func_code`.
// - The reference from a function to `func_globals` and `func_builtins`.
//
// It's safe, but not performant or necessary, to use these macros for other
// references to code, type, or dict objects. It's also safe to mix their
// usage with normal Py_INCREF/DECREF calls.
//
// See also Include/internal/pycore_dict.h for _Py_INCREF_DICT/_Py_DECREF_DICT.
#ifndef Py_GIL_DISABLED
#  define _Py_INCREF_TYPE Py_INCREF
#  define _Py_DECREF_TYPE Py_DECREF
#  define _Py_INCREF_CODE Py_INCREF
#  define _Py_DECREF_CODE Py_DECREF
#else
static inline void
_Py_THREAD_INCREF_OBJECT(PyObject *obj, Py_ssize_t unique_id)
{
    _PyThreadStateImpl *tstate = (_PyThreadStateImpl *)_PyThreadState_GET();

    // The table index is `unique_id - 1` because 0 is not a valid unique id.
    // Unsigned comparison so that `idx=-1` is handled by the "else".
    size_t idx = (size_t)(unique_id - 1);
    if (idx < (size_t)tstate->refcounts.size) {
#  ifdef Py_REF_DEBUG
        _Py_INCREF_IncRefTotal();
#  endif
        _Py_INCREF_STAT_INC();
        tstate->refcounts.values[idx]++;
    }
    else {
        // The slow path resizes the per-thread refcount array if necessary.
        // It handles the unique_id=0 case to keep the inlinable function smaller.
        _PyObject_ThreadIncrefSlow(obj, idx);
    }
}

static inline void
_Py_INCREF_TYPE(PyTypeObject *type)
{
    if (!_PyType_HasFeature(type, Py_TPFLAGS_HEAPTYPE)) {
        assert(_Py_IsImmortal(type));
        _Py_INCREF_IMMORTAL_STAT_INC();
        return;
    }

    // gh-122974: GCC 11 warns about the access to PyHeapTypeObject fields when
    // _Py_INCREF_TYPE() is called on a statically allocated type.  The
    // _PyType_HasFeature check above ensures that the type is a heap type.
#if defined(__GNUC__) && __GNUC__ >= 11
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Warray-bounds"
#endif
    _Py_THREAD_INCREF_OBJECT((PyObject *)type, ((PyHeapTypeObject *)type)->unique_id);
#if defined(__GNUC__) && __GNUC__ >= 11
#  pragma GCC diagnostic pop
#endif
}

static inline void
_Py_INCREF_CODE(PyCodeObject *co)
{
    _Py_THREAD_INCREF_OBJECT((PyObject *)co, co->_co_unique_id);
}

static inline void
_Py_THREAD_DECREF_OBJECT(PyObject *obj, Py_ssize_t unique_id)
{
    _PyThreadStateImpl *tstate = (_PyThreadStateImpl *)_PyThreadState_GET();

    // The table index is `unique_id - 1` because 0 is not a valid unique id.
    // Unsigned comparison so that `idx=-1` is handled by the "else".
    size_t idx = (size_t)(unique_id - 1);
    if (idx < (size_t)tstate->refcounts.size) {
#  ifdef Py_REF_DEBUG
        _Py_DECREF_DecRefTotal();
#  endif
        _Py_DECREF_STAT_INC();
        tstate->refcounts.values[idx]--;
    }
    else {
        // Directly decref the object if the id is not assigned or if
        // per-thread refcounting has been disabled on this object.
        Py_DECREF(obj);
    }
}

static inline void
_Py_DECREF_TYPE(PyTypeObject *type)
{
    if (!_PyType_HasFeature(type, Py_TPFLAGS_HEAPTYPE)) {
        assert(_Py_IsImmortal(type));
        _Py_DECREF_IMMORTAL_STAT_INC();
        return;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)type;
    _Py_THREAD_DECREF_OBJECT((PyObject *)type, ht->unique_id);
}

static inline void
_Py_DECREF_CODE(PyCodeObject *co)
{
    _Py_THREAD_DECREF_OBJECT((PyObject *)co, co->_co_unique_id);
}
#endif

#if !defined(Py_GIL_DISABLED)
#ifdef Py_REF_DEBUG

static inline void Py_DECREF_MORTAL(const char *filename, int lineno, PyObject *op)
{
    if (op->ob_refcnt <= 0) {
        _Py_NegativeRefcount(filename, lineno, op);
    }
    _Py_DECREF_STAT_INC();
    assert(!_Py_IsStaticImmortal(op));
    if (!_Py_IsImmortal(op)) {
        _Py_DECREF_DecRefTotal();
    }
    if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
        _Py_Dealloc(op);
    }
}
#define Py_DECREF_MORTAL(op) Py_DECREF_MORTAL(__FILE__, __LINE__, _PyObject_CAST(op))

static inline void _Py_DECREF_MORTAL_SPECIALIZED(const char *filename, int lineno, PyObject *op, destructor destruct)
{
    if (op->ob_refcnt <= 0) {
        _Py_NegativeRefcount(filename, lineno, op);
    }
    _Py_DECREF_STAT_INC();
    assert(!_Py_IsStaticImmortal(op));
    if (!_Py_IsImmortal(op)) {
        _Py_DECREF_DecRefTotal();
    }
    if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
#ifdef Py_TRACE_REFS
        _Py_ForgetReference(op);
#endif
        _PyReftracerTrack(op, PyRefTracer_DESTROY);
        destruct(op);
    }
}
#define Py_DECREF_MORTAL_SPECIALIZED(op, destruct) _Py_DECREF_MORTAL_SPECIALIZED(__FILE__, __LINE__, op, destruct)

#else

static inline void Py_DECREF_MORTAL(PyObject *op)
{
    assert(!_Py_IsStaticImmortal(op));
    _Py_DECREF_STAT_INC();
    // The last count is the rare end: the dealloc block stays out of the
    // line that the caller's handler runs.
    if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
        _Py_Dealloc(op);
    }
}
#define Py_DECREF_MORTAL(op) Py_DECREF_MORTAL(_PyObject_CAST(op))

static inline void Py_DECREF_MORTAL_SPECIALIZED(PyObject *op, destructor destruct)
{
    assert(!_Py_IsStaticImmortal(op));
    _Py_DECREF_STAT_INC();
    if (Py_UNLIKELY(--op->ob_refcnt == 0)) {
        _PyReftracerTrack(op, PyRefTracer_DESTROY);
        destruct(op);
    }
}
#define Py_DECREF_MORTAL_SPECIALIZED(op, destruct) Py_DECREF_MORTAL_SPECIALIZED(_PyObject_CAST(op), destruct)

#endif
#else
# define Py_DECREF_MORTAL(op) Py_DECREF(op)
# define Py_DECREF_MORTAL_SPECIALIZED(op, destruct) Py_DECREF(op)
#endif

/* Cold helper for _Py_NewReferenceKnownGC() when a ref tracer is active. */
PyAPI_FUNC(void) _Py_NewReference_ReftracerSlow(PyObject *op);

/* Inline _Py_NewReference() when the caller knows whether Py_TYPE(op) has
 * Py_TPFLAGS_HAVE_GC. Avoids both the out-of-line _Py_NewReference call and
 * chasing op->ob_type->tp_flags. */
static inline void
_Py_NewReferenceKnownGC(PyObject *op, bool is_gc)
{
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4 && !defined(Py_TRACE_REFS)
    _PyHonesty_CHECK(_PyHonesty_ALLOC, "the object allocator");
#ifdef Py_REF_DEBUG
    _Py_IncRefTotal(_PyThreadState_GET());
#endif
    assert(Py_TYPE(op) != NULL);
    assert(((Py_TYPE(op)->tp_flags & Py_TPFLAGS_HAVE_GC) != 0) == is_gc);
    op->ob_refcnt_full = is_gc
        ? ((int64_t)1 | ((int64_t)_Py_OBJ_HAVE_GC << 48))
        : (int64_t)1;
    assert(op->ob_refcnt == 1);
    assert(op->ob_overflow == 0);
    assert(op->ob_flags == (is_gc ? _Py_OBJ_HAVE_GC : 0));
    if (Py_UNLIKELY(_PyRuntime.ref_tracer.tracer_func != NULL)) {
        _Py_NewReference_ReftracerSlow(op);
    }
#else
    (void)is_gc;
    _Py_NewReference(op);
#endif
}

static inline PyObject *
_PyFreeList_PopKnownGC(void *mem, bool is_gc)
{
    if (mem != NULL) {
        _Py_NewReferenceKnownGC((PyObject *)mem, is_gc);
    }
    return (PyObject *)mem;
}

#define _Py_FREELIST_POP_KNOWN_GC(TYPE, NAME, IS_GC) \
    _Py_CAST(TYPE *, _PyFreeList_PopKnownGC(_Py_FREELIST_POP_MEM(NAME), (IS_GC)))

/* Inline functions trading binary compatibility for speed:
   _PyObject_Init() is the fast version of PyObject_Init(), and
   _PyObject_InitVar() is the fast version of PyObject_InitVar().

   These inline functions must not be called with op=NULL. */
static inline void
_PyObject_InitKnownGC(PyObject *op, PyTypeObject *typeobj, bool is_gc)
{
    assert(op != NULL);
#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    // A value holds an object address only below 2**48 (pycore_value.h).
    assert(((uintptr_t)op >> 48) == 0);
#endif
    Py_SET_TYPE(op, typeobj);
    assert(_PyType_HasFeature(typeobj, Py_TPFLAGS_HEAPTYPE) || _Py_IsImmortal(typeobj));
    _Py_INCREF_TYPE(typeobj);
    _Py_NewReferenceKnownGC(op, is_gc);
}

static inline void
_PyObject_Init(PyObject *op, PyTypeObject *typeobj)
{
    _PyObject_InitKnownGC(op, typeobj,
                          (typeobj->tp_flags & Py_TPFLAGS_HAVE_GC) != 0);
}

static inline void
_PyObject_InitVarKnownGC(PyVarObject *op, PyTypeObject *typeobj,
                         Py_ssize_t size, bool is_gc)
{
    assert(op != NULL);
    assert(typeobj != &PyLong_Type);
    _PyObject_InitKnownGC((PyObject *)op, typeobj, is_gc);
    Py_SET_SIZE(op, size);
}

static inline void
_PyObject_InitVar(PyVarObject *op, PyTypeObject *typeobj, Py_ssize_t size)
{
    assert(op != NULL);
    assert(typeobj != &PyLong_Type);
    _PyObject_Init((PyObject *)op, typeobj);
    Py_SET_SIZE(op, size);
}

// Macros to accept any type for the parameter, and to automatically pass
// the filename and the filename (if NDEBUG is not defined) where the macro
// is called.
#ifdef NDEBUG
#  define _PyObject_GC_TRACK(op) \
        _PyObject_GC_TRACK(_PyObject_CAST(op))
#  define _PyObject_GC_UNTRACK(op) \
        _PyObject_GC_UNTRACK(_PyObject_CAST(op))
#else
#  define _PyObject_GC_TRACK(op) \
        _PyObject_GC_TRACK(__FILE__, __LINE__, _PyObject_CAST(op))
#  define _PyObject_GC_UNTRACK(op) \
        _PyObject_GC_UNTRACK(__FILE__, __LINE__, _PyObject_CAST(op))
#endif

#if defined(__has_attribute)
#  if __has_attribute(no_stack_protector)
#    define _Py_NO_STACK_PROTECTOR __attribute__((no_stack_protector))
#  endif
#endif
#ifndef _Py_NO_STACK_PROTECTOR
#  define _Py_NO_STACK_PROTECTOR
#endif

static inline bool
_PyObject_HasNoCountedRefs(const PyObject *op)
{
#if SIZEOF_VOID_P > 4
    return (op->ob_flags & _Py_OBJ_NO_COUNTED_REFS) != 0;
#else
    (void)op;
    return false;
#endif
}

static inline void
_PyObject_SetNoCountedRefs(PyObject *op)
{
#if SIZEOF_VOID_P > 4
    op->ob_flags |= _Py_OBJ_NO_COUNTED_REFS;
#else
    (void)op;
#endif
}

static inline void
_PyObject_ClearNoCountedRefs(PyObject *op)
{
#if SIZEOF_VOID_P > 4
    op->ob_flags &= (uint16_t)~_Py_OBJ_NO_COUNTED_REFS;
#else
    (void)op;
#endif
}

#ifdef Py_GIL_DISABLED

/* Tries to increment an object's reference count
 *
 * This is a specialized version of _Py_TryIncref that only succeeds if the
 * object is immortal or local to this thread. It does not handle the case
 * where the  reference count modification requires an atomic operation. This
 * allows call sites to specialize for the immortal/local case.
 */
static inline int
_Py_TryIncrefFast(PyObject *op) {
    uint32_t local = _Py_atomic_load_uint32_relaxed(&op->ob_ref_local);
    local += 1;
    if (local == 0) {
        // immortal
        _Py_INCREF_IMMORTAL_STAT_INC();
        return 1;
    }
    if (_Py_IsOwnedByCurrentThread(op)) {
        _Py_INCREF_STAT_INC();
        _Py_atomic_store_uint32_relaxed(&op->ob_ref_local, local);
#ifdef Py_REF_DEBUG
        _Py_IncRefTotal(_PyThreadState_GET());
#endif
        return 1;
    }
    return 0;
}

static inline int
_Py_TryIncRefShared(PyObject *op)
{
    Py_ssize_t shared = _Py_atomic_load_ssize_relaxed(&op->ob_ref_shared);
    for (;;) {
        // If the shared refcount is zero and the object is either merged
        // or may not have weak references, then we cannot incref it.
        if (shared == 0 || shared == _Py_REF_MERGED) {
            return 0;
        }

        if (_Py_atomic_compare_exchange_ssize(
                &op->ob_ref_shared,
                &shared,
                shared + (1 << _Py_REF_SHARED_SHIFT))) {
#ifdef Py_REF_DEBUG
            _Py_IncRefTotal(_PyThreadState_GET());
#endif
            _Py_INCREF_STAT_INC();
            return 1;
        }
    }
}

/* Tries to incref the object op and ensures that *src still points to it. */
static inline int
_Py_TryIncrefCompare(PyObject **src, PyObject *op)
{
    if (_Py_TryIncrefFast(op)) {
        return 1;
    }
    if (!_Py_TryIncRefShared(op)) {
        return 0;
    }
    if (op != _Py_atomic_load_ptr(src)) {
        Py_DECREF(op);
        return 0;
    }
    return 1;
}

/* Loads and increfs an object from ptr, which may contain a NULL value.
   Safe with concurrent (atomic) updates to ptr.
   NOTE: The writer must set maybe-weakref on the stored object! */
static inline PyObject *
_Py_XGetRef(PyObject **ptr)
{
    for (;;) {
        PyObject *value = _PyObject_CAST(_Py_atomic_load_ptr(ptr));
        if (value == NULL) {
            return value;
        }
        if (_Py_TryIncrefCompare(ptr, value)) {
            return value;
        }
    }
}

/* Attempts to loads and increfs an object from ptr. Returns NULL
   on failure, which may be due to a NULL value or a concurrent update. */
static inline PyObject *
_Py_TryXGetRef(PyObject **ptr)
{
    PyObject *value = _PyObject_CAST(_Py_atomic_load_ptr(ptr));
    if (value == NULL) {
        return value;
    }
    if (_Py_TryIncrefCompare(ptr, value)) {
        return value;
    }
    return NULL;
}

/* Like Py_NewRef but also optimistically sets _Py_REF_MAYBE_WEAKREF
   on objects owned by a different thread. */
static inline PyObject *
_Py_NewRefWithLock(PyObject *op)
{
    if (_Py_TryIncrefFast(op)) {
        return op;
    }
#ifdef Py_REF_DEBUG
    _Py_IncRefTotal(_PyThreadState_GET());
#endif
    _Py_INCREF_STAT_INC();
    for (;;) {
        Py_ssize_t shared = _Py_atomic_load_ssize_relaxed(&op->ob_ref_shared);
        Py_ssize_t new_shared = shared + (1 << _Py_REF_SHARED_SHIFT);
        if ((shared & _Py_REF_SHARED_FLAG_MASK) == 0) {
            new_shared |= _Py_REF_MAYBE_WEAKREF;
        }
        if (_Py_atomic_compare_exchange_ssize(
                &op->ob_ref_shared,
                &shared,
                new_shared)) {
            return op;
        }
    }
}

static inline PyObject *
_Py_XNewRefWithLock(PyObject *obj)
{
    if (obj == NULL) {
        return NULL;
    }
    return _Py_NewRefWithLock(obj);
}

static inline void
_PyObject_SetMaybeWeakref(PyObject *op)
{
    if (_Py_IsImmortal(op)) {
        return;
    }
    for (;;) {
        Py_ssize_t shared = _Py_atomic_load_ssize_relaxed(&op->ob_ref_shared);
        if ((shared & _Py_REF_SHARED_FLAG_MASK) != 0) {
            // Nothing to do if it's in WEAKREFS, QUEUED, or MERGED states.
            return;
        }
        if (_Py_atomic_compare_exchange_ssize(
                &op->ob_ref_shared, &shared, shared | _Py_REF_MAYBE_WEAKREF)) {
            return;
        }
    }
}

extern PyAPI_FUNC(int) _PyObject_ResurrectEndSlow(PyObject *op);
#endif

// Temporarily resurrects an object during deallocation. The refcount is set
// to one.
static inline void
_PyObject_ResurrectStart(PyObject *op)
{
    assert(Py_REFCNT(op) == 0);
#ifdef Py_REF_DEBUG
    _Py_IncRefTotal(_PyThreadState_GET());
#endif
#ifdef Py_GIL_DISABLED
    _Py_atomic_store_uintptr_relaxed(&op->ob_tid, _Py_ThreadId());
    _Py_atomic_store_uint32_relaxed(&op->ob_ref_local, 1);
    _Py_atomic_store_ssize_relaxed(&op->ob_ref_shared, 0);
#else
    Py_SET_REFCNT(op, 1);
#endif
#ifdef Py_TRACE_REFS
    _Py_ResurrectReference(op);
#endif
}

// Undoes an object resurrection by decrementing the refcount without calling
// _Py_Dealloc(). Returns 0 if the object is dead (the normal case), and
// deallocation should continue. Returns 1 if the object is still alive.
static inline int
_PyObject_ResurrectEnd(PyObject *op)
{
#ifdef Py_REF_DEBUG
    _Py_DecRefTotal(_PyThreadState_GET());
#endif
#ifndef Py_GIL_DISABLED
    Py_SET_REFCNT(op, Py_REFCNT(op) - 1);
    if (Py_REFCNT(op) == 0) {
# ifdef Py_TRACE_REFS
        _Py_ForgetReference(op);
# endif
        return 0;
    }
    return 1;
#else
    uint32_t local = _Py_atomic_load_uint32_relaxed(&op->ob_ref_local);
    Py_ssize_t shared = _Py_atomic_load_ssize_acquire(&op->ob_ref_shared);
    if (_Py_IsOwnedByCurrentThread(op) && local == 1 && shared == 0) {
        // Fast-path: object has a single refcount and is owned by this thread
        _Py_atomic_store_uint32_relaxed(&op->ob_ref_local, 0);
# ifdef Py_TRACE_REFS
        _Py_ForgetReference(op);
# endif
        return 0;
    }
    // Slow-path: object has a shared refcount or is not owned by this thread
    return _PyObject_ResurrectEndSlow(op);
#endif
}

/* Tries to incref op and returns 1 if successful or 0 otherwise. */
#ifdef _Py_NO_GC_HEAD
/* Set in ob_flags while a dead GC object is parked in tstate->delete_later
 * with its next pointer and GC tags stored in ob_refcnt/ob_overflow.
 * Bit 3 is unused on non-free-threaded builds (only used as
 * _Py_TYPE_REVEALED_FLAG under Py_GIL_DISABLED && Py_DEBUG). */
#define _Py_OBJ_IN_TRASHCAN ((uint16_t)(1u << 3))
static_assert((_Py_OBJ_IN_TRASHCAN & (_Py_IMMORTAL_FLAGS |
                                      _Py_LEGACY_ABI_CHECK_FLAG |
                                      _Py_STATICALLY_ALLOCATED_FLAG |
                                      _Py_OBJ_NO_COUNTED_REFS |
                                      _Py_OBJ_HAVE_GC |
                                      _Py_SET_ASCII_STATE_MASK |
                                      _Py_OBJ_LIST_EMBEDDED |
                                      _Py_OBJ_HAS_WEAKREFS)) == 0,
              "_Py_OBJ_IN_TRASHCAN must not overlap any ob_flags bit");

static inline int
_PyObject_IsInTrashcan(PyObject *op)
{
    return (op->ob_flags & _Py_OBJ_IN_TRASHCAN) != 0;
}
#else
static inline int
_PyObject_IsInTrashcan(PyObject *op)
{
    (void)op;
    return 0;
}
#endif

static inline int
_Py_TryIncref(PyObject *op)
{
#ifdef Py_GIL_DISABLED
    return _Py_TryIncrefFast(op) || _Py_TryIncRefShared(op);
#else
    if (!_PyObject_IsInTrashcan(op) && Py_REFCNT(op) > 0) {
        Py_INCREF(op);
        return 1;
    }
    return 0;
#endif
}

// Enqueue an object to be freed possibly after some delay
#ifdef Py_GIL_DISABLED
PyAPI_FUNC(void) _PyObject_XDecRefDelayed(PyObject *obj);
#else
static inline void _PyObject_XDecRefDelayed(PyObject *obj)
{
    Py_XDECREF(obj);
}
#endif

#ifdef Py_GIL_DISABLED
// Same as `Py_XSETREF` but in free-threading, it stores the object atomically
// and queues the old object to be decrefed at a safe point using QSBR.
PyAPI_FUNC(void) _PyObject_XSetRefDelayed(PyObject **p_obj, PyObject *obj);
#else
static inline void _PyObject_XSetRefDelayed(PyObject **p_obj, PyObject *obj)
{
    Py_XSETREF(*p_obj, obj);
}
#endif

#ifdef Py_REF_DEBUG
extern void _PyInterpreterState_FinalizeRefTotal(PyInterpreterState *);
extern void _Py_FinalizeRefTotal(_PyRuntimeState *);
extern void _PyDebug_PrintTotalRefs(void);
#endif

#ifdef Py_TRACE_REFS
extern void _Py_AddToAllObjects(PyObject *op);
extern void _Py_PrintReferences(PyInterpreterState *, FILE *);
extern void _Py_PrintReferenceAddresses(PyInterpreterState *, FILE *);
#endif


/* Return the *address* of the object's weaklist.  The address may be
 * dereferenced to get the current head of the weaklist.  This is useful
 * for iterating over the linked list of weakrefs, especially when the
 * list is being modified externally (e.g. refs getting removed).
 *
 * The returned pointer should not be used to change the head of the list
 * nor should it be used to add, remove, or swap any refs in the list.
 * That is the sole responsibility of the code in weakrefobject.c.
 */
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
PyAPI_FUNC(PyObject **) _PyWeakref_GetManagedListPtr(PyObject *op);
PyAPI_FUNC(PyWeakReference *) _PyWeakref_GetManagedHead(PyObject *op);
#endif

static inline PyObject **
_PyObject_GET_WEAKREFS_LISTPTR(PyObject *op)
{
    if (PyType_Check(op) &&
            ((PyTypeObject *)op)->tp_flags & _Py_TPFLAGS_STATIC_BUILTIN) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        managed_static_type_state *state = _PyStaticType_GetState(
                                                interp, (PyTypeObject *)op);
        return _PyStaticType_GET_WEAKREFS_LISTPTR(state);
    }
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    if (Py_TYPE(op)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF) {
        return _PyWeakref_GetManagedListPtr(op);
    }
#endif
    // Essentially _PyObject_GET_WEAKREFS_LISTPTR_FROM_OFFSET():
    Py_ssize_t offset = Py_TYPE(op)->tp_weaklistoffset;
    return (PyObject **)((char *)op + offset);
}

/* This is a special case of _PyObject_GET_WEAKREFS_LISTPTR().
 * Only the most fundamental lookup path is used.
 * Consequently, static types should not be used.
 *
 * For static builtin types the returned pointer will always point
 * to a NULL tp_weaklist.  This is fine for any deallocation cases,
 * since static types are never deallocated and static builtin types
 * are only finalized at the end of runtime finalization.
 *
 * If the weaklist for static types is actually needed then use
 * _PyObject_GET_WEAKREFS_LISTPTR().
 */
static inline PyWeakReference **
_PyObject_GET_WEAKREFS_LISTPTR_FROM_OFFSET(PyObject *op)
{
    assert(!PyType_Check(op) ||
            ((PyTypeObject *)op)->tp_flags & Py_TPFLAGS_HEAPTYPE);
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    assert(!(Py_TYPE(op)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF));
#endif
    Py_ssize_t offset = Py_TYPE(op)->tp_weaklistoffset;
    return (PyWeakReference **)((char *)op + offset);
}

// Fast inlined version of PyType_IS_GC()
#define _PyType_IS_GC(t) _PyType_HasFeature((t), Py_TPFLAGS_HAVE_GC)

// Fast inlined version of PyObject_IS_GC()
static inline int
_PyObject_IS_GC(PyObject *obj)
{
    PyTypeObject *type = Py_TYPE(obj);
    return (_PyType_IS_GC(type)
            && (type->tp_is_gc == NULL || type->tp_is_gc(obj)));
}

/* Pure-Python inline-values instance freelist layout constants.
 * All inline_instances freelist entries come exclusively from pure-Python
 * heap types (tp_basicsize == sizeof(PyObject), tp_itemsize == 0,
 * Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES) allocated on
 * _Py_MIMALLOC_HEAP_GC_PRE8 with pre-header size _PY_INLINE_INST_PRESIZE:
 *   bucket 0: 64B (1..4 attrs under _Py_OUT_OF_LINE_MANAGED_WEAKREF)
 *   bucket 1: 80B (5..6 attrs)
 *   bucket 2: 96B (7..8 attrs) */
#define _PY_INLINE_INST_BUCKET0_BYTES 64
#define _PY_INLINE_INST_BUCKET_STEP   16
#define _PY_INLINE_INST_MAX_BYTES     (_PY_INLINE_INST_BUCKET0_BYTES + \
                                       (_PY_INLINE_INST_NUM_BUCKETS - 1) * _PY_INLINE_INST_BUCKET_STEP)
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
#  define _PY_INLINE_INST_PRESIZE     sizeof(PyObject *)
#elif defined(_Py_NO_GC_HEAD)
#  define _PY_INLINE_INST_PRESIZE     (2 * sizeof(PyObject *))
#else
#  define _PY_INLINE_INST_PRESIZE     (sizeof(PyGC_Head) + 2 * sizeof(PyObject *))
#endif

static inline size_t
_PyType_PreHeaderSize(PyTypeObject *tp)
{
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    if (!_PyType_HasFeature(tp, Py_TPFLAGS_MANAGED_DICT)) {
        return 0;
    }
    if (tp->tp_basicsize == (Py_ssize_t)sizeof(PyObject) && tp->tp_itemsize == 0) {
        return sizeof(PyObject *);
    }
    return 2 * sizeof(PyObject *);
#else
    return (
#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
        (size_t)_PyType_IS_GC(tp) * sizeof(PyGC_Head) +
#endif
        (size_t)_PyType_HasFeature(tp, Py_TPFLAGS_PREHEADER) * 2 * sizeof(PyObject *)
    );
#endif
}

static inline PyObject *
_PyTrash_GetNext(PyObject *op)
{
#if defined(Py_GIL_DISABLED)
    return (PyObject *)(op->ob_tid & ~(uintptr_t)1);
#elif defined(_Py_NO_GC_HEAD)
    uintptr_t tagged = ((uintptr_t)op->ob_overflow << 32) | op->ob_refcnt;
    return (PyObject *)(tagged & ~(uintptr_t)3);
#else
    return (PyObject *)(_Py_AS_GC(op)->_gc_next & ~(uintptr_t)1);
#endif
}

void _PyObject_GC_Link(PyObject *op);

// Usage: assert(_Py_CheckSlotResult(obj, "__getitem__", result != NULL));
extern int _Py_CheckSlotResult(
    PyObject *obj,
    const char *slot_name,
    int success);

// Test if a type supports weak references
static inline int _PyType_SUPPORTS_WEAKREFS(PyTypeObject *type) {
    return (type->tp_weaklistoffset != 0);
}

// Export for 'array' shared extension.
PyAPI_FUNC(PyObject*) _PyType_AllocNoTrack(PyTypeObject *type, Py_ssize_t nitems);
PyAPI_FUNC(PyObject *) _PyType_NewManagedObject(PyTypeObject *type);

extern PyTypeObject* _PyType_CalculateMetaclass(PyTypeObject *, PyObject *);
extern PyObject* _PyType_GetDocFromInternalDoc(const char *, const char *);
extern PyObject* _PyType_GetTextSignatureFromInternalDoc(const char *, const char *, int);
// Exported for external JIT support
PyAPI_FUNC(int) _PyObject_SetAttributeErrorContext(PyObject *v, PyObject* name);

void _PyObject_InitInlineValues(PyObject *obj, PyTypeObject *tp);
/* Store borrows a canonical home value, or NULL for deletion.
 * TryGet returns -1 error, 0 fallback,
 * 1 inline handled, with independently owned value or NULL1 miss. */
PyAPI_FUNC(int) _PyObject_StoreInstanceValue(PyObject *, PyObject *, PyValueBorrow);
#define _PyObject_StoreInstanceValue(O, N, V) \
    (_PyObject_StoreInstanceValue)(O, N, PyValue_Borrow(V))
PyAPI_FUNC(int) _PyObject_TryGetInstanceValue(PyObject *, PyObject *, PyValue *);
extern int _PyObject_StoreInstanceAttribute(PyObject *obj,
                                            PyObject *name, PyObject *value);
extern bool _PyObject_TryGetInstanceAttribute(PyObject *obj, PyObject *name,
                                              PyObject **attr);
// Exported for external JIT support
PyAPI_FUNC(PyObject *) _PyType_LookupRefAndVersion(PyTypeObject *, PyObject *,
                                             unsigned int *);

// Internal API to look for a name through the MRO.
// This stores a stack reference in out and returns the value of
// type->tp_version or zero if name is missing. It doesn't set an exception!
extern unsigned int
_PyType_LookupValueAndVersion(PyTypeObject *type, PyObject *name, PyValue *out);

// Uncached MRO lookup after _PyTypeCache_LookupResult() already missed.
extern unsigned int
_PyType_LookupValueAndVersionUncached(PyTypeObject *type, PyObject *name,
                                      PyValue *out);

// Cache the provided init method in the specialization cache of type if the
// provided type version matches the current version of the type.
//
// The cached value is borrowed and is only valid if guarded by a type
// version check. In free-threaded builds the init method must also use
// deferred reference counting.
//
// Returns 1 if the value was cached or 0 otherwise.
//
// Exported for external JIT support
PyAPI_FUNC(int) _PyType_CacheInitForSpecialization(PyHeapTypeObject *type,
                                              PyObject *init,
                                              unsigned int tp_version);

#if defined(_Py_OUT_OF_LINE_MANAGED_WEAKREF)
#  define MANAGED_DICT_OFFSET    (((Py_ssize_t)sizeof(PyObject *))*-1)
#  define MANAGED_WEAKREF_OFFSET ((Py_ssize_t)-1)
#elif defined(Py_GIL_DISABLED) || defined(_Py_NO_GC_HEAD)
#  define MANAGED_DICT_OFFSET    (((Py_ssize_t)sizeof(PyObject *))*-1)
#  define MANAGED_WEAKREF_OFFSET (((Py_ssize_t)sizeof(PyObject *))*-2)
#else
#  define MANAGED_DICT_OFFSET    (((Py_ssize_t)sizeof(PyObject *))*-3)
#  define MANAGED_WEAKREF_OFFSET (((Py_ssize_t)sizeof(PyObject *))*-4)
#endif

typedef union {
    PyDictObject *dict;
} PyManagedDictPointer;

static inline PyManagedDictPointer *
_PyObject_ManagedDictPointer(PyObject *obj)
{
    assert(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_DICT);
    return (PyManagedDictPointer *)((char *)obj + MANAGED_DICT_OFFSET);
}

static inline PyDictObject *
_PyObject_GetManagedDict(PyObject *obj)
{
    PyManagedDictPointer *dorv = _PyObject_ManagedDictPointer(obj);
    return (PyDictObject *)FT_ATOMIC_LOAD_PTR_ACQUIRE(dorv->dict);
}

static inline PyDictValues *
_PyObject_InlineValues(PyObject *obj)
{
    PyTypeObject *tp = Py_TYPE(obj);
    assert(tp->tp_basicsize > 0 && (size_t)tp->tp_basicsize % sizeof(PyObject *) == 0);
    assert(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_INLINE_VALUES);
    assert(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_DICT);
    return (PyDictValues *)((char *)obj + tp->tp_basicsize);
}

/* The value slot at byte offset offset inside obj: an inline value, a
   __slots__ member or a field of the instance's inline values, as the
   attribute handlers' feedback names them. */
static inline PyValue *
_PyObject_ValueSlot(PyObject *obj, size_t offset)
{
    return (PyValue *)((char *)obj + offset);
}

extern PyObject ** _PyObject_ComputedDictPointer(PyObject *);
extern int _PyObject_IsInstanceDictEmpty(PyObject *);

// Export for 'math' shared extension
PyAPI_FUNC(PyObject*) _PyObject_LookupSpecial(PyObject *, PyObject *);
PyAPI_FUNC(int) _PyObject_LookupSpecialMethod(struct _PyInterpreterFrame *frame,
                                              PyObject *attr, PyValue *method,
                                              PyValue *self);

// Calls the method named `attr` on `self`, but does not set an exception if
// the attribute does not exist.
PyAPI_FUNC(PyObject *)
_PyObject_MaybeCallSpecialNoArgs(PyObject *self, PyObject *attr);

PyAPI_FUNC(PyObject *)
_PyObject_MaybeCallSpecialOneArg(PyObject *self, PyObject *attr, PyObject *arg);

extern int _PyObject_IsAbstract(PyObject *);

extern PyObject* _PyObject_NextNotImplemented(PyObject *);

// Pickle support.
// Export for '_datetime' shared extension
PyAPI_FUNC(PyObject*) _PyObject_GetState(PyObject *);

// Export these 2 symbols for '_pickle' shared extension
PyAPI_DATA(PyTypeObject) _PyNone_Type;
PyAPI_DATA(PyTypeObject) _PyNotImplemented_Type;

// Maps Py_LT to Py_GT, ..., Py_GE to Py_LE.
// Export for the stable ABI.
PyAPI_DATA(int) _Py_SwappedOp[];

extern void _Py_GetConstant_Init(void);

enum _PyAnnotateFormat {
    _Py_ANNOTATE_FORMAT_VALUE = 1,
    _Py_ANNOTATE_FORMAT_VALUE_WITH_FAKE_GLOBALS = 2,
    _Py_ANNOTATE_FORMAT_FORWARDREF = 3,
    _Py_ANNOTATE_FORMAT_STRING = 4,
};

extern int _PyObject_SetDict(PyObject *obj, PyObject *value);
extern int _PyObject_SetManagedDict(PyObject *obj, PyObject *new_dict);

#if !defined(Py_GIL_DISABLED)
static inline Py_ALWAYS_INLINE void _Py_INCREF_MORTAL(PyObject *op)
{
    assert(!_Py_IsStaticImmortal(op));
    op->ob_refcnt++;
    _Py_INCREF_STAT_INC();
#if defined(Py_REF_DEBUG) && !defined(Py_LIMITED_API)
    if (!_Py_IsImmortal(op)) {
        _Py_INCREF_IncRefTotal();
    }
#endif
}
#else
# define _Py_INCREF_MORTAL(op) Py_INCREF(op)
#endif

/* Utility for the tp_traverse slot of mutable heap types that have no other
 * references. */
PyAPI_FUNC(int) _PyObject_VisitType(PyObject *op, visitproc visit, void *arg);

/* Generic C Buffer Protocol JIT fast-path lease staging (active only across
 * a single non-reentrant pure JIT-M window; released on every exit edge). */
enum {
    _Py_BUF_FMT_UNSUPPORTED = 0,
    _Py_BUF_FMT_F64 = 1,
    _Py_BUF_FMT_I64 = 2,
    _Py_BUF_FMT_F32 = 3,
    _Py_BUF_FMT_I32 = 4,
    _Py_BUF_FMT_U8  = 5,
    _Py_BUF_FMT_I16 = 6,
    _Py_BUF_FMT_I8  = 7,
    _Py_BUF_FMT_U16 = 8,
    _Py_BUF_FMT_U32 = 9,
    _Py_BUF_FMT_U64 = 10,
};

typedef struct _PyBufferLeaseView {
    Py_buffer view;
    void *buf;
    Py_ssize_t shape0;
    Py_ssize_t shape1;
    Py_ssize_t stride0;
    Py_ssize_t stride1;
    int64_t fmt_code;
    int active;
} _PyBufferLeaseView;

#ifndef Py_GIL_DISABLED
extern _PyBufferLeaseView _PyRop_ActiveBufferLease;
#endif

/* Explicit opt-in capability bits for direct C Buffer Protocol JIT access
 * (defined in Objects/typeobject.c). */
PyAPI_FUNC(void) _PyType_EnableDirectBufferStore(PyTypeObject *tp);
PyAPI_FUNC(void) _PyType_EnableDirectBufferLoad(PyTypeObject *tp);

/* First-class .rop externs for value-native C Buffer Protocol access
 * (defined in Python/rop_externs_ops.c). */
extern PyValue _PyRop_BufferGet1D(PyValueBorrow obj, PyValueBorrow idx);
extern bool _PyRop_BufferSet1D(PyValueBorrow obj, PyValueBorrow idx,
                               PyValueBorrow val);
extern bool _PyRop_BufferSet2D(PyValueBorrow obj, PyValueBorrow i0,
                               PyValueBorrow i1, PyValueBorrow val);
extern bool _PyRop_BufferLeaseAcquire2D(PyValueBorrow obj);
extern void _PyRop_BufferLeaseRelease(void);

/* Snapshot of a descriptor's getter (value-native tp_value.descr_get or
 * C tp_descr_get) captured before an intervening lookup that may run Python
 * code and mutate descr.__class__ or type(descr).__get__.
 *
 * Callers performing two-phase descriptor lookup (generic_getattr_value_slow
 * and _PyValue_GetMethod in Objects/object.c, type_getattro_slow in
 * Objects/typeobject.c) capture this snapshot before any dict or MRO lookup
 * that could trigger __eq__, then dispatch through _PyDescrGet_Invoke() so
 * the lookup honors the getter observed before mutation. */
typedef struct {
    PyValue (*value_get)(PyObject *, PyValueBorrow, PyObject *);
    descrgetfunc get;
} _PyDescrGetSnapshot;

PyAPI_FUNC(PyValue) _PyValue_AdaptDescrGet(descrgetfunc get, PyObject *descr,
                                           PyValueBorrow obj,
                                           PyTypeObject *type);

static inline _PyDescrGetSnapshot
_PyDescrGet_Snapshot(PyObject *descr)
{
    PyTypeObject *dt = Py_TYPE(descr);
    PyValue (*vf)(PyObject *, PyValueBorrow, PyObject *) =
        (PyValue (*)(PyObject *, PyValueBorrow, PyObject *))dt->tp_value.descr_get;
    if (vf != NULL) {
        return (_PyDescrGetSnapshot){.value_get = vf, .get = NULL};
    }
    return (_PyDescrGetSnapshot){.value_get = NULL, .get = dt->tp_descr_get};
}

static inline bool
_PyDescrGet_HasGet(const _PyDescrGetSnapshot *snap)
{
    return snap->value_get != NULL || snap->get != NULL;
}

static inline PyValue
_PyDescrGet_Invoke(const _PyDescrGetSnapshot *snap, PyObject *descr,
                   PyValueBorrow obj, PyObject *type)
{
    if (snap->value_get != NULL) {
        return snap->value_get(descr, obj, type);
    }
    assert(snap->get != NULL);
    return _PyValue_AdaptDescrGet(snap->get, descr, obj, (PyTypeObject *)type);
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_OBJECT_H */
