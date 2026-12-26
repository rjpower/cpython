/* The call protocol: operand release, native calls, frame push and retire for
 * calls, and binding.  Included only by ceval_shared.h. */

#ifndef Py_CEVAL_CALL_H
#define Py_CEVAL_CALL_H

#ifndef Py_CEVAL_SHARED_H
#  error "include ceval_shared.h, not this header"
#endif

/* The word after the call that starts at current: the pc to which its
 * callee returns.  A call is a head and its operand words. */
static inline _PyInstr *
call_return_pc(_PyInstr *current)
{
    return current + _PyIR_CallWordLength(FT_ATOMIC_LOAD_UINT64_RELAXED(*current));
}

/* The release of one temporary home of a call: the owner gives up its home,
 * and a count that is not the last closes at once, which runs nothing.
 * Returns 1 and leaves the owner in its home when it holds the last count,
 * which _PyEval_call_release_rest() closes.  A home may be NULL: a self operand's
 * is, and a callable that a Python callee took from its home. */
static inline Py_ALWAYS_INLINE int
call_release_home(PyValue *slots, uint32_t home)
{
    PyValue owner = slots[home];
    if (PyValue_RefcountOnObject(owner)) {
        if (Py_REFCNT(BITS_TO_PTR(owner)) <= 1) {
            return 1;
        }
        Py_DECREF_MORTAL(BITS_TO_PTR(owner));
    }
    slots[home] = PyValue_NULL;
    return 0;
}

/* The release pass over what a native call of at most IR_OPERANDS_PER_WORD
 * operands owes: its temporary operands, which are all in the first operand
 * word, and its callable, each taken from its home before it closes.  The
 * facts of the word say what is owed (IR_F_CALL_OWES_CALLABLE and
 * IR_F_CALL_OWES_OPERANDS), so a call that names only locals reads none of
 * them.  OPERANDS is the number of operands that name slots: all of the
 * word's, but the names of a CALL_KW.  A local is only borrowed, and so is
 * the home named DST, which the caller has written.
 *
 * An owner that holds the last count is left in its home, which keeps the
 * loop free of deallocations (and so of the registers that a call would cost
 * every handler); the others close at once, which runs nothing.  The return
 * value says whether a pass is still owed, and _PyEval_call_release_rest() makes it. */
static inline Py_ALWAYS_INLINE int
call_release_pass(PyValue *slots, const _PyIRWord *head, _PyIRWord word,
                  int operands, uint32_t dst)
{
    static_assert(IR_OPERANDS_PER_WORD == 4, "unrolled for 4 operands per word");
    int owed = 0;
    if (word & IR_F_CALL_OWES_OPERANDS) {
        assert(operands <= IR_OPERANDS_PER_WORD);
        _PyIRWord ops = head[1];
        uint64_t homes = ops >> 16;
#define CALL_RELEASE_OP(K) \
        if (operands > (K)) { \
            uint32_t home_ = (uint32_t)((homes >> (12 * (K))) & IR_FIELD_MAX); \
            if (home_ != dst && !(ops & (IR_F_LOCAL_A << (K)))) { \
                owed |= call_release_home(slots, home_); \
            } \
        }
        CALL_RELEASE_OP(0)
        CALL_RELEASE_OP(1)
        CALL_RELEASE_OP(2)
        CALL_RELEASE_OP(3)
#undef CALL_RELEASE_OP
    }
    if (word & IR_F_CALL_OWES_CALLABLE) {
        owed |= call_release_home(slots, IR_B(word));
    }
    return owed;
}

/* The pass for any count of operands, and the one that call_release_pass()
 * owes.  It reads the fields and the slot-class flags of the words, not the
 * facts of the head, so a call that has not stored its result may name a dst
 * that nothing went to (UINT32_MAX).  It walks the operand words, four
 * operands to a word, and moves the owners that hold the last count to
 * OWNERS, which then close in reverse order, so that all of them have left
 * the frame before the first deallocation can run Python (handlers81
 * rule 5). */
static inline Py_ALWAYS_INLINE void
call_release_owners(PyValue *slots, const _PyIRWord *head, _PyIRWord word,
                    int operands, uint32_t dst, PyValue *owners)
{
    int last = 0;
#define CALL_DETACH(HOME) \
    do { \
        uint32_t home_ = (HOME); \
        PyValue owner_ = slots[home_]; \
        slots[home_] = PyValue_NULL; \
        if (PyValue_RefcountOnObject(owner_)) { \
            if (Py_REFCNT(BITS_TO_PTR(owner_)) <= 1) { \
                owners[last++] = owner_; \
            } \
            else { \
                Py_DECREF_MORTAL(BITS_TO_PTR(owner_)); \
            } \
        } \
    } while (0)
    for (int w = 0, left = operands; left > 0;
         w++, left -= IR_OPERANDS_PER_WORD)
    {
        _PyIRWord ops = head[1 + w];
        uint64_t homes = ops >> 16;
        int count = left < IR_OPERANDS_PER_WORD ? left : IR_OPERANDS_PER_WORD;
        for (int k = 0; k < count; k++, homes >>= 12) {
            uint32_t home = (uint32_t)(homes & IR_FIELD_MAX);
            if (home != dst && !(ops & (IR_F_LOCAL_A << k))) {
                CALL_DETACH(home);
            }
        }
    }
    uint32_t callable = IR_B(word);
    if (callable != dst && !(word & IR_F_LOCAL_B)) {
        CALL_DETACH(callable);
    }
#undef CALL_DETACH
    while (last > 0) {
        PyValue_XCLOSE(owners[--last]);
    }
}

Py_NO_INLINE void
_PyEval_call_release_rest(PyValue *slots, const _PyIRWord *head, _PyIRWord word,
                  int operands, uint32_t dst);

/* Release the temporary operands and the callable of a call: its owners that
 * hold other counts at once, and the rest out of line.  A longer call than
 * one operand word holds is all out of line. */
static inline Py_ALWAYS_INLINE void
call_release_operands(PyValue *slots, const _PyIRWord *head, _PyIRWord word,
                      int operands, uint32_t dst)
{
    if (Py_UNLIKELY(((word & IR_F_CALL_OWES_OPERANDS) &&
                     operands > IR_OPERANDS_PER_WORD) ||
                    call_release_pass(slots, head, word, operands, dst))) {
        _PyEval_call_release_rest(slots, head, word, operands, dst);
    }
}

/* The result of a native call, which the handler computed from the operand
 * homes themselves: store it in dst, then release the call's temporaries
 * (call_release_operands).  The result goes first (handlers81 rules 6 and 7),
 * so a dst that is one of the temporary homes, or a local, displaces its old
 * value, which the caller closes last (ir_old). */
static inline Py_ALWAYS_INLINE PyValue
call_publish(_PyInterpreterFrame *frame, const _PyIRWord *head, _PyIRWord word,
             PyValue result, int operands)
{
    PyValue *slots = _PyFrame_Slots(frame);
    uint32_t dst = IR_A(word);
    PyValue displaced = slots[dst];
    _PyValue_CheckHome(result);
    slots[dst] = result;
    call_release_operands(slots, head, word, operands, dst);
    return displaced;
}

/* The same for any count, across the operand words after head: from operand
 * FIRST on, N operands, four to a word. */
static inline Py_ALWAYS_INLINE void
call_gather_words(PyValue *slots, const _PyIRWord *head, int first, int n,
                  PyValue *args)
{
    int w = first / IR_OPERANDS_PER_WORD;
    int s = first % IR_OPERANDS_PER_WORD;
    for (; n > 0; w++, s = 0) {
        int count = IR_OPERANDS_PER_WORD - s;
        if (count > n) {
            count = n;
        }
        CALL_NATIVE_GATHER(&head[w], slots, s, count, args);
        args += count;
        n -= count;
    }
}

/* The native vectorcall of a call, on its operands as they stand in their
 * homes: they are borrowed for the call, as a temporary cannot change and a
 * local's old value survives a write through its frame's proxy.  The caller
 * publishes the result, which releases the temporaries.  The arguments follow
 * the self slot, which is NULL at run time for a class attribute that is not
 * a method.  receiver, if it is not NULL, goes before them: the self of a
 * bound method that the call expanded.  keywords: the last operand is the
 * index of the keyword names in co_consts. */
static inline Py_ALWAYS_INLINE PyValue
call_vector_impl(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 const _PyIRWord *head, PyValueBorrow callable, PyValue receiver,
                 int keywords)
{
    _PyIRWord word = *head;
    PyValue *slots = _PyFrame_Slots(frame);
    int operands = (int)IR_C(word) - keywords;
    int first = (word & IR_F_NO_SELF) == 0 &&
        PyValue_IsNull(slots[_PyIR_CallOperand(head, 0)]);
    int lead = !PyValue_IsNull(receiver);
    int nargs = lead + operands - first;
    PyValue small[16];
    PyValue *args = small;
    if (nargs > (int)Py_ARRAY_LENGTH(small)) {
        args = PyMem_Malloc((size_t)nargs * sizeof(PyValue));
        if (args == NULL) {
            PyErr_NoMemory();
            return PyValue_NULL;
        }
    }
    if (lead) {
        args[0] = receiver;
    }
    if (operands <= IR_OPERANDS_PER_WORD) {
        CALL_NATIVE_GATHER(head, slots, first, operands - first, args + lead);
    }
    else {
        call_gather_words(slots, head, first, operands - first, args + lead);
    }
    PyObject *names = NULL;
    size_t positional = (size_t)nargs;
    if (keywords) {
        names = PyValue_AsKnownObjectBorrow(PyTuple_GET_VALUE(
            _PyFrame_GetCode(frame)->co_consts,
            _PyIR_CallOperand(head, (int)IR_C(word) - 1)));
        positional -= (size_t)PyTuple_GET_SIZE(names);
    }
    PyValue result = _PyValue_VectorcallTstate(tstate, callable, args,
                                               positional, names);
    if (args != small) {
        PyMem_Free(args);
    }
    return result;
}

/* call_take_fields, _PyEval_call_take_loop, call_take_operands, and
 * _PyRop_TakeRange live in Include/internal/pycore_rop_leaves.h. */

/* The function of the call at head as an owner for its callee: a temporary
 * moves out of its home and a local is counted.  expanded: callable is a
 * bound method, whose function is counted; the method stays in its home. */
static inline Py_ALWAYS_INLINE PyValue
call_exact_function(PyValue *slots, _PyIRWord word, PyValueBorrow callable,
                    int expanded)
{
    if (expanded) {
        PyMethodObject *method =
            (PyMethodObject *)PyValue_AsKnownObjectBorrow(callable);
        return PyValue_DUP(PyValue_FromObjectBorrow(method->im_func));
    }
    PyValue *home = &slots[IR_B(word)];
    PyValue function = *home;
    if (Py_UNLIKELY(word & IR_F_LOCAL_B)) {
        return PyValue_DUP(function);
    }
    *home = PyValue_NULL;
    return function;
}

/* Move the operands of the call at head, whose callee takes exactly these
 * arguments, to arguments, the first slots of its frame: a temporary moves
 * and a local is counted.  The self operand is NULL at run time for a class
 * attribute that is not a method: the arguments follow its slot. */
static inline Py_ALWAYS_INLINE void
call_fill_exact(PyValue *slots, const _PyIRWord *head, _PyIRWord word,
                int call_state, PyValue *arguments)
{
    int skip = (word & IR_F_NO_SELF) == 0 && !(call_state & CALL_SELF_PRESENT);
    call_take_operands(slots, head, skip, (int)IR_C(word) - skip, arguments);
}

Py_NO_INLINE void
_PyRop_SpendArgs(_PyInterpreterFrame *frame, const _PyIRWord *head,
                 const PyValue *kept);

/* The owner of operand K of the call word that has OPS as its first operand
 * word, or nothing for a local's home and for the home kept, which the call's
 * result now holds */
static inline Py_ALWAYS_INLINE PyValue
_PyRop_TakeArg(_PyInterpreterFrame *frame, _PyIRWord ops, const PyValue *kept,
               const int k)
{
    PyValue *home = &_PyFrame_Slots(frame)[(ops >> (16 + 12 * k)) & IR_FIELD_MAX];
    if (home == kept || (ops & (IR_F_LOCAL_A << k))) {
        return PyValue_NULL;
    }
    return _PyFrame_TakeHome(frame, home);
}

/* _PyRop_SpendArgs for a call of OPERANDS slot operands, a constant that fits
 * the first operand word (the arm switches on the count, rop_cgen.py
 * emit_spend_args): the walk is unrolled, and every temporary's home is
 * cleared before the first close, which runs in reverse order. */
static inline Py_ALWAYS_INLINE void
_PyRop_SpendArgsN(_PyInterpreterFrame *frame, const _PyIRWord *head,
                  const PyValue *kept, const int operands)
{
    assert(operands == _PyIR_CallSlotOperands(head[0]));
    _PyIRWord ops = head[1];
    PyValue v0 = _PyRop_TakeArg(frame, ops, kept, 0);
    PyValue v1 = operands > 1 ? _PyRop_TakeArg(frame, ops, kept, 1) : PyValue_NULL;
    PyValue v2 = operands > 2 ? _PyRop_TakeArg(frame, ops, kept, 2) : PyValue_NULL;
    PyValue v3 = operands > 3 ? _PyRop_TakeArg(frame, ops, kept, 3) : PyValue_NULL;
    if (operands > 3) {
        _PyValue_XCloseDraining(v3);
    }
    if (operands > 2) {
        _PyValue_XCloseDraining(v2);
    }
    if (operands > 1) {
        _PyValue_XCloseDraining(v1);
    }
    _PyValue_XCloseDraining(v0);
}

Py_NO_INLINE void _PyRop_SpendArgs1(_PyInterpreterFrame *, const _PyIRWord *, const PyValue *);
Py_NO_INLINE void _PyRop_SpendArgs2(_PyInterpreterFrame *, const _PyIRWord *, const PyValue *);
Py_NO_INLINE void _PyRop_SpendArgs3(_PyInterpreterFrame *, const _PyIRWord *, const PyValue *);
Py_NO_INLINE void _PyRop_SpendArgs4(_PyInterpreterFrame *, const _PyIRWord *, const PyValue *);

Py_NO_INLINE int
_PyEval_gen_prologue_run(PyThreadState *tstate, PyGenObject *gen, PyCodeObject *code);

/* _PyEval_gen_prologue_run() for the code that has one: most generator functions have
 * no cell variables and are not generator expressions (whose first traceable
 * word follows the prelude); their entry RESUME follows the Start word. */
static inline Py_ALWAYS_INLINE int
gen_prologue(PyThreadState *tstate, PyGenObject *gen, PyCodeObject *code)
{
    const _PyCodeExec *exec = code->_co_exec;
    if (code->co_ncellvars == 0 &&
        exec->first_traceable == (uint32_t)_PyIR_StartWords(exec->words)) {
        return 0;
    }
    return _PyEval_gen_prologue_run(tstate, gen, code);
}

/* The generator that the call at head creates, when the callee is a generator
 * function that takes exactly these arguments (CALL_PY_GENERATOR): the
 * operands fill its frame, with no frame of the thread.  The method operand
 * of an expanded call is not a form of it.  The null value is an error. */
static inline Py_ALWAYS_INLINE PyValue
call_new_generator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   const _PyIRWord *head, _PyIRWord word, PyValueBorrow callable,
                   int call_state)
{
    assert(!(call_state & CALL_EXPANDED));
    PyValue *slots = _PyFrame_Slots(frame);
    PyFunctionObject *func =
        (PyFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(callable);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    PyValue function = call_exact_function(slots, word, callable, 0);
    PyGenObject *gen = _PyGen_NewCall(tstate, function, NULL, code, frame);
    if (gen == NULL) {
        return PyValue_NULL;
    }
    call_fill_exact(slots, head, word, call_state, gen->gi_iframe.slots);
    if (gen_prologue(tstate, gen, code) < 0) {
        _PyGen_DiscardCall(gen);
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal((PyObject *)gen);
}

static inline Py_ALWAYS_INLINE int
call_refresh(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyInstr *current)
{
    int status = value_operation_refresh(tstate, frame, current, PyValue_NULL);
    if (status == 0) {
        return 0;
    }
    if (!value_frame_is_current(tstate, frame)) {
        _PyEval_value_revalidation_error(
            "call preparation changed the active frame");
        return -1;
    }
    return status;
}

/* The word of an immortal or caller-pinned object for a monitoring argument:
 * uncounted, never closed. */
static inline PyValue
borrowed_word(PyObject *obj)
{
    PyValue word;
    _PyValue_WindowFromObjects(&word, &obj, 1);
    return word;
}

typedef struct {
    PyThreadState *tstate;
    _PyInterpreterFrame *frame;
    PyCodeObject *code;
    Py_ssize_t current_word;
    Py_ssize_t next_word;
} _PyNativeCallPublication;

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic pop
#elif defined(_MSC_VER) /* MS_WINDOWS */
#  pragma warning(pop)
#endif

/* What the binding of a call makes: the frame of a function, which the
 * evaluator runs, or the object that a call of a generator function creates
 * (a generator, coroutine or async generator, whose frame no thread runs).
 * Neither is an error, with the exception set. */
typedef struct {
    _PyInterpreterFrame *frame;
    PyGenObject *gen;
} _PyBound;

/* Generic calls.
 *
 * The generic CALL, CALL_KW and CALL_FUNCTION_EX, their instrumented forms
 * and the guarded calls that missed their binding plan run here, on the
 * operand helpers that the specialized handlers use.  A call reads its
 * operands once, in place: the callable is field B of the head and operand k
 * is the slot that the k-th field of the operand words names.  The values
 * the call holds across a step that can run Python are explicit: a view of a
 * bound method's function and receiver, which the method operand keeps alive,
 * the tuple of a CALL_FUNCTION_EX, which the call owns, and the references
 * that a Python callee takes.  Everything else is read from the homes again,
 * and a temporary cannot change while the call runs: Python cannot see it,
 * and a local's old value survives a write through its frame's proxy.  After
 * a step that can run Python the frame is checked and its instr_ptr is the
 * call's again (call_refresh).
 *
 * A Python callee takes its arguments from the operands (a temporary moves,
 * a local is counted) after every test, and the child is current before the
 * first release, which is the method operand's.  A native callee borrows
 * them, and the result is published first (call_publish).  An error
 * leaves the operands that the call did not move in their homes, which the
 * unwinder clears. */

/* The first argument that a CALL event reports, as a view: the receiver or
 * the self operand, else the first argument.  NULL if the call has none. */
static inline PyValue
call_first_argument(const PyValue *slots, const _PyIRWord *head,
                    PyValue receiver, int keywords)
{
    if (!PyValue_IsNull(receiver)) {
        return receiver;
    }
    _PyIRWord word = *head;
    int skip = call_skipped_operands(slots, head, word);
    if ((int)IR_C(word) - keywords <= skip) {
        return PyValue_NULL;
    }
    return slots[_PyIR_CallOperand(head, skip)];
}

_Py_COLD_FUNCTION int
_PyEval_call_monitor(PyThreadState *tstate, _PyInterpreterFrame *frame,
             _PyInstr *head, PyValueBorrow callable, PyValue first);

/* The child frame is bound and the caller's operands are in it: the
 * caller's links for the call, and the child, unstarted (at its Start word)
 * or a generator's, current.  A release after this runs with the child
 * current, so that a frame walk (a __code__ assignment in a finalizer,
 * _PyFrame_OwnCodeOfFunction) sees it; the push wrote its code and owner. */
static inline Py_ALWAYS_INLINE void
call_commit(PyThreadState *tstate, _PyInterpreterFrame *frame,
            _PyInstr *head, _PyInterpreterFrame *child)
{
    assert(child->previous == frame);
    frame->return_slot = (uint16_t)IR_A(*head);
    frame->return_pc = call_return_pc(head);
    tstate->current_frame = child;
}

/* The most arguments that fill a *args tuple, and the most keyword-only
 * parameters, that the binding below handles: it holds their values in
 * arrays. */
#define CALL_BIND_EXTRAS_MAX _Py_CALL_BIND_EXTRAS_MAX
#define CALL_BIND_KWONLY_MAX _Py_CALL_BIND_SLOTS_MAX

Py_NO_INLINE void
_PyEval_call_bind_discard(PyValue *kwdefaults, unsigned int kwonly_mask,
                  PyObject *extras, PyObject *kwargs);

Py_NO_INLINE int
_PyEval_call_bind_kwdefaults(PyFunctionObject *func, PyCodeObject *code,
                     unsigned int kwonly_mask, PyValue *kwdefaults);

Py_NO_INLINE PyObject *
_PyEval_call_bind_extras(PyValue *slots, _PyInstr *head, PyObject *tuple, int skip,
                 int filled, int lead, int extras);

Py_NO_INLINE PyObject *
_PyEval_call_bind_kwargs(_PyInterpreterFrame *frame, PyValue *slots, _PyInstr *head,
                 _PyIRWord word, int skip, int lead, int positional,
                 int kwcount, const uint16_t *destinations);

Py_NO_INLINE void
_PyEval_call_bind_take_rest(PyValue *slots, _PyInstr *head, int skip, int lead,
                    int filled, int extras, int positional, int kwcount,
                    const uint16_t *destinations, PyValue *base);

/* The items of the **kwargs dict of a CALL_FUNCTION_EX, bound by name:
 * dests[i] is the slot that item i fills (a positional-or-keyword or
 * keyword-only parameter), or _Py_CALL_BIND_TO_KWARGS for a name that no
 * parameter has, which the callee's **kwargs takes.  The items are views of
 * the dict, which the call's operand keeps alive and unchanged until the
 * frame is complete. */
#define CALL_BIND_DICT_MAX 16

typedef struct {
    int count;
    uint16_t dests[CALL_BIND_DICT_MAX];
    PyValueBorrow keys[CALL_BIND_DICT_MAX];
    PyValueBorrow values[CALL_BIND_DICT_MAX];
} _CallDict;

Py_NO_INLINE PyObject *
_PyEval_call_bind_dict_kwargs(const _CallDict *items);

Py_NO_INLINE _PyCallResult
_PyEval_call_publish_object(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *head, _PyIRWord word, PyGenObject *gen,
                    int operands);

/* Push the frame of the Python function callable, and fill it as the
 * evaluator binds a call, from the positional arguments (the receiver of an
 * expanded bound method, then the operands of the call at head after the
 * self operand that was NULL, or the items of tuple for a CALL_FUNCTION_EX)
 * and, for a CALL_KW, the keywords, which the plan maps to parameters: the
 * call needs no per-call search of names.  The plan (pycore_feedback.h)
 * says the rest: which parameters take defaults, which keyword-only
 * parameters take their __kwdefaults__ entry, and whether *args and
 * **kwargs are empty, filled or pending.  The call reads only what the plan
 * leaves to the function: the length of __defaults__ and the
 * __kwdefaults__ dict.  The caller has shown that callable is a Python
 * function that a frame may be pushed for (PEP 523 is not hooked, the
 * function version or call_is_python_function()).
 *
 * Every test and every allocation precedes the first move, so on a miss
 * (status 1) nothing happened and the operands are as they were: the caller
 * runs the call generically, which binds anything else and reports each
 * error with its message.  A hit leaves the child bound and unstarted.  An
 * allocation failure is an error (status -1) with the operands untouched.
 * receiver, if it is not NULL, is the self of an expanded bound method:
 * callable is its function, and the method operand is released once the
 * child is linked.  A tuple call leaves the operands and the tuple to the
 * caller.
 *
 * A call of a generator function (_Py_CALL_BIND_GENERATOR) creates the
 * generator with _PyGen_NewCall, the one creation routine, binds the
 * arguments into its frame and runs gen_prologue; the call's result is the
 * generator, published by _PyEval_call_publish_object as the generic path publishes
 * it, and the status is 0 with no child. */
static inline Py_ALWAYS_INLINE _PyCallResult
call_bind_core(PyThreadState *tstate, _PyInterpreterFrame *frame,
               _PyInstr *head, PyValueBorrow callable, PyValue receiver,
               const _PyBindPlan *plan, PyObject *tuple,
               const _CallDict *items, int simple)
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
    PyFunctionObject *func =
        (PyFunctionObject *)_PyValue_AsKnownObjectBorrowPointer(callable);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    int lead = !PyValue_IsNull(receiver);
    int skip = 0;
    if (tuple == NULL) {
        skip = call_skipped_operands(slots, head, word);
        if (Py_UNLIKELY(skip != !!(bits & _Py_CALL_BIND_SKIP))) {
            return (_PyCallResult){1, NULL};
        }
    }
    /* A simple plan (not _Py_CALL_BIND_GENERAL) needs no *args tuple, no
     * **kwargs dict, no keyword-only default and no generator: the binding
     * of the common call is the straight line of this function. */
    int generator = !simple && (bits & _Py_CALL_BIND_GENERATOR) != 0;
    if (!simple && tuple != NULL && generator) {
        /* The caller releases a tuple call's operands once it has a child,
         * which a generator call does not have. */
        return (_PyCallResult){1, NULL};
    }
    if (Py_UNLIKELY(!generator &&
        !_PyThreadState_HasStackSpace(tstate, code->co_framesize))) {
        return (_PyCallResult){1, NULL};
    }
    int argcount = code->co_argcount;
    int kwcount = plan->keywords;
    int positional = plan->positional;
    int filled = plan->filled;
    int extras = simple ? 0 : positional - filled;
    const uint16_t *destinations = items != NULL ? items->dests : plan->keyword_dest;
    /* The positional parameters that no argument and no keyword fills take a
     * default: the function's own, which a function of the same code may
     * have changed, so its length is tested: it covers need slots. */
    PyObject *defaults = func->func_defaults;
    Py_ssize_t ndefaults = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
    int need = plan->need;
    if (Py_UNLIKELY((size_t)(ndefaults - need) > (size_t)(argcount - need))) {
        return (_PyCallResult){1, NULL};
    }
    unsigned int kwonly_mask = simple ? 0 : plan->kwonly_mask;
    PyValue kwdefaults[CALL_BIND_KWONLY_MAX];
    if (!simple && kwonly_mask &&
        !_PyEval_call_bind_kwdefaults(func, code, kwonly_mask, kwdefaults)) {
        return (_PyCallResult){1, NULL};
    }
    /* The *args tuple and the **kwargs dictionary hold counts of their own
     * (the operands stay in their homes until the moves below); creating
     * them can fail and schedules the GC, which does not run Python before
     * the complete child is published. */
    PyObject *extras_tuple = NULL;
    PyObject *kwargs = NULL;
    if (!simple) {
        if (extras > 0) {
            extras_tuple = _PyEval_call_bind_extras(slots, head, tuple, skip, filled,
                                            lead, extras);
            if (extras_tuple == NULL) {
                _PyEval_call_bind_discard(kwdefaults, kwonly_mask, NULL, NULL);
                return (_PyCallResult){-1, NULL};
            }
        }
        if (bits & _Py_CALL_BIND_NEW_KWARGS) {
            kwargs = items != NULL
                ? _PyEval_call_bind_dict_kwargs(items)
                : _PyEval_call_bind_kwargs(frame, slots, head, word, skip, lead,
                                   positional, kwcount, destinations);
            if (kwargs == NULL) {
                _PyEval_call_bind_discard(kwdefaults, kwonly_mask, extras_tuple, NULL);
                return (_PyCallResult){-1, NULL};
            }
        }
    }

    /* All tests precede this transfer. The target is complete before it
     * becomes current: nothing fails, calls back or releases. */
    PyValue function;
    if (tuple != NULL || lead || (word & IR_F_LOCAL_B)) {
        function = PyValue_DUP(callable);
    }
    else {
        function = slots[IR_B(word)];
        slots[IR_B(word)] = PyValue_NULL;
    }
    _PyInterpreterFrame *target;
    PyGenObject *gen = NULL;
    if (!simple && generator) {
        gen = _PyGen_NewCall(tstate, function, NULL, code, frame);
        if (gen == NULL) {
            _PyEval_call_bind_discard(kwdefaults, kwonly_mask, extras_tuple, kwargs);
            return (_PyCallResult){-1, NULL};
        }
        target = &gen->gi_iframe;
    }
    else {
        target = _PyFrame_PushUncheckedFrom(tstate, function, frame, filled);
    }
    PyValue *base = target->slots;
    PyValue *arguments = base;
    if (lead) {
        *arguments++ = PyValue_DUP(receiver);
    }
    if (tuple != NULL) {
        for (int i = 0; i < filled - lead; i++) {
            arguments[i] = PyValue_DUP(_PyTuple_ITEMS(tuple)[i]);
        }
        if (items != NULL) {
            for (int i = 0; i < kwcount; i++) {
                if (destinations[i] != _Py_CALL_BIND_TO_KWARGS) {
                    base[destinations[i]] = PyValue_DUP(items->values[i]);
                }
            }
        }
    }
    else {
        call_take_operands(slots, head, skip, filled - lead, arguments);
        if (kwcount > 0 || extras > 0) {
            _PyEval_call_bind_take_rest(slots, head, skip, lead, filled, extras,
                                positional, kwcount, destinations, base);
        }
    }
    int first_default = argcount - (int)ndefaults;
    for (unsigned int mask = plan->default_mask; mask; mask &= mask - 1) {
        int slot = __builtin_ctz(mask);
        base[slot] = PyValue_DUP(_PyTuple_ITEMS(defaults)[slot - first_default]);
    }
    if (!simple) {
        for (unsigned int mask = kwonly_mask; mask; mask &= mask - 1) {
            int j = __builtin_ctz(mask);
            base[argcount + j] = kwdefaults[j];
        }
    }
    if (!simple) {
        int slot = argcount + code->co_kwonlyargcount;
        if (bits & _Py_CALL_BIND_VARARGS) {
            base[slot++] = extras_tuple != NULL
                ? PyValue_FromObjectSteal(extras_tuple)
                : (PyValue)_PyValue_STATIC_IMMORTAL(&_Py_SINGLETON(tuple_empty));
        }
        if (kwargs != NULL) {
            base[slot] = PyValue_FromObjectSteal(kwargs);
        }
    }
    if (bits & _Py_CALL_BIND_VIRTUAL_KWARGS) {
        _PyFrame_SetPendingKwargs(target);
    }
    if (kwcount) {
        CALL_STAT_INC(keyword_plan_hits);
    }
    if (!simple && generator) {
        if (gen_prologue(tstate, gen, code) < 0) {
            _PyGen_DiscardCall(gen);
            return (_PyCallResult){-1, NULL};
        }
        return _PyEval_call_publish_object(tstate, frame, head, word, gen,
                                   (int)IR_C(word) - (kwcount != 0));
    }
    call_commit(tstate, frame, head, target);
    if (lead && tuple == NULL) {
        /* Temporary bound methods with weakrefs are already released in
         * _PyRop_PushPython before reading func_code (leaving the home NULL);
         * release any remaining weakref-free method operand now that the
         * child owns strong references to im_func and im_self. */
        call_release_callable(frame, word);
    }
    return (_PyCallResult){0, target};
#endif
}

Py_NO_INLINE _PyCallResult
_PyEval_call_bind_positional(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                     const _PyBindPlan *plan);

Py_NO_INLINE _PyCallResult
_PyEval_call_push_python(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *head, PyValueBorrow callable, PyValue receiver,
                 int keywords);

/* Whether the call whose head is head is a CALL_KW: its last operand is the
 * constant tuple of the keyword names, which is no slot */
static inline int
rop_call_keywords(const _PyIRWord *head)
{
    return IR_IS_KW_WORD(head[0]);
}

/* The rows of CallEx (Python/register_ops/calls.rop): helpers for callargs
 * and kwargs extraction. */
static inline PyObject *
rop_ex_callargs(PyValue tup)
{
    return PyValue_AsKnownObjectBorrow(tup);
}

/* The kwargs dict of the call is the one that the call held first (a
 * NULL owner if the word has none): the iteration of the arguments can run
 * Python, which can rebind the local that the dict was read from */
static inline PyObject *
rop_ex_kwargs(PyValue ko)
{
    return PyValue_IsNull(ko) ? NULL : PyValue_AsKnownObjectBorrow(ko);
}

/* Whether a call of code with nargs positional arguments and no keywords
 * binds each argument to its own local: no *args, **kwargs, keyword-only
 * parameter or default to fill. */
static inline Py_ALWAYS_INLINE int
code_binds_exactly(PyCodeObject *code, Py_ssize_t nargs)
{
    return nargs == code->co_argcount && code->co_kwonlyargcount == 0 &&
           !(code->co_flags & (CO_VARARGS | CO_VARKEYWORDS));
}

/* Argument i of a call as a borrowed word: the window word, or the word of
 * the object of an object vector. */
static inline Py_ALWAYS_INLINE PyValueBorrow
vector_arg(const void *args, Py_ssize_t i, int objects)
{
    if (objects) {
        return PyValue_FromObjectBorrow(((PyObject *const *)args)[i]);
    }
    return PyValue_Borrow(((const PyValue *)args)[i]);
}

Py_NO_INLINE _PyBound
_PyEval_vector_bind(PyThreadState *tstate, PyFunctionObject *func, PyObject *locals,
            const void *args, int objects, Py_ssize_t nargs, PyObject *kwnames);

#ifndef NDEBUG
typedef struct {
    _PyStackChunk *chunk;
    PyObject **top;
    PyObject **limit;
} eval_datastack_mark;

static inline eval_datastack_mark
eval_datastack_save(const PyThreadState *tstate)
{
    return (eval_datastack_mark){
        .chunk = tstate->datastack_chunk,
        .top = tstate->datastack_top,
        .limit = tstate->datastack_limit,
    };
}

static inline void
eval_datastack_assert_restored(const PyThreadState *tstate,
                               eval_datastack_mark mark)
{
    /* The first root chunk is retained even after its initial frame exits. */
    assert(mark.chunk == NULL || tstate->datastack_chunk == mark.chunk);
    assert(mark.chunk == NULL || tstate->datastack_top == mark.top);
    assert(mark.chunk == NULL || tstate->datastack_limit == mark.limit);
}
#else
typedef struct {
    int _unused;
} eval_datastack_mark;

static inline eval_datastack_mark
eval_datastack_save(const PyThreadState *Py_UNUSED(tstate))
{
    return (eval_datastack_mark){0};
}

static inline void
eval_datastack_assert_restored(const PyThreadState *Py_UNUSED(tstate),
                               eval_datastack_mark Py_UNUSED(mark))
{
}
#endif

/* The entry of every native caller of a Python function: it pushes the
 * frame, binds the arguments and runs it.  The arguments are the window of
 * words that value code holds, or the vector of objects that the object API
 * holds (objects is a constant of each caller).  A call that binds exactly
 * dups each argument into its local.  locals is a new reference, or NULL,
 * that the frame consumes.  The frame is current for the evaluator, which
 * consumes it. */
static inline Py_ALWAYS_INLINE PyValue
eval_vector(PyThreadState *tstate, PyFunctionObject *func, PyObject *locals,
            const void *args, int objects, size_t nargsf, PyObject *kwnames)
{
    eval_datastack_mark mark = eval_datastack_save(tstate);
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    assert(nargs >= 0);
    assert(nargs == 0 || args != NULL);
    PyCodeObject *code = (PyCodeObject *)FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_code);
    _PyInterpreterFrame *frame;
    /* A generator function's call creates its generator, not a frame to
     * run: it takes the general path, which binds into the generator. */
    if (kwnames == NULL && code_binds_exactly(code, nargs) &&
        !code_creates_generator(code))
    {
        /* Nothing on the cached-exec fast path runs Python or detaches, so
         * func's code cannot change before frame publication.  On the cold
         * first-use path, retain a strong code reference across
         * _PyCode_GetExec() (which may detach in free-threaded builds) and
         * transfer code ownership into the unpublished frame. */
        CALL_STAT_INC(frames_pushed);
        const _PyCodeExec *exec =
            (const _PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec);
        bool own_code = false;
        if (Py_UNLIKELY(exec == NULL)) {
            Py_INCREF(code);
            own_code = true;
            exec = _PyCode_GetExec(code);
            if (exec == NULL) {
                Py_DECREF(code);
                Py_XDECREF(locals);
                return PyValue_NULL;
            }
        }
        if (Py_UNLIKELY((exec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) != 0)) {
            exec = _PyCode_TryUpgradeToOpt(tstate->interp, code);
        }
        int nslots = _PyFrame_NumSlotsForCodeObject(code);
        if (_PyThreadState_HasFrameSpace(tstate, nslots)) {
            int first = (int)nargs;
            if (first == exec->const_first && exec->nconst > 0) {
                first += ((int)exec->nconst + 1) & ~1;
            }
            assert(first <= nslots);
            frame = _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, first);
        }
        else {
            frame = _PyThreadState_PushFrame(tstate, code->co_framesize);
            if (frame == NULL) {
                if (Py_UNLIKELY(own_code)) {
                    Py_DECREF(code);
                }
                Py_XDECREF(locals);
                _PyErr_NoMemory(tstate);
                return PyValue_NULL;
            }
        }
        for (Py_ssize_t i = 0; i < nargs; i++) {
            frame->slots[i] = PyValue_DUP(vector_arg(args, i, objects));
        }
        int init_err = Py_UNLIKELY(own_code)
            ? _PyFrame_InitEntryOwningCode(
                  frame, NULL, PyValue_DUP(PyValue_FromObjectBorrow(func)),
                  locals, exec)
            : _PyFrame_InitEntry(
                  frame, NULL, PyValue_DUP(PyValue_FromObjectBorrow(func)),
                  locals, exec);
        if (Py_UNLIKELY(own_code)) {
            Py_DECREF(code);
        }
        if (Py_UNLIKELY(init_err < 0)) {
            _PyFrame_ClearExceptCode(frame, _PyFrame_NumSlots(frame));
            _PyFrame_ReleaseThreadCode(frame);
            _PyThreadState_PopFrame(tstate, frame);
            eval_datastack_assert_restored(tstate, mark);
            return PyValue_NULL;
        }
    }
    else {
        _PyBound bound = _PyEval_vector_bind(tstate, func, locals, args, objects,
                                     nargs, kwnames);
        if (bound.gen != NULL) {
            return PyValue_FromObjectSteal((PyObject *)bound.gen);
        }
        frame = bound.frame;
        if (frame == NULL) {
            return PyValue_NULL;
        }
    }
    EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
    PyValue result = eval_frame_value(tstate, frame, 0);
    eval_datastack_assert_restored(tstate, mark);
    return result;
}

static inline Py_ALWAYS_INLINE PyObject *
function_locals(PyFunctionObject *func)
{
    return ((PyCodeObject *)func->func_code)->co_flags & CO_OPTIMIZED ? NULL
        : Py_NewRef(func->func_globals);
}

/* The slots of a frame that an error leaves, closed (Python/ceval.c, the error path) */
void _PyEval_clear_error_frame(PyThreadState *tstate, _PyInterpreterFrame *frame);

#endif /* !Py_CEVAL_CALL_H */
