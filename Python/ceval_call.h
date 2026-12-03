/* The call protocol: operand release, native calls, frame push and retire for calls,
 * binding and call_run.  Included only by ceval_shared.h. */

#ifndef Py_CEVAL_CALL_H
#define Py_CEVAL_CALL_H

#ifndef Py_CEVAL_SHARED_H
#  error "include ceval_shared.h, not this header"
#endif

/* Operand k of the call whose head is head, as an owner: a local is counted
 * and a temporary gives up its home.  The caller reads each operand it takes
 * once, before anything runs Python. */
static inline PyValue
call_operand_take(_PyInterpreterFrame *frame, const _PyIRWord *head, int k)
{
    PyValue *home = &_PyFrame_Slots(frame)[_PyIR_CallOperand(head, k)];
    if (head[1 + k / IR_OPERANDS_PER_WORD] &
        (IR_F_LOCAL_A << (k % IR_OPERANDS_PER_WORD))) {
        return PyValue_DUP(*home);
    }
    PyValue owner = *home;
    *home = PyValue_NULL;
    return owner;
}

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
    int owed = 0;
    if (word & IR_F_CALL_OWES_OPERANDS) {
        _PyIRWord ops = head[1];
        uint64_t homes = ops >> 16;
        for (int k = 0; k < operands; k++, homes >>= 12) {
            uint32_t home = (uint32_t)(homes & IR_FIELD_MAX);
            if (home != dst && !(ops & (IR_F_LOCAL_A << k))) {
                owed |= call_release_home(slots, home);
            }
        }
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

/* Copy N operands of the call at HEAD, from operand FIRST on, to ARGS.  They
 * are all in the first operand word (FIRST + N is at most
 * IR_OPERANDS_PER_WORD), which is read once. */
#define CALL_NATIVE_GATHER(HEAD, SLOTS, FIRST, N, ARGS) \
    do { \
        uint64_t fields_ = (HEAD)[1] >> (16 + 12 * (FIRST)); \
        for (int i_ = 0; i_ < (N); i_++) { \
            (ARGS)[i_] = (SLOTS)[fields_ & IR_FIELD_MAX]; \
            fields_ >>= 12; \
        } \
    } while (0)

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

Py_NO_INLINE PyValue
_PyEval_call_vector(PyThreadState *tstate, _PyInterpreterFrame *frame,
            const _PyIRWord *head, PyValueBorrow callable);

/* The native call of a specialized handler: the callee reads operands first
 * to the end of the call's operand list, copied to a C array that the callee
 * borrows for the call.  The copy is made before the callee runs, so the
 * callee sees the operands as they stood at entry (the old value of a local
 * that the callee rebinds through its frame's proxy is parked on the frame
 * object, and a temporary cannot change).  The handler
 * publishes the result and releases the temporaries, as after _PyEval_call_vector().
 *
 * A callee written against the value API (METH_VALUE) is called through its
 * value entry; an object-API callee through the object vectorcall of the
 * function or descriptor, which boxes the inline words, as the dispatcher of
 * _PyValue_VectorcallTstate() does.  The handler's guard checked the call
 * flags, so the bridge is one test of METH_VALUE.  The recursion limit is
 * checked by the guard (_CHECK_RECURSION_LIMIT), which deopts to the generic
 * path that raises.
 *
 * More than IR_OPERANDS_PER_WORD operands are gathered by _PyEval_call_vector(). */

/* A builtin function.  Its handler's guard checked the call flags and the
 * number of arguments of a fixed-arity value form (METH_VALUE | METH_O or
 * METH_NOARGS). */
static inline Py_ALWAYS_INLINE PyValue
call_builtin_values(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    const _PyIRWord *head, _PyIRWord word,
                    PyValueBorrow callable, int first)
{
    PyCFunctionObject *func =
        (PyCFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
    int flags = func->m_ml->ml_flags;
    int n = (int)IR_C(word) - first;
    assert(!(flags & (METH_O | METH_NOARGS)) || n == ((flags & METH_O) ? 1 : 0));
    if (Py_UNLIKELY(first + n > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, callable);
    }
    PyValue args[IR_OPERANDS_PER_WORD];
    CALL_NATIVE_GATHER(head, _PyFrame_Slots(frame), first, n, args);
    if (flags & METH_VALUE) {
        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                 func->m_ml->ml_meth;
        PyValue result = meth(_PyCFunction_GET_SELF_VALUE((PyObject *)func),
                              args, n, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    return _PyValue_CallAdapter(
        tstate, (PyObject *)func, func->vectorcall, args, (size_t)n, NULL);
}

/* A builtin class that has a vectorcall (its guard checked): the class's value
 * vectorcall, else its object vectorcall through the adapter. */
static inline Py_ALWAYS_INLINE PyValue
call_class_values(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  const _PyIRWord *head, _PyIRWord word, PyValueBorrow callable,
                  int first)
{
    int n = (int)IR_C(word) - first;
    if (Py_UNLIKELY(first + n > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, callable);
    }
    PyValue args[IR_OPERANDS_PER_WORD];
    CALL_NATIVE_GATHER(head, _PyFrame_Slots(frame), first, n, args);
    PyTypeObject *cls = (PyTypeObject *)PyValue_AsKnownObjectBorrow(callable);
    _Py_vectorcallvaluefunc value_call;
    memcpy(&value_call, &cls->tp_value_vectorcall, sizeof(value_call));
    if (value_call != NULL) {
        PyValue result = value_call(tstate, (PyObject *)cls, args, (size_t)n,
                                    NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    return _PyValue_CallAdapter(tstate, (PyObject *)cls, cls->tp_vectorcall,
                                args, (size_t)n, NULL);
}

/* A method descriptor: the receiver is operand first, and the callee takes it
 * with the arguments.  Its handler's guard checked the call flags, the number
 * of arguments and that the receiver is an exact instance of the
 * descriptor's type. */
static inline Py_ALWAYS_INLINE PyValue
call_descriptor_values(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       const _PyIRWord *head, _PyIRWord word,
                       PyValueBorrow callable, int first)
{
    PyMethodDescrObject *descr =
        (PyMethodDescrObject *)PyValue_AsKnownObjectBorrow(callable);
    int flags = descr->d_method->ml_flags;
    int n = (int)IR_C(word) - first;
    assert(n > 0);
    assert(!(flags & (METH_O | METH_NOARGS)) || n == ((flags & METH_O) ? 2 : 1));
    PyValue *slots = _PyFrame_Slots(frame);
    assert(PyValue_TYPE(slots[_PyIR_CallOperand(head, first)]) ==
           descr->d_common.d_type);
    if (Py_UNLIKELY(first + n > IR_OPERANDS_PER_WORD)) {
        return _PyEval_call_vector(tstate, frame, head, callable);
    }
    PyValue args[IR_OPERANDS_PER_WORD];
    CALL_NATIVE_GATHER(head, slots, first, n, args);
    if (flags & METH_VALUE) {
        _PyCFunctionValue meth = (_PyCFunctionValue)(void(*)(void))
                                 descr->d_method->ml_meth;
        PyValue result = meth(PyValue_Borrow(args[0]), args + 1, n - 1, NULL);
        _PyValue_ASSERT_RESULT(tstate, result);
        return result;
    }
    return _PyValue_CallAdapter(
        tstate, (PyObject *)descr, descr->vectorcall, args, (size_t)n, NULL);
}

/* Move or count the first count (at most four) operands of fields, the twelve
 * bit slot fields of an operand word, and locals, its local bits, into dest:
 * a local is counted, a temporary moves out of its home. */
static inline Py_ALWAYS_INLINE void
call_take_fields(PyValue *slots, uint64_t fields, unsigned int locals,
                 int count, PyValue *dest)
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

Py_NO_INLINE void
_PyEval_call_take_loop(PyValue *slots, const _PyIRWord *head, int first, int count,
               PyValue *dest);

static inline Py_ALWAYS_INLINE void
call_take_operands(PyValue *slots, const _PyIRWord *head, int first, int count,
                   PyValue *dest)
{
    if (!Py_UNLIKELY(first + count > IR_OPERANDS_PER_WORD)) {
        _PyIRWord ops = head[1];
        call_take_fields(slots, ops >> (16 + 12 * first),
                         (unsigned int)(ops >> (9 + first)), count, dest);
        return;
    }
    _PyEval_call_take_loop(slots, head, first, count, dest);
}

/* own.TakeRange of an Args operand (rop_cgen): the owners of operands
 * first .. first + count - 1 of the call at head move into dest, a
 * temporary out of its home and a local counted, as own.Take takes each,
 * read one operand word per IR_OPERANDS_PER_WORD operands. */
static inline Py_ALWAYS_INLINE void
_PyRop_TakeRange(_PyInterpreterFrame *frame, const _PyIRWord *head, int first, int count,
                 PyValue *dest)
{
    call_take_operands(_PyFrame_Slots(frame), head, first, count, dest);
}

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

/* @release_callable (Python/register_ops/calls.rop): fn is the callable's
 * home, IR_B of the call at head */
static inline Py_ALWAYS_INLINE void
_PyRop_ReleaseCallable(_PyInterpreterFrame *frame, PyValue *fn, const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    (void)fn;
    call_release_callable(frame, head[0]);
}

/* The plain return, certified RETURN_VALUE_EMPTY: retire a thread frame whose
 * scratch is empty, so that only the code's locals can own values, as
 * upstream does.  The frame is already unlinked, the caller holds the result
 * in C, and each owner is NULLed and closed in turn: a finalizer that runs
 * sees a consistent frame, and nested calls may grow the arena but must
 * restore this reservation, which stays until the code is closed.  The
 * common frame is the one routine here: the clear, the function and the code,
 * and the pop.  A frame that has a frame object, or that a sampling profiler
 * anchors, takes the general retire out of line: the frame object takes the
 * locals. */
static inline Py_ALWAYS_INLINE PyValue
_PyEval_RetireThreadFrameWithResult(PyThreadState *tstate,
                                    _PyInterpreterFrame *frame, PyValue result)
{
    assert(!PyValue_IsNull(result));
    assert(frame->owner == FRAME_OWNED_BY_THREAD);
    assert(tstate->current_frame != frame);
    assert((PyObject **)frame == tstate->datastack_limit);
    if (Py_UNLIKELY(frame->cold || tstate->last_profiled_frame == frame)) {
        return _PyEval_FrameClearAndPopGeneralWithResult(tstate, frame, result);
    }
    _PyFrame_ClearFixedSlots(frame);
    // The frame borrows its code from the function (not cold), and is
    // dead: nothing reads the pointers again
    assert(frame->f_funcobj != NULL && !frame->owns_code);
    Py_DECREF(frame->f_funcobj);
    _PyThreadState_PopFrame(tstate, frame);
    return result;
}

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

/* The C rows of the Call and Return families (Python/register_ops/calls.rop).
 * An Args operand is the instruction's head, whose word and operand words
 * give the count, the self role and the homes; a Src operand is its home. */

/* The generic call arms record what they call: a repeat of the last
 * callable only counts, a megamorphic site only counts, and everything
 * else is out of line.  The shared entry has no fields of its own to
 * write. */
static inline Py_ALWAYS_INLINE void
_PyRop_RecordCallTarget(PyValueBorrow fn, _PyFbCall *entry)
{
    _PyFbCallTarget *seen = &entry->seen;
    if (entry->h.kind != FB_CALL) {
        return;
    }
    /* Threads that run the site race on the entry, a hint: relaxed
     * accesses, as upstream's adaptive counters (specialize.c set_counter) */
    if (_PyValue_Word(fn) != FT_ATOMIC_LOAD_UINTPTR_RELAXED(seen->last) &&
        FT_ATOMIC_LOAD_UINT32_RELAXED(seen->key) != _PyFbCallKey_MEGA)
    {
        _PyRop_RecordCallTargetChange(seen, fn);
        return;
    }
    uint32_t count = FT_ATOMIC_LOAD_UINT32_RELAXED(seen->count);
    FT_ATOMIC_STORE_UINT32_RELAXED(seen->count, count + (count != UINT32_MAX));
}

/* The call_state of the call at head: whether its self is present at run
 * time (IR_CALL_SELF_STATE) */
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

/* The fields of a new frame that its start reads, beside those that
 * frame.PushExact set: its function's globals and its code's words, whose
 * exec the site's entry holds (_PyFbCallee), with the frame at its Start
 * word */
static inline Py_ALWAYS_INLINE void
_PyRop_PushHead(_PyInterpreterFrame *child, const _PyFbCallee *callee)
{
    CALL_STAT_INC(frames_pushed);
    PyFunctionObject *func = child->f_funcobj;
    assert(callee->exec == ((PyCodeObject *)func->func_code)->_co_exec);
    assert(callee->nslots == _PyFrame_NumSlotsForCodeObject(callee->exec->code));
    _PyFrame_InitPushHead(child, func, callee->exec);
}

/* The header of a frame at its Start word (py.Start) that follows from its
 * code: the return fields, the constant image and the free variables.  The
 * push wrote the links, the function, the code, the globals and the words,
 * which name the exec. */
static inline Py_ALWAYS_INLINE void
_PyRop_StartImage(_PyInterpreterFrame *frame)
{
    // The exec precedes its words
    const _PyCodeExec *exec = (const _PyCodeExec *)frame->ir_words - 1;
    PyCodeObject *code = exec->code;
    assert(frame->instr_ptr == exec->words && _PyIR_IsStartWord(exec->words[0]));
    // A __code__ assignment since the push left the frame owning its code
    assert(frame->owns_code ||
           code == (PyCodeObject *)_PyFrame_GetFunction(frame)->func_code);
    _PyFrame_InitImage(frame, code, exec);
    _PyFrame_CopyFreeVars(frame, code);
#ifdef Py_DEBUG
    // The frame start's lltrace (IR_START_FRAME_LLTRACE), which needs the
    // header
    frame->lltrace = maybe_lltrace_resume_frame(frame, frame->f_globals);
#endif
}

/* Before an error leaves frame at its start (the recursion limit,
 * IR_START_FRAME): a pushed frame that has not run its Start word gets the
 * header, so that the unwind can retire it */
static inline void
_PyRop_StartUnstarted(_PyInterpreterFrame *frame)
{
    if (_PyIR_IsStartWord(*frame->instr_ptr)) {
        _PyRop_StartImage(frame);
    }
}

static inline bool
_PyRop_InitFrameReady(PyThreadState *tstate, PyValueBorrow fn)
{
    PyHeapTypeObject *cls = (PyHeapTypeObject *)PyValue_AsKnownObjectBorrow(fn);
    assert(cls->ht_type.tp_new == PyBaseObject_Type.tp_new);
    PyFunctionObject *init =
        (PyFunctionObject *)FT_ATOMIC_LOAD_PTR_ACQUIRE(cls->_spec_cache.init);
    if (init->vectorcall != _PyFunction_Vectorcall) {
        return false;
    }
    PyCodeObject *code = (PyCodeObject *)init->func_code;
    return _PyThreadState_HasStackSpace(
        tstate, code->co_framesize + _Py_InitCleanup.co_framesize);
}

Py_NO_INLINE PyAPI_FUNC(void)
_PyEval_rop_call_retire_operands(_PyInterpreterFrame *frame, const _PyIRWord *head);

Py_NO_INLINE PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushInit(PyThreadState *tstate, _PyInterpreterFrame *frame, PyValue *fn,
                const _PyIRWord *head);

static inline void
_PyRop_RetireFailedArgs(_PyInterpreterFrame *frame, PyValue *fn,
                        const _PyIRWord *head)
{
    assert(fn == &_PyFrame_Slots(frame)[IR_B(head[0])]);
    (void)fn;
    _PyEval_rop_call_retire_operands(frame, head);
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

static inline bool _PyRop_PythonTarget(PyThreadState *tstate,
                                       _PyInterpreterFrame *frame,
                                       PyValueBorrow fn, const _PyIRWord *head);

PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPython(PyThreadState *tstate,
                                              _PyInterpreterFrame *frame,
                                              PyValue *fn, const _PyIRWord *head);

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallNative(PyThreadState *tstate,
                                       _PyInterpreterFrame *frame, PyValueBorrow fn,
                                       const _PyIRWord *head);

PyAPI_FUNC(int)
_PyRop_CallEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            _PyInstr *site, PyValueBorrow fn,
                            const _PyIRWord *head);

PyAPI_FUNC(PyValue) _PyRop_StarTuple(PyThreadState *tstate,
                                _PyInterpreterFrame *frame, PyValueBorrow fn,
                                const _PyIRWord *head);

PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPythonEx(PyThreadState *tstate,
                                                _PyInterpreterFrame *frame,
                                                PyValue *fn, PyValue fo,
                                                PyValue ko, PyValue tup,
                                                const _PyIRWord *head,
                                                const _PyFbCall *fb);

PyAPI_FUNC(PyValue) _PyRop_CallNativeEx(PyThreadState *tstate,
                                   _PyInterpreterFrame *frame, PyValue fo,
                                   PyValue ko, PyValue tup, const _PyIRWord *head);

PyAPI_FUNC(PyValue)
_PyRop_CallEventEx(PyThreadState *tstate,
                                  _PyInterpreterFrame *frame, _PyInstr *site,
                                  PyValue fo, PyValue tup, const _PyIRWord *head);

PyAPI_FUNC(PyValue)
_PyRop_CallNativeObservedEx(PyThreadState *tstate,
                                           _PyInterpreterFrame *frame,
                                           _PyInstr *site, PyValue fo,
                                           PyValue ko, PyValue tup,
                                           const _PyIRWord *head);

PyAPI_FUNC(bool) _PyRop_PythonTargetHeld(PyThreadState *tstate,
                                    _PyInterpreterFrame *frame, PyValue fo,
                                    const _PyIRWord *head);

PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPythonHeld(PyThreadState *tstate,
                                                  _PyInterpreterFrame *frame,
                                                  PyValue *fn, PyValue fo,
                                                  const _PyIRWord *head);

PyAPI_FUNC(PyValue)
_PyRop_CallNativeObservedHeld(PyThreadState *tstate,
                                             _PyInterpreterFrame *frame,
                                             _PyInstr *site, PyValue fo,
                                             const _PyIRWord *head);

static inline void _PyRop_RetireFailedHeld(_PyInterpreterFrame *frame,
                                           PyValue *fn, PyValue fo,
                                           const _PyIRWord *head);

PyAPI_FUNC(PyValue) _PyRop_HoldKwargs(_PyInterpreterFrame *frame,
                                 const _PyIRWord *head);

static inline void _PyRop_RetireFailedHeldEx(_PyInterpreterFrame *frame,
                                             PyValue *fn, PyValue fo,
                                             PyValue ko,
                                             const _PyIRWord *head);

static bool _PyRop_PlanFits(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            PyValueBorrow fn, const _PyIRWord *head,
                            const _PyFbCall *fb);

PyAPI_FUNC(_PyInterpreterFrame *)
_PyRop_PushPlan(PyThreadState *tstate,
                                            _PyInterpreterFrame *frame,
                                            PyValue *fn, const _PyIRWord *head,
                                            const _PyFbCall *fb);

PyAPI_FUNC(PyValue) _PyRop_PlanGenerator(PyThreadState *tstate,
                                    _PyInterpreterFrame *frame, PyValue *fn,
                                    const _PyIRWord *head, const _PyFbCall *fb);

static bool _PyRop_NotPythonCallable(PyValueBorrow fn);

static bool _PyRop_PyCallableEx(PyValueBorrow fn);

static bool _PyRop_NotPyCallableEx(PyValueBorrow fn);

PyAPI_FUNC(bool) _PyRop_KwargsPending(_PyInterpreterFrame *frame);

PyAPI_FUNC(PyValue) _PyRop_NewKwargs(_PyInterpreterFrame *frame);

static inline void _PyRop_RetireFrame(PyThreadState *tstate,
                                      _PyInterpreterFrame *dying);

static inline void _PyRop_RetireFrameEmpty(PyThreadState *tstate,
                                           _PyInterpreterFrame *dying);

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

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_NewIterGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValueBorrow iterable);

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
    call_fill_exact(slots, head, word, call_state, gen->gi_iframe.base);
    if (gen_prologue(tstate, gen, code) < 0) {
        _PyGen_DiscardCall(gen);
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal((PyObject *)gen);
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_NewGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue *fn, const _PyIRWord *head);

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

/* The handlers' calls (call_run_*), after the binder
 * (eval_frame_push_and_init_code), which they use. */
_PyCallResult _PyEval_call_bind_positional(
    PyThreadState *, _PyInterpreterFrame *, _PyInstr *, PyValueBorrow, PyValue,
    const _PyBindPlan *);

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







/* Retire a thread frame as upstream does: it is unlinked, the caller holds
 * the result in C, and each owner is NULLed and closed in turn. A finalizer
 * that runs sees a consistent frame; nested calls may grow the arena but
 * must restore this reservation, which stays until the code is closed. */
static inline PyValue
retire_thread_frame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue result, int extent)
{
    assert(frame->owner == FRAME_OWNED_BY_THREAD);
    assert((PyObject **)frame == tstate->datastack_limit);
    assert(frame->frame_obj == NULL || frame->frame_obj->f_frame == frame);
#ifndef NDEBUG
    _PyStackChunk *chunk = tstate->datastack_chunk;
    PyObject **top = tstate->datastack_top;
    PyObject **limit = tstate->datastack_limit;
#endif
    _PyFrame_ClearExceptCode(frame, extent);
    _PyFrame_ReleaseThreadCode(frame);
#ifndef NDEBUG
    assert(tstate->datastack_chunk == chunk);
    assert(tstate->datastack_top == top);
    assert(tstate->datastack_limit == limit);
#endif
    _PyThreadState_PopFrame(tstate, frame);
    return result;
}

PyAPI_FUNC(PyValue) _PyEval_frame_clear_and_pop(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue result);

/* Retire the unlinked frame of a return; the caller holds the result
 * (_PyEval_FrameClearAndPopGeneralWithResult).  A release only: the
 * finalizers of the frame's owners wait in the queue, which the Return arms
 * drain next (drain_finalizers in Python/register_ops/calls.rop). */
static inline Py_ALWAYS_INLINE void
_PyRop_RetireFrame(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    if (dying->owner != FRAME_OWNED_BY_THREAD) {
        (void)_PyEval_frame_clear_and_pop(tstate, dying, PyValue_NULL);
        return;
    }
    _PyThreadState_UpdateLastProfiledFrame(tstate, dying, tstate->current_frame);
    (void)retire_thread_frame(tstate, dying, PyValue_NULL, _PyFrame_NumSlots(dying));
}

/* Whether a frame that returns is not cold (no frame object sees it and it
 * borrows its code) and is not the thread's last profiled frame: the plain retire (_PyRop_RetireFrameEmpty)
 * applies, and otherwise the general one (_PyRop_RetireFrame) */
static inline bool
_PyRop_FrameUnobserved(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    return !dying->cold && tstate->last_profiled_frame != dying;
}

/* Close the owner in slot p, if any, and NULL the slot */
static inline Py_ALWAYS_INLINE void
_PyRop_CloseSlot(PyValue *p)
{
    PyValue v = *p;
    if (PyValue_IsNull(v)) {
        return;
    }
    *p = PyValue_NULL;
    PyValue_XCLOSE(v);
}

/* The retirement of an unobserved frame (_PyRop_FrameUnobserved) whose
 * scratch is vacant, so that only its locals can own values
 * (_PyEval_RetireThreadFrameWithResult).  The frame is unlinked and nothing
 * sees it, so its owners close in any order, from the bottom.  It drains
 * nothing: what the closes queue runs at Return.Empty's drain point, once
 * the result is delivered (frame.FinalizersPending,
 * pycore_finalizer_queue.h). */
static inline Py_ALWAYS_INLINE void
_PyRop_RetireFrameEmpty(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    assert(dying->owner == FRAME_OWNED_BY_THREAD);
    assert(tstate->current_frame != dying);
    assert((PyObject **)dying == tstate->datastack_limit);
    assert(_PyRop_FrameUnobserved(tstate, dying));
    PyValue *locals = dying->base;
    const _PyCodeExec *exec = _PyFrame_Exec(dying);
    PyValue *consts = locals + exec->const_first;
    int nconst = exec->nconst;
    PyValue *discard = consts + nconst;
    // The cleanup shim of __init__ has no discard slot: its block is empty
    assert(exec == &_PyIR_InitCleanupExec ||
           discard + 1 == locals + exec->nfixed);
    // The zeroing writes the discard slot for an odd count: close it first
    _PyRop_CloseSlot(discard);
    if (nconst) {
        _PyFrame_ZeroConstSlots(consts, nconst);
    }
    for (PyValue *p = locals; p < consts; p++) {
        _PyRop_CloseSlot(p);
    }
    PyObject *f_locals = dying->f_locals;
    if (f_locals != NULL) {
        dying->f_locals = NULL;
        Py_DECREF(f_locals);
    }
    // __init__'s cleanup shim is a trampoline, with no function
    PyObject *funcobj = (PyObject *)dying->f_funcobj;
    if (funcobj != NULL) {
        Py_DECREF(funcobj);
    }
    // Not cold: the code is borrowed
    assert(!dying->owns_code);
    _PyThreadState_PopFrame(tstate, dying);
}

Py_NO_INLINE PyValue
_PyEval_FrameClearAndPopGeneralWithResult(PyThreadState *tstate,
                                         _PyInterpreterFrame *frame,
                                         PyValue result);

/* Whether a call of the function creates an object (a generator, coroutine or
 * async generator) instead of running its code in a frame. */
static inline int
code_creates_generator(PyCodeObject *code)
{
    return (code->co_flags &
            (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0;
}

/* What the binding of a call makes: the frame of a function, which the
 * evaluator runs, or the object that a call of a generator function creates
 * (a generator, coroutine or async generator, whose frame no thread runs).
 * Neither is an error, with the exception set. */
typedef struct {
    _PyInterpreterFrame *frame;
    PyGenObject *gen;
} _PyBound;

/* Same as eval_frame_push_and_init_code but takes an args tuple and kwargs dict.
   Steals references to func, callargs and kwargs.
*/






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

/* The operand of the call at head that is its first argument: the self
 * operand's slot is NULL at run time for a class attribute that is not a
 * method, and the arguments follow it. */
static inline Py_ALWAYS_INLINE int
call_skipped_operands(const PyValue *slots, const _PyIRWord *head,
                      _PyIRWord word)
{
    return (word & IR_F_NO_SELF) == 0 &&
        PyValue_IsNull(slots[_PyIR_CallOperand(head, 0)]);
}

/* The callable of a call and its receiver.  A bound method without a self
 * operand is its function and its receiver, which go before the arguments:
 * views of the method, which its operand keeps alive until the call is
 * published or has pushed its frame, and which the call counts if it keeps
 * them.  Otherwise the receiver is NULL. */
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
        target = _PyFrame_PushUnchecked(tstate, function, frame);
    }
    PyValue *base = target->base;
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
        /* A simple plan has no *args (which makes it general) and is never
         * new: the slot follows the keyword-only parameters */
        target->pending_kwargs = (uint16_t)(argcount + code->co_kwonlyargcount +
            ((bits & _Py_CALL_BIND_VARARGS) != 0));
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
        /* The method operand has kept the function and the receiver alive;
         * releasing it can run a weakref callback or a finalizer, with the
         * caller current and the child not started.  A tuple call's caller
         * releases its operands. */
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

Py_NO_INLINE _PyCallResult
_PyEval_call_run_instrumented_result(PyThreadState *tstate, _PyInterpreterFrame *frame,
                             _PyInstr *head, _PyIRWord word, PyValueBorrow callable,
                             PyValue first, PyValue result, int flags,
                             int keywords);

/* The generic CALL and CALL_KW: their words, instrumented or not, and the
 * guarded calls that missed.  Returns {-1, NULL} on error, {0, child} for a
 * pushed frame and {0, NULL} for a finished native call.  The handler keeps
 * what it did before the call in flags (CALL_SELF_PRESENT for a self operand
 * that is not NULL, CALL_INSTRUMENTED and CALL_PERIODIC for what the handler
 * is). */
static inline Py_ALWAYS_INLINE _PyCallResult
call_run(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *head,
         int flags, int keywords)
{
    _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(*head);
    PyValue *slots = _PyFrame_Slots(frame);
    PyValue receiver;
    PyValueBorrow callable = call_expand_method(PyValue_Borrow(slots[IR_B(word)]), flags, &receiver);
    int instrumented = (flags & CALL_INSTRUMENTED) != 0;
    PyValue first = PyValue_NULL;
    if (Py_UNLIKELY(instrumented)) {
        first = call_first_argument(slots, head, receiver, keywords);
        if (_PyEval_call_monitor(tstate, frame, head, callable, first) < 0) {
            return (_PyCallResult){-1, NULL};
        }
    }
    if (call_is_python_function(tstate, callable)) {
        /* A keyword call has no plan here (no site's keyword destinations):
         * the general binding takes it */
        if (!keywords) {
            _PyBindPlan plan;
            int skip = call_skipped_operands(slots, head, word);
            PyFunctionObject *func =
                (PyFunctionObject *)PyValue_AsKnownObjectBorrow(callable);
            if (_PyBindPlan_ForCall(&plan, (PyCodeObject *)func->func_code,
                                    !PyValue_IsNull(receiver) + (int)IR_C(word) - skip,
                                    skip, !PyValue_IsNull(receiver)))
            {
                _PyCallResult pushed = _PyEval_call_bind_positional(
                    tstate, frame, head, callable, receiver, &plan);
                if (pushed.status <= 0) {
                    return pushed;
                }
            }
        }
        return _PyEval_call_push_python(tstate, frame, head, callable, receiver,
                                keywords);
    }
    PyValue result = call_vector_impl(tstate, frame, head, callable, receiver,
                                      keywords);
    if (Py_UNLIKELY(instrumented)) {
        return _PyEval_call_run_instrumented_result(tstate, frame, head, word,
                                            callable, first, result, flags,
                                            keywords);
    }
    /* The callee may have run Python, but nothing that the rest of the
     * call reads can have changed.  A native callee returns on the C
     * stack above this activation, so this frame is the current one;
     * the executing copy of the code, and so the head, is fixed for the
     * life of the code object (register-ir.md 1.10), as value_operation_
     * refresh() asserts; and the frame's slots stay where they are.  The
     * temporaries are owned by their homes and a local that the callee
     * rebound keeps its old value alive, so publishing reads nothing
     * stale.  A finalizer that the release runs is in the same position.
     * Only an event's callback (_PyEval_call_run_instrumented_result) reads the
     * frame after the call. */
    assert(tstate->current_frame == frame);
    assert(_PyFrame_GetCode(frame)->_co_exec != NULL &&
           frame->ir_words == _PyFrame_GetCode(frame)->_co_exec->words);
    if (PyValue_IsNull(result)) {
        return (_PyCallResult){-1, NULL};
    }
    /* The keyword names operand of CALL_KW is not a slot. */
    PyValue displaced = call_publish(frame, head, word, result,
                                     (int)IR_C(word) - keywords);
    PyValue_XCLOSE(displaced);
    if ((flags & CALL_PERIODIC) && check_periodics_at_end(tstate, frame) < 0) {
        return (_PyCallResult){-1, NULL};
    }
    return (_PyCallResult){0, NULL};
}

/* Whether the call whose head is head is a CALL_KW: its last operand is the
 * constant tuple of the keyword names, which is no slot */
static inline int
rop_call_keywords(const _PyIRWord *head)
{
    return IR_IS_KW_WORD(head[0]);
}

/* The rows of Call.Generic (Python/register_ops/calls.rop) on call_run's
 * paths.  A generator function takes the native path: vectorcall creates the
 * generator. */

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

/* Both paths are functions in ceval.c: each compiled copy of Call.Generic
 * and CallKw.Generic calls the one body, as the interpreter's arm does */
Py_NO_INLINE _PyInterpreterFrame *
_PyRop_PushPython(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue *fn, const _PyIRWord *head);

/* The rows of the native specializations of Call (Python/register_ops/calls.rop,
 * Call.Type1 to Call.DescriptorNoargs), the guards and calls of golden87's
 * CALL_TYPE_1 to CALL_METHOD_DESCRIPTOR_FAST.  A native arm runs where the
 * call's operands stand: an operand is read through its home, and the arm's
 * publication releases the temporaries. */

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

/* The arguments that the call gives, as golden87's oparg counted them: the
 * operands, less a self slot */
static inline int
rop_call_oparg(const _PyIRWord *head)
{
    return (int)IR_C(head[0]) - _PyIR_CallHasSelf(head[0]);
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_CallBuiltinO(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValueBorrow fn, const _PyIRWord *head);

/* The row of the generator-creating plan arms (Python/register_ops/calls.rop):
 * plan_fits is every test that call_bind_core makes before it changes
 * anything, so that plan_generator has no decline: the plan is valid for this
 * call's self slot, the frame fits the arena, the function's own defaults
 * cover what the plan leaves to them, and its keyword-only defaults are
 * there.  (push_plan takes the binder's own decline instead.) */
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

Py_NO_INLINE _PyInterpreterFrame *
_PyRop_PushPlan(PyThreadState *tstate, _PyInterpreterFrame *frame,
                PyValue *fn, const _PyIRWord *head, const _PyFbCall *fb);

Py_NO_INLINE PyValue
_PyRop_PlanGenerator(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue *fn, const _PyIRWord *head, const _PyFbCall *fb);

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

/* The rows of Call.Observed: the events of call_run with CALL_INSTRUMENTED */

Py_NO_INLINE int
_PyRop_CallEvent(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 _PyInstr *site, PyValueBorrow fn, const _PyIRWord *head);

/* The rows of CallEx (Python/register_ops/calls.rop): the tuple, the CALL
 * event, the binding of a Python callee, and the native call.  The tuple that star_tuple made is an owner of the call: each
 * row below takes it. */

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

PyAPI_FUNC(PyValue) _PyRop_HoldKwargs(_PyInterpreterFrame *frame, const _PyIRWord *head);

PyAPI_FUNC(PyValue) _PyRop_StarTuple(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 PyValueBorrow fn, const _PyIRWord *head);

PyValue
_PyRop_CallEventEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _PyInstr *site, PyValue fo, PyValue tup, const _PyIRWord *head);

PyAPI_FUNC(PyValue) _PyRop_CallNativeEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue fo, PyValue ko, PyValue tup, const _PyIRWord *head);

PyValue
_PyRop_CallNativeObservedEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            _PyInstr *site, PyValue fo, PyValue ko, PyValue tup,
                            const _PyIRWord *head);

_PyInterpreterFrame *
_PyRop_PushPythonEx(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyValue *fn, PyValue fo, PyValue ko, PyValue tup,
                    const _PyIRWord *head, const _PyFbCall *fb);

static inline void
_PyRop_RetireFailedHeldEx(_PyInterpreterFrame *frame, PyValue *fn, PyValue fo,
                          PyValue ko, const _PyIRWord *head)
{
    PyValue_XCLOSE(ko);
    PyValue_XCLOSE(fo);
    _PyRop_RetireFailedArgs(frame, fn, head);
}

/* The rows of the observed forms of Call and CallKw that hold the callable
 * (CALL event first): the shared rows on the held value */

PyAPI_FUNC(bool) _PyRop_PythonTargetHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        PyValue fo, const _PyIRWord *head);

_PyInterpreterFrame *
_PyRop_PushPythonHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      PyValue *fn, PyValue fo, const _PyIRWord *head);

PyValue
_PyRop_CallNativeObservedHeld(PyThreadState *tstate, _PyInterpreterFrame *frame,
                              _PyInstr *site, PyValue fo,
                              const _PyIRWord *head);

static inline void
_PyRop_RetireFailedHeld(_PyInterpreterFrame *frame, PyValue *fn, PyValue fo,
                        const _PyIRWord *head)
{
    PyValue_XCLOSE(fo);
    _PyRop_RetireFailedArgs(frame, fn, head);
}

PyAPI_FUNC(bool) _PyRop_KwargsPending(_PyInterpreterFrame *frame);

PyAPI_FUNC(PyValue) _PyRop_NewKwargs(_PyInterpreterFrame *frame);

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
#ifndef NDEBUG
    _PyStackChunk *chunk = tstate->datastack_chunk;
    PyObject **top = tstate->datastack_top;
    PyObject **limit = tstate->datastack_limit;
#endif
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    assert(nargs >= 0);
    assert(nargs == 0 || args != NULL);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    _PyInterpreterFrame *frame;
    /* A generator function's call creates its generator, not a frame to
     * run: it takes the general path, which binds into the generator. */
    if (kwnames == NULL && code_binds_exactly(code, nargs) &&
        !code_creates_generator(code))
    {
        /* Nothing here runs Python, so func's code cannot change before
         * the frame holds a count of it. */
        CALL_STAT_INC(frames_pushed);
        if (_PyCode_GetExec(code) == NULL) {
            Py_XDECREF(locals);
            return PyValue_NULL;
        }
        frame = _PyThreadState_PushFrame(tstate, code->co_framesize);
        if (frame == NULL) {
            Py_XDECREF(locals);
            _PyErr_NoMemory(tstate);
            return PyValue_NULL;
        }
        _PyFrame_Initialize(tstate, frame,
                            PyValue_DUP(PyValue_FromObjectBorrow(func)),
                            locals, code, frame->base, NULL);
        _PyFrame_CopyFreeVars(frame, code);
        for (Py_ssize_t i = 0; i < nargs; i++) {
            frame->base[i] = PyValue_DUP(vector_arg(args, i, objects));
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
#ifndef NDEBUG
    /* The first root chunk is retained even after its initial frame exits. */
    assert(chunk == NULL || tstate->datastack_chunk == chunk);
    assert(chunk == NULL || tstate->datastack_top == top);
    assert(chunk == NULL || tstate->datastack_limit == limit);
#endif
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
