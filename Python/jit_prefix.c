/* Bounded transactional prefixes with scalar-only native owners. */
#include "Python.h"

#include "pycore_code.h"
#include "pycore_interp.h"
#include "pycore_interpframe.h"
#include "pycore_jit_prefix.h"
#include "pycore_long.h"
#include "pycore_pystate.h"
#include "jit_x86.h"

#if defined(__linux__) && defined(__x86_64__)
#  include <sys/mman.h>
#  include <unistd.h>
#endif

typedef int (*PrefixEntry)(const int32_t *, int32_t *);

typedef struct {
    /* First-member conversion keeps public Plan views scalar-only. */
    _PyJitPrefixPlan plan;
    void *mapping;
    size_t mapping_size;
    size_t code_size;
    PrefixEntry entry;
    unsigned int spills;
} PrefixOwner;

typedef struct {
    jit_buf *code;
    const _PyJitPrefixPlan *plan;
    int locations[_PY_JIT_PREFIX_MAX_VALUES];
    int values[6];
    int last[_PY_JIT_PREFIX_MAX_VALUES];
    uint32_t spilled;
    int position;
    unsigned int spills;
} PrefixEmitter;

static const jit_reg prefix_registers[6] = {
    X86_RCX, X86_RDX, X86_R8, X86_R9, X86_R10, X86_R11,
};

/* Validate every index before emitter tables or initialized values are read. */
static int
validate_plan(const _PyJitPrefixPlan *p)
{
    if (p == NULL || p->version != _PY_JIT_PREFIX_PLAN_VERSION
        || p->ninputs == 0 || p->ninputs > 2 || p->nvalues < 2
        || p->nvalues > _PY_JIT_PREFIX_MAX_VALUES || p->nops == 0
        || p->nops > _PY_JIT_PREFIX_MAX_WORDS || p->noutputs == 0
        || p->noutputs > 2 || p->nwritable > _PY_JIT_PREFIX_MAX_WORDS
        || p->arithmetic_ops < 3 || p->arithmetic_ops > _PY_JIT_PREFIX_MAX_WORDS
        || p->first_word >= p->continuation_word
        || p->continuation_word - p->first_word > _PY_JIT_PREFIX_MAX_WORDS
        || p->nlocalsplus > p->nslots)
    {
        return 0;
    }
    uint32_t initialized = (1U << p->ninputs) - 1;
    uint32_t constants = 0;
    int32_t literals[_PY_JIT_PREFIX_MAX_VALUES] = {0};
    for (int i = 0; i < p->ninputs; i++) {
        if (p->input_homes[i] >= p->nlocalsplus) { return 0; }
        for (int j = 0; j < i; j++) {
            if (p->input_homes[i] == p->input_homes[j]) { return 0; }
        }
    }
    for (int i = 0; i < p->nwritable; i++) {
        if (p->writable_homes[i] < p->nlocalsplus || p->writable_homes[i] >= p->nslots) {
            return 0;
        }
        for (int j = 0; j < i; j++) {
            if (p->writable_homes[i] == p->writable_homes[j]) { return 0; }
        }
    }
    for (int i = 0; i < p->nops; i++) {
        const _PyJitPrefixOp *op = &p->ops[i];
        if (op->dst < 2 || op->dst >= p->nvalues || initialized & (1U << op->dst)) {
            return 0;
        }
        if (op->kind == _PY_JIT_PREFIX_CONST_INT) {
            literals[op->dst] = op->immediate;
            constants |= 1U << op->dst;
        }
        else {
            if (op->lhs >= p->nvalues || op->rhs >= p->nvalues
                || !(initialized & (1U << op->lhs)) || !(initialized & (1U << op->rhs)))
            {
                return 0;
            }
            switch (op->kind) {
                case _PY_JIT_PREFIX_ADD:
                case _PY_JIT_PREFIX_SUBTRACT:
                case _PY_JIT_PREFIX_MULTIPLY:
                    break;
                case _PY_JIT_PREFIX_FLOOR_TWO:
                    if (!(constants & (1U << op->rhs)) || literals[op->rhs] != 2) {
                        return 0;
                    }
                    break;
                default:
                    return 0;
            }
        }
        initialized |= 1U << op->dst;
    }
    for (int i = 0; i < p->noutputs; i++) {
        const _PyJitPrefixOutput *out = &p->outputs[i];
        if (out->home < p->nlocalsplus || out->home >= p->nslots
            || out->value >= p->nvalues
            || (out->kind != _PY_JIT_PREFIX_INT32 && out->kind != _PY_JIT_PREFIX_FLOAT64))
        {
            return 0;
        }
        if (out->kind == _PY_JIT_PREFIX_INT32 && !(initialized & (1U << out->value))) {
            return 0;
        }
        int writable = 0;
        for (int j = 0; j < p->nwritable; j++) {
            writable |= out->home == p->writable_homes[j];
        }
        if (!writable) { return 0; }
        for (int j = 0; j < i; j++) {
            if (out->home == p->outputs[j].home) { return 0; }
        }
        if (out->kind == _PY_JIT_PREFIX_FLOAT64
            && (out->literal_bits & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000)
            && (out->literal_bits & UINT64_C(0x000fffffffffffff)) != 0)
        {
            return 0;
        }
    }
    return 1;
}

static int
take_register(PrefixEmitter *e, unsigned int pinned)
{
    int choice = -1;
    for (int i = 0; i < 6; i++) {
        if (pinned & (1U << i)) { continue; }
        if (e->values[i] < 0) { choice = i; break; }
        if (choice < 0 || e->last[e->values[i]] > e->last[e->values[choice]]) {
            choice = i;
        }
    }
    if (choice < 0) { e->code->failed = 1; return 0; }
    int value = e->values[choice];
    if (value >= 0) {
        if (e->last[value] >= e->position) {
            jit_store32(e->code, X86_RSI, value * 4, prefix_registers[choice]);
            e->spilled |= 1U << value;
            e->spills++;
        }
        e->locations[value] = -1;
    }
    e->values[choice] = -1;
    return choice;
}

static int
value_register(PrefixEmitter *e, int value, unsigned int pinned)
{
    if (e->locations[value] >= 0) { return e->locations[value]; }
    int reg = take_register(e, pinned);
    if (e->spilled & (1U << value)) {
        jit_load32(e->code, prefix_registers[reg], X86_RSI, value * 4);
    }
    else if (value < e->plan->ninputs) {
        jit_load32(e->code, prefix_registers[reg], X86_RDI, value * 4);
    }
    else {
        e->code->failed = 1;
    }
    e->locations[value] = reg;
    e->values[reg] = value;
    return reg;
}

static int
emit_prefix(const _PyJitPrefixPlan *p, jit_buf *b, unsigned int *spills)
{
    PrefixEmitter e = {.code = b, .plan = p};
    for (int i = 0; i < _PY_JIT_PREFIX_MAX_VALUES; i++) {
        e.locations[i] = e.last[i] = -1;
    }
    for (int i = 0; i < 6; i++) { e.values[i] = -1; }
    for (int i = 0; i < p->nops; i++) {
        const _PyJitPrefixOp *op = &p->ops[i];
        if (op->kind != _PY_JIT_PREFIX_CONST_INT) {
            e.last[op->lhs] = i;
            e.last[op->rhs] = i;
        }
    }
    for (int i = 0; i < p->noutputs; i++) {
        if (p->outputs[i].kind == _PY_JIT_PREFIX_INT32) {
            e.last[p->outputs[i].value] = p->nops;
        }
    }
    /* ENDBR64 is harmless without CET and admits an indirect CET call. */
    jit_byte(b, 0xF3); jit_byte(b, 0x0F); jit_byte(b, 0x1E); jit_byte(b, 0xFA);
    int decline = jit_new_label(b);
    for (int i = 0; i < p->nops; i++) {
        const _PyJitPrefixOp *op = &p->ops[i];
        e.position = i;
        int dst;
        if (op->kind == _PY_JIT_PREFIX_CONST_INT) {
            dst = take_register(&e, 0);
            jit_mov_imm32(b, prefix_registers[dst], (uint32_t)op->immediate);
        }
        else {
            int lhs = value_register(&e, op->lhs, 0);
            int rhs = -1;
            unsigned int pinned = 1U << lhs;
            if (op->kind != _PY_JIT_PREFIX_FLOOR_TWO) {
                rhs = value_register(&e, op->rhs, pinned);
                pinned |= 1U << rhs;
            }
            if (e.last[op->lhs] == i) { dst = lhs; }
            else if ((op->kind == _PY_JIT_PREFIX_ADD || op->kind == _PY_JIT_PREFIX_MULTIPLY)
                     && e.last[op->rhs] == i)
            {
                dst = rhs;
            }
            else {
                dst = take_register(&e, pinned);
            }
            if (op->kind == _PY_JIT_PREFIX_FLOOR_TWO) {
                jit_test32(b, prefix_registers[lhs], prefix_registers[lhs]);
                jit_jcc(b, X86_S, decline);
                if (dst != lhs) { jit_mov32(b, prefix_registers[dst], prefix_registers[lhs]); }
                jit_shr32_imm(b, prefix_registers[dst], 1);
            }
            else {
                int other = rhs;
                if (dst == rhs && dst != lhs) { other = lhs; }
                else if (dst != lhs) { jit_mov32(b, prefix_registers[dst], prefix_registers[lhs]); }
                if (op->kind == _PY_JIT_PREFIX_ADD) {
                    jit_add32(b, prefix_registers[dst], prefix_registers[other]);
                }
                else if (op->kind == _PY_JIT_PREFIX_SUBTRACT) {
                    jit_sub32(b, prefix_registers[dst], prefix_registers[other]);
                }
                else {
                    jit_imul32(b, prefix_registers[dst], prefix_registers[other]);
                }
                jit_jcc(b, X86_O, decline);
            }
            int old = e.values[dst];
            if (old >= 0) { e.locations[old] = -1; }
        }
        e.values[dst] = op->dst;
        e.locations[op->dst] = dst;
        for (int r = 0; r < 6; r++) {
            int value = e.values[r];
            if (value >= 0 && e.last[value] <= i) {
                e.locations[value] = -1;
                e.values[r] = -1;
            }
        }
    }
    e.position = p->nops;
    for (int i = 0; i < p->noutputs; i++) {
        if (p->outputs[i].kind == _PY_JIT_PREFIX_INT32) {
            int reg = value_register(&e, p->outputs[i].value, 0);
            jit_store32(b, X86_RSI, (_PY_JIT_PREFIX_MAX_VALUES + i) * 4,
                        prefix_registers[reg]);
        }
    }
    jit_mov_imm32(b, X86_RAX, 1);
    jit_ret(b);
    jit_bind(b, decline);
    jit_mov_imm32(b, X86_RAX, 0);
    jit_ret(b);
    *spills = e.spills;
    return jit_resolve(b);
}

_PyJitPrefixPlan *
_PyJitPrefix_CompilePlan(const _PyJitPrefixPlan *plan, int fault_stage)
{
#if defined(__linux__) && defined(__x86_64__)
    if (!validate_plan(plan) || fault_stage < 0 || fault_stage > _PY_JIT_PREFIX_FAULT_CAPACITY
        || fault_stage == _PY_JIT_PREFIX_FAULT_OWNER)
    {
        return NULL;
    }
    PrefixOwner *owner = malloc(sizeof(*owner));
    if (owner == NULL) { return NULL; }
    *owner = (PrefixOwner){.plan = *plan};
    uint8_t bytes[4096];
    int labels[4];
    jit_fixup fixups[32];
    jit_buf code = {.code = bytes, .capacity = sizeof(bytes),
                    .labels = labels, .labels_capacity = Py_ARRAY_LENGTH(labels),
                    .fixups = fixups, .fixups_capacity = Py_ARRAY_LENGTH(fixups)};
    if (fault_stage == _PY_JIT_PREFIX_FAULT_CAPACITY) { code.capacity = 1; }
    if (emit_prefix(plan, &code, &owner->spills) < 0) { goto fail; }
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || (size_t)code.size > SIZE_MAX - ((size_t)page - 1)) { goto fail; }
    owner->mapping_size = ((size_t)code.size + (size_t)page - 1) / (size_t)page * (size_t)page;
    if (fault_stage == _PY_JIT_PREFIX_FAULT_MAP) { goto fail; }
    void *mapping = mmap(NULL, owner->mapping_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) { goto fail; }
    /* NULL denotes no owned mapping and is not a callable entry address. */
    if (mapping == NULL) {
        int result = munmap(mapping, owner->mapping_size);
        assert(result == 0);
        (void)result;
        goto fail;
    }
    owner->mapping = mapping;
    memcpy(mapping, bytes, code.size);
    if (fault_stage == _PY_JIT_PREFIX_FAULT_PROTECT
        || mprotect(mapping, owner->mapping_size, PROT_READ | PROT_EXEC) < 0)
    {
        goto fail;
    }
    owner->code_size = code.size;
    owner->entry = (PrefixEntry)mapping;
    return &owner->plan;
fail:
    _PyJitPrefix_FreePlan(&owner->plan);
    return NULL;
#else
    (void)plan;
    (void)fault_stage;
    return NULL;
#endif
}

void
_PyJitPrefix_FreePlan(_PyJitPrefixPlan *plan)
{
    if (plan == NULL) { return; }
    PrefixOwner *owner = (PrefixOwner *)plan;
#if defined(__linux__) && defined(__x86_64__)
    if (owner->mapping != NULL) {
        int result = munmap(owner->mapping, owner->mapping_size);
        assert(result == 0);
        (void)result;
    }
#endif
    free(owner);
}

int
_PyJitPrefix_GetNativeInfo(const _PyJitPrefixPlan *plan, _PyJitPrefixNativeInfo *info)
{
    if (plan == NULL) { return 0; }
    const PrefixOwner *owner = (const PrefixOwner *)plan;
    if (owner->entry == NULL) { return 0; }
    *info = (_PyJitPrefixNativeInfo){.address = (uintptr_t)owner->mapping,
        .mapping_size = owner->mapping_size, .code_size = owner->code_size,
        .owner_size = sizeof(*owner), .spills = owner->spills};
    return 1;
}

static inline int
prefix_state(const _PyCodeExec *exec)
{
    return exec->prefix_state & ~_PY_JIT_PREFIX_SUCCESS_SEEN;
}

static inline void
set_prefix_state(_PyCodeExec *exec, int state)
{
    exec->prefix_state = (uint8_t)(state | (exec->prefix_state & _PY_JIT_PREFIX_SUCCESS_SEEN));
}

typedef struct {
    uint16_t home;
    int value;
} PrefixHome;

typedef struct {
    _PyJitPrefixPlan *plan;
    PrefixHome homes[_PY_JIT_PREFIX_MAX_VALUES];
    uint8_t kinds[_PY_JIT_PREFIX_MAX_VALUES];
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
decode_block(PyCodeObject *co, int start, _PyJitPrefixPlan *p)
{
    if (co->co_framesize < FRAME_SPECIALS_SIZE) {
        return 0;
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(co);
    if (Py_SIZE(co) < 5 || nslots < co->co_nlocalsplus
        || nslots > IR_MAX_SLOTS || co->co_nlocalsplus < 0
        || PyBytes_GET_SIZE(co->co_exceptiontable) != 0
        || start <= 0 || start >= Py_SIZE(co)
        || _PyCode_InstrHandler(co, start) != BINARY_OP_ADD
        || (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                            CO_ITERABLE_COROUTINE)))
    {
        return 0;
    }
    int head_fb = _PyCode_InstrFbIndex(co, start);
    if (head_fb <= 0 || head_fb >= co->co_nfeedback ||
        _PyIR_FBINIT_KIND(_PyCode_FBINIT(co)[head_fb]) != FB_BINARY ||
        _PyIR_FBINIT_ARG(_PyCode_FBINIT(co)[head_fb]) != NB_ADD)
    {
        return 0;
    }
    *p = (_PyJitPrefixPlan){
        .version = _PY_JIT_PREFIX_PLAN_VERSION, .first_word = (uint32_t)start,
        .nslots = (uint16_t)nslots,
        .nlocalsplus = (uint16_t)co->co_nlocalsplus, .nvalues = 2,
    };
    PrefixBuilder b = {.plan = p};
    int end = start;
    for (; end < Py_SIZE(co) && end - start < _PY_JIT_PREFIX_MAX_WORDS; end++) {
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
                if (!_PyLong_CheckExactAndCompact(constant)) {
                    return 0;
                }
                value = append_op(&b, kind, 0, 0,
                                 (int32_t)_PyLong_CompactValue((PyLongObject *)constant));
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
    /* No entry may land in a skipped interior, including a distant branch.
       The boundary instruction itself remains ordinary and observable. */
    for (int i = 0; i < Py_SIZE(co); i++) {
        int target = _PyCode_InstrTarget(co, i);
        if (target > start && target < end) {
            return 0;
        }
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
            .value = (uint8_t)value,
        };
    }
    return p->noutputs != 0;
}

static int
find_block(PyCodeObject *co, _PyJitPrefixPlan *candidate)
{
    for (int start = 1; start < Py_SIZE(co); start++) {
        if (_PyCode_InstrHandler(co, start) == BINARY_OP_ADD &&
            decode_block(co, start, candidate))
        {
            return 1;
        }
    }
    return 0;
}

/* Structural discovery is pure: introspection never installs a site or
 * advances its eligibility counter. Pick the same lowest site on every call. */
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
    if (exec == NULL || exec == &_PyIR_InitCleanupExec || co->_co_exec != exec ||
        !_PyInterpreterState_GET()->opt_config.tagged_values_enabled)
    {
        return 0;
    }
    int state = prefix_state(exec);
    if (state != _PY_JIT_PREFIX_UNSEEN && state != _PY_JIT_PREFIX_ELIGIBLE &&
        state != _PY_JIT_PREFIX_ACTIVE)
    {
        return 0;
    }
    if (exec->prefix_plan != NULL) {
        *view = exec->prefix_plan;
        return 1;
    }
    if (find_block(co, candidate)) {
        *view = candidate;
        return 1;
    }
    return 0;
#endif
}

/* Called only by the existing cold binary specializer, after all temporary
 * boxes have been released. No unrelated frame or specialized ADD pays it. */
void
_PyJitPrefix_Consider(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       _PyIRWord *instr)
{
    PyCodeObject *co = _PyFrame_GetCode(frame);
    _PyCodeExec *exec = co->_co_exec;
    if (exec == NULL || frame->ir_words != exec->words ||
        tstate->current_frame != frame)
    {
        return;
    }
    _PyJitPrefixPlan candidate;
    const _PyJitPrefixPlan *view;
    if (!_PyJitPrefix_Probe(co, exec, &candidate, &view)) {
#if defined(__linux__) && defined(__x86_64__) && \
    defined(Py_STACKREF_INLINE_VALUES) && !defined(Py_GIL_DISABLED) && \
    !defined(Py_STATS)
        /* A policy/observer refusal is not a structural negative. Only this
           cold owner path may cache a failed immutable-code search. */
        if (prefix_state(exec) == _PY_JIT_PREFIX_UNSEEN &&
            !find_block(co, &candidate))
        {
            set_prefix_state(exec, _PY_JIT_PREFIX_REJECTED);
        }
#endif
        return;
    }
    if (instr != exec->words + view->first_word) {
        return;
    }
    _PyIRWord pristine = _PyCode_WORDS(co)[view->first_word];
    int fbindex = _PyCode_InstrFbIndex(co, (int)view->first_word);
    _PyFbHeader *feedback = _PyIR_FbEntry(exec->entries, (uint32_t)fbindex);
    if (frame->instr_ptr != instr ||
        _PyIR_BaseOpcode(IR_HANDLER(*instr)) != BINARY_OP ||
        (*instr >> 16) != (pristine >> 16) ||
        feedback->kind != FB_BINARY || feedback->arg != NB_ADD)
    {
        return;
    }
    if (exec->prefix_plan == NULL) {
        PrefixOwner *owner = malloc(sizeof(*owner));
        if (owner == NULL) {
            set_prefix_state(exec, _PY_JIT_PREFIX_RESOURCE_DISABLED);
            return;
        }
        *owner = (PrefixOwner){.plan = *view};
        exec->prefix_plan = &owner->plan;
        set_prefix_state(exec, _PY_JIT_PREFIX_ELIGIBLE);
    }
    if (prefix_state(exec) == _PY_JIT_PREFIX_ELIGIBLE ||
        prefix_state(exec) == _PY_JIT_PREFIX_ACTIVE)
    {
        _PyIR_SetHandler(instr, BINARY_OP_NATIVE);
    }
}

int
_PyJitPrefix_NoteEligible(PyCodeObject *co, _PyCodeExec *exec,
                          const _PyJitPrefixPlan *view, const _PyJitPrefixPlan **active)
{
    *active = NULL;
    if (exec == NULL || co->_co_exec != exec || view != exec->prefix_plan) {
        return 0;
    }
    if (prefix_state(exec) == _PY_JIT_PREFIX_ACTIVE) {
        *active = exec->prefix_plan;
        return 1;
    }
    if (prefix_state(exec) != _PY_JIT_PREFIX_ELIGIBLE) {
        return 0;
    }
    if (exec->prefix_eligible < _PY_JIT_PREFIX_THRESHOLD) {
        exec->prefix_eligible++;
    }
    if (exec->prefix_eligible < _PY_JIT_PREFIX_THRESHOLD) {
        return 0;
    }
    /* Cold scalar-only ownership bypasses replaceable Python allocator hooks.
     * CompilePlan preserves Python errors and publishes only an RX leaf. */
    set_prefix_state(exec, _PY_JIT_PREFIX_BUILDING);
    int fault = exec->prefix_fail_alloc;
    exec->prefix_fail_alloc = 0;
    _PyJitPrefixPlan *owned = _PyJitPrefix_CompilePlan(view, fault);
    if (owned == NULL) {
        if (prefix_state(exec) == _PY_JIT_PREFIX_BUILDING) {
            _PyIR_SetHandler(exec->words + view->first_word, BINARY_OP_ADD);
            _PyJitPrefix_FreePlan(exec->prefix_plan);
            exec->prefix_plan = NULL;
            set_prefix_state(exec, _PY_JIT_PREFIX_RESOURCE_DISABLED);
        }
        return 0;
    }
    if (co->_co_exec != exec || prefix_state(exec) != _PY_JIT_PREFIX_BUILDING) {
        _PyJitPrefix_FreePlan(owned);
        return 0;
    }
    _PyJitPrefix_FreePlan(exec->prefix_plan);
    exec->prefix_plan = owned;
    set_prefix_state(exec, _PY_JIT_PREFIX_ACTIVE);
    *active = owned;
    return 1;
}

int
_PyJitPrefix_Run(const _PyJitPrefixPlan *p, const int32_t inputs[2],
                 int32_t scratch[_PY_JIT_PREFIX_SCRATCH_VALUES], _PyJitPrefixResult *out)
{
    if (p == NULL) { return 0; }
    const PrefixOwner *owner = (const PrefixOwner *)p;
    if (owner->entry == NULL || !owner->entry(inputs, scratch)) { return 0; }
    _PyJitPrefixResult result = {0};
    for (int i = 0; i < p->noutputs; i++) {
        const _PyJitPrefixOutput *output = &p->outputs[i];
        if (output->kind == _PY_JIT_PREFIX_INT32) {
            result.integers[i] = scratch[_PY_JIT_PREFIX_MAX_VALUES + i];
        }
    }
    *out = result;
    return 1;
}

void
_PyJitPrefix_Disable(_PyCodeExec *exec)
{
    if (exec != NULL && exec != &_PyIR_InitCleanupExec) {
        if (exec->prefix_plan != NULL) {
            _PyIRWord *head = exec->words + exec->prefix_plan->first_word;
            if (IR_HANDLER(*head) == BINARY_OP_NATIVE) {
                _PyIR_SetHandler(head, BINARY_OP_ADD);
            }
        }
        set_prefix_state(exec, _PY_JIT_PREFIX_OBSERVER_DISABLED);
    }
}

void
_PyJitPrefix_Clear(_PyCodeExec *exec)
{
    _PyJitPrefix_Disable(exec);
    _PyJitPrefixPlan *owned = exec->prefix_plan;
    exec->prefix_plan = NULL;
    exec->prefix_state = _PY_JIT_PREFIX_RESOURCE_DISABLED;
    exec->prefix_fail_alloc = 0;
    _PyJitPrefix_FreePlan(owned);
}

size_t
_PyJitPrefix_SizeOf(const _PyCodeExec *exec)
{
    if (exec->prefix_plan == NULL) { return 0; }
    const PrefixOwner *owner = (const PrefixOwner *)exec->prefix_plan;
    return sizeof(*owner) + owner->mapping_size;
}

void
_PyJitPrefix_NoteSuccess(_PyCodeExec *exec)
{
    if (!(exec->prefix_state & _PY_JIT_PREFIX_SUCCESS_SEEN)) {
        exec->prefix_state |= _PY_JIT_PREFIX_SUCCESS_SEEN;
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
    *active = prefix_state(exec) == _PY_JIT_PREFIX_ACTIVE;
    *seen = (exec->prefix_state & _PY_JIT_PREFIX_SUCCESS_SEEN) != 0;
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
_PyJitPrefix_FailNextAllocation(_PyCodeExec *exec, int fault_stage)
{
    if (exec == NULL || exec == &_PyIR_InitCleanupExec
        || (prefix_state(exec) != _PY_JIT_PREFIX_ELIGIBLE &&
            prefix_state(exec) != _PY_JIT_PREFIX_UNSEEN) || exec->prefix_fail_alloc
        || exec->prefix_eligible >= _PY_JIT_PREFIX_THRESHOLD
        || fault_stage < _PY_JIT_PREFIX_FAULT_OWNER
        || fault_stage > _PY_JIT_PREFIX_FAULT_CAPACITY)
    {
        return 0;
    }
    exec->prefix_fail_alloc = (uint8_t)fault_stage;
    return 1;
}
