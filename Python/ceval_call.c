/* The call protocol: binding, frame push for calls, native calls, eval_vector and
 * frame clear and pop (declared in ceval_call.h) */

#include "ceval_shared.h"
#include "ceval_tail.h"
#include "pycore_borrow.h"
#include "pycore_descrobject.h"
#include "pycore_finalizer_queue.h"
#include "pycore_freelist.h"
#include "pycore_gc.h"
#include "pycore_global_objects.h"
#include "pycore_jit_method.h"
#include "pycore_methodobject.h"
#include "pycore_tuple.h"
#include "pycore_weakref.h"

extern const _PyInstr *_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR;

#if defined(__has_attribute) && __has_attribute(no_stack_protector)
#  define CALL_NO_STACK_PROTECTOR __attribute__((no_stack_protector))
#else
#  define CALL_NO_STACK_PROTECTOR
#endif


/* The pass for a call of at most IR_OPERANDS_PER_WORD operands, whose owners
 * are in a fixed array: no variable-length array, so no stack check. */
static Py_NO_INLINE CALL_NO_STACK_PROTECTOR void
call_release_small(PyValue *slots, const _PyIRWord *head, _PyIRWord word,
                   int operands, uint32_t dst)
{
    PyValue owners[IR_OPERANDS_PER_WORD + 1];
    call_release_owners(slots, head, word, operands, dst, owners);
}

/* The pass for a longer call.  The operands and the callable are at most
 * IR_FIELD_MAX + 1. */
static Py_NO_INLINE void
call_release_wide(PyValue *slots, const _PyIRWord *head, _PyIRWord word,
                  int operands, uint32_t dst)
{
    PyValue owners[operands + 1];
    call_release_owners(slots, head, word, operands, dst, owners);
}

/* The pass that call_release_pass() owes, and the one for a longer call:
 * the handlers call this one entry. */
Py_NO_INLINE void
_PyEval_call_release_rest(PyValue *slots, const _PyIRWord *head, _PyIRWord word,
                  int operands, uint32_t dst)
{
    if (operands > IR_OPERANDS_PER_WORD) {
        call_release_wide(slots, head, word, operands, dst);
        return;
    }
    call_release_small(slots, head, word, operands, dst);
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyEval_call_vector(PyThreadState *tstate, _PyInterpreterFrame *frame,
            const _PyIRWord *head, PyValueBorrow callable)
{
    return call_vector_impl(tstate, frame, head, callable, PyValue_NULL, 0);
}

/* The same for any count, across the operand words after head: count
 * operands from operand first on, four to a word. */
Py_NO_INLINE PyAPI_FUNC(void)
_PyEval_call_take_loop(PyValue *slots, const _PyIRWord *head, int first, int count,
               PyValue *dest)
{
    int w = first / IR_OPERANDS_PER_WORD;
    int s = first % IR_OPERANDS_PER_WORD;
    for (; count > 0; w++, s = 0) {
        int n = IR_OPERANDS_PER_WORD - s;
        if (n > count) {
            n = count;
        }
        _PyIRWord ops = head[1 + w];
        call_take_fields(slots, ops >> (16 + 12 * s),
                         (unsigned int)(ops >> (9 + s)), n, dest);
        dest += n;
        count -= n;
    }
}

/* The operands of the call at head that are still in their homes after a
 * failure, and the callable, are closed with the exception set aside */
Py_NO_INLINE void
_PyEval_rop_call_retire_operands(_PyInterpreterFrame *frame, const _PyIRWord *head)
{
    PyObject *exc = PyErr_GetRaisedException();
    _PyIRWord word = head[0];
    _PyEval_call_release_rest(_PyFrame_Slots(frame), head, word,
                      _PyIR_CallSlotOperands(word), UINT32_MAX);
    PyErr_SetRaisedException(exc);
}

/* The frame of a class's cached __init__ for Call.Init, called with the call
 * at head, whose callable operand is the class, a temporary: the guards
 * (obj.ClassVersion, obj.InitVersion, frame.Space) checked the class and its
 * cached __init__, which the helper counts, and it allocates the instance.
 * The instance takes the class's place in the callable's home, where
 * py.Call.InitReturned finds it, and the frame has a count of its own as its
 * first argument; the operands fill the arguments after it, a temporary moving
 * and a local counted.  On failure it has closed the operands, and the error
 * is set; the caller's unwind clears the homes that remain, the class's
 * among them. */
Py_NO_INLINE _PyInterpreterFrame *
_PyRop_PushInit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValueBorrow cls, const _PyIRWord *head)
{
    PyTypeObject *tp = (PyTypeObject *)PyValue_AsKnownObjectBorrow(cls);
    PyFunctionObject *init_func = (PyFunctionObject *)FT_ATOMIC_LOAD_PTR_ACQUIRE(
        ((PyHeapTypeObject *)tp)->_spec_cache.init);
    // Counted first: the allocation may collect, and a finalizer may
    // replace the class's __init__
    PyValue init = PyValue_DUP(PyValue_FromObjectBorrow(init_func));
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(head[0]);
    // The classification admits a temporary callable only
    assert(!(word & IR_F_LOCAL_B));
    PyValue *slots = _PyFrame_Slots(frame);
    PyValue *home = &slots[IR_B(word)];
    PyObject *self_o = PyType_GenericAlloc(tp, 0);
    if (self_o == NULL) {
        PyValue_CLOSE(init);
        // The operands close, and the class stays in its home, which the
        // caller's unwind closes
        PyValue class_owner = *home;
        *home = PyValue_NULL;
        _PyEval_rop_call_retire_operands(frame, head);
        *home = class_owner;
        return NULL;
    }
    PyValue self = PyValue_FromObjectSteal(self_o);
    // The instance's count keeps the class alive: its closing here runs no
    // deallocator
    PyValue class_owner = *home;
    *home = PyValue_DUP(self);
    PyValue_CLOSE(class_owner);
    /* The class call has no self: its operand list starts with the slot of a
     * self that was NULL at run time, which is not an argument. */
    int first = (word & IR_F_NO_SELF) ? 0 : 1;
    int nargs = (int)IR_C(word) - first;
    _PyInterpreterFrame *child = _PyFrame_PushUncheckedFrom(
        tstate, init, frame, 1 + nargs);
    child->slots[0] = self;
    call_take_operands(slots, head, first, nargs, child->slots + 1);
    return child;
}

/* Closes the temporary operands of the call at head, all but the home kept,
 * which the call's result now holds.  Every home is cleared before the first
 * value is closed, so no finalizer finds an operand still in the frame
 * (handlers81 rule 5); the values close in reverse order. */
Py_NO_INLINE void
_PyRop_SpendArgs(_PyInterpreterFrame *frame, const _PyIRWord *head,
                 const PyValue *kept)
{
    PyValue *slots = _PyFrame_Slots(frame);
    int operands = _PyIR_CallSlotOperands(head[0]);
    PyValue owners[operands + 1];
    int taken = 0;
    for (int w = 1, left = operands; left > 0;
         w++, left -= IR_OPERANDS_PER_WORD)
    {
        _PyIRWord ops = head[w];
        uint64_t homes = ops >> 16;
        int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
        for (int k = 0; k < count; k++, homes >>= 12) {
            PyValue *home = &slots[homes & IR_FIELD_MAX];
            if (home != kept && !(ops & (IR_F_LOCAL_A << k))) {
                owners[taken++] = _PyFrame_TakeHome(frame, home);
            }
        }
    }
    while (taken > 0) {
        _PyValue_XCloseDraining(owners[--taken]);
    }
}

#define SPEND_ARGS_FUNCTION(N) \
    Py_NO_INLINE void \
    _PyRop_SpendArgs##N(_PyInterpreterFrame *frame, const _PyIRWord *head, \
                        const PyValue *kept) \
    { \
        _PyRop_SpendArgsN(frame, head, kept, N); \
    }
SPEND_ARGS_FUNCTION(1)
SPEND_ARGS_FUNCTION(2)
SPEND_ARGS_FUNCTION(3)
SPEND_ARGS_FUNCTION(4)
#undef SPEND_ARGS_FUNCTION

/* The prologue of the code of a generator, coroutine or async generator that
 * _PyGen_NewCall() made and whose arguments are bound, which the first send
 * does not run: a cell for each cell variable (an argument moves into its
 * cell) and, for a generator expression, the iterator of its argument.  The
 * free variables are already in the frame.  0, or -1 with an exception set;
 * the caller then discards the object (_PyGen_DiscardCall), which still owns
 * the arguments. */
Py_NO_INLINE int
_PyEval_gen_prologue_run(PyThreadState *tstate, PyGenObject *gen, PyCodeObject *code)
{
    /* Keep the generator untracked across cell allocation and genexp
     * iter()/aiter() so gc.get_objects() cannot observe a half-initialized
     * generator.  Callers like eval_new_generator() may already have untracked
     * gen before argument binding; only re-track on success if we untracked it.
     * On failure, leave gen untracked so _PyGen_DiscardCall() discards it
     * without exposing it during frame teardown. */
    int was_tracked = _PyObject_GC_IS_TRACKED(gen);
    if (was_tracked) {
        _PyObject_GC_UNTRACK(gen);
    }
    _PyInterpreterFrame *frame = &gen->gi_iframe;
    int ncell = code->co_ncellvars;
    const char *kinds = PyBytes_AS_STRING(code->co_localspluskinds);
    for (int i = 0; ncell > 0; i++) {
        if (!(kinds[i] & CO_FAST_CELL)) {
            continue;
        }
        ncell--;
        // The slot holds the argument, or nothing for a cell variable
        PyObject *cell = PyCell_NewValue(frame->slots[i]);
        if (cell == NULL) {
            return -1;
        }
        PyValue argument = frame->slots[i];
        frame->slots[i] = PyValue_FromObjectSteal(cell);
        PyValue_XCLOSE(argument);
    }
    _PyCodeExec *exec = code->_co_exec;
    // Past the Start word, which a generator's frame never runs
    int opener = _PyIR_StartWords(exec->words) + 1;
    if ((int)exec->first_traceable > opener) {
        /* A generator expression: its code begins with RESUME, a bound
         * LocalRead of the argument and GET_ITER, or AsyncIterOpen, before its
         * RETURN_GENERATOR, and nothing executes them.  The iterator, and for GET_ITER the
         * index, are the first two slots of the stack, where the loop reads
         * them: iter() of the outermost iterable runs here, at creation, as
         * the language requires, and the code takes any iterable as its
         * argument.  Its errors are those of the call. */
        if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(
                tstate, " while creating a generator")))
        {
            return -1;
        }
        PyValue *stack = frame->slots + exec->nfixed;
        if (IR_HANDLER(exec->words[opener]) == ROP_HANDLER_AsyncIterOpen_Open) {
            // The register instruction reads the argument itself
            assert(IR_A(exec->words[opener]) == exec->nfixed);
            stack[0] = _PyEval_GetAIter(tstate, PyValue_DUP(frame->slots[0]));
        }
        else {
            // A word of IterOpen, whichever arm the site has adapted to: the
            // argument is its source and its pair is the first two slots of
            // the stack
            assert(IR_A(exec->words[opener]) == exec->nfixed);
            assert(IR_B(exec->words[opener]) == 0);
            _PyStatusValue opened = _PyRop_OpenIter(
                frame, PyValue_Borrow(frame->slots[0]), ROP_ITERMODE_ORDINARY_ITER);
            stack[0] = opened.value;
            stack[1] = opened.status == 1 ? PyValue_TagIndex(0) : PyValue_NULL;
        }
        _Py_LeaveRecursiveCallTstate(tstate);
        if (PyValue_IsNull(stack[0])) {
            return -1;
        }
    }
    if (was_tracked) {
        _PyObject_GC_TRACK(gen);
    }
    return 0;
}

/* The generator of the iterable's cached __iter__ function, made at once
 * with the iterable (a new owner of it) as its argument.  NULL, with the
 * exception set, if the generator or its prologue failed; the iterable is
 * not touched. */
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_NewIterGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow iterable)
{
    PyHeapTypeObject *ht =
        (PyHeapTypeObject *)Py_TYPE(PyValue_AsKnownObjectBorrow(iterable));
    PyFunctionObject *func = (PyFunctionObject *)ht->_spec_cache.iter;
    PyGenObject *gen = _PyGen_NewCall(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow((PyObject *)func)),
        NULL, (PyCodeObject *)func->func_code, frame);
    if (gen == NULL) {
        return PyValue_NULL;
    }
    gen->gi_iframe.slots[0] = PyValue_DUP(iterable);
    if (gen_prologue(tstate, gen, (PyCodeObject *)func->func_code) < 0) {
        _PyGen_DiscardCall(gen);
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal((PyObject *)gen);
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_NewGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue *fn, const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    PyValue generator = call_new_generator(tstate, frame, head, head[0], PyValue_Borrow(*fn),
                                           rop_call_self_state(frame, head));
    if (PyValue_IsNull(generator)) {
        _PyEval_rop_call_retire_operands(frame, head);
    }
    return generator;
}

static _PyNativeCallPublication
native_call_publication(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *next)
{
    _PyCodeExec *exec = _PyFrame_GetCode(frame)->_co_exec;
    assert(exec != NULL && frame->ir_words == exec->words);
    return (_PyNativeCallPublication){
        tstate, frame, _PyFrame_GetCode(frame),
        frame->instr_ptr - exec->words, next - exec->words,
    };
}

/* These callbacks only publish homes and the already-selected logical PC.
 * The original input owners have moved to caller-local c/s before publication. */
static void
native_call_publish_pc(void *opaque)
{
    _PyNativeCallPublication *state = opaque;
    _PyInterpreterFrame *frame = state->frame;
    assert(state->tstate->current_frame == frame);
    assert(_PyFrame_GetCode(frame) == state->code);
    _PyCodeExec *exec = state->code->_co_exec;
    assert(exec != NULL && state->current_word >= 0 &&
           state->current_word < exec->nwords);
    assert(frame->ir_words == exec->words);
    frame->instr_ptr = exec->words + state->current_word;
}

static int
native_call_finish(_PyNativeCallPublication *state, _PyNativeScope *scope,
                   PyValue *argument, PyValue *callable, _PyInstr *next)
{
    _PyNativeScope_End(scope);
    if (argument != NULL) {
        PyValue_CLEAR(*argument);
        PyValue_CLEAR(*callable);
    }
    _PyInterpreterFrame *frame = state->frame;
    if (state->tstate->current_frame != frame ||
        _PyFrame_GetCode(frame) != state->code) {
        _PyEval_value_revalidation_error("native cleanup changed the active frame");
        return -1;
    }
    /* As in value_operation_refresh, the executing copy is fixed. */
    assert(instrumentation_is_current(state->tstate, state->code));
    _PyCodeExec *exec = state->code->_co_exec;
    if (exec == NULL ||
        state->current_word < 0 || state->current_word >= exec->nwords ||
        state->next_word < 0 || state->next_word > exec->nwords) {
        /* Keep a pending call error. */
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_SystemError, "native cleanup changed executing words");
        }
        return -1;
    }
    assert(frame->ir_words == exec->words);
    assert(next == exec->words + state->next_word);
    (void)next;
    frame->instr_ptr = exec->words + state->current_word;
    return 0;
}

/* CALL_BUILTIN_O's native call, out of line (spec 3.5, R-c): the scope, its
 * result and the publication record are addressed by the runtime API and by
 * the publish callbacks, so they live in this function's own frame, not the
 * handler's.  arg is the home of the call's argument, which stays where it is
 * and is read in place.  Returns the result, which the handler publishes to
 * the call's dst, or PyValue_NULL with the error set. */
static Py_NO_INLINE PyValue
native_call_builtin_o(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *next, PyValueBorrow callable, PyValue *arg)
{
    PyObject *callable_o = PyValue_AsKnownObjectBorrow(callable);
    _PyNativeScope scope;
    PyValue pending = PyValue_NULL;
    _PyNativeCallPublication publication = native_call_publication(
        tstate, frame, next);
    int status = _PyNativeScope_Begin(
        &scope, tstate, arg, 1, 1, PyValue_NULL, NULL);
    if (status == 0) {
        status = _PyCFunction_CallScoped(&scope, callable_o, &scope.result);
    }
    if (status < 0) {
        _PyNativeResult_Abort(&scope.result, native_call_publish_pc, &publication);
        (void)native_call_finish(&publication, &scope, NULL, NULL, next);
        return PyValue_NULL;
    }
    _PyNativeResult_Publish(&scope.result, &pending,
                            native_call_publish_pc, &publication);
    if (native_call_finish(&publication, &scope, NULL, NULL, next) < 0) {
        PyValue_XCLOSE(pending);
        return PyValue_NULL;
    }
    return pending;
}

/* Call.BuiltinO's native call: the argument stays in its home and is read
 * in place; the call's next word is the publication's */
PyAPI_FUNC(PyValue)
_PyRop_CallBuiltinO(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow fn, const _PyIRWord *head)
{
    PyValue *arg = &_PyFrame_Slots(frame)[
        _PyIR_CallOperand(head, rop_call_first(frame, head))];
    return native_call_builtin_o(tstate, frame, (_PyInstr *)head + _PyIR_WordLength(head[0]),
                                 fn, arg);
}

static void
format_missing(PyThreadState *tstate, const char *kind,
               PyCodeObject *co, PyObject *names, PyObject *qualname)
{
    int err;
    Py_ssize_t len = PyList_GET_SIZE(names);
    PyObject *name_str, *comma, *tail, *tmp;

    assert(PyList_CheckExact(names));
    assert(len >= 1);
    /* Deal with the joys of natural language. */
    switch (len) {
    case 1:
        name_str = PyValue_AsKnownObjectBorrow(PyList_GET_VALUE(names, 0));
        Py_INCREF(name_str);
        break;
    case 2:
        name_str = PyUnicode_FromFormat("%U and %U",
                                        PyValue_AsKnownObjectBorrow(PyList_GET_VALUE(names, len - 2)),
                                        PyValue_AsKnownObjectBorrow(PyList_GET_VALUE(names, len - 1)));
        break;
    default:
        tail = PyUnicode_FromFormat(", %U, and %U",
                                    PyValue_AsKnownObjectBorrow(PyList_GET_VALUE(names, len - 2)),
                                    PyValue_AsKnownObjectBorrow(PyList_GET_VALUE(names, len - 1)));
        if (tail == NULL)
            return;
        /* Chop off the last two objects in the list. This shouldn't actually
           fail, but we can't be too careful. */
        err = PyList_SetSlice(names, len - 2, len, NULL);
        if (err == -1) {
            Py_DECREF(tail);
            return;
        }
        /* Stitch everything up into a nice comma-separated list. */
        comma = PyUnicode_FromString(", ");
        if (comma == NULL) {
            Py_DECREF(tail);
            return;
        }
        tmp = PyUnicode_Join(comma, names);
        Py_DECREF(comma);
        if (tmp == NULL) {
            Py_DECREF(tail);
            return;
        }
        name_str = PyUnicode_Concat(tmp, tail);
        Py_DECREF(tmp);
        Py_DECREF(tail);
        break;
    }
    if (name_str == NULL)
        return;
    _PyErr_Format(tstate, PyExc_TypeError,
                  "%U() missing %zd required %s argument%s: %U",
                  qualname,
                  len,
                  kind,
                  len == 1 ? "" : "s",
                  name_str);
    Py_DECREF(name_str);
}

static void
missing_arguments(PyThreadState *tstate, PyCodeObject *co,
                  Py_ssize_t missing, Py_ssize_t defcount,
                  PyValue *localsplus, PyObject *qualname)
{
    Py_ssize_t i, j = 0;
    Py_ssize_t start, end;
    int positional = (defcount != -1);
    const char *kind = positional ? "positional" : "keyword-only";
    PyObject *missing_names;

    /* Compute the names of the arguments that are missing. */
    missing_names = PyList_New(missing);
    if (missing_names == NULL)
        return;
    if (positional) {
        start = 0;
        end = co->co_argcount - defcount;
    }
    else {
        start = co->co_argcount;
        end = start + co->co_kwonlyargcount;
    }
    for (i = start; i < end; i++) {
        if (PyValue_IsNull(localsplus[i])) {
            PyObject *raw = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
            PyObject *name = _PyValue_Repr(PyValue_FromObjectBorrow(raw));
            if (name == NULL) {
                Py_DECREF(missing_names);
                return;
            }
            PyList_SET_VALUE(missing_names, j++, PyValue_PrepareOwned(name));
        }
    }
    assert(j == missing);
    format_missing(tstate, kind, co, missing_names, qualname);
    Py_DECREF(missing_names);
}

static void
too_many_positional(PyThreadState *tstate, PyCodeObject *co,
                    Py_ssize_t given, PyObject *defaults,
                    PyValue *localsplus, PyObject *qualname,
                    int should_suggest_missing_self)
{
    int plural;
    Py_ssize_t kwonly_given = 0;
    Py_ssize_t i;
    PyObject *sig, *kwonly_sig;
    const char *self_hint = "";
    Py_ssize_t co_argcount = co->co_argcount;

    assert((co->co_flags & CO_VARARGS) == 0);
    /* Count missing keyword-only args. */
    for (i = co_argcount; i < co_argcount + co->co_kwonlyargcount; i++) {
        if (!PyValue_IsNull(localsplus[i])) {
            kwonly_given++;
        }
    }
    Py_ssize_t defcount = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
    if (defcount) {
        Py_ssize_t atleast = co_argcount - defcount;
        plural = 1;
        sig = PyUnicode_FromFormat("from %zd to %zd", atleast, co_argcount);
    }
    else {
        plural = (co_argcount != 1);
        sig = PyUnicode_FromFormat("%zd", co_argcount);
    }
    if (sig == NULL)
        return;
    if (kwonly_given) {
        const char *format = " positional argument%s (and %zd keyword-only argument%s)";
        kwonly_sig = PyUnicode_FromFormat(format,
                                          given != 1 ? "s" : "",
                                          kwonly_given,
                                          kwonly_given != 1 ? "s" : "");
        if (kwonly_sig == NULL) {
            Py_DECREF(sig);
            return;
        }
    }
    else {
        /* This will not fail. */
        kwonly_sig = Py_GetConstant(Py_CONSTANT_EMPTY_STR);
        assert(kwonly_sig != NULL);
    }
    if (should_suggest_missing_self) {
        self_hint = ". Did you forget the 'self' parameter "
                    "in the function definition?";
    }
    _PyErr_Format(tstate, PyExc_TypeError,
                  "%U() takes %U positional argument%s but %zd%U %s given%s",
                  qualname,
                  sig,
                  plural ? "s" : "",
                  given,
                  kwonly_sig,
                  given == 1 && !kwonly_given ? "was" : "were",
                  self_hint
                );
    Py_DECREF(sig);
    Py_DECREF(kwonly_sig);
}

static int
suggest_missing_self(PyFunctionObject *func, PyCodeObject *co,
                     PyObject *first_argument, Py_ssize_t argcount)
{
    /* Missing self shows up as exactly one extra positional argument. */
    if ((co->co_argcount + 1) != argcount) {
        return 0;
    }

    if (first_argument == NULL || PyType_Check(first_argument)) {
        /* When first arg is NULL, it's not really about self.
           If it's a type object, then it's a classmethod. */
        return 0;
    }

    if (co->co_argcount > 0) {
        PyObject *first_parameter_name = _PyTuple_GET_OBJECT(co->co_localsplusnames, 0);
        /* If the receiver parameter is already declared, another hint would be misleading. */
        if (PyUnicode_CompareWithASCIIString(first_parameter_name, "self") == 0 ||
            PyUnicode_CompareWithASCIIString(first_parameter_name, "cls") == 0)
        {
            return 0;
        }
    }
    /* If the current function matches on the type, it's likely worth adding the hint. */
    PyTypeObject *self_cls = Py_TYPE(first_argument);
    PyObject *possibly_current_function = _PyType_LookupRef(self_cls, co->co_name);
    int res = possibly_current_function == (PyObject *)func;
    Py_XDECREF(possibly_current_function);
    return res;
}

static int
positional_only_passed_as_keyword(PyThreadState *tstate, PyCodeObject *co,
                                  Py_ssize_t kwcount, PyObject* kwnames,
                                  PyFunctionObject *func)
{
    int posonly_conflicts = 0;
    PyObject* posonly_names = PyList_New(0);
    if (posonly_names == NULL) {
        goto fail;
    }
    for(int k=0; k < co->co_posonlyargcount; k++){
        PyObject* posonly_name = _PyTuple_GET_OBJECT(co->co_localsplusnames, k);

        for (int k2=0; k2<kwcount; k2++){
            /* Compare the pointers first and fallback to PyObject_RichCompareBool*/
            PyValueBorrow kwvalue = PyTuple_GET_VALUE(kwnames, k2);
            if (!PyValue_IsObject(kwvalue)) {
                continue;
            }
            PyObject* kwname = PyValue_AsKnownObjectBorrow(kwvalue);
            if (kwname == posonly_name){
                if(_PyList_AppendValue((PyListObject *)posonly_names, PyValue_FromObjectBorrow(kwname)) != 0) {
                    goto fail;
                }
                posonly_conflicts++;
                continue;
            }

            int cmp = _PyValue_RichCompareBool(PyValue_FromObjectBorrow(posonly_name), PyValue_FromObjectBorrow(kwname), Py_EQ);

            if ( cmp > 0) {
                if(_PyList_AppendValue((PyListObject *)posonly_names, PyValue_FromObjectBorrow(kwname)) != 0) {
                    goto fail;
                }
                posonly_conflicts++;
            } else if (cmp < 0) {
                goto fail;
            }

        }
    }
    if (posonly_conflicts) {
        PyObject* comma = PyUnicode_FromString(", ");
        if (comma == NULL) {
            goto fail;
        }
        PyObject* error_names = PyUnicode_Join(comma, posonly_names);
        Py_DECREF(comma);
        if (error_names == NULL) {
            goto fail;
        }
        _PyErr_Format(tstate, PyExc_TypeError,
                      "%U() got some positional-only arguments passed"
                      " as keyword arguments: '%U'",
                      FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname),
                      error_names);
        Py_DECREF(error_names);
        goto fail;
    }

    Py_DECREF(posonly_names);
    return 0;

fail:
    Py_XDECREF(posonly_names);
    return 1;

}

static int
initialize_locals(PyThreadState *tstate, PyFunctionObject *func, PyCodeObject *co,
    PyValue *localsplus, PyValue const *args,
    Py_ssize_t argcount, PyObject *kwnames)
{
    const Py_ssize_t total_args = co->co_argcount + co->co_kwonlyargcount;
    /* Create a dictionary for keyword parameters (**kwags) */
    PyObject *kwdict;
    Py_ssize_t i;
    PyObject *first_argument = NULL;
    if (co->co_flags & CO_VARKEYWORDS) {
        kwdict = PyDict_New();
        if (kwdict == NULL) {
            goto fail_pre_positional;
        }
        i = total_args;
        if (co->co_flags & CO_VARARGS) {
            i++;
        }
        assert(PyValue_IsNull(localsplus[i]));
        localsplus[i] = PyValue_FromObjectSteal(kwdict);
    }
    else {
        kwdict = NULL;
    }

    /* For the missing self hint, which an int or float never gets: its type
       has no Python methods. */
    if (argcount > co->co_argcount && !(co->co_flags & CO_VARARGS)
        && !PyValue_IsInline(args[0]))
    {
        first_argument = PyValue_AsPyObjectNew(args[0]);
    }

    /* Copy all positional arguments into local variables */
    Py_ssize_t j, n;
    if (argcount > co->co_argcount) {
        n = co->co_argcount;
    }
    else {
        n = argcount;
    }
    for (j = 0; j < n; j++) {
        assert(PyValue_IsNull(localsplus[j]));
        localsplus[j] = args[j];
        _PyValue_CheckHome(localsplus[j]);
    }

    /* Pack other positional arguments into the *args argument */
    if (co->co_flags & CO_VARARGS) {
        PyObject *u = NULL;
        if (argcount == n) {
            u = (PyObject *)&_Py_SINGLETON(tuple_empty);
        }
        else {
            u = _PyTuple_FromValueStealOnSuccess(args + n, argcount - n);
            if (u == NULL) {
                for (Py_ssize_t i = n; i < argcount; i++) {
                    PyValue_CLOSE(args[i]);
                }
            }
        }
        if (u == NULL) {
            goto fail_post_positional;
        }
        assert(PyValue_IsNull(localsplus[total_args]));
        localsplus[total_args] = PyValue_FromObjectSteal(u);
    }
    else if (argcount > n) {
        /* Too many positional args. Error is reported later */
        for (j = n; j < argcount; j++) {
            PyValue_CLOSE(args[j]);
        }
    }

    /* Handle keyword arguments */
    if (kwnames != NULL) {
        Py_ssize_t kwcount = PyTuple_GET_SIZE(kwnames);
        PyValue *co_varnames = ((PyTupleObject *)(co->co_localsplusnames))->ob_item;
        for (i = 0; i < kwcount; i++) {
            PyValueBorrow keyword_value = PyTuple_GET_VALUE(kwnames, i);
            PyObject *keyword = PyValue_IsObject(keyword_value)
                ? PyValue_AsKnownObjectBorrow(keyword_value) : NULL;
            // a move: closed or stored below
            PyValue value_value = args[i+argcount];
            Py_ssize_t j;

            if (keyword == NULL || !PyUnicode_Check(keyword)) {
                _PyErr_Format(tstate, PyExc_TypeError,
                              "%U() keywords must be strings",
                              FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname));
                goto kw_fail;
            }

            /* Speed hack: do raw pointer compares. As names are
            normally interned this should almost always hit. */
            for (j = co->co_posonlyargcount; j < total_args; j++) {
                if (PyValue_Is(co_varnames[j], keyword_value)) {
                    goto kw_found;
                }
            }

            /* Slow fallback, just in case.  Two distinct interned exact
             * strings can never compare equal, so skip RichCompareBool for
             * interned **kwargs keys against interned parameter names. */
            int kw_interned = (PyUnicode_CheckExact(keyword) &&
                               PyUnicode_CHECK_INTERNED(keyword));
            for (j = co->co_posonlyargcount; j < total_args; j++) {
                PyObject *varname = PyValue_AsKnownObjectBorrow(co_varnames[j]);
                if (kw_interned && PyUnicode_CHECK_INTERNED(varname)) {
                    continue;
                }
                int cmp = _PyValue_RichCompareBool(PyValue_FromObjectBorrow(keyword), PyValue_FromObjectBorrow(varname), Py_EQ);
                if (cmp > 0) {
                    goto kw_found;
                }
                else if (cmp < 0) {
                    goto kw_fail;
                }
            }

            assert(j >= total_args);
            if (kwdict == NULL) {

                if (co->co_posonlyargcount
                    && positional_only_passed_as_keyword(tstate, co,
                                                        kwcount, kwnames,
                                                        func))
                {
                    goto kw_fail;
                }

                PyObject* suggestion_keyword = NULL;
                if (total_args > co->co_posonlyargcount) {
                    PyObject* possible_keywords = PyList_New(total_args - co->co_posonlyargcount);

                    if (!possible_keywords) {
                        PyErr_Clear();
                    } else {
                        for (Py_ssize_t k = co->co_posonlyargcount; k < total_args; k++) {
                            PyList_SET_VALUE(possible_keywords, k - co->co_posonlyargcount,
                                             PyValue_XDUP(co_varnames[k]));
                        }

                        suggestion_keyword = _Py_CalculateSuggestions(possible_keywords, keyword);
                        Py_DECREF(possible_keywords);
                    }
                }

                PyObject *qualname = FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname);
                if (suggestion_keyword) {
                    _PyErr_Format(tstate, PyExc_TypeError,
                                "%U() got an unexpected keyword argument '%S'. Did you mean '%S'?",
                                qualname, keyword, suggestion_keyword);
                    Py_DECREF(suggestion_keyword);
                } else {
                    _PyErr_Format(tstate, PyExc_TypeError,
                                "%U() got an unexpected keyword argument '%S'",
                                qualname, keyword);
                }

                goto kw_fail;
            }

            int err = _PyDict_SetValue((PyDictObject *)kwdict, PyValue_FromObjectBorrow(keyword),
                                      value_value);
            if (err == -1) {
                goto kw_fail;
            }
            PyValue_CLOSE(value_value);
            continue;

        kw_fail:
            for (;i < kwcount; i++) {
                PyValue_CLOSE(args[i+argcount]);
            }
            goto fail_post_args;

        kw_found:
            if (!PyValue_IsNull(localsplus[j])) {
                _PyErr_Format(tstate, PyExc_TypeError,
                              "%U() got multiple values for argument '%S'",
                              FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname),
                              keyword);
                goto kw_fail;
            }
            localsplus[j] = value_value;
            _PyValue_CheckHome(localsplus[j]);
        }
    }

    /* Check the number of positional arguments */
    if ((argcount > co->co_argcount) && !(co->co_flags & CO_VARARGS)) {
        int missing_self_hint = suggest_missing_self(func, co, first_argument, argcount);
        too_many_positional(tstate, co, argcount, func->func_defaults, localsplus,
                            FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname),
                            missing_self_hint);
        goto fail_post_args;
    }

    /* Add missing positional arguments (copy default values from defs) */
    if (argcount < co->co_argcount) {
        Py_ssize_t defcount = func->func_defaults == NULL ? 0 : PyTuple_GET_SIZE(func->func_defaults);
        Py_ssize_t m = co->co_argcount - defcount;
        Py_ssize_t missing = 0;
        for (i = argcount; i < m; i++) {
            if (PyValue_IsNull(localsplus[i])) {
                missing++;
            }
        }
        if (missing) {
            missing_arguments(tstate, co, missing, defcount, localsplus,
                              FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname));
            goto fail_post_args;
        }
        if (n > m)
            i = n - m;
        else
            i = 0;
        if (defcount) {
            PyValue *defs = _PyTuple_ITEMS(func->func_defaults);
            for (; i < defcount; i++) {
                if (PyValue_IsNull(localsplus[m+i])) {
                    localsplus[m+i] = PyValue_XDUP(defs[i]);
                    _PyValue_CheckHome(localsplus[m+i]);
                }
            }
        }
    }

    /* Add missing keyword arguments (copy default values from kwdefs) */
    if (co->co_kwonlyargcount > 0) {
        Py_ssize_t missing = 0;
        for (i = co->co_argcount; i < total_args; i++) {
            if (!PyValue_IsNull(localsplus[i]))
                continue;
            PyObject *varname = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
            if (func->func_kwdefaults != NULL) {
                /* A stored key's __eq__ can replace __kwdefaults__; the
                 * lookup borrows its dictionary, so pin it here. */
                PyObject *kwdefs = Py_NewRef(func->func_kwdefaults);
                PyValue def;
                /* Public entry: PyEval_EvalCodeEx() stores its kwdefs
                 * argument unchecked, and a non-dict raises SystemError. */
                int found = PyDict_GetValue(kwdefs,
                                            PyValue_FromObjectBorrow(varname),
                                            &def);
                Py_DECREF(kwdefs);
                if (found < 0) {
                    goto fail_post_args;
                }
                if (found > 0) {
                    localsplus[i] = def;
                    continue;
                }
            }
            missing++;
        }
        if (missing) {
            missing_arguments(tstate, co, missing, -1, localsplus,
                              FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname));
            goto fail_post_args;
        }
    }
    Py_XDECREF(first_argument);
    return 0;

fail_pre_positional:
    for (j = 0; j < argcount; j++) {
        PyValue_CLOSE(args[j]);
    }
    /* fall through */
fail_post_positional:
    if (kwnames) {
        Py_ssize_t kwcount = PyTuple_GET_SIZE(kwnames);
        for (j = argcount; j < argcount+kwcount; j++) {
            PyValue_CLOSE(args[j]);
        }
    }
    /* fall through */
fail_post_args:
    Py_XDECREF(first_argument);
    return -1;
}

static PyValue
clear_thread_frame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValue result)
{
    return retire_thread_frame(tstate, frame, result,
                               (int)_PyFrame_Exec(frame)->nfixed);
}

static PyValue
clear_gen_frame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValue result)
{
    assert(frame->owner == FRAME_OWNED_BY_GENERATOR);
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
    FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_CLEARED);
    assert(tstate->exc_info == &gen->gi_exc_state);
    tstate->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    frame->previous = NULL;
    assert(frame->frame_obj == NULL || frame->frame_obj->f_frame == frame);
    _PyFrame_ClearGenerator(gen, _PyFrame_NumSlots(frame));
    // No escaping call may follow this store before evaluator return.
    ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_RETURN;
    return result;
}

void
_PyEval_clear_error_frame(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);
    if (frame->owner == FRAME_OWNED_BY_THREAD) {
        (void)clear_thread_frame(tstate, frame, PyValue_NULL);
        return;
    }
    assert(frame->owner == FRAME_OWNED_BY_GENERATOR);
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
    FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_CLEARED);
    assert(tstate->exc_info == &gen->gi_exc_state);
    tstate->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    frame->previous = NULL;
    _PyFrame_ClearGenerator(gen, (int)_PyFrame_Exec(frame)->nfixed);
    ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_RETURN;
}

PyValue
_PyEval_frame_clear_and_pop(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue result)
{
    // By this point, tstate->current_frame is already set to the parent frame.
    _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);
    if (frame->owner == FRAME_OWNED_BY_THREAD) {
        return clear_thread_frame(tstate, frame, result);
    }
    return clear_gen_frame(tstate, frame, result);
}

PyValue
_PyEval_FrameClearAndPopWithResult(PyThreadState *tstate,
                                  _PyInterpreterFrame *frame, PyValue result)
{
    assert(!PyValue_IsNull(result));
    return _PyEval_frame_clear_and_pop(tstate, frame, result);
}

Py_NO_INLINE PyValue
_PyEval_FrameClearAndPopGeneralWithResult(PyThreadState *tstate,
                                         _PyInterpreterFrame *frame,
                                         PyValue result)
{
    assert(!PyValue_IsNull(result));
    if (frame->owner != FRAME_OWNED_BY_THREAD) {
        return _PyEval_frame_clear_and_pop(tstate, frame, result);
    }
    _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);
    return retire_thread_frame(tstate, frame, result, _PyFrame_NumSlots(frame));
}

void
_PyEval_FrameClearAndPop(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    (void)_PyEval_frame_clear_and_pop(tstate, frame, PyValue_NULL);
}

void
_PyEval_FrameClearGeneratorNoDrain(PyThreadState *tstate,
                                   _PyInterpreterFrame *frame)
{
    _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);
    assert(frame->owner == FRAME_OWNED_BY_GENERATOR);
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
    FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_CLEARED);
    assert(tstate->exc_info == &gen->gi_exc_state);
    tstate->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    frame->previous = NULL;
    assert(frame->frame_obj == NULL || frame->frame_obj->f_frame == frame);
    _PyFrame_ClearGeneratorNoDrain(gen, _PyFrame_NumSlots(frame));
    ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_RETURN;
}

static void
bound_close_arguments(PyObject *locals, PyValue *args, size_t argcount,
                      PyObject *kwnames)
{
    Py_XDECREF(locals);
    size_t total = argcount +
        (kwnames == NULL ? 0 : (size_t)PyTuple_GET_SIZE(kwnames));
    for (size_t i = 0; i < total; i++) {
        PyValue_CLOSE(args[i]);
    }
}

/* The generator of a call of the generator function func with the given
 * arguments: the object is created first, the arguments are bound into its
 * frame and then its prologue runs.  Consumes func, locals and the arguments
 * on both outcomes. */
static PyGenObject *
eval_new_generator(PyThreadState *tstate, PyValue func, PyObject *locals,
                   PyValue *args, size_t argcount, PyObject *kwnames,
                   PyCodeObject *code)
{
    PyFunctionObject *func_obj =
        (PyFunctionObject *)PyValue_AsKnownObjectBorrow(func);
    CALL_STAT_INC(frames_pushed);
    PyGenObject *gen = _PyGen_NewCall(tstate, func, locals, code,
                                      tstate->current_frame);
    if (gen == NULL) {
        bound_close_arguments(NULL, args, argcount, kwnames);
        return NULL;
    }
    /* Keep the generator untracked until argument binding and prologue
     * succeed so gc.get_objects() during keyword matching or genexp iter()
     * cannot observe a half-bound generator. */
    _PyObject_GC_UNTRACK(gen);
    if (initialize_locals(tstate, func_obj, code, gen->gi_iframe.slots, args,
                          argcount, kwnames))
    {
        _PyGen_DiscardCall(gen);
        return NULL;
    }
    int cur_depth = _PyThreadState_FrameDepth(tstate);
    if (Py_UNLIKELY(cur_depth >= tstate->py_recursion_limit &&
                    _Py_CheckRecursiveCallPy(tstate, cur_depth + 1) < 0))
    {
        _PyGen_DiscardCall(gen);
        return NULL;
    }
    if (gen_prologue(tstate, gen, code) < 0) {
        _PyGen_DiscardCall(gen);
        return NULL;
    }
    _PyObject_GC_TRACK(gen);
    return gen;
}

/* The binding of every call of a Python function that has no plan of its
 * own: code is independently pinned through preparation and binding.
 * Consumes func, locals and args, but never reselects the function's mutable
 * code.  A generator function's call creates its generator here, the one
 * place that does for the calls that bind generally. */
static _PyBound
eval_frame_push_and_init_code(PyThreadState *tstate, PyValue func,
                        PyObject *locals, PyValue *args,
                        size_t argcount, PyObject *kwnames,
                        _PyInterpreterFrame *previous, PyCodeObject *code)
{
    PyFunctionObject *func_obj = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(func);
    CALL_STAT_INC(frames_pushed);
    const _PyCodeExec *exec = (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
    if (exec == NULL) {
        exec = _PyCode_GetExec(code);
        if (exec == NULL) {
            goto fail;
        }
    }
    else if (Py_UNLIKELY((exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0)) {
        exec = _PyCode_TryUpgradeToOpt(tstate->interp, code);
    }
    if (code_creates_generator(code)) {
        return (_PyBound){NULL, eval_new_generator(
            tstate, func, locals, args, argcount, kwnames, code)};
    }
    _PyCode_BeginPendingExec((_PyCodeExec *)exec);
    _PyInterpreterFrame *frame = _PyThreadState_PushFrame(tstate, code->co_framesize);
    if (frame == NULL) {
        _PyCode_EndPendingExec((_PyCodeExec *)exec);
        PyErr_NoMemory();
        goto fail;
    }
    if (_PyFrame_InitEntryOwningCode(frame, previous, func, locals, exec) < 0)
    {
        bound_close_arguments(NULL, args, argcount, kwnames);
        assert(frame->owner == FRAME_OWNED_BY_THREAD);
        _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);
        (void)clear_thread_frame(tstate, frame, PyValue_NULL);
        _PyCode_EndPendingExec((_PyCodeExec *)exec);
        return (_PyBound){NULL, NULL};
    }
    if (initialize_locals(tstate, func_obj, code, frame->slots, args, argcount, kwnames)) {
        assert(frame->owner == FRAME_OWNED_BY_THREAD);
        _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);
        (void)clear_thread_frame(tstate, frame, PyValue_NULL);
        _PyCode_EndPendingExec((_PyCodeExec *)exec);
        return (_PyBound){NULL, NULL};
    }
    _PyCode_EndPendingExec((_PyCodeExec *)exec);
    return (_PyBound){frame, NULL};
fail:
    /* Consume the references */
    PyValue_CLOSE(func);
    bound_close_arguments(locals, args, argcount, kwnames);
    return (_PyBound){NULL, NULL};
}

static _PyBound
eval_frame_push_and_init_ex_code(PyThreadState *tstate, PyValue func,
    PyObject *locals, Py_ssize_t nargs, PyObject *callargs, PyObject *kwargs,
    _PyInterpreterFrame *previous, PyCodeObject *code)
{
    bool has_dict = (kwargs != NULL && PyDict_GET_SIZE(kwargs) > 0);
    PyObject *kwnames = NULL;
    PyValue *newargs = NULL;
    PyObject *const *object_array = NULL;
    PyValue stack_array[16] = {0};
    Py_ssize_t total = nargs;
    _PyBound bound = {NULL, NULL};
    /* The positional objects for _PyStack_UnpackDict() live in this scope. */
    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
    if (has_dict) {
        PyObject *const *positionals = _PyBorrow_TupleItems(callargs, nargs);
        if (positionals == NULL) {
            goto fail_func;
        }
        object_array = _PyStack_UnpackDict(tstate, positionals, nargs, kwargs, &kwnames);
        if (object_array == NULL) {
            goto fail_func;
        }
        total += PyTuple_GET_SIZE(kwnames);
    }
    if (total <= (Py_ssize_t)Py_ARRAY_LENGTH(stack_array)) {
        newargs = stack_array;
    }
    else {
        newargs = PyMem_Malloc(sizeof(PyValue) * total);
        if (newargs == NULL) {
            PyErr_NoMemory();
            goto fail_func;
        }
    }
    /* Object views stay owned until the complete new frame is published.
     * Never overlay object pointers with value bits in the same array. */
    for (Py_ssize_t i = 0; i < total; i++) {
        PyValueBorrow borrowed = has_dict ? PyValue_FromObjectBorrow(object_array[i])
                                    : PyTuple_GET_VALUE(callargs, i);
        newargs[i] = PyValue_XDUP(borrowed);
    }
    bound = eval_frame_push_and_init_code(
        tstate, func, locals,
        newargs, nargs, kwnames, previous, code
    );
    if (bound.frame != NULL) {
        _PyCode_BeginPendingExec((_PyCodeExec *)bound.frame->ir_words - 1);
    }
    goto done;
fail_func:
    PyValue_CLOSE(func);
    Py_XDECREF(locals);
done:
    if (object_array != NULL) {
        _PyStack_UnpackDict_Free(object_array, nargs, kwnames);
    }
    _PyBorrowScope_Exit(tstate, mark);
    if (newargs != NULL && newargs != stack_array) {
        PyMem_Free(newargs);
    }
    Py_DECREF(callargs);
    Py_XDECREF(kwargs);
    if (bound.frame != NULL) {
        _PyCode_EndPendingExec((_PyCodeExec *)bound.frame->ir_words - 1);
    }
    return bound;
}

/* The CALL event, before the call runs.  The callback can run Python. */
_Py_COLD_FUNCTION int
_PyEval_call_monitor(PyThreadState *tstate, _PyInterpreterFrame *frame,
             _PyInstr *head, PyValueBorrow callable, PyValue first)
{
    int status = _Py_call_instrumentation_2args(
        tstate, PY_MONITORING_EVENT_CALL, frame, head, callable,
        PyValue_IsNull(first) ? borrowed_word(&_PyInstrumentation_MISSING)
                              : first);
    if (call_refresh(tstate, frame, head) < 0) {
        return -1;
    }
    return status < 0 ? -1 : 0;
}

/* The C_RETURN or C_RAISE event of a call that ran native code.  failed: the
 * call raised.  Returns whether it failed, which a callback that raises in
 * C_RETURN makes true. */
static _Py_COLD_FUNCTION int
call_monitor_result(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *head, PyValueBorrow callable, PyValue first,
                    int failed)
{
    PyValue argument = PyValue_IsNull(first)
        ? borrowed_word(&_PyInstrumentation_MISSING) : first;
    if (failed) {
        _Py_call_instrumentation_exc2(
            tstate, PY_MONITORING_EVENT_C_RAISE, frame, head, callable,
            argument);
        return 1;
    }
    return _Py_call_instrumentation_2args(
        tstate, PY_MONITORING_EVENT_C_RETURN, frame, head, callable,
        argument) < 0;
}

/* Release what the binding below prepared before it pushed anything: the
 * __kwdefaults__ values that kwonly_mask names, and the *args tuple. */
Py_NO_INLINE void
_PyEval_call_bind_discard(PyValue *kwdefaults, unsigned int kwonly_mask,
                  PyObject *extras, PyObject *kwargs)
{
    for (unsigned int bits = kwonly_mask; bits; bits &= bits - 1) {
        PyValue_XCLOSE(kwdefaults[__builtin_ctz(bits)]);
    }
    Py_XDECREF(extras);
    Py_XDECREF(kwargs);
}

/* The keyword-only parameters that no keyword fills (kwonly_mask) take their
 * __kwdefaults__ entry, each looked up as an owner in kwdefaults.  The
 * dictionary is mutable: it is read here, as long as a lookup cannot run
 * Python (an exact dict whose keys are all str).  Returns 0, with nothing
 * held, for anything else, and for a missing entry, which the general binder
 * reports.  The rare shapes of the binding live in the noinline functions
 * here, so that the common call carries none of their state. */
Py_NO_INLINE int
_PyEval_call_bind_kwdefaults(PyFunctionObject *func, PyCodeObject *code,
                     unsigned int kwonly_mask, PyValue *kwdefaults)
{
    PyObject *kwdefs = func->func_kwdefaults;
    if (kwdefs == NULL || !PyDict_CheckExact(kwdefs) ||
        !DK_IS_UNICODE(((PyDictObject *)kwdefs)->ma_keys)) {
        return 0;
    }
    int argcount = code->co_argcount;
    for (unsigned int bits = kwonly_mask; bits; bits &= bits - 1) {
        int j = __builtin_ctz(bits);
        /* Parameter names are interned, and their hash is cached. */
        PyObject *name = _PyTuple_GET_OBJECT(code->co_localsplusnames,
                                             argcount + j);
        if (PyUnstable_Unicode_GET_CACHED_HASH(name) == -1 ||
            !_PyDict_GetUnicodeValue((PyDictObject *)kwdefs, name,
                                     &kwdefaults[j])) {
            _PyEval_call_bind_discard(kwdefaults, bits ^ kwonly_mask, NULL, NULL);
            return 0;
        }
    }
    return 1;
}

/* The *args tuple of the extra positional arguments (filled is how many
 * the named parameters take).  The operands stay in their homes; it has
 * counts of its own.  NULL with the error set on failure. */
Py_NO_INLINE PyObject *
_PyEval_call_bind_extras(PyValue *slots, _PyInstr *head, PyObject *tuple, int skip,
                 int filled, int lead, int extras)
{
    PyValue gathered[CALL_BIND_EXTRAS_MAX];
    for (int i = 0; i < extras; i++) {
        gathered[i] = tuple != NULL
            ? _PyTuple_ITEMS(tuple)[filled + i - lead]
            : slots[_PyIR_CallOperand(head, skip + filled + i - lead)];
    }
    return _PyTuple_FromValueArray(gathered, extras);
}

/* The **kwargs dictionary of the keywords that the plan routes to it
 * (destinations is NULL for a call without keywords); the dictionary takes
 * counts of its own, and the operands stay in their homes.  NULL with the
 * error set on failure. */
Py_NO_INLINE PyObject *
_PyEval_call_bind_kwargs(_PyInterpreterFrame *frame, PyValue *slots, _PyInstr *head,
                 _PyIRWord word, int skip, int lead, int positional,
                 int kwcount, const uint16_t *destinations)
{
    PyValue keys[_Py_CALL_BIND_KEYWORD_CAPACITY];
    PyValue values[_Py_CALL_BIND_KEYWORD_CAPACITY];
    int count = 0;
    if (kwcount > 0) {
        PyCodeObject *caller_co = _PyFrame_GetCode(frame);
        PyObject *names = PyValue_AsKnownObjectBorrow(PyTuple_GET_VALUE(
            caller_co->co_consts,
            _PyIR_CallKwConstIndex(caller_co, head)));
        for (int i = 0; i < kwcount; i++) {
            if (destinations[i] == _Py_CALL_BIND_TO_KWARGS) {
                keys[count] = _PyTuple_ITEMS(names)[i];
                values[count] = slots[_PyIR_CallOperand(
                    head, skip + positional + i - lead)];
                count++;
            }
        }
    }
    return _PyDict_FromValueItems(keys, 1, values, 1, count);
}

/* Move the operands that the child's named parameters do not take: those of
 * the *args tuple (the tuple has counts of its own, so they are released)
 * and the keywords, to their parameters or, for **kwargs, released. */
Py_NO_INLINE void
_PyEval_call_bind_take_rest(PyValue *slots, _PyInstr *head, int skip, int lead,
                    int filled, int extras, int positional, int kwcount,
                    const uint16_t *destinations, PyValue *base)
{
    PyValue taken[CALL_BIND_EXTRAS_MAX];
    call_take_operands(slots, head, skip + filled - lead, extras, taken);
    for (int i = 0; i < extras; i++) {
        PyValue_CLOSE(taken[i]);
    }
    for (int i = 0; i < kwcount; i++) {
        PyValue value;
        int slot = destinations[i];
        call_take_operands(slots, head, skip + positional - lead + i, 1,
                           slot == _Py_CALL_BIND_TO_KWARGS ? &value : &base[slot]);
        if (slot == _Py_CALL_BIND_TO_KWARGS) {
            PyValue_CLOSE(value);
        }
    }
}

/* Decide where each item of dict goes, for a call of code whose first
 * filled parameters positional arguments fill.  Returns 0, having changed
 * nothing, when the generic binder must take the call: a dict that is not
 * exact, too many items, a key that is not an exact str (comparing it
 * could run Python), a name that two arguments give, and a name that no
 * parameter has when there is no **kwargs: it reports each error with its
 * message.  Parameter names are interned, so most keys match by identity;
 * the rest are compared as strings, which runs nothing. */
/* Fallback for call_bind_dict_destinations() when dict is split-table or has
 * general (non-unicode-only) keys. Kept out-of-line so the common combined
 * unicode dict path has no stack-addressed locals or stack canary. */
static Py_NO_INLINE int
call_bind_dict_destinations_slow(PyCodeObject *code, int filled, PyObject *dict,
                                 _CallDict *items)
{
    int total = code->co_argcount + code->co_kwonlyargcount;
    int first = code->co_posonlyargcount;
    const PyValue *varnames = _PyTuple_ITEMS(code->co_localsplusnames);
    int count = 0;
    Py_ssize_t position = 0;
    PyValueBorrow key, value;
    while (_PyDict_NextBorrowed(dict, &position, &key, &value)) {
        if (!PyValue_IsObject(key)) {
            return 0;
        }
        PyObject *name = PyValue_AsKnownObjectBorrow(key);
        if (!PyUnicode_CheckExact(name)) {
            return 0;
        }
        int slot = first;
        while (slot < total &&
               _PyValue_AsKnownObjectBorrowPointer(varnames[slot]) != name)
        {
            slot++;
        }
        if (slot == total) {
            for (slot = first; slot < total; slot++) {
                if (_PyUnicode_Equal(
                        _PyValue_AsKnownObjectBorrowPointer(varnames[slot]),
                        name))
                {
                    break;
                }
            }
        }
        if (slot == total) {
            if (!(code->co_flags & CO_VARKEYWORDS)) {
                return 0;
            }
            slot = _Py_CALL_BIND_TO_KWARGS;
        }
        else if (slot < filled) {
            return 0;
        }
        items->dests[count] = (uint16_t)slot;
        items->keys[count] = key;
        items->values[count] = value;
        count++;
    }
    items->count = count;
    return 1;
}

static Py_NO_INLINE CALL_NO_STACK_PROTECTOR int
call_bind_dict_destinations(PyCodeObject *code, int filled, PyObject *dict,
                            _CallDict *items)
{
    if (Py_UNLIKELY(!PyDict_CheckExact(dict))) {
        return 0;
    }
    Py_ssize_t used = PyDict_GET_SIZE(dict);
    if (Py_UNLIKELY(used > CALL_BIND_DICT_MAX)) {
        return 0;
    }
    if (used == 0) {
        items->count = 0;
        return 1;
    }
#ifndef Py_GIL_DISABLED
    PyDictObject *mp = (PyDictObject *)dict;
    PyDictKeysObject *dk = mp->ma_keys;
    if (!Py_UNLIKELY(mp->ma_values != NULL || dk->dk_kind != DICT_KEYS_UNICODE)) {
        PyDictUnicodeEntry *ep = DK_UNICODE_ENTRIES(dk);
        Py_ssize_t nentries = dk->dk_nentries;
        int total = code->co_argcount + code->co_kwonlyargcount;
        int first = code->co_posonlyargcount;
        int has_varkw = (code->co_flags & CO_VARKEYWORDS) != 0;
        if (first >= total) {
            if (!has_varkw) {
                return 0;
            }
            if (used == 1 && nentries == 1) {
                assert(!PyValue_IsNull(ep[0].me_value));
                items->dests[0] = _Py_CALL_BIND_TO_KWARGS;
                items->keys[0] = _PyValue_PointerBorrow(ep[0].me_key);
                items->values[0] = PyValue_Borrow(ep[0].me_value);
                items->count = 1;
                return 1;
            }
            if (nentries == used) {
                for (Py_ssize_t i = 0; i < used; i++) {
                    assert(!PyValue_IsNull(ep[i].me_value));
                    items->dests[i] = _Py_CALL_BIND_TO_KWARGS;
                    items->keys[i] = _PyValue_PointerBorrow(ep[i].me_key);
                    items->values[i] = PyValue_Borrow(ep[i].me_value);
                }
                items->count = (int)used;
                return 1;
            }
            int count = 0;
            for (Py_ssize_t i = 0; i < nentries; i++) {
                PyValue value = ep[i].me_value;
                if (PyValue_IsNull(value)) {
                    continue;
                }
                items->dests[count] = _Py_CALL_BIND_TO_KWARGS;
                items->keys[count] = _PyValue_PointerBorrow(ep[i].me_key);
                items->values[count] = PyValue_Borrow(value);
                if (++count == used) {
                    break;
                }
            }
            items->count = count;
            return 1;
        }
        const PyValue *varnames = _PyTuple_ITEMS(code->co_localsplusnames);
        if (used == 1 && nentries == 1) {
            PyValue value = ep[0].me_value;
            PyObject *name = ep[0].me_key;
            assert(!PyValue_IsNull(value) && name != NULL &&
                   PyUnicode_CheckExact(name));
            PyValueBorrow name_val = _PyValue_PointerBorrow(name);
            int slot = first;
            while (slot < total && !PyValue_Is(varnames[slot], name_val)) {
                slot++;
            }
            if (slot < total) {
                if (Py_UNLIKELY(slot < filled)) {
                    return 0;
                }
                items->dests[0] = (uint16_t)slot;
                items->keys[0] = PyValue_Borrow(varnames[slot]);
                items->values[0] = PyValue_Borrow(value);
                items->count = 1;
                return 1;
            }
            if (Py_UNLIKELY(PyUnicode_CHECK_INTERNED(name) == SSTATE_NOT_INTERNED)) {
                for (slot = first; slot < total; slot++) {
                    if (_PyUnicode_Equal(
                            _PyValue_AsKnownObjectBorrowPointer(varnames[slot]),
                            name))
                    {
                        break;
                    }
                }
                if (slot < total) {
                    if (Py_UNLIKELY(slot < filled)) {
                        return 0;
                    }
                    items->dests[0] = (uint16_t)slot;
                    items->keys[0] = _PyValue_PointerBorrow(name);
                    items->values[0] = PyValue_Borrow(value);
                    items->count = 1;
                    return 1;
                }
            }
            if (!has_varkw) {
                return 0;
            }
            items->dests[0] = _Py_CALL_BIND_TO_KWARGS;
            items->keys[0] = _PyValue_PointerBorrow(name);
            items->values[0] = PyValue_Borrow(value);
            items->count = 1;
            return 1;
        }
        int count = 0;
        for (Py_ssize_t i = 0; i < nentries; i++) {
            PyValue value = ep[i].me_value;
            if (PyValue_IsNull(value)) {
                continue;
            }
            PyObject *name = ep[i].me_key;
            assert(name != NULL && PyUnicode_CheckExact(name));
            /* co_localsplusnames entries are all interned and immortal
             * (Objects/codeobject.c:intern_strings), so pointer identity
             * via PyValue_Is suffices for interned keys. */
            PyValueBorrow name_val = _PyValue_PointerBorrow(name);
            int slot = first;
            while (slot < total && !PyValue_Is(varnames[slot], name_val)) {
                slot++;
            }
            if (slot < total) {
                if (Py_UNLIKELY(slot < filled)) {
                    return 0;
                }
                items->dests[count] = (uint16_t)slot;
                items->keys[count] = PyValue_Borrow(varnames[slot]);
                items->values[count] = PyValue_Borrow(value);
                if (++count == used) {
                    break;
                }
                continue;
            }
            if (Py_UNLIKELY(PyUnicode_CHECK_INTERNED(name) == SSTATE_NOT_INTERNED)) {
                for (slot = first; slot < total; slot++) {
                    if (_PyUnicode_Equal(
                            _PyValue_AsKnownObjectBorrowPointer(varnames[slot]),
                            name))
                    {
                        break;
                    }
                }
                if (slot < total) {
                    if (Py_UNLIKELY(slot < filled)) {
                        return 0;
                    }
                    items->dests[count] = (uint16_t)slot;
                    items->keys[count] = _PyValue_PointerBorrow(name);
                    items->values[count] = PyValue_Borrow(value);
                    if (++count == used) {
                        break;
                    }
                    continue;
                }
            }
            if (!has_varkw) {
                return 0;
            }
            items->dests[count] = _Py_CALL_BIND_TO_KWARGS;
            items->keys[count] = _PyValue_PointerBorrow(name);
            items->values[count] = PyValue_Borrow(value);
            if (++count == used) {
                break;
            }
        }
        items->count = count;
        return 1;
    }
#endif
    return call_bind_dict_destinations_slow(code, filled, dict, items);
}

/* The **kwargs dictionary of the items that no parameter takes. */
Py_NO_INLINE PyObject *
_PyEval_call_bind_dict_kwargs(const _CallDict *items)
{
    PyValue keys[CALL_BIND_DICT_MAX];
    PyValue values[CALL_BIND_DICT_MAX];
    int count = 0;
    for (int i = 0; i < items->count; i++) {
        if (items->dests[i] == _Py_CALL_BIND_TO_KWARGS) {
            keys[count] = _PyIR_AdoptTemp(items->keys[i]);
            values[count] = _PyIR_AdoptTemp(items->values[i]);
            count++;
        }
    }
    if (count == 0) {
        return PyDict_New();
    }
    return _PyDict_FromValueItems(keys, 1, values, 1, count);
}

/* The call is done and its result is the object that it created, a
 * generator that has taken the operands: store it in the destination and
 * release the callable and whatever operands the call still holds. */
Py_NO_INLINE _PyCallResult
_PyEval_call_publish_object(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *head, _PyIRWord word, PyGenObject *gen,
                    int operands)
{
    PyValue displaced = call_publish(
        frame, head, word, PyValue_FromObjectSteal((PyObject *)gen), operands);
    PyValue_XCLOSE(displaced);
    /* Releasing the operands can run a finalizer. */
    return (_PyCallResult){call_refresh(tstate, frame, head), NULL};
}

/* The bindings, each decided at compile time: the call's operands (receiver
 * is the self of an expanded bound method, else NULL; a CALL_KW's plan
 * names its keywords), and the items of the tuple of a CALL_FUNCTION_EX.  A
 * simple plan binds in the straight line of a function of its own, which
 * calls nothing. */
static Py_NO_INLINE CALL_NO_STACK_PROTECTOR _PyCallResult
call_bind_general_slow(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                       const _PyBindPlan *plan)
{
    return call_bind_core(tstate, frame, head, callable, receiver, plan, NULL, NULL, 0);
}

static Py_NO_INLINE CALL_NO_STACK_PROTECTOR _PyCallResult
call_bind_general(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                  const _PyBindPlan *plan)
{
#ifdef Py_GIL_DISABLED
    return (_PyCallResult){1, NULL};
#else
    int bits = plan->flags;
    if (Py_UNLIKELY(!(bits & _Py_CALL_BIND_VALID))) {
        return (_PyCallResult){1, NULL};
    }
    /* Split cold generator and kwonly-default plans out of line so the hot
     * *args / **kwargs path carries neither kwdefaults[16] nor generator code. */
    if (Py_UNLIKELY((bits & _Py_CALL_BIND_GENERATOR) || plan->kwonly_mask != 0)) {
        return call_bind_general_slow(tstate, frame, head, callable, receiver, plan);
    }
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*head);
    PyValue *slots = _PyFrame_Slots(frame);
    int skip = call_skipped_operands(slots, head, word);
    if (Py_UNLIKELY(skip != ((bits & _Py_CALL_BIND_SKIP) != 0))) {
        return (_PyCallResult){1, NULL};
    }
    PyFunctionObject *func =
        (PyFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(callable);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (Py_UNLIKELY(!_PyThreadState_HasStackSpace(tstate, code->co_framesize))) {
        return (_PyCallResult){1, NULL};
    }
    int argcount = code->co_argcount;
    int need = plan->need;
    assert((need == 0) == (plan->default_mask == 0));
    PyObject *defaults = NULL;
    int first_default = 0;
    if (need != 0) {
        defaults = func->func_defaults;
        Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
        if (Py_UNLIKELY((size_t)(ndefaults - need) > (size_t)(argcount - need))) {
            return (_PyCallResult){1, NULL};
        }
        first_default = argcount - (int)ndefaults;
    }
    int lead = !PyValue_IsNull(receiver);
    int positional = plan->positional;
    int filled = plan->filled;
    int extras = positional - filled;
    int kwcount = plan->keywords;
    assert(!lead || filled >= 1);
    PyObject *extras_tuple = NULL;
    PyObject *kwargs = NULL;
    if (extras > 0) {
        extras_tuple = _PyEval_call_bind_extras(slots, head, NULL, skip,
                                                filled, lead, extras);
        if (Py_UNLIKELY(extras_tuple == NULL)) {
            return (_PyCallResult){-1, NULL};
        }
    }
    if (bits & _Py_CALL_BIND_NEW_KWARGS) {
        if (kwcount == 0) {
            kwargs = PyDict_New();
        }
        else {
            kwargs = _PyEval_call_bind_kwargs(frame, slots, head, word, skip,
                                              lead, positional, kwcount,
                                              plan->keyword_dest);
        }
        if (Py_UNLIKELY(kwargs == NULL)) {
            Py_XDECREF(extras_tuple);
            return (_PyCallResult){-1, NULL};
        }
    }
    PyValue function;
    if (lead || (word & IR_F_LOCAL_B)) {
        function = PyValue_DUP(callable);
    }
    else {
        function = slots[IR_B(word)];
        slots[IR_B(word)] = PyValue_NULL;
    }
    int zero_from = kwcount == 0 ? filled + need : filled;
    assert(kwcount != 0 || need == 0 ||
           plan->default_mask == (uint16_t)(((1u << (filled + need)) - (1u << filled))));
    _PyInterpreterFrame *target = _PyFrame_PushUncheckedFrom(
        tstate, function, frame, zero_from);
    PyValue *base = target->slots;
    if (lead) {
        base[0] = PyValue_DUP(receiver);
        call_take_operands(slots, head, skip, filled - 1, base + 1);
    }
    else {
        call_take_operands(slots, head, skip, filled, base);
    }
    if (extras == 0 && kwcount == 1) {
        int slot = plan->keyword_dest[0];
        if (slot == _Py_CALL_BIND_TO_KWARGS) {
            PyValue value;
            call_take_operands(slots, head, skip + positional - lead, 1, &value);
            PyValue_CLOSE(value);
        }
        else {
            call_take_operands(slots, head, skip + positional - lead, 1, &base[slot]);
        }
    }
    else if (kwcount > 0 || extras > 0) {
        _PyEval_call_bind_take_rest(slots, head, skip, lead, filled, extras,
                                    positional, kwcount, plan->keyword_dest,
                                    base);
    }
    if (need != 0) {
        const PyValue *def_items = _PyTuple_ITEMS(defaults);
        for (unsigned int mask = plan->default_mask; mask; mask &= mask - 1) {
            int slot = __builtin_ctz(mask);
            base[slot] = PyValue_DUP(def_items[slot - first_default]);
        }
    }
    int extra_slot = argcount + code->co_kwonlyargcount;
    if (bits & _Py_CALL_BIND_VARARGS) {
        base[extra_slot++] = extras_tuple != NULL
            ? PyValue_FromObjectSteal(extras_tuple)
            : (PyValue)_PyValue_STATIC_IMMORTAL(&_Py_SINGLETON(tuple_empty));
    }
    if (kwargs != NULL) {
        base[extra_slot] = PyValue_FromObjectSteal(kwargs);
    }
    if (bits & _Py_CALL_BIND_VIRTUAL_KWARGS) {
        _PyFrame_SetPendingKwargs(target);
    }
    if (kwcount != 0) {
        CALL_STAT_INC(keyword_plan_hits);
    }
    call_commit(tstate, frame, head, target);
    if (lead) {
        call_release_callable(frame, word);
    }
    return (_PyCallResult){0, target};
#endif
}

#ifndef Py_GIL_DISABLED
static Py_NO_INLINE CALL_NO_STACK_PROTECTOR _PyCallResult
call_bind_simple_extra(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *head, _PyIRWord word, PyValue *slots, int skip,
                       PyValueBorrow callable, PyValue receiver,
                       PyFunctionObject *func, PyCodeObject *code,
                       const _PyBindPlan *plan, int bits)
{
    int need = plan->need;
    assert((need == 0) == (plan->default_mask == 0));
    PyObject *defaults = NULL;
    int first_default = 0;
    if (need != 0) {
        defaults = func->func_defaults;
        Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
        int argcount = code->co_argcount;
        if (Py_UNLIKELY((size_t)(ndefaults - need) > (size_t)(argcount - need))) {
            return (_PyCallResult){1, NULL};
        }
        first_default = argcount - (int)ndefaults;
    }
    int lead = !PyValue_IsNull(receiver);
    int filled = plan->filled;
    PyValue function;
    if (lead || (word & IR_F_LOCAL_B)) {
        function = PyValue_DUP(callable);
    }
    else {
        function = slots[IR_B(word)];
        slots[IR_B(word)] = PyValue_NULL;
    }
    int kwcount = plan->keywords;
    int zero_from = kwcount == 0 ? filled + need : filled;
    assert(kwcount != 0 || need == 0 ||
           plan->default_mask == (uint16_t)(((1u << (filled + need)) - (1u << filled))));
    _PyInterpreterFrame *target = _PyFrame_PushUncheckedFrom(
        tstate, function, frame, zero_from);
    PyValue *base = target->slots;
    if (lead) {
        base[0] = PyValue_DUP(receiver);
        call_take_operands(slots, head, skip, filled - 1, base + 1);
    }
    else {
        call_take_operands(slots, head, skip, filled, base);
    }
    if (Py_UNLIKELY(kwcount != 0)) {
        if (kwcount == 1) {
            int slot = plan->keyword_dest[0];
            assert(slot != _Py_CALL_BIND_TO_KWARGS);
            call_take_operands(slots, head, skip + plan->positional - lead, 1,
                               &base[slot]);
        }
        else {
            _PyEval_call_bind_take_rest(slots, head, skip, lead, filled, 0,
                                        plan->positional, kwcount,
                                        plan->keyword_dest, base);
        }
        CALL_STAT_INC(keyword_plan_hits);
    }
    if (need != 0) {
        const PyValue *def_items = _PyTuple_ITEMS(defaults);
        for (unsigned int mask = plan->default_mask; mask; mask &= mask - 1) {
            int slot = __builtin_ctz(mask);
            base[slot] = PyValue_DUP(def_items[slot - first_default]);
        }
    }
    if (Py_UNLIKELY(bits & _Py_CALL_BIND_VIRTUAL_KWARGS)) {
        assert(!(bits & _Py_CALL_BIND_VARARGS));
        _PyFrame_SetPendingKwargs(target);
    }
    call_commit(tstate, frame, head, target);
    if (lead) {
        call_release_callable(frame, word);
    }
    return (_PyCallResult){0, target};
}
#endif

static Py_NO_INLINE CALL_NO_STACK_PROTECTOR _PyCallResult
call_bind_simple(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                 const _PyBindPlan *plan)
{
#ifdef Py_GIL_DISABLED
    return (_PyCallResult){1, NULL};
#else
    int bits = plan->flags;
    if (Py_UNLIKELY(!(bits & _Py_CALL_BIND_VALID))) {
        return (_PyCallResult){1, NULL};
    }
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*head);
    PyValue *slots = _PyFrame_Slots(frame);
    int skip = call_skipped_operands(slots, head, word);
    if (Py_UNLIKELY(skip != ((bits & _Py_CALL_BIND_SKIP) != 0))) {
        return (_PyCallResult){1, NULL};
    }
    PyFunctionObject *func =
        (PyFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(callable);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (Py_UNLIKELY(!_PyThreadState_HasStackSpace(tstate, code->co_framesize))) {
        return (_PyCallResult){1, NULL};
    }
    if (Py_UNLIKELY((plan->need | plan->keywords | (bits & _Py_CALL_BIND_VIRTUAL_KWARGS)) != 0 ||
                    !PyValue_IsNull(receiver))) {
        return call_bind_simple_extra(tstate, frame, head, word, slots, skip,
                                      callable, receiver, func, code, plan, bits);
    }
    assert(plan->default_mask == 0);
    int filled = plan->filled;
    PyValue function;
    if (word & IR_F_LOCAL_B) {
        function = PyValue_DUP(callable);
    }
    else {
        function = slots[IR_B(word)];
        slots[IR_B(word)] = PyValue_NULL;
    }
    _PyInterpreterFrame *target = _PyFrame_PushUncheckedFrom(
        tstate, function, frame, filled);
    call_take_operands(slots, head, skip, filled, target->slots);
    call_commit(tstate, frame, head, target);
    return (_PyCallResult){0, target};
#endif
}

/* Both bindings are tail calls from here: with call_bind_core inlined into
 * this function the compiler gave it a frame before the test, which cost a
 * general plan (a callee with *args or **kwargs) the prologue and epilogue. */
Py_NO_INLINE _PyCallResult
_PyEval_call_bind_positional(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                     const _PyBindPlan *plan)
{
    if (plan->flags & _Py_CALL_BIND_GENERAL) {
        return call_bind_general(tstate, frame, head, callable, receiver, plan);
    }
    return call_bind_simple(tstate, frame, head, callable, receiver, plan);
}

static inline void
call_bind_copy_tuple_items(PyValue *dst, const PyValue *src, int n)
{
    if (n > 0) {
        dst[0] = PyValue_DUP(src[0]);
        if (n > 1) {
            dst[1] = PyValue_DUP(src[1]);
            if (n > 2) {
                dst[2] = PyValue_DUP(src[2]);
                if (n > 3) {
                    dst[3] = PyValue_DUP(src[3]);
                    for (int i = 4; i < n; i++) {
                        dst[i] = PyValue_DUP(src[i]);
                    }
                }
            }
        }
    }
}

static Py_NO_INLINE CALL_NO_STACK_PROTECTOR _PyCallResult
call_bind_tuple_simple(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                       PyObject *tuple, const _PyBindPlan *plan)
{
#ifdef Py_GIL_DISABLED
    return (_PyCallResult){1, NULL};
#else
    int bits = plan->flags;
    if (Py_UNLIKELY(!(bits & _Py_CALL_BIND_VALID))) {
        return (_PyCallResult){1, NULL};
    }
    assert(!(bits & _Py_CALL_BIND_GENERAL) && plan->keywords == 0 &&
           plan->kwonly_mask == 0);
    PyFunctionObject *func =
        (PyFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(callable);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (Py_UNLIKELY(!_PyThreadState_HasStackSpace(tstate, code->co_framesize))) {
        return (_PyCallResult){1, NULL};
    }
    int need = plan->need;
    assert((need == 0) == (plan->default_mask == 0));
    PyObject *defaults = NULL;
    int first_default = 0;
    if (need != 0) {
        defaults = func->func_defaults;
        Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
        int argcount = code->co_argcount;
        if (Py_UNLIKELY((size_t)(ndefaults - need) > (size_t)(argcount - need))) {
            return (_PyCallResult){1, NULL};
        }
        first_default = argcount - (int)ndefaults;
    }
    int lead = !PyValue_IsNull(receiver);
    int filled = plan->filled;
    assert(!lead || filled >= 1);
    assert(need == 0 ||
           plan->default_mask == (uint16_t)(((1u << (filled + need)) - (1u << filled))));
    PyValue function = PyValue_DUP(callable);
    _PyInterpreterFrame *target = _PyFrame_PushUncheckedFrom(
        tstate, function, frame, filled + need);
    PyValue *base = target->slots;
    PyValue *arguments = base;
    if (lead) {
        *arguments++ = PyValue_DUP(receiver);
    }
    call_bind_copy_tuple_items(arguments, _PyTuple_ITEMS(tuple), filled - lead);
    if (need != 0) {
        const PyValue *def_items = _PyTuple_ITEMS(defaults);
        for (unsigned int mask = plan->default_mask; mask; mask &= mask - 1) {
            int slot = __builtin_ctz(mask);
            base[slot] = PyValue_DUP(def_items[slot - first_default]);
        }
    }
    if (Py_UNLIKELY(bits & _Py_CALL_BIND_VIRTUAL_KWARGS)) {
        _PyFrame_SetPendingKwargs(target);
    }
    return (_PyCallResult){0, target};
#endif
}

static Py_NO_INLINE CALL_NO_STACK_PROTECTOR _PyCallResult
call_bind_tuple_slow(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                     PyObject *tuple, const _CallDict *items,
                     const _PyBindPlan *plan)
{
    return call_bind_core(tstate, frame, head, callable, receiver, plan,
                          tuple, items, 0);
}

static Py_NO_INLINE CALL_NO_STACK_PROTECTOR _PyCallResult
call_bind_tuple(PyThreadState *tstate, _PyInterpreterFrame *frame,
                _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                PyObject *tuple, const _CallDict *items,
                PyObject *orig_kwargs, const _PyBindPlan *plan)
{
#ifdef Py_GIL_DISABLED
    return (_PyCallResult){1, NULL};
#else
    int bits = plan->flags;
    if (Py_UNLIKELY(!(bits & _Py_CALL_BIND_VALID) ||
                    (bits & _Py_CALL_BIND_GENERATOR)))
    {
        return (_PyCallResult){1, NULL};
    }
    /* Split cold kwonly-default plans out of line so the hot *args / **kwargs
     * tuple-bind path carries no kwdefaults[16] stack array or spills. */
    if (Py_UNLIKELY(plan->kwonly_mask != 0)) {
        return call_bind_tuple_slow(tstate, frame, head, callable, receiver,
                                    tuple, items, plan);
    }
    PyFunctionObject *func =
        (PyFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(callable);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (Py_UNLIKELY(!_PyThreadState_HasStackSpace(tstate, code->co_framesize))) {
        return (_PyCallResult){1, NULL};
    }
    int argcount = code->co_argcount;
    int need = plan->need;
    assert((need == 0) == (plan->default_mask == 0));
    PyObject *defaults = NULL;
    int first_default = 0;
    if (need != 0) {
        defaults = func->func_defaults;
        Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
        if (Py_UNLIKELY((size_t)(ndefaults - need) > (size_t)(argcount - need))) {
            return (_PyCallResult){1, NULL};
        }
        first_default = argcount - (int)ndefaults;
    }
    int lead = !PyValue_IsNull(receiver);
    int positional = plan->positional;
    int filled = plan->filled;
    int extras = positional - filled;
    int kwcount = plan->keywords;
    assert(!lead || filled >= 1);
    assert((items == NULL && kwcount == 0) ||
           (items != NULL && kwcount == items->count));
    PyObject *extras_tuple = NULL;
    PyObject *kwargs = NULL;
    if (extras > 0) {
        if (filled == lead && PyTuple_CheckExact(tuple)) {
            assert(extras == PyTuple_GET_SIZE(tuple));
            extras_tuple = Py_NewRef(tuple);
        }
        else {
            extras_tuple = _PyTuple_FromValueArray(
                _PyTuple_ITEMS(tuple) + (filled - lead), extras);
            if (Py_UNLIKELY(extras_tuple == NULL)) {
                return (_PyCallResult){-1, NULL};
            }
        }
    }
    if (bits & _Py_CALL_BIND_NEW_KWARGS) {
        if (items == NULL || items->count == 0) {
            kwargs = PyDict_New();
        }
        else {
            int all_to_kwargs = 1;
            for (int i = 0; i < items->count; i++) {
                if (items->dests[i] != _Py_CALL_BIND_TO_KWARGS) {
                    all_to_kwargs = 0;
                    break;
                }
            }
            if (all_to_kwargs && orig_kwargs != NULL &&
                PyDict_CheckExact(orig_kwargs))
            {
                kwargs = PyDict_Copy(orig_kwargs);
            }
            else {
                kwargs = _PyEval_call_bind_dict_kwargs(items);
            }
        }
        if (Py_UNLIKELY(kwargs == NULL)) {
            Py_XDECREF(extras_tuple);
            return (_PyCallResult){-1, NULL};
        }
    }
    PyValue function = PyValue_DUP(callable);
    int zero_from = kwcount == 0 ? filled + need : filled;
    assert(kwcount != 0 || need == 0 ||
           plan->default_mask == (uint16_t)(((1u << (filled + need)) - (1u << filled))));
    _PyInterpreterFrame *target = _PyFrame_PushUncheckedFrom(
        tstate, function, frame, zero_from);
    PyValue *base = target->slots;
    PyValue *arguments = base;
    if (lead) {
        *arguments++ = PyValue_DUP(receiver);
    }
    call_bind_copy_tuple_items(arguments, _PyTuple_ITEMS(tuple), filled - lead);
    if (items != NULL) {
        const uint16_t *destinations = items->dests;
        for (int i = 0; i < kwcount; i++) {
            if (destinations[i] != _Py_CALL_BIND_TO_KWARGS) {
                base[destinations[i]] = PyValue_DUP(items->values[i]);
            }
        }
    }
    if (need != 0) {
        const PyValue *def_items = _PyTuple_ITEMS(defaults);
        for (unsigned int mask = plan->default_mask; mask; mask &= mask - 1) {
            int slot = __builtin_ctz(mask);
            base[slot] = PyValue_DUP(def_items[slot - first_default]);
        }
    }
    int extra_slot = argcount + code->co_kwonlyargcount;
    if (bits & _Py_CALL_BIND_VARARGS) {
        base[extra_slot++] = extras_tuple != NULL
            ? PyValue_FromObjectSteal(extras_tuple)
            : (PyValue)_PyValue_STATIC_IMMORTAL(&_Py_SINGLETON(tuple_empty));
    }
    if (kwargs != NULL) {
        base[extra_slot] = PyValue_FromObjectSteal(kwargs);
    }
    if (bits & _Py_CALL_BIND_VIRTUAL_KWARGS) {
        _PyFrame_SetPendingKwargs(target);
    }
    if (kwcount != 0) {
        CALL_STAT_INC(keyword_plan_hits);
    }
    return (_PyCallResult){0, target};
#endif
}

/* The frame of any Python function call: the operands are gathered into an
 * array that eval_frame_push_and_init_code binds from (defaults, *args,
 * **kwargs, keywords) and consumes on both outcomes, a temporary moving
 * from its home and a local counted.  The names of a CALL_KW are the
 * constant that the last operand indexes.  Returns {0, child}, or {-1, NULL}
 * with the error set and the operands that were not moved in their homes. */
Py_NO_INLINE _PyCallResult
_PyEval_call_push_python(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                 int keywords)
{
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*head);
    PyValue *slots = _PyFrame_Slots(frame);
    int skip = call_skipped_operands(slots, head, word);
    int lead = !PyValue_IsNull(receiver);
    int operands = (int)IR_C(word) - keywords;
    int count = lead + operands - skip;
    PyValue small[16];
    PyValue *storage = small;
    if (count > (int)Py_ARRAY_LENGTH(small)) {
        storage = PyMem_Malloc((size_t)count * sizeof(PyValue));
        if (storage == NULL) {
            PyErr_NoMemory();
            return (_PyCallResult){-1, NULL};
        }
    }
    PyFunctionObject *func = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
    /* The code is pinned across the binding, which the function's mutable
     * code could outlive. */
    PyCodeObject *code = (PyCodeObject *)Py_NewRef(func->func_code);
    PyObject *locals = code->co_flags & CO_OPTIMIZED ? NULL
        : Py_NewRef(func->func_globals);
    PyObject *names = NULL;
    int positional = count;
    if (keywords) {
        PyCodeObject *caller_co = _PyFrame_GetCode(frame);
        names = PyValue_AsKnownObjectBorrow(PyTuple_GET_VALUE(
            caller_co->co_consts,
            _PyIR_CallKwConstIndex(caller_co, head)));
        positional -= (int)PyTuple_GET_SIZE(names);
    }
    PyValue function;
    if (lead || (word & IR_F_LOCAL_B)) {
        function = PyValue_DUP(callable);
    }
    else {
        function = slots[IR_B(word)];
        slots[IR_B(word)] = PyValue_NULL;
    }
    if (lead) {
        storage[0] = PyValue_DUP(receiver);
    }
    call_take_operands(slots, head, skip, operands - skip, storage + lead);
    _PyBound bound = eval_frame_push_and_init_code(
        tstate, function, locals, storage, (size_t)positional, names, frame,
        code);
    if (storage != small) {
        PyMem_Free(storage);
    }
    Py_DECREF(code);
    if (bound.gen != NULL) {
        /* The call is done: its object is the result */
        return _PyEval_call_publish_object(tstate, frame, head, word, bound.gen,
                                   (int)IR_C(word) - keywords);
    }
    _PyInterpreterFrame *child = bound.frame;
    if (child == NULL) {
        (void)call_refresh(tstate, frame, head);
        return (_PyCallResult){-1, NULL};
    }
    call_commit(tstate, frame, head, child);
    _PyFrame_RelinquishCodeIfUnchanged(child);
    if (lead) {
        call_release_callable(frame, word);
    }
    return (_PyCallResult){0, child};
}

static Py_NO_INLINE PyValue
call_native_slow(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 const _PyIRWord *head, PyValueBorrow fn, int keywords)
{
    PyValue receiver;
    PyValueBorrow callable = call_expand_method(fn, rop_call_self_state(frame, head),
                                                &receiver);
    return call_vector_impl(tstate, frame, head, callable, receiver, keywords);
}

static inline PyValue
check_cfunc_result(PyThreadState *tstate, PyObject *callable, PyObject *res_o)
{
    if (Py_UNLIKELY(res_o == NULL || _PyErr_Occurred(tstate))) {
        res_o = _Py_CheckFunctionResult(tstate, callable, res_o, NULL);
    }
    return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
}

Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyAPI_FUNC(PyValue)
_PyRop_CallNative(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValueBorrow fn, const _PyIRWord *head)
{
    _PyIRWord word = *head;
    int keywords = IR_IS_KW_WORD(word);
    int operands = (int)IR_C(word);
    if (Py_UNLIKELY(keywords != 0 || operands > IR_OPERANDS_PER_WORD)) {
        return call_native_slow(tstate, frame, head, fn, keywords);
    }
    PyValue *slots = _PyFrame_Slots(frame);
    int first = 0;
    int has_self = 0;
    uint64_t fields = 0;
    if (operands > 0) {
        fields = head[1] >> 16;
        if ((word & IR_F_NO_SELF) == 0) {
            if (PyValue_IsNull(slots[fields & IR_FIELD_MAX])) {
                first = 1;
                fields >>= 12;
            }
            else if (!IR_IS_EX_WORD(word)) {
                has_self = 1;
            }
        }
    }
    PyValue receiver = PyValue_NULL;
    PyValueBorrow callable = fn;
    PyObject *cobj = NULL;
    PyTypeObject *ctp = NULL;
    if (PyValue_IsObject(callable)) {
        cobj = PyValue_AsKnownObjectBorrow(callable);
        ctp = Py_TYPE(cobj);
        if (Py_UNLIKELY(!has_self && ctp == &PyMethod_Type)) {
            PyMethodObject *method = (PyMethodObject *)cobj;
            receiver = method->im_self;
            callable = PyValue_Borrow(PyValue_FromObjectBorrow(method->im_func));
            if (PyValue_IsObject(callable)) {
                cobj = PyValue_AsKnownObjectBorrow(callable);
                ctp = Py_TYPE(cobj);
            }
            else {
                cobj = NULL;
                ctp = NULL;
            }
        }
    }
    int lead = !PyValue_IsNull(receiver);
    int nrem = operands - first;
    int nargs = lead + nrem;
    PyValue small[IR_OPERANDS_PER_WORD + 1];
    if (Py_UNLIKELY(lead)) {
        small[0] = receiver;
    }
    if (nrem > 0) {
        call_gather_fields(slots, fields, nrem, small + lead);
    }
    if (cobj != NULL) {
        if (ctp == &PyCFunction_Type) {
            PyMethodDef *ml = ((PyCFunctionObject *)cobj)->m_ml;
            int flags = _PyCFunction_GET_RAW_FLAGS(cobj) & _Py_METH_CALL_FLAGS;
            if (flags & METH_VALUE) {
                if ((flags == (METH_VALUE | METH_O) && nargs == 1) ||
                    (flags == (METH_VALUE | METH_NOARGS) && nargs == 0) ||
                    flags == METH_VALUE ||
                    flags == (METH_VALUE | METH_KEYWORDS))
                {
                    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(
                            tstate, " while calling a Python object"))) {
                        return PyValue_NULL;
                    }
                    _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))ml->ml_meth;
                    PyValue res = meth(_PyCFunction_GET_SELF_VALUE(cobj),
                                       nargs == 0 ? NULL : small, nargs, NULL);
                    _Py_LeaveRecursiveCallTstate(tstate);
                    return res;
                }
            }
            else if (flags == METH_O && nargs == 1 && PyValue_IsObject(small[0])) {
                PyValueBorrow self_v = _PyCFunction_GET_SELF_VALUE(cobj);
                if (PyValue_IsNull(self_v) || PyValue_IsObject(self_v)) {
                    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(
                            tstate, " while calling a Python object"))) {
                        return PyValue_NULL;
                    }
                    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
                    PyObject *self_o = PyValue_IsNull(self_v)
                        ? NULL : _PyValue_AsKnownObjectBorrowPointer(self_v);
                    PyObject *res_o = _PyCFunction_TrampolineCall(
                        ml->ml_meth, self_o,
                        _PyValue_AsKnownObjectBorrowPointer(small[0]));
                    _PyBorrowScope_Exit(tstate, mark);
                    _Py_LeaveRecursiveCallTstate(tstate);
                    return check_cfunc_result(tstate, cobj, res_o);
                }
            }
            else if (flags == METH_NOARGS && nargs == 0) {
                PyValueBorrow self_v = _PyCFunction_GET_SELF_VALUE(cobj);
                if (PyValue_IsNull(self_v) || PyValue_IsObject(self_v)) {
                    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(
                            tstate, " while calling a Python object"))) {
                        return PyValue_NULL;
                    }
                    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
                    PyObject *self_o = PyValue_IsNull(self_v)
                        ? NULL : _PyValue_AsKnownObjectBorrowPointer(self_v);
                    PyObject *res_o = _PyCFunction_TrampolineCall(
                        ml->ml_meth, self_o, NULL);
                    _PyBorrowScope_Exit(tstate, mark);
                    _Py_LeaveRecursiveCallTstate(tstate);
                    return check_cfunc_result(tstate, cobj, res_o);
                }
            }
            else if ((flags == METH_FASTCALL ||
                      flags == (METH_FASTCALL | METH_KEYWORDS)) &&
                     nargs <= 2)
            {
                PyValueBorrow self_v = _PyCFunction_GET_SELF_VALUE(cobj);
                if ((PyValue_IsNull(self_v) || PyValue_IsObject(self_v)) &&
                    (nargs == 0 ||
                     (PyValue_IsObject(small[0]) &&
                      (nargs == 1 || PyValue_IsObject(small[1])))))
                {
                    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(
                            tstate, " while calling a Python object"))) {
                        return PyValue_NULL;
                    }
                    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
                    PyObject *self_o = PyValue_IsNull(self_v)
                        ? NULL : _PyValue_AsKnownObjectBorrowPointer(self_v);
                    PyObject *oargs[2];
                    if (nargs > 0) {
                        oargs[0] = _PyValue_AsKnownObjectBorrowPointer(small[0]);
                        if (nargs > 1) {
                            oargs[1] = _PyValue_AsKnownObjectBorrowPointer(small[1]);
                        }
                    }
                    PyObject *res_o;
                    if (flags == METH_FASTCALL) {
                        _PyCFunctionFast f = (_PyCFunctionFast)(void(*)(void))ml->ml_meth;
                        res_o = f(self_o, oargs, nargs);
                    }
                    else {
                        _PyCFunctionFastWithKeywords f =
                            (_PyCFunctionFastWithKeywords)(void(*)(void))ml->ml_meth;
                        res_o = f(self_o, oargs, nargs, NULL);
                    }
                    _PyBorrowScope_Exit(tstate, mark);
                    _Py_LeaveRecursiveCallTstate(tstate);
                    return check_cfunc_result(tstate, cobj, res_o);
                }
            }
        }
        else if (ctp == &_PyWeakref_RefType && nargs == 0) {
            PyObject *obj = _PyWeakref_GET_REF(cobj);
            return obj == NULL ? PyValue_None : PyValue_FromObjectSteal(obj);
        }
        else if (ctp == &PyMethodDescr_Type && nargs >= 1) {
            PyMethodDescrObject *descr = (PyMethodDescrObject *)cobj;
            if (PyValue_TYPE(small[0]) == descr->d_common.d_type) {
                PyMethodDef *ml = descr->d_method;
                int flags = _PyMethodDescr_GET_RAW_FLAGS(descr) & _Py_METH_CALL_FLAGS;
                if (flags & METH_VALUE) {
                    if ((flags == (METH_VALUE | METH_O) && nargs == 2) ||
                        (flags == (METH_VALUE | METH_NOARGS) && nargs == 1) ||
                        flags == METH_VALUE ||
                        flags == (METH_VALUE | METH_KEYWORDS))
                    {
                        if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(
                                tstate, " while calling a Python object"))) {
                            return PyValue_NULL;
                        }
                        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))ml->ml_meth;
                        PyValue res = meth(PyValue_Borrow(small[0]),
                                           nargs == 1 ? NULL : small + 1,
                                           nargs - 1, NULL);
                        _Py_LeaveRecursiveCallTstate(tstate);
                        return res;
                    }
                }
                else if (flags == METH_O && nargs == 2 &&
                         PyValue_IsObject(small[0]) && PyValue_IsObject(small[1]))
                {
                    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(
                            tstate, " while calling a Python object"))) {
                        return PyValue_NULL;
                    }
                    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
                    PyObject *res_o = _PyCFunction_TrampolineCall(
                        ml->ml_meth,
                        _PyValue_AsKnownObjectBorrowPointer(small[0]),
                        _PyValue_AsKnownObjectBorrowPointer(small[1]));
                    _PyBorrowScope_Exit(tstate, mark);
                    _Py_LeaveRecursiveCallTstate(tstate);
                    return check_cfunc_result(tstate, cobj, res_o);
                }
                else if (flags == METH_NOARGS && nargs == 1 &&
                         PyValue_IsObject(small[0]))
                {
                    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(
                            tstate, " while calling a Python object"))) {
                        return PyValue_NULL;
                    }
                    _PyBorrowMark mark = _PyBorrowScope_Enter(tstate);
                    PyObject *res_o = _PyCFunction_TrampolineCall(
                        ml->ml_meth,
                        _PyValue_AsKnownObjectBorrowPointer(small[0]), NULL);
                    _PyBorrowScope_Exit(tstate, mark);
                    _Py_LeaveRecursiveCallTstate(tstate);
                    return check_cfunc_result(tstate, cobj, res_o);
                }
            }
        }
        else if (ctp == &PyType_Type) {
            PyTypeObject *cls = (PyTypeObject *)cobj;
            _Py_vectorcallvaluefunc value_call;
            memcpy(&value_call, &cls->tp_value_vectorcall, sizeof(value_call));
            if (value_call != NULL) {
                return value_call(tstate, cobj, nargs == 0 ? NULL : small,
                                  (size_t)nargs, NULL);
            }
        }
    }
    return _PyValue_VectorcallTstate(tstate, callable, small, (size_t)nargs, NULL);
}

Py_NO_INLINE CALL_NO_STACK_PROTECTOR _PyInterpreterFrame *
_PyRop_PushPython(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue *fn, const _PyIRWord *head_ro)
{
    // The binding helpers take the word array as mutable
    _PyInstr *head = (_PyInstr *)head_ro;
    _PyIRWord word = head[0];
    PyValue receiver;
    PyValueBorrow callable = call_expand_method(PyValue_Borrow(*fn), rop_call_self_state(frame, head),
                                          &receiver);
    int lead = !PyValue_IsNull(receiver);
    /* Temporary bound methods with weakrefs take call.PrepareWeakMethod (or
     * call.PrepareObserved) before reaching _PyRop_PushPython. */
    assert(!(lead && !(word & IR_F_LOCAL_B) &&
             ((PyMethodObject *)PyValue_AsKnownObjectBorrow(*fn))->im_weakreflist != NULL));
    int skip = call_skipped_operands(_PyFrame_Slots(frame), head, word);
    PyFunctionObject *func = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
    PyCodeObject *callee_code = (PyCodeObject *)func->func_code;
    const _PyCodeExec *callee_exec =
        (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(callee_code->_co_exec);
    if (Py_UNLIKELY(callee_exec != NULL &&
                    (callee_exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0))
    {
        (void)_PyCode_TryUpgradeToOpt(tstate->interp, callee_code);
    }
    int keywords = rop_call_keywords(head);
    _PyBindPlan plan;
    _PyCallResult pushed = {1, NULL};
    /* A keyword call has no plan here (no site's keyword destinations):
     * the general binding takes it */
    if (!keywords &&
        _PyBindPlan_ForCall(&plan, (PyCodeObject *)func->func_code,
                            lead + (int)IR_C(word) - skip, skip, lead)) {
        pushed = _PyEval_call_bind_positional(tstate, frame, head, callable, receiver,
                                      &plan);
    }
    if (pushed.status > 0) {
        pushed = _PyEval_call_push_python(tstate, frame, head, callable, receiver,
                                  keywords);
    }
    if (pushed.status < 0) {
        _PyEval_rop_call_retire_operands(frame, head);
        return NULL;
    }
    assert(pushed.child != NULL);
    return pushed.child;
}

Py_NO_INLINE _PyInterpreterFrame *
_PyRop_PushPlan(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValue *fn, const _PyIRWord *head_ro, const _PyFbCall *fb)
{
    // The binding helpers take the word array as mutable
    _PyInstr *head = (_PyInstr *)head_ro;
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    if (PyValue_IsObject(*fn)) {
        PyObject *fn_o = PyValue_AsKnownObjectBorrow(*fn);
        if (PyFunction_Check(fn_o)) {
            PyCodeObject *callee_code =
                (PyCodeObject *)((PyFunctionObject *)fn_o)->func_code;
            const _PyCodeExec *callee_exec =
                (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(callee_code->_co_exec);
            if (Py_UNLIKELY(callee_exec != NULL &&
                            (callee_exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0))
            {
                (void)_PyCode_TryUpgradeToOpt(tstate->interp, callee_code);
            }
        }
    }
    _PyCallResult pushed = _PyEval_call_bind_positional(tstate, frame, head, PyValue_Borrow(*fn),
                                                PyValue_NULL, &fb->plan);
    if (pushed.status > 0) {
        /* The plan does not fit this call, and the binder changed nothing */
        return _PyRop_PushPython(tstate, frame, fn, head);
    }
    if (pushed.status < 0) {
        _PyEval_rop_call_retire_operands(frame, head);
        return NULL;
    }
    assert(pushed.child != NULL);
    return pushed.child;
}

/* The generator that Call.PlanGenerator / CallKw.Generator makes: bind the
 * arguments directly into _PyGen_NewCall and run gen_prologue, returning the
 * new generator as an owner without touching dst so the ROP arm performs the
 * single publication (retiring old dst and running its finalizer after dst
 * holds the generator). */
Py_NO_INLINE PyValue
_PyRop_PlanGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue *fn, const _PyIRWord *head_ro, const _PyFbCall *fb)
{
#ifdef Py_GIL_DISABLED
    (void)tstate;
    (void)frame;
    (void)fn;
    (void)head_ro;
    (void)fb;
    Py_UNREACHABLE();
#else
    _PyInstr *head = (_PyInstr *)head_ro;
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*head);
    PyValue *slots = _PyFrame_Slots(frame);
    assert(fn == &slots[IR_B(word)]);

    const _PyBindPlan *plan = &fb->plan;
    int bits = plan->flags;
    assert((bits & _Py_CALL_BIND_VALID) != 0);
    assert((bits & _Py_CALL_BIND_GENERATOR) != 0);

    PyValueBorrow callable = PyValue_Borrow(*fn);
    PyFunctionObject *func =
        (PyFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(callable);
    PyCodeObject *code = (PyCodeObject *)func->func_code;

    int skip = call_skipped_operands(slots, head, word);
    assert(skip == !!(bits & _Py_CALL_BIND_SKIP));

    int argcount = code->co_argcount;
    int kwcount = plan->keywords;
    int positional = plan->positional;
    int filled = plan->filled;
    int extras = positional - filled;
    PyObject *defaults = func->func_defaults;
    Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
    int need = plan->need;
    assert((size_t)(ndefaults - need) <= (size_t)(argcount - need));
    (void)need;

    unsigned int kwonly_mask = plan->kwonly_mask;
    PyValue kwdefaults[CALL_BIND_KWONLY_MAX];
    if (kwonly_mask) {
        int ok = _PyEval_call_bind_kwdefaults(func, code, kwonly_mask,
                                              kwdefaults);
        assert(ok);
        (void)ok;
    }

    PyObject *extras_tuple = NULL;
    PyObject *kwargs = NULL;
    if (extras > 0) {
        extras_tuple = _PyEval_call_bind_extras(slots, head, NULL, skip,
                                                filled, 0, extras);
        if (extras_tuple == NULL) {
            _PyEval_call_bind_discard(kwdefaults, kwonly_mask, NULL, NULL);
            _PyEval_rop_call_retire_operands(frame, head);
            return PyValue_NULL;
        }
    }
    if (bits & _Py_CALL_BIND_NEW_KWARGS) {
        kwargs = _PyEval_call_bind_kwargs(frame, slots, head, word, skip, 0,
                                          positional, kwcount,
                                          plan->keyword_dest);
        if (kwargs == NULL) {
            _PyEval_call_bind_discard(kwdefaults, kwonly_mask,
                                      extras_tuple, NULL);
            _PyEval_rop_call_retire_operands(frame, head);
            return PyValue_NULL;
        }
    }

    PyValue function;
    if (word & IR_F_LOCAL_B) {
        function = PyValue_DUP(callable);
    }
    else {
        function = slots[IR_B(word)];
        slots[IR_B(word)] = PyValue_NULL;
    }
    PyGenObject *gen = _PyGen_NewCall(tstate, function, NULL, code, frame);
    if (gen == NULL) {
        _PyEval_call_bind_discard(kwdefaults, kwonly_mask,
                                  extras_tuple, kwargs);
        _PyEval_rop_call_retire_operands(frame, head);
        return PyValue_NULL;
    }

    PyValue *base = gen->gi_iframe.slots;
    call_take_operands(slots, head, skip, filled, base);
    if (kwcount > 0 || extras > 0) {
        _PyEval_call_bind_take_rest(slots, head, skip, 0, filled, extras,
                                    positional, kwcount, plan->keyword_dest,
                                    base);
    }
    int first_default = argcount - (int)ndefaults;
    for (unsigned int mask = plan->default_mask; mask; mask &= mask - 1) {
        int slot = __builtin_ctz(mask);
        base[slot] = PyValue_DUP(_PyTuple_ITEMS(defaults)[slot - first_default]);
    }
    for (unsigned int mask = kwonly_mask; mask; mask &= mask - 1) {
        int j = __builtin_ctz(mask);
        base[argcount + j] = kwdefaults[j];
    }
    int slot = argcount + code->co_kwonlyargcount;
    if (bits & _Py_CALL_BIND_VARARGS) {
        base[slot++] = extras_tuple != NULL
            ? PyValue_FromObjectSteal(extras_tuple)
            : (PyValue)_PyValue_STATIC_IMMORTAL(&_Py_SINGLETON(tuple_empty));
    }
    if (kwargs != NULL) {
        base[slot] = PyValue_FromObjectSteal(kwargs);
    }
    if (bits & _Py_CALL_BIND_VIRTUAL_KWARGS) {
        _PyFrame_SetPendingKwargs(&gen->gi_iframe);
    }
    if (kwcount) {
        CALL_STAT_INC(keyword_plan_hits);
    }
    if (gen_prologue(tstate, gen, code) < 0) {
        _PyGen_DiscardCall(gen);
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal((PyObject *)gen);
#endif
}

/* Snapshot all evaluated operands of the call at head (moving temporaries
 * out of their homes and DUPing locals) into a freshly allocated tuple
 * (callable, lead_flag, [receiver], args...), then release and drain any
 * temporary bound method BEFORE firing the CALL monitoring event (if
 * fire_call_event is set) or dispatching.  Matches upstream CPython's
 * evaluation order (_MAYBE_EXPAND_METHOD -> CALL event -> dispatch) and
 * ensures f_locals mutations inside weakref or monitoring callbacks cannot
 * overwrite already-evaluated call arguments. */
static Py_NO_INLINE PyValue
call_prepare_snapshot(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *site, PyValue *fn, const _PyIRWord *head_ro,
                      int fire_call_event)
{
    _PyInstr *head = (_PyInstr *)head_ro;
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*head);
    PyValue *slots = _PyFrame_Slots(frame);
    assert(fn == &slots[IR_B(word)]);
    int keywords = rop_call_keywords(head);
    int operands = (int)IR_C(word) - keywords;
    int skip = call_skipped_operands(slots, head, word);
    int nrem = operands - skip;

    PyValue receiver = PyValue_NULL;
    PyValueBorrow callable = call_expand_method(
        PyValue_Borrow(*fn), rop_call_self_state(frame, head), &receiver);
    int lead = !PyValue_IsNull(receiver);
    int count = lead + nrem;

    PyObject *snap = PyTuple_New(2 + count);
    if (snap == NULL) {
        _PyEval_rop_call_retire_operands(frame, head);
        return PyValue_NULL;
    }

    PyValue method_owner = PyValue_NULL;
    PyValue held_func;
    if (lead) {
        held_func = PyValue_DUP(callable);
        if (!(word & IR_F_LOCAL_B)) {
            method_owner = *fn;
            *fn = PyValue_NULL;
        }
    }
    else if (word & IR_F_LOCAL_B) {
        held_func = PyValue_DUP(*fn);
    }
    else {
        held_func = *fn;
        *fn = PyValue_NULL;
    }

    PyValue *items = ((PyTupleObject *)snap)->ob_item;
    items[0] = held_func;
    items[1] = PyValue_FromInlineInt(lead);
    if (lead) {
        items[2] = PyValue_DUP(receiver);
    }
    call_take_operands(slots, head, skip, nrem, items + 2 + lead);

    if (!PyValue_IsNull(method_owner)) {
        _PyValue_XCloseDraining(method_owner);
        if (call_refresh(tstate, frame, site) < 0) {
            PyObject *exc = _PyErr_GetRaisedException(tstate);
            Py_DECREF(snap);
            _PyErr_SetRaisedException(tstate, exc);
            return PyValue_NULL;
        }
    }

    if (fire_call_event) {
        PyValue first = count > 0 ? items[2] : PyValue_NULL;
        if (_PyEval_call_monitor(tstate, frame, site,
                                 PyValue_Borrow(items[0]), first) < 0) {
            PyObject *exc = _PyErr_GetRaisedException(tstate);
            Py_DECREF(snap);
            _PyErr_SetRaisedException(tstate, exc);
            return PyValue_NULL;
        }
    }

    return PyValue_FromObjectSteal(snap);
}

Py_NO_INLINE PyValue
_PyRop_PrepareObserved(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyInstr *site, PyValue *fn, const _PyIRWord *head)
{
    return call_prepare_snapshot(tstate, frame, site, fn, head, 1);
}

bool
_PyRop_PythonTargetSnap(PyThreadState *tstate, PyValue snap)
{
    PyObject *tup = PyValue_AsKnownObjectBorrow(snap);
    PyValueBorrow callable = PyTuple_GET_VALUE(tup, 0);
    if (!call_is_python_function(tstate, callable)) {
        return false;
    }
    PyFunctionObject *func =
        (PyFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
    return !code_creates_generator((PyCodeObject *)func->func_code);
}

Py_NO_INLINE _PyInterpreterFrame *
_PyRop_PushPythonSnap(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *site, PyValue snap)
{
    _PyInstr *head = site;
    PyTupleObject *tup = (PyTupleObject *)PyValue_AsKnownObjectBorrow(snap);
    PyValueBorrow callable = PyValue_Borrow(tup->ob_item[0]);
    Py_ssize_t count = Py_SIZE(tup) - 2;
    int keywords = rop_call_keywords(head);
    PyObject *names = NULL;
    Py_ssize_t positional = count;
    if (keywords) {
        PyCodeObject *caller_co = _PyFrame_GetCode(frame);
        names = PyValue_AsKnownObjectBorrow(PyTuple_GET_VALUE(
            caller_co->co_consts,
            _PyIR_CallKwConstIndex(caller_co, head)));
        positional -= PyTuple_GET_SIZE(names);
    }
    PyFunctionObject *func =
        (PyFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
    PyCodeObject *code = (PyCodeObject *)Py_NewRef(func->func_code);
    const _PyCodeExec *callee_exec =
        (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
    if (Py_UNLIKELY(callee_exec != NULL &&
                    (callee_exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0))
    {
        (void)_PyCode_TryUpgradeToOpt(tstate->interp, code);
    }
    PyObject *locals = (code->co_flags & CO_OPTIMIZED)
        ? NULL : Py_NewRef(func->func_globals);
    PyValue small[16];
    PyValue *storage = small;
    if (count > (Py_ssize_t)Py_ARRAY_LENGTH(small)) {
        storage = PyMem_Malloc((size_t)count * sizeof(PyValue));
        if (storage == NULL) {
            Py_XDECREF(locals);
            Py_DECREF(code);
            PyValue_CLOSE(snap);
            PyErr_NoMemory();
            return NULL;
        }
    }
    for (Py_ssize_t i = 0; i < count; i++) {
        storage[i] = PyValue_DUP(PyValue_Borrow(tup->ob_item[2 + i]));
    }
    PyValue function = PyValue_DUP(callable);
    /* Release snap before entering the child frame so argument refcounts
     * are not inflated while the callee runs. */
    PyValue_CLOSE(snap);
    _PyBound bound = eval_frame_push_and_init_code(
        tstate, function, locals, storage, (size_t)positional, names,
        frame, code);
    if (storage != small) {
        PyMem_Free(storage);
    }
    Py_DECREF(code);
    assert(bound.gen == NULL);
    _PyInterpreterFrame *child = bound.frame;
    if (child == NULL) {
        (void)call_refresh(tstate, frame, head);
        return NULL;
    }
    call_commit(tstate, frame, head, child);
    _PyFrame_RelinquishCodeIfUnchanged(child);
    return child;
}

static Py_NO_INLINE PyValue
call_native_snap_impl(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *site, PyValue snap, int observed)
{
    _PyInstr *head = site;
    PyTupleObject *tup = (PyTupleObject *)PyValue_AsKnownObjectBorrow(snap);
    PyValueBorrow callable = PyValue_Borrow(tup->ob_item[0]);
    Py_ssize_t count = Py_SIZE(tup) - 2;
    int keywords = rop_call_keywords(head);
    PyObject *names = NULL;
    Py_ssize_t positional = count;
    if (keywords) {
        PyCodeObject *caller_co = _PyFrame_GetCode(frame);
        names = PyValue_AsKnownObjectBorrow(PyTuple_GET_VALUE(
            caller_co->co_consts,
            _PyIR_CallKwConstIndex(caller_co, head)));
        positional -= PyTuple_GET_SIZE(names);
    }
    PyValue first = (observed && count > 0) ? tup->ob_item[2] : PyValue_NULL;
    PyValue result = _PyValue_VectorcallTstate(
        tstate, callable, count > 0 ? tup->ob_item + 2 : NULL,
        (size_t)positional, names);
    if (observed && !call_is_python_function(tstate, callable)) {
        int refreshed = call_refresh(tstate, frame, site);
        int failed = call_monitor_result(
            tstate, frame, site, callable, first,
            PyValue_IsNull(result) || refreshed < 0);
        if (!failed && refreshed == 0) {
            refreshed = call_refresh(tstate, frame, site);
        }
        if (failed || refreshed < 0) {
            PyValue_XCLOSE(result);
            result = PyValue_NULL;
        }
    }
    if (PyValue_IsNull(result)) {
        PyObject *exc = _PyErr_GetRaisedException(tstate);
        PyValue_XCLOSE(snap);
        _PyErr_SetRaisedException(tstate, exc);
        return PyValue_NULL;
    }
    PyValue_XCLOSE(snap);
    return result;
}

Py_NO_INLINE PyValue
_PyRop_PrepareWeakMethod(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyInstr *site, PyValue *fn, const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    return call_prepare_snapshot(tstate, frame, site, fn, head, 0);
}

Py_NO_INLINE PyValue
_PyRop_CallNativeSnap(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      _PyInstr *site, PyValue snap)
{
    return call_native_snap_impl(tstate, frame, site, snap, 0);
}

Py_NO_INLINE PyValue
_PyRop_CallNativeObservedSnap(PyThreadState *tstate, _PyInterpreterFrame *frame,
                              _PyInstr *site, PyValue snap)
{
    return call_native_snap_impl(tstate, frame, site, snap, 1);
}

/* The positional arguments of a CALL_FUNCTION_EX that are not a tuple, as a
 * new tuple: the call keeps it, and the operand keeps the iterable until the
 * call is over.  Preparing it can run Python (__iter__, __getitem__); the
 * messages of the errors are upstream's. */
static Py_NO_INLINE PyObject *
call_args_tuple(PyThreadState *tstate, _PyInterpreterFrame *frame,
                _PyInstr *head, PyValueBorrow callable, PyValue args)
{
    PyObject *args_object = PyValue_AsObject(args);
    if (args_object == NULL) {
        return NULL;
    }
    PyObject *tuple = NULL;
    PyObject *callable_object = PyValue_AsObject(callable);
    if (callable_object != NULL &&
        _Py_Check_ArgsIterable(tstate, callable_object, args_object) >= 0) {
        tuple = _PyValue_SequenceTuple(PyValue_FromObjectBorrow(args_object));
    }
    Py_XDECREF(callable_object);
    Py_DECREF(args_object);
    if (call_refresh(tstate, frame, head) < 0) {
        Py_CLEAR(tuple);
    }
    return tuple;
}

PyValue
_PyRop_StarTuple(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 PyValueBorrow fn, const _PyIRWord *head_ro)
{
    // The binding helpers take the word array as mutable
    _PyInstr *head = (_PyInstr *)head_ro;
    int slot0 = _PyIR_CallOperand(head, 0);
    PyValue args = _PyFrame_Slots(frame)[slot0];
    if (PyValue_IsObject(args) &&
        PyTuple_CheckExact(PyValue_AsKnownObjectBorrow(args))) {
        return PyValue_DUP(args);
    }
    PyObject *tuple = call_args_tuple(tstate, frame, head, fn, args);
    if (tuple == NULL) {
        return PyValue_NULL;
    }
    if (!_PyIR_CallOperandIsLocal(head, 0)) {
        /* Match upstream _MAKE_CALLARGS_A_TUPLE: consume and drain a temporary
         * non-exact-tuple *args iterable in the caller frame before CALL
         * monitoring or callee entry. */
        PyValue old = _PyFrame_TakeHome(frame, &_PyFrame_Slots(frame)[slot0]);
        _PyValue_XCloseDraining(old);
        if (call_refresh(tstate, frame, head) < 0) {
            Py_DECREF(tuple);
            return PyValue_NULL;
        }
    }
    return PyValue_FromObjectSteal(tuple);
}

PyValue
_PyRop_CallNativeEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue fo, PyValue ko, PyValue tup, const _PyIRWord *head)
{
    PyValue result = _PyValue_Call(tstate, fo, rop_ex_callargs(tup),
                                   rop_ex_kwargs(ko));
    PyValue_XCLOSE(tup);
    PyValue_XCLOSE(ko);
    PyValue_XCLOSE(fo);
    return result;
}

/* A function or method fires no C event: the Python path pushes its frame */
PyValue
_PyRop_CallNativeObservedEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            _PyInstr *site, PyValue fo, PyValue ko, PyValue tup,
                            const _PyIRWord *head)
{
    PyObject *callargs = rop_ex_callargs(tup);
    PyValueBorrow callable = PyValue_Borrow(fo);
    PyValue first = PyValue_NULL;
    if (PyTuple_GET_SIZE(callargs)) {
        first = _PyIR_AdoptTemp(PyTuple_GET_VALUE(callargs, 0));
    }
    PyValue result = _PyValue_Call(tstate, callable, callargs,
                                   rop_ex_kwargs(ko));
    int refreshed = call_refresh(tstate, frame, site);
    int failed = PyValue_IsNull(result);
    if (!(PyValue_IsObject(callable) &&
          (PyFunction_Check(PyValue_AsKnownObjectBorrow(callable)) ||
           PyMethod_Check(PyValue_AsKnownObjectBorrow(callable))))) {
        failed = call_monitor_result(tstate, frame, site, callable, first,
                                     failed || refreshed < 0);
        if (!failed && refreshed == 0) {
            refreshed = call_refresh(tstate, frame, site);
        }
    }
    PyValue_XCLOSE(tup);
    PyValue_XCLOSE(ko);
    PyValue_XCLOSE(fo);
    if (failed || refreshed < 0) {
        PyValue_XCLOSE(result);
        return PyValue_NULL;
    }
    return result;
}

/* Fast exact-dict keyword matcher for fixed-signature CO_OPTIMIZED functions
 * (no *args / **kwargs / generator / kwonly defaults). Fills dests[0..used-1],
 * sets *missing_out to the bitmask of positional default slots to copy and
 * *first_default_out to argcount - len(func_defaults). Returns 1 on match,
 * 0 to fall back to the general binder. */
static inline int
call_ex_match_fixed_unicode_kw(PyFunctionObject *callee, PyCodeObject *code,
                               int count, PyObject *kwargs,
                               uint8_t dests[CALL_BIND_DICT_MAX],
                               uint64_t *missing_out, int *first_default_out)
{
#ifdef Py_GIL_DISABLED
    (void)callee; (void)code; (void)count; (void)kwargs;
    (void)dests; (void)missing_out; (void)first_default_out;
    return 0;
#else
    if ((code->co_flags & (CO_OPTIMIZED | CO_VARARGS | CO_VARKEYWORDS |
                           CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                           CO_ITERABLE_COROUTINE)) != CO_OPTIMIZED)
    {
        return 0;
    }
    int argcount = code->co_argcount;
    int total = argcount + code->co_kwonlyargcount;
    if (count > argcount || total > 63 || !PyDict_CheckExact(kwargs)) {
        return 0;
    }
    PyDictObject *kwmp = (PyDictObject *)kwargs;
    Py_ssize_t used = kwmp->ma_used;
    PyDictKeysObject *kwdk = kwmp->ma_keys;
    if (used <= 0 || used > CALL_BIND_DICT_MAX ||
        kwmp->ma_values != NULL ||
        kwdk->dk_kind != DICT_KEYS_UNICODE ||
        kwdk->dk_nentries != used)
    {
        return 0;
    }
    int first = code->co_posonlyargcount;
    const PyValue *varnames = _PyTuple_ITEMS(code->co_localsplusnames);
    const PyDictUnicodeEntry *ep = DK_UNICODE_ENTRIES(kwdk);
    uint64_t filled_mask = count == 0 ? 0ULL : ((1ULL << count) - 1ULL);
    for (Py_ssize_t i = 0; i < used; i++) {
        PyObject *name = ep[i].me_key;
        assert(name != NULL && PyUnicode_CheckExact(name) &&
               !PyValue_IsNull(ep[i].me_value));
        PyValueBorrow name_val = _PyValue_PointerBorrow(name);
        int slot = first;
        while (slot < total && !PyValue_Is(varnames[slot], name_val)) {
            slot++;
        }
        if (slot >= total &&
            Py_UNLIKELY(PyUnicode_CHECK_INTERNED(name) == SSTATE_NOT_INTERNED))
        {
            for (slot = first; slot < total; slot++) {
                if (_PyUnicode_Equal(
                        _PyValue_AsKnownObjectBorrowPointer(varnames[slot]),
                        name))
                {
                    break;
                }
            }
        }
        if (Py_UNLIKELY(slot >= total || (filled_mask & (1ULL << slot)) != 0)) {
            return 0;
        }
        dests[i] = (uint8_t)slot;
        filled_mask |= (1ULL << slot);
    }
    uint64_t all_mask = total == 0 ? 0ULL : ((1ULL << total) - 1ULL);
    uint64_t missing = all_mask & ~filled_mask;
    int first_default = 0;
    if (missing != 0) {
        if ((missing >> argcount) != 0) {
            return 0;
        }
        PyObject *defaults = callee->func_defaults;
        if (defaults == NULL) {
            return 0;
        }
        Py_ssize_t ndefaults = PyTuple_GET_SIZE(defaults);
        first_default = argcount - (int)ndefaults;
        if (__builtin_ctzll(missing) < first_default) {
            return 0;
        }
    }
    *missing_out = missing;
    *first_default_out = first_default;
    return 1;
#endif
}

static CALL_NO_STACK_PROTECTOR _PyInterpreterFrame *
rop_push_python_ex(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyValue fo, PyValue ko, PyValue tup, _PyInstr *head,
                   const _PyFbCall *fb)
{
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*head);
    PyValueBorrow callable = PyValue_Borrow(fo);
    PyObject *callargs = rop_ex_callargs(tup);
    PyObject *kwargs = rop_ex_kwargs(ko);
    int operands = _PyIR_CallSlotOperands(word);
    PyValue receiver;
    PyValueBorrow target = call_expand_method(callable, 0, &receiver);
    /* The items of the tuple and the dict (an empty one is nothing) bind in
     * place, after the receiver of a bound method: the child takes counts of
     * them, and caller operands/temporaries are released and drained in the
     * caller frame BEFORE call_commit makes the child current.  What the plan
     * does not cover binds below, on one code snapshot. */
    PyFunctionObject *callee =
        (PyFunctionObject *)PyValue_AsKnownObjectBorrow(target);
    PyCodeObject *callee_code = (PyCodeObject *)callee->func_code;
    int lead = !PyValue_IsNull(receiver);
    int count = lead + (int)Py_MIN(PyTuple_GET_SIZE(callargs), INT_MAX - 1);
    _PyInterpreterFrame *child = NULL;
    int relinquish_code = 0;
#ifndef Py_GIL_DISABLED
    /* Direct fast path for fixed-signature functions called with an exact
     * dense Unicode-key dict (e.g. c.f(**kw)): skips _CallDict, _PyBindPlan,
     * and _PyBindPlan_Init completely. */
    if (kwargs != NULL && PyDict_GET_SIZE(kwargs) > 0) {
        const _PyCodeExec *ce =
            (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(callee_code->_co_exec);
        if (Py_UNLIKELY(ce != NULL &&
                        (ce->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0))
        {
            (void)_PyCode_TryUpgradeToOpt(tstate->interp, callee_code);
        }
    }
    if (kwargs != NULL && PyDict_GET_SIZE(kwargs) > 0 &&
        FT_ATOMIC_LOAD_PTR_ACQUIRE(callee_code->_co_exec) != NULL &&
        _PyThreadState_HasStackSpace(tstate, callee_code->co_framesize))
    {
        uint8_t dests[CALL_BIND_DICT_MAX];
        uint64_t missing = 0;
        int first_default = 0;
        if (call_ex_match_fixed_unicode_kw(callee, callee_code, count, kwargs,
                                           dests, &missing, &first_default))
        {
            int total = callee_code->co_argcount + callee_code->co_kwonlyargcount;
            PyDictObject *kwmp = (PyDictObject *)kwargs;
            Py_ssize_t used = kwmp->ma_used;
            const PyDictUnicodeEntry *ep = DK_UNICODE_ENTRIES(kwmp->ma_keys);
            child = _PyFrame_PushUncheckedFrom(
                tstate, PyValue_DUP(target), frame, total);
            PyValue *base = child->slots;
            PyValue *arguments = base;
            if (lead) {
                *arguments++ = PyValue_DUP(receiver);
            }
            call_bind_copy_tuple_items(arguments, _PyTuple_ITEMS(callargs),
                                       count - lead);
            for (Py_ssize_t i = 0; i < used; i++) {
                base[dests[i]] = PyValue_DUP(ep[i].me_value);
            }
            if (missing != 0) {
                const PyValue *def_items = _PyTuple_ITEMS(callee->func_defaults);
                for (uint64_t m = missing; m; m &= m - 1) {
                    int s = __builtin_ctzll(m);
                    base[s] = PyValue_DUP(def_items[s - first_default]);
                }
            }
            CALL_STAT_INC(keyword_plan_hits);
            goto commit;
        }
    }
#endif
    _CallDict items;
    const _CallDict *dict_items = NULL;
    int plannable = 1;
    if (kwargs != NULL && PyDict_GET_SIZE(kwargs) > 0) {
        plannable = call_bind_dict_destinations(
            callee_code, Py_MIN(count, callee_code->co_argcount), kwargs,
            &items);
        dict_items = &items;
    }
    /* The site's plan holds for the code and the arity it was made for, and
     * for a call without items of a dict.  A site past the limit of the
     * feedback vector shares entry 0, a header alone. */
    _PyBindPlan plan;
    const _PyBindPlan *planned = &plan;
    if (dict_items == NULL && fb->h.kind == FB_CALL &&
        _PyFunction_IsVersionValid(fb->func_version) &&
        fb->func_version == callee_code->co_version &&
        fb->plan.positional == count &&
        !!(fb->plan.flags & _Py_CALL_BIND_LEAD) == lead &&
        (fb->plan.flags & _Py_CALL_BIND_VALID))
    {
        planned = &fb->plan;
    }
    else if (!plannable ||
        !(dict_items != NULL
          ? _PyBindPlan_Init(&plan, callee_code, count, 0, lead, items.dests,
                             items.count)
          : _PyBindPlan_ForCall(&plan, callee_code, count, 0, lead)))
    {
        planned = NULL;
    }
    if (planned != NULL) {
        _PyCallResult pushed = (dict_items == NULL &&
                                !(planned->flags & _Py_CALL_BIND_GENERAL))
            ? call_bind_tuple_simple(tstate, frame, head, target, receiver,
                                     callargs, planned)
            : call_bind_tuple(tstate, frame, head, target, receiver,
                              callargs, dict_items, kwargs, planned);
        if (pushed.status < 0) {
            goto fail;
        }
        if (pushed.status == 0) {
            child = pushed.child;
            goto commit;
        }
    }
    PyCodeObject *code = (PyCodeObject *)Py_NewRef(callee_code);
    PyObject *locals = code->co_flags & CO_OPTIMIZED ? NULL
        : Py_NewRef(callee->func_globals);
    PyValue function = PyValue_DUP(target);
    Py_ssize_t nargs = PyTuple_GET_SIZE(callargs);
    /* The binding consumes these on both outcomes */
    PyObject *owned_args;
    if (lead) {
        owned_args = PyTuple_New(nargs + 1);
        if (owned_args == NULL) {
            PyValue_XCLOSE(function);
            Py_XDECREF(locals);
            Py_DECREF(code);
            goto fail;
        }
        PyTuple_SET_VALUE(owned_args, 0, PyValue_DUP(receiver));
        for (Py_ssize_t i = 0; i < nargs; i++) {
            PyTuple_SET_VALUE(owned_args, i + 1,
                              PyValue_DUP(PyTuple_GET_VALUE(callargs, i)));
        }
        nargs++;
    }
    else {
        owned_args = Py_NewRef(callargs);
    }
    PyObject *owned_kwargs = Py_XNewRef(kwargs);
    _PyBound bound = eval_frame_push_and_init_ex_code(
        tstate, function, locals, nargs, owned_args, owned_kwargs, frame,
        code);
    Py_DECREF(code);
    /* A generator function takes the native path (python_target) */
    assert(bound.gen == NULL);
    child = bound.frame;
    if (child == NULL) {
        (void)call_refresh(tstate, frame, head);
        goto fail;
    }
    relinquish_code = 1;
commit:
    /* Pin callee_code and its _PyCodeExec across caller-side teardown and
     * finalizer draining while `child` is still unpublished so a __del__
     * callback that mutates func.__code__ or upgrades _co_exec cannot free
     * child->f_executable or child->ir_words before call_commit(). */
    if (child->f_executable != NULL && !_PyFrame_OwnsCode(child)) {
        Py_INCREF(child->f_executable);
        _PyFrame_SetOwnsCode(child);
        relinquish_code = 1;
    }
    _PyCodeExec *child_exec = child->ir_words != NULL
        ? (_PyCodeExec *)child->ir_words - 1 : NULL;
    _PyCode_BeginPendingExec(child_exec);
    /* Release and drain all caller-side temporaries/held owners while the
     * caller frame is still current so finalizers (__del__ on kwargs keys,
     * etc.) observe the caller frame instead of the unentered child frame. */
    _PyEval_call_release_rest(_PyFrame_Slots(frame), head, word, operands, UINT32_MAX);
    PyValue_XCLOSE(tup);
    PyValue_XCLOSE(ko);
    PyValue_XCLOSE(fo);
    if (Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate))) {
        _PyFinalizerQueue_Drain(tstate);
    }
    call_commit(tstate, frame, head, child);
    _PyCode_EndPendingExec(child_exec);
    if (relinquish_code) {
        _PyFrame_RelinquishCodeIfUnchanged(child);
    }
    return child;
fail:
    _PyEval_rop_call_retire_operands(frame, head);
    PyValue_XCLOSE(tup);
    PyValue_XCLOSE(ko);
    PyValue_XCLOSE(fo);
    return NULL;
}

_PyInterpreterFrame *
_PyRop_PushPythonEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue *fn, PyValue fo, PyValue ko, PyValue tup,
                    const _PyIRWord *head_ro, const _PyFbCall *fb)
{
    // The binding helpers take the word array as mutable
    _PyInstr *head = (_PyInstr *)head_ro;
    return rop_push_python_ex(tstate, frame, fo, ko, tup, head, fb);
}

/* The entry's binding of a call that does not bind each argument to its own
 * local (keywords, defaults, *args, **kwargs, a generator function): it
 * gathers owners of the arguments for the general binder, which consumes
 * func's and locals' counts too.  The frame is current for the evaluator, or
 * the call made a generator. */
Py_NO_INLINE _PyBound
_PyEval_vector_bind(PyThreadState *tstate, PyFunctionObject *func, PyObject *locals,
            const void *args, int objects, Py_ssize_t nargs, PyObject *kwnames)
{
    Py_ssize_t total = nargs + (kwnames == NULL ? 0 : PyTuple_GET_SIZE(kwnames));
    PyValue small[16];
    PyValue *owners = small;
    if (total > (Py_ssize_t)Py_ARRAY_LENGTH(small)) {
        owners = PyMem_Malloc(sizeof(PyValue) * (size_t)total);
        if (owners == NULL) {
            Py_XDECREF(locals);
            _PyErr_NoMemory(tstate);
            return (_PyBound){NULL, NULL};
        }
    }
    for (Py_ssize_t i = 0; i < total; i++) {
        owners[i] = PyValue_DUP(vector_arg(args, i, objects));
    }
    /* The code is pinned across the binding, which the function's mutable
     * code could outlive. */
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    Py_INCREF(code);
    _PyBound bound = eval_frame_push_and_init_code(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow(func)), locals, owners,
        nargs, kwnames, NULL, code);
    Py_DECREF(code);
    if (owners != small) {
        PyMem_Free(owners);
    }
    return bound;
}

static Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyValue
eval_vector_value_interp(PyThreadState *tstate, PyFunctionObject *function,
                         _PyInterpreterFrame *frame, const _PyCodeExec *exec)
{
    if (Py_UNLIKELY(_PyFrame_InitEntry(
            frame, NULL, PyValue_DUP(_PyValue_PointerBorrow((PyObject *)function)),
            function_locals(function), exec) < 0))
    {
        _PyFrame_ClearExceptCode(frame, _PyFrame_NumSlots(frame));
        _PyThreadState_PopFrame(tstate, frame);
        return PyValue_NULL;
    }
    EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
    return eval_frame_value(tstate, frame, 0);
}

#if defined(_PY_JIT_SUPPORTED)
static inline Py_ALWAYS_INLINE const void *
eval_vector_jit_entry0(PyThreadState *tstate, PyCodeObject *code,
                       const _PyCodeExec *exec)
{
    const void *entry0 = exec->jit_entry0;
    assert((entry0 != NULL) == (
        exec->jit_entries != NULL &&
        exec->observe == NULL &&
        (code->co_flags & CO_OPTIMIZED) != 0 &&
        exec->jit_unit != NULL &&
        _PyJitUnit_CanRejoin(exec->jit_unit, 0) &&
        exec->nwords > 0 &&
        IR_HANDLER(exec->words[0]) == ROP_HANDLER_Start_Frame));
    assert(entry0 == NULL || entry0 == exec->jit_entries[0]);
    if (entry0 != NULL &&
        !_PyCode_IsObserved(code) &&
        !((_PyThreadStateImpl *)tstate)->trace_recording &&
        tstate->interp->eval_frame == NULL
#ifdef Py_DEBUG
        && !(tstate->current_frame &&
             (tstate->current_frame->flags & _PyFRAME_F_LLTRACE))
        && Py_GETENV("PYTHON_LLTRACE") == NULL
#endif
    ) {
        return entry0;
    }
    return NULL;
}

static Py_NO_INLINE PyValue
ir_call_jit_entry(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *next_instr, _PyIRTailFn entry_fn)
{
    return entry_fn(tstate, frame, next_instr, 0);
}

static inline int
eval_can_enter_fast_from_c(PyThreadState *tstate, _PyInterpreterFrame *frame,
                           const void **out_fast_entry)
{
    if (frame->depth >= MJ_FAST_CALL_MAX_DEPTH) {
        return 0;
    }
    const _PyCodeExec *exec = (const _PyCodeExec *)frame->ir_words - 1;
    const void *fe = exec->jit_fast_entry;
    if (fe == NULL) {
        return 0;
    }
    int stack_probe;
    uintptr_t here = (uintptr_t)&stack_probe;
    uintptr_t limit = ((_PyThreadStateImpl *)tstate)->c_stack_soft_limit;
#if _Py_STACK_GROWS_DOWN
    if (here <= limit || (here - limit) < 65536u) {
        return 0;
    }
#else
    if (here >= limit || (limit - here) < 65536u) {
        return 0;
    }
#endif
    *out_fast_entry = fe;
    return 1;
}

static Py_NO_INLINE PyValue
eval_fast_bail_from_c(PyThreadState *tstate, _PyInterpreterFrame *entry_frame,
                      uint64_t bail_kind, uint64_t bail_aux)
{
    if (bail_kind == MJ_BAIL_FAST_DRAIN_1) {
        assert(tstate->current_frame == entry_frame);
        tstate->current_frame = entry_frame->previous;
        if (_Py_eval_breaker_bit_is_set(tstate, _PY_FINALIZERS_PENDING_BIT)) {
            _PyFinalizerQueue_Drain(tstate);
        }
        return (PyValue){bail_aux};
    }
    _PyInterpreterFrame *cur = tstate->current_frame;
    _PyInstr *next_instr = cur->instr_ptr;
    switch (bail_kind) {
        case MJ_BAIL_RAISE:
            return _PyEval_JitProcessError(tstate, cur, next_instr, 0);
        case MJ_BAIL_DISPATCH:
            return _PyEval_JitDispatch(tstate, cur, next_instr, 0);
        case MJ_BAIL_REDIRECT:
            return _PyEval_JitInterpret(tstate, cur, cur->return_pc, 0);
        case MJ_BAIL_OBSERVE:
            return _PyEval_EnterObserving(tstate, cur, cur->return_pc, 0);
        case MJ_BAIL_TRACE:
            return ((_PyIRTailFn)(uintptr_t)bail_aux)(tstate, cur, next_instr, 0);
        case MJ_BAIL_MISS:
            return _PyEval_JitMiss(tstate, cur, next_instr, *next_instr);
        case MJ_BAIL_DIVERTED:
            return _PyEval_JitDiverted(tstate, cur, next_instr, *next_instr);
        default:
            return _PyEval_JitInterpret(tstate, cur, next_instr, *next_instr);
    }
}

/* Direct C->JIT entry for _PyEval_VectorValue when the target code has a live
 * compiled Start.Frame entry at word 0: sets up the unified activation scope
 * without bouncing through _PyEval_EvalFrameLoop -> ir_evaluate ->
 * ir_tail_start_frame (eliminating the rejoin_bits chase). When fast_entry is
 * available, enters natively via _PyMethodTarget_EnterFastFromC so normal
 * returns never hit _PyEval_JitDispatchInterp or Return.External. */
static Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyValue
eval_vector_jit_direct(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyIRTailFn entry_fn)
{
    _Py_EnsureTstateNotNULL(tstate);
    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(tstate, ""))) {
        _PyRop_frame_InitImage(frame);
        _PyEval_FrameClearAndPop(tstate, frame);
        return PyValue_NULL;
    }
    check_invalid_reentrancy();
    _PyHonesty_CHECK(_PyHonesty_PYTHON, "the evaluator's entry");
    EVAL_CALL_STAT_INC(EVAL_CALL_TOTAL);
    CALL_STAT_INC(pyeval_calls);
    tstate->interp->ceval.jit_handoffs++;

    _PyObserverActivation act_state;
    _PyEval_ScopeEnter(&act_state, tstate, 1,
                       (_PyInstr *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR);

    _PyEntryFrame *entry = &act_state.activation.entry;
    frame->previous = &entry->frame;
    frame->depth = entry->frame.depth + 1;
    tstate->current_frame = frame;
    if (Py_UNLIKELY(_PyFrame_OwnsCode(frame))) {
        _PyFrame_RelinquishCodeIfUnchanged(frame);
    }

    const void *fast_entry;
    PyValue result;
    if (eval_can_enter_fast_from_c(tstate, frame, &fast_entry)) {
        uint64_t bail_kind = 0, bail_aux = 0;
        result = _PyMethodTarget_EnterFastFromC(
            tstate, frame, &entry->frame, fast_entry, &bail_kind, &bail_aux);
        if (!Py_UNLIKELY(PyValue_IsNull(result))) {
            assert(tstate->current_frame == &entry->frame);
            tstate->current_frame = entry->frame.previous;
        }
        else {
            result = eval_fast_bail_from_c(tstate, &entry->frame,
                                           bail_kind, bail_aux);
        }
    }
    else {
        result = ir_call_jit_entry(tstate, frame, frame->instr_ptr, entry_fn);
    }

    _PyEval_ScopeLeave(&act_state);
    return result;
}
#endif

static Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyValue
eval_vector_value_slow(PyThreadState *tstate, PyFunctionObject *function,
                       const PyValue *args, size_t nargsf, PyObject *kwnames)
{
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    uint32_t meta = function->func_call_meta;
    if (kwnames == NULL && (meta & _Py_FUNC_META_SIMPLE_DEF) != 0)
    {
        Py_ssize_t argcount = (Py_ssize_t)(meta & _Py_FUNC_META_ARGCOUNT_MASK);
        PyObject *defaults = function->func_defaults;
        if (nargs == argcount || (nargs < argcount && defaults != NULL)) {
            PyCodeObject *code = (PyCodeObject *)function->func_code;
            Py_ssize_t ndefaults = (nargs < argcount) ? PyTuple_GET_SIZE(defaults) : 0;
            Py_ssize_t need = argcount - nargs;
            if (need == 0 || (size_t)(ndefaults - need) <= (size_t)(argcount - need)) {
                const _PyCodeExec *exec =
                    (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
                if (exec != NULL) {
                    if (Py_UNLIKELY((exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0)) {
                        exec = _PyCode_TryUpgradeToOpt(tstate->interp, code);
                    }
                    int nslots = _PyFrame_NumSlotsForCodeObject(code);
                    if (_PyThreadState_HasFrameSpace(tstate, nslots)) {
                        eval_datastack_mark mark = eval_datastack_save(tstate);
                        CALL_STAT_INC(frames_pushed);
                        int first = (int)argcount;
                        if (first == exec->const_first && exec->nconst > 0) {
                            first += ((int)exec->nconst + 1) & ~1;
                        }
                        assert(first <= nslots);
                        _PyInterpreterFrame *frame =
                            _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, first);
                        for (Py_ssize_t i = 0; i < nargs; i++) {
                            frame->slots[i] = PyValue_DUP(args[i]);
                        }
                        if (need > 0) {
                            const PyValue *def_items = _PyTuple_ITEMS(defaults);
                            Py_ssize_t def_offset = argcount - ndefaults;
                            for (Py_ssize_t i = nargs; i < argcount; i++) {
                                frame->slots[i] = PyValue_DUP(def_items[i - def_offset]);
                            }
                        }
#if defined(_PY_JIT_SUPPORTED)
                        const void *entry0 = eval_vector_jit_entry0(tstate, code, exec);
                        if (entry0 != NULL) {
                            if ((int)argcount == exec->const_first && (exec->nconst & 1)) {
                                frame->slots[exec->const_first + exec->nconst] = PyValue_NULL;
                            }
                            _PyFrame_InitPushed(
                                frame, NULL,
                                PyValue_DUP(_PyValue_PointerBorrow((PyObject *)function)),
                                exec);
                            EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
                            PyValue result = eval_vector_jit_direct(
                                tstate, frame, (_PyIRTailFn)entry0);
                            eval_datastack_assert_restored(tstate, mark);
                            return result;
                        }
#endif
                        PyValue result = eval_vector_value_interp(
                            tstate, function, frame, exec);
                        eval_datastack_assert_restored(tstate, mark);
                        return result;
                    }
                }
            }
        }
    }
#if defined(_PY_JIT_SUPPORTED)
    /* Direct C->JIT entry for keyword, varargs/varkwargs, and general CO_OPTIMIZED
     * calls when the target already has a live Start.Frame JIT entry: binds
     * arguments via initialize_locals and jumps directly to entry0 without
     * bouncing through eval_frame_value -> _PyEval_EvalFrameLoop -> _PyJit_TryEnter. */
    {
        PyCodeObject *code = (PyCodeObject *)function->func_code;
        if ((code->co_flags & CO_OPTIMIZED) != 0 &&
            !code_creates_generator(code))
        {
            const _PyCodeExec *exec =
                (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
            if (exec != NULL &&
                Py_UNLIKELY((exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0))
            {
                exec = _PyCode_TryUpgradeToOpt(tstate->interp, code);
            }
            if (exec != NULL && eval_vector_jit_entry0(tstate, code, exec) != NULL) {
                int nslots = _PyFrame_NumSlotsForCodeObject(code);
                if (_PyThreadState_HasFrameSpace(tstate, nslots)) {
                    Py_ssize_t total = nargs + (kwnames == NULL ? 0 : PyTuple_GET_SIZE(kwnames));
                    PyValue small[16];
                    PyValue *owners = small;
                    if (total > (Py_ssize_t)Py_ARRAY_LENGTH(small)) {
                        owners = PyMem_Malloc(sizeof(PyValue) * (size_t)total);
                        if (owners == NULL) {
                            _PyErr_NoMemory(tstate);
                            return PyValue_NULL;
                        }
                    }
                    for (Py_ssize_t i = 0; i < total; i++) {
                        owners[i] = PyValue_DUP(args[i]);
                    }
                    Py_INCREF(code);
                    _PyCode_BeginPendingExec((_PyCodeExec *)exec);
                    eval_datastack_mark mark = eval_datastack_save(tstate);
                    CALL_STAT_INC(frames_pushed);
                    _PyInterpreterFrame *frame =
                        _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, 0);
                    _PyFrame_InitPushed(
                        frame, NULL,
                        PyValue_DUP(_PyValue_PointerBorrow((PyObject *)function)),
                        exec);
                    /* Transfer the pinned code reference to the unpublished
                     * frame across reentrant argument binding. */
                    _PyFrame_SetOwnsCode(frame);
                    int init_err = initialize_locals(
                        tstate, function, code, frame->slots, owners, nargs, kwnames);
                    _PyCode_EndPendingExec((_PyCodeExec *)exec);
                    if (owners != small) {
                        PyMem_Free(owners);
                    }
                    if (Py_UNLIKELY(init_err != 0)) {
                        _PyRop_frame_InitImage(frame);
                        assert(frame->owner == FRAME_OWNED_BY_THREAD);
                        _PyThreadState_UpdateLastProfiledFrame(
                            tstate, frame, tstate->current_frame);
                        (void)clear_thread_frame(tstate, frame, PyValue_NULL);
                        eval_datastack_assert_restored(tstate, mark);
                        return PyValue_NULL;
                    }
                    const void *entry0 = eval_vector_jit_entry0(tstate, code, exec);
                    if (entry0 != NULL) {
                        EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
                        PyValue result = eval_vector_jit_direct(
                            tstate, frame, (_PyIRTailFn)entry0);
                        eval_datastack_assert_restored(tstate, mark);
                        return result;
                    }
                    frame->instr_ptr = exec->words + _PyIR_StartWords(exec->words);
                    _PyRop_frame_InitImage(frame);
                    EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
                    PyValue result = eval_frame_value(tstate, frame, 0);
                    eval_datastack_assert_restored(tstate, mark);
                    return result;
                }
            }
        }
    }
#endif
    return eval_vector(tstate, function, function_locals(function), args, 0,
                       nargsf, kwnames);
}

/* Direct C->Python expanded call fast path for exact-dict kwargs: avoids
 * allocating a temporary kwnames tuple and double-duping every argument when
 * calling an optimized Python function or bound method via _PyValue_Call(). */
int
_PyEval_CallFunctionEx(PyThreadState *tstate, PyObject *callable,
                       PyObject *args, PyObject *kwargs, PyValue *out)
{
#ifdef Py_GIL_DISABLED
    (void)tstate; (void)callable; (void)args; (void)kwargs; (void)out;
    return 0;
#else
    PyValueBorrow receiver = PyValue_Borrow(PyValue_NULL);
    PyObject *fn_obj = callable;
    if (PyMethod_Check(callable)) {
        PyMethodObject *method = (PyMethodObject *)callable;
        fn_obj = method->im_func;
        if (!PyFunction_Check(fn_obj)) {
            return 0;
        }
        receiver = PyValue_Borrow(method->im_self);
    }
    else if (!PyFunction_Check(callable)) {
        return 0;
    }
    PyFunctionObject *func = (PyFunctionObject *)fn_obj;
    if (func->vectorcall != _PyFunction_Vectorcall) {
        return 0;
    }
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    const _PyCodeExec *exec =
        (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
    if (exec == NULL) {
        return 0;
    }
    if (Py_UNLIKELY((exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0)) {
        exec = _PyCode_TryUpgradeToOpt(tstate->interp, code);
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(code);
    if (!_PyThreadState_HasFrameSpace(tstate, nslots)) {
        return 0;
    }
    int lead = !PyValue_IsNull(receiver);
    Py_ssize_t tup_nargs = PyTuple_GET_SIZE(args);
    if (tup_nargs > INT_MAX - 2) {
        return 0;
    }
    int count = lead + (int)tup_nargs;

    /* Fast path 1: fixed-signature CO_OPTIMIZED function with exact dense
     * Unicode-key kwargs dict. */
    uint8_t dests[CALL_BIND_DICT_MAX];
    uint64_t missing = 0;
    int first_default = 0;
    if (call_ex_match_fixed_unicode_kw(func, code, count, kwargs,
                                       dests, &missing, &first_default))
    {
        int total = code->co_argcount + code->co_kwonlyargcount;
        PyDictObject *kwmp = (PyDictObject *)kwargs;
        Py_ssize_t used = kwmp->ma_used;
        const PyDictUnicodeEntry *ep = DK_UNICODE_ENTRIES(kwmp->ma_keys);
        eval_datastack_mark mark = eval_datastack_save(tstate);
        CALL_STAT_INC(frames_pushed);
        _PyInterpreterFrame *frame =
            _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, total);
        PyValue *base = frame->slots;
        PyValue *arguments = base;
        if (lead) {
            *arguments++ = PyValue_DUP(receiver);
        }
        call_bind_copy_tuple_items(arguments, _PyTuple_ITEMS(args),
                                   count - lead);
        for (Py_ssize_t i = 0; i < used; i++) {
            base[dests[i]] = PyValue_DUP(ep[i].me_value);
        }
        if (missing != 0) {
            const PyValue *def_items = _PyTuple_ITEMS(func->func_defaults);
            for (uint64_t m = missing; m; m &= m - 1) {
                int s = __builtin_ctzll(m);
                base[s] = PyValue_DUP(def_items[s - first_default]);
            }
        }
#if defined(_PY_JIT_SUPPORTED)
        const void *entry0 = eval_vector_jit_entry0(tstate, code, exec);
        if (entry0 != NULL) {
            _PyFrame_InitPushed(
                frame, NULL,
                PyValue_DUP(_PyValue_PointerBorrow((PyObject *)func)), exec);
            EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
            *out = eval_vector_jit_direct(tstate, frame, (_PyIRTailFn)entry0);
            eval_datastack_assert_restored(tstate, mark);
            return 1;
        }
#endif
        *out = eval_vector_value_interp(tstate, func, frame, exec);
        eval_datastack_assert_restored(tstate, mark);
        return 1;
    }

    /* Fast path 2: general CO_OPTIMIZED non-generator function (including
     * *args / **kwargs) plannable via call_bind_dict_destinations. */
    if ((code->co_flags & CO_OPTIMIZED) == 0 || code_creates_generator(code)) {
        return 0;
    }
    _CallDict items;
    if (!call_bind_dict_destinations(code, Py_MIN(count, code->co_argcount),
                                     kwargs, &items))
    {
        return 0;
    }
    _PyBindPlan plan;
    if (!_PyBindPlan_Init(&plan, code, count, 0, lead, items.dests, items.count) ||
        !(plan.flags & _Py_CALL_BIND_VALID) ||
        (plan.flags & _Py_CALL_BIND_GENERATOR) ||
        plan.kwonly_mask != 0)
    {
        return 0;
    }
    int argcount = code->co_argcount;
    int need = plan.need;
    PyObject *defaults = NULL;
    int def_first = 0;
    if (need != 0) {
        defaults = func->func_defaults;
        Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
        if ((size_t)(ndefaults - need) > (size_t)(argcount - need)) {
            return 0;
        }
        def_first = argcount - (int)ndefaults;
    }
    int bits = plan.flags;
    int filled = plan.filled;
    int extras = plan.positional - filled;
    int kwcount = plan.keywords;
    PyObject *extras_tuple = NULL;
    PyObject *kw_dict = NULL;
    if (extras > 0) {
        if (filled == lead && PyTuple_CheckExact(args)) {
            extras_tuple = Py_NewRef(args);
        }
        else {
            extras_tuple = _PyTuple_FromValueArray(
                _PyTuple_ITEMS(args) + (filled - lead), extras);
            if (extras_tuple == NULL) {
                *out = PyValue_NULL;
                return 1;
            }
        }
    }
    if (bits & _Py_CALL_BIND_NEW_KWARGS) {
        int all_to_kwargs = 1;
        for (int i = 0; i < items.count; i++) {
            if (items.dests[i] != _Py_CALL_BIND_TO_KWARGS) {
                all_to_kwargs = 0;
                break;
            }
        }
        kw_dict = all_to_kwargs
            ? PyDict_Copy(kwargs)
            : _PyEval_call_bind_dict_kwargs(&items);
        if (kw_dict == NULL) {
            Py_XDECREF(extras_tuple);
            *out = PyValue_NULL;
            return 1;
        }
    }
    eval_datastack_mark mark = eval_datastack_save(tstate);
    CALL_STAT_INC(frames_pushed);
    int zero_from = kwcount == 0 ? filled + need : filled;
    _PyInterpreterFrame *frame =
        _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, zero_from);
    PyValue *base = frame->slots;
    PyValue *arguments = base;
    if (lead) {
        *arguments++ = PyValue_DUP(receiver);
    }
    call_bind_copy_tuple_items(arguments, _PyTuple_ITEMS(args), filled - lead);
    for (int i = 0; i < kwcount; i++) {
        if (items.dests[i] != _Py_CALL_BIND_TO_KWARGS) {
            base[items.dests[i]] = PyValue_DUP(items.values[i]);
        }
    }
    if (need != 0) {
        const PyValue *def_items = _PyTuple_ITEMS(defaults);
        for (unsigned int mask = plan.default_mask; mask; mask &= mask - 1) {
            int s = __builtin_ctz(mask);
            base[s] = PyValue_DUP(def_items[s - def_first]);
        }
    }
    int extra_slot = argcount + code->co_kwonlyargcount;
    if (bits & _Py_CALL_BIND_VARARGS) {
        base[extra_slot++] = extras_tuple != NULL
            ? PyValue_FromObjectSteal(extras_tuple)
            : (PyValue)_PyValue_STATIC_IMMORTAL(&_Py_SINGLETON(tuple_empty));
    }
    if (kw_dict != NULL) {
        base[extra_slot] = PyValue_FromObjectSteal(kw_dict);
    }
    _PyFrame_InitPushed(
        frame, NULL,
        PyValue_DUP(_PyValue_PointerBorrow((PyObject *)func)), exec);
    if (bits & _Py_CALL_BIND_VIRTUAL_KWARGS) {
        _PyFrame_SetPendingKwargs(frame);
    }
#if defined(_PY_JIT_SUPPORTED)
    const void *entry0 = eval_vector_jit_entry0(tstate, code, exec);
    if (entry0 != NULL) {
        EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
        *out = eval_vector_jit_direct(tstate, frame, (_PyIRTailFn)entry0);
        eval_datastack_assert_restored(tstate, mark);
        return 1;
    }
#endif
    frame->instr_ptr = exec->words + _PyIR_StartWords(exec->words);
    _PyRop_frame_InitImage(frame);
    EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
    *out = eval_frame_value(tstate, frame, 0);
    eval_datastack_assert_restored(tstate, mark);
    return 1;
#endif
}

/* The value vectorcall of a Python function (func_value_vectorcall). */
Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyValue
_PyEval_VectorValue(PyThreadState *tstate, PyObject *func,
                    const PyValue *args, size_t nargsf, PyObject *kwnames)
{
    EVAL_CALL_STAT_INC(EVAL_CALL_FUNCTION_VECTORCALL);
    PyFunctionObject *function = (PyFunctionObject *)func;
    PyCodeObject *code = (PyCodeObject *)function->func_code;
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(&code->_co_exec, 0, 3);
#endif
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    uint32_t meta = function->func_call_meta;
    if (Py_UNLIKELY(kwnames != NULL ||
                    ((uint64_t)(meta & (_Py_FUNC_META_EXACT_FAST |
                                        _Py_FUNC_META_ARGCOUNT_MASK)) !=
                     ((uint64_t)_Py_FUNC_META_EXACT_FAST + (uint64_t)nargs)))) {
        return eval_vector_value_slow(tstate, function, args, nargsf, kwnames);
    }
    assert(code_binds_exactly(code, nargs) && !code_creates_generator(code) &&
           nargs <= 4);
    const _PyCodeExec *exec =
        (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
    if (Py_UNLIKELY(exec == NULL ||
                    (exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0))
    {
        return eval_vector_value_slow(tstate, function, args, nargsf, kwnames);
    }
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(exec, 0, 3);
#endif
    int nslots = _PyFrame_NumSlotsForCodeObject(code);
    if (Py_UNLIKELY(!_PyThreadState_HasFrameSpace(tstate, nslots))) {
        return eval_vector_value_slow(tstate, function, args, nargsf, kwnames);
    }
    eval_datastack_mark mark = eval_datastack_save(tstate);
    CALL_STAT_INC(frames_pushed);
    int first = (int)nargs;
    if (first == exec->const_first && exec->nconst > 0) {
        first += ((int)exec->nconst + 1) & ~1;
    }
    assert(first <= nslots);
    _PyInterpreterFrame *frame = _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, first);
    if (nargs > 0) {
        frame->slots[0] = PyValue_DUP(args[0]);
        if (nargs > 1) {
            frame->slots[1] = PyValue_DUP(args[1]);
            if (nargs > 2) {
                frame->slots[2] = PyValue_DUP(args[2]);
                if (nargs > 3) {
                    frame->slots[3] = PyValue_DUP(args[3]);
                }
            }
        }
    }
#if defined(_PY_JIT_SUPPORTED)
    const void *entry0 = eval_vector_jit_entry0(tstate, code, exec);
    if (entry0 != NULL) {
        if ((int)nargs == exec->const_first && (exec->nconst & 1)) {
            /* PushFrameUncheckedFrom rounded nconst up to a pair for
             * _PyFrame_CopyConstSlots, whereas JIT Start.Frame stores only
             * nconst slots; zero the trailing slot so it cannot hold stale
             * datastack bits on frame retirement. */
            frame->slots[exec->const_first + exec->nconst] = PyValue_NULL;
        }
        _PyFrame_InitPushed(
            frame, NULL,
            PyValue_DUP(_PyValue_PointerBorrow((PyObject *)function)),
            exec);
        EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
        PyValue result = eval_vector_jit_direct(
            tstate, frame, (_PyIRTailFn)entry0);
        eval_datastack_assert_restored(tstate, mark);
        return result;
    }
#endif
    PyValue result = eval_vector_value_interp(tstate, function, frame, exec);
    eval_datastack_assert_restored(tstate, mark);
    return result;
}

/* The entry of code that runs with its own locals (a module or class body,
 * exec): its arguments are objects. */
Py_NO_INLINE PyObject *
_PyEval_Vector(PyThreadState *tstate, PyFunctionObject *func,
               PyObject *locals,
               PyObject* const* args, size_t argcount,
               PyObject *kwnames)
{
    PyValue result = eval_vector(tstate, func, Py_XNewRef(locals), args, 1,
                                 argcount, kwnames);
    return _PyValue_THUNK_EXIT(result, BOX_SITE_CALL);
}

/* Evaluate a freshly pushed Python child frame synchronously and return its
 * value while restoring tstate->current_frame to the caller.  _PyRop_PushPython
 * and _PyRop_PushPythonEx have already moved/retired caller temporary operands
 * into child before returning it. */
static Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyValue
rop_run_pushed_child(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInterpreterFrame *child)
{
    assert(child != NULL);
    assert(child->previous == frame);
    assert(tstate->current_frame == child);
    const _PyCodeExec *exec = _PyFrame_Exec(child);
    if (child->instr_ptr == exec->words) {
        _PyRop_frame_InitImage(child);
        child->instr_ptr = exec->words + _PyIR_StartWords(exec->words);
    }
    tstate->current_frame = frame;
    child->previous = NULL;
    return eval_frame_value(tstate, child, 0);
}

/* Residual Python CALL / CALL_KW helper for compiled traces: steals temporary
 * callable and argument operands into the child frame via _PyRop_PushPython
 * before entering the callee, matching Call.Generic's Python path so argument
 * refcounts are not inflated across the call. */
Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyAPI_FUNC(PyValue)
_PyRop_CallResidualPython(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          PyValueBorrow fn, const _PyIRWord *head)
{
    (void)fn;
    PyValue *fn_slot = &_PyFrame_Slots(frame)[IR_B(head[0])];
    _PyInterpreterFrame *child = _PyRop_PushPython(tstate, frame, fn_slot, head);
    if (child == NULL) {
        return PyValue_NULL;
    }
    return rop_run_pushed_child(tstate, frame, child);
}

/* Residual class-instantiation (__init__) helper for compiled traces:
 * allocates the instance and steals temporary argument operands into the
 * __init__ child frame via _PyRop_PushInit before entering __init__, matching
 * Call.Init's ownership semantics so argument refcounts are not inflated
 * across __init__.  Always empties the temporary callable/instance slot before
 * returning (taking the instance on success, closing it with any raised
 * exception preserved on failure). */
Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyAPI_FUNC(PyValue)
_PyRop_CallResidualInit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow cls, const _PyIRWord *head)
{
    PyValue *home = &_PyFrame_Slots(frame)[IR_B(head[0])];
    _PyInterpreterFrame *child = _PyRop_PushInit(tstate, frame, cls, head);
    if (child == NULL) {
        PyObject *exc = PyErr_GetRaisedException();
        PyValue owner = _PyFrame_TakeHome(frame, home);
        _PyValue_XCloseDraining(owner);
        PyErr_SetRaisedException(exc);
        return PyValue_NULL;
    }
    /* _PyRop_PushInit uses _PyFrame_PushUncheckedFrom, which leaves
     * tstate->current_frame at frame; publish child to match
     * rop_run_pushed_child's entry invariant. */
    tstate->current_frame = child;
    PyValue res = rop_run_pushed_child(tstate, frame, child);
    if (PyValue_IsNull(res)) {
        PyObject *exc = PyErr_GetRaisedException();
        PyValue instance = _PyFrame_TakeHome(frame, home);
        _PyValue_XCloseDraining(instance);
        PyErr_SetRaisedException(exc);
        return PyValue_NULL;
    }
    if (!_PyRop_OwnerIsNone(res)) {
        _PyRop_InitResultError(res);
        PyObject *exc = PyErr_GetRaisedException();
        PyValue instance = _PyFrame_TakeHome(frame, home);
        _PyValue_XCloseDraining(instance);
        PyErr_SetRaisedException(exc);
        return PyValue_NULL;
    }
    PyValue_CLOSE(res);
    return _PyFrame_TakeHome(frame, home);
}

/* Residual Python CALL_FUNCTION_EX helper for compiled traces: materializes
 * *args and **kwargs, transfers ownership via _PyRop_PushPythonEx (retiring
 * caller temporaries and closing the callargs tuple before entering the
 * callee), and evaluates the child frame synchronously. */
Py_NO_INLINE CALL_NO_STACK_PROTECTOR PyAPI_FUNC(PyValue)
_PyRop_CallResidualPythonEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValueBorrow fn, const _PyIRWord *head)
{
    PyValue fo = PyValue_DUP(fn);
    PyValue ko = _PyRop_HoldKwargs(frame, head);
    PyValue tup = _PyRop_StarTuple(tstate, frame, PyValue_Borrow(fo), head);
    if (PyValue_IsNull(tup)) {
        PyValue_XCLOSE(ko);
        PyValue_XCLOSE(fo);
        _PyEval_rop_call_retire_operands(frame, head);
        return PyValue_NULL;
    }
    /* Re-verify PythonTarget on the held callable in case StarTuple's
     * __iter__/__getitem__ mutated the function's __code__ into a generator. */
    if (!_PyRop_PythonTarget(tstate, frame, PyValue_Borrow(fo), head)) {
        PyValue result = _PyRop_CallNativeEx(tstate, frame, fo, ko, tup, head);
        _PyEval_rop_call_retire_operands(frame, head);
        return result;
    }
    _PyFbCall shared_fb = {0};
    PyValue *fn_slot = &_PyFrame_Slots(frame)[IR_B(head[0])];
    _PyInterpreterFrame *child = _PyRop_PushPythonEx(
        tstate, frame, fn_slot, fo, ko, tup, head, &shared_fb);
    if (child == NULL) {
        return PyValue_NULL;
    }
    return rop_run_pushed_child(tstate, frame, child);
}

/* Residual CALL_FUNCTION_EX helper for compiled traces: unpacks *args and **kwargs
 * and runs _PyValue_Call; on error retires temporary operands before returning
 * NULL so the trace can exit via _PyJIT_SNAP_RAISE. */
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallNativeExDirect(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          PyValueBorrow fn, const _PyIRWord *head)
{
    PyValue fo = PyValue_DUP(fn);
    PyValue ko = _PyRop_HoldKwargs(frame, head);
    PyValue tup = _PyRop_StarTuple(tstate, frame, fn, head);
    if (PyValue_IsNull(tup)) {
        PyValue_XCLOSE(ko);
        PyValue_XCLOSE(fo);
        _PyEval_rop_call_retire_operands(frame, head);
        return PyValue_NULL;
    }
    PyValue result = _PyRop_CallNativeEx(tstate, frame, fo, ko, tup, head);
    _PyEval_rop_call_retire_operands(frame, head);
    return result;
}

/* Residual GetAttr helper for compiled traces (e.g. GetAttr.Property entering
 * an uninlined callee): runs _PyValue_GetAttr and retires a temporary receiver
 * on failure so the trace can exit via _PyJIT_SNAP_RAISE. */
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_ResidualGetAttr(_PyInterpreterFrame *frame, PyValueBorrow obj,
                       PyObject *name, const _PyIRWord *head)
{
    PyValue result = _PyValue_GetAttr(obj, name);
    if (PyValue_IsNull(result)) {
        _PyIRWord word = head[0];
        if (!(word & IR_F_LOCAL_B)) {
            PyObject *exc = PyErr_GetRaisedException();
            PyValue owner = _PyFrame_TakeHome(frame, &_PyFrame_Slots(frame)[IR_B(word)]);
            _PyValue_XCloseDraining(owner);
            PyErr_SetRaisedException(exc);
        }
    }
    return result;
}

/* Retire temporary B/C operands (C first, then B) on residual failure,
 * preserving the active exception. */
static void
retire_bc_temps_on_error(_PyInterpreterFrame *frame, _PyIRWord word)
{
    PyObject *exc = PyErr_GetRaisedException();
    PyValue c_own = PyValue_NULL, b_own = PyValue_NULL;
    if (!(word & IR_F_LOCAL_C)) {
        c_own = _PyFrame_TakeHome(frame, &_PyFrame_Slots(frame)[IR_C(word)]);
    }
    if (!(word & IR_F_LOCAL_B)) {
        b_own = _PyFrame_TakeHome(frame, &_PyFrame_Slots(frame)[IR_B(word)]);
    }
    _PyValue_XCloseDraining(c_own);
    _PyValue_XCloseDraining(b_own);
    PyErr_SetRaisedException(exc);
}

/* Residual GetItem helper for compiled traces (e.g. GetItem.Getitem entering
 * an uninlined callee): runs _PyRop_Subscript and retires temporary operands
 * on failure so the trace can exit via _PyJIT_SNAP_RAISE. */
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_ResidualGetItem(_PyInterpreterFrame *frame, PyValueBorrow obj,
                       PyValueBorrow key, const _PyIRWord *head)
{
    PyValue result = _PyRop_Subscript(obj, key);
    if (PyValue_IsNull(result)) {
        retire_bc_temps_on_error(frame, head[0]);
    }
    return result;
}

/* Residual Binary / Add helper for compiled traces when no specialized
 * candidate admits the logged facts (or a Python dunder is residual): runs
 * _PyEval_value_binary_op and retires temporary operands on failure so the
 * trace can exit via _PyJIT_SNAP_RAISE. */
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_ResidualBinary(_PyInterpreterFrame *frame, PyValueBorrow lhs,
                      PyValueBorrow rhs, int64_t op, const _PyIRWord *head)
{
    PyValue result = _PyEval_value_binary_op((uint32_t)op, lhs, rhs);
    if (PyValue_IsNull(result)) {
        retire_bc_temps_on_error(frame, head[0]);
    }
    return result;
}

/* ---- Direct 0/1-arg METH_VARARGS & METH_VARARGS|METH_KEYWORDS helpers ---- */

static inline PyTupleObject *
varargs_alloc_tuple1(PyValueBorrow a0)
{
    PyTupleObject *args1 = _Py_FREELIST_ALLOC_VAR_UNCOUNTED_GC(
        PyTupleObject, tuples[0], &PyTuple_Type, 1);
    if (Py_UNLIKELY(args1 == NULL)) {
        return NULL;
    }
    assert(Py_IS_TYPE(args1, &PyTuple_Type) && Py_SIZE(args1) == 1);
    _PyTuple_RESET_HASH_CACHE(args1);
    args1->ob_item[0] = PyValue_DUP(a0);
#ifdef _Py_NO_GC_HEAD
    if (_PyGC_ValueMayBeTracked(a0)) {
        _PyObject_GC_TRACK(args1);
    }
    else if (!PyValue_RefcountOnObject(a0)) {
        _PyObject_SetNoCountedRefs((PyObject *)args1);
    }
#else
    _PyObject_GC_TRACK(args1);
#endif
    return args1;
}

static inline void
varargs_release_tuple1(PyThreadState *tstate, PyTupleObject *args1)
{
#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS)
    if (!Py_UNLIKELY(Py_REFCNT(args1) != 1 ||
                     _PyRuntime.ref_tracer.tracer_func != NULL)) {
        _PyObject_GC_UnTrackIfTracked((PyObject *)args1);
        _PyObject_ClearNoCountedRefs((PyObject *)args1);
        PyValue item0 = args1->ob_item[0];
        args1->ob_item[0] = PyValue_NULL;
        PyValue_XCLOSE(item0);
#ifdef Py_REF_DEBUG
        _Py_DecRefTotal(tstate);
#else
        (void)tstate;
#endif
        if (Py_UNLIKELY(!_Py_FREELIST_PUSH_UNCOUNTED_GC(
                tuples[0], args1, Py_tuple_MAXFREELIST))) {
            PyTuple_Type.tp_free((PyObject *)args1);
        }
        return;
    }
#else
    (void)tstate;
#endif
    Py_DECREF(args1);
}

static Py_NO_INLINE PyObject *
call_cvarargs_check_result_slow(PyThreadState *tstate, void *meth, PyObject *res_o)
{
    PyObject *callable = NULL;
    _PyInterpreterFrame *frame = tstate->current_frame;
    if (frame != NULL && frame->owner != FRAME_OWNED_BY_INTERPRETER &&
        frame->instr_ptr != NULL && frame->ir_words != NULL)
    {
        _PyIRWord w = *frame->instr_ptr;
        int h = (int)IR_HANDLER(w);
        if (_PyIR_HandlerFamily[h] == IR_FAMILY_Call) {
            uint32_t fn_slot = IR_B(w);
            if ((int)fn_slot < _PyFrame_NumSlotsForCodeObject(_PyFrame_GetCode(frame))) {
                PyValue fn_v = frame->slots[fn_slot];
                if (PyValue_IsObject(fn_v)) {
                    PyObject *fn_o = PyValue_AsKnownObjectBorrow(fn_v);
                    if (PyCFunction_CheckExact(fn_o) &&
                        (void *)(uintptr_t)PyCFunction_GET_FUNCTION(fn_o) == meth)
                    {
                        callable = fn_o;
                    }
                    else if (Py_IS_TYPE(fn_o, &PyMethodDescr_Type) &&
                             (void *)(uintptr_t)((PyMethodDescrObject *)fn_o)->d_method->ml_meth == meth)
                    {
                        callable = fn_o;
                    }
                }
            }
        }
    }
    if (callable != NULL) {
        return _Py_CheckFunctionResult(tstate, callable, res_o, NULL);
    }
    return _Py_CheckFunctionResult(tstate, NULL, res_o, "C function");
}

static inline PyValue
call_cvarargs_impl(PyThreadState *tstate, void *meth, PyValueBorrow self,
                   PyObject *args_tuple, int is_kw)
{
    PyObject *self_box = NULL;
    PyObject *self_o;
    if (PyValue_IsNull(self)) {
        self_o = NULL;
    }
    else if (PyValue_IsObject(self)) {
        self_o = PyValue_AsKnownObjectBorrow(self);
    }
    else {
        self_box = PyValue_AsObject(self);
        if (self_box == NULL) {
            return PyValue_NULL;
        }
        self_o = self_box;
    }
    if (_Py_EnterRecursiveCallTstate(tstate, "")) {
        Py_XDECREF(self_box);
        return PyValue_NULL;
    }
    int was_in_call;
    _PyBorrowMark mark = _PyBorrowCall_Enter(tstate, &was_in_call);
    PyObject *res_o;
    if (is_kw) {
        res_o = _PyCFunctionWithKeywords_TrampolineCall(
            (PyCFunctionWithKeywords)(void(*)(void))meth,
            self_o, args_tuple, NULL);
    }
    else {
        res_o = _PyCFunction_TrampolineCall(
            (PyCFunction)(void(*)(void))meth,
            self_o, args_tuple);
    }
    _PyBorrowCall_Exit(tstate, mark, was_in_call);
    _Py_LeaveRecursiveCallTstate(tstate);
    Py_XDECREF(self_box);
    if (Py_UNLIKELY((res_o == NULL) != (_PyErr_Occurred(tstate) != NULL))) {
        res_o = call_cvarargs_check_result_slow(tstate, meth, res_o);
    }
    return res_o == NULL ? PyValue_NULL : PyValue_FromObjectSteal(res_o);
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallCVarargs0(PyThreadState *tstate, void *meth, PyValueBorrow self)
{
    return call_cvarargs_impl(
        tstate, meth, self, (PyObject *)&_Py_SINGLETON(tuple_empty), 0);
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallCVarargs1(PyThreadState *tstate, void *meth, PyValueBorrow self,
                     PyValueBorrow a0)
{
    PyTupleObject *args1 = varargs_alloc_tuple1(a0);
    if (args1 == NULL) {
        return PyValue_NULL;
    }
    PyValue res = call_cvarargs_impl(tstate, meth, self, (PyObject *)args1, 0);
    varargs_release_tuple1(tstate, args1);
    return res;
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallCVarargsKw0(PyThreadState *tstate, void *meth, PyValueBorrow self)
{
    return call_cvarargs_impl(
        tstate, meth, self, (PyObject *)&_Py_SINGLETON(tuple_empty), 1);
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallCVarargsKw1(PyThreadState *tstate, void *meth, PyValueBorrow self,
                       PyValueBorrow a0)
{
    PyTupleObject *args1 = varargs_alloc_tuple1(a0);
    if (args1 == NULL) {
        return PyValue_NULL;
    }
    PyValue res = call_cvarargs_impl(tstate, meth, self, (PyObject *)args1, 1);
    varargs_release_tuple1(tstate, args1);
    return res;
}


/* ---------- Prepared exact unary compiled callback fast path ---------- */

typedef enum {
    UNARY_CB_GENERIC = 0,
    UNARY_CB_VECTORCALL = 1,
    UNARY_CB_PYFUNC = 2,
} UnaryCallbackKind;

typedef struct {
    PyObject *obj;
    _Py_vectorcallvaluefunc vcall;
    UnaryCallbackKind kind;
    int active;
#if defined(_PY_JIT_SUPPORTED)
    _PyObserverActivation act_state;
#endif
} UnaryCallback;

#if defined(_PY_JIT_SUPPORTED)
static inline void
unary_cb_link_activation(PyThreadState *tstate, UnaryCallback *cb)
{
    _Py_EnsureTstateNotNULL(tstate);
    _PyEval_ScopeEnter(&cb->act_state, tstate, 0,
                       (_PyInstr *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR);
    cb->active = 1;
}
#endif

static void
unary_cb_prepare(PyThreadState *tstate, PyValueBorrow callable,
                 UnaryCallback *cb)
{
    cb->obj = NULL;
    cb->vcall = NULL;
    cb->kind = UNARY_CB_GENERIC;
    cb->active = 0;

    if (!PyValue_IsObject(callable)) {
        return;
    }
    PyObject *c = PyValue_AsKnownObjectBorrow(callable);
    cb->obj = c;
    if (PyFunction_Check(c)) {
        PyFunctionObject *func = (PyFunctionObject *)c;
        if (func->func_value_vectorcall != NULL) {
            cb->kind = UNARY_CB_PYFUNC;
#if defined(_PY_JIT_SUPPORTED)
            _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
            if (!tstate_impl->trace_recording &&
                tstate->interp->eval_frame == NULL
#ifdef Py_DEBUG
                && !(tstate->current_frame &&
                     (tstate->current_frame->flags & _PyFRAME_F_LLTRACE))
                && Py_GETENV("PYTHON_LLTRACE") == NULL
#endif
            ) {
                unary_cb_link_activation(tstate, cb);
            }
#endif
        }
        return;
    }
    if (PyCFunction_CheckExact(c) || PyCMethod_CheckExact(c) ||
        Py_IS_TYPE(c, &PyMethodDescr_Type))
    {
        PyTypeObject *tp = Py_TYPE(c);
        Py_ssize_t off = tp->tp_value_vectorcall_offset;
        if (off != 0) {
            _Py_vectorcallvaluefunc f = NULL;
            memcpy(&f, (char *)c + off, sizeof(f));
            if (f != NULL) {
                cb->vcall = f;
                cb->kind = UNARY_CB_VECTORCALL;
            }
        }
    }
}

static void
unary_cb_finish(PyThreadState *tstate, UnaryCallback *cb)
{
#if defined(_PY_JIT_SUPPORTED)
    if (!cb->active) {
        return;
    }
    cb->active = 0;
    _PyEval_ScopeLeave(&cb->act_state);
    (void)tstate;
#else
    (void)tstate;
    (void)cb;
#endif
}

static inline Py_ALWAYS_INLINE PyValue
unary_cb_call_pyfunc_fallback(PyThreadState *tstate, UnaryCallback *cb,
                              PyValueBorrow arg)
{
    PyFunctionObject *function = (PyFunctionObject *)cb->obj;
    if (!Py_UNLIKELY(function->func_value_vectorcall == NULL)) {
        PyValue buf[2] = {PyValue_NULL, PyValue_NULL};
        _PyValue_WindowPut(&buf[1], arg);
        PyValue res = _PyEval_VectorValue(
            tstate, cb->obj, buf + 1,
            1 | PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
        _PyValue_ASSERT_RESULT(tstate, res);
        return res;
    }
    return (_PyValue_CallOneArg)(tstate, PyValue_FromObjectBorrow(cb->obj), arg);
}

#if defined(_PY_JIT_SUPPORTED)
static inline Py_ALWAYS_INLINE int
unary_cb_try_jit_direct(PyThreadState *tstate, UnaryCallback *cb,
                        PyValueBorrow arg, int toggle_in_call, PyValue *out)
{
    PyFunctionObject *function = (PyFunctionObject *)cb->obj;
    uint32_t meta = function->func_call_meta;
    if (Py_UNLIKELY(function->func_value_vectorcall == NULL ||
                    ((uint64_t)(meta & (_Py_FUNC_META_EXACT_FAST |
                                        _Py_FUNC_META_ARGCOUNT_MASK)) !=
                     ((uint64_t)_Py_FUNC_META_EXACT_FAST + 1u))))
    {
        return 0;
    }
    PyCodeObject *code = (PyCodeObject *)function->func_code;
    const _PyCodeExec *exec =
        (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
    if (Py_UNLIKELY(exec == NULL ||
                    (exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0))
    {
        return 0;
    }
    const void *entry0 = eval_vector_jit_entry0(tstate, code, exec);
    if (Py_UNLIKELY(entry0 == NULL)) {
        return 0;
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(code);
    if (Py_UNLIKELY(!_PyThreadState_HasFrameSpace(tstate, nslots))) {
        return 0;
    }
    if (Py_UNLIKELY(_Py_EnterRecursiveCallTstate(tstate, ""))) {
        *out = PyValue_NULL;
        return 1;
    }
    check_invalid_reentrancy();
    _PyHonesty_CHECK(_PyHonesty_PYTHON, "the evaluator's entry");
    eval_datastack_mark mark = eval_datastack_save(tstate);
    CALL_STAT_INC(frames_pushed);
    int first = 1;
    if (1 == exec->const_first && exec->nconst > 0) {
        first += ((int)exec->nconst + 1) & ~1;
    }
    assert(first <= nslots);
    _PyInterpreterFrame *frame =
        _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, first);
    frame->slots[0] = PyValue_DUP(arg);
    if (1 == exec->const_first && (exec->nconst & 1)) {
        frame->slots[1 + exec->nconst] = PyValue_NULL;
    }
    _PyFrame_InitPushed(
        frame, &cb->act_state.activation.entry.frame,
        PyValue_DUP(_PyValue_PointerBorrow((PyObject *)function)),
        exec);
    tstate->current_frame = frame;
    EVAL_CALL_STAT_INC(EVAL_CALL_FUNCTION_VECTORCALL);
    EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
    EVAL_CALL_STAT_INC(EVAL_CALL_TOTAL);
    CALL_STAT_INC(pyeval_calls);
    tstate->interp->ceval.jit_handoffs++;

    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    _PyBorrowStack *borrow = &tstate_impl->borrow;
    if (toggle_in_call) {
        borrow->in_call = 0;
    }
    cb->act_state.activation.observing = 0;
    const void *fast_entry;
    PyValue result;
    if (eval_can_enter_fast_from_c(tstate, frame, &fast_entry)) {
        uint64_t bail_kind = 0, bail_aux = 0;
        _PyInterpreterFrame *entry_frame = &cb->act_state.activation.entry.frame;
        result = _PyMethodTarget_EnterFastFromC(
            tstate, frame, entry_frame, fast_entry, &bail_kind, &bail_aux);
        if (!Py_UNLIKELY(PyValue_IsNull(result))) {
            assert(tstate->current_frame == entry_frame);
            tstate->current_frame = entry_frame->previous;
        }
        else {
            result = eval_fast_bail_from_c(tstate, entry_frame,
                                           bail_kind, bail_aux);
        }
    }
    else {
        result = ir_call_jit_entry(
            tstate, frame, frame->instr_ptr, (_PyIRTailFn)entry0);
    }
    assert(tstate_impl->eval_activation == &cb->act_state.activation);
    assert(tstate_impl->trace_activation != &cb->act_state.activation);
    assert(tstate->current_frame == cb->act_state.activation.entry.frame.previous);
    assert(borrow->eval_floor == cb->act_state.floor);
    _PyBorrowScope_Exit(tstate, cb->act_state.floor);
    if (toggle_in_call) {
        borrow->in_call = cb->act_state.outer_in_call;
    }
    eval_datastack_assert_restored(tstate, mark);
    _PyValue_ASSERT_RESULT(tstate, result);
    *out = result;
    return 1;
}
#endif

static inline Py_ALWAYS_INLINE int
unary_cb_minmax_compare(PyValueBorrow val, PyValueBorrow maxval, int op)
{
    assert(op == Py_LT || op == Py_GT);
    if (PyValue_IsInlineInt(val) && PyValue_IsInlineInt(maxval)) {
        int64_t a = PyValue_InlineInt64(val);
        int64_t b = PyValue_InlineInt64(maxval);
        return op == Py_LT ? (a < b) : (a > b);
    }
    if (PyValue_IsInlineFloat(val) && PyValue_IsInlineFloat(maxval)) {
        double a = PyValue_InlineFloat(val);
        double b = PyValue_InlineFloat(maxval);
        return op == Py_LT ? (a < b) : (a > b);
    }
    return _PyValue_RichCompareBool(val, maxval, op);
}

/* Consume owned (item, val) and update the incumbent (*maxitem, *maxval).
 * Returns 0 on success, -1 on comparison error (both item and val closed). */
static inline Py_ALWAYS_INLINE int
unary_cb_minmax_update(PyValue item, PyValue val, int op,
                       PyValue *maxitem, PyValue *maxval)
{
    if (Py_UNLIKELY(PyValue_IsNull(*maxval))) {
        *maxitem = item;
        *maxval = val;
        return 0;
    }
    int cmp = unary_cb_minmax_compare(
        PyValue_Borrow(val), PyValue_Borrow(*maxval), op);
    if (Py_UNLIKELY(cmp < 0)) {
        _PyValue_XCloseDraining(val);
        _PyValue_XCloseDraining(item);
        return -1;
    }
    if (cmp > 0) {
        PyValue old_val = *maxval;
        PyValue old_item = *maxitem;
        *maxval = val;
        *maxitem = item;
        _PyValue_XCloseDraining(old_val);
        _PyValue_XCloseDraining(old_item);
    }
    else {
        _PyValue_XCloseDraining(item);
        _PyValue_XCloseDraining(val);
    }
    return 0;
}

Py_NO_INLINE CALL_NO_STACK_PROTECTOR int
(_PyUnaryCallback_MinMax)(PyThreadState *tstate, PyValueBorrow keyfunc,
                          PyObject *it, const PyValue *args, Py_ssize_t nargs,
                          int op, PyValue *out_item)
{
    assert(op == Py_LT || op == Py_GT);
    UnaryCallback cb;
    unary_cb_prepare(tstate, keyfunc, &cb);

    PyValue maxitem = PyValue_NULL;
    PyValue maxval = PyValue_NULL;
    PyValue item = PyValue_NULL;
    PyValue val = PyValue_NULL;

#if defined(_PY_JIT_SUPPORTED)
    if (cb.kind == UNARY_CB_PYFUNC && cb.active && it != NULL) {
        while (1) {
            _PyStatusValue step = _PyValue_IterNext(it);
            if (Py_UNLIKELY(step.status != PYGEN_NEXT)) {
                if (step.status == PYGEN_ERROR) {
                    goto fail;
                }
                break;
            }
            item = step.value;
            if (Py_UNLIKELY(!unary_cb_try_jit_direct(
                    tstate, &cb, PyValue_Borrow(item), 1, &val)))
            {
                val = unary_cb_call_pyfunc_fallback(
                    tstate, &cb, PyValue_Borrow(item));
            }
            if (Py_UNLIKELY(PyValue_IsNull(val))) {
                goto fail_item;
            }
            if (Py_UNLIKELY(unary_cb_minmax_update(
                    item, val, op, &maxitem, &maxval) < 0))
            {
                goto fail;
            }
        }
        goto done;
    }
#endif

    if (cb.kind == UNARY_CB_VECTORCALL && it != NULL) {
        PyValue buf[2] = {PyValue_NULL, PyValue_NULL};
        while (1) {
            _PyStatusValue step = _PyValue_IterNext(it);
            if (Py_UNLIKELY(step.status != PYGEN_NEXT)) {
                if (step.status == PYGEN_ERROR) {
                    goto fail;
                }
                break;
            }
            item = step.value;
            _PyValue_WindowPut(&buf[1], PyValue_Borrow(item));
            val = cb.vcall(tstate, cb.obj, buf + 1,
                           1 | PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
            _PyValue_ASSERT_RESULT(tstate, val);
            if (Py_UNLIKELY(PyValue_IsNull(val))) {
                goto fail_item;
            }
            if (Py_UNLIKELY(unary_cb_minmax_update(
                    item, val, op, &maxitem, &maxval) < 0))
            {
                goto fail;
            }
        }
        goto done;
    }

    while (1) {
        if (it == NULL) {
            if (nargs-- <= 0) {
                break;
            }
            item = PyValue_DUP(PyValue_Borrow(*args++));
        }
        else {
            _PyStatusValue step = _PyValue_IterNext(it);
            if (step.status == PYGEN_ERROR) {
                goto fail;
            }
            if (step.status == PYGEN_RETURN) {
                break;
            }
            item = step.value;
        }

        if (cb.kind == UNARY_CB_PYFUNC) {
#if defined(_PY_JIT_SUPPORTED)
            if (!Py_UNLIKELY(!cb.active) &&
                !Py_UNLIKELY(!unary_cb_try_jit_direct(
                    tstate, &cb, PyValue_Borrow(item), 1, &val)))
            {
                /* val populated */
            }
            else
#endif
            {
                val = unary_cb_call_pyfunc_fallback(
                    tstate, &cb, PyValue_Borrow(item));
            }
        }
        else if (cb.kind == UNARY_CB_VECTORCALL) {
            PyValue buf[2] = {PyValue_NULL, PyValue_NULL};
            _PyValue_WindowPut(&buf[1], PyValue_Borrow(item));
            val = cb.vcall(tstate, cb.obj, buf + 1,
                           1 | PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
            _PyValue_ASSERT_RESULT(tstate, val);
        }
        else {
            val = (_PyValue_CallOneArg)(tstate, keyfunc, PyValue_Borrow(item));
        }

        if (Py_UNLIKELY(PyValue_IsNull(val))) {
            goto fail_item;
        }
        if (Py_UNLIKELY(unary_cb_minmax_update(
                item, val, op, &maxitem, &maxval) < 0))
        {
            goto fail;
        }
    }

done:
    unary_cb_finish(tstate, &cb);
    _PyValue_XCloseDraining(maxval);
    *out_item = maxitem;
    return 1;

fail_item:
    unary_cb_finish(tstate, &cb);
    _PyValue_XCloseDraining(item);
    _PyValue_XCloseDraining(maxval);
    _PyValue_XCloseDraining(maxitem);
    *out_item = PyValue_NULL;
    return 0;
fail:
    unary_cb_finish(tstate, &cb);
    _PyValue_XCloseDraining(maxval);
    _PyValue_XCloseDraining(maxitem);
    *out_item = PyValue_NULL;
    return 0;
}

Py_NO_INLINE CALL_NO_STACK_PROTECTOR Py_ssize_t
(_PyUnaryCallback_MapSlice)(PyThreadState *tstate, PyValueBorrow callable,
                            const PyValue *items, PyValue *keys, Py_ssize_t n)
{
    if (n <= 0) {
        return 0;
    }
    UnaryCallback cb;
    unary_cb_prepare(tstate, callable, &cb);
    Py_ssize_t i = 0;

    if (cb.kind == UNARY_CB_PYFUNC) {
#if defined(_PY_JIT_SUPPORTED)
        if (cb.active) {
            _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
            tstate_impl->borrow.in_call = 0;
            for (; i < n; i++) {
                PyValue res;
                if (!Py_UNLIKELY(!unary_cb_try_jit_direct(
                        tstate, &cb, PyValue_Borrow(items[i]), 0, &res)))
                {
                    if (Py_UNLIKELY(PyValue_IsNull(res))) {
                        break;
                    }
                    keys[i] = res;
                }
                else {
                    tstate_impl->borrow.in_call = cb.act_state.outer_in_call;
                    res = unary_cb_call_pyfunc_fallback(
                        tstate, &cb, PyValue_Borrow(items[i]));
                    tstate_impl->borrow.in_call = 0;
                    if (Py_UNLIKELY(PyValue_IsNull(res))) {
                        break;
                    }
                    keys[i] = res;
                }
            }
            unary_cb_finish(tstate, &cb);
            return i;
        }
#endif
        for (; i < n; i++) {
            PyValue res = unary_cb_call_pyfunc_fallback(
                tstate, &cb, PyValue_Borrow(items[i]));
            if (Py_UNLIKELY(PyValue_IsNull(res))) {
                break;
            }
            keys[i] = res;
        }
        return i;
    }

    if (cb.kind == UNARY_CB_VECTORCALL) {
        PyValue buf[2] = {PyValue_NULL, PyValue_NULL};
        for (; i < n; i++) {
            _PyValue_WindowPut(&buf[1], PyValue_Borrow(items[i]));
            PyValue res = cb.vcall(tstate, cb.obj, buf + 1,
                                   1 | PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
            _PyValue_ASSERT_RESULT(tstate, res);
            if (Py_UNLIKELY(PyValue_IsNull(res))) {
                break;
            }
            keys[i] = res;
        }
        return i;
    }

    for (; i < n; i++) {
        PyValue res = (_PyValue_CallOneArg)(tstate, callable,
                                            PyValue_Borrow(items[i]));
        if (Py_UNLIKELY(PyValue_IsNull(res))) {
            break;
        }
        keys[i] = res;
    }
    return i;
}
