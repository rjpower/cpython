/* Call specialization, bind plans, keyword binding, and call target tracking. */

#include "specialize_internal.h"


/* Returns a strong reference. */
static PyObject *
get_init_for_simple_managed_python_class(PyTypeObject *tp, unsigned int *tp_version)
{
    assert(tp->tp_new == PyBaseObject_Type.tp_new);
    if (tp->tp_alloc != PyType_GenericAlloc) {
        SPECIALIZATION_FAIL(IR_FAMILY_Call, SPEC_FAIL_OVERRIDDEN);
        return NULL;
    }
    unsigned long tp_flags = PyType_GetFlags(tp);
    if (!(tp_flags & Py_TPFLAGS_HEAPTYPE)) {
        /* Is this possible? */
        SPECIALIZATION_FAIL(IR_FAMILY_Call, SPEC_FAIL_EXPECTED_ERROR);
        return NULL;
    }
    PyValue init_value;
    unsigned int version = 0;
    if (_PyType_TryLookupValueNoAlloc(tp, &_Py_ID(__init__),
                                      &init_value, &version) != 1) {
        SPECIALIZATION_FAIL(IR_FAMILY_Call, SPEC_FAIL_OTHER);
        return NULL;
    }
    *tp_version = version;
    if (PyValue_IsNull(init_value) || !PyValue_IsObject(init_value) ||
        !PyFunction_Check(PyValue_AsKnownObjectBorrow(init_value))) {
        SPECIALIZATION_FAIL(IR_FAMILY_Call, SPEC_FAIL_CALL_INIT_NOT_PYTHON);
        PyValue_XCLOSE(init_value);
        return NULL;
    }
    PyObject *init = PyValue_AsKnownObjectSteal(init_value);
    PyCodeObject *code = (PyCodeObject *)PyFunction_GET_CODE(init);
    if (_PySpec_FunctionSignature(code) != SIMPLE_SIGNATURE) {
        SPECIALIZATION_FAIL(IR_FAMILY_Call, SPEC_FAIL_CALL_INIT_NOT_SIMPLE);
        Py_DECREF(init);
        return NULL;
    }
    if (!_PySpec_PrepareFunctionForInline(code)) {
        SPECIALIZATION_FAIL(IR_FAMILY_Call, SPEC_FAIL_OTHER);
        Py_DECREF(init);
        return NULL;
    }
    return init;
}

/* See pycore_feedback.h.  The slots a keyword fills are not defaults, and
 * the positional parameters that no operand and no keyword fills are the
 * ones that __defaults__ must fill: its length is the only fact about it
 * that a call needs, and the function version does not guard it. */
int
_PyBindPlan_Init(_PyBindPlan *plan, PyCodeObject *code, int positional,
                 int skip, int lead, const uint16_t *dests, int kwcount)
{
    memset(plan, 0, sizeof(*plan));
    int flags = code->co_flags;
    int argcount = code->co_argcount;
    int kwonly = code->co_kwonlyargcount;
    if (!(flags & CO_OPTIMIZED) || code->_co_exec == NULL ||
        argcount > _Py_CALL_BIND_SLOTS_MAX ||
        kwonly > _Py_CALL_BIND_SLOTS_MAX ||
        positional > UINT8_MAX || kwcount > UINT8_MAX)
    {
        return 0;
    }
    uint16_t bits = 0;
    if (flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) {
        /* The call creates the object and binds into its frame; its
         * prologue (free variables, cells, the iterator of a generator
         * expression) runs after the binding */
        bits |= _Py_CALL_BIND_GENERATOR;
    }
    int filled = positional < argcount ? positional : argcount;
    int extras = positional - filled;
    if (extras > 0 && (!(flags & CO_VARARGS) ||
                       extras > _Py_CALL_BIND_EXTRAS_MAX || lead > argcount))
    {
        return 0;
    }
    uint32_t positional_covered = 0;
    uint32_t kwonly_covered = 0;
    int routed = 0;
    for (int i = 0; i < kwcount; i++) {
        if (dests[i] == _Py_CALL_BIND_TO_KWARGS) {
            routed++;
        }
        else if (dests[i] < argcount) {
            positional_covered |= 1u << dests[i];
        }
        else {
            kwonly_covered |= 1u << (dests[i] - argcount);
        }
    }
    uint32_t defaulted = ((1u << argcount) - (1u << filled)) & ~positional_covered;
    plan->default_mask = (uint16_t)defaulted;
    plan->need = defaulted ? (uint8_t)(argcount - __builtin_ctz(defaulted)) : 0;
    plan->kwonly_mask = (uint16_t)(((1u << kwonly) - 1) & ~kwonly_covered);
    plan->positional = (uint8_t)positional;
    plan->filled = (uint8_t)filled;
    plan->keywords = (uint8_t)kwcount;
    if (skip) {
        bits |= _Py_CALL_BIND_SKIP;
    }
    if (lead) {
        bits |= _Py_CALL_BIND_LEAD;
    }
    if (flags & CO_VARARGS) {
        bits |= _Py_CALL_BIND_VARARGS;
    }
    if (flags & CO_VARKEYWORDS) {
        bits |= routed == 0 && (code->_co_ir->flags & _PyIR_CODE_VIRTUAL_KWARGS)
            ? _Py_CALL_BIND_VIRTUAL_KWARGS : _Py_CALL_BIND_NEW_KWARGS;
    }
    if (bits & (_Py_CALL_BIND_VARARGS | _Py_CALL_BIND_NEW_KWARGS |
                _Py_CALL_BIND_GENERATOR) || plan->kwonly_mask || extras) {
        bits |= _Py_CALL_BIND_GENERAL;
    }
    plan->flags = bits | _Py_CALL_BIND_VALID;
    return 1;
}

int
_PyBindPlan_ForCall(_PyBindPlan *plan, PyCodeObject *code, int positional,
                    int skip, int lead)
{
    _PyCodeExec *exec = code->_co_exec;
    if (exec == NULL || positional < 0 ||
        positional > UINT8_MAX)
    {
        return _PyBindPlan_Init(plan, code, positional, skip, lead, NULL, 0);
    }
    uint64_t shape = 1 + ((uint64_t)positional | (uint64_t)skip << 8 |
                          (uint64_t)lead << 9);
    if (exec->call_plan_shape != shape) {
        _PyBindPlan fresh;
        _PyBindPlan_Init(&fresh, code, positional, skip, lead, NULL, 0);
        exec->call_plan = fresh;
        exec->call_plan_shape = shape;
    }
    *plan = exec->call_plan;
    return (plan->flags & _Py_CALL_BIND_VALID) != 0;
}

/* Cache only destinations: names, defaults and keyword-only defaults remain
 * owned by the guarded function, which the call reads each time.  A name that
 * is no parameter goes to **kwargs: it must be interned, as every parameter
 * name is, so that no other spelling of it names a parameter.  The binding
 * rests on the code, which every function of the guarded version shares. */
static void
specialize_keyword_binding(PyFunctionObject *func, _PyFbCall *fb,
                           int positional, int skip, PyValueBorrow names)
{
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (!(code->co_flags & CO_OPTIMIZED) ||
        !PyValue_IsObject(names) ||
        !PyTuple_CheckExact(PyValue_AsKnownObjectBorrow(names)))
    {
        return;
    }
    PyObject *kwnames = PyValue_AsKnownObjectBorrow(names);
    Py_ssize_t kwcount = PyTuple_GET_SIZE(kwnames);
    if (kwcount < 1 || kwcount > _Py_CALL_BIND_KEYWORD_CAPACITY) {
        return;
    }
    positional -= (int)kwcount;
    int total = code->co_argcount + code->co_kwonlyargcount;
    if (positional < 0 || total >= _Py_CALL_BIND_TO_KWARGS) {
        return;
    }
    uint16_t destinations[_Py_CALL_BIND_KEYWORD_CAPACITY];
    for (int i = 0; i < kwcount; i++) {
        PyValueBorrow name = PyTuple_GET_VALUE(kwnames, i);
        if (!PyValue_IsObject(name) ||
            !PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(name)))
        {
            return;
        }
        int destination;
        for (destination = code->co_posonlyargcount; destination < total;
             destination++)
        {
            PyObject *parameter =
                _PyTuple_GET_OBJECT(code->co_localsplusnames, destination);
            if (PyValue_AsKnownObjectBorrow(name) == parameter) {
                break;
            }
            if (!PyUnicode_CHECK_INTERNED(parameter) ||
                !PyUnicode_CHECK_INTERNED(PyValue_AsKnownObjectBorrow(name)))
            {
                return;
            }
        }
        if (destination == total) {
            if (!(code->co_flags & CO_VARKEYWORDS)) {
                return;
            }
            destination = _Py_CALL_BIND_TO_KWARGS;
        }
        else if (destination < positional && destination < code->co_argcount) {
            return;
        }
        for (int j = 0; j < i; j++) {
            if (destinations[j] == destination) {
                return;
            }
        }
        destinations[i] = (uint16_t)destination;
    }
    if (!_PyBindPlan_Init(&fb->plan, code, positional, skip, 0, destinations,
                          (int)kwcount))
    {
        return;
    }
    for (int i = 0; i < kwcount; i++) {
        fb->plan.keyword_dest[i] = destinations[i];
    }
}


/* The evidence row of Call (classify_call, Python/register_ops/calls.rop):
 * the arm that a call of fn at site stands for, as the index of its case
 * (exact, bound_exact, init, generator, plan, other), with the site's entry
 * filled for that arm: a simple Python function, a bound method of one, or a heap class whose
 * __init__ is one, or a generator function that takes exactly these
 * arguments; every other callable is "other", which runs in
 * Call.Generic. */
enum { CALL_CASE_EXACT, CALL_CASE_BOUND_EXACT, CALL_CASE_POLY_EXACT,
       CALL_CASE_INIT, CALL_CASE_GENERATOR, CALL_CASE_PLAN, CALL_CASE_PLAN_GENERATOR,
       CALL_CASE_BOUND_GENERAL,
       CALL_CASE_TYPE_1, CALL_CASE_STR_1, CALL_CASE_TUPLE_1,
       CALL_CASE_BUILTIN_CLASS, CALL_CASE_BUILTIN_O, CALL_CASE_BUILTIN_FAST,
       CALL_CASE_BUILTIN_FAST_KEYWORDS, CALL_CASE_BOUND_1, CALL_CASE_BOUND_2,
       CALL_CASE_BOUND_METHOD_2, CALL_CASE_DESCRIPTOR_O, CALL_CASE_DESCRIPTOR_FAST,
       CALL_CASE_DESCRIPTOR_FAST_KEYWORDS, CALL_CASE_DESCRIPTOR_NOARGS,
       CALL_CASE_BUILTIN_VARARGS, CALL_CASE_DESCRIPTOR_VARARGS,
       CALL_CASE_OTHER };

static bool call_function_facts(_PyFbCall *fb, PyFunctionObject *func, int nargs,
                                bool generator);

static bool
call_classify_function(_PyFbCall *fb, PyFunctionObject *func, int nargs,
                       bool generator)
{
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (!_PySpec_PrepareFunctionExec(code)) {
        return false;
    }
    return call_function_facts(fb, func, nargs, generator);
}

/* The facts of an exact call's callee, from a function whose code has its
 * executing copy.  Reads only: it neither lowers the code nor assigns a
 * version (the logged classification, which the recorder runs before the
 * word, is this and nothing else). */
static bool
call_function_facts(_PyFbCall *fb, PyFunctionObject *func, int nargs, bool generator)
{
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (_PyInterpreterState_CallsHooked(_PyInterpreterState_GET()) ||
        func->vectorcall != _PyFunction_Vectorcall ||
        _PySpec_FunctionSignature(code) != SIMPLE_SIGNATURE ||
        code->co_argcount != nargs ||
        _PySpec_CodeCreatesGenerator(code) != generator ||
        !_PyCodeExec_IsStable(code->_co_exec))
    {
        return false;
    }
    uint32_t version = _PyFunction_GetVersionForCurrentState(func);
    if (!_PyFunction_IsVersionValid(version)) {
        return false;
    }
    fb->func_version = version;
    // The callee's facts, which the exact arms read instead of the code
    fb->callee.exec = code->_co_exec;
    fb->callee.nslots = (uint16_t)_PyFrame_NumSlotsForCodeObject(code);
    fb->callee.closure = code->co_nfreevars != 0;
    return true;
}

/* The old specialize_py_call's CALL_PY_GENERAL: a function of the default
 * call that the exact arms do not take, whose binding plan (the arguments, a
 * self slot that is absent at run time) is the site's.  A generator function
 * has the plan too: its arm creates the generator from it. */
static bool
call_classify_plan(_PyFbCall *fb, PyFunctionObject *func, int nargs, int skip)
{
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (_PyInterpreterState_CallsHooked(_PyInterpreterState_GET()) ||
        func->vectorcall != _PyFunction_Vectorcall ||
        _PySpec_FunctionSignature(code) == UNOPTIMIZED_SIGNATURE ||
        !_PySpec_PrepareFunctionExec(code))
    {
        return false;
    }
    uint32_t version = _PyFunction_GetVersionForCurrentState(func);
    if (!_PyFunction_IsVersionValid(version) ||
        !_PyBindPlan_Init(&fb->plan, code, nargs, skip, 0, NULL, 0))
    {
        return false;
    }
    fb->func_version = version;
    return true;
}

/* The old specialize_py_call's CALL_BOUND_METHOD_GENERAL: the method of a
 * function of the default call that the exact arm does not take; there is no
 * plan, the call binds generally */
static bool
call_classify_bound_general(_PyFbCall *fb, PyFunctionObject *func)
{
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (_PyInterpreterState_CallsHooked(_PyInterpreterState_GET()) ||
        func->vectorcall != _PyFunction_Vectorcall ||
        _PySpec_FunctionSignature(code) == UNOPTIMIZED_SIGNATURE ||
        !_PySpec_PrepareFunctionExec(code))
    {
        return false;
    }
    uint32_t version = _PyFunction_GetVersionForCurrentState(func);
    if (!_PyFunction_IsVersionValid(version)) {
        return false;
    }
    fb->func_version = version;
    return true;
}

/* A builtin function with a binding of nargs arguments (rop_bind), called
 * with no self, where the word admits the bound arm: the entry holds the
 * binding and its definition, which the arm's guard compares.  Else -1. */
static int
call_classify_bound(_PyFbCall *fb, PyObject *callable, int nargs, int self_present,
                    _PyIRWord word)
{
    if (self_present || (nargs != 1 && nargs != 2)) {
        return -1;
    }
    PyCFunctionObject *cf = (PyCFunctionObject *)callable;
    /* Bound builtin methods (e.g. [].append) carry a non-module receiver in
     * m_self and pass m_self as the first C argument; only module-level
     * builtin functions (m_self == PyValue_NULL or a module) match Call.Bound*. */
    PyValueBorrow m_self = PyValue_Borrow(cf->m_self);
    if (!PyValue_IsNull(m_self) &&
        (!PyValue_IsObject(m_self) ||
         !PyModule_Check(PyValue_AsKnownObjectBorrow(m_self))))
    {
        return -1;
    }
    const _PyRopBinding *b = _PyRop_FindBinding(cf->m_ml, nargs);
    if (b == NULL ||
        !_PyRop_ArmAdmits(nargs == 1 ? ROP_HANDLER_Call_Bound1 : ROP_HANDLER_Call_Bound2,
                          word)) {
        return -1;
    }
    fb->bound.binding = b;
    fb->bound.def = b->def;
    return nargs == 1 ? CALL_CASE_BOUND_1 : CALL_CASE_BOUND_2;
}

/* The old specialize_c_call: a builtin function by its call flags.  nargs
 * counts the arguments that the callee receives. */
static int
call_classify_c_function(_PyFbCall *fb, PyObject *callable, int nargs)
{
    if (PyCFunction_GET_FUNCTION(callable) == NULL) {
        return CALL_CASE_OTHER;
    }
    int res;
    switch (_PyCFunction_GET_RAW_FLAGS(callable) & _Py_METH_CALL_FLAGS) {
        case METH_O:
            return nargs == 1 ? CALL_CASE_BUILTIN_O : CALL_CASE_OTHER;
        case METH_FASTCALL:
            res = CALL_CASE_BUILTIN_FAST;
            break;
        case METH_FASTCALL | METH_KEYWORDS:
        case METH_VALUE | METH_KEYWORDS:
            res = CALL_CASE_BUILTIN_FAST_KEYWORDS;
            break;
        case METH_VALUE:
        case METH_VALUE | METH_NOARGS:
        case METH_VALUE | METH_O:
            res = CALL_CASE_BUILTIN_FAST;
            break;
        case METH_VARARGS:
        case METH_VARARGS | METH_KEYWORDS:
            if (nargs > 1) {
                return CALL_CASE_OTHER;
            }
            res = CALL_CASE_BUILTIN_VARARGS;
            break;
        default:
            return CALL_CASE_OTHER;
    }
    /* Record observed PyMethodDef* hint for JIT bound-method intrinsic matching
     * (address-compared only, never dereferenced by consumers). */
    fb->bound.def = ((PyCFunctionObject *)callable)->m_ml;
    return res;
}

/* A method descriptor with a binding of nargs arguments (rop_bind), called
 * with a self of the descriptor's exact type, where the word admits the
 * bound arm: the entry holds the binding and its definition, which the
 * arm's guard compares.  Else -1. */
static int
call_classify_bound_method(_PyFbCall *fb, PyMethodDescrObject *descr, PyValue self,
                           int nargs, _PyIRWord word)
{
    if (nargs != 2 || PyValue_IsNull(self) ||
        PyValue_TYPE(self) != descr->d_common.d_type) {
        return -1;
    }
    const _PyRopBinding *b = _PyRop_FindBinding(descr->d_method, nargs);
    if (b == NULL || !_PyRop_ArmAdmits(ROP_HANDLER_Call_BoundMethod2, word)) {
        return -1;
    }
    fb->bound.binding = b;
    fb->bound.def = b->def;
    return CALL_CASE_BOUND_METHOD_2;
}

/* The old specialize_method_descriptor */
static int
call_classify_descriptor(_PyFbCall *fb, PyMethodDescrObject *descr, PyValue self,
                         int nargs, _PyIRWord word)
{
    int bound = call_classify_bound_method(fb, descr, self, nargs, word);
    if (bound >= 0) {
        return bound;
    }
    int res;
    switch (_PyMethodDescr_GET_RAW_FLAGS(descr) & _Py_METH_CALL_FLAGS) {
        case METH_NOARGS:
            return nargs == 1 ? CALL_CASE_DESCRIPTOR_NOARGS : CALL_CASE_OTHER;
        case METH_O:
            return nargs == 2 ? CALL_CASE_DESCRIPTOR_O : CALL_CASE_OTHER;
        case METH_VALUE:
        case METH_VALUE | METH_NOARGS:
        case METH_VALUE | METH_O:
            res = CALL_CASE_DESCRIPTOR_FAST;
            break;
        case METH_FASTCALL:
            res = CALL_CASE_DESCRIPTOR_FAST;
            break;
        case METH_FASTCALL | METH_KEYWORDS:
        case METH_VALUE | METH_KEYWORDS:
            res = CALL_CASE_DESCRIPTOR_FAST_KEYWORDS;
            break;
        case METH_VARARGS:
        case METH_VARARGS | METH_KEYWORDS:
            if (nargs < 1 || nargs > 2 || descr->d_method->ml_meth == NULL) {
                return CALL_CASE_OTHER;
            }
            res = CALL_CASE_DESCRIPTOR_VARARGS;
            break;
        default:
            return CALL_CASE_OTHER;
    }
    fb->bound.def = descr->d_method;
    return res;
}

/* The old specialize_class_call's builtin types: the three types with an
 * arm of one argument, where the word admits it, else any type with a
 * vectorcall.  The caller has refused a present self. */
static int
call_classify_builtin_class(PyTypeObject *tp, _PyIRWord word)
{
    if (tp == &PyUnicode_Type && _PyRop_ArmAdmits(ROP_HANDLER_Call_Str1, word)) {
        return CALL_CASE_STR_1;
    }
    if (tp == &PyType_Type && _PyRop_ArmAdmits(ROP_HANDLER_Call_Type1, word)) {
        return CALL_CASE_TYPE_1;
    }
    if (tp == &PyTuple_Type && _PyRop_ArmAdmits(ROP_HANDLER_Call_Tuple1, word)) {
        return CALL_CASE_TUPLE_1;
    }
    return tp->tp_vectorcall != NULL ? CALL_CASE_BUILTIN_CLASS : CALL_CASE_OTHER;
}

static void call_record_operands(_PyFbCall *fb, int nargs, int self_slot,
                                 int self_present);

/* A class call that runs the class's cached __init__ in a frame
 * (Call.Init): the class is a temporary of the call, which the instance
 * replaces while __init__ runs, and the __init__ takes exactly the call's
 * operands after the instance.  Its function version is the entry's, as an
 * exact call's, and its frame's facts the entry's callee; the type's version
 * guards the cache.  A defaulted or variadic __init__, or a local class,
 * calls generically. */
static bool
call_classify_class(_PyFbCall *fb, PyTypeObject *tp, _PyIRWord word, int nargs,
                    int self_slot)
{
    if (_PyInterpreterState_CallsHooked(_PyInterpreterState_GET()) ||
        (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) ||
        Py_TYPE(tp) != &PyType_Type || tp->tp_new != PyBaseObject_Type.tp_new ||
        (word & IR_F_LOCAL_B)) {
        return false;
    }
    unsigned int tp_version = 0;
    PyObject *init = get_init_for_simple_managed_python_class(tp, &tp_version);
    bool cached = tp_version != 0 && init != NULL &&
        call_classify_function(fb, (PyFunctionObject *)init, nargs + 1, false) &&
        _PyType_CacheInitForSpecialization((PyHeapTypeObject *)tp, init, tp_version);
    Py_XDECREF(init);
    if (cached) {
        fb->type_version = tp_version;
        call_record_operands(fb, nargs, self_slot, 0);
    }
    return cached;
}

/* The operands that an exact arm moves to its callee's arguments: nargs of
 * them, past the self slot when it is NULL at run time (self_present is the
 * presence that the guards test again) */
static void
call_record_operands(_PyFbCall *fb, int nargs, int self_slot, int self_present)
{
    fb->callee.operands = (uint16_t)nargs;
    fb->callee.first = (uint8_t)(self_slot && !self_present);
    fb->callee.self_present = (uint8_t)self_present;
}

void
_PyRop_RecordCallTargetChange(_PyFbCallTarget *seen, PyValueBorrow fn)
{
    uint32_t key = _PyFbCallKey_OBJECT;
    if (PyValue_IsPointerSpace(fn)) {
        PyObject *object = PyValue_AsKnownObjectBorrow(fn);
        if (PyFunction_Check(object)) {
            uint32_t version = ((PyFunctionObject *)object)->func_version;
            if (version >= FUNC_VERSION_FIRST_VALID) {
                key = version;
            }
        }
    }
    // Two different objects are two targets; two closures of one code, not.
    // Relaxed accesses: threads that run the site race on the hint.
    uint32_t seen_key = FT_ATOMIC_LOAD_UINT32_RELAXED(seen->key);
    if (seen_key == _PyFbCallKey_NONE) {
        FT_ATOMIC_STORE_UINT32_RELAXED(seen->key, key);
    }
    else if (seen_key != key || key == _PyFbCallKey_OBJECT) {
        FT_ATOMIC_STORE_UINT32_RELAXED(seen->key, _PyFbCallKey_MEGA);
    }
    FT_ATOMIC_STORE_UINTPTR_RELAXED(seen->last, _PyValue_Word(fn));
    uint32_t count = FT_ATOMIC_LOAD_UINT32_RELAXED(seen->count);
    FT_ATOMIC_STORE_UINT32_RELAXED(seen->count, count + (count != UINT32_MAX));
}

static inline bool
call_poly_is_exact_handler(uint16_t handler)
{
    return handler == ROP_HANDLER_Call_Exact ||
           handler == ROP_HANDLER_Call_BoundExact;
}

static bool
call_poly_contains(const _PyFbPoly *poly, uint32_t version, uint16_t handler)
{
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        if (poly->handler[i] == handler && poly->type_version[i] == version) {
            return true;
        }
    }
    return false;
}

static bool
call_poly_upsert(_PyFbPoly *poly, uint32_t version, uint32_t tp_version,
                 uint16_t handler, const _PyFbCallee *callee)
{
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        if (poly->handler[i] == handler && poly->type_version[i] == version) {
            poly->aux[i] = tp_version;
            poly->payload[i].callee = *callee;
            return true;
        }
    }
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        if (!call_poly_is_exact_handler(poly->handler[i])) {
            poly->type_version[i] = version;
            poly->aux[i] = tp_version;
            poly->index[i] = 0;
            poly->payload[i].callee = *callee;
            FT_ATOMIC_STORE_UINT16_RELAXED(poly->handler[i], handler);
            return true;
        }
    }
    return false;
}

static int
call_poly_count(const _PyFbPoly *poly)
{
    int count = 0;
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        if (call_poly_is_exact_handler(poly->handler[i]) &&
            poly->type_version[i] != 0)
        {
            count++;
        }
    }
    return count;
}

/* Commit a staged specialized call payload into a live entry only after
 * classification has selected a concrete specialized arm.  Returning
 * *_CASE_OTHER leaves the existing live entry payload untouched so the
 * site's currently installed arm never observes a half-zeroed entry. */
static inline void
call_commit_fb(_PyFbCall *fb, const _PyFbCall *staged)
{
    memcpy(&fb->h + 1, &staged->h + 1, _PyFbCall_SPECIALISED_SIZE);
}

/* Promote a monomorphic or polymorphic exact call site to Call.PolyExact
 * (2..FB_POLY_SIZE distinct exact Python targets) once alternation is proven,
 * or transition to FB_MEGA once a 5th distinct target is observed. */
static int
call_poly_promote(_PyInstr *site, _PyFbCall *fb, const _PyFbCall *staged,
                  int cur_arm, uint32_t prev_ver, uint32_t prev_tp_ver,
                  const _PyFbCallee *prev_callee, int result)
{
    if (fb->h.state == FB_MEGA) {
        return result;
    }
    uint16_t new_handler = (result == CALL_CASE_EXACT)
        ? ROP_HANDLER_Call_Exact : ROP_HANDLER_Call_BoundExact;
    if (cur_arm == ROP_HANDLER_Call_Exact || cur_arm == ROP_HANDLER_Call_BoundExact) {
        if (!_PyFunction_IsVersionValid(prev_ver) ||
            (staged->func_version == prev_ver && new_handler == cur_arm))
        {
            return result;
        }
        _PyFbPoly *poly = fb->h.poly != 0
            ? _PyFb_PolyOf(_PySpec_FbBlock(site), &fb->h)
            : _PySpec_FbPolyAlloc(site, &fb->h, true);
        if (poly == NULL) {
            return result;
        }
        bool bounced = call_poly_contains(poly, staged->func_version, new_handler);
        if (!call_poly_upsert(poly, prev_ver, prev_tp_ver,
                              (uint16_t)cur_arm, prev_callee) ||
            !call_poly_upsert(poly, staged->func_version, staged->callable_type_version,
                              new_handler, &staged->callee))
        {
            fb->h.state = FB_MEGA;
            if (fb->h.prior == ROP_HANDLER_Call_Exact && result == CALL_CASE_EXACT) {
                return CALL_CASE_EXACT;
            }
            if (fb->h.prior == ROP_HANDLER_Call_BoundExact &&
                result == CALL_CASE_BOUND_EXACT)
            {
                return CALL_CASE_BOUND_EXACT;
            }
            set_counter(&fb->h, initial_unreachable_backoff_counter());
            (void)set_opcode(site, ROP_HANDLER_Call_Generic);
            return CALL_CASE_OTHER;
        }
        int n = call_poly_count(poly);
        /* Stay monomorphic on a one-time phase change (A -> B); promote once
         * alternation is proven (A -> B -> A) or a 3rd target appears. */
        if (n >= 3 || (n >= 2 && (bounced || new_handler == fb->h.prior))) {
            fb->h.state = FB_POLY;
            return CALL_CASE_POLY_EXACT;
        }
        return result;
    }
    if (cur_arm == ROP_HANDLER_Call_PolyExact && fb->h.poly != 0) {
        _PyFbPoly *poly = _PyFb_PolyOf(_PySpec_FbBlock(site), &fb->h);
        if (call_poly_upsert(poly, staged->func_version, staged->callable_type_version,
                             new_handler, &staged->callee))
        {
            fb->h.state = FB_POLY;
            return CALL_CASE_POLY_EXACT;
        }
        /* 5th distinct exact target: transition to megamorphic generic arm. */
        fb->h.state = FB_MEGA;
        if (fb->h.prior == ROP_HANDLER_Call_Exact && result == CALL_CASE_EXACT) {
            return CALL_CASE_EXACT;
        }
        if (fb->h.prior == ROP_HANDLER_Call_BoundExact &&
            result == CALL_CASE_BOUND_EXACT)
        {
            return CALL_CASE_BOUND_EXACT;
        }
        set_counter(&fb->h, initial_unreachable_backoff_counter());
        (void)set_opcode(site, ROP_HANDLER_Call_Generic);
        return CALL_CASE_OTHER;
    }
    if (fb->h.prior == ROP_HANDLER_Call_PolyExact && fb->h.poly != 0) {
        return CALL_CASE_POLY_EXACT;
    }
    return result;
}

int
_PyRop_ClassifyCall(_PyInstr *site, _PyFbCall *fb, PyValueBorrow fn,
                    const _PyIRWord *head)
{
    assert(site == head);
    if (is_shared_entry(&fb->h) || !PyValue_IsObject(fn)) {
        return CALL_CASE_OTHER;
    }
    int cur_arm = _PyIR_DeclaredArm(IR_HANDLER(FT_ATOMIC_LOAD_UINT64_RELAXED(*site)));
    uint32_t prev_ver = fb->func_version;
    uint32_t prev_tp_ver = fb->callable_type_version;
    _PyFbCallee prev_callee = fb->callee;
    _PyFbCall staged;
    memset(&staged, 0, sizeof(staged));
    _PyIRWord word = head[0];
    // The arguments the callee receives, a self that is present among them
    int self_slot = (word & IR_F_NO_SELF) == 0;
    int self_present = self_slot && !PyValue_IsNull(
        _PyFrame_Slots(current_frame())[_PyIR_CallOperand(head, 0)]);
    int nargs = (int)IR_C(word) - (self_slot && !self_present);
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    staged.callable_type_version = fb_type_version(Py_TYPE(callable));
    int chosen = CALL_CASE_OTHER;
    if (PyFunction_Check(callable)) {
        PyFunctionObject *func = (PyFunctionObject *)callable;
        if (call_classify_function(&staged, func, nargs, false)) {
            call_record_operands(&staged, nargs, self_slot, self_present);
            assert(_PyFunction_IsVersionValid(staged.func_version) &&
                   staged.callee.exec != NULL);
            chosen = call_poly_promote(site, fb, &staged, cur_arm,
                                       prev_ver, prev_tp_ver,
                                       &prev_callee, CALL_CASE_EXACT);
        }
        else if (call_classify_function(&staged, func, nargs, true)) {
            call_record_operands(&staged, nargs, self_slot, self_present);
            assert(_PyFunction_IsVersionValid(staged.func_version) &&
                   staged.callee.exec != NULL);
            chosen = CALL_CASE_GENERATOR;
        }
        else if (call_classify_plan(&staged, func, nargs, self_slot && !self_present)) {
            assert(_PyFunction_IsVersionValid(staged.func_version));
            chosen = _PySpec_CodeCreatesGenerator((PyCodeObject *)func->func_code)
                ? CALL_CASE_PLAN_GENERATOR : CALL_CASE_PLAN;
        }
    }
    else if (PyCFunction_CheckExact(callable)) {
        int bound = call_classify_bound(&staged, callable, nargs, self_present, word);
        chosen = bound >= 0 ? bound : call_classify_c_function(&staged, callable, nargs);
    }
    else if (Py_IS_TYPE(callable, &PyMethodDescr_Type)) {
        chosen = call_classify_descriptor(
            &staged, (PyMethodDescrObject *)callable,
            self_present ? _PyFrame_Slots(current_frame())[_PyIR_CallOperand(head, 0)]
                         : PyValue_NULL,
            nargs, word);
    }
    else if (!self_present && PyMethod_Check(callable)) {
        PyMethodObject *method = (PyMethodObject *)callable;
        PyObject *func = method->im_func;
        if (method->im_weakreflist == NULL && PyFunction_Check(func)) {
            if (call_classify_function(&staged, (PyFunctionObject *)func, nargs + 1, false)) {
                // The receiver leads; the operands follow the NULL self slot
                call_record_operands(&staged, nargs, self_slot, 0);
                assert(_PyFunction_IsVersionValid(staged.func_version) &&
                       staged.callee.exec != NULL);
                chosen = call_poly_promote(site, fb, &staged, cur_arm,
                                           prev_ver, prev_tp_ver,
                                           &prev_callee, CALL_CASE_BOUND_EXACT);
            }
            else if (call_classify_bound_general(&staged, (PyFunctionObject *)func)) {
                assert(_PyFunction_IsVersionValid(staged.func_version));
                chosen = CALL_CASE_BOUND_GENERAL;
            }
        }
    }
    else if (!self_present && PyType_Check(callable)) {
        PyTypeObject *tp = (PyTypeObject *)callable;
        if (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) {
            chosen = call_classify_builtin_class(tp, word);
        }
        else if (call_classify_class(&staged, tp, word, nargs, self_slot)) {
            assert(_PyFunction_IsVersionValid(staged.func_version) &&
                   staged.callee.exec != NULL);
            chosen = CALL_CASE_INIT;
        }
    }
    if (chosen != CALL_CASE_OTHER) {
        call_commit_fb(fb, &staged);
    }
    return chosen;
}

/* The cases of call.ClassifyLogged, in the row's declared order */
enum { LOGGED_CASE_EXACT, LOGGED_CASE_BOUND_EXACT, LOGGED_CASE_OTHER };

/* The evidence row of the path log (call.ClassifyLogged): what
 * _PyRop_ClassifyCall answers for the exact cases, without its effects.  It
 * writes fb, the recorder's scratch entry, and nothing else: no feedback of
 * the site, no version, no cache; it lowers nothing and runs no Python.  A
 * callee whose code has no executing copy is "other" (it has not run, so
 * the generic arm lowers it when the word runs). */
int
_PyRop_ClassifyCallLogged(_PyInstr *site, _PyFbCall *fb, PyValueBorrow fn,
                          const _PyIRWord *head)
{
    assert(site == head);
    (void)site;
    memset(fb, 0, sizeof(*fb));
    if (!PyValue_IsObject(fn)) {
        return LOGGED_CASE_OTHER;
    }
    _PyIRWord word = head[0];
    int self_slot = (word & IR_F_NO_SELF) == 0;
    int self_present = self_slot && !PyValue_IsNull(
        _PyFrame_Slots(current_frame())[_PyIR_CallOperand(head, 0)]);
    int nargs = (int)IR_C(word) - (self_slot && !self_present);
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    if (PyFunction_Check(callable)) {
        if (call_function_facts(fb, (PyFunctionObject *)callable, nargs, false)) {
            call_record_operands(fb, nargs, self_slot, self_present);
            return LOGGED_CASE_EXACT;
        }
        return LOGGED_CASE_OTHER;
    }
    if (self_present || !PyMethod_Check(callable)) {
        return LOGGED_CASE_OTHER;
    }
    PyMethodObject *method = (PyMethodObject *)callable;
    PyObject *func = method->im_func;
    if (method->im_weakreflist == NULL && PyFunction_Check(func) &&
        call_function_facts(fb, (PyFunctionObject *)func, nargs + 1, false)) {
        call_record_operands(fb, nargs, self_slot, 0);
        return LOGGED_CASE_BOUND_EXACT;
    }
    return LOGGED_CASE_OTHER;
}

/* The evidence row of CallKw (classify_call_kw, Python/register_ops/calls.rop):
 * the arm that the call of fn at site stands for, as the old
 * _Py_Specialize_CallKw chose a handler.  A function of the default call
 * (the standard vectorcall, an optimized signature, no PEP 523 hook, a
 * version) is plan, or generator if it creates one: CallKw.Plan and
 * CallKw.Generator bind the keywords from the plan that this fills in the
 * site's entry, and a call that the plan does not fit binds generally.  A
 * bound method of such a function is bound, and any other callable that is no
 * function and no method is nonpy.  The rest, an inline value or a bound
 * method of another callable included, is other: CallKw.Generic. */
enum { CALLKW_CASE_PLAN, CALLKW_CASE_GENERATOR, CALLKW_CASE_BOUND,
       CALLKW_CASE_NONPY, CALLKW_CASE_OTHER };

/* Whether the old specialize_py_call_kw admitted func; its version is the
 * site's func_version */
static bool
callkw_admits_function(_PyFbCall *fb, PyFunctionObject *func)
{
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (func->vectorcall != _PyFunction_Vectorcall ||
        _PySpec_FunctionSignature(code) == UNOPTIMIZED_SIGNATURE ||
        !_PySpec_PrepareFunctionExec(code))
    {
        return false;
    }
    uint32_t version = _PyFunction_GetVersionForCurrentState(func);
    if (!_PyFunction_IsVersionValid(version)) {
        return false;
    }
    fb->func_version = version;
    return true;
}

int
_PyRop_ClassifyCallKw(_PyInstr *site, _PyFbCall *fb, PyValueBorrow fn,
                      const _PyIRWord *head)
{
    assert(site == head);
    (void)site;
    if (is_shared_entry(&fb->h) || !PyValue_IsObject(fn) ||
        !_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET()))
    {
        return CALLKW_CASE_OTHER;
    }
    PyObject *callable = PyValue_AsKnownObjectBorrow(fn);
    _PyFbCall staged;
    memset(&staged, 0, sizeof(staged));
    staged.callable_type_version = fb_type_version(Py_TYPE(callable));
    int chosen = CALLKW_CASE_OTHER;
    if (_PyInterpreterState_CallsHooked(_PyInterpreterState_GET())) {
        // Plan, Generator and BoundMethod enter a frame in place
        chosen = PyMethod_Check(callable) || PyFunction_Check(callable)
            ? CALLKW_CASE_OTHER : CALLKW_CASE_NONPY;
    }
    else if (PyMethod_Check(callable)) {
        PyMethodObject *method = (PyMethodObject *)callable;
        PyObject *func = method->im_func;
        // A generator function or weakly-referenced bound method takes CallKw.Generic
        if (method->im_weakreflist == NULL &&
            PyFunction_Check(func) &&
            !_PySpec_CodeCreatesGenerator(
                (PyCodeObject *)((PyFunctionObject *)func)->func_code) &&
            callkw_admits_function(&staged, (PyFunctionObject *)func))
        {
            assert(_PyFunction_IsVersionValid(staged.func_version));
            chosen = CALLKW_CASE_BOUND;
        }
    }
    else if (!PyFunction_Check(callable)) {
        chosen = CALLKW_CASE_NONPY;
    }
    else {
        PyFunctionObject *func = (PyFunctionObject *)callable;
        if (callkw_admits_function(&staged, func)) {
            assert(_PyFunction_IsVersionValid(staged.func_version));
            PyCodeObject *code = (PyCodeObject *)func->func_code;
            _PyIRWord word = head[0];
            // The self slot of the word, which is NULL at run time for a class
            // attribute that is not a method: the arguments follow it
            int self_slot = (word & IR_F_NO_SELF) == 0;
            int self_present = self_slot && !PyValue_IsNull(
                _PyFrame_Slots(current_frame())[_PyIR_CallOperand(head, 0)]);
            int nargs = (int)IR_C(word) - 1 - self_slot;
            PyCodeObject *caller = _PyFrame_GetCode(current_frame());
            PyValueBorrow names = PyTuple_GET_VALUE(
                caller->co_consts, _PyIR_CallOperand(head, (int)IR_C(word) - 1));
            specialize_keyword_binding(func, &staged, nargs + self_present,
                                       self_slot && !self_present, names);
            chosen = _PySpec_CodeCreatesGenerator(code)
                ? CALLKW_CASE_GENERATOR : CALLKW_CASE_PLAN;
        }
    }
    if (chosen != CALLKW_CASE_OTHER) {
        call_commit_fb(fb, &staged);
    }
    return chosen;
}

/* The evidence row of CallEx (classify_call_ex): a function with the
 * standard vectorcall is py (CallEx.Py), any other object nonpy
 * (CallEx.NonPy).  The site's plan is that of the arity and the code that the
 * site sees: the call uses it for that code and arity (func_version holds the
 * code's version), and derives one for any other. */
enum { CALLEX_CASE_PY, CALLEX_CASE_NONPY, CALLEX_CASE_OTHER };

int
_PyRop_ClassifyCallEx(_PyInstr *site, _PyFbCall *fb, PyValueBorrow fn,
                      const _PyIRWord *head)
{
    assert(site == head);
    (void)site;
    if (is_shared_entry(&fb->h) || !PyValue_IsObject(fn) ||
        !_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET()))
    {
        return CALLEX_CASE_OTHER;
    }
    PyObject *func = PyValue_AsKnownObjectBorrow(fn);
    _PyFbCall staged;
    memset(&staged, 0, sizeof(staged));
    staged.callable_type_version = fb_type_version(Py_TYPE(func));
    PyObject *target = func;
    int lead = 0;
    if (PyMethod_Check(target)) {
        target = ((PyMethodObject *)target)->im_func;
        lead = 1;
    }
    PyValue args = _PyFrame_Slots(current_frame())[_PyIR_CallOperand(head, 0)];
    if (PyFunction_Check(target) && PyValue_IsObject(args) &&
        PyTuple_CheckExact(PyValue_AsKnownObjectBorrow(args)))
    {
        PyCodeObject *code = (PyCodeObject *)((PyFunctionObject *)target)->func_code;
        Py_ssize_t count = lead +
            PyTuple_GET_SIZE(PyValue_AsKnownObjectBorrow(args));
        if (count <= UINT8_MAX &&
            _PySpec_PrepareFunctionExec(code) &&
            _PyFunction_IsVersionValid(code->co_version) &&
            _PyBindPlan_Init(&staged.plan, code, (int)count, 0, lead, NULL, 0))
        {
            staged.func_version = code->co_version;
        }
    }
    int chosen = CALLEX_CASE_NONPY;
    if (Py_TYPE(func) == &PyFunction_Type &&
        ((PyFunctionObject *)func)->vectorcall == _PyFunction_Vectorcall)
    {
        // CallEx.Py enters a frame in place
        chosen = _PyInterpreterState_CallsHooked(_PyInterpreterState_GET())
            ? CALLEX_CASE_OTHER : CALLEX_CASE_PY;
    }
    if (chosen != CALLEX_CASE_OTHER) {
        call_commit_fb(fb, &staged);
    }
    return chosen;
}
