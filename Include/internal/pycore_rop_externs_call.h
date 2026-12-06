/* Shared ROP leaf extern declarations and inline helpers:
 * calls.rop, lib/call.rop, and call-protocol helpers. */
#ifndef Py_INTERNAL_ROP_EXTERNS_CALL_H
#define Py_INTERNAL_ROP_EXTERNS_CALL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_call.h"            // _Py_METH_CALL_FLAGS
#include "pycore_code.h"            // CO_GENERATOR
#include "pycore_dict.h"            // _PyDict_GetUnicodeValue()
#include "pycore_emscripten_signal.h" // _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY()
#include "pycore_feedback.h"        // _PyFbCall, _PyFbCallee
#include "pycore_frame.h"           // _PyInterpreterFrame
#include "pycore_function.h"        // _PyFunction_Vectorcall()
#include "pycore_interpframe.h"     // _PyFrame_Slots(), _PyFrame_InitPushHead()
#include "pycore_ir.h"              // _PyIRWord, _PyIR_CallOperand()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_*
#include "pycore_pyerrors.h"        // _PyErr_Occurred()
#include "pycore_pystats.h"         // CALL_STAT_INC()
#include "pycore_rop_externs_frame.h" // IS_PEP523_HOOKED(), QSBR_QUIESCENT_STATE()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_*
#include "pycore_rop_rows.h"        // _PyRop_IsObject()
#include "pycore_tuple.h"           // _PyTuple_GET_OBJECT()
#include "pycore_value.h"           // PyValue, PyValueBorrow
#include "pycore_value_call.h"      // _PyValue_CallAdapter()
#include "pycore_value_ops.h"       // _PyValue_Str(), _PyValue_SequenceTuple()

#include <stdbool.h>
#include <string.h>

/* Call flag bit shared between call helpers and evaluator */
#ifndef CALL_SELF_PRESENT
#  define CALL_SELF_PRESENT 32
#endif

Py_NO_INLINE PyValue (_PyEval_CallMethodDescriptorO)(PyThreadState *tstate, PyCFunction cfunc,
                                                     PyValueBorrow self, PyValueBorrow arg);
Py_NO_INLINE PyValue (_PyEval_CallMethodDescriptorNoArgs)(PyThreadState *tstate, PyCFunction cfunc,
                                                          PyValueBorrow self);

/* ---- Shared call-protocol leaf helpers & prototypes ---- */

/* Copy N (0..IR_OPERANDS_PER_WORD) operands of the call at HEAD, from
 * operand FIRST on, to ARGS. */
static inline Py_ALWAYS_INLINE void
call_native_gather(const _PyIRWord *head, const PyValue *slots,
                   int first, int n, PyValue *args)
{
    static_assert(IR_OPERANDS_PER_WORD == 4, "unrolled for 4 operands per word");
    assert(n >= 0 && n <= IR_OPERANDS_PER_WORD);
    if (n <= 0) {
        return;
    }
    uint64_t fields = head[1] >> (16 + 12 * first);
    args[0] = slots[fields & IR_FIELD_MAX];
    if (n > 1) {
        args[1] = slots[(fields >> 12) & IR_FIELD_MAX];
        if (n > 2) {
            args[2] = slots[(fields >> 24) & IR_FIELD_MAX];
            if (n > 3) {
                args[3] = slots[(fields >> 36) & IR_FIELD_MAX];
            }
        }
    }
}
#define CALL_NATIVE_GATHER(HEAD, SLOTS, FIRST, N, ARGS) \
    call_native_gather((HEAD), (SLOTS), (FIRST), (N), (ARGS))

#if defined(__has_attribute) && __has_attribute(no_stack_protector)
#  define _Py_ROP_CALL_NO_STACK_PROTECTOR __attribute__((no_stack_protector))
#else
#  define _Py_ROP_CALL_NO_STACK_PROTECTOR
#endif

static inline Py_ALWAYS_INLINE void
call_gather_fields(const PyValue *slots, uint64_t fields, int n,
                   PyValue *restrict args)
{
    assert(n > 0 && n <= IR_OPERANDS_PER_WORD);
    args[0] = slots[fields & IR_FIELD_MAX];
    if (n > 1) {
        args[1] = slots[(fields >> 12) & IR_FIELD_MAX];
        if (n > 2) {
            args[2] = slots[(fields >> 24) & IR_FIELD_MAX];
            if (n > 3) {
                args[3] = slots[(fields >> 36) & IR_FIELD_MAX];
            }
        }
    }
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyEval_call_vector(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    const _PyIRWord *head, PyValueBorrow callable);

Py_NO_INLINE PyAPI_FUNC(void)
_PyEval_rop_call_retire_operands(_PyInterpreterFrame *frame, const _PyIRWord *head);

/* Release the callable operand of a call, a temporary that the call owns. */
static inline void
call_release_callable(_PyInterpreterFrame *frame, _PyIRWord word)
{
    if (!(word & IR_F_LOCAL_B)) {
        PyValue *home = &_PyFrame_Slots(frame)[IR_B(word)];
        PyValue owner = *home;
        *home = PyValue_NULL;
        PyValue_XCLOSE(owner);
    }
}

/* @release_callable (Python/register_ops/calls.rop) */
static inline Py_ALWAYS_INLINE void
_PyRop_ReleaseCallable(_PyInterpreterFrame *frame, PyValue *fn, const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    (void)fn;
    call_release_callable(frame, head[0]);
}

/* The generic call arms record what they call. */
static inline Py_ALWAYS_INLINE void
_PyRop_RecordCallTarget(PyValueBorrow fn, _PyFbCall *entry)
{
    _PyFbCallTarget *seen = &entry->seen;
    if (entry->h.kind != FB_CALL) {
        return;
    }
    if (_PyValue_Word(fn) != FT_ATOMIC_LOAD_UINTPTR_RELAXED(seen->last) &&
        FT_ATOMIC_LOAD_UINT32_RELAXED(seen->key) != _PyFbCallKey_MEGA)
    {
        _PyRop_RecordCallTargetChange(seen, fn);
        return;
    }
    uint32_t count = FT_ATOMIC_LOAD_UINT32_RELAXED(seen->count);
    FT_ATOMIC_STORE_UINT32_RELAXED(seen->count, count + (count != UINT32_MAX));
}

/* The call_state of the call at head: whether its self is present at run time */
static inline int
rop_call_self_state(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    if (!_PyIR_CallHasSelf(head[0])) {
        return 0;
    }
    PyValue self = _PyFrame_Slots(frame)[_PyIR_CallOperand(head, 0)];
    return PyValue_IsNull(self) ? 0 : CALL_SELF_PRESENT;
}

/* frame.HasSelf and frame.SelfOperand (Python/register_ops/lib/call.rop) */
static inline Py_ALWAYS_INLINE bool
_PyRop_CallHasSelf(const _PyIRWord *head)
{
    return _PyIR_CallHasSelf(head[0]);
}

static inline Py_ALWAYS_INLINE PyValueBorrow
_PyRop_CallSelfOperand(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    assert(_PyIR_CallHasSelf(head[0]));
    return PyValue_Borrow(_PyFrame_Slots(frame)[_PyIR_CallOperand(head, 0)]);
}

/* The number of arguments the callee receives: the operands, less a self
 * that is NULL at run time */
static inline int
rop_call_argcount(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    _PyIRWord word = head[0];
    int n = (int)IR_C(word);
    if (!(word & IR_F_NO_SELF) && !rop_call_self_state(frame, head)) {
        n--;
    }
    return n;
}

/* The first operand that the callee receives (IR_CALL_FIRST) */
static inline int
rop_call_first(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    return rop_call_self_state(frame, head) ? 0 : _PyIR_CallHasSelf(head[0]);
}

/* The operand that the callee receives as its argument k */
static inline PyValue
rop_call_arg(_PyInterpreterFrame *frame, const _PyIRWord *head, int k)
{
    return _PyFrame_Slots(frame)[_PyIR_CallOperand(head, rop_call_first(frame, head) + k)];
}

/* The fields of a new frame that its start reads, beside those that
 * frame.PushExact set */
static inline Py_ALWAYS_INLINE void
_PyRop_PushHead(_PyInterpreterFrame *child, const _PyFbCallee *callee)
{
    CALL_STAT_INC(frames_pushed);
    PyFunctionObject *func = child->f_funcobj;
    assert(callee->exec == ((PyCodeObject *)func->func_code)->_co_exec);
    assert(callee->nslots == _PyFrame_NumSlotsForCodeObject(callee->exec->code));
    _PyFrame_InitPushHead(child, func, callee->exec);
}

static inline void
_PyRop_RetireFailedArgs(_PyInterpreterFrame *frame, PyValue *fn,
                        const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    (void)fn;
    _PyEval_rop_call_retire_operands(frame, head);
}

/* Whether a call of the function creates an object (a generator, coroutine or
 * async generator) instead of running its code in a frame. */
static inline int
code_creates_generator(PyCodeObject *code)
{
    return (code->co_flags &
            (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0;
}

static inline Py_ALWAYS_INLINE int
call_skipped_operands(const PyValue *slots, const _PyIRWord *head,
                      _PyIRWord word)
{
    return (word & IR_F_NO_SELF) == 0 &&
        PyValue_IsNull(slots[_PyIR_CallOperand(head, 0)]);
}

static inline Py_ALWAYS_INLINE PyValueBorrow
call_expand_method(PyValueBorrow callable, int flags, PyValue *receiver)
{
    *receiver = PyValue_NULL;
    if ((flags & CALL_SELF_PRESENT) ||
        PyValue_TYPE(callable) != &PyMethod_Type) {
        return callable;
    }
    PyMethodObject *method = (PyMethodObject *)PyValue_AsKnownObjectBorrow(callable);
    *receiver = method->im_self;
    return PyValue_Borrow(PyValue_FromObjectBorrow(method->im_func));
}

/* Whether callable is a plain Python function that a call may push a frame
 * for: PEP 523 is not hooked and it runs through _PyFunction_Vectorcall. */
static inline Py_ALWAYS_INLINE int
call_is_python_function(PyThreadState *tstate, PyValueBorrow callable)
{
    if (!PyValue_IsObject(callable) || IS_PEP523_HOOKED(tstate)) {
        return 0;
    }
    PyObject *object = PyValue_AsKnownObjectBorrow(callable);
    return Py_TYPE(object) == &PyFunction_Type &&
        ((PyFunctionObject *)object)->vectorcall == _PyFunction_Vectorcall;
}

static inline bool
_PyRop_PythonTarget(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow fn, const _PyIRWord *head)
{
    PyValue receiver;
    PyValueBorrow callable = call_expand_method(fn, rop_call_self_state(frame, head),
                                                &receiver);
    if (!call_is_python_function(tstate, callable)) {
        return false;
    }
    PyFunctionObject *func = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
    return !code_creates_generator((PyCodeObject *)func->func_code);
}

/* Probe a Call.PolyExact site's 4-entry poly table for an exact Python
 * function (case 0) or bound exact Python method (case 1), returning 2 on
 * miss.  Also verifies self presence, no weakrefs (for bound methods), and
 * frame stack space so the caller can push the frame directly in-place. */
static inline int
_PyRop_PolyProbe(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 PyValueBorrow fn, const _PyIRWord *head,
                 const _PyFbCall *fb, _PyFbCallee **out)
{
    if (!PyValue_IsObject(fn) || fb->h.poly == 0) {
        return 2;
    }
    PyObject *obj = PyValue_AsKnownObjectBorrow(fn);
    _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(frame->ir_words), &fb->h);
    if (Py_IS_TYPE(obj, &PyFunction_Type)) {
        uint32_t ver = ((PyFunctionObject *)obj)->func_version;
        if (ver == 0) {
            return 2;
        }
        int self_slot = (head[0] & IR_F_NO_SELF) == 0;
        int self_present = self_slot && !PyValue_IsNull(
            _PyFrame_Slots(frame)[_PyIR_CallOperand(head, 0)]);
        for (int i = 0; i < FB_POLY_SIZE; i++) {
            uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
            if (h == 0) {
                break;
            }
            if (h == ROP_HANDLER_Call_Exact && poly->type_version[i] == ver) {
                _PyFbCallee *ce = &poly->payload[i].callee;
                if (self_present != (int)ce->self_present ||
                    !_PyThreadState_HasFrameSpace(tstate, ce->nslots))
                {
                    return 2;
                }
                *out = ce;
                return 0;
            }
        }
        return 2;
    }
    if (Py_IS_TYPE(obj, &PyMethod_Type)) {
        if (rop_call_self_state(frame, head)) {
            return 2;
        }
        PyMethodObject *method = (PyMethodObject *)obj;
        if (method->im_weakreflist != NULL ||
            !Py_IS_TYPE(method->im_func, &PyFunction_Type))
        {
            return 2;
        }
        uint32_t ver = ((PyFunctionObject *)method->im_func)->func_version;
        if (ver == 0) {
            return 2;
        }
        for (int i = 0; i < FB_POLY_SIZE; i++) {
            uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
            if (h == 0) {
                break;
            }
            if (h == ROP_HANDLER_Call_BoundExact && poly->type_version[i] == ver) {
                _PyFbCallee *ce = &poly->payload[i].callee;
                if (!_PyThreadState_HasFrameSpace(tstate, ce->nslots)) {
                    return 2;
                }
                *out = ce;
                return 1;
            }
        }
        return 2;
    }
    return 2;
}

/* Move or count the first count (at most four) operands of fields, the twelve
 * bit slot fields of an operand word, and locals, its local bits, into dest:
 * a local is counted, a temporary moves out of its home. */
static inline Py_ALWAYS_INLINE void
call_take_fields(PyValue *slots, uint64_t fields, unsigned int locals,
                 int count, PyValue *restrict dest)
{
#define CALL_TAKE(K) \
    if (count > (K)) { \
        PyValue *home = &slots[(fields >> (12 * (K))) & IR_FIELD_MAX]; \
        PyValue value = *home; \
        if (locals & (1u << (K))) { \
            value = PyValue_DUP(value); \
        } \
        else { \
            *home = PyValue_NULL; \
        } \
        dest[K] = value; \
    }
    CALL_TAKE(0)
    CALL_TAKE(1)
    CALL_TAKE(2)
    CALL_TAKE(3)
#undef CALL_TAKE
}

Py_NO_INLINE PyAPI_FUNC(void)
_PyEval_call_take_loop(PyValue *slots, const _PyIRWord *head, int first, int count,
                       PyValue *dest);

static inline Py_ALWAYS_INLINE void
call_take_operands(PyValue *slots, const _PyIRWord *head, int first, int count,
                   PyValue *restrict dest)
{
    if (!Py_UNLIKELY(first + count > IR_OPERANDS_PER_WORD)) {
        if (count <= 0) {
            return;
        }
        _PyIRWord ops = head[1];
        call_take_fields(slots, ops >> (16 + 12 * first),
                         (unsigned int)(ops >> (9 + first)), count, dest);
        return;
    }
    _PyEval_call_take_loop(slots, head, first, count, dest);
}

static inline Py_ALWAYS_INLINE void
_PyRop_TakeRange(_PyInterpreterFrame *frame, const _PyIRWord *head, int first, int count,
                 PyValue *restrict dest)
{
    call_take_operands(_PyFrame_Slots(frame), head, first, count, dest);
}

static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_PushPolyExact(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue func, const _PyIRWord *head,
                     const _PyFbCallee *ce)
{
    int nslots = (int)ce->nslots;
    int operands = (int)ce->operands;
    int first = (int)ce->first;
    const _PyCodeExec *exec = ce->exec;
    _PyInterpreterFrame *c = _PyThreadState_PushFrameUncheckedFrom(
        tstate, nslots, operands);
    c->previous = frame;
    c->depth = frame->depth + 1;
    PyFunctionObject *fobj = (PyFunctionObject *)_PyValue_ObjectOwnerSteal(func);
    c->f_funcobj = fobj;
    c->f_locals = NULL;
    c->frame_obj = NULL;
    call_take_operands(_PyFrame_Slots(frame), head, first, operands, &c->slots[0]);
    CALL_STAT_INC(frames_pushed);
    assert(exec == ((PyCodeObject *)fobj->func_code)->_co_exec);
    assert(nslots == _PyFrame_NumSlotsForCodeObject(exec->code));
    _PyFrame_InitPushHead(c, fobj, exec);
    return c;
}

static inline Py_ALWAYS_INLINE _PyInterpreterFrame *
_PyRop_PushPolyBoundExact(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          PyValue fn, const _PyIRWord *head,
                          const _PyFbCallee *ce)
{
    int nslots = (int)ce->nslots;
    int operands = (int)ce->operands;
    int first = (int)ce->first;
    const _PyCodeExec *exec = ce->exec;
    PyMethodObject *m = (PyMethodObject *)_PyValue_AsKnownObjectBorrowPointer(PyValue_Borrow(fn));
    PyValue func = PyValue_DUP(PyValue_FromObjectBorrow(m->im_func));
    PyValue receiver = PyValue_DUP(PyValue_Borrow(m->im_self));
    _PyInterpreterFrame *c = _PyThreadState_PushFrameUncheckedFrom(
        tstate, nslots, 1 + operands);
    c->previous = frame;
    c->depth = frame->depth + 1;
    PyFunctionObject *fobj = (PyFunctionObject *)PyValue_AsKnownObjectSteal(func);
    c->f_funcobj = fobj;
    c->f_locals = NULL;
    c->frame_obj = NULL;
    c->slots[0] = receiver;
    _PyValue_CheckHome(c->slots[0]);
    call_take_operands(_PyFrame_Slots(frame), head, first, operands, &c->slots[1]);
    PyValue_CLOSE(fn);
    CALL_STAT_INC(frames_pushed);
    assert(exec == ((PyCodeObject *)fobj->func_code)->_co_exec);
    assert(nslots == _PyFrame_NumSlotsForCodeObject(exec->code));
    _PyFrame_InitPushHead(c, fobj, exec);
    return c;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_PlanFits(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow fn, const _PyIRWord *head, const _PyFbCall *fb)
{
#ifdef Py_GIL_DISABLED
    return false;
#else
    const _PyBindPlan *plan = &fb->plan;
    int bits = plan->flags;
    if (!(bits & _Py_CALL_BIND_VALID)) {
        return false;
    }
    _PyIRWord word = head[0];
    PyFunctionObject *func =
        (PyFunctionObject *)PyValue_AsKnownObjectBorrow(fn);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (call_skipped_operands(_PyFrame_Slots(frame), head, word) !=
        !!(bits & _Py_CALL_BIND_SKIP)) {
        return false;
    }
    /* A generator's frame lives in its object, not in the arena */
    if (!(bits & _Py_CALL_BIND_GENERATOR) &&
        !_PyThreadState_HasStackSpace(tstate, code->co_framesize)) {
        return false;
    }
    int argcount = code->co_argcount;
    int need = plan->need;
    PyObject *defaults = func->func_defaults;
    Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
    if ((size_t)(ndefaults - need) > (size_t)(argcount - need)) {
        return false;
    }
    unsigned int kwonly_mask = (bits & _Py_CALL_BIND_GENERAL)
        ? plan->kwonly_mask : 0;
    if (!kwonly_mask) {
        return true;
    }
    PyObject *kwdefs = func->func_kwdefaults;
    if (kwdefs == NULL || !PyDict_CheckExact(kwdefs) ||
        !DK_IS_UNICODE(((PyDictObject *)kwdefs)->ma_keys)) {
        return false;
    }
    for (unsigned int rest = kwonly_mask; rest; rest &= rest - 1) {
        PyObject *name = _PyTuple_GET_OBJECT(code->co_localsplusnames,
                                             argcount + __builtin_ctz(rest));
        PyValue value;
        if (PyUnstable_Unicode_GET_CACHED_HASH(name) == -1 ||
            !_PyDict_GetUnicodeValue((PyDictObject *)kwdefs, name, &value)) {
            return false;
        }
    }
    return true;
#endif
}

static inline Py_ALWAYS_INLINE bool
_PyRop_NotPythonCallable(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return true;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    return !PyFunction_Check(callable) && Py_TYPE(callable) != &PyMethod_Type;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_PyCallableEx(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *func = PyValue_AsKnownObjectBorrow(fn);
    return PyFunction_Check(func) &&
        ((PyFunctionObject *)func)->vectorcall == _PyFunction_Vectorcall;
}

static inline Py_ALWAYS_INLINE bool
_PyRop_NotPyCallableEx(PyValueBorrow fn)
{
    return !_PyRop_PyCallableEx(fn);
}

static inline void
_PyRop_RetireFailedHeldEx(_PyInterpreterFrame *frame, PyValue *fn, PyValue fo,
                          PyValue ko, const _PyIRWord *head)
{
    PyValue_XCLOSE(ko);
    PyValue_XCLOSE(fo);
    _PyRop_RetireFailedArgs(frame, fn, head);
}

static inline void
_PyRop_RetireFailedHeld(_PyInterpreterFrame *frame, PyValue *fn, PyValue fo,
                        const _PyIRWord *head)
{
    PyValue_XCLOSE(fo);
    _PyRop_RetireFailedArgs(frame, fn, head);
}

/* External call-protocol leaf prototypes (defined in Python/ceval_call.c) */
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushInit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow cls, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPython(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue *fn, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallNative(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValueBorrow fn, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_CallEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site, PyValueBorrow fn, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_StarTuple(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 PyValueBorrow fn, const _PyIRWord *head);
PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPythonEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue *fn, PyValue fo, PyValue ko, PyValue tup,
                    const _PyIRWord *head, const _PyFbCall *fb);
PyAPI_FUNC(PyValue)
_PyRop_CallNativeEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue fo, PyValue ko, PyValue tup, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_CallEventEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, PyValue fo, PyValue tup, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_CallNativeObservedEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            _PyInstr *site, PyValue fo, PyValue ko, PyValue tup,
                            const _PyIRWord *head);
PyAPI_FUNC(bool)
_PyRop_PythonTargetHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValue fo, const _PyIRWord *head);
PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPythonHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      PyValue *fn, PyValue fo, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_CallNativeObservedHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                              _PyInstr *site, PyValue fo, const _PyIRWord *head);
PyAPI_FUNC(PyValue)
_PyRop_HoldKwargs(_PyInterpreterFrame *frame, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPlan(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValue *fn, const _PyIRWord *head, const _PyFbCall *fb);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_PlanGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue *fn, const _PyIRWord *head, const _PyFbCall *fb);
PyAPI_FUNC(bool) _PyRop_KwargsPending(_PyInterpreterFrame *frame);
PyAPI_FUNC(PyValue) _PyRop_NewKwargs(_PyInterpreterFrame *frame);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_NewIterGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow iterable);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_NewGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue *fn, const _PyIRWord *head);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallBuiltinO(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow fn, const _PyIRWord *head);

/* lib/call.rop */
Py_NO_INLINE _Py_COLD_FUNCTION PyAPI_FUNC(int)
_PyRop_HandlePoll(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *real);

PyAPI_FUNC(void)
_PyRop_RestoreException(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *at, PyValueBorrow home);

Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_BranchEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, bool taken);

static inline int
_PyRop_Poll(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site)
{
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (_Py_EvalBreakerHasEvents(tstate)) {
        return _PyRop_HandlePoll(tstate, frame, site);
    }
    return 0;
}

PyAPI_FUNC(int) _PyRop_ListAppend(PyValueBorrow list, PyValue item);

/* calls.rop */
static inline int
_PyRop_EndPoll(PyThreadState *tstate, _PyInterpreterFrame *frame,
               _PyInstr *next)
{
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (Py_UNLIKELY(_Py_EvalBreakerHasEvents(tstate))) {
        return _PyRop_HandlePoll(tstate, frame, next);
    }
    return 0;
}

Py_NO_INLINE PyAPI_FUNC(void) _PyRop_InitResultError(PyValue value);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_ReturnEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, PyValue value);

static inline bool
_PyRop_GeneratorFrame(_PyInterpreterFrame *frame)
{
    return frame->owner == FRAME_OWNED_BY_GENERATOR;
}

static inline void
_PyRop_LeaveActivation(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    assert(frame->owner == FRAME_OWNED_BY_INTERPRETER);
    assert(_PyFrame_IsIncomplete(frame));
    assert(!_PyErr_Occurred(tstate));
    tstate->current_frame = frame->previous;
}

static inline bool
_PyRop_RecursionClear(PyThreadState *tstate)
{
    return !_Py_ReachedRecursionLimit(tstate);
}

static inline bool
_PyRop_CalleeIsType(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyType_Type);
}

static inline bool
_PyRop_CalleeIsStr(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyUnicode_Type);
}

static inline bool
_PyRop_CalleeIsTuple(PyValueBorrow fn)
{
    return _PyValue_NamesObject(fn, (PyObject *)&PyTuple_Type);
}

static inline bool
_PyRop_BuiltinClass(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = _PyValue_AsKnownObjectBorrowPointer(fn);
    return PyType_Check(callable) &&
        ((PyTypeObject *)callable)->tp_vectorcall != NULL;
}

static inline bool
_PyRop_BuiltinOCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                        const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = _PyValue_AsKnownObjectBorrowPointer(fn);
    return PyCFunction_CheckExact(callable) &&
        (PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS) == METH_O &&
        (int)IR_C(head[0]) - rop_call_first(frame, head) == 1;
}

static inline bool
_PyRop_BuiltinFastCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                           const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = _PyValue_AsKnownObjectBorrowPointer(fn);
    if (!PyCFunction_CheckExact(callable)) {
        return false;
    }
    int flags = PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS;
    if (flags != METH_FASTCALL && (flags & ~(METH_NOARGS | METH_O)) != METH_VALUE) {
        return false;
    }
    int n = (int)IR_C(head[0]) - rop_call_first(frame, head);
    return !((flags & (METH_O | METH_NOARGS)) && n != ((flags & METH_O) ? 1 : 0));
}

static inline bool
_PyRop_BuiltinFastKeywordsCallable(PyValueBorrow fn)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyObject *callable = _PyValue_AsKnownObjectBorrowPointer(fn);
    if (!PyCFunction_CheckExact(callable)) {
        return false;
    }
    int flags = PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS;
    return flags == (METH_FASTCALL | METH_KEYWORDS) ||
           flags == (METH_VALUE | METH_KEYWORDS);
}

static inline bool
_PyRop_DescriptorOCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                           const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    if (!Py_IS_TYPE(method, &PyMethodDescr_Type) ||
        (method->d_method->ml_flags & _Py_METH_CALL_FLAGS) != METH_O)
    {
        return false;
    }
    int first = rop_call_first(frame, head);
    return (int)IR_C(head[0]) - first == 2 &&
        PyValue_TYPE(_PyFrame_Slots(frame)[_PyIR_CallOperand(head, first)]) ==
        method->d_common.d_type;
}

static inline bool
_PyRop_DescriptorNoargsCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                                const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    if (!Py_IS_TYPE(method, &PyMethodDescr_Type) ||
        (method->d_method->ml_flags & _Py_METH_CALL_FLAGS) != METH_NOARGS)
    {
        return false;
    }
    int first = rop_call_first(frame, head);
    return (int)IR_C(head[0]) - first == 1 &&
        PyValue_TYPE(_PyFrame_Slots(frame)[_PyIR_CallOperand(head, first)]) ==
        method->d_common.d_type;
}

static inline bool
_PyRop_DescriptorFastCallable(_PyInterpreterFrame *frame, PyValueBorrow fn,
                              const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    if (!Py_IS_TYPE(method, &PyMethodDescr_Type)) {
        return false;
    }
    int flags = method->d_method->ml_flags & _Py_METH_CALL_FLAGS;
    if (flags != METH_FASTCALL && (flags & ~(METH_NOARGS | METH_O)) != METH_VALUE) {
        return false;
    }
    int first = rop_call_first(frame, head);
    int n = (int)IR_C(head[0]) - first;
    if (n == 0 ||
        ((flags & (METH_O | METH_NOARGS)) && n != ((flags & METH_O) ? 2 : 1))) {
        return false;
    }
    return PyValue_TYPE(_PyFrame_Slots(frame)[_PyIR_CallOperand(head, first)]) ==
        method->d_common.d_type;
}

static inline bool
_PyRop_DescriptorFastKeywordsCallable(_PyInterpreterFrame *frame,
                                      PyValueBorrow fn, const _PyIRWord *head)
{
    if (!_PyRop_IsObject(fn)) {
        return false;
    }
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    if (!Py_IS_TYPE(method, &PyMethodDescr_Type)) {
        return false;
    }
    int flags = method->d_method->ml_flags & _Py_METH_CALL_FLAGS;
    if (flags != (METH_FASTCALL | METH_KEYWORDS) &&
        flags != (METH_VALUE | METH_KEYWORDS)) {
        return false;
    }
    int first = rop_call_first(frame, head);
    return (int)IR_C(head[0]) - first != 0 &&
        PyValue_TYPE(_PyFrame_Slots(frame)[_PyIR_CallOperand(head, first)]) ==
        method->d_common.d_type;
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CallType1(PyValueBorrow arg)
{
    return PyValue_DUP(_PyValue_PointerBorrow((PyObject *)PyValue_TYPE(arg)));
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CallStr1(PyValueBorrow arg)
{
    PyObject *result = _PyValue_Str(arg);
    return result == NULL ? PyValue_NULL : PyValue_FromObjectSteal(result);
}

static inline Py_ALWAYS_INLINE PyValue
_PyRop_CallTuple1(PyValueBorrow arg)
{
    PyObject *result = _PyValue_SequenceTuple(arg);
    return result == NULL ? PyValue_NULL : PyValue_FromObjectSteal(result);
}

static inline _Py_ROP_CALL_NO_STACK_PROTECTOR PyValue
_PyRop_CallBuiltinValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValueBorrow fn, const _PyIRWord *head)
{
    assert(PyValue_IsObject(fn));
    _PyIRWord word = head[0];
    assert(!IR_IS_EX_WORD(word));
    int total = (int)IR_C(word);
    if (Py_UNLIKELY(total > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, fn);
    }
    PyCFunctionObject *func =
        (PyCFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    int flags = func->m_ml->ml_flags;
    const PyValue *slots = _PyFrame_Slots(frame);
    int first = 0;
    uint64_t fields = 0;
    _PyIRWord ops = 0;
    if (total > 0) {
        ops = head[1];
        fields = ops >> 16;
        if (!(word & IR_F_NO_SELF) &&
            PyValue_IsNull(slots[fields & IR_FIELD_MAX]))
        {
            first = 1;
            fields >>= 12;
        }
    }
    int n = total - first;
    assert(!(flags & (METH_O | METH_NOARGS)) || n == ((flags & METH_O) ? 1 : 0));
    if (flags & METH_VALUE) {
        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                 func->m_ml->ml_meth;
        if (n == 0) {
            PyValue result = meth(_PyCFunction_GET_SELF_VALUE((PyObject *)func),
                                  NULL, 0, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        if (n == 1 && !((ops >> (9 + first)) & 1u)) {
            PyValue result = meth(_PyCFunction_GET_SELF_VALUE((PyObject *)func),
                                  &slots[fields & IR_FIELD_MAX], 1, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        PyValue args_buf[IR_OPERANDS_PER_WORD];
        call_gather_fields(slots, fields, n, args_buf);
        PyValue result = meth(_PyCFunction_GET_SELF_VALUE((PyObject *)func),
                              args_buf, n, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    PyValue args_buf[IR_OPERANDS_PER_WORD];
    const PyValue *args = NULL;
    if (n > 0) {
        call_gather_fields(slots, fields, n, args_buf);
        args = args_buf;
    }
    return _PyValue_CallAdapter(
        tstate, (PyObject *)func, func->vectorcall, args, (size_t)n, NULL);
}

static inline _Py_ROP_CALL_NO_STACK_PROTECTOR PyValue
_PyRop_CallClassValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow fn, const _PyIRWord *head)
{
    assert(PyValue_IsObject(fn));
    _PyIRWord word = head[0];
    assert(!IR_IS_EX_WORD(word));
    int total = (int)IR_C(word);
    if (Py_UNLIKELY(total > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, fn);
    }
    PyTypeObject *cls = (PyTypeObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    const PyValue *slots = _PyFrame_Slots(frame);
    int first = 0;
    uint64_t fields = 0;
    _PyIRWord ops = 0;
    if (total > 0) {
        ops = head[1];
        fields = ops >> 16;
        if (!(word & IR_F_NO_SELF) &&
            PyValue_IsNull(slots[fields & IR_FIELD_MAX]))
        {
            first = 1;
            fields >>= 12;
        }
    }
    int n = total - first;
    _Py_vectorcallvaluefunc value_call;
    memcpy(&value_call, &cls->tp_value_vectorcall, sizeof(value_call));
    if (value_call != NULL) {
        if (n == 0) {
            PyValue result = value_call(tstate, (PyObject *)cls, NULL, 0, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        if (n == 1 && !((ops >> (9 + first)) & 1u)) {
            PyValue result = value_call(tstate, (PyObject *)cls,
                                        &slots[fields & IR_FIELD_MAX], 1, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        PyValue args_buf[IR_OPERANDS_PER_WORD];
        call_gather_fields(slots, fields, n, args_buf);
        PyValue result = value_call(tstate, (PyObject *)cls, args_buf,
                                    (size_t)n, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    PyValue args_buf[IR_OPERANDS_PER_WORD];
    const PyValue *args = NULL;
    if (n > 0) {
        call_gather_fields(slots, fields, n, args_buf);
        args = args_buf;
    }
    return _PyValue_CallAdapter(tstate, (PyObject *)cls, cls->tp_vectorcall,
                                args, (size_t)n, NULL);
}

static inline _Py_ROP_CALL_NO_STACK_PROTECTOR PyValue
_PyRop_CallDescriptorValues(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValueBorrow fn, const _PyIRWord *head)
{
    assert(PyValue_IsObject(fn));
    _PyIRWord word = head[0];
    assert(!IR_IS_EX_WORD(word));
    int total = (int)IR_C(word);
    if (Py_UNLIKELY(total > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, fn);
    }
    assert(total > 0);
    const PyValue *slots = _PyFrame_Slots(frame);
    _PyIRWord ops = head[1];
    uint64_t fields = ops >> 16;
    PyValue self = slots[fields & IR_FIELD_MAX];
    int first = 0;
    if (!(word & IR_F_NO_SELF) && PyValue_IsNull(self)) {
        first = 1;
        fields >>= 12;
        self = slots[fields & IR_FIELD_MAX];
    }
    int n = total - first;
    PyMethodDescrObject *descr =
        (PyMethodDescrObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    int flags = descr->d_method->ml_flags;
    assert(n > 0);
    assert(!(flags & (METH_O | METH_NOARGS)) || n == ((flags & METH_O) ? 2 : 1));
    assert(PyValue_TYPE(self) == descr->d_common.d_type);
    if (flags & METH_VALUE) {
        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                 descr->d_method->ml_meth;
        if (n == 1) {
            PyValue result = meth(PyValue_Borrow(self), NULL, 0, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        if (n == 2 && !((ops >> (9 + first)) & 2u)) {
            PyValue result = meth(PyValue_Borrow(self),
                                  &slots[(fields >> 12) & IR_FIELD_MAX], 1, NULL);
            _PyValue_ASSERT_RESULT(tstate, result);
            return result;
        }
        PyValue args[IR_OPERANDS_PER_WORD - 1];
        args[0] = slots[(fields >> 12) & IR_FIELD_MAX];
        if (n > 2) {
            args[1] = slots[(fields >> 24) & IR_FIELD_MAX];
            if (n > 3) {
                args[2] = slots[(fields >> 36) & IR_FIELD_MAX];
            }
        }
        PyValue result = meth(PyValue_Borrow(self), args, n - 1, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    PyValue args[IR_OPERANDS_PER_WORD];
    args[0] = self;
    if (n > 1) {
        args[1] = slots[(fields >> 12) & IR_FIELD_MAX];
        if (n > 2) {
            args[2] = slots[(fields >> 24) & IR_FIELD_MAX];
            if (n > 3) {
                args[3] = slots[(fields >> 36) & IR_FIELD_MAX];
            }
        }
    }
    return _PyValue_CallAdapter(
        tstate, (PyObject *)descr, descr->vectorcall, args, (size_t)n, NULL);
}

static inline PyValue
_PyRop_CallDescriptorO(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow fn, const _PyIRWord *head)
{
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    const PyValue *slots = _PyFrame_Slots(frame);
    uint64_t fields = head[1] >> 16;
    PyValue self = slots[fields & IR_FIELD_MAX];
    if (!(head[0] & IR_F_NO_SELF) && PyValue_IsNull(self)) {
        fields >>= 12;
        self = slots[fields & IR_FIELD_MAX];
    }
    return _PyEval_CallMethodDescriptorO(
        tstate, method->d_method->ml_meth, self,
        slots[(fields >> 12) & IR_FIELD_MAX]);
}

static inline PyValue
_PyRop_CallDescriptorNoargs(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValueBorrow fn, const _PyIRWord *head)
{
    PyMethodDescrObject *method =
        (PyMethodDescrObject *)_PyValue_AsKnownObjectBorrowPointer(fn);
    const PyValue *slots = _PyFrame_Slots(frame);
    uint64_t fields = head[1] >> 16;
    PyValue self = slots[fields & IR_FIELD_MAX];
    if (!(head[0] & IR_F_NO_SELF) && PyValue_IsNull(self)) {
        fields >>= 12;
        self = slots[fields & IR_FIELD_MAX];
    }
    return _PyEval_CallMethodDescriptorNoArgs(
        tstate, method->d_method->ml_meth, self);
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_EXTERNS_CALL_H */
