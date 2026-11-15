#ifndef Py_INTERNAL_GENOBJECT_H
#define Py_INTERNAL_GENOBJECT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_frame.h"         // FRAME_STATE_FINISHED()
#include "pycore_interpframe_structs.h" // _PyGenObject
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_INT8_RELAXED()

#include <stddef.h>               // offsetof()

/* All object and code pointers below are nonowning. Original receiver homes
 * retain the child objects, and their frames retain the immutable loop rows.
 * Members point to the stable record, never to the growable link array. */
typedef struct {
    PyGenObject *generator;
    const _PyIRDelegationLoop *loop;
} _PyGenDelegationLink;

enum {
    _Py_GEN_DELEGATION_SUSPENDED,
    _Py_GEN_DELEGATION_ENTERING,
    _Py_GEN_DELEGATION_RUNNING,
};

typedef struct _PyGenDelegation {
    PyGenObject *root;
    PyGenObject *leaf;
    _PyGenDelegationLink *links;
    _PyInterpreterFrame *external_frame;
    _PyErr_StackItem *external_exc;
    uint64_t instrumentation_version;
    uint64_t evaluator_version;
    uint64_t sequence;
    uint16_t count;
    uint16_t capacity;
    uint16_t recursion_debt;
    uint8_t state;
    uint8_t flags;
} _PyGenDelegation;

#define _Py_GEN_DELEGATION_MAX_MEMBERS 64
#define _Py_GEN_DELEGATION_EPOCH_DISABLED UINT64_MAX

typedef enum {
    _Py_GEN_DELEGATION_DECLINED,
    _Py_GEN_DELEGATION_ENTERED,
} _PyGenDelegationEnterResult;

typedef struct {
    _PyInstr *instr_ptr;
    _PyInstr *return_pc;
    _PyIRHomeView homes;
    _PyIRHomeAuthority home_authority;
    uint16_t return_slot;
    uint16_t phase_state;
    int8_t frame_state;
} _PyGenDelegationView;

/* Membership views are valid only until the next callback or mutation.
 * A nonmember's ordinary fields remain authoritative. */
#ifndef Py_GIL_DISABLED
PyAPI_FUNC(int8_t) _PyGen_GetEffectiveStateSlow(
    PyGenObject *gen, const _PyGenDelegation *record);
PyAPI_FUNC(void) _PyGen_MaterializeDelegationSlow(
    PyGenObject *gen, _PyGenDelegation *record, PyThreadState *owner_hint);
PyAPI_FUNC(_PyGenDelegation *) _PyGen_PrepareDelegationReturnSlow(
    PyGenObject *gen, _PyGenDelegation *record, PyThreadState *tstate,
    uint8_t reason);
PyAPI_FUNC(void) _PyGen_CommitDelegationReturnSlow(
    _PyGenDelegation *record, PyGenObject *gen);
/* Nonraising: DECLINED preserves reached homes/current frame. ENTERED has
 * applied the input exactly once; dispatch actual *entered, never replay. */
PyAPI_FUNC(_PyGenDelegationEnterResult) _PyGen_TryEnterDelegation(
    PyThreadState *tstate, _PyInterpreterFrame *caller, PyGenObject *gen,
    _PyInstr *site, _PyInstr *continuation, int base, int recipient,
    bool is_send, _PyInterpreterFrame **entered);
/* Called only from the private evaluator entry after its root sentinel link.
 * False transfers ENTERING to ordinary root authority, without a debit/input. */
PyAPI_FUNC(bool) _PyGen_EnterRetainedGenerator(
    PyThreadState *tstate, _PyInterpreterFrame *root);
/* NULL declines without taking value. A non-NULL continuation follows a full
 * suspended commit and the existing external setter taking value once. */
PyAPI_FUNC(_PyInstr *) _PyGen_TryYieldDelegationSlow(
    PyThreadState *tstate, PyGenObject *gen, _PyGenDelegation *record,
    _PyInstr *next, uint16_t recipient, bool delegated, PyValue value);
/* Cold observer mutations hold the GIL. The locked variant is for the
 * existing all-thread trace/profile walks, which already hold HEAD_LOCK. */
PyAPI_FUNC(void) _PyGen_InvalidateDelegations(PyInterpreterState *interp);
PyAPI_FUNC(void) _PyGen_InvalidateDelegationsLocked(PyInterpreterState *interp);
#else
static inline void
_PyGen_InvalidateDelegations(PyInterpreterState *interp)
{
}

static inline void
_PyGen_InvalidateDelegationsLocked(PyInterpreterState *interp)
{
}
#endif

static inline int8_t
_PyGen_GetEffectiveState(PyGenObject *gen)
{
#ifndef Py_GIL_DISABLED
    _PyGenDelegation *record = gen->gi_delegation;
    if (record != NULL) {
        return _PyGen_GetEffectiveStateSlow(gen, record);
    }
#endif
    return FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state);
}

static inline _PyInstr *
_PyGen_TryYieldDelegation(PyThreadState *tstate, PyGenObject *gen,
                         _PyInstr *next, uint16_t recipient, bool delegated,
                         PyValue value)
{
#ifndef Py_GIL_DISABLED
    _PyGenDelegation *record = gen->gi_delegation;
    if (record != NULL) {
        return _PyGen_TryYieldDelegationSlow(tstate, gen, record, next,
                                            recipient, delegated, value);
    }
#endif
    return NULL;
}

static inline void
_PyGen_MaterializeDelegation(PyGenObject *gen, PyThreadState *owner_hint)
{
#ifndef Py_GIL_DISABLED
    _PyGenDelegation *record = gen->gi_delegation;
    if (record != NULL) {
        _PyGen_MaterializeDelegationSlow(gen, record, owner_hint);
    }
#endif
}

/* The return transaction spans the ordinary child state/exception unlink.
 * No callback or owner close may occur between these two calls. */
static inline _PyGenDelegation *
_PyGen_PrepareDelegationReturn(PyGenObject *gen, PyThreadState *tstate,
                              uint8_t reason)
{
#ifndef Py_GIL_DISABLED
    _PyGenDelegation *record = gen->gi_delegation;
    if (record != NULL) {
        return _PyGen_PrepareDelegationReturnSlow(gen, record, tstate, reason);
    }
#endif
    return NULL;
}

static inline void
_PyGen_CommitDelegationReturn(_PyGenDelegation *record, PyGenObject *gen)
{
#ifndef Py_GIL_DISABLED
    if (record != NULL) {
        _PyGen_CommitDelegationReturnSlow(record, gen);
    }
#endif
}

PyAPI_FUNC(int) _PyGen_GetDelegationView(PyGenObject *gen,
                                       _PyGenDelegationView *view);

static inline void
_PyGen_ResetProfileAnchor(PyThreadState *tstate)
{
    tstate->last_profiled_frame = NULL;
    tstate->last_profiled_frame_seq++;
}

#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
static_assert(sizeof(_PyGenDelegationLink) == 16,
              "delegation links must remain bounded nonowning pairs");
static_assert(sizeof(_PyGenDelegation) == 72,
              "delegation records must match the charged layout");
static_assert(offsetof(_PyGenDelegation, count) == 64,
              "remote delegation counts follow the fixed pointer header");
static_assert(offsetof(PyGenObject, gi_iframe) ==
              offsetof(PyGenObject, gi_delegation) + sizeof(void *),
              "generator membership precedes the embedded frame");
static_assert(offsetof(PyCoroObject, cr_iframe) ==
              offsetof(PyGenObject, gi_iframe) &&
              offsetof(PyAsyncGenObject, ag_iframe) ==
              offsetof(PyGenObject, gi_iframe),
              "generator subtypes share the membership and frame layout");
static_assert(_PyIR_PHASE_CHILD_WAIT == 8 &&
              (_PyIR_PHASE_CHILD_WAIT & _PyIR_PHASE_PUBLISHED) == 0,
              "materialized child wait must retain unpublished NULL control");
#endif


static inline
PyGenObject *_PyGen_GetGeneratorFromFrame(_PyInterpreterFrame *frame)
{
    assert(frame->owner == FRAME_OWNED_BY_GENERATOR);
    size_t offset_in_gen = offsetof(PyGenObject, gi_iframe);
    return (PyGenObject *)(((char *)frame) - offset_in_gen);
}

// The generator finalizer is a no-op once its frame is cleared.
static inline int
_PyGen_FinalizerIsNoop(PyObject *op)
{
    return Py_TYPE(op)->tp_finalize == PyGen_Type.tp_finalize &&
        FRAME_STATE_FINISHED(_PyGen_GetEffectiveState((PyGenObject *)op));
}

PyAPI_FUNC(PyObject *)_PyGen_yf(PyGenObject *);
extern int _PyGen_ClearFrame(PyGenObject *self);

/* Set StopIteration(value), or a bare StopIteration for PyValue_NULL.
   Return 0, or -1 with another exception set. StopIteration's value field
   is an object, so an inline value is boxed (value-api-m1b-m2.md, B6).
   Export for '_asyncio' shared extension. */
PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyValueBorrow value);
#define _PyGen_SetStopIterationValue(V) \
    (_PyGen_SetStopIterationValue)(PyValue_Borrow(V))

/* Fetch and clear a pending StopIteration and return its value, None if
   it has none or if no exception is set. With another exception set,
   return PyValue_NULL and leave it.
   Export for '_asyncio' shared extension. */
PyAPI_FUNC(PyValue) _PyGen_FetchStopIterationValue(void);
// Set the exception passed to throw(typ[, val[, tb]]).
// Return 0 on success, -1 on failure.
extern int _PyGen_SetException(PyObject *typ, PyObject *val, PyObject *tb);

PyAPI_FUNC(PyObject *)_PyCoro_GetAwaitableIter(PyObject *o);
PyAPI_FUNC(PyObject *)_PyAsyncGenValueWrapperNew(PyThreadState *state, PyObject *);

// Exported for external JIT support
PyAPI_FUNC(PyObject *) _PyCoro_ComputeOrigin(int origin_depth, _PyInterpreterFrame *current_frame);

extern PyTypeObject _PyCoroWrapper_Type;
extern PyTypeObject _PyAsyncGenWrappedValue_Type;
extern PyTypeObject _PyAsyncGenAThrow_Type;

PyAPI_FUNC(PySendResult) _PyAsyncGenASend_Send(PyObject *iter, PyObject *arg, PyObject **result);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_GENOBJECT_H */
