#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif

#define Py_VALUE_CORE 1
#include "Python.h"
#include "pycore_cell.h"          // PyCell_GET_VALUE()
#include "pycore_code.h"          // _PyCode_IsObserved()
#include "pycore_dict.h"          // PyDict_SetValue()
#include "pycore_freelist.h"      // _Py_FREELIST_POP()
#include "pycore_function.h"      // _PyFunction_IsVersionValid()
#include "pycore_genobject.h"
#include "pycore_llist.h"         // struct llist_node
#include "pycore_list.h"          // _PyList_AppendTakeRef()
#include "pycore_modsupport.h"    // _PyArg_CheckPositional()
#include "pycore_moduleobject.h"  // _PyModule_GetState()
#include "pycore_object.h"        // _PyObject_SetMaybeWeakref
#include "pycore_pylifecycle.h"   // _Py_IsInterpreterFinalizing()
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_runtime_init.h"  // _Py_ID()
#include "pycore_setobject.h"     // PySet_AddValue()
#include "pycore_slots.h"         // _Py_value_send
#include "pycore_tuple.h"         // _PyTuple_FromPair
#include "pycore_value.h"         // PyValue_FromObjectBorrow()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_call.h"    // _PyValue_VectorcallThunk()
#include "pycore_value_ops.h"     // _PyValue_RichCompareBool()
#include "pycore_value_slots.h"   // _PyValue_FromObjectResult()

#include <stddef.h>               // offsetof()
#include <string.h>               // memcpy()


/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
module _asyncio
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=8fd17862aa989c69]*/

typedef enum {
    STATE_PENDING,
    STATE_CANCELLED,
    STATE_FINISHED
} fut_state;

#define FutureObj_HEAD(prefix)                                              \
    PyObject_HEAD                                                           \
    PyObject *prefix##_loop;                                                \
    PyObject *prefix##_callback0;                                           \
    PyObject *prefix##_context0;                                            \
    PyObject *prefix##_callbacks;                                           \
    PyObject *prefix##_exception;                                           \
    PyObject *prefix##_exception_tb;                                        \
    PyValue prefix##_result;    /* optional value home */                                              \
    PyObject *prefix##_source_tb;                                           \
    PyObject *prefix##_cancel_msg;                                          \
    PyObject *prefix##_cancelled_exc;                                       \
    PyObject *prefix##_awaited_by;                                          \
    fut_state prefix##_state;                                               \
    /* Used by profilers to make traversing the stack from an external      \
       process faster. */                                                   \
    char prefix##_is_task;                                                  \
    char prefix##_awaited_by_is_set;                                        \
    /* These bitfields need to be at the end of the struct                  \
       so that these and bitfields from TaskObj are contiguous.             \
    */                                                                      \
    unsigned prefix##_log_tb: 1;                                            \
    unsigned prefix##_blocking: 1;                                          \

typedef struct {
    FutureObj_HEAD(fut)
} FutureObj;

typedef struct TaskObj {
    FutureObj_HEAD(task)
    unsigned task_must_cancel: 1;
    unsigned task_log_destroy_pending: 1;
    int task_num_cancels_requested;
    PyObject *task_fut_waiter;
    PyObject *task_coro;
    PyObject *task_name;
    PyObject *task_context;
    struct llist_node task_node;
#ifdef Py_GIL_DISABLED
    // thread id of the thread where this task was created
    uintptr_t task_tid;
#endif
} TaskObj;

typedef struct {
    PyObject_HEAD
    TaskObj *sw_task;
    PyObject *sw_arg;
} TaskStepMethWrapper;

#define Future_CheckExact(state, obj) Py_IS_TYPE(obj, state->FutureType)
#define Task_CheckExact(state, obj) Py_IS_TYPE(obj, state->TaskType)

#define Future_Check(state, obj)                        \
    (Future_CheckExact(state, obj)                      \
     || PyObject_TypeCheck(obj, state->FutureType))

#define Task_Check(state, obj)                          \
    (Task_CheckExact(state, obj)                        \
     || PyObject_TypeCheck(obj, state->TaskType))

// This macro is optimized to quickly return for native Future *or* Task
// objects by inlining fast "exact" checks to be called first.
#define TaskOrFuture_Check(state, obj)                  \
    (Task_CheckExact(state, obj)                        \
     || Future_CheckExact(state, obj)                   \
     || PyObject_TypeCheck(obj, state->FutureType)      \
     || PyObject_TypeCheck(obj, state->TaskType))

typedef struct _Py_AsyncioModuleDebugOffsets {
    struct _asyncio_task_object {
        uint64_t size;
        uint64_t task_name;
        uint64_t task_awaited_by;
        uint64_t task_is_task;
        uint64_t task_awaited_by_is_set;
        uint64_t task_coro;
        uint64_t task_node;
    } asyncio_task_object;
    struct _asyncio_interpreter_state {
        uint64_t size;
        uint64_t asyncio_tasks_head;
    } asyncio_interpreter_state;
    struct _asyncio_thread_state {
        uint64_t size;
        uint64_t asyncio_running_loop;
        uint64_t asyncio_running_task;
        uint64_t asyncio_tasks_head;
    } asyncio_thread_state;
} Py_AsyncioModuleDebugOffsets;

GENERATE_DEBUG_SECTION(AsyncioDebug, Py_AsyncioModuleDebugOffsets _Py_AsyncioDebug)
    = {.asyncio_task_object = {
           .size = sizeof(TaskObj),
           .task_name = offsetof(TaskObj, task_name),
           .task_awaited_by = offsetof(TaskObj, task_awaited_by),
           .task_is_task = offsetof(TaskObj, task_is_task),
           .task_awaited_by_is_set = offsetof(TaskObj, task_awaited_by_is_set),
           .task_coro = offsetof(TaskObj, task_coro),
           .task_node = offsetof(TaskObj, task_node),
       },
       .asyncio_interpreter_state = {
            .size = sizeof(PyInterpreterState),
            .asyncio_tasks_head = offsetof(PyInterpreterState, asyncio_tasks_head),
       },
       .asyncio_thread_state = {
           .size = sizeof(_PyThreadStateImpl),
           .asyncio_running_loop = offsetof(_PyThreadStateImpl, asyncio_running_loop),
           .asyncio_running_task = offsetof(_PyThreadStateImpl, asyncio_running_task),
           .asyncio_tasks_head = offsetof(_PyThreadStateImpl, asyncio_tasks_head),
       }};

/* State of the _asyncio module */
typedef struct {
    PyTypeObject *FutureIterType;
    PyTypeObject *TaskStepMethWrapper_Type;
    PyTypeObject *FutureType;
    PyTypeObject *TaskType;

    PyObject *asyncio_mod;
    PyObject *context_kwname;

    /* WeakSet containing scheduled 3rd party tasks which don't
       inherit from native asyncio.Task */
    PyObject *non_asyncio_tasks;

    /* Set containing all 3rd party eagerly executing tasks which don't
       inherit from native asyncio.Task */
    PyObject *non_asyncio_eager_tasks;

    /* An isinstance type cache for the 'is_coroutine()' function. */
    PyObject *iscoroutine_typecache;

    /* Imports from asyncio.events. */
    PyObject *asyncio_get_event_loop;

    /* Imports from asyncio.base_futures. */
    PyObject *asyncio_future_repr_func;

    /* Imports from asyncio.exceptions. */
    PyObject *asyncio_CancelledError;
    PyObject *asyncio_InvalidStateError;

    /* Imports from asyncio.base_tasks. */
    PyObject *asyncio_task_get_stack_func;
    PyObject *asyncio_task_print_stack_func;
    PyObject *asyncio_task_repr_func;

    /* Imports from asyncio.coroutines. */
    PyObject *asyncio_iscoroutine_func;

    /* Imports from traceback. */
    PyObject *traceback_extract_stack;

    /* Interned names and registered fast-path cache for standard BaseEventLoop
       subclasses whose get_debug()/is_running() read _debug/_thread_id, plus
       registered stock asyncio.eager_task_factory fast path. */
    PyObject *str_debug;
    PyObject *str_thread_id;
    PyObject *base_event_loop_get_debug;
    PyObject *base_event_loop_is_running;
    uint32_t base_event_loop_get_debug_version;
    uint32_t base_event_loop_is_running_version;
    int base_event_loop_registered;
    PyObject *c_eager_task_factory;
    PyObject *std_eager_task_factory;
    uint32_t std_eager_task_factory_version;
    int eager_task_factory_registered;
    unsigned int std_loop_version;
    PyDictKeysObject *std_loop_keys;
    Py_ssize_t std_loop_keys_nentries;
    Py_ssize_t std_loop_debug_ix;
    Py_ssize_t std_loop_thread_id_ix;

    /* Counter for autogenerated Task names */
    uint64_t task_name_counter;

    /* Pointer to the asyncio debug offset to avoid it to be optimized away
       by the compiler */
    void *debug_offsets;

} asyncio_state;

static inline asyncio_state *
get_asyncio_state(PyObject *mod)
{
    asyncio_state *state = _PyModule_GetState(mod);
    assert(state != NULL);
    return state;
}

static inline asyncio_state *
get_asyncio_state_by_cls(PyTypeObject *cls)
{
    asyncio_state *state = (asyncio_state *)_PyType_GetModuleState(cls);
    assert(state != NULL);
    return state;
}

static struct PyModuleDef _asynciomodule;

static inline asyncio_state *
get_asyncio_state_by_def(PyObject *self)
{
    PyTypeObject *tp = Py_TYPE(self);
    PyObject *mod = PyType_GetModuleByDef(tp, &_asynciomodule);
    assert(mod != NULL);
    return get_asyncio_state(mod);
}

#include "clinic/_asynciomodule.c.h"


/*[clinic input]
class _asyncio.Future "FutureObj *" "NULL"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=c51565d1163fb09d]*/


/* Get FutureIter from Future */
static PyObject * future_new_iter(PyObject *);

static PyObject *
task_step_handle_result_impl(asyncio_state *state, TaskObj *task, PyObject *result);
static void unregister_task(TaskObj *task);

static void
clear_task_coro(TaskObj *task)
{
    Py_CLEAR(task->task_coro);
}


static void
set_task_coro(TaskObj *task, PyObject *coro)
{
    assert(coro != NULL);
    Py_INCREF(coro);
    Py_XSETREF(task->task_coro, coro);
}


static int
_is_coroutine(asyncio_state *state, PyObject *coro)
{
    /* 'coro' is not a native coroutine, call asyncio.iscoroutine()
       to check if it's another coroutine flavour.

       Do this check after 'future_init()'; in case we need to raise
       an error, __del__ needs a properly initialized object.
    */
    PyObject *res = PyObject_CallOneArg(state->asyncio_iscoroutine_func, coro);
    if (res == NULL) {
        return -1;
    }

    int is_res_true = _PyValue_IsTrue(PyValue_FromObjectBorrow(res));
    Py_DECREF(res);
    if (is_res_true <= 0) {
        return is_res_true;
    }

    if (PySet_GET_SIZE(state->iscoroutine_typecache) < 100) {
        /* Just in case we don't want to cache more than 100
           positive types.  That shouldn't ever happen, unless
           someone stressing the system on purpose.
        */
        if (PySet_AddValue(state->iscoroutine_typecache, _PyValue_FromObjectKnown((PyObject*) Py_TYPE(coro)))) {
            return -1;
        }
    }

    return 1;
}


static inline int
is_coroutine(asyncio_state *state, PyObject *coro)
{
    if (PyCoro_CheckExact(coro)) {
        return 1;
    }

    /* Check if `type(coro)` is in the cache.
       Caching makes is_coroutine() function almost as fast as
       PyCoro_CheckExact() for non-native coroutine-like objects
       (like coroutines compiled with Cython).

       asyncio.iscoroutine() has its own type caching mechanism.
       This cache allows us to avoid the cost of even calling
       a pure-Python function in 99.9% cases.
    */
    int has_it = PySet_ContainsValue(state->iscoroutine_typecache, _PyValue_FromObjectKnown((PyObject*) Py_TYPE(coro)));
    if (has_it == 0) {
        /* type(coro) is not in iscoroutine_typecache */
        return _is_coroutine(state, coro);
    }

    /* either an error has occurred or
       type(coro) is in iscoroutine_typecache
    */
    return has_it;
}


static PyObject *
get_future_loop(asyncio_state *state, PyObject *fut)
{
    /* Implementation of `asyncio.futures._get_loop` */

    PyObject *getloop;

    if (Future_CheckExact(state, fut) || Task_CheckExact(state, fut)) {
        PyObject *loop = ((FutureObj *)fut)->fut_loop;
        return Py_NewRef(loop);
    }

    if (PyObject_GetOptionalAttr(fut, &_Py_ID(get_loop), &getloop) < 0) {
        return NULL;
    }
    if (getloop != NULL) {
        PyObject *res = PyObject_CallNoArgs(getloop);
        Py_DECREF(getloop);
        return res;
    }

    PyValue item_v = _PyValue_GetAttr(PyValue_FromObjectBorrow(fut),
                                        &_Py_ID(_loop));
    return PyValue_IsNull(item_v) ? NULL : _PyValue_AsObjectStealAt(item_v, BOX_SITE_FIELD);
}

static PyObject *
get_event_loop(asyncio_state *state)
{
    PyObject *loop;

    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    loop = Py_XNewRef(ts->asyncio_running_loop);

    if (loop != NULL) {
        return loop;
    }

    return PyObject_CallNoArgs(state->asyncio_get_event_loop);
}


static int
call_soon(asyncio_state *state, PyObject *loop, PyObject *func, PyObject *arg,
          PyObject *ctx)
{
    PyObject *handle;

    if (ctx == NULL) {
        PyObject *stack[] = {loop, func, arg};
        size_t nargsf = 3 | PY_VECTORCALL_ARGUMENTS_OFFSET;
        handle = PyObject_VectorcallMethod(&_Py_ID(call_soon), stack, nargsf, NULL);
    }
    else {
        /* All refs in 'stack' are borrowed. */
        PyObject *stack[4];
        size_t nargs = 2;
        stack[0] = loop;
        stack[1] = func;
        if (arg != NULL) {
            stack[2] = arg;
            nargs++;
        }
        stack[nargs] = (PyObject *)ctx;
        size_t nargsf = nargs | PY_VECTORCALL_ARGUMENTS_OFFSET;
        handle = PyObject_VectorcallMethod(&_Py_ID(call_soon), stack, nargsf,
                                           state->context_kwname);
    }

    if (handle == NULL) {
        return -1;
    }
    Py_DECREF(handle);
    return 0;
}


static inline int
future_is_alive(FutureObj *fut)
{
    return fut->fut_loop != NULL;
}


static inline int
future_ensure_alive(FutureObj *fut)
{
    if (!future_is_alive(fut)) {
        PyErr_SetString(PyExc_RuntimeError,
                        "Future object is not initialized.");
        return -1;
    }
    return 0;
}


#define ENSURE_FUTURE_ALIVE(state, fut, FAILURE)                             \
    do {                                                            \
        assert(Future_Check(state, fut) || Task_Check(state, fut)); \
        (void)state;                                                \
        if (future_ensure_alive((FutureObj*)fut)) {                 \
            return FAILURE;                                            \
        }                                                           \
    } while(0);

// The same for functions that return a PyValue.


static int
future_schedule_callbacks(asyncio_state *state, FutureObj *fut)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    assert(fut->fut_state != STATE_PENDING);

    if (Task_Check(state, fut)) {
        // remove task from linked-list of tasks
        // as it is finished now
        TaskObj *task = (TaskObj *)fut;
        unregister_task(task);
    }

    if (fut->fut_callback0 != NULL) {
        /* There's a 1st callback */

        // Beware: An evil call_soon could alter fut_callback0 or fut_context0.
        // Since we are anyway clearing them after the call, whether call_soon
        // succeeds or not, the idea is to transfer ownership so that external
        // code is not able to alter them during the call.
        PyObject *fut_callback0 = fut->fut_callback0;
        fut->fut_callback0 = NULL;
        PyObject *fut_context0 = fut->fut_context0;
        fut->fut_context0 = NULL;

        int ret = call_soon(state, fut->fut_loop, fut_callback0,
                            (PyObject *)fut, fut_context0);
        Py_CLEAR(fut_callback0);
        Py_CLEAR(fut_context0);
        if (ret) {
            /* If an error occurs in pure-Python implementation,
               all callbacks are cleared. */
            Py_CLEAR(fut->fut_callbacks);
            return ret;
        }

        /* we called the first callback, now try calling
           callbacks from the 'fut_callbacks' list. */
    }

    if (fut->fut_callbacks == NULL) {
        /* No more callbacks, return. */
        return 0;
    }

    // Beware: An evil call_soon could change fut->fut_callbacks.
    // The idea is to transfer the ownership of the callbacks list
    // so that external code is not able to mutate the list during
    // the iteration.
    PyObject *callbacks = fut->fut_callbacks;
    fut->fut_callbacks = NULL;
    Py_ssize_t n = PyList_GET_SIZE(callbacks);
    for (Py_ssize_t i = 0; i < n; i++) {
        assert(PyList_GET_SIZE(callbacks) == n);
        PyValue cb_tup_v = PyList_GetValue(callbacks, i);
        PyObject *cb_tup = PyValue_IsNull(cb_tup_v) ? NULL : _PyValue_AsObjectStealAt(cb_tup_v, BOX_SITE_FIELD);
        if (cb_tup == NULL) {
            Py_DECREF(callbacks);
            return -1;
        }
        PyValue cb_v = PyTuple_GetValue(cb_tup, 0);
        PyObject *cb = PyValue_IsNull(cb_v) ? NULL : _PyValue_AsObjectStealAt(cb_v, BOX_SITE_FIELD);
        PyValue ctx_v = PyTuple_GetValue(cb_tup, 1);
        PyObject *ctx = PyValue_IsNull(ctx_v) ? NULL : _PyValue_AsObjectStealAt(ctx_v, BOX_SITE_FIELD);
        Py_DECREF(cb_tup);
        if (cb == NULL || ctx == NULL) {
            Py_XDECREF(cb);
            Py_XDECREF(ctx);
            Py_DECREF(callbacks);
            return -1;
        }

        int err = call_soon(state, fut->fut_loop, cb, (PyObject *)fut, ctx);
        Py_DECREF(cb);
        Py_DECREF(ctx);
        if (err) {
            Py_DECREF(callbacks);
            return -1;
        }
    }
    Py_DECREF(callbacks);
    return 0;
}


#ifndef Py_GIL_DISABLED
static int
std_loop_cache_refresh(asyncio_state *state, PyTypeObject *tp)
{
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        !(tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) ||
        tp->tp_getattro != PyObject_GenericGetAttr)
    {
        return 0;
    }
    if (!state->base_event_loop_registered ||
        state->base_event_loop_get_debug == NULL ||
        state->base_event_loop_is_running == NULL)
    {
        return 0;
    }
    unsigned int ver = 0;
    PyObject *gd = _PyType_LookupRefAndVersion(tp, &_Py_ID(get_debug), &ver);
    if (gd != state->base_event_loop_get_debug || ver == 0 ||
        ((PyFunctionObject *)gd)->func_version !=
            state->base_event_loop_get_debug_version)
    {
        Py_XDECREF(gd);
        return 0;
    }
    Py_DECREF(gd);

    PyObject *ir = _PyType_LookupRef(tp, &_Py_ID(is_running));
    if (ir != state->base_event_loop_is_running ||
        ((PyFunctionObject *)ir)->func_version !=
            state->base_event_loop_is_running_version)
    {
        Py_XDECREF(ir);
        return 0;
    }
    Py_DECREF(ir);

    PyObject *d_descr = _PyType_LookupRef(tp, state->str_debug);
    if (d_descr != NULL) {
        Py_DECREF(d_descr);
        return 0;
    }
    PyObject *t_descr = _PyType_LookupRef(tp, state->str_thread_id);
    if (t_descr != NULL) {
        Py_DECREF(t_descr);
        return 0;
    }

    state->std_loop_version = ver;
    state->std_loop_keys = NULL;
    state->std_loop_keys_nentries = 0;
    state->std_loop_debug_ix = -1;
    state->std_loop_thread_id_ix = -1;

    if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        PyDictKeysObject *keys = ((PyHeapTypeObject *)tp)->ht_cached_keys;
        if (keys != NULL && keys->dk_kind == DICT_KEYS_SPLIT &&
            _PyDictKeys_StringLookupSplit(keys, &_Py_ID(get_debug)) == DKIX_EMPTY &&
            _PyDictKeys_StringLookupSplit(keys, &_Py_ID(is_running)) == DKIX_EMPTY)
        {
            Py_ssize_t debug_ix = _PyDictKeys_StringLookupSplit(keys, state->str_debug);
            Py_ssize_t tid_ix = _PyDictKeys_StringLookupSplit(keys, state->str_thread_id);
            if (debug_ix >= 0 && tid_ix >= 0) {
                state->std_loop_keys = keys;
                state->std_loop_keys_nentries = keys->dk_nentries;
                state->std_loop_debug_ix = debug_ix;
                state->std_loop_thread_id_ix = tid_ix;
            }
        }
    }
    return 1;
}

static inline int
std_loop_global_observer_active(PyThreadState *tstate)
{
    if (tstate->c_profilefunc != NULL || tstate->c_tracefunc != NULL) {
        return 1;
    }
    PyInterpreterState *interp = tstate->interp;
    if (interp->eval_frame != NULL) {
        return 1;
    }
    static_assert(sizeof(interp->monitors.tools) == 16,
                  "expected 16 monitoring tool event slots");
    uint64_t m0, m1;
    memcpy(&m0, &interp->monitors.tools[0], sizeof(m0));
    memcpy(&m1, &interp->monitors.tools[8], sizeof(m1));
    return (m0 | m1) != 0;
}

/* Try to read a standard BaseEventLoop instance attribute directly without
   a Python method call.  Returns 1 with an owned PyValue in *out on hit,
   or 0 to fall back to PyObject_CallMethodNoArgs(). */
static inline int
std_loop_fast_read_attr(asyncio_state *state, PyThreadState *tstate,
                        PyObject *loop, PyObject *method_name,
                        PyObject *attr_name, int is_debug, PyValue *out)
{
    if (std_loop_global_observer_active(tstate)) {
        return 0;
    }
    PyTypeObject *tp = Py_TYPE(loop);
    if (tp->tp_version_tag == 0 || tp->tp_version_tag != state->std_loop_version) {
        if (!std_loop_cache_refresh(state, tp)) {
            return 0;
        }
    }
    PyFunctionObject *fn = (PyFunctionObject *)(is_debug
        ? state->base_event_loop_get_debug
        : state->base_event_loop_is_running);
    uint32_t expected_ver = is_debug
        ? state->base_event_loop_get_debug_version
        : state->base_event_loop_is_running_version;
    if (fn == NULL || fn->func_version != expected_ver ||
        _PyCode_IsObserved((PyCodeObject *)fn->func_code))
    {
        return 0;
    }
    PyDictObject *dict = _PyObject_GetManagedDict(loop);
    if (dict == NULL) {
        if (!(tp->tp_flags & Py_TPFLAGS_INLINE_VALUES)) {
            return 0;
        }
        PyDictKeysObject *keys = ((PyHeapTypeObject *)tp)->ht_cached_keys;
        if (keys != state->std_loop_keys ||
            keys->dk_nentries != state->std_loop_keys_nentries)
        {
            if (!std_loop_cache_refresh(state, tp) ||
                state->std_loop_keys == NULL)
            {
                return 0;
            }
        }
        PyDictValues *vals = _PyObject_InlineValues(loop);
        Py_ssize_t ix = is_debug ? state->std_loop_debug_ix
                                 : state->std_loop_thread_id_ix;
        if (!vals->valid || ix < 0 || ix >= vals->capacity) {
            return 0;
        }
        PyValueBorrow v = PyValue_Borrow(vals->values[ix]);
        if (PyValue_IsNull(v)) {
            return 0;
        }
        *out = PyValue_DUP(v);
        return 1;
    }
    if (PyDict_CheckExact(dict) && DK_IS_UNICODE(dict->ma_keys)) {
        PyValue shadow = PyValue_NULL;
        if (_PyDict_GetUnicodeValue(dict, method_name, &shadow) > 0) {
            PyValue_CLOSE(shadow);
            return 0;
        }
        if (_PyDict_GetUnicodeValue(dict, attr_name, out) > 0) {
            return 1;
        }
    }
    return 0;
}
#endif

static int
loop_get_debug(asyncio_state *state, PyObject *loop)
{
#ifndef Py_GIL_DISABLED
    PyThreadState *tstate = _PyThreadState_GET();
    PyValue debug_v = PyValue_NULL;
    if (std_loop_fast_read_attr(state, tstate, loop, &_Py_ID(get_debug),
                                state->str_debug, 1, &debug_v))
    {
        if (PyValue_IsFalse(debug_v)) {
            PyValue_CLOSE(debug_v);
            return 0;
        }
        if (PyValue_IsTrue(debug_v)) {
            PyValue_CLOSE(debug_v);
            return 1;
        }
        int is_true = _PyValue_IsTrue(PyValue_Borrow(debug_v));
        PyValue_CLOSE(debug_v);
        return is_true;
    }
#endif
    PyObject *res = PyObject_CallMethodNoArgs(loop, &_Py_ID(get_debug));
    if (res == NULL) {
        return -1;
    }
    int is_true = _PyValue_IsTrue(PyValue_FromObjectBorrow(res));
    Py_DECREF(res);
    return is_true;
}

static int
loop_is_running(asyncio_state *state, _PyThreadStateImpl *ts, PyObject *loop)
{
#ifndef Py_GIL_DISABLED
    PyValue tid_v = PyValue_NULL;
    if (std_loop_fast_read_attr(state, (PyThreadState *)ts, loop,
                                &_Py_ID(is_running), state->str_thread_id, 0,
                                &tid_v))
    {
        int running = !PyValue_IsNone(tid_v);
        PyValue_CLOSE(tid_v);
        return running;
    }
#else
    (void)state;
    (void)ts;
#endif
    PyObject *res = PyObject_CallMethodNoArgs(loop, &_Py_ID(is_running));
    if (res == NULL) {
        return -1;
    }
    int is_running = Py_IsTrue(res);
    Py_DECREF(res);
    return is_running;
}

static int
future_init_ex(asyncio_state *state, FutureObj *fut, PyObject *loop)
{
    if (fut->fut_loop != NULL) {
        PyErr_Format(PyExc_RuntimeError, "%T object is already initialized", fut);
        return -1;
    }

    int is_true;
    fut->fut_state = STATE_PENDING;
    fut->fut_log_tb = 0;
    fut->fut_blocking = 0;
    fut->fut_awaited_by_is_set = 0;
    fut->fut_is_task = 0;

    if (loop == Py_None) {
        loop = get_event_loop(state);
        if (loop == NULL) {
            return -1;
        }
    }
    else {
        Py_INCREF(loop);
    }
    fut->fut_loop = loop;

    is_true = loop_get_debug(state, fut->fut_loop);
    if (is_true < 0) {
        return -1;
    }
    if (is_true && !_Py_IsInterpreterFinalizing(_PyInterpreterState_GET())) {
        /* Only try to capture the traceback if the interpreter is not being
           finalized.  The original motivation to add a `Py_IsFinalizing()`
           call was to prevent SIGSEGV when a Future is created in a __del__
           method, which is called during the interpreter shutdown and the
           traceback module is already unloaded.
        */
        fut->fut_source_tb = PyObject_CallNoArgs(state->traceback_extract_stack);
        if (fut->fut_source_tb == NULL) {
            return -1;
        }
    }

    return 0;
}

static int
future_init(FutureObj *fut, PyObject *loop)
{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)fut);
    return future_init_ex(state, fut, loop);
}

static int
future_awaited_by_add(asyncio_state *state, FutureObj *fut, PyObject *thing)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);
    // We only want to support native asyncio Futures.
    // For further insight see the comment in the Python
    // implementation of "future_add_to_awaited_by()".
    assert(TaskOrFuture_Check(state, fut));
    assert(TaskOrFuture_Check(state, thing));

    /* Most futures/task are only awaited by one entity, so we want
       to avoid always creating a set for `fut_awaited_by`.
    */
    if (fut->fut_awaited_by == NULL) {
        assert(!fut->fut_awaited_by_is_set);
        Py_INCREF(thing);
        fut->fut_awaited_by = thing;
        return 0;
    }

    if (fut->fut_awaited_by_is_set) {
        assert(PySet_CheckExact(fut->fut_awaited_by));
        return PySet_AddValue(fut->fut_awaited_by, PyValue_FromObjectBorrow(thing));
    }

    PyObject *set = PySet_New(NULL);
    if (set == NULL) {
        return -1;
    }
    if (PySet_AddValue(set, PyValue_FromObjectBorrow(thing))) {
        Py_DECREF(set);
        return -1;
    }
    if (PySet_AddValue(set, PyValue_FromObjectBorrow(fut->fut_awaited_by))) {
        Py_DECREF(set);
        return -1;
    }
    Py_SETREF(fut->fut_awaited_by, set);
    fut->fut_awaited_by_is_set = 1;
    return 0;
}

static int
future_awaited_by_discard(asyncio_state *state, FutureObj *fut, PyObject *thing)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);
    // We only want to support native asyncio Futures.
    // For further insight see the comment in the Python
    // implementation of "future_add_to_awaited_by()".
    assert(TaskOrFuture_Check(state, fut));
    assert(TaskOrFuture_Check(state, thing));

    /* Following the semantics of 'set.discard()' here in not
       raising an error if `thing` isn't in the `awaited_by` "set".
    */
    if (fut->fut_awaited_by == NULL) {
        return 0;
    }
    if (fut->fut_awaited_by == thing) {
        Py_CLEAR(fut->fut_awaited_by);
        return 0;
    }
    if (fut->fut_awaited_by_is_set) {
        assert(PySet_CheckExact(fut->fut_awaited_by));
        int err = PySet_DiscardValue(fut->fut_awaited_by, PyValue_FromObjectBorrow(thing));
        if (err < 0) {
            return -1;
        } else {
            return 0;
        }
    }
    return 0;
}


static PyObject *
future_set_result(asyncio_state *state, FutureObj *fut, PyValueBorrow res)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    if (future_ensure_alive(fut)) {
        return NULL;
    }

    if (fut->fut_state != STATE_PENDING) {
        PyErr_SetString(state->asyncio_InvalidStateError, "invalid state");
        return NULL;
    }

    assert(PyValue_IsNull(fut->fut_result));
    fut->fut_result = PyValue_DUP(res);
    _PyValue_CheckHome(fut->fut_result);
    fut->fut_state = STATE_FINISHED;

    if (future_schedule_callbacks(state, fut) == -1) {
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *
future_set_exception(asyncio_state *state, FutureObj *fut, PyObject *exc)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    PyObject *exc_val = NULL;

    if (fut->fut_state != STATE_PENDING) {
        PyErr_SetString(state->asyncio_InvalidStateError, "invalid state");
        return NULL;
    }

    if (PyExceptionClass_Check(exc)) {
        exc_val = PyObject_CallNoArgs(exc);
        if (exc_val == NULL) {
            return NULL;
        }
        if (fut->fut_state != STATE_PENDING) {
            Py_DECREF(exc_val);
            PyErr_SetString(state->asyncio_InvalidStateError, "invalid state");
            return NULL;
        }
    }
    else {
        exc_val = Py_NewRef(exc);
    }
    if (!PyExceptionInstance_Check(exc_val)) {
        Py_DECREF(exc_val);
        PyErr_SetString(PyExc_TypeError, "invalid exception object");
        return NULL;
    }
    if (PyErr_GivenExceptionMatches(exc_val, PyExc_StopIteration)) {
        const char *msg = "StopIteration interacts badly with "
                          "generators and cannot be raised into a "
                          "Future";
        PyObject *message = PyUnicode_FromString(msg);
        if (message == NULL) {
            Py_DECREF(exc_val);
            return NULL;
        }
        PyObject *err = PyObject_CallOneArg(PyExc_RuntimeError, message);
        Py_DECREF(message);
        if (err == NULL) {
            Py_DECREF(exc_val);
            return NULL;
        }
        assert(PyExceptionInstance_Check(err));

        PyException_SetCause(err, Py_NewRef(exc_val));
        PyException_SetContext(err, Py_NewRef(exc_val));
        Py_DECREF(exc_val);
        exc_val = err;
    }

    assert(!fut->fut_exception);
    assert(!fut->fut_exception_tb);
    fut->fut_exception = exc_val;
    fut->fut_exception_tb = PyException_GetTraceback(exc_val);
    fut->fut_state = STATE_FINISHED;

    if (future_schedule_callbacks(state, fut) == -1) {
        return NULL;
    }

    fut->fut_log_tb = 1;
    Py_RETURN_NONE;
}

static PyObject *
create_cancelled_error(asyncio_state *state, FutureObj *fut)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    PyObject *exc;
    if (fut->fut_cancelled_exc != NULL) {
        /* transfer ownership */
        exc = fut->fut_cancelled_exc;
        fut->fut_cancelled_exc = NULL;
        return exc;
    }
    PyObject *msg = fut->fut_cancel_msg;
    if (msg == NULL || msg == Py_None) {
        exc = PyObject_CallNoArgs(state->asyncio_CancelledError);
    } else {
        exc = PyObject_CallOneArg(state->asyncio_CancelledError, msg);
    }
    return exc;
}

static void
future_set_cancelled_error(asyncio_state *state, FutureObj *fut)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    PyObject *exc = create_cancelled_error(state, fut);
    if (exc == NULL) {
        return;
    }
    PyErr_SetObject(state->asyncio_CancelledError, exc);
    Py_DECREF(exc);
}

static int
future_get_result(asyncio_state *state, FutureObj *fut, PyObject **result)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    if (fut->fut_state == STATE_CANCELLED) {
        future_set_cancelled_error(state, fut);
        return -1;
    }

    if (fut->fut_state != STATE_FINISHED) {
        PyErr_SetString(state->asyncio_InvalidStateError,
                        "Result is not set.");
        return -1;
    }

    fut->fut_log_tb = 0;
    if (fut->fut_exception != NULL) {
        PyObject *tb = fut->fut_exception_tb;
        if (tb == NULL) {
            tb = Py_None;
        }
        if (PyException_SetTraceback(fut->fut_exception, tb) < 0) {
            return -1;
        }
        *result = Py_NewRef(fut->fut_exception);
        return 1;
    }

    *result = _PyValue_AsObjectAt(fut->fut_result, BOX_SITE_FIELD);
    return *result == NULL ? -1 : 0;
}

static PyObject *
future_add_done_callback(asyncio_state *state, FutureObj *fut, PyObject *arg,
                         PyObject *ctx)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    if (!future_is_alive(fut)) {
        PyErr_SetString(PyExc_RuntimeError, "uninitialized Future object");
        return NULL;
    }

    if (fut->fut_state != STATE_PENDING) {
        /* The future is done/cancelled, so schedule the callback
           right away. */
        if (call_soon(state, fut->fut_loop, arg, (PyObject*) fut, ctx)) {
            return NULL;
        }
    }
    else {
        /* The future is pending, add a callback.

           Callbacks in the future object are stored as follows:

              callback0 -- a pointer to the first callback
              callbacks -- a list of 2nd, 3rd, ... callbacks

           Invariants:

            * callbacks != NULL:
                There are some callbacks in the list.  Just
                add the new callback to it.

            * callbacks == NULL and callback0 == NULL:
                This is the first callback.  Set it to callback0.

            * callbacks == NULL and callback0 != NULL:
                This is a second callback.  Initialize callbacks
                with a new list and add the new callback to it.
        */

        if (fut->fut_callbacks == NULL && fut->fut_callback0 == NULL) {
            fut->fut_callback0 = Py_NewRef(arg);
            fut->fut_context0 = Py_NewRef(ctx);
        }
        else {
            PyObject *tup = _PyTuple_PackValues(2, (PyValueBorrow[]){PyValue_FromObjectBorrow(arg), PyValue_FromObjectBorrow((PyObject *)ctx)});
            if (tup == NULL) {
                return NULL;
            }

            if (fut->fut_callbacks != NULL) {
                int err = PyList_AppendValue(fut->fut_callbacks, PyValue_FromObjectBorrow(tup));
                if (err) {
                    Py_DECREF(tup);
                    return NULL;
                }
                Py_DECREF(tup);
            }
            else {
                fut->fut_callbacks = PyList_New(1);
                if (fut->fut_callbacks == NULL) {
                    Py_DECREF(tup);
                    return NULL;
                }

                PyList_SET_VALUE(fut->fut_callbacks, 0, PyValue_PrepareOwned(tup));  /* borrow */
            }
        }
    }

    Py_RETURN_NONE;
}

static PyObject *
future_cancel(asyncio_state *state, FutureObj *fut, PyObject *msg)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    fut->fut_log_tb = 0;

    if (fut->fut_state != STATE_PENDING) {
        Py_RETURN_FALSE;
    }
    fut->fut_state = STATE_CANCELLED;

    Py_XINCREF(msg);
    Py_XSETREF(fut->fut_cancel_msg, msg);

    if (future_schedule_callbacks(state, fut) == -1) {
        return NULL;
    }

    Py_RETURN_TRUE;
}

/*[clinic input]
_asyncio.Future.__init__

    *
    loop: object = None

This class is *almost* compatible with concurrent.futures.Future.

    Differences:

    - result() and exception() do not take a timeout argument and
      raise an exception when the future isn't done yet.

    - Callbacks registered with add_done_callback() are always called
      via the event loop's call_soon_threadsafe().

    - This class is not compatible with the wait() and as_completed()
      methods in the concurrent.futures package.
[clinic start generated code]*/

static int
_asyncio_Future___init___impl(FutureObj *self, PyValueBorrow loop)
/*[clinic end generated code: output=f7cee09f51ecfe52 input=89af317082bc0bf8]*/

{
    PyObject *loop_obj = _PyValue_AsObjectAt(loop, BOX_SITE_FIELD);
    if (loop_obj == NULL) {
        return -1;
    }
    int res = future_init(self, loop_obj);
    Py_DECREF(loop_obj);
    return res;
}

static int
FutureObj_clear(PyObject *op)
{
    FutureObj *fut = (FutureObj*)op;
    Py_CLEAR(fut->fut_loop);
    Py_CLEAR(fut->fut_callback0);
    Py_CLEAR(fut->fut_context0);
    Py_CLEAR(fut->fut_callbacks);
    PyValue_CLEAR(fut->fut_result);
    Py_CLEAR(fut->fut_exception);
    Py_CLEAR(fut->fut_exception_tb);
    Py_CLEAR(fut->fut_source_tb);
    Py_CLEAR(fut->fut_cancel_msg);
    Py_CLEAR(fut->fut_cancelled_exc);
    Py_CLEAR(fut->fut_awaited_by);
    fut->fut_awaited_by_is_set = 0;
    PyObject_ClearManagedDict((PyObject *)fut);
    return 0;
}

static int
FutureObj_traverse(PyObject *op, visitproc visit, void *arg)
{
    FutureObj *fut = (FutureObj*)op;
    Py_VISIT(Py_TYPE(fut));
    Py_VISIT(fut->fut_loop);
    Py_VISIT(fut->fut_callback0);
    Py_VISIT(fut->fut_context0);
    Py_VISIT(fut->fut_callbacks);
    _Py_VISIT_VALUE(fut->fut_result);
    Py_VISIT(fut->fut_exception);
    Py_VISIT(fut->fut_exception_tb);
    Py_VISIT(fut->fut_source_tb);
    Py_VISIT(fut->fut_cancel_msg);
    Py_VISIT(fut->fut_cancelled_exc);
    Py_VISIT(fut->fut_awaited_by);
    return PyObject_VisitManagedDict((PyObject *)fut, visit, arg);
}

/*[clinic input]
@critical_section
_asyncio.Future.result

Return the result this future represents.

If the future has been cancelled, raises CancelledError.  If the
future's result isn't yet available, raises InvalidStateError.  If
the future is done and has an exception set, this exception is
raised.
[clinic start generated code]*/

static PyValue
_asyncio_Future_result_impl(FutureObj *self)
/*[clinic end generated code: output=61ee2de991f65889 input=ee20e126776cbb04]*/
{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)self);
    PyObject *result;

    if (!future_is_alive(self)) {
        PyErr_SetString(state->asyncio_InvalidStateError,
                        "Future object is not initialized.");
        return PyValue_NULL;
    }

    int res = future_get_result(state, self, &result);

    if (res == -1) {
        return PyValue_NULL;
    }

    if (res == 0) {
        return _PyValue_FromObjectResult(result);
    }

    assert(res == 1);

    PyErr_SetObject(PyExceptionInstance_Class(result), result);
    Py_DECREF(result);
    return PyValue_NULL;
}

/*[clinic input]
@critical_section
_asyncio.Future.exception

    cls: defining_class
    /

Return the exception that was set on this future.

The exception (or None if no exception was set) is returned only if
the future is done.  If the future has been cancelled, raises
CancelledError.  If the future isn't done yet, raises
InvalidStateError.
[clinic start generated code]*/

static PyValue
_asyncio_Future_exception_impl(FutureObj *self, PyTypeObject *cls)
/*[clinic end generated code: output=8dc50de58d899890 input=647d1fd1fc403301]*/
{
    if (!future_is_alive(self)) {
        asyncio_state *state = get_asyncio_state_by_cls(cls);
        PyErr_SetString(state->asyncio_InvalidStateError,
                        "Future object is not initialized.");
        return PyValue_NULL;
    }

    if (self->fut_state == STATE_CANCELLED) {
        asyncio_state *state = get_asyncio_state_by_cls(cls);
        future_set_cancelled_error(state, self);
        return PyValue_NULL;
    }

    if (self->fut_state != STATE_FINISHED) {
        asyncio_state *state = get_asyncio_state_by_cls(cls);
        PyErr_SetString(state->asyncio_InvalidStateError,
                        "Exception is not set.");
        return PyValue_NULL;
    }

    if (self->fut_exception != NULL) {
        self->fut_log_tb = 0;
        return PyValue_DUP(PyValue_FromObjectBorrow(self->fut_exception));
    }

    return PyValue_None;
}

/*[clinic input]
@critical_section
_asyncio.Future.set_result

    cls: defining_class
    result: object
    /

Mark the future done and set its result.

If the future is already done when this method is called, raises
InvalidStateError.
[clinic start generated code]*/

static PyValue
_asyncio_Future_set_result_impl(FutureObj *self, PyTypeObject *cls,
                                PyValueBorrow result)
/*[clinic end generated code: output=4dd38d2a2178dd12 input=4069306f03a3b6ee]*/
{
    asyncio_state *state = get_asyncio_state_by_cls(cls);
    ENSURE_FUTURE_ALIVE(state, self, PyValue_NULL)
    return _PyValue_FromObjectResult(future_set_result(state, self, result));
}

/*[clinic input]
@critical_section
_asyncio.Future.set_exception

    cls: defining_class
    exception: object
    /

Mark the future done and set an exception.

If the future is already done when this method is called, raises
InvalidStateError.
[clinic start generated code]*/

static PyValue
_asyncio_Future_set_exception_impl(FutureObj *self, PyTypeObject *cls,
                                   PyValueBorrow exception)
/*[clinic end generated code: output=ceac529bd880dc37 input=b6eab43a389bc966]*/
{
    asyncio_state *state = get_asyncio_state_by_cls(cls);
    ENSURE_FUTURE_ALIVE(state, self, PyValue_NULL)
    PyObject *exc_obj = _PyValue_AsObjectAt(exception, BOX_SITE_PARSER);
    if (exc_obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = future_set_exception(state, self, exc_obj);
    Py_DECREF(exc_obj);
    return _PyValue_FromObjectResult(res);
}

/*[clinic input]
@critical_section
_asyncio.Future.add_done_callback

    cls: defining_class
    fn: object
    /
    *
    context: object = NULL

Add a callback to be run when the future becomes done.

The callback is called with a single argument - the future object.
If the future is already done when this is called, the callback is
scheduled with call_soon.
[clinic start generated code]*/

static PyValue
_asyncio_Future_add_done_callback_impl(FutureObj *self, PyTypeObject *cls,
                                       PyValueBorrow fn,
                                       PyValueBorrow context)
/*[clinic end generated code: output=6ec436498fc83bd7 input=f4f6adb074cd3e0f]*/
{
    asyncio_state *state = get_asyncio_state_by_cls(cls);
    PyObject *fn_obj = _PyValue_AsObjectAt(fn, BOX_SITE_PARSER);
    if (fn_obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *context_obj;
    if (PyValue_IsNull(context)) {
        context_obj = PyContext_CopyCurrent();
    }
    else {
        context_obj = _PyValue_AsObjectAt(context, BOX_SITE_PARSER);
    }
    if (context_obj == NULL) {
        Py_DECREF(fn_obj);
        return PyValue_NULL;
    }
    PyObject *res = future_add_done_callback(state, self, fn_obj, context_obj);
    Py_DECREF(context_obj);
    Py_DECREF(fn_obj);
    return _PyValue_FromObjectResult(res);
}

/*[clinic input]
@critical_section
_asyncio.Future.remove_done_callback

    cls: defining_class
    fn: object
    /

Remove all instances of a callback from the "call when done" list.

Returns the number of callbacks removed.
[clinic start generated code]*/

static PyValue
_asyncio_Future_remove_done_callback_impl(FutureObj *self, PyTypeObject *cls,
                                          PyValueBorrow fn)
/*[clinic end generated code: output=e7092d3f94db52da input=3afbc9f6a673091b]*/
{
    PyObject *newlist;
    Py_ssize_t len, i, j=0;
    Py_ssize_t cleared_callback0 = 0;

    asyncio_state *state = get_asyncio_state_by_cls(cls);
    ENSURE_FUTURE_ALIVE(state, self, PyValue_NULL)

    if (self->fut_callback0 != NULL) {
        // Beware: An evil PyObject_RichCompareBool could free fut_callback0
        // before a recursive call is made with that same arg. For details, see
        // https://github.com/python/cpython/pull/125967#discussion_r1816593340.
        PyObject *fut_callback0 = Py_NewRef(self->fut_callback0);
        int cmp = _PyValue_RichCompareBool(
            PyValue_FromObjectBorrow(fut_callback0), fn, Py_EQ);
        Py_DECREF(fut_callback0);
        if (cmp == -1) {
            return PyValue_NULL;
        }
        if (cmp == 1) {
            /* callback0 == fn */
            Py_CLEAR(self->fut_callback0);
            Py_CLEAR(self->fut_context0);
            cleared_callback0 = 1;
        }
    }

    if (self->fut_callbacks == NULL) {
        return PyValue_FromInt64(cleared_callback0);
    }

    len = PyList_GET_SIZE(self->fut_callbacks);
    if (len == 0) {
        Py_CLEAR(self->fut_callbacks);
        return PyValue_FromInt64(cleared_callback0);
    }

    if (len == 1) {
        PyValue cb_tup_v2 = PyList_GetValue(self->fut_callbacks, 0);
        PyObject *cb_tup = PyValue_IsNull(cb_tup_v2) ? NULL : _PyValue_AsObjectStealAt(cb_tup_v2, BOX_SITE_FIELD);
        if (cb_tup == NULL) {
            return PyValue_NULL;
        }
        PyValue cb_v2 = PyTuple_GetValue(cb_tup, 0);
        PyObject *cb = PyValue_IsNull(cb_v2) ? NULL : _PyValue_AsObjectStealAt(cb_v2, BOX_SITE_FIELD);
        Py_DECREF(cb_tup);
        if (cb == NULL) {
            return PyValue_NULL;
        }
        int cmp = _PyValue_RichCompareBool(PyValue_FromObjectBorrow(cb), fn, Py_EQ);
        Py_DECREF(cb);
        if (cmp == -1) {
            return PyValue_NULL;
        }
        if (cmp == 1) {
            /* callbacks[0] == fn */
            Py_CLEAR(self->fut_callbacks);
            return PyValue_FromInt64(1 + cleared_callback0);
        }
        /* callbacks[0] != fn and len(callbacks) == 1 */
        return PyValue_FromInt64(cleared_callback0);
    }

    newlist = PyList_New(len);
    if (newlist == NULL) {
        return PyValue_NULL;
    }

    // Beware: PyObject_RichCompareBool below may change fut_callbacks.
    // See GH-97592.
    for (i = 0;
         self->fut_callbacks != NULL && i < PyList_GET_SIZE(self->fut_callbacks);
         i++) {
        int ret;
        PyValue item_v2 = PyList_GetValue(self->fut_callbacks, i);
        PyObject *item = PyValue_IsNull(item_v2) ? NULL : _PyValue_AsObjectStealAt(item_v2, BOX_SITE_FIELD);
        if (item == NULL) {
            goto fail;
        }
        PyValue cb_v3 = PyTuple_GetValue(item, 0);
        PyObject *cb = PyValue_IsNull(cb_v3) ? NULL : _PyValue_AsObjectStealAt(cb_v3, BOX_SITE_FIELD);
        if (cb == NULL) {
            Py_DECREF(item);
            goto fail;
        }
        ret = _PyValue_RichCompareBool(PyValue_FromObjectBorrow(cb), fn, Py_EQ);
        Py_DECREF(cb);
        if (ret == 0) {
            if (j < len) {
                PyList_SET_VALUE(newlist, j, PyValue_PrepareOwned(item));
                j++;
                continue;
            }
            ret = PyList_AppendValue(newlist, PyValue_FromObjectBorrow(item));
        }
        Py_DECREF(item);
        if (ret < 0) {
            goto fail;
        }
    }

    // Note: fut_callbacks may have been cleared.
    if (j == 0 || self->fut_callbacks == NULL) {
        Py_CLEAR(self->fut_callbacks);
        Py_DECREF(newlist);
        return PyValue_FromInt64(len + cleared_callback0);
    }

    if (j < len) {
        Py_SET_SIZE(newlist, j);
    }
    j = PyList_GET_SIZE(newlist);
    len = PyList_GET_SIZE(self->fut_callbacks);
    if (j != len) {
        if (PyList_SetSlice(self->fut_callbacks, 0, len, newlist) < 0) {
            goto fail;
        }
    }
    Py_DECREF(newlist);
    return PyValue_FromInt64(len - j + cleared_callback0);

fail:
    Py_DECREF(newlist);
    return PyValue_NULL;
}

/*[clinic input]
@critical_section
_asyncio.Future.cancel

    cls: defining_class
    /
    msg: object = None

Cancel the future and schedule callbacks.

If the future is already done or cancelled, return False.
Otherwise, change the future's state to cancelled, schedule the
callbacks and return True.
[clinic start generated code]*/

static PyValue
_asyncio_Future_cancel_impl(FutureObj *self, PyTypeObject *cls,
                            PyValueBorrow msg)
/*[clinic end generated code: output=8d508618a3a4b80b input=0c9157547a964c4c]*/
{
    asyncio_state *state = get_asyncio_state_by_cls(cls);
    ENSURE_FUTURE_ALIVE(state, self, PyValue_NULL)
    PyObject *msg_obj = NULL;
    if (!PyValue_IsNull(msg)) {
        msg_obj = _PyValue_AsObjectAt(msg, BOX_SITE_FIELD);
        if (msg_obj == NULL) {
            return PyValue_NULL;
        }
    }
    PyObject *res = future_cancel(state, self, msg_obj);
    Py_XDECREF(msg_obj);
    return _PyValue_FromObjectResult(res);
}

/*[clinic input]
@critical_section
_asyncio.Future.cancelled

Return True if the future was cancelled.
[clinic start generated code]*/

static PyValue
_asyncio_Future_cancelled_impl(FutureObj *self)
/*[clinic end generated code: output=8e890ce338aca705 input=9b8644819a675416]*/
{
    if (future_is_alive(self) && self->fut_state == STATE_CANCELLED) {
        return PyValue_True;
    }
    else {
        return PyValue_False;
    }
}

/*[clinic input]
@critical_section
_asyncio.Future.done

Return True if the future is done.

Done means either that a result / exception are available, or that
the future was cancelled.
[clinic start generated code]*/

static PyValue
_asyncio_Future_done_impl(FutureObj *self)
/*[clinic end generated code: output=d17697fc1b07e7b7 input=acf2c2347f3c01d8]*/
{
    if (!future_is_alive(self) || self->fut_state == STATE_PENDING) {
        return PyValue_False;
    }
    else {
        return PyValue_True;
    }
}

/*[clinic input]
@critical_section
_asyncio.Future.get_loop

    cls: defining_class
    /

Return the event loop the Future is bound to.
[clinic start generated code]*/

static PyValue
_asyncio_Future_get_loop_impl(FutureObj *self, PyTypeObject *cls)
/*[clinic end generated code: output=fdbeb029fc798695 input=f3ce629bfd9f45c1]*/
{
    asyncio_state *state = get_asyncio_state_by_cls(cls);
    ENSURE_FUTURE_ALIVE(state, self, PyValue_NULL)
    return PyValue_DUP(PyValue_FromObjectBorrow(self->fut_loop));
}

/*[clinic input]
@critical_section
@getter
_asyncio.Future._asyncio_awaited_by
[clinic start generated code]*/

static PyObject *
_asyncio_Future__asyncio_awaited_by_get_impl(FutureObj *self)
/*[clinic end generated code: output=932af76d385d2e2a input=64c1783df2d44d2b]*/
{
    /* Implementation of a Python getter. */
    if (self->fut_awaited_by == NULL) {
        Py_RETURN_NONE;
    }
    if (self->fut_awaited_by_is_set) {
        /* Already a set, just wrap it into a frozen set and return. */
        assert(PySet_CheckExact(self->fut_awaited_by));
        return PyFrozenSet_New(self->fut_awaited_by);
    }

    PyObject *set = PyFrozenSet_New(NULL);
    if (set == NULL) {
        return NULL;
    }
    if (PySet_AddValue(set, PyValue_FromObjectBorrow(self->fut_awaited_by))) {
        Py_DECREF(set);
        return NULL;
    }
    return set;
}


/*[clinic input]
@critical_section
@getter
_asyncio.Future._asyncio_future_blocking -> bool
[clinic start generated code]*/

static int
_asyncio_Future__asyncio_future_blocking_get_impl(FutureObj *self)
/*[clinic end generated code: output=32944de3df031979 input=2a51a0cf31a96826]*/
{
    return future_is_alive(self) && self->fut_blocking;
}

/*[clinic input]
@critical_section
@setter
_asyncio.Future._asyncio_future_blocking
    value: bool
[clinic start generated code]*/

static int
_asyncio_Future__asyncio_future_blocking_set_impl(FutureObj *self, int value)
/*[clinic end generated code: output=be2d5cb1cad6dd30 input=81780cb7b89f28e1]*/
{
    if (future_ensure_alive(self)) {
        return -1;
    }
    self->fut_blocking = value;
    return 0;
}

/*[clinic input]
@critical_section
@getter
_asyncio.Future._log_traceback -> bool
[clinic start generated code]*/

static int
_asyncio_Future__log_traceback_get_impl(FutureObj *self)
/*[clinic end generated code: output=ba1356634182ac25 input=50f4db8eca9d1fb4]*/
{
    if (future_ensure_alive(self)) {
        return -1;
    }
    return self->fut_log_tb;
}

/*[clinic input]
@critical_section
@setter
_asyncio.Future._log_traceback
    value: bool
[clinic start generated code]*/

static int
_asyncio_Future__log_traceback_set_impl(FutureObj *self, int value)
/*[clinic end generated code: output=ad84ae67ef80e3ad input=30c0f841c945c73f]*/
{
    if (value) {
        PyErr_SetString(PyExc_ValueError,
                        "_log_traceback can only be set to False");
        return -1;
    }
    self->fut_log_tb = value;
    return 0;
}
/*[clinic input]
@critical_section
@getter
_asyncio.Future._loop
[clinic start generated code]*/

static PyObject *
_asyncio_Future__loop_get_impl(FutureObj *self)
/*[clinic end generated code: output=5ba31563eecfeedf input=0337130bc5781670]*/
{
    if (!future_is_alive(self)) {
        Py_RETURN_NONE;
    }
    return Py_NewRef(self->fut_loop);
}

/*[clinic input]
@critical_section
@getter
_asyncio.Future._callbacks
[clinic start generated code]*/

static PyObject *
_asyncio_Future__callbacks_get_impl(FutureObj *self)
/*[clinic end generated code: output=b40d360505fcc583 input=7a466649530c01bb]*/
{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)self);
    ENSURE_FUTURE_ALIVE(state, self, NULL)

    Py_ssize_t len = 0;
    if (self->fut_callback0 != NULL) {
        len++;
    }
    if (self->fut_callbacks != NULL) {
        len += PyList_GET_SIZE(self->fut_callbacks);
    }

    if (len == 0) {
        Py_RETURN_NONE;
    }

    PyObject *callbacks = PyList_New(len);
    if (callbacks == NULL) {
        return NULL;
    }

    Py_ssize_t i = 0;
    if (self->fut_callback0 != NULL) {
        assert(self->fut_context0 != NULL);
        PyObject *tup0 = _PyTuple_PackValues(2, (PyValueBorrow[]){PyValue_FromObjectBorrow(self->fut_callback0), PyValue_FromObjectBorrow(self->fut_context0)});
        if (tup0 == NULL) {
            Py_DECREF(callbacks);
            return NULL;
        }
        PyList_SET_VALUE(callbacks, i, PyValue_PrepareOwned(tup0));
        i++;
    }

    if (self->fut_callbacks != NULL) {
        for (Py_ssize_t j = 0; j < PyList_GET_SIZE(self->fut_callbacks); j++) {
            PyValue cb = PyList_GetValue(self->fut_callbacks, j);
            if (PyValue_IsNull(cb)) {
                Py_DECREF(callbacks);
                return NULL;
            }
            PyList_SET_VALUE(callbacks, i, cb);
            i++;
        }
    }

    return callbacks;
}

/*[clinic input]
@critical_section
@getter
_asyncio.Future._result
[clinic start generated code]*/

static PyObject *
_asyncio_Future__result_get_impl(FutureObj *self)
/*[clinic end generated code: output=6877e8ce97333873 input=624f8e28e67f2636]*/

{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)self);
    ENSURE_FUTURE_ALIVE(state, self, NULL)
    if (PyValue_IsNull(self->fut_result)) {
        Py_RETURN_NONE;
    }
    return _PyValue_AsObjectAt(self->fut_result, BOX_SITE_FIELD);
}

/*[clinic input]
@critical_section
@getter
_asyncio.Future._exception
[clinic start generated code]*/

static PyObject *
_asyncio_Future__exception_get_impl(FutureObj *self)
/*[clinic end generated code: output=32f2c93b9e021a9b input=1828a1fcac929710]*/
{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)self);
    ENSURE_FUTURE_ALIVE(state, self, NULL)
    if (self->fut_exception == NULL) {
        Py_RETURN_NONE;
    }
    return Py_NewRef(self->fut_exception);
}

/*[clinic input]
@critical_section
@getter
_asyncio.Future._source_traceback
[clinic start generated code]*/

static PyObject *
_asyncio_Future__source_traceback_get_impl(FutureObj *self)
/*[clinic end generated code: output=d4f12b09af22f61b input=3c831fbde5da90d0]*/
{
    if (!future_is_alive(self) || self->fut_source_tb == NULL) {
        Py_RETURN_NONE;
    }
    return Py_NewRef(self->fut_source_tb);
}

/*[clinic input]
@critical_section
@getter
_asyncio.Future._cancel_message
[clinic start generated code]*/

static PyObject *
_asyncio_Future__cancel_message_get_impl(FutureObj *self)
/*[clinic end generated code: output=52ef6444f92cedac input=54c12c67082e4eea]*/
{
    if (self->fut_cancel_msg == NULL) {
        Py_RETURN_NONE;
    }
    return Py_NewRef(self->fut_cancel_msg);
}

/*[clinic input]
@critical_section
@setter
_asyncio.Future._cancel_message
[clinic start generated code]*/

static int
_asyncio_Future__cancel_message_set_impl(FutureObj *self, PyObject *value)
/*[clinic end generated code: output=0854b2f77bff2209 input=f461d17f2d891fad]*/
{
    Py_INCREF(value);
    Py_XSETREF(self->fut_cancel_msg, value);
    return 0;
}

/*[clinic input]
@critical_section
@getter
_asyncio.Future._state
[clinic start generated code]*/

static PyObject *
_asyncio_Future__state_get_impl(FutureObj *self)
/*[clinic end generated code: output=622f560a3fa69c63 input=7c5ad023a93423ff]*/
{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)self);
    PyObject *ret = NULL;

    ENSURE_FUTURE_ALIVE(state, self, NULL)

    switch (self->fut_state) {
    case STATE_PENDING:
        ret = &_Py_ID(PENDING);
        break;
    case STATE_CANCELLED:
        ret = &_Py_ID(CANCELLED);
        break;
    case STATE_FINISHED:
        ret = &_Py_ID(FINISHED);
        break;
    default:
        assert (0);
    }
    assert(_Py_IsImmortal(ret));
    return ret;
}

static PyObject *
FutureObj_repr(PyObject *op)
{
    FutureObj *fut = (FutureObj*)op;
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)fut);
    ENSURE_FUTURE_ALIVE(state, fut, NULL)
    return PyObject_CallOneArg(state->asyncio_future_repr_func, (PyObject *)fut);
}

/*[clinic input]
@critical_section
_asyncio.Future._make_cancelled_error

Create the CancelledError to raise if the Future is cancelled.

This should only be called once when handling a cancellation since
it erases the context exception value.
[clinic start generated code]*/

static PyValue
_asyncio_Future__make_cancelled_error_impl(FutureObj *self)
/*[clinic end generated code: output=2ce4de0691ac3aa8 input=ccb90df8c3c18bcd]*/
{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)self);
    return _PyValue_FromObjectResult(create_cancelled_error(state, self));
}

static void
FutureObj_finalize(PyObject *op)
{
    FutureObj *fut = (FutureObj*)op;
    PyObject *context;
    PyObject *message = NULL;
    PyObject *func;

    if (!fut->fut_log_tb) {
        return;
    }
    assert(fut->fut_exception != NULL);
    fut->fut_log_tb = 0;

    /* Save the current exception, if any. */
    PyObject *exc = PyErr_GetRaisedException();

    context = PyDict_New();
    if (context == NULL) {
        goto finally;
    }

    message = PyUnicode_FromFormat(
        "%s exception was never retrieved", _PyType_Name(Py_TYPE(fut)));
    if (message == NULL) {
        goto finally;
    }

    if (PyDict_SetValue(context, _PyValue_FromObjectKnown(&_Py_ID(message)), PyValue_FromObjectBorrow(message)) < 0 ||
        PyDict_SetValue(context, _PyValue_FromObjectKnown(&_Py_ID(exception)), PyValue_FromObjectBorrow(fut->fut_exception)) < 0 ||
        PyDict_SetValue(context, _PyValue_FromObjectKnown(&_Py_ID(future)), PyValue_FromObjectBorrow((PyObject*)fut)) < 0) {
        goto finally;
    }
    if (fut->fut_source_tb != NULL) {
        if (PyDict_SetValue(context, _PyValue_FromObjectKnown(&_Py_ID(source_traceback)), PyValue_FromObjectBorrow(fut->fut_source_tb)) < 0) {
            goto finally;
        }
    }

    PyValue func_v = _PyValue_GetAttr(PyValue_FromObjectBorrow(fut->fut_loop),
                                        &_Py_ID(call_exception_handler));
    func = PyValue_IsNull(func_v) ? NULL : _PyValue_AsObjectStealAt(func_v, BOX_SITE_FIELD);
    if (func != NULL) {
        PyObject *res = PyObject_CallOneArg(func, context);
        if (res == NULL) {
            PyErr_FormatUnraisable("Exception ignored while calling asyncio "
                                   "function %R", func);
        }
        else {
            Py_DECREF(res);
        }
        Py_DECREF(func);
    }

finally:
    Py_XDECREF(context);
    Py_XDECREF(message);

    /* Restore the saved exception. */
    PyErr_SetRaisedException(exc);
}

static PyMethodDef FutureType_methods[] = {
    _ASYNCIO_FUTURE_RESULT_METHODDEF
    _ASYNCIO_FUTURE_EXCEPTION_METHODDEF
    _ASYNCIO_FUTURE_SET_RESULT_METHODDEF
    _ASYNCIO_FUTURE_SET_EXCEPTION_METHODDEF
    _ASYNCIO_FUTURE_ADD_DONE_CALLBACK_METHODDEF
    _ASYNCIO_FUTURE_REMOVE_DONE_CALLBACK_METHODDEF
    _ASYNCIO_FUTURE_CANCEL_METHODDEF
    _ASYNCIO_FUTURE_CANCELLED_METHODDEF
    _ASYNCIO_FUTURE_DONE_METHODDEF
    _ASYNCIO_FUTURE_GET_LOOP_METHODDEF
    _ASYNCIO_FUTURE__MAKE_CANCELLED_ERROR_METHODDEF
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
    PyDoc_STR("Futures are generic over the type of their results")},
    {NULL, NULL}        /* Sentinel */
};

static PyGetSetDef FutureType_getsetlist[] = {
    _ASYNCIO_FUTURE__STATE_GETSETDEF
    _ASYNCIO_FUTURE__ASYNCIO_FUTURE_BLOCKING_GETSETDEF
    _ASYNCIO_FUTURE__LOOP_GETSETDEF
    _ASYNCIO_FUTURE__CALLBACKS_GETSETDEF
    _ASYNCIO_FUTURE__RESULT_GETSETDEF
    _ASYNCIO_FUTURE__EXCEPTION_GETSETDEF
    _ASYNCIO_FUTURE__LOG_TRACEBACK_GETSETDEF
    _ASYNCIO_FUTURE__SOURCE_TRACEBACK_GETSETDEF
    _ASYNCIO_FUTURE__CANCEL_MESSAGE_GETSETDEF
    _ASYNCIO_FUTURE__ASYNCIO_AWAITED_BY_GETSETDEF
    {NULL} /* Sentinel */
};

static void FutureObj_dealloc(PyObject *self);

static PyType_Slot Future_slots[] = {
    {Py_tp_dealloc, FutureObj_dealloc},
    {Py_tp_repr, FutureObj_repr},
    {Py_tp_doc, (void *)_asyncio_Future___init____doc__},
    {Py_tp_traverse, FutureObj_traverse},
    {Py_tp_clear, FutureObj_clear},
    {Py_tp_iter, future_new_iter},
    {Py_tp_methods, FutureType_methods},
    {Py_tp_getset, FutureType_getsetlist},
    {Py_tp_init, _asyncio_Future___init__},
    {Py_tp_new, PyType_GenericNew},
    {Py_tp_finalize, FutureObj_finalize},

    // async slots
    {Py_am_await, future_new_iter},
    {0, NULL},
};

static PyType_Spec Future_spec = {
    .name = "_asyncio.Future",
    .basicsize = sizeof(FutureObj),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE | Py_TPFLAGS_MANAGED_DICT |
              Py_TPFLAGS_MANAGED_WEAKREF),
    .slots = Future_slots,
};

static void
FutureObj_dealloc(PyObject *self)
{
    if (PyObject_CallFinalizerFromDealloc(self) < 0) {
        // resurrected.
        return;
    }

    PyTypeObject *tp = Py_TYPE(self);
    PyObject_GC_UnTrack(self);

    PyObject_ClearWeakRefs(self);

    (void)FutureObj_clear(self);
    tp->tp_free(self);
    Py_DECREF(tp);
}


/*********************** Future Iterator **************************/

typedef struct futureiterobject {
    PyObject_HEAD
    FutureObj *future;
} futureiterobject;


static void
FutureIter_dealloc(PyObject *it)
{
    PyTypeObject *tp = Py_TYPE(it);

    assert(_PyType_HasFeature(tp, Py_TPFLAGS_HEAPTYPE));

    PyObject_GC_UnTrack(it);
    tp->tp_clear(it);

    if (!_Py_FREELIST_PUSH(futureiters, it, Py_futureiters_MAXFREELIST)) {
        PyObject_GC_Del(it);
        Py_DECREF(tp);
    }
}

static _PyStatusValue
FutureIter_am_send_value_lock_held(FutureObj *fut)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(fut);

    if (fut->fut_state == STATE_PENDING) {
        if (!fut->fut_blocking) {
            fut->fut_blocking = 1;
            return (_PyStatusValue){PYGEN_NEXT,
                                    _PyValue_FromObjectResult(Py_NewRef(fut))};
        }
        PyErr_SetString(PyExc_RuntimeError,
                        "await wasn't used with future");
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    PyValue res_value = _asyncio_Future_result_impl(fut);
    if (!PyValue_IsNull(res_value)) {
        return (_PyStatusValue){PYGEN_RETURN, res_value};
    }

    return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
}

static _PyStatusValue
FutureIter_am_send_value(PyObject *op, PyValueBorrow Py_UNUSED(arg))
{
    futureiterobject *it = (futureiterobject*)op;

    FutureObj *fut;
    Py_BEGIN_CRITICAL_SECTION(op);
    fut = (FutureObj*)Py_XNewRef(it->future);
    Py_END_CRITICAL_SECTION();

    if (fut == NULL) {
        PyErr_SetNone(PyExc_StopIteration);
        return (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
    }

    /* arg is unused, see the comment on FutureIter_send for clarification */
    _PyStatusValue res;
    Py_BEGIN_CRITICAL_SECTION(fut);
    res = FutureIter_am_send_value_lock_held(fut);
    Py_END_CRITICAL_SECTION();
    Py_DECREF(fut);
    return res;
}

_Py_VALUE_THUNK_SEND(FutureIter_am_send, FutureIter_am_send_value)


static PyObject *
FutureIter_iternext(PyObject *it)
{
    _PyStatusValue sv = FutureIter_am_send_value(it, PyValue_Borrow(PyValue_None));
    switch (sv.status) {
        case PYGEN_RETURN:
            (void)_PyGen_SetStopIterationValue(PyValue_Borrow(sv.value));
            PyValue_CLOSE(sv.value);
            return NULL;
        case PYGEN_NEXT:
            return _PyValue_AsObjectStealAt(sv.value, BOX_SITE_ITERATION);
        case PYGEN_ERROR:
            return NULL;
        default:
            Py_UNREACHABLE();
    }
}

static PyObject *
FutureIter_send(PyObject *self, PyObject *unused)
{
    /* Future.__iter__ doesn't care about values that are pushed to the
     * generator, it just returns self.result().
     */
    return FutureIter_iternext(self);
}

static PyObject *
FutureIter_throw(PyObject *op, PyObject *const *args, Py_ssize_t nargs)
{
    futureiterobject *self = (futureiterobject*)op;
    PyObject *type, *val = NULL, *tb = NULL;
    if (!_PyArg_CheckPositional("throw", nargs, 1, 3)) {
        return NULL;
    }
    if (nargs > 1) {
        if (PyErr_WarnEx(PyExc_DeprecationWarning,
                            "the (type, exc, tb) signature of throw() is deprecated, "
                            "use the single-arg signature instead.",
                            1) < 0) {
            return NULL;
        }
    }

    type = args[0];
    if (nargs == 3) {
        val = args[1];
        tb = args[2];
    }
    else if (nargs == 2) {
        val = args[1];
    }

    if (val == Py_None) {
        val = NULL;
    }
    if (tb == Py_None ) {
        tb = NULL;
    } else if (tb != NULL && !PyTraceBack_Check(tb)) {
        PyErr_SetString(PyExc_TypeError, "throw() third argument must be a traceback");
        return NULL;
    }

    Py_INCREF(type);
    Py_XINCREF(val);
    Py_XINCREF(tb);

    if (PyExceptionClass_Check(type)) {
        PyErr_NormalizeException(&type, &val, &tb);
        /* No need to call PyException_SetTraceback since we'll be calling
           PyErr_Restore for `type`, `val`, and `tb`. */
    } else if (PyExceptionInstance_Check(type)) {
        if (val) {
            PyErr_SetString(PyExc_TypeError,
                            "instance exception may not have a separate value");
            goto fail;
        }
        val = type;
        type = PyExceptionInstance_Class(type);
        Py_INCREF(type);
        if (tb == NULL)
            tb = PyException_GetTraceback(val);
    } else {
        PyErr_SetString(PyExc_TypeError,
                        "exceptions must be classes deriving BaseException or "
                        "instances of such a class");
        goto fail;
    }

    Py_BEGIN_CRITICAL_SECTION(self);
    Py_CLEAR(self->future);
    Py_END_CRITICAL_SECTION();

    PyErr_Restore(type, val, tb);

    return NULL;

  fail:
    Py_DECREF(type);
    Py_XDECREF(val);
    Py_XDECREF(tb);
    return NULL;
}

static PyObject *
FutureIter_close(PyObject *self, PyObject *arg)
{
    futureiterobject *it = (futureiterobject*)self;
    Py_BEGIN_CRITICAL_SECTION(self);
    Py_CLEAR(it->future);
    Py_END_CRITICAL_SECTION();
    Py_RETURN_NONE;
}

static int
FutureIter_clear(PyObject *op)
{
    futureiterobject *it = (futureiterobject*)op;
    Py_CLEAR(it->future);
    return 0;
}

static int
FutureIter_traverse(PyObject *op, visitproc visit, void *arg)
{
    futureiterobject *it = (futureiterobject*)op;
    Py_VISIT(Py_TYPE(it));
    Py_VISIT(it->future);
    return 0;
}

static PyMethodDef FutureIter_methods[] = {
    {"send",  FutureIter_send, METH_O, NULL},
    {"throw", _PyCFunction_CAST(FutureIter_throw), METH_FASTCALL, NULL},
    {"close", FutureIter_close, METH_NOARGS, NULL},
    {NULL, NULL}        /* Sentinel */
};

static PyType_Slot FutureIter_slots[] = {
    {Py_tp_dealloc, FutureIter_dealloc},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_traverse, FutureIter_traverse},
    {Py_tp_clear, FutureIter_clear},
    {Py_tp_iter, PyObject_SelfIter},
    {Py_tp_iternext, FutureIter_iternext},
    {Py_tp_methods, FutureIter_methods},

    // async methods
    {Py_am_send, FutureIter_am_send},
    {_Py_value_send, FutureIter_am_send_value},
    {0, NULL},
};

static PyType_Spec FutureIter_spec = {
    .name = "_asyncio.FutureIter",
    .basicsize = sizeof(futureiterobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = FutureIter_slots,
};

static PyObject *
future_new_iter(PyObject *fut)
{
    futureiterobject *it;

    asyncio_state *state = get_asyncio_state_by_def((PyObject *)fut);
    ENSURE_FUTURE_ALIVE(state, fut, NULL)

    it = _Py_FREELIST_POP(futureiterobject, futureiters);
    if (it == NULL) {
        it = PyObject_GC_New(futureiterobject, state->FutureIterType);
        if (it == NULL) {
            return NULL;
        }
    }

    it->future = (FutureObj*)Py_NewRef(fut);
    PyObject_GC_Track(it);
    return (PyObject*)it;
}


/*********************** Task **************************/


/*[clinic input]
class _asyncio.Task "TaskObj *" "NULL"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=02144afc5046997c]*/

static int task_call_step_soon(asyncio_state *state, TaskObj *, PyObject *);
static PyObject *task_wakeup(PyObject *op, PyObject *arg);
static PyObject *task_step(asyncio_state *, TaskObj *, PyObject *);
static int task_eager_start(_PyThreadStateImpl *ts, asyncio_state *state, TaskObj *task);

/* ----- Task._step wrapper */

static int
TaskStepMethWrapper_clear(PyObject *op)
{
    TaskStepMethWrapper *o = (TaskStepMethWrapper*)op;
    Py_CLEAR(o->sw_task);
    Py_CLEAR(o->sw_arg);
    return 0;
}

static void
TaskStepMethWrapper_dealloc(PyObject *op)
{
    TaskStepMethWrapper *o = (TaskStepMethWrapper*)op;
    PyTypeObject *tp = Py_TYPE(o);
    PyObject_GC_UnTrack(o);
    (void)TaskStepMethWrapper_clear(op);
    Py_TYPE(o)->tp_free(o);
    Py_DECREF(tp);
}

static PyObject *
TaskStepMethWrapper_call(PyObject *op,
                         PyObject *args, PyObject *kwds)
{
    TaskStepMethWrapper *o = (TaskStepMethWrapper*)op;
    if (kwds != NULL && PyDict_GET_SIZE(kwds) != 0) {
        PyErr_SetString(PyExc_TypeError, "function takes no keyword arguments");
        return NULL;
    }
    if (args != NULL && PyTuple_GET_SIZE(args) != 0) {
        PyErr_SetString(PyExc_TypeError, "function takes no positional arguments");
        return NULL;
    }
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)o);
    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(o->sw_task);
    res = task_step(state, o->sw_task, o->sw_arg);
    Py_END_CRITICAL_SECTION();
    return res;
}

static int
TaskStepMethWrapper_traverse(PyObject *op,
                             visitproc visit, void *arg)
{
    TaskStepMethWrapper *o = (TaskStepMethWrapper*)op;
    Py_VISIT(Py_TYPE(o));
    Py_VISIT(o->sw_task);
    Py_VISIT(o->sw_arg);
    return 0;
}

static PyObject *
TaskStepMethWrapper_get___self__(PyObject *op, void *Py_UNUSED(closure))
{
    TaskStepMethWrapper *o = (TaskStepMethWrapper*)op;
    if (o->sw_task) {
        return Py_NewRef(o->sw_task);
    }
    Py_RETURN_NONE;
}

static PyGetSetDef TaskStepMethWrapper_getsetlist[] = {
    {"__self__", TaskStepMethWrapper_get___self__, NULL, NULL},
    {NULL} /* Sentinel */
};

static PyType_Slot TaskStepMethWrapper_slots[] = {
    {Py_tp_getset, TaskStepMethWrapper_getsetlist},
    {Py_tp_dealloc, TaskStepMethWrapper_dealloc},
    {Py_tp_call, TaskStepMethWrapper_call},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_traverse, TaskStepMethWrapper_traverse},
    {Py_tp_clear, TaskStepMethWrapper_clear},
    {0, NULL},
};

static PyType_Spec TaskStepMethWrapper_spec = {
    .name = "_asyncio.TaskStepMethWrapper",
    .basicsize = sizeof(TaskStepMethWrapper),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = TaskStepMethWrapper_slots,
};

static PyObject *
TaskStepMethWrapper_new(TaskObj *task, PyObject *arg)
{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)task);
    TaskStepMethWrapper *o;
    o = PyObject_GC_New(TaskStepMethWrapper, state->TaskStepMethWrapper_Type);
    if (o == NULL) {
        return NULL;
    }

    o->sw_task = (TaskObj*)Py_NewRef(task);
    o->sw_arg = Py_XNewRef(arg);

    PyObject_GC_Track(o);
    return (PyObject*) o;
}

/* ----- Task._wakeup implementation */

static  PyMethodDef TaskWakeupDef = {
    "task_wakeup",
    task_wakeup,
    METH_O,
    NULL
};

/* ----- Task introspection helpers */

static void
register_task(_PyThreadStateImpl *ts, TaskObj *task)
{
    if (task->task_node.next != NULL) {
        // already registered
        assert(task->task_node.prev != NULL);
        return;
    }
    struct llist_node *head = &ts->asyncio_tasks_head;
    llist_insert_tail(head, &task->task_node);
}

static inline void
unregister_task_safe(TaskObj *task)
{
    if (task->task_node.next == NULL) {
        // not registered
        assert(task->task_node.prev == NULL);
        return;
    }
    llist_remove(&task->task_node);
}

static void
unregister_task(TaskObj *task)
{
#ifdef Py_GIL_DISABLED
    // check if we are in the same thread
    // if so, we can avoid locking
    if (task->task_tid == _Py_ThreadId()) {
        unregister_task_safe(task);
    }
    else {
        // we are in a different thread
        // stop the world then check and remove the task
        PyThreadState *tstate = _PyThreadState_GET();
        _PyEval_StopTheWorld(tstate->interp);
        unregister_task_safe(task);
        _PyEval_StartTheWorld(tstate->interp);
    }
#else
    unregister_task_safe(task);
#endif
}

static int
enter_task(_PyThreadStateImpl *ts, PyObject *loop, PyObject *task)
{
    if (!_PyObject_IsSame(ts->asyncio_running_loop, loop)) {
        PyErr_Format(PyExc_RuntimeError, "loop %R is not the running loop", loop);
        return -1;
    }

    if (ts->asyncio_running_task != NULL) {
        PyErr_Format(
            PyExc_RuntimeError,
            "Cannot enter into task %R while another " \
            "task %R is being executed.",
            task, ts->asyncio_running_task);
        return -1;
    }

    ts->asyncio_running_task = Py_NewRef(task);
    return 0;
}

static int
leave_task(_PyThreadStateImpl *ts, PyObject *loop, PyObject *task)
{
    if (!_PyObject_IsSame(ts->asyncio_running_loop, loop)) {
        PyErr_Format(PyExc_RuntimeError, "loop %R is not the running loop", loop);
        return -1;
    }

    if (!_PyObject_IsSame(ts->asyncio_running_task, task)) {
        PyErr_Format(
            PyExc_RuntimeError,
            "Invalid attempt to leave task %R while " \
            "task %R is entered.",
            task, ts->asyncio_running_task ? ts->asyncio_running_task : Py_None);
        return -1;
    }
    Py_CLEAR(ts->asyncio_running_task);
    return 0;
}

static PyObject *
swap_current_task(_PyThreadStateImpl *ts, PyObject *loop, PyObject *task)
{
    if (!_PyObject_IsSame(ts->asyncio_running_loop, loop)) {
        PyErr_Format(PyExc_RuntimeError, "loop %R is not the running loop", loop);
        return NULL;
    }

    /* transfer ownership to avoid redundant ref counting */
    PyObject *prev_task = ts->asyncio_running_task;
    if (task != Py_None) {
        ts->asyncio_running_task = Py_NewRef(task);
    } else {
        ts->asyncio_running_task = NULL;
    }
    if (prev_task == NULL) {
        Py_RETURN_NONE;
    }
    return prev_task;
}

/* ----- Task */


static int
task_init_impl(asyncio_state *state, TaskObj *self, PyValueBorrow coro,
               PyValueBorrow loop, PyValueBorrow name,
               PyValueBorrow context, int eager_start)
{
    int init_res;
    if (PyValue_IsObject(loop)) {
        init_res = future_init_ex(state, (FutureObj *)self,
                                  PyValue_AsKnownObjectBorrow(loop));
    }
    else {
        PyObject *loop_obj = _PyValue_AsObjectAt(loop, BOX_SITE_FIELD);
        if (loop_obj == NULL) {
            return -1;
        }
        init_res = future_init_ex(state, (FutureObj *)self, loop_obj);
        Py_DECREF(loop_obj);
    }
    if (init_res) {
        return -1;
    }
    self->task_is_task = 1;

    PyObject *coro_obj;
    int coro_owned = 0;
    if (PyValue_IsObject(coro)) {
        coro_obj = PyValue_AsKnownObjectBorrow(coro);
    }
    else {
        coro_obj = _PyValue_AsObjectAt(coro, BOX_SITE_FIELD);
        if (coro_obj == NULL) {
            return -1;
        }
        coro_owned = 1;
    }
    int is_coro = is_coroutine(state, coro_obj);
    if (is_coro <= 0) {
        if (is_coro == 0) {
            self->task_log_destroy_pending = 0;
            PyErr_Format(PyExc_TypeError,
                         "a coroutine was expected, got %R",
                         coro_obj);
        }
        if (coro_owned) {
            Py_DECREF(coro_obj);
        }
        return -1;
    }

    if (PyValue_IsNone(context)) {
        Py_XSETREF(self->task_context, PyContext_CopyCurrent());
        if (self->task_context == NULL) {
            if (coro_owned) {
                Py_DECREF(coro_obj);
            }
            return -1;
        }
    } else if (!(PyValue_IsObject(context)
                 && PyContext_CheckExact(PyValue_AsKnownObjectBorrow(context)))) {
        // gh-157301: the passed value must be a contextvars.Context
        self->task_log_destroy_pending = 0;
        PyObject *context_obj = _PyValue_AsObjectAt(context, BOX_SITE_PARSER);
        if (context_obj == NULL) {
            if (coro_owned) {
                Py_DECREF(coro_obj);
            }
            return -1;
        }
        PyErr_Format(PyExc_TypeError,
                     "a contextvars.Context was expected, got %T",
                     context_obj);
        Py_DECREF(context_obj);
        if (coro_owned) {
            Py_DECREF(coro_obj);
        }
        return -1;
    } else {
        Py_XSETREF(self->task_context,
                   Py_NewRef(PyValue_AsKnownObjectBorrow(context)));
    }

    Py_CLEAR(self->task_fut_waiter);
#ifdef Py_GIL_DISABLED
    self->task_tid = _Py_ThreadId();
#endif
    self->task_must_cancel = 0;
    self->task_log_destroy_pending = 1;
    self->task_num_cancels_requested = 0;
    set_task_coro(self, coro_obj);
    if (coro_owned) {
        Py_DECREF(coro_obj);
    }

    PyObject *name_obj;
    if (PyValue_IsNone(name)) {
        // optimization: defer task name formatting
        // store the task counter as PyLong in the name
        // for deferred formatting in get_name
#ifdef Py_GIL_DISABLED
        unsigned long long counter = _Py_atomic_add_uint64(&state->task_name_counter, 1) + 1;
#else
        unsigned long long counter = ++state->task_name_counter;
#endif
        name_obj = PyLong_FromUnsignedLongLong(counter);
    } else if (!(PyValue_IsObject(name) && PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(name)))) {
        name_obj = _PyValue_Str(name);
    } else {
        name_obj = Py_NewRef(PyValue_AsKnownObjectBorrow(name));
    }
    Py_XSETREF(self->task_name, name_obj);
    if (self->task_name == NULL) {
        return -1;
    }
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
#ifdef Py_GIL_DISABLED
    // This is required so that _Py_TryIncref(self)
    // works correctly in non-owning threads.
    _PyObject_SetMaybeWeakref((PyObject *)self);
#endif
    if (eager_start) {
        // gh-154695: loop may be None here, future_init() resolved it into task_loop.
        int is_loop_running = loop_is_running(state, ts, self->task_loop);
        if (is_loop_running < 0) {
            return -1;
        }
        if (is_loop_running) {
            if (task_eager_start(ts, state, self)) {
                return -1;
            }
            return 0;
        }
    }

    if (task_call_step_soon(state, self, NULL)) {
        return -1;
    }
    register_task(ts, self);
    return 0;
}

static PyValue
task_create_fast(asyncio_state *state, PyValueBorrow coro,
                 PyValueBorrow loop, PyValueBorrow name,
                 PyValueBorrow context, int eager_start)
{
    PyTypeObject *tp = state->TaskType;
    TaskObj *self = (TaskObj *)tp->tp_alloc(tp, 0);
    if (self == NULL) {
        return PyValue_NULL;
    }
    if (task_init_impl(state, self, coro, loop, name, context, eager_start) < 0) {
        Py_DECREF(self);
        return PyValue_NULL;
    }
    return _PyValue_FromObjectResult((PyObject *)self);
}

static PyValue
Task_vectorcall_value(PyThreadState *tstate, PyObject *type,
                      const PyValue *args, size_t nargsf, PyObject *kwnames)
{
    PyTypeObject *tp = _PyType_CAST(type);
    asyncio_state *state = get_asyncio_state_by_cls(tp);
    assert(tp == state->TaskType);
    assert(PyType_HasFeature(tp, Py_TPFLAGS_IMMUTABLETYPE));

    if (_Py_EnterRecursiveCallTstate(tstate, " while calling a Python object")) {
        return PyValue_NULL;
    }

    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    PyValueBorrow coro = PyValue_Borrow(PyValue_None);
    PyValueBorrow loop = PyValue_Borrow(PyValue_None);
    PyValueBorrow name = PyValue_Borrow(PyValue_None);
    PyValueBorrow context = PyValue_Borrow(PyValue_None);
    int eager_start = 0;

    int parsed = 0;
    int has_eager_start = 0;
    PyValueBorrow eager_start_v = PyValue_Borrow(PyValue_False);
    if (nargs == 1) {
        coro = PyValue_Borrow(args[0]);
        if (kwnames == NULL) {
            parsed = 1;
        }
        else {
            Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwnames);
            const PyValue *kw_items = _PyTuple_ITEMS(kwnames);
            unsigned int seen = 0;
            parsed = 1;
            for (Py_ssize_t i = 0; i < nkwargs; i++) {
                PyValueBorrow k = PyValue_Borrow(kw_items[i]);
                if (!PyValue_IsObject(k)) {
                    parsed = 0;
                    break;
                }
                PyObject *kw = PyValue_AsKnownObjectBorrow(k);
                if (kw == &_Py_ID(loop) && !(seen & 1u)) {
                    seen |= 1u;
                    loop = PyValue_Borrow(args[1 + i]);
                }
                else if (kw == &_Py_ID(name) && !(seen & 2u)) {
                    seen |= 2u;
                    name = PyValue_Borrow(args[1 + i]);
                }
                else if (kw == &_Py_ID(context) && !(seen & 4u)) {
                    seen |= 4u;
                    context = PyValue_Borrow(args[1 + i]);
                }
                else if (kw == &_Py_ID(eager_start) && !(seen & 8u)) {
                    seen |= 8u;
                    has_eager_start = 1;
                    eager_start_v = PyValue_Borrow(args[1 + i]);
                }
                else {
                    parsed = 0;
                    break;
                }
            }
        }
    }

    if (parsed) {
        if (has_eager_start) {
            eager_start = _PyValue_IsTrue(eager_start_v);
            if (eager_start < 0) {
                _Py_LeaveRecursiveCallTstate(tstate);
                return PyValue_NULL;
            }
        }
    }
    else {
        static const char * const _keywords[] = {
            "coro", "loop", "name", "context", "eager_start", NULL
        };
        static _PyArg_Parser _parser = {
            .keywords = _keywords,
            .fname = "Task",
        };
        Py_ssize_t _idx[5];
        if (!_PyArg_UnpackKeywordsValue(args, nargs, kwnames, &_parser,
                /*minpos*/ 1, /*maxpos*/ 1, /*minkw*/ 0, /*varpos*/ 0, _idx, 5))
        {
            _Py_LeaveRecursiveCallTstate(tstate);
            return PyValue_NULL;
        }
        coro = PyValue_Borrow(args[_idx[0]]);
        loop = _idx[1] >= 0 ? PyValue_Borrow(args[_idx[1]]) : PyValue_Borrow(PyValue_None);
        name = _idx[2] >= 0 ? PyValue_Borrow(args[_idx[2]]) : PyValue_Borrow(PyValue_None);
        context = _idx[3] >= 0 ? PyValue_Borrow(args[_idx[3]]) : PyValue_Borrow(PyValue_None);
        eager_start = 0;
        if (_idx[4] >= 0) {
            eager_start = _PyValue_IsTrue(PyValue_Borrow(args[_idx[4]]));
            if (eager_start < 0) {
                _Py_LeaveRecursiveCallTstate(tstate);
                return PyValue_NULL;
            }
        }
    }

    PyValue res = task_create_fast(state, coro, loop, name, context, eager_start);
    _Py_LeaveRecursiveCallTstate(tstate);
    return res;
}

/*[clinic input]
_asyncio.Task.__init__

    coro: object
    *
    loop: object = None
    name: object = None
    context: object = None
    eager_start: bool = False

A coroutine wrapped in a Future.
[clinic start generated code]*/

static int
_asyncio_Task___init___impl(TaskObj *self, PyValueBorrow coro,
                            PyValueBorrow loop, PyValueBorrow name,
                            PyValueBorrow context, int eager_start)
/*[clinic end generated code: output=ba257283a1da0f43 input=18e3f113a51b829d]*/
{
    asyncio_state *state = get_asyncio_state_by_def((PyObject *)self);
    return task_init_impl(state, self, coro, loop, name, context, eager_start);
}

static int
TaskObj_clear(PyObject *op)
{
    TaskObj *task = (TaskObj*)op;
    (void)FutureObj_clear(op);
    clear_task_coro(task);
    Py_CLEAR(task->task_context);
    Py_CLEAR(task->task_name);
    Py_CLEAR(task->task_fut_waiter);
    return 0;
}

static int
TaskObj_traverse(PyObject *op, visitproc visit, void *arg)
{
    TaskObj *task = (TaskObj*)op;
    Py_VISIT(Py_TYPE(task));
    Py_VISIT(task->task_context);
    Py_VISIT(task->task_coro);
    Py_VISIT(task->task_name);
    Py_VISIT(task->task_fut_waiter);
    FutureObj *fut = (FutureObj *)task;
    Py_VISIT(fut->fut_loop);
    Py_VISIT(fut->fut_callback0);
    Py_VISIT(fut->fut_context0);
    Py_VISIT(fut->fut_callbacks);
    _Py_VISIT_VALUE(fut->fut_result);
    Py_VISIT(fut->fut_exception);
    Py_VISIT(fut->fut_exception_tb);
    Py_VISIT(fut->fut_source_tb);
    Py_VISIT(fut->fut_cancel_msg);
    Py_VISIT(fut->fut_cancelled_exc);
    Py_VISIT(fut->fut_awaited_by);
    return PyObject_VisitManagedDict((PyObject *)fut, visit, arg);
}

/*[clinic input]
@critical_section
@getter
_asyncio.Task._log_destroy_pending -> bool
[clinic start generated code]*/

static int
_asyncio_Task__log_destroy_pending_get_impl(TaskObj *self)
/*[clinic end generated code: output=98b5f7bad24a2381 input=a87002bdf72e380b]*/
{
    return self->task_log_destroy_pending;
}

/*[clinic input]
@critical_section
@setter
_asyncio.Task._log_destroy_pending
    value: bool
[clinic start generated code]*/

static int
_asyncio_Task__log_destroy_pending_set_impl(TaskObj *self, int value)
/*[clinic end generated code: output=132bbf2b4c627777 input=533fea7776daa075]*/
{
    self->task_log_destroy_pending = value;
    return 0;
}


/*[clinic input]
@critical_section
@getter
_asyncio.Task._must_cancel
[clinic start generated code]*/

static PyObject *
_asyncio_Task__must_cancel_get_impl(TaskObj *self)
/*[clinic end generated code: output=70e79b900996c363 input=2d04529fb23feedf]*/
{
    if (self->task_must_cancel) {
        Py_RETURN_TRUE;
    }
    else {
        Py_RETURN_FALSE;
    }
}

/*[clinic input]
@critical_section
@getter
_asyncio.Task._coro
[clinic start generated code]*/

static PyObject *
_asyncio_Task__coro_get_impl(TaskObj *self)
/*[clinic end generated code: output=a2726012ab5fd531 input=323c31a272020624]*/
{
    if (self->task_coro) {
        return Py_NewRef(self->task_coro);
    }

    Py_RETURN_NONE;
}


/*[clinic input]
@critical_section
@getter
_asyncio.Task._fut_waiter
[clinic start generated code]*/

static PyObject *
_asyncio_Task__fut_waiter_get_impl(TaskObj *self)
/*[clinic end generated code: output=c4f966b847fefcdf input=4d1005d725e72db7]*/
{
    if (self->task_fut_waiter) {
        return Py_NewRef(self->task_fut_waiter);
    }

    Py_RETURN_NONE;
}

static PyObject *
TaskObj_repr(PyObject *task)
{
    asyncio_state *state = get_asyncio_state_by_def(task);
    return PyObject_CallOneArg(state->asyncio_task_repr_func, task);
}


/*[clinic input]
@critical_section
_asyncio.Task._make_cancelled_error

Create the CancelledError to raise if the Task is cancelled.

This should only be called once when handling a cancellation since
it erases the context exception value.
[clinic start generated code]*/

static PyValue
_asyncio_Task__make_cancelled_error_impl(TaskObj *self)
/*[clinic end generated code: output=15d3e93ff13506dc input=2d3213be0cb02390]*/
{
    FutureObj *fut = (FutureObj*)self;
    return _asyncio_Future__make_cancelled_error_impl(fut);
}


/*[clinic input]
@critical_section
_asyncio.Task.cancel

    msg: object = None

Request that this task cancel itself.

This arranges for a CancelledError to be thrown into the
wrapped coroutine on the next cycle through the event loop.
The coroutine then has a chance to clean up or even deny
the request using try/except/finally.

Unlike Future.cancel, this does not guarantee that the
task will be cancelled: the exception might be caught and
acted upon, delaying cancellation of the task or preventing
cancellation completely.  The task may also return a value or
raise a different exception.

Immediately after this method is called, Task.cancelled() will
not return True (unless the task was already cancelled).  A
task will be marked as cancelled when the wrapped coroutine
terminates with a CancelledError exception (even if cancel()
was not called).

This also increases the task's count of cancellation requests.
[clinic start generated code]*/

static PyValue
_asyncio_Task_cancel_impl(TaskObj *self, PyValueBorrow msg)
/*[clinic end generated code: output=a36ca42b97297d6e input=6125d45b9a6a5abd]*/
{
    self->task_log_tb = 0;

    if (self->task_state != STATE_PENDING) {
        return PyValue_False;
    }

    PyObject *msg_obj = NULL;
    if (!PyValue_IsNull(msg)) {
        msg_obj = _PyValue_AsObjectAt(msg, BOX_SITE_FIELD);
        if (msg_obj == NULL) {
            return PyValue_NULL;
        }
    }

    self->task_num_cancels_requested += 1;

    // These three lines are controversial.  See discussion starting at
    // https://github.com/python/cpython/pull/31394#issuecomment-1053545331
    // and corresponding code in tasks.py.
    // if (self->task_num_cancels_requested > 1) {
    //     Py_RETURN_FALSE;
    // }

    if (self->task_fut_waiter) {
        PyObject *res;
        int is_true;

        res = PyObject_CallMethodOneArg(self->task_fut_waiter,
                                           &_Py_ID(cancel), msg_obj);
        if (res == NULL) {
            Py_XDECREF(msg_obj);
            return PyValue_NULL;
        }

        is_true = _PyValue_IsTrue(PyValue_FromObjectBorrow(res));
        Py_DECREF(res);
        if (is_true < 0) {
            Py_XDECREF(msg_obj);
            return PyValue_NULL;
        }

        if (is_true) {
            Py_XDECREF(msg_obj);
            return PyValue_True;
        }
    }

    self->task_must_cancel = 1;
    Py_XSETREF(self->task_cancel_msg, msg_obj);
    return PyValue_True;
}

/*[clinic input]
@critical_section
_asyncio.Task.cancelling

Return the count of the task's cancellation requests.

This count is incremented when .cancel() is called
and may be decremented using .uncancel().
[clinic start generated code]*/

static PyValue
_asyncio_Task_cancelling_impl(TaskObj *self)
/*[clinic end generated code: output=953f25ef266dc41b input=5ef89b1b38f080ee]*/
/*[clinic end generated code]*/
{
    return PyValue_FromInt64(self->task_num_cancels_requested);
}

/*[clinic input]
@critical_section
_asyncio.Task.uncancel

Decrement the task's count of cancellation requests.

This should be used by tasks that catch CancelledError
and wish to continue indefinitely until they are cancelled again.

Returns the remaining number of cancellation requests.
[clinic start generated code]*/

static PyValue
_asyncio_Task_uncancel_impl(TaskObj *self)
/*[clinic end generated code: output=c343dccc82269c32 input=cb3220b0e5afd61d]*/
/*[clinic end generated code]*/
{
    if (self->task_num_cancels_requested > 0) {
        self->task_num_cancels_requested -= 1;
        if (self->task_num_cancels_requested == 0) {
            self->task_must_cancel = 0;
        }
    }
    return PyValue_FromInt64(self->task_num_cancels_requested);
}

/*[clinic input]
_asyncio.Task.get_stack

    cls: defining_class
    /
    *
    limit: object = None

Return the list of stack frames for this task's coroutine.

If the coroutine is not done, this returns the stack where it is
suspended.  If the coroutine has completed successfully or was
cancelled, this returns an empty list.  If the coroutine was
terminated by an exception, this returns the list of traceback
frames.

The frames are always ordered from oldest to newest.

The optional limit gives the maximum number of frames to
return; by default all available frames are returned.  Its
meaning differs depending on whether a stack or a traceback is
returned: the newest frames of a stack are returned, but the
oldest frames of a traceback are returned.  (This matches the
behavior of the traceback module.)

For reasons beyond our control, only one stack frame is
returned for a suspended coroutine.
[clinic start generated code]*/

static PyValue
_asyncio_Task_get_stack_impl(TaskObj *self, PyTypeObject *cls,
                             PyValueBorrow limit)
/*[clinic end generated code: output=b92edf46010a7680 input=8e01c9b2618ae953]*/
{
    asyncio_state *state = get_asyncio_state_by_cls(cls);
    PyObject *limit_obj = _PyValue_AsObjectAt(limit, BOX_SITE_PARSER);
    if (limit_obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *stack[] = {(PyObject *)self, limit_obj};
    PyObject *res = PyObject_Vectorcall(state->asyncio_task_get_stack_func,
                                        stack, 2, NULL);
    Py_DECREF(limit_obj);
    return _PyValue_FromObjectResult(res);
}

/*[clinic input]
_asyncio.Task.print_stack

    cls: defining_class
    /
    *
    limit: object = None
    file: object = None

Print the stack or traceback for this task's coroutine.

This produces output similar to that of the traceback module,
for the frames retrieved by get_stack().  The limit argument
is passed to get_stack().  The file argument is an I/O stream
to which the output is written; by default output is written
to sys.stderr.
[clinic start generated code]*/

static PyValue
_asyncio_Task_print_stack_impl(TaskObj *self, PyTypeObject *cls,
                               PyValueBorrow limit, PyValueBorrow file)
/*[clinic end generated code: output=a3f522da643e1e75 input=150b35ba2d3a7dee]*/
{
    asyncio_state *state = get_asyncio_state_by_cls(cls);
    PyObject *limit_obj = _PyValue_AsObjectAt(limit, BOX_SITE_PARSER);
    if (limit_obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *file_obj = _PyValue_AsObjectAt(file, BOX_SITE_PARSER);
    if (file_obj == NULL) {
        Py_DECREF(limit_obj);
        return PyValue_NULL;
    }
    PyObject *stack[] = {(PyObject *)self, limit_obj, file_obj};
    PyObject *res = PyObject_Vectorcall(state->asyncio_task_print_stack_func,
                                        stack, 3, NULL);
    Py_DECREF(file_obj);
    Py_DECREF(limit_obj);
    return _PyValue_FromObjectResult(res);
}

/*[clinic input]
_asyncio.Task.set_result

    result: object
    /
[clinic start generated code]*/

static PyValue
_asyncio_Task_set_result_impl(TaskObj *self, PyValueBorrow result)
/*[clinic end generated code: output=d95df36cb5a77a2c input=9d1a00c07be41bab]*/
{
    PyErr_SetString(PyExc_RuntimeError,
                    "Task does not support set_result operation");
    return PyValue_NULL;
}

/*[clinic input]
_asyncio.Task.set_exception

    exception: object
    /
[clinic start generated code]*/

static PyValue
_asyncio_Task_set_exception_impl(TaskObj *self, PyValueBorrow exception)
/*[clinic end generated code: output=2c12b5042033f480 input=9a8f65c83dcf893a]*/
{
    PyErr_SetString(PyExc_RuntimeError,
                    "Task does not support set_exception operation");
    return PyValue_NULL;
}

/*[clinic input]
@critical_section
_asyncio.Task.get_coro
[clinic start generated code]*/

static PyValue
_asyncio_Task_get_coro_impl(TaskObj *self)
/*[clinic end generated code: output=c1cf2ddf47f3711b input=a47f81427e39fe0c]*/
{
    if (self->task_coro) {
        return PyValue_DUP(PyValue_FromObjectBorrow(self->task_coro));
    }

    return PyValue_None;
}

/*[clinic input]
_asyncio.Task.get_context
[clinic start generated code]*/

static PyValue
_asyncio_Task_get_context_impl(TaskObj *self)
/*[clinic end generated code: output=729e5a6da7eb73fa input=87c0b209b8fceeeb]*/
{
    if (self->task_context) {
        return PyValue_DUP(PyValue_FromObjectBorrow(self->task_context));
    }

    return PyValue_None;
}

/*[clinic input]
@critical_section
_asyncio.Task.get_name
[clinic start generated code]*/

static PyValue
_asyncio_Task_get_name_impl(TaskObj *self)
/*[clinic end generated code: output=3b1c7a502a54d11d input=92a8f30c85034249]*/
{
    if (self->task_name) {
        if (PyLong_CheckExact(self->task_name)) {
            PyObject *name = PyUnicode_FromFormat("Task-%S", self->task_name);
            if (name == NULL) {
                return PyValue_NULL;
            }
            Py_SETREF(self->task_name, name);
        }
        return PyValue_DUP(PyValue_FromObjectBorrow(self->task_name));
    }

    return PyValue_None;
}

/*[clinic input]
@critical_section
_asyncio.Task.set_name

    value: object
    /
[clinic start generated code]*/

static PyValue
_asyncio_Task_set_name_impl(TaskObj *self, PyValueBorrow value)
/*[clinic end generated code: output=434fc267490dd521 input=e8d400ad64bad799]*/
{
    PyObject *name;
    if (!(PyValue_IsObject(value) && PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(value)))) {
        name = _PyValue_Str(value);
        if (name == NULL) {
            return PyValue_NULL;
        }
    } else {
        name = Py_NewRef(PyValue_AsKnownObjectBorrow(value));
    }

    Py_XSETREF(self->task_name, name);
    return PyValue_None;
}

static void
TaskObj_finalize(PyObject *op)
{
    TaskObj *task = (TaskObj*)op;
    PyObject *context;
    PyObject *message = NULL;
    PyObject *func;

    if (task->task_state != STATE_PENDING || !task->task_log_destroy_pending) {
        goto done;
    }

    /* Save the current exception, if any. */
    PyObject *exc = PyErr_GetRaisedException();

    context = PyDict_New();
    if (context == NULL) {
        goto finally;
    }

    message = PyUnicode_FromString("Task was destroyed but it is pending!");
    if (message == NULL) {
        goto finally;
    }

    if (PyDict_SetValue(context, _PyValue_FromObjectKnown(&_Py_ID(message)), PyValue_FromObjectBorrow(message)) < 0 ||
        PyDict_SetValue(context, _PyValue_FromObjectKnown(&_Py_ID(task)), PyValue_FromObjectBorrow((PyObject*)task)) < 0)
    {
        goto finally;
    }

    if (task->task_source_tb != NULL) {
        if (PyDict_SetValue(context, _PyValue_FromObjectKnown(&_Py_ID(source_traceback)), PyValue_FromObjectBorrow(task->task_source_tb)) < 0)
        {
            goto finally;
        }
    }

    PyValue func_v2 = _PyValue_GetAttr(PyValue_FromObjectBorrow(task->task_loop),
                                        &_Py_ID(call_exception_handler));
    func = PyValue_IsNull(func_v2) ? NULL : _PyValue_AsObjectStealAt(func_v2, BOX_SITE_FIELD);
    if (func != NULL) {
        PyObject *res = PyObject_CallOneArg(func, context);
        if (res == NULL) {
            PyErr_FormatUnraisable("Exception ignored while calling asyncio "
                                   "function %R", func);
        }
        else {
            Py_DECREF(res);
        }
        Py_DECREF(func);
    }

finally:
    Py_XDECREF(context);
    Py_XDECREF(message);

    /* Restore the saved exception. */
    PyErr_SetRaisedException(exc);

done:
    FutureObj_finalize((PyObject*)task);
}

static void TaskObj_dealloc(PyObject *);  /* Needs Task_CheckExact */

static PyMethodDef TaskType_methods[] = {
    _ASYNCIO_FUTURE_RESULT_METHODDEF
    _ASYNCIO_FUTURE_EXCEPTION_METHODDEF
    _ASYNCIO_FUTURE_ADD_DONE_CALLBACK_METHODDEF
    _ASYNCIO_FUTURE_REMOVE_DONE_CALLBACK_METHODDEF
    _ASYNCIO_FUTURE_CANCELLED_METHODDEF
    _ASYNCIO_FUTURE_DONE_METHODDEF
    _ASYNCIO_TASK_SET_RESULT_METHODDEF
    _ASYNCIO_TASK_SET_EXCEPTION_METHODDEF
    _ASYNCIO_TASK_CANCEL_METHODDEF
    _ASYNCIO_TASK_CANCELLING_METHODDEF
    _ASYNCIO_TASK_UNCANCEL_METHODDEF
    _ASYNCIO_TASK_GET_STACK_METHODDEF
    _ASYNCIO_TASK_PRINT_STACK_METHODDEF
    _ASYNCIO_TASK__MAKE_CANCELLED_ERROR_METHODDEF
    _ASYNCIO_TASK_GET_NAME_METHODDEF
    _ASYNCIO_TASK_SET_NAME_METHODDEF
    _ASYNCIO_TASK_GET_CORO_METHODDEF
    _ASYNCIO_TASK_GET_CONTEXT_METHODDEF
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
    PyDoc_STR("Tasks are generic over the return type of their wrapped coroutines")},
    {NULL, NULL}        /* Sentinel */
};

static PyGetSetDef TaskType_getsetlist[] = {
    _ASYNCIO_TASK__LOG_DESTROY_PENDING_GETSETDEF
    _ASYNCIO_TASK__MUST_CANCEL_GETSETDEF
    _ASYNCIO_TASK__CORO_GETSETDEF
    _ASYNCIO_TASK__FUT_WAITER_GETSETDEF
    {NULL} /* Sentinel */
};

static PyType_Slot Task_slots[] = {
    {Py_tp_dealloc, TaskObj_dealloc},
    {Py_tp_repr, TaskObj_repr},
    {Py_tp_doc, (void *)_asyncio_Task___init____doc__},
    {Py_tp_traverse, TaskObj_traverse},
    {Py_tp_clear, TaskObj_clear},
    {Py_tp_iter, future_new_iter},
    {Py_tp_methods, TaskType_methods},
    {Py_tp_getset, TaskType_getsetlist},
    {Py_tp_init, _asyncio_Task___init__},
    {Py_tp_new, PyType_GenericNew},
    {Py_tp_finalize, TaskObj_finalize},

    // async slots
    {Py_am_await, future_new_iter},
    {0, NULL},
};

static PyType_Spec Task_spec = {
    .name = "_asyncio.Task",
    .basicsize = sizeof(TaskObj),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE | Py_TPFLAGS_MANAGED_DICT |
              Py_TPFLAGS_MANAGED_WEAKREF),
    .slots = Task_slots,
};

static void
TaskObj_dealloc(PyObject *self)
{
    if (PyObject_CallFinalizerFromDealloc(self) < 0) {
        return; // resurrected
    }
    // Untrack the object before unregistering the task, since the
    // latter can cause a stop-the-world pause, after which another
    // thread might call the GC and reach the object while it is
    // semi-deallocated but still tracked
    PyObject_GC_UnTrack(self);

    // unregister the task after finalization so that
    // if the task gets resurrected, it remains registered
    unregister_task((TaskObj *)self);

    PyTypeObject *tp = Py_TYPE(self);
    PyObject_ClearWeakRefs(self);

    (void)TaskObj_clear(self);
    tp->tp_free(self);
    Py_DECREF(tp);
}

static int
task_call_step_soon(asyncio_state *state, TaskObj *task, PyObject *arg)
{
    PyObject *cb = TaskStepMethWrapper_new(task, arg);
    if (cb == NULL) {
        return -1;
    }

    int ret = call_soon(state, task->task_loop, cb, NULL, task->task_context);
    Py_DECREF(cb);
    return ret;
}

static PyObject *
task_set_error_soon(asyncio_state *state, TaskObj *task, PyObject *et,
                    const char *format, ...)
{
    PyObject* msg;

    va_list vargs;
    va_start(vargs, format);
    msg = PyUnicode_FromFormatV(format, vargs);
    va_end(vargs);

    if (msg == NULL) {
        return NULL;
    }

    PyObject *e = PyObject_CallOneArg(et, msg);
    Py_DECREF(msg);
    if (e == NULL) {
        return NULL;
    }

    if (task_call_step_soon(state, task, e) == -1) {
        Py_DECREF(e);
        return NULL;
    }

    Py_DECREF(e);
    Py_RETURN_NONE;
}

static PyObject *
task_step_impl(asyncio_state *state, TaskObj *task, PyObject *exc)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(task);

    int clear_exc = 0;
    PyObject *coro;
    PyObject *o;

    if (task->task_state != STATE_PENDING) {
        PyErr_Format(state->asyncio_InvalidStateError,
                     "__step(): already done: %R %R",
                     task,
                     exc ? exc : Py_None);
        goto fail;
    }

    if (task->task_must_cancel) {
        assert(exc != Py_None);

        /* Replace exc with a CancelledError unless it already is one, or
        it is SystemExit/KeyboardInterrupt, which must propagate
        unchanged (gh-108549). */
        if (!exc ||
            (!PyErr_GivenExceptionMatches(exc, state->asyncio_CancelledError) &&
            !PyErr_GivenExceptionMatches(exc, PyExc_KeyboardInterrupt) &&
            !PyErr_GivenExceptionMatches(exc, PyExc_SystemExit))) {
            exc = create_cancelled_error(state, (FutureObj*)task);

            if (!exc) {
                goto fail;
            }
            clear_exc = 1;
        }

        task->task_must_cancel = 0;
    }

    Py_CLEAR(task->task_fut_waiter);

    coro = task->task_coro;
    if (coro == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "uninitialized Task object");
        if (clear_exc) {
            /* We created 'exc' during this call */
            Py_DECREF(exc);
        }
        return NULL;
    }

    _PyStatusValue sv;
    if (exc == NULL) {
        sv = _PyValue_Send(coro, PyValue_None);
    }
    else {
        PyObject *throw_res = PyObject_CallMethodOneArg(coro, &_Py_ID(throw), exc);
        if (clear_exc) {
            /* We created 'exc' during this call */
            Py_DECREF(exc);
        }
        if (throw_res != NULL) {
            sv = (_PyStatusValue){PYGEN_NEXT, PyValue_FromObjectSteal(throw_res)};
        }
        else {
            PyValue stop_val = _PyGen_FetchStopIterationValue();
            if (!PyValue_IsNull(stop_val)) {
                sv = (_PyStatusValue){PYGEN_RETURN, stop_val};
            }
            else {
                assert(PyErr_Occurred());
                sv = (_PyStatusValue){PYGEN_ERROR, PyValue_NULL};
            }
        }
    }

    if (sv.status == PYGEN_RETURN) {
        /* The underlying coroutine has resolved; keep inline values unboxed. */
        PyObject *tmp;
        if (task->task_must_cancel) {
            // Task is cancelled right before coro stops.
            task->task_must_cancel = 0;
            tmp = future_cancel(state, (FutureObj*)task,
                                task->task_cancel_msg);
        }
        else {
            tmp = future_set_result(state, (FutureObj*)task,
                                    PyValue_Borrow(sv.value));
        }

        PyValue_CLOSE(sv.value);

        if (tmp == NULL) {
            return NULL;
        }
        Py_DECREF(tmp);
        Py_RETURN_NONE;
    }

    if (sv.status == PYGEN_ERROR) {
        if (PyErr_ExceptionMatches(state->asyncio_CancelledError)) {
            /* CancelledError */

            PyObject *exc = PyErr_GetRaisedException();
            assert(exc);

            FutureObj *fut = (FutureObj*)task;
            /* transfer ownership */
            fut->fut_cancelled_exc = exc;

            return future_cancel(state, fut, NULL);
        }

        /* Some other exception; pop it and call Task.set_exception() */
        PyObject *exc = PyErr_GetRaisedException();
        assert(exc);

        o = future_set_exception(state, (FutureObj*)task, exc);
        if (!o) {
            /* An exception in Task.set_exception() */
            Py_DECREF(exc);
            goto fail;
        }
        assert(o == Py_None);
        Py_DECREF(o);

        if (PyErr_GivenExceptionMatches(exc, PyExc_KeyboardInterrupt) ||
            PyErr_GivenExceptionMatches(exc, PyExc_SystemExit))
        {
            /* We've got a KeyboardInterrupt or a SystemError; re-raise it */
            PyErr_SetRaisedException(exc);
            goto fail;
        }

        Py_DECREF(exc);

        Py_RETURN_NONE;
    }

    if (PyValue_IsNone(sv.value)) {
        /* Bare yield relinquishes control for one event loop iteration. */
        if (task_call_step_soon(state, task, NULL)) {
            goto fail;
        }
        Py_RETURN_NONE;
    }

    PyObject *result = PyValue_IsObject(sv.value)
        ? PyValue_AsKnownObjectSteal(sv.value)
        : _PyValue_AsObjectStealAt(sv.value, BOX_SITE_ITERATION);
    if (result == NULL) {
        goto fail;
    }
    PyObject *ret = task_step_handle_result_impl(state, task, result);
    return ret;

fail:
    return NULL;
}


static PyObject *
task_step_handle_result_impl(asyncio_state *state, TaskObj *task, PyObject *result)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(task);

    int res;
    PyObject *o;

    if (result == (PyObject*)task) {
        /* We have a task that wants to await on itself */
        goto self_await;
    }

    /* Check if `result` is FutureObj or TaskObj (and not a subclass) */
    if (Future_CheckExact(state, result) || Task_CheckExact(state, result)) {
        PyObject *wrapper;
        PyObject *tmp;
        FutureObj *fut = (FutureObj*)result;

        /* Check if `result` future is attached to a different loop */
        if (!_PyObject_IsSame(fut->fut_loop, task->task_loop)) {
            goto different_loop;
        }

        if (!fut->fut_blocking) {
            goto yield_insteadof_yf;
        }
        int res;
        Py_BEGIN_CRITICAL_SECTION(result);
        res = future_awaited_by_add(state, (FutureObj *)result, (PyObject *)task);
        Py_END_CRITICAL_SECTION();
        if (res) {
            goto fail;
        }

        fut->fut_blocking = 0;

        /* result.add_done_callback(task._wakeup) */
        wrapper = PyCFunction_New(&TaskWakeupDef, (PyObject *)task);
        if (wrapper == NULL) {
            goto fail;
        }
        Py_BEGIN_CRITICAL_SECTION(result);
        tmp = future_add_done_callback(state,
            (FutureObj*)result, wrapper, task->task_context);
        Py_END_CRITICAL_SECTION();
        Py_DECREF(wrapper);
        if (tmp == NULL) {
            goto fail;
        }
        Py_DECREF(tmp);

        /* task._fut_waiter = result */
        task->task_fut_waiter = result;  /* no incref is necessary */

        if (task->task_must_cancel) {
            PyObject *r;
            int is_true;

            // Beware: An evil `__getattribute__` could
            // prematurely delete task->task_cancel_msg before the
            // task is cancelled, thereby causing a UAF crash.
            //
            // See https://github.com/python/cpython/issues/126138
            PyObject *task_cancel_msg = Py_NewRef(task->task_cancel_msg);
            r = PyObject_CallMethodOneArg(result, &_Py_ID(cancel),
                                          task_cancel_msg);
            Py_DECREF(task_cancel_msg);

            if (r == NULL) {
                return NULL;
            }
            is_true = _PyValue_IsTrue(PyValue_FromObjectBorrow(r));
            Py_DECREF(r);
            if (is_true < 0) {
                return NULL;
            }
            else if (is_true) {
                task->task_must_cancel = 0;
            }
        }

        Py_RETURN_NONE;
    }

    /* Check if `result` is None */
    if (result == Py_None) {
        /* Bare yield relinquishes control for one event loop iteration. */
        if (task_call_step_soon(state, task, NULL)) {
            goto fail;
        }
        return result;
    }

    /* Check if `result` is a Future-compatible object */
    if (PyObject_GetOptionalAttr(result, &_Py_ID(_asyncio_future_blocking), &o) < 0) {
        goto fail;
    }
    if (o != NULL && o != Py_None) {
        /* `result` is a Future-compatible object */
        PyObject *wrapper;
        PyObject *tmp;

        int blocking = _PyValue_IsTrue(PyValue_FromObjectBorrow(o));
        Py_DECREF(o);
        if (blocking < 0) {
            goto fail;
        }

        /* Check if `result` future is attached to a different loop */
        PyObject *oloop = get_future_loop(state, result);
        if (oloop == NULL) {
            goto fail;
        }
        if (!_PyObject_IsSame(oloop, task->task_loop)) {
            Py_DECREF(oloop);
            goto different_loop;
        }
        Py_DECREF(oloop);

        if (!blocking) {
            goto yield_insteadof_yf;
        }

        if (TaskOrFuture_Check(state, result)) {
            int res;
            Py_BEGIN_CRITICAL_SECTION(result);
            res = future_awaited_by_add(state, (FutureObj *)result, (PyObject *)task);
            Py_END_CRITICAL_SECTION();
            if (res) {
                goto fail;
            }
        }

        /* result._asyncio_future_blocking = False */
        if (_PyValue_SetAttr(PyValue_FromObjectBorrow(result), &_Py_ID(_asyncio_future_blocking), _PyValue_FromObjectKnown(Py_False)) == -1) {
            goto fail;
        }

        wrapper = PyCFunction_New(&TaskWakeupDef, (PyObject *)task);
        if (wrapper == NULL) {
            goto fail;
        }

        /* result.add_done_callback(task._wakeup) */
        PyValue add_cb_v = _PyValue_GetAttr(
            PyValue_FromObjectBorrow(result), &_Py_ID(add_done_callback));
        PyObject *add_cb = PyValue_IsNull(add_cb_v) ? NULL : _PyValue_AsObjectStealAt(add_cb_v, BOX_SITE_FIELD);
        if (add_cb == NULL) {
            Py_DECREF(wrapper);
            goto fail;
        }
        PyObject *stack[2];
        stack[0] = wrapper;
        stack[1] = (PyObject *)task->task_context;
        EVAL_CALL_STAT_INC_IF_FUNCTION(EVAL_CALL_API, add_cb);
        tmp = PyObject_Vectorcall(add_cb, stack, 1, state->context_kwname);
        Py_DECREF(add_cb);
        Py_DECREF(wrapper);
        if (tmp == NULL) {
            goto fail;
        }
        Py_DECREF(tmp);

        /* task._fut_waiter = result */
        task->task_fut_waiter = result;  /* no incref is necessary */

        if (task->task_must_cancel) {
            PyObject *r;
            int is_true;

            // Beware: An evil `__getattribute__` could
            // prematurely delete task->task_cancel_msg before the
            // task is cancelled, thereby causing a UAF crash.
            //
            // See https://github.com/python/cpython/issues/126138
            PyObject *task_cancel_msg = Py_NewRef(task->task_cancel_msg);
            r = PyObject_CallMethodOneArg(result, &_Py_ID(cancel),
                                          task_cancel_msg);
            Py_DECREF(task_cancel_msg);

            if (r == NULL) {
                return NULL;
            }
            is_true = _PyValue_IsTrue(PyValue_FromObjectBorrow(r));
            Py_DECREF(r);
            if (is_true < 0) {
                return NULL;
            }
            else if (is_true) {
                task->task_must_cancel = 0;
            }
        }

        Py_RETURN_NONE;
    }

    Py_XDECREF(o);
    /* Check if `result` is a generator */
    res = PyObject_IsInstance(result, (PyObject*)&PyGen_Type);
    if (res < 0) {
        goto fail;
    }
    if (res) {
        /* `result` is a generator */
        o = task_set_error_soon(
            state, task, PyExc_RuntimeError,
            "yield was used instead of yield from for "
            "generator in task %R with %R", task, result);
        Py_DECREF(result);
        return o;
    }

    /* The `result` is none of the above */
    o = task_set_error_soon(
        state, task, PyExc_RuntimeError, "Task got bad yield: %R", result);
    Py_DECREF(result);
    return o;

self_await:
    o = task_set_error_soon(
        state, task, PyExc_RuntimeError,
        "Task cannot await on itself: %R", task);
    Py_DECREF(result);
    return o;

yield_insteadof_yf:
    o = task_set_error_soon(
        state, task, PyExc_RuntimeError,
        "yield was used instead of yield from "
        "in task %R with %R",
        task, result);
    Py_DECREF(result);
    return o;

different_loop:
    o = task_set_error_soon(
        state, task, PyExc_RuntimeError,
        "Task %R got Future %R attached to a different loop",
        task, result);
    Py_DECREF(result);
    return o;

fail:
    Py_XDECREF(result);
    return NULL;
}

static PyObject *
task_step(asyncio_state *state, TaskObj *task, PyObject *exc)
{
    PyObject *res;

    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();

    if (enter_task(ts, task->task_loop, (PyObject*)task) < 0) {
        return NULL;
    }

    res = task_step_impl(state, task, exc);

    if (res == NULL) {
        PyObject *exc = PyErr_GetRaisedException();
        leave_task(ts, task->task_loop, (PyObject*)task);
        _PyErr_ChainExceptions1(exc);
        return NULL;
    }
    else {
        if (leave_task(ts, task->task_loop, (PyObject*)task) < 0) {
            Py_DECREF(res);
            return NULL;
        }
        else {
            return res;
        }
    }
}

static int
task_eager_start(_PyThreadStateImpl *ts, asyncio_state *state, TaskObj *task)
{
    assert(task != NULL);
    PyObject *prevtask = swap_current_task(ts, task->task_loop, (PyObject *)task);
    if (prevtask == NULL) {
        return -1;
    }
    // register the task into the linked list of tasks
    // if the task completes eagerly (without suspending) then it will unregister itself
    // in future_schedule_callbacks when done, otherwise
    // it will continue as a regular (non-eager) asyncio task
    register_task(ts, task);

    assert(PyContext_CheckExact(task->task_context));
    if (_PyContext_Enter(&ts->base, task->task_context) == -1) {
        // gh-157301: a failed enter must not leave the task current and registered
        task->task_log_destroy_pending = 0;
        PyObject *curtask = swap_current_task(ts, task->task_loop, prevtask);
        Py_XDECREF(curtask);
        unregister_task(task);
        Py_DECREF(prevtask);
        return -1;
    }

    int retval = 0;

    PyObject *stepres;
    Py_BEGIN_CRITICAL_SECTION(task);
    stepres = task_step_impl(state, task, NULL);
    Py_END_CRITICAL_SECTION();
    if (stepres == NULL) {
        PyObject *exc = PyErr_GetRaisedException();
        _PyErr_ChainExceptions1(exc);
        retval = -1;
    } else {
        Py_DECREF(stepres);
    }

    PyObject *curtask = swap_current_task(ts, task->task_loop, prevtask);
    Py_DECREF(prevtask);
    if (curtask == NULL) {
        retval = -1;
    } else {
        assert(curtask == (PyObject *)task);
        Py_DECREF(curtask);
    }

    if (_PyContext_Exit(&ts->base, task->task_context) == -1) {
        retval = -1;
    }

    if (task->task_state != STATE_PENDING) {
        // This seems to really help performance on pyperformance benchmarks
        clear_task_coro(task);
    }

    return retval;
}

static PyObject *
task_wakeup_lock_held(TaskObj *task, PyObject *o)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(task);

    PyObject *result;
    assert(o);

    asyncio_state *state = get_asyncio_state_by_def((PyObject *)task);

    if (TaskOrFuture_Check(state, o)) {
        int res;
        Py_BEGIN_CRITICAL_SECTION(o);
        res = future_awaited_by_discard(state, (FutureObj *)o, (PyObject *)task);
        Py_END_CRITICAL_SECTION();
        if (res) {
            return NULL;
        }
    }

    if (Future_CheckExact(state, o) || Task_CheckExact(state, o)) {
        PyObject *fut_result = NULL;
        int res;
        Py_BEGIN_CRITICAL_SECTION(o);
        res = future_get_result(state, (FutureObj*)o, &fut_result);
        Py_END_CRITICAL_SECTION();
        switch(res) {
        case -1:
            assert(fut_result == NULL);
            break; /* exception raised */
        case 0:
            Py_DECREF(fut_result);
            return task_step(state, task, NULL);
        default:
            assert(res == 1);
            result = task_step(state, task, fut_result);
            Py_DECREF(fut_result);
            return result;
        }
    }
    else {
        PyObject *fut_result = PyObject_CallMethod(o, "result", NULL);
        if (fut_result != NULL) {
            Py_DECREF(fut_result);
            return task_step(state, task, NULL);
        }
        /* exception raised */
    }

    PyObject *exc = PyErr_GetRaisedException();
    assert(exc);

    result = task_step(state, task, exc);

    Py_DECREF(exc);

    return result;
}

static PyObject *
task_wakeup(PyObject *op, PyObject *arg)
{
    TaskObj *task = (TaskObj*)op;
    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(task);
    res = task_wakeup_lock_held(task, arg);
    Py_END_CRITICAL_SECTION();
    return res;
}


/*********************** Functions **************************/


/*[clinic input]
_asyncio._get_running_loop

Return the running event loop or None.

This is a low-level function intended to be used by event loops.
This function is thread-specific.

[clinic start generated code]*/

static PyValue
_asyncio__get_running_loop_impl(PyObject *module)
/*[clinic end generated code: output=85d6ef3e5fd288cf input=0a21627e25a4bd43]*/
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    PyObject *loop = Py_XNewRef(ts->asyncio_running_loop);
    if (loop == NULL) {
        /* There's no currently running event loop */
        return PyValue_None;
    }
    return _PyValue_FromObjectResult(loop);
}

/*[clinic input]
_asyncio._set_running_loop
    loop: 'O'
    /

Set the running event loop.

This is a low-level function intended to be used by event loops.
This function is thread-specific.
[clinic start generated code]*/

static PyValue
_asyncio__set_running_loop_impl(PyObject *module, PyValueBorrow loop)
/*[clinic end generated code: output=1e20e8b300bbf1bd input=4c9720233d606604]*/
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    PyObject *loop_obj = NULL;
    if (!PyValue_IsNone(loop)) {
        loop_obj = _PyValue_AsObjectAt(loop, BOX_SITE_FIELD);
        if (loop_obj == NULL) {
            return PyValue_NULL;
        }
    }
    Py_XSETREF(ts->asyncio_running_loop, loop_obj);
    return PyValue_None;
}

/*[clinic input]
_asyncio.get_event_loop

Return an asyncio event loop.

When called from a coroutine or a callback (e.g. scheduled with
call_soon or similar API), this function will always return the
running event loop.

If there is no running event loop set, the function will return
the loop set by `set_event_loop()`, or raise a RuntimeError if
no loop has been set.
[clinic start generated code]*/

static PyValue
_asyncio_get_event_loop_impl(PyObject *module)
/*[clinic end generated code: output=eaf041821fb107cf input=fa104f00dc7995dc]*/
{
    asyncio_state *state = get_asyncio_state(module);
    return _PyValue_FromObjectResult(get_event_loop(state));
}

/*[clinic input]
_asyncio.get_running_loop

Return the running event loop.  Raise a RuntimeError if there is none.

This function is thread-specific.
[clinic start generated code]*/

static PyValue
_asyncio_get_running_loop_impl(PyObject *module)
/*[clinic end generated code: output=113b44b53b75bbf7 input=2a3bf02ba39f173d]*/
{
    PyObject *loop;
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    loop = Py_XNewRef(ts->asyncio_running_loop);
    if (loop == NULL) {
        /* There's no currently running event loop */
        PyErr_SetString(
            PyExc_RuntimeError, "no running event loop");
        return PyValue_NULL;
    }
    return _PyValue_FromObjectResult(loop);
}

/*[clinic input]
_asyncio._register_task

    task: object

Register a new task in asyncio as executed by loop.

Returns None.
[clinic start generated code]*/

static PyValue
_asyncio__register_task_impl(PyObject *module, PyValueBorrow task)
/*[clinic end generated code: output=2347f9fc4ba801c3 input=21075aaea14dfbad]*/
{
    asyncio_state *state = get_asyncio_state(module);
    PyObject *task_obj = PyValue_IsObject(task)
                         ? PyValue_AsKnownObjectBorrow(task) : NULL;
    if (task_obj != NULL && Task_Check(state, task_obj)) {
        // task is an asyncio.Task instance or subclass, use efficient
        // linked-list implementation.
        _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
        register_task(ts, (TaskObj *)task_obj);
        return PyValue_None;
    }
    // As task does not inherit from asyncio.Task, fallback to less efficient
    // weakset implementation.
    PyObject *task_box = _PyValue_AsObjectAt(task, BOX_SITE_PARSER);
    if (task_box == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = PyObject_CallMethodOneArg(state->non_asyncio_tasks,
                                              &_Py_ID(add), task_box);
    Py_DECREF(task_box);
    if (res == NULL) {
        return PyValue_NULL;
    }
    Py_DECREF(res);
    return PyValue_None;
}

/*[clinic input]
_asyncio._register_eager_task

    task: object

Register a new task in asyncio as executed by loop.

Returns None.
[clinic start generated code]*/

static PyValue
_asyncio__register_eager_task_impl(PyObject *module, PyValueBorrow task)
/*[clinic end generated code: output=12d6fe280ce47745 input=237f684683398c51]*/
{
    asyncio_state *state = get_asyncio_state(module);
    PyObject *task_obj = PyValue_IsObject(task)
                         ? PyValue_AsKnownObjectBorrow(task) : NULL;

    if (task_obj != NULL && Task_Check(state, task_obj)) {
        // task is an asyncio.Task instance or subclass, use efficient
        // linked-list implementation.
        _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
        register_task(ts, (TaskObj *)task_obj);
        return PyValue_None;
    }

    PyObject *task_box = _PyValue_AsObjectAt(task, BOX_SITE_PARSER);
    if (task_box == NULL) {
        return PyValue_NULL;
    }
    int add_res = PySet_AddValue(state->non_asyncio_eager_tasks, PyValue_FromObjectBorrow(task_box));
    Py_DECREF(task_box);
    if (add_res < 0) {
        return PyValue_NULL;
    }

    return PyValue_None;
}


/*[clinic input]
_asyncio._unregister_task

    task: object

Unregister a task.

Returns None.
[clinic start generated code]*/

static PyValue
_asyncio__unregister_task_impl(PyObject *module, PyValueBorrow task)
/*[clinic end generated code: output=bb28497429c49c36 input=28fb98c3975f7bdc]*/
{
    asyncio_state *state = get_asyncio_state(module);
    PyObject *task_obj = PyValue_IsObject(task)
                         ? PyValue_AsKnownObjectBorrow(task) : NULL;
    if (task_obj != NULL && Task_Check(state, task_obj)) {
        unregister_task((TaskObj *)task_obj);
        return PyValue_None;
    }
    PyObject *task_box = _PyValue_AsObjectAt(task, BOX_SITE_PARSER);
    if (task_box == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = PyObject_CallMethodOneArg(state->non_asyncio_tasks,
                                              &_Py_ID(discard), task_box);
    Py_DECREF(task_box);
    if (res == NULL) {
        return PyValue_NULL;
    }
    Py_DECREF(res);
    return PyValue_None;
}

/*[clinic input]
_asyncio._unregister_eager_task

    task: object

Unregister a task.

Returns None.
[clinic start generated code]*/

static PyValue
_asyncio__unregister_eager_task_impl(PyObject *module, PyValueBorrow task)
/*[clinic end generated code: output=3f4af61db25dff6c input=9d07401ef14ee048]*/
{
    asyncio_state *state = get_asyncio_state(module);
    PyObject *task_obj = PyValue_IsObject(task)
                         ? PyValue_AsKnownObjectBorrow(task) : NULL;
    if (task_obj != NULL && Task_Check(state, task_obj)) {
        // task is an asyncio.Task instance or subclass, use efficient
        // linked-list implementation.
        unregister_task((TaskObj *)task_obj);
        return PyValue_None;
    }

    PyObject *task_box = _PyValue_AsObjectAt(task, BOX_SITE_PARSER);
    if (task_box == NULL) {
        return PyValue_NULL;
    }
    int discard_res = PySet_DiscardValue(state->non_asyncio_eager_tasks, PyValue_FromObjectBorrow(task_box));
    Py_DECREF(task_box);
    if (discard_res < 0) {
        return PyValue_NULL;
    }

    return PyValue_None;
}


/*[clinic input]
_asyncio._enter_task

    loop: object
    task: object

Enter into task execution or resume suspended task.

Task belongs to loop.

Returns None.
[clinic start generated code]*/

static PyValue
_asyncio__enter_task_impl(PyObject *module, PyValueBorrow loop,
                          PyValueBorrow task)
/*[clinic end generated code: output=e5f6da28e7471b4c input=de1b06dca70d8737]*/
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    PyObject *loop_obj = _PyValue_AsObjectAt(loop, BOX_SITE_PARSER);
    if (loop_obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *task_obj = _PyValue_AsObjectAt(task, BOX_SITE_PARSER);
    if (task_obj == NULL) {
        Py_DECREF(loop_obj);
        return PyValue_NULL;
    }
    int err = enter_task(ts, loop_obj, task_obj);
    Py_DECREF(task_obj);
    Py_DECREF(loop_obj);
    if (err < 0) {
        return PyValue_NULL;
    }
    return PyValue_None;
}


/*[clinic input]
_asyncio._leave_task

    loop: object
    task: object

Leave task execution or suspend a task.

Task belongs to loop.

Returns None.
[clinic start generated code]*/

static PyValue
_asyncio__leave_task_impl(PyObject *module, PyValueBorrow loop,
                          PyValueBorrow task)
/*[clinic end generated code: output=03f4da6f0df01f12 input=51296a46313d1ad8]*/
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    PyObject *loop_obj = _PyValue_AsObjectAt(loop, BOX_SITE_PARSER);
    if (loop_obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *task_obj = _PyValue_AsObjectAt(task, BOX_SITE_PARSER);
    if (task_obj == NULL) {
        Py_DECREF(loop_obj);
        return PyValue_NULL;
    }
    int err = leave_task(ts, loop_obj, task_obj);
    Py_DECREF(task_obj);
    Py_DECREF(loop_obj);
    if (err < 0) {
        return PyValue_NULL;
    }
    return PyValue_None;
}


/*[clinic input]
@permit_long_summary
_asyncio._swap_current_task

    loop: object
    task: object

Temporarily swap in the supplied task and return the original one (or None).

This is intended for use during eager coroutine execution.

[clinic start generated code]*/

static PyValue
_asyncio__swap_current_task_impl(PyObject *module, PyValueBorrow loop,
                                 PyValueBorrow task)
/*[clinic end generated code: output=d5c7dba6b6209f75 input=ec14ed25855e3068]*/
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    PyObject *loop_obj = _PyValue_AsObjectAt(loop, BOX_SITE_PARSER);
    if (loop_obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *task_obj = _PyValue_AsObjectAt(task, BOX_SITE_PARSER);
    if (task_obj == NULL) {
        Py_DECREF(loop_obj);
        return PyValue_NULL;
    }
    PyObject *prev = swap_current_task(ts, loop_obj, task_obj);
    Py_DECREF(task_obj);
    Py_DECREF(loop_obj);
    return _PyValue_FromObjectResult(prev);
}


/*[clinic input]
_asyncio.current_task

    loop: object = None

Return a currently executed task.

[clinic start generated code]*/

static PyValue
_asyncio_current_task_impl(PyObject *module, PyValueBorrow loop)
/*[clinic end generated code: output=494455281d8af775 input=58910f61a5627112]*/
{
    PyObject *loop_obj;
    if (PyValue_IsNone(loop)) {
        PyValue running = _asyncio_get_running_loop_impl(module);
        if (PyValue_IsNull(running)) {
            return PyValue_NULL;
        }
        loop_obj = _PyValue_AsObjectStealAt(running, BOX_SITE_FIELD);
    } else {
        loop_obj = _PyValue_AsObjectAt(loop, BOX_SITE_PARSER);
    }
    if (loop_obj == NULL) {
        return PyValue_NULL;
    }

    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    // Fast path for the current running loop of current thread
    // no locking or stop the world pause is required
    if (_PyObject_IsSame(ts->asyncio_running_loop, loop_obj)) {
        if (ts->asyncio_running_task != NULL) {
            Py_DECREF(loop_obj);
            return PyValue_DUP(PyValue_FromObjectBorrow(ts->asyncio_running_task));
        }
        Py_DECREF(loop_obj);
        return PyValue_None;
    }

    PyObject *ret = Py_None;
    // Stop the world and traverse the per-thread current tasks
    // and return the task if the loop matches
    PyInterpreterState *interp = ts->base.interp;
    _PyEval_StopTheWorld(interp);
    _Py_FOR_EACH_TSTATE_BEGIN(interp, p) {
        ts = (_PyThreadStateImpl *)p;
        if (_PyObject_IsSame(ts->asyncio_running_loop, loop_obj)) {
            if (ts->asyncio_running_task != NULL) {
                ret = Py_NewRef(ts->asyncio_running_task);
            }
            goto exit;
        }
    }
exit:
    _Py_FOR_EACH_TSTATE_END(interp);
    _PyEval_StartTheWorld(interp);
    Py_DECREF(loop_obj);
    return _PyValue_FromObjectResult(ret);
}


static inline int
add_one_task(asyncio_state *state, PyObject *tasks, PyObject *task, PyObject *loop)
{
    assert(PySet_CheckExact(tasks));
    if (Task_CheckExact(state, task)) {
        int pending = 0;
        Py_BEGIN_CRITICAL_SECTION(task);
        pending = ((TaskObj *)task)->task_state == STATE_PENDING && _PyObject_IsSame(((TaskObj *)task)->task_loop, loop);
        Py_END_CRITICAL_SECTION();
        if (pending) {
            if (PySet_AddValue(tasks, PyValue_FromObjectBorrow(task)) < 0) {
                return -1;
            }
        }
        return 0;
    }

    PyObject *done = PyObject_CallMethodNoArgs(task, &_Py_ID(done));
    if (done == NULL) {
        return -1;
    }
    if (Py_IsTrue(done)) {
        return 0;
    }
    Py_DECREF(done);
    PyObject *task_loop = get_future_loop(state, task);
    if (task_loop == NULL) {
        return -1;
    }
    if (_PyObject_IsSame(task_loop, loop)) {
        if (PySet_AddValue(tasks, PyValue_FromObjectBorrow(task)) < 0) {
            Py_DECREF(task_loop);
            return -1;
        }
    }
    Py_DECREF(task_loop);
    return 0;
}

static inline int
add_tasks_llist(struct llist_node *head, PyListObject *tasks)
{
    struct llist_node *node;
    llist_for_each_safe(node, head) {
        TaskObj *task = llist_data(node, TaskObj, task_node);
        assert(task->task_state == STATE_PENDING);
        // The linked list holds borrowed references to task
        // as such it is possible that the task is concurrently
        // deallocated while added to this list.
        // To protect against concurrent deallocations,
        // we first try to incref the task which would fail
        // if it is concurrently getting deallocated in another thread,
        // otherwise it gets added to the list.
        if (_Py_TryIncref((PyObject *)task)) {
            if (_PyList_AppendTakeValue(tasks, PyValue_PrepareOwned((PyObject *)task)) < 0) {
                // do not call any escaping calls here while the world is stopped.
                return -1;
            }
        }
    }
    return 0;
}

static inline int
add_tasks_interp(PyInterpreterState *interp, PyListObject *tasks)
{
#ifdef Py_GIL_DISABLED
    assert(interp->stoptheworld.world_stopped);
#endif
    // Start traversing from interpreter's linked list
    struct llist_node *head = &interp->asyncio_tasks_head;

    if (add_tasks_llist(head, tasks) < 0) {
        return -1;
    }

    int ret = 0;
    // traverse the task lists of thread states
    _Py_FOR_EACH_TSTATE_BEGIN(interp, p) {
        _PyThreadStateImpl *ts = (_PyThreadStateImpl *)p;
        head = &ts->asyncio_tasks_head;
        if (add_tasks_llist(head, tasks) < 0) {
            ret = -1;
            goto exit;
        }
    }
exit:
    _Py_FOR_EACH_TSTATE_END(interp);
    return ret;
}

/*********************** Module **************************/

/*[clinic input]
_asyncio.all_tasks

    loop: object = None

Return a set of all tasks for the loop.

[clinic start generated code]*/

static PyValue
_asyncio_all_tasks_impl(PyObject *module, PyValueBorrow loop)
/*[clinic end generated code: output=c71cbd1bcad526ad input=43a1b423c2d95bfa]*/
{
    asyncio_state *state = get_asyncio_state(module);
    PyObject *loop_obj;
    if (PyValue_IsNone(loop)) {
        PyValue running = _asyncio_get_running_loop_impl(module);
        if (PyValue_IsNull(running)) {
            return PyValue_NULL;
        }
        loop_obj = _PyValue_AsObjectStealAt(running, BOX_SITE_FIELD);
    } else {
        loop_obj = _PyValue_AsObjectAt(loop, BOX_SITE_PARSER);
    }
    if (loop_obj == NULL) {
        return PyValue_NULL;
    }
    // First add eager tasks to the list so that we don't miss
    // any tasks which graduates from eager to non-eager
    // We first add all the tasks to `tasks` list and then filter
    // out the tasks which are done and return it as a set.
    PyObject *tasks = PyList_New(0);
    if (tasks == NULL) {
        Py_DECREF(loop_obj);
        return PyValue_NULL;
    }
    if (PyList_Extend(tasks, state->non_asyncio_eager_tasks) < 0) {
        Py_DECREF(tasks);
        Py_DECREF(loop_obj);
        return PyValue_NULL;
    }
    if (PyList_Extend(tasks, state->non_asyncio_tasks) < 0) {
        Py_DECREF(tasks);
        Py_DECREF(loop_obj);
        return PyValue_NULL;
    }

    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    if (_PyObject_IsSame(ts->asyncio_running_loop, loop_obj)) {
        // Fast path for the current running loop of current thread
        // no locking or stop the world pause is required
        struct llist_node *head = &ts->asyncio_tasks_head;
        if (add_tasks_llist(head, (PyListObject *)tasks) < 0) {
            Py_DECREF(tasks);
            Py_DECREF(loop_obj);
            return PyValue_NULL;
        }
    }
    else {
        // Slow path for loop running in different thread
        PyInterpreterState *interp = ts->base.interp;
        // Stop the world and traverse the per-thread linked list
        // of asyncio tasks for every thread, as well as the
        // interpreter's linked list, and add them to `tasks`.
        // The interpreter linked list is used for any lingering tasks
        // whose thread state has been deallocated while the task was
        // still alive. This can happen if a task is referenced by
        // a different thread, in which case the task is moved to
        // the interpreter's linked list from the thread's linked
        // list before deallocation. See PyThreadState_Clear.
        //
        // The stop-the-world pause is required so that no thread
        // modifies its linked list while being iterated here
        // in parallel. This design allows for lock-free
        // register_task/unregister_task for loops running in parallel
        // in different threads (the general case).
        _PyEval_StopTheWorld(interp);
        int ret = add_tasks_interp(interp, (PyListObject *)tasks);
        _PyEval_StartTheWorld(interp);
        if (ret < 0) {
            // call any escaping calls after starting the world to avoid any deadlocks.
            Py_DECREF(tasks);
            Py_DECREF(loop_obj);
            return PyValue_NULL;
        }
    }

    // All the tasks are now in the list, now filter the tasks which are done
    PyObject *res = PySet_New(NULL);
    if (res == NULL) {
        Py_DECREF(tasks);
        Py_DECREF(loop_obj);
        return PyValue_NULL;
    }

    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(tasks); i++) {
        PyValue task_v = PyList_GetValue(tasks, i);
        PyObject *task = PyValue_IsNull(task_v) ? NULL : _PyValue_AsObjectStealAt(task_v, BOX_SITE_FIELD);
        if (task == NULL) {
            Py_DECREF(res);
            Py_DECREF(tasks);
            Py_DECREF(loop_obj);
            return PyValue_NULL;
        }
        int err = add_one_task(state, res, task, loop_obj);
        Py_DECREF(task);
        if (err < 0) {
            Py_DECREF(res);
            Py_DECREF(tasks);
            Py_DECREF(loop_obj);
            return PyValue_NULL;
        }
    }

    Py_DECREF(tasks);
    Py_DECREF(loop_obj);
    return _PyValue_FromObjectResult(res);
}

/*[clinic input]
_asyncio.future_add_to_awaited_by

    fut: object
    waiter: object
    /

Record that `fut` is awaited on by `waiter`.

[clinic start generated code]*/

static PyValue
_asyncio_future_add_to_awaited_by_impl(PyObject *module, PyValueBorrow fut,
                                       PyValueBorrow waiter)
/*[clinic end generated code: output=184a2950cbfedcac input=06e6eaac51f532b9]*/
{
    asyncio_state *state = get_asyncio_state(module);
    PyObject *fut_obj = PyValue_IsObject(fut)
                        ? PyValue_AsKnownObjectBorrow(fut) : NULL;
    PyObject *waiter_obj = PyValue_IsObject(waiter)
                           ? PyValue_AsKnownObjectBorrow(waiter) : NULL;
    if (fut_obj != NULL && waiter_obj != NULL
        && TaskOrFuture_Check(state, fut_obj)
        && TaskOrFuture_Check(state, waiter_obj))
    {
        int res;
        Py_BEGIN_CRITICAL_SECTION(fut_obj);
        res = future_awaited_by_add(state, (FutureObj *)fut_obj, waiter_obj);
        Py_END_CRITICAL_SECTION();
        if (res) {
            return PyValue_NULL;
        }
    }
    return PyValue_None;
}

/*[clinic input]
_asyncio.future_discard_from_awaited_by

    fut: object
    waiter: object
    /

[clinic start generated code]*/

static PyValue
_asyncio_future_discard_from_awaited_by_impl(PyObject *module,
                                             PyValueBorrow fut,
                                             PyValueBorrow waiter)
/*[clinic end generated code: output=f1e056e667a28f90 input=3833f7639e88e483]*/
{
    asyncio_state *state = get_asyncio_state(module);
    PyObject *fut_obj = PyValue_IsObject(fut)
                        ? PyValue_AsKnownObjectBorrow(fut) : NULL;
    PyObject *waiter_obj = PyValue_IsObject(waiter)
                           ? PyValue_AsKnownObjectBorrow(waiter) : NULL;
    if (fut_obj != NULL && waiter_obj != NULL
        && TaskOrFuture_Check(state, fut_obj)
        && TaskOrFuture_Check(state, waiter_obj))
    {
        int res;
        Py_BEGIN_CRITICAL_SECTION(fut_obj);
        res = future_awaited_by_discard(state, (FutureObj *)fut_obj,
                                        waiter_obj);
        Py_END_CRITICAL_SECTION();
        if (res) {
            return PyValue_NULL;
        }
    }
    return PyValue_None;
}

static int
module_traverse(PyObject *mod, visitproc visit, void *arg)
{
    asyncio_state *state = get_asyncio_state(mod);

    Py_VISIT(state->FutureIterType);
    Py_VISIT(state->TaskStepMethWrapper_Type);
    Py_VISIT(state->FutureType);
    Py_VISIT(state->TaskType);

    Py_VISIT(state->asyncio_mod);
    Py_VISIT(state->traceback_extract_stack);
    Py_VISIT(state->asyncio_future_repr_func);
    Py_VISIT(state->asyncio_get_event_loop);
    Py_VISIT(state->asyncio_iscoroutine_func);
    Py_VISIT(state->asyncio_task_get_stack_func);
    Py_VISIT(state->asyncio_task_print_stack_func);
    Py_VISIT(state->asyncio_task_repr_func);
    Py_VISIT(state->asyncio_InvalidStateError);
    Py_VISIT(state->asyncio_CancelledError);

    Py_VISIT(state->non_asyncio_tasks);
    Py_VISIT(state->non_asyncio_eager_tasks);
    Py_VISIT(state->iscoroutine_typecache);

    Py_VISIT(state->context_kwname);
    Py_VISIT(state->str_debug);
    Py_VISIT(state->str_thread_id);
    Py_VISIT(state->base_event_loop_get_debug);
    Py_VISIT(state->base_event_loop_is_running);
    Py_VISIT(state->c_eager_task_factory);
    Py_VISIT(state->std_eager_task_factory);

    return 0;
}

static int
module_clear(PyObject *mod)
{
    asyncio_state *state = get_asyncio_state(mod);

    Py_CLEAR(state->FutureIterType);
    Py_CLEAR(state->TaskStepMethWrapper_Type);
    Py_CLEAR(state->FutureType);
    Py_CLEAR(state->TaskType);

    Py_CLEAR(state->asyncio_mod);
    Py_CLEAR(state->traceback_extract_stack);
    Py_CLEAR(state->asyncio_future_repr_func);
    Py_CLEAR(state->asyncio_get_event_loop);
    Py_CLEAR(state->asyncio_iscoroutine_func);
    Py_CLEAR(state->asyncio_task_get_stack_func);
    Py_CLEAR(state->asyncio_task_print_stack_func);
    Py_CLEAR(state->asyncio_task_repr_func);
    Py_CLEAR(state->asyncio_InvalidStateError);
    Py_CLEAR(state->asyncio_CancelledError);

    Py_CLEAR(state->non_asyncio_tasks);
    Py_CLEAR(state->non_asyncio_eager_tasks);
    Py_CLEAR(state->iscoroutine_typecache);

    Py_CLEAR(state->context_kwname);
    Py_CLEAR(state->str_debug);
    Py_CLEAR(state->str_thread_id);
    Py_CLEAR(state->base_event_loop_get_debug);
    Py_CLEAR(state->base_event_loop_is_running);
    Py_CLEAR(state->c_eager_task_factory);
    Py_CLEAR(state->std_eager_task_factory);
    state->base_event_loop_get_debug_version = 0;
    state->base_event_loop_is_running_version = 0;
    state->base_event_loop_registered = 0;
    state->std_eager_task_factory_version = 0;
    state->eager_task_factory_registered = 0;
    state->std_loop_version = 0;
    state->std_loop_keys = NULL;
    state->std_loop_keys_nentries = 0;
    state->std_loop_debug_ix = -1;
    state->std_loop_thread_id_ix = -1;
    // Clear the ref to running loop so that finalizers can run early.
    // If there are other running loops in different threads,
    // those get cleared in PyThreadState_Clear.
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    Py_CLEAR(ts->asyncio_running_loop);
    Py_CLEAR(ts->asyncio_running_task);

    return 0;
}

static void
module_free(void *mod)
{
    (void)module_clear((PyObject *)mod);
}

static int
module_init(asyncio_state *state)
{
    PyObject *module = NULL;

    /* Initialize interned names and fast-path cache fields BEFORE importing
       asyncio, because asyncio.base_events and asyncio.tasks re-entrantly
       call _register_base_event_loop() and _register_eager_task_factory()
       during PyImport_ImportModule("asyncio"). */
    state->str_debug = PyUnicode_InternFromString("_debug");
    if (state->str_debug == NULL) {
        goto fail;
    }
    state->str_thread_id = PyUnicode_InternFromString("_thread_id");
    if (state->str_thread_id == NULL) {
        goto fail;
    }
    state->base_event_loop_get_debug_version = 0;
    state->base_event_loop_is_running_version = 0;
    state->base_event_loop_registered = 0;
    state->std_eager_task_factory_version = 0;
    state->eager_task_factory_registered = 0;
    state->std_loop_version = 0;
    state->std_loop_keys = NULL;
    state->std_loop_keys_nentries = 0;
    state->std_loop_debug_ix = -1;
    state->std_loop_thread_id_ix = -1;

    state->asyncio_mod = PyImport_ImportModule("asyncio");
    if (state->asyncio_mod == NULL) {
        goto fail;
    }

    state->iscoroutine_typecache = PySet_New(NULL);
    if (state->iscoroutine_typecache == NULL) {
        goto fail;
    }

    state->context_kwname = Py_BuildValue("(s)", "context");
    if (state->context_kwname == NULL) {
        goto fail;
    }

#define WITH_MOD(NAME) \
    Py_CLEAR(module); \
    module = PyImport_ImportModule(NAME); \
    if (module == NULL) { \
        goto fail; \
    }

#define GET_MOD_ATTR(VAR, NAME) \
    VAR = PyObject_GetAttrString(module, NAME); \
    if (VAR == NULL) { \
        goto fail; \
    }

    WITH_MOD("asyncio.events")
    GET_MOD_ATTR(state->asyncio_get_event_loop, "_get_event_loop")

    WITH_MOD("asyncio.base_futures")
    GET_MOD_ATTR(state->asyncio_future_repr_func, "_future_repr")

    WITH_MOD("asyncio.exceptions")
    GET_MOD_ATTR(state->asyncio_InvalidStateError, "InvalidStateError")
    GET_MOD_ATTR(state->asyncio_CancelledError, "CancelledError")

    WITH_MOD("asyncio.base_tasks")
    GET_MOD_ATTR(state->asyncio_task_repr_func, "_task_repr")
    GET_MOD_ATTR(state->asyncio_task_get_stack_func, "_task_get_stack")
    GET_MOD_ATTR(state->asyncio_task_print_stack_func, "_task_print_stack")

    WITH_MOD("asyncio.coroutines")
    GET_MOD_ATTR(state->asyncio_iscoroutine_func, "iscoroutine")

    WITH_MOD("traceback")
    GET_MOD_ATTR(state->traceback_extract_stack, "extract_stack")

    PyObject *weak_set;
    WITH_MOD("weakref")
    GET_MOD_ATTR(weak_set, "WeakSet");
    state->non_asyncio_tasks = PyObject_CallNoArgs(weak_set);
    Py_CLEAR(weak_set);
    if (state->non_asyncio_tasks == NULL) {
        goto fail;
    }

    state->non_asyncio_eager_tasks = PySet_New(NULL);
    if (state->non_asyncio_eager_tasks == NULL) {
        goto fail;
    }

    state->debug_offsets = &_Py_AsyncioDebug;

    Py_DECREF(module);
    return 0;

fail:
    Py_CLEAR(module);
    return -1;

#undef WITH_MOD
#undef GET_MOD_ATTR
}

PyDoc_STRVAR(_asyncio__eager_task_factory__doc__,
"_eager_task_factory($module, /, loop, coro, *, name=None, context=None, eager_start=True)\n"
"--\n"
"\n"
"Create and eagerly start a Task for coro on loop.");

static PyValue
asyncio_eager_task_factory(PyValueBorrow module_v, const PyValue *args,
                           Py_ssize_t nargs, PyObject *kwnames)
{
    PyObject *module = PyValue_AsKnownObjectBorrow(module_v);
    asyncio_state *state = get_asyncio_state(module);
    PyThreadState *tstate = _PyThreadState_GET();
    if (_Py_EnterRecursiveCallTstate(tstate, " while calling a Python object")) {
        return PyValue_NULL;
    }

    PyValueBorrow loop = PyValue_Borrow(PyValue_None);
    PyValueBorrow coro = PyValue_Borrow(PyValue_None);
    PyValueBorrow name = PyValue_Borrow(PyValue_None);
    PyValueBorrow context = PyValue_Borrow(PyValue_None);
    int eager_start = 1;

    int parsed = 0;
    int has_eager_start = 0;
    PyValueBorrow eager_start_v = PyValue_Borrow(PyValue_True);
    if (nargs == 2) {
        loop = PyValue_Borrow(args[0]);
        coro = PyValue_Borrow(args[1]);
        if (kwnames == NULL) {
            parsed = 1;
        }
        else {
            Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwnames);
            const PyValue *kw_items = _PyTuple_ITEMS(kwnames);
            unsigned int seen = 0;
            parsed = 1;
            for (Py_ssize_t i = 0; i < nkwargs; i++) {
                PyValueBorrow k = PyValue_Borrow(kw_items[i]);
                if (!PyValue_IsObject(k)) {
                    parsed = 0;
                    break;
                }
                PyObject *kw = PyValue_AsKnownObjectBorrow(k);
                if (kw == &_Py_ID(name) && !(seen & 1u)) {
                    seen |= 1u;
                    name = PyValue_Borrow(args[2 + i]);
                }
                else if (kw == &_Py_ID(context) && !(seen & 2u)) {
                    seen |= 2u;
                    context = PyValue_Borrow(args[2 + i]);
                }
                else if (kw == &_Py_ID(eager_start) && !(seen & 4u)) {
                    seen |= 4u;
                    has_eager_start = 1;
                    eager_start_v = PyValue_Borrow(args[2 + i]);
                }
                else {
                    parsed = 0;
                    break;
                }
            }
        }
    }

    if (parsed) {
        if (has_eager_start) {
            eager_start = _PyValue_IsTrue(eager_start_v);
            if (eager_start < 0) {
                _Py_LeaveRecursiveCallTstate(tstate);
                return PyValue_NULL;
            }
        }
    }
    else {
        static const char * const _keywords[] = {
            "loop", "coro", "name", "context", "eager_start", NULL
        };
        static _PyArg_Parser _parser = {
            .keywords = _keywords,
            .fname = "_eager_task_factory",
        };
        Py_ssize_t _idx[5];
        if (!_PyArg_UnpackKeywordsValue(args, nargs, kwnames, &_parser,
                /*minpos*/ 2, /*maxpos*/ 2, /*minkw*/ 0, /*varpos*/ 0, _idx, 5))
        {
            _Py_LeaveRecursiveCallTstate(tstate);
            return PyValue_NULL;
        }
        loop = PyValue_Borrow(args[_idx[0]]);
        coro = PyValue_Borrow(args[_idx[1]]);
        name = _idx[2] >= 0 ? PyValue_Borrow(args[_idx[2]]) : PyValue_Borrow(PyValue_None);
        context = _idx[3] >= 0 ? PyValue_Borrow(args[_idx[3]]) : PyValue_Borrow(PyValue_None);
        eager_start = 1;
        if (_idx[4] >= 0) {
            eager_start = _PyValue_IsTrue(PyValue_Borrow(args[_idx[4]]));
            if (eager_start < 0) {
                _Py_LeaveRecursiveCallTstate(tstate);
                return PyValue_NULL;
            }
        }
    }

    PyValue res = task_create_fast(state, coro, loop, name, context, eager_start);
    _Py_LeaveRecursiveCallTstate(tstate);
    return res;
}

#ifndef Py_GIL_DISABLED
static inline int
std_eager_factory_kwdefaults_and_closure_valid(asyncio_state *state,
                                               PyFunctionObject *fn)
{
    /* Verify __kwdefaults__ maps only 'eager_start' -> True (guards against
       in-place dict mutation). */
    PyObject *kwdefs = fn->func_kwdefaults;
    if (kwdefs == NULL || !PyDict_CheckExact(kwdefs)) {
        return 0;
    }
    PyDictObject *kd = (PyDictObject *)kwdefs;
    if (kd->ma_used != 1 || !DK_IS_UNICODE(kd->ma_keys) ||
        kd->ma_keys->dk_nentries != 1)
    {
        return 0;
    }
    PyDictUnicodeEntry *ke = &DK_UNICODE_ENTRIES(kd->ma_keys)[0];
    if (ke->me_key != &_Py_ID(eager_start) || !PyValue_IsTrue(ke->me_value)) {
        return 0;
    }
    /* Verify closure cell still holds _asyncio._eager_task_factory (guards
       against in-place cell_contents mutation). */
    PyObject *closure = fn->func_closure;
    if (closure == NULL || !PyTuple_CheckExact(closure) ||
        PyTuple_GET_SIZE(closure) != 1)
    {
        return 0;
    }
    PyValueBorrow cell_v = PyValue_Borrow(_PyTuple_ITEMS(closure)[0]);
    if (!PyValue_IsObject(cell_v)) {
        return 0;
    }
    PyObject *cell = PyValue_AsKnownObjectBorrow(cell_v);
    if (!PyCell_Check(cell) || state->c_eager_task_factory == NULL ||
        !_PyValue_NamesObject(PyCell_GET_VALUE(cell),
                              state->c_eager_task_factory))
    {
        return 0;
    }
    return 1;
}

static inline int
std_eager_factory_is_stock(asyncio_state *state, PyThreadState *tstate,
                           PyObject *factory)
{
    if (!state->eager_task_factory_registered ||
        factory != state->std_eager_task_factory ||
        std_loop_global_observer_active(tstate))
    {
        return 0;
    }
    PyFunctionObject *fn = (PyFunctionObject *)factory;
    if (fn->func_version != state->std_eager_task_factory_version ||
        _PyCode_IsObserved((PyCodeObject *)fn->func_code))
    {
        return 0;
    }
    return std_eager_factory_kwdefaults_and_closure_valid(state, fn);
}
#endif

static PyValue
asyncio_call_eager_task_factory(PyValueBorrow module_v, const PyValue *args,
                                Py_ssize_t nargs, PyObject *kwnames)
{
    if (nargs < 1) {
        PyErr_SetString(PyExc_TypeError,
                        "_call_eager_task_factory() requires at least 1 argument");
        return PyValue_NULL;
    }
#ifndef Py_GIL_DISABLED
    if (nargs == 3 && PyValue_IsObject(PyValue_Borrow(args[0]))) {
        PyObject *module = PyValue_AsKnownObjectBorrow(module_v);
        asyncio_state *state = get_asyncio_state(module);
        PyThreadState *tstate = _PyThreadState_GET();
        PyObject *factory = PyValue_AsKnownObjectBorrow(PyValue_Borrow(args[0]));
        if (std_eager_factory_is_stock(state, tstate, factory)) {
            PyValueBorrow loop = PyValue_Borrow(args[1]);
            PyValueBorrow coro = PyValue_Borrow(args[2]);
            PyValueBorrow name = PyValue_Borrow(PyValue_None);
            PyValueBorrow context = PyValue_Borrow(PyValue_None);
            int has_eager_start = 0;
            PyValueBorrow eager_start_v = PyValue_Borrow(PyValue_True);
            int parsed = 1;
            if (kwnames != NULL) {
                Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwnames);
                const PyValue *kw_items = _PyTuple_ITEMS(kwnames);
                unsigned int seen = 0;
                for (Py_ssize_t i = 0; i < nkwargs; i++) {
                    PyValueBorrow k = PyValue_Borrow(kw_items[i]);
                    if (!PyValue_IsObject(k)) {
                        parsed = 0;
                        break;
                    }
                    PyObject *kw = PyValue_AsKnownObjectBorrow(k);
                    if (kw == &_Py_ID(name) && !(seen & 1u)) {
                        seen |= 1u;
                        name = PyValue_Borrow(args[3 + i]);
                    }
                    else if (kw == &_Py_ID(context) && !(seen & 2u)) {
                        seen |= 2u;
                        context = PyValue_Borrow(args[3 + i]);
                    }
                    else if (kw == &_Py_ID(eager_start) && !(seen & 4u)) {
                        seen |= 4u;
                        has_eager_start = 1;
                        eager_start_v = PyValue_Borrow(args[3 + i]);
                    }
                    else {
                        parsed = 0;
                        break;
                    }
                }
            }
            if (parsed) {
                if (_Py_EnterRecursiveCallTstate(
                        tstate, " while calling a Python object"))
                {
                    return PyValue_NULL;
                }
                int eager_start = 1;
                if (has_eager_start) {
                    eager_start = _PyValue_IsTrue(eager_start_v);
                    if (eager_start < 0) {
                        _Py_LeaveRecursiveCallTstate(tstate);
                        return PyValue_NULL;
                    }
                }
                PyValue res = task_create_fast(state, coro, loop, name,
                                               context, eager_start);
                _Py_LeaveRecursiveCallTstate(tstate);
                return res;
            }
        }
    }
#else
    (void)module_v;
#endif
    return _PyValue_Vectorcall(
        PyValue_Borrow(args[0]), &args[1], (size_t)(nargs - 1), kwnames);
}

static PyObject *
asyncio_register_base_event_loop(PyObject *module, PyObject *cls)
{
#ifndef Py_GIL_DISABLED
    asyncio_state *state = get_asyncio_state(module);
    /* One-shot per interpreter: called by asyncio.base_events right after
       defining BaseEventLoop.  Ignore all subsequent calls so user code
       cannot spoof or replace the registered stock methods. */
    if (state->base_event_loop_registered) {
        Py_RETURN_NONE;
    }
    if (!PyType_Check(cls)) {
        Py_RETURN_NONE;
    }
    PyTypeObject *tp = (PyTypeObject *)cls;
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
        Py_RETURN_NONE;
    }
    PyObject *mod_name = _PyType_LookupRef(tp, &_Py_ID(__module__));
    int is_base_events_mod = (mod_name != NULL && PyUnicode_Check(mod_name) &&
                              PyUnicode_CompareWithASCIIString(
                                  mod_name, "asyncio.base_events") == 0);
    Py_XDECREF(mod_name);
    if (!is_base_events_mod) {
        Py_RETURN_NONE;
    }
    PyObject *gd = _PyType_LookupRef(tp, &_Py_ID(get_debug));
    PyObject *ir = _PyType_LookupRef(tp, &_Py_ID(is_running));
    if (gd == NULL || ir == NULL ||
        !PyFunction_Check(gd) || !PyFunction_Check(ir) ||
        PyUnicode_CompareWithASCIIString(
            ((PyCodeObject *)PyFunction_GET_CODE(gd))->co_qualname,
            "BaseEventLoop.get_debug") != 0 ||
        PyUnicode_CompareWithASCIIString(
            ((PyCodeObject *)PyFunction_GET_CODE(ir))->co_qualname,
            "BaseEventLoop.is_running") != 0)
    {
        Py_XDECREF(gd);
        Py_XDECREF(ir);
        Py_RETURN_NONE;
    }
    uint32_t gd_ver = ((PyFunctionObject *)gd)->func_version;
    uint32_t ir_ver = ((PyFunctionObject *)ir)->func_version;
    if (!_PyFunction_IsVersionValid(gd_ver) ||
        !_PyFunction_IsVersionValid(ir_ver))
    {
        Py_DECREF(gd);
        Py_DECREF(ir);
        Py_RETURN_NONE;
    }
    state->base_event_loop_get_debug = gd;
    state->base_event_loop_is_running = ir;
    state->base_event_loop_get_debug_version = gd_ver;
    state->base_event_loop_is_running_version = ir_ver;
    state->base_event_loop_registered = 1;
#else
    (void)module;
    (void)cls;
#endif
    Py_RETURN_NONE;
}

static PyObject *
asyncio_register_eager_task_factory(PyObject *module, PyObject *func)
{
#ifndef Py_GIL_DISABLED
    asyncio_state *state = get_asyncio_state(module);
    if (state->eager_task_factory_registered) {
        Py_RETURN_NONE;
    }
    if (!PyFunction_Check(func)) {
        Py_RETURN_NONE;
    }
    PyFunctionObject *fn = (PyFunctionObject *)func;
    uint32_t ver = fn->func_version;
    if (!_PyFunction_IsVersionValid(ver) ||
        !std_eager_factory_kwdefaults_and_closure_valid(state, fn))
    {
        Py_RETURN_NONE;
    }
    state->std_eager_task_factory = Py_NewRef(func);
    state->std_eager_task_factory_version = ver;
    state->eager_task_factory_registered = 1;
#else
    (void)module;
    (void)func;
#endif
    Py_RETURN_NONE;
}

PyDoc_STRVAR(module_doc, "Accelerator module for asyncio");

static PyMethodDef asyncio_methods[] = {
    _ASYNCIO_CURRENT_TASK_METHODDEF
    _ASYNCIO_GET_EVENT_LOOP_METHODDEF
    _ASYNCIO_GET_RUNNING_LOOP_METHODDEF
    _ASYNCIO__GET_RUNNING_LOOP_METHODDEF
    _ASYNCIO__SET_RUNNING_LOOP_METHODDEF
    _ASYNCIO__REGISTER_TASK_METHODDEF
    _ASYNCIO__REGISTER_EAGER_TASK_METHODDEF
    _ASYNCIO__UNREGISTER_TASK_METHODDEF
    _ASYNCIO__UNREGISTER_EAGER_TASK_METHODDEF
    _ASYNCIO__ENTER_TASK_METHODDEF
    _ASYNCIO__LEAVE_TASK_METHODDEF
    _ASYNCIO__SWAP_CURRENT_TASK_METHODDEF
    _ASYNCIO_ALL_TASKS_METHODDEF
    _ASYNCIO_FUTURE_ADD_TO_AWAITED_BY_METHODDEF
    _ASYNCIO_FUTURE_DISCARD_FROM_AWAITED_BY_METHODDEF
    {"_eager_task_factory", _PyCFunction_CAST(asyncio_eager_task_factory),
     METH_VALUE | METH_KEYWORDS, _asyncio__eager_task_factory__doc__},
    {"_call_eager_task_factory",
     _PyCFunction_CAST(asyncio_call_eager_task_factory),
     METH_VALUE | METH_KEYWORDS, NULL},
    {"_register_base_event_loop", asyncio_register_base_event_loop,
     METH_O, NULL},
    {"_register_eager_task_factory", asyncio_register_eager_task_factory,
     METH_O, NULL},
    {NULL, NULL}
};

static int
module_exec(PyObject *mod)
{
    asyncio_state *state = get_asyncio_state(mod);


#define CREATE_TYPE(m, tp, spec, base)                                  \
    do {                                                                \
        tp = (PyTypeObject *)PyType_FromMetaclass(NULL, m, spec,        \
                                                  (PyObject *)base);    \
        if (tp == NULL) {                                               \
            return -1;                                                  \
        }                                                               \
    } while (0)

    CREATE_TYPE(mod, state->TaskStepMethWrapper_Type, &TaskStepMethWrapper_spec, NULL);
    CREATE_TYPE(mod, state->FutureIterType, &FutureIter_spec, NULL);
    CREATE_TYPE(mod, state->FutureType, &Future_spec, NULL);
    CREATE_TYPE(mod, state->TaskType, &Task_spec, state->FutureType);
    state->TaskType->tp_vectorcall = _PyValue_VectorcallThunk;
    state->TaskType->tp_value_vectorcall = (_Py_valuefunc)Task_vectorcall_value;

#undef CREATE_TYPE

    state->c_eager_task_factory = PyObject_GetAttrString(
        mod, "_eager_task_factory");
    if (state->c_eager_task_factory == NULL) {
        return -1;
    }

    if (PyModule_AddType(mod, state->FutureType) < 0) {
        return -1;
    }

    if (PyModule_AddType(mod, state->TaskType) < 0) {
        return -1;
    }
    // Must be done after types are added to avoid a circular dependency
    if (module_init(state) < 0) {
        return -1;
    }

    return 0;
}

static struct PyModuleDef_Slot module_slots[] = {
    _Py_ABI_SLOT,
    {Py_mod_exec, module_exec},
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL},
};

static struct PyModuleDef _asynciomodule = {
    .m_base = PyModuleDef_HEAD_INIT,
    .m_name = "_asyncio",
    .m_doc = module_doc,
    .m_size = sizeof(asyncio_state),
    .m_methods = asyncio_methods,
    .m_slots = module_slots,
    .m_traverse = module_traverse,
    .m_clear = module_clear,
    .m_free = module_free,
};

PyMODINIT_FUNC
PyInit__asyncio(void)
{
    return PyModuleDef_Init(&_asynciomodule);
}
