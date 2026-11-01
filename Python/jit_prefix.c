/* Bounded scalar plans for the first, transactional prefix contract stage. */
#include "Python.h"

#include "pycore_code.h"
#include "pycore_interp.h"
#include "pycore_interpframe.h"
#include "pycore_jit_prefix.h"
#include "pycore_long.h"
#include "pycore_pystate.h"

enum {
    PREFIX_UNSEEN,
    PREFIX_ELIGIBLE,
    PREFIX_BUILDING,
    PREFIX_ACTIVE,
    PREFIX_REJECTED,
    PREFIX_RESOURCE_DISABLED,
    PREFIX_OBSERVER_DISABLED,
};

#define PREFIX_SUCCESS_SEEN 128

static inline int
prefix_state(const _PyCodeExec *exec)
{
    return exec->prefix_state & ~PREFIX_SUCCESS_SEEN;
}

static inline void
set_prefix_state(_PyCodeExec *exec, int state)
{
    exec->prefix_state = (uint8_t)(state | (exec->prefix_state & PREFIX_SUCCESS_SEEN));
}

typedef struct {
    uint16_t home;
    int value;
} PrefixHome;

typedef struct {
    _PyJitPrefixPlan *plan;
    PrefixHome homes[_PY_JIT_PREFIX_MAX_VALUES];
    uint8_t kinds[_PY_JIT_PREFIX_MAX_VALUES];
    uint64_t float_bits[_PY_JIT_PREFIX_MAX_VALUES];
    int nhomes;
} PrefixBuilder;

static int
home_index(PrefixBuilder *b, int home, int create)
{
    for (int i = 0; i < b->nhomes; i++) {
        if (b->homes[i].home == home) {
            return i;
        }
    }
    if (!create || b->nhomes == _PY_JIT_PREFIX_MAX_VALUES) {
        return -1;
    }
    int i = b->nhomes++;
    b->homes[i] = (PrefixHome){.home = (uint16_t)home, .value = -1};
    return i;
}

static int
input_value(PrefixBuilder *b, int home)
{
    _PyJitPrefixPlan *p = b->plan;
    int i = home_index(b, home, 1);
    if (i < 0) {
        return -1;
    }
    if (b->homes[i].value >= 0) {
        return b->homes[i].value;
    }
    if (home >= p->nlocalsplus || p->ninputs == _PY_JIT_PREFIX_MAX_INPUTS) {
        return -1;
    }
    int value = p->ninputs++;
    p->input_homes[value] = (uint16_t)home;
    b->kinds[value] = _PY_JIT_PREFIX_INT32;
    b->homes[i].value = value;
    return value;
}

static int
new_value(PrefixBuilder *b, int kind)
{
    int value = b->plan->nvalues;
    if (value == _PY_JIT_PREFIX_MAX_VALUES) {
        return -1;
    }
    b->plan->nvalues++;
    b->kinds[value] = (uint8_t)kind;
    return value;
}

static int
append_op(PrefixBuilder *b, int kind, int lhs, int rhs, int32_t immediate)
{
    _PyJitPrefixPlan *p = b->plan;
    /* Distinct physical homes may hold one scalar value. Consume each home
     * independently below; sharing the arithmetic does not share owners. */
    for (int i = 0; i < p->nops; i++) {
        const _PyJitPrefixOp *op = &p->ops[i];
        if (op->kind == kind && op->lhs == lhs && op->rhs == rhs
            && op->immediate == immediate)
        {
            return op->dst;
        }
    }
    if (p->nops == _PY_JIT_PREFIX_MAX_WORDS) {
        return -1;
    }
    int value = new_value(b, _PY_JIT_PREFIX_INT32);
    if (value < 0) {
        return -1;
    }
    p->ops[p->nops++] = (_PyJitPrefixOp){
        .kind = (uint8_t)kind, .dst = (uint8_t)value,
        .lhs = (uint8_t)lhs, .rhs = (uint8_t)rhs, .immediate = immediate,
    };
    return value;
}

static int
write_home(PrefixBuilder *b, int home, int value)
{
    _PyJitPrefixPlan *p = b->plan;
    if (home < p->nlocalsplus || home >= p->nslots) {
        return 0;
    }
    int i = home_index(b, home, 1);
    if (i < 0 || b->homes[i].value >= 0) {
        /* An unconsumed temporary cannot be overwritten without reproducing
         * its ownership operation, which this no-release tier does not do. */
        return 0;
    }
    int found = 0;
    for (int k = 0; k < p->nwritable; k++) {
        found |= p->writable_homes[k] == home;
    }
    if (!found) {
        if (p->nwritable == _PY_JIT_PREFIX_MAX_WORDS) {
            return 0;
        }
        p->writable_homes[p->nwritable++] = (uint16_t)home;
    }
    b->homes[i].value = value;
    return 1;
}

static void
consume_home(PrefixBuilder *b, int home)
{
    if (home >= b->plan->nlocalsplus) {
        int i = home_index(b, home, 0);
        assert(i >= 0);
        b->homes[i].value = -1;
    }
}

static int
literal_two(const _PyJitPrefixPlan *p, int value)
{
    for (int i = 0; i < p->nops; i++) {
        if (p->ops[i].dst == value) {
            return p->ops[i].kind == _PY_JIT_PREFIX_CONST_INT
                   && p->ops[i].immediate == 2;
        }
    }
    return 0;
}

static int
decode_prefix(PyCodeObject *co, _PyJitPrefixPlan *p)
{
    if (co->co_framesize < FRAME_SPECIALS_SIZE) {
        return 0;
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(co);
    if (Py_SIZE(co) < 5 || nslots < co->co_nlocalsplus
        || nslots > IR_MAX_SLOTS || co->co_nlocalsplus < 0
        || PyBytes_GET_SIZE(co->co_exceptiontable) != 0
        || _PyCode_InstrHandler(co, 0) != RESUME)
    {
        return 0;
    }
    *p = (_PyJitPrefixPlan){
        .version = _PY_JIT_PREFIX_PLAN_VERSION, .first_word = 1,
        .nslots = (uint16_t)nslots,
        .nlocalsplus = (uint16_t)co->co_nlocalsplus, .nvalues = 2,
    };
    PrefixBuilder b = {.plan = p};
    int end = 1;
    for (; end < Py_SIZE(co) && end <= _PY_JIT_PREFIX_MAX_WORDS; end++) {
        _PyIRWord word = _PyCode_WORDS(co)[end];
        int handler = IR_HANDLER(word);
        if (handler < 0 || handler >= IR_NUM_HANDLERS) {
            return 0;
        }
        int kind;
        switch (handler) {
            case BINARY_OP_ADD: kind = _PY_JIT_PREFIX_ADD; break;
            case BINARY_OP_SUBTRACT: kind = _PY_JIT_PREFIX_SUBTRACT; break;
            case BINARY_OP_MULTIPLY: kind = _PY_JIT_PREFIX_MULTIPLY; break;
            case BINARY_OP_FLOOR_DIVIDE: kind = _PY_JIT_PREFIX_FLOOR_TWO; break;
            case LOAD_CONST_INLINE_INT:
            case LOAD_CONST_INLINE_FLOAT:
            case LOAD_SMALL_INT_INLINE:
                kind = _PY_JIT_PREFIX_CONST_INT;
                break;
            default:
                goto finish;
        }
        const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
        if (!(fmt->flags & _PyIR_VALID)
            || fmt->flags & (_PyIR_WINDOW | _PyIR_JUMPS | _PyIR_FORWARD
                             | _PyIR_TRANSPARENT | _PyIR_NO_FOLD))
        {
            return 0;
        }
        int dst = -1;
        int homes[2] = {-1, -1};
        uint32_t fields[4] = {IR_A(word), IR_B(word), IR_C(word), IR_D(word)};
        for (int r = 0; r < 4; r++) {
            int role = fmt->roles[r];
            if (role == _PyIR_ROLE_DST || role >= _PyIR_ROLE_IN0) {
                if (fields[r] >= nslots) {
                    return 0;
                }
                if (role == _PyIR_ROLE_DST) {
                    dst = (int)fields[r];
                }
                else {
                    int k = role - _PyIR_ROLE_IN0;
                    if (k >= 2 || (fields[r] < co->co_nlocalsplus
                                   && !(fmt->borrow_mask & (1 << k))))
                    {
                        return 0;
                    }
                    homes[k] = (int)fields[r];
                }
            }
            if (role == _PyIR_ROLE_FB
                && (fields[r] == 0 || fields[r] >= co->co_nfeedback))
            {
                return 0;
            }
        }
        if (dst < co->co_nlocalsplus || dst < 0) {
            return 0;
        }
        int value;
        if (fmt->ninputs == 0) {
            int oparg = _PyCode_InstrOparg(co, end);
            if (handler == LOAD_SMALL_INT_INLINE) {
                if (oparg < 0 || oparg >= _PY_NSMALLPOSINTS) {
                    return 0;
                }
                value = append_op(&b, kind, 0, 0, oparg);
            }
            else {
                if (oparg < 0 || oparg >= PyTuple_GET_SIZE(co->co_consts)) {
                    return 0;
                }
                PyObject *constant = PyTuple_GET_ITEM(co->co_consts, oparg);
                if (handler == LOAD_CONST_INLINE_INT) {
                    if (!_PyLong_CheckExactAndCompact(constant)) {
                        return 0;
                    }
                    value = append_op(&b, kind, 0, 0,
                                     (int32_t)_PyLong_CompactValue((PyLongObject *)constant));
                }
                else {
                    if (!PyFloat_CheckExact(constant) || isnan(PyFloat_AS_DOUBLE(constant))) {
                        return 0;
                    }
                    value = new_value(&b, _PY_JIT_PREFIX_FLOAT64);
                    if (value >= 0) {
                        double number = PyFloat_AS_DOUBLE(constant);
                        memcpy(&b.float_bits[value], &number, sizeof(number));
                    }
                }
            }
        }
        else {
            if (fmt->ninputs != 2 || homes[0] < 0 || homes[1] < 0) {
                return 0;
            }
            int lhs = input_value(&b, homes[0]);
            int rhs = input_value(&b, homes[1]);
            if (lhs < 0 || rhs < 0 || b.kinds[lhs] != _PY_JIT_PREFIX_INT32
                || b.kinds[rhs] != _PY_JIT_PREFIX_INT32)
            {
                return 0;
            }
            if (kind == _PY_JIT_PREFIX_FLOOR_TWO && !literal_two(p, rhs)) {
                return 0;
            }
            value = append_op(&b, kind, lhs, rhs, 0);
            consume_home(&b, homes[0]);
            consume_home(&b, homes[1]);
            p->arithmetic_ops++;
        }
        if (value < 0 || !write_home(&b, dst, value)) {
            return 0;
        }
    }
finish:
    if (end >= Py_SIZE(co) || p->arithmetic_ops < 3 || p->ninputs == 0) {
        return 0;
    }
    p->continuation_word = (uint32_t)end;
    for (int i = 0; i < b.nhomes; i++) {
        if (b.homes[i].home < p->nlocalsplus || b.homes[i].value < 0) {
            continue;
        }
        if (p->noutputs == _PY_JIT_PREFIX_MAX_OUTPUTS) {
            return 0;
        }
        int value = b.homes[i].value;
        p->outputs[p->noutputs++] = (_PyJitPrefixOutput){
            .home = b.homes[i].home, .kind = b.kinds[value],
            .value = (uint8_t)value, .literal_bits = b.float_bits[value],
        };
    }
    return p->noutputs != 0;
}

int
_PyJitPrefix_Probe(PyCodeObject *co, _PyCodeExec *exec,
                   _PyJitPrefixPlan *candidate, const _PyJitPrefixPlan **view)
{
    *view = NULL;
#if !defined(__linux__) || !defined(__x86_64__) || defined(Py_GIL_DISABLED) \
    || !defined(Py_STACKREF_INLINE_VALUES) || defined(Py_STATS)
    (void)co;
    (void)exec;
    (void)candidate;
    return 0;
#else
    if (exec == NULL || exec == &_PyIR_InitCleanupExec || co->_co_exec != exec) {
        return 0;
    }
    int state = prefix_state(exec);
    if (state != PREFIX_UNSEEN && state != PREFIX_ELIGIBLE && state != PREFIX_ACTIVE)
    {
        return 0;
    }
    if (!_PyInterpreterState_GET()->opt_config.tagged_values_enabled) {
        return 0;
    }
    if (state == PREFIX_ACTIVE) {
        *view = exec->prefix_plan;
        return 1;
    }
    if (!decode_prefix(co, candidate)) {
        set_prefix_state(exec, PREFIX_REJECTED);
        return 0;
    }
    set_prefix_state(exec, PREFIX_ELIGIBLE);
    *view = candidate;
    return 1;
#endif
}

int
_PyJitPrefix_NoteEligible(PyCodeObject *co, _PyCodeExec *exec,
                          const _PyJitPrefixPlan *view, const _PyJitPrefixPlan **active)
{
    *active = NULL;
    if (exec == NULL || co->_co_exec != exec) {
        return 0;
    }
    if (prefix_state(exec) == PREFIX_ACTIVE) {
        *active = exec->prefix_plan;
        return 1;
    }
    if (prefix_state(exec) != PREFIX_ELIGIBLE) {
        return 0;
    }
    if (exec->prefix_eligible < _PY_JIT_PREFIX_THRESHOLD) {
        exec->prefix_eligible++;
    }
    if (exec->prefix_eligible < _PY_JIT_PREFIX_THRESHOLD) {
        return 0;
    }
    /* Scalar-only storage deliberately bypasses replaceable Python allocator
     * hooks. malloc failure does not create or clear a Python exception.
     * Keep BUILDING and the publication check as the cold-owner boundary. */
    set_prefix_state(exec, PREFIX_BUILDING);
    _PyJitPrefixPlan *owned = NULL;
    if (exec->prefix_fail_alloc) {
        exec->prefix_fail_alloc = 0;
    }
    else {
        owned = malloc(sizeof(*owned));
    }
    if (owned == NULL) {
        if (prefix_state(exec) == PREFIX_BUILDING) {
            set_prefix_state(exec, PREFIX_RESOURCE_DISABLED);
        }
        return 0;
    }
    if (co->_co_exec != exec || prefix_state(exec) != PREFIX_BUILDING) {
        free(owned);
        return 0;
    }
    *owned = *view;
    exec->prefix_plan = owned;
    set_prefix_state(exec, PREFIX_ACTIVE);
    *active = owned;
    return 1;
}

int
_PyJitPrefix_Run(const _PyJitPrefixPlan *p, const int32_t inputs[2],
                 int32_t scratch[_PY_JIT_PREFIX_MAX_VALUES], _PyJitPrefixResult *out)
{
    if (p == NULL || p->version != _PY_JIT_PREFIX_PLAN_VERSION
        || p->ninputs == 0 || p->ninputs > 2 || p->nvalues < 2
        || p->nvalues > _PY_JIT_PREFIX_MAX_VALUES || p->nops > _PY_JIT_PREFIX_MAX_WORDS
        || p->noutputs == 0 || p->noutputs > 2)
    {
        return 0;
    }
    uint32_t initialized = 0;
    for (int i = 0; i < p->ninputs; i++) {
        scratch[i] = inputs[i];
        initialized |= 1U << i;
    }
    for (int i = 0; i < p->nops; i++) {
        const _PyJitPrefixOp *op = &p->ops[i];
        if (op->dst < 2 || op->dst >= p->nvalues || initialized & (1U << op->dst)) {
            return 0;
        }
        int32_t result;
        if (op->kind == _PY_JIT_PREFIX_CONST_INT) {
            result = op->immediate;
        }
        else {
            if (op->lhs >= p->nvalues || op->rhs >= p->nvalues
                || !(initialized & (1U << op->lhs)) || !(initialized & (1U << op->rhs)))
            {
                return 0;
            }
            int32_t lhs = scratch[op->lhs], rhs = scratch[op->rhs];
            switch (op->kind) {
                case _PY_JIT_PREFIX_ADD:
                    if (__builtin_add_overflow(lhs, rhs, &result)) { return 0; }
                    break;
                case _PY_JIT_PREFIX_SUBTRACT:
                    if (__builtin_sub_overflow(lhs, rhs, &result)) { return 0; }
                    break;
                case _PY_JIT_PREFIX_MULTIPLY:
                    if (__builtin_mul_overflow(lhs, rhs, &result)) { return 0; }
                    break;
                case _PY_JIT_PREFIX_FLOOR_TWO:
                    if (lhs < 0 || rhs != 2) { return 0; }
                    result = (int32_t)((uint32_t)lhs >> 1);
                    break;
                default:
                    return 0;
            }
        }
        scratch[op->dst] = result;
        initialized |= 1U << op->dst;
    }
    _PyJitPrefixResult result = {0};
    for (int i = 0; i < p->noutputs; i++) {
        const _PyJitPrefixOutput *output = &p->outputs[i];
        if (output->value >= p->nvalues) { return 0; }
        if (output->kind == _PY_JIT_PREFIX_INT32) {
            if (!(initialized & (1U << output->value))) { return 0; }
            result.integers[i] = scratch[output->value];
        }
        else if (output->kind != _PY_JIT_PREFIX_FLOAT64) {
            return 0;
        }
    }
    *out = result;
    return 1;
}

void
_PyJitPrefix_Disable(_PyCodeExec *exec)
{
    if (exec != NULL && exec != &_PyIR_InitCleanupExec) {
        set_prefix_state(exec, PREFIX_OBSERVER_DISABLED);
    }
}

void
_PyJitPrefix_Clear(_PyCodeExec *exec)
{
    _PyJitPrefixPlan *owned = exec->prefix_plan;
    exec->prefix_plan = NULL;
    exec->prefix_state = PREFIX_RESOURCE_DISABLED;
    exec->prefix_fail_alloc = 0;
    free(owned);
}

size_t
_PyJitPrefix_SizeOf(const _PyCodeExec *exec)
{
    return exec->prefix_plan == NULL ? 0 : sizeof(_PyJitPrefixPlan);
}

void
_PyJitPrefix_NoteSuccess(_PyCodeExec *exec)
{
    if (!(exec->prefix_state & PREFIX_SUCCESS_SEEN)) {
        exec->prefix_state |= PREFIX_SUCCESS_SEEN;
    }
#ifdef Py_DEBUG
    if (exec->prefix_successes != UINT64_MAX) {
        exec->prefix_successes++;
    }
#endif
}

void
_PyJitPrefix_NoteDecline(_PyCodeExec *exec)
{
#ifdef Py_DEBUG
    if (exec != NULL && exec->prefix_declines != UINT64_MAX) {
        exec->prefix_declines++;
    }
#else
    (void)exec;
#endif
}

void
_PyJitPrefix_GetStats(const _PyCodeExec *exec, uint64_t *successes, uint64_t *declines,
                      unsigned int *eligible, int *active, int *seen, int *available)
{
    *eligible = exec->prefix_eligible;
    *active = prefix_state(exec) == PREFIX_ACTIVE;
    *seen = (exec->prefix_state & PREFIX_SUCCESS_SEEN) != 0;
#ifdef Py_DEBUG
    *successes = exec->prefix_successes;
    *declines = exec->prefix_declines;
    *available = 1;
#else
    *successes = *declines = 0;
    *available = 0;
#endif
}

int
_PyJitPrefix_FailNextAllocation(_PyCodeExec *exec)
{
    if (exec == NULL || exec == &_PyIR_InitCleanupExec
        || prefix_state(exec) != PREFIX_ELIGIBLE || exec->prefix_fail_alloc
        || exec->prefix_eligible >= _PY_JIT_PREFIX_THRESHOLD)
    {
        return 0;
    }
    exec->prefix_fail_alloc = 1;
    return 1;
}
