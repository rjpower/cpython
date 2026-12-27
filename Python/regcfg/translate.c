/*
 * Stack-to-register CFG translation engine: block and stack-depth analysis,
 * abstract value-identity stack, parameter renaming and edge binding, op
 * emitters, TestBranch fusion, and the _PyRegCfg_Translate() driver.
 *
 * Reads raw stack-bytecode _PyRegOp records in _PyRegCfg, dispatches each
 * opcode through _PyRegCfg_Rules (rules.c), and emits virtual-register regions
 * for passes.c. Each stack position maps to a unique virtual identity across
 * block boundaries so edges, recipes, and retirements see each owner once.
 */

#include "Python.h"

#include "pycore_intrinsics.h"        // INTRINSIC_ASYNC_GEN_WRAP
#include "pycore_ir.h"                // _PyIR_CALL_SHAPED()
#include "pycore_ir_outcomes.h"       // _PyIR_WordHomes(), _PyIR_MoveCounts()
#include "pycore_lock.h"              // _PyOnceFlag, _PyOnceFlag_CallOnce()
#include "pycore_opcode_metadata.h"   // _PyOpcode_num_popped()
#include "pycore_opcode_utils.h"      // IS_TERMINATOR_OPCODE()
#include "pycore_regcfg.h"
#include "pycore_rop_externs_frame.h" // _PyROP_INTRINSIC_UNPACK_TAKE
#include "pycore_rop_metadata.h"      // ROP_OP_Move_Copy, ROP_OP_TestBranch_Generic

#include "internal.h"

/* Translation */

/* Compact L1-friendly stack-effect table initialized once from
 * _PyOpcode_num_popped / _PyOpcode_num_pushed to avoid two external
 * switch-table calls per bytecode op in mark_blocks() and _PyRegTr_Stack(). */
enum {
    SE_SLOW = 0,
    SE_FIXED = 1,
    SE_BIT0 = 2,
    SE_OPARG = 3,
    SE_OPARG2 = 4,
};

typedef struct {
    uint8_t pop_form;
    int8_t pop_base;
    uint8_t push_form;
    int8_t push_base;
} tr_stack_effect;

static tr_stack_effect tr_se_table[256];
static _PyOnceFlag tr_se_once = {0};

static void
classify_stack_effect(int (*fn)(int, int), int op,
                      uint8_t *form, int8_t *base)
{
    int v0 = fn(op, 0);
    int v1 = fn(op, 1);
    int v2 = fn(op, 2);
    int v256 = fn(op, 256);
    if (v0 < 0 || v0 > 127) {
        *form = SE_SLOW;
        *base = 0;
        return;
    }
    if (v1 == v0 && v2 == v0 && v256 == v0) {
        *form = SE_FIXED;
        *base = (int8_t)v0;
    }
    else if (v1 == v0 + 1 && v2 == v0 && v256 == v0) {
        *form = SE_BIT0;
        *base = (int8_t)v0;
    }
    else if (v1 == v0 + 1 && v2 == v0 + 2 && v256 == v0 + 256) {
        *form = SE_OPARG;
        *base = (int8_t)v0;
    }
    else if (v1 == v0 + 2 && v2 == v0 + 4 && v256 == v0 + 512) {
        *form = SE_OPARG2;
        *base = (int8_t)v0;
    }
    else {
        *form = SE_SLOW;
        *base = 0;
    }
}

static int
init_tr_se_table(void *Py_UNUSED(arg))
{
    for (int op = 0; op < 256; op++) {
        classify_stack_effect(_PyOpcode_num_popped, op,
                              &tr_se_table[op].pop_form,
                              &tr_se_table[op].pop_base);
        classify_stack_effect(_PyOpcode_num_pushed, op,
                              &tr_se_table[op].push_form,
                              &tr_se_table[op].push_base);
    }
    return 0;
}

static inline int
eval_stack_effect(uint8_t form, int8_t base, int oparg,
                  int (*fallback)(int, int), int opcode)
{
    int res;
    switch (form) {
        case SE_FIXED:
            res = base;
            break;
        case SE_BIT0:
            res = base + (oparg & 1);
            break;
        case SE_OPARG:
            res = base + oparg;
            break;
        case SE_OPARG2:
            res = base + 2 * oparg;
            break;
        default:
            return fallback(opcode, oparg);
    }
    assert(res == fallback(opcode, oparg));
    return res;
}

static inline int
tr_num_popped(int opcode, int oparg)
{
    if ((unsigned)opcode < 256) {
        tr_stack_effect se = tr_se_table[opcode];
        return eval_stack_effect(se.pop_form, se.pop_base, oparg,
                                 _PyOpcode_num_popped, opcode);
    }
    return _PyOpcode_num_popped(opcode, oparg);
}

static inline int
tr_num_pushed(int opcode, int oparg)
{
    if ((unsigned)opcode < 256) {
        tr_stack_effect se = tr_se_table[opcode];
        return eval_stack_effect(se.push_form, se.push_base, oparg,
                                 _PyOpcode_num_pushed, opcode);
    }
    return _PyOpcode_num_pushed(opcode, oparg);
}

static inline void
tr_note_canon(_PyRegTr *t, int k)
{
    if (k + 1 > t->maxpos) {
        t->maxpos = k + 1;
    }
}

/* Fill in the flags of the blocks and their depths at entry. */
static int
mark_blocks(_PyRegCfg *cfg)
{
    (void)_PyOnceFlag_CallOnce(&tr_se_once, init_tr_se_table, NULL);
    int n = cfg->nblocks;
    for (int b = 0; b < n; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        blk->falls_through = 1;
        if (blk->end > blk->start) {
            int last = cfg->ops[blk->end - 1].opcode;
            blk->falls_through = !_PyRegOp_EndsFlow(last);
        }
        if (b == n - 1) {
            blk->falls_through = 0;
        }
        for (int i = blk->start; i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->target >= 0) {
                cfg->blocks[op->target].is_target = 1;
            }
        }
    }
    for (int b = 1; b < n; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        blk->continued = !blk->is_target && !blk->is_handler
                         && cfg->blocks[b - 1].falls_through;
    }

    // Depths, from the entry and from the handlers that reachable ops name
    int depth_buf[128];
    int todo_buf[128];
    int heap_tmp = (n > 128);
    int *depth = heap_tmp ? PyMem_Malloc(Py_MAX(n, 1) * sizeof(int)) : depth_buf;
    int *todo = heap_tmp ? PyMem_Malloc(Py_MAX(n, 1) * sizeof(int)) : todo_buf;
    if (depth == NULL || todo == NULL) {
        if (heap_tmp) {
            PyMem_Free(depth);
            PyMem_Free(todo);
        }
        PyErr_NoMemory();
        return ERROR;
    }
    for (int b = 0; b < n; b++) {
        depth[b] = -1;
    }
    int ntodo = 0;
#define PUSH(B, D) \
    do { \
        int b_ = (B), d_ = (D); \
        if (depth[b_] < 0) { \
            depth[b_] = d_; \
            todo[ntodo++] = b_; \
        } \
        else if (depth[b_] != d_) { \
            PyErr_Format(PyExc_SystemError, \
                         "inconsistent stack depth at block %d", b_); \
            goto error; \
        } \
    } while (0)
    if (n > 0) {
        PUSH(0, 0);
    }
    while (ntodo > 0) {
        int b = todo[--ntodo];
        _PyRegBlock *blk = &cfg->blocks[b];
        int d = depth[b];
        const _PyRegOp *op = &cfg->ops[blk->start];
        const _PyRegOp *op_end = &cfg->ops[blk->end];
        for (; op < op_end; op++) {
            int opcode = op->opcode;
            int oparg = op->oparg;
            int popped = tr_num_popped(opcode, oparg);
            int pushed = tr_num_pushed(opcode, oparg);
            if (popped < 0 || pushed < 0 || d < popped) {
                PyErr_Format(PyExc_SystemError,
                             "stack underflow at line %d",
                             _PyRegCfg_OpCold(cfg, op)->loc.lineno);
                goto error;
            }
            if (op->except >= 0) {
                PUSH(op->except, cfg->blocks[op->except].startdepth);
            }
            d += pushed - popped;
            if (_PyRegCfg_OpJumps(op)) {
                PUSH(op->target, d);
            }
        }
        if (blk->falls_through) {
            PUSH(b + 1, d);
        }
    }
#undef PUSH
    for (int b = 0; b < n; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        blk->word = 0;
        if (depth[b] >= 0) {
            blk->reachable = 1;
            blk->startdepth = depth[b];
        }
        else {
            /* Unreachable blocks (for example an except/except* handler after
             * a non-raising `try: pass`) can never execute.  Skip lowering
             * them so dead bytecode cannot introduce synthetic stack depths
             * into completion validation or slot compaction. */
            blk->reachable = 0;
            blk->startdepth = 0;
            blk->continued = 0;
            blk->falls_through = 0;
        }
    }
    // A continued block is entered with its predecessor's names, so both
    // must be reachable
    for (int b = 1; b < n; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        if (blk->continued && !cfg->blocks[b - 1].reachable) {
            blk->continued = 0;
        }
    }
    if (heap_tmp) {
        PyMem_Free(depth);
        PyMem_Free(todo);
    }
    return SUCCESS;
error:
    if (heap_tmp) {
        PyMem_Free(depth);
        PyMem_Free(todo);
    }
    return ERROR;
}

/* Give each instruction at NEXT_LOCATION the location of the next. */
static void
resolve_next_locations(_PyRegCfg *cfg)
{
    for (int i = cfg->nops - 1; i >= 0; i--) {
        _PyRegOp *op = &cfg->ops[i];
        _PyRegOpCold *cold = &cfg->op_cold[i];
        if (cold->loc.lineno == NEXT_LOCATION.lineno) {
            if (IS_TERMINATOR_OPCODE(op->opcode)) {
                cold->loc = NO_LOCATION;
            }
            else {
                assert(i < cfg->nops - 1);
                cold->loc = cfg->op_cold[i + 1].loc;
            }
        }
    }
}

/* Compact unreachable blocks and their pre-translation ops out of cfg right
 * after depth computation so later translation, passes, compaction, and
 * assembly never see dead blocks.  Preserves relative order of reachable
 * blocks (keeping fallthrough and continued chains adjacent) and remaps
 * target/except block indices on all surviving ops. */
int
_PyRegPass_DropUnreachable(_PyRegCfg *cfg)
{
    int n = cfg->nblocks;
    int new_n = 0;
    for (int b = 0; b < n; b++) {
        if (cfg->blocks[b].reachable) {
            new_n++;
        }
    }
    if (new_n == n) {
        return SUCCESS;
    }
    int map_buf[128];
    int *map = n <= 128 ? map_buf : PyMem_Malloc((size_t)n * sizeof(int));
    if (map == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    int next_b = 0;
    for (int b = 0; b < n; b++) {
        map[b] = cfg->blocks[b].reachable ? next_b++ : -1;
    }
    int new_nops = 0;
    for (int b = 0; b < n; b++) {
        if (!cfg->blocks[b].reachable) {
            continue;
        }
        _PyRegBlock blk = cfg->blocks[b];
        int dst_b = map[b];
        int old_start = blk.start;
        int count = blk.end - old_start;
        if (count > 0 && new_nops != old_start) {
            memmove(&cfg->ops[new_nops], &cfg->ops[old_start],
                    (size_t)count * sizeof(_PyRegOp));
            memmove(&cfg->op_cold[new_nops], &cfg->op_cold[old_start],
                    (size_t)count * sizeof(_PyRegOpCold));
        }
        blk.start = new_nops;
        blk.end = new_nops + count;
        for (int i = blk.start; i < blk.end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->target >= 0) {
                assert(op->target < n && map[op->target] >= 0);
                op->target = map[op->target];
            }
            if (op->except >= 0) {
                assert(op->except < n && map[op->except] >= 0);
                op->except = map[op->except];
            }
        }
        assert(!blk.falls_through || (b + 1 < n && map[b + 1] == dst_b + 1));
        assert(!blk.continued || (b > 0 && map[b - 1] == dst_b - 1));
        cfg->blocks[dst_b] = blk;
        new_nops += count;
    }
    cfg->nblocks = new_n;
    cfg->nops = new_nops;
    if (map != map_buf) {
        PyMem_Free(map);
    }
    return SUCCESS;
}

/* The translator.
 *
 * Stack ops are transport: their meaning lives in the rules below, which
 * turn each one into register ops at first call.  The translator keeps,
 * only while it runs, the stack of value identities: the virtual register
 * at each stack position.  A rule pops and pushes identities and emits the
 * register ops that name them.  rules[] is indexed by opcode; an opcode
 * without a rule is one the translator never receives, which is an error.
 * A rule emits its register ops with _PyRegTr_Stack() and then names the
 * arm.
 *
 * At a block that is not continued, position k holds the block parameter
 * CANON(k), whose home is slot nlocalsplus + k (a bridge constraint until
 * every consumer reads named operands): every edge into the block, and
 * every op whose handler finds position k, gives CANON(k) the identity at
 * position k.  It does so by renaming the identity, where the parameter is
 * free from the identity's definition on; after SWAP has permuted
 * identities it may not be.  A normal edge then runs a parallel move (an
 * op with _PyReg_MOVES) and an exceptional edge carries an ingress recipe:
 * the identities at the handler's positions, which the unwinder moves to
 * the parameters' homes.  There is one translation; allocation places the
 * homes and stages the values that an op needs elsewhere. */

#define TR_STACK_CAP 64
#define TR_FRESH_CAP 128
#define TR_POS_CAP 64

typedef struct {
    int stack[TR_STACK_CAP];
    int def[TR_FRESH_CAP];
    int natural[TR_FRESH_CAP];
    char maybe[TR_FRESH_CAP];
    int rec[TR_STACK_CAP];
    int mv[TR_STACK_CAP];
    char held[TR_POS_CAP];
    int free_since[TR_POS_CAP];
    char maybe_pos[TR_POS_CAP];
} RegTrStackBuf;

static int
tr_grow_slow(void **array, int *alloc, int needed, size_t item,
             const void *sbuf)
{
    int n = Py_MAX(32, *alloc);
    while (n < needed) {
        if (n > INT_MAX / 2) {
            PyErr_NoMemory();
            return ERROR;
        }
        n *= 2;
    }
    if (*array == sbuf) {
        void *p = PyMem_Malloc((size_t)n * item);
        if (p == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        if (*alloc > 0) {
            memcpy(p, sbuf, (size_t)(*alloc) * item);
        }
        *array = p;
        *alloc = n;
        return SUCCESS;
    }
    void *p = PyMem_Realloc(*array, (size_t)n * item);
    if (p == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    *array = p;
    *alloc = n;
    return SUCCESS;
}

static inline int
tr_grow(void **array, int *alloc, int needed, size_t item, const void *sbuf)
{
    if (needed <= *alloc) {
        return SUCCESS;
    }
    return tr_grow_slow(array, alloc, needed, item, sbuf);
}

static int
tr_ensure_pos_slow(_PyRegTr *t)
{
    assert(t->apos < IR_MAX_SLOTS);
    char *held = PyMem_Calloc(IR_MAX_SLOTS, 1);
    int *free_since = PyMem_Malloc(IR_MAX_SLOTS * sizeof(int));
    char *maybe_pos = PyMem_Calloc(IR_MAX_SLOTS, 1);
    if (held == NULL || free_since == NULL || maybe_pos == NULL) {
        PyMem_Free(held);
        PyMem_Free(free_since);
        PyMem_Free(maybe_pos);
        PyErr_NoMemory();
        return ERROR;
    }
    memset(free_since, -1, IR_MAX_SLOTS * sizeof(int));
    memcpy(held, t->held, (size_t)t->apos);
    memcpy(free_since, t->free_since, (size_t)t->apos * sizeof(int));
    memcpy(maybe_pos, t->maybe_pos, (size_t)t->apos);
    t->held = held;
    t->free_since = free_since;
    t->maybe_pos = maybe_pos;
    t->apos = IR_MAX_SLOTS;
    return SUCCESS;
}

static inline int
tr_ensure_pos(_PyRegTr *t, int needed)
{
    if (needed <= t->apos) {
        return SUCCESS;
    }
    return tr_ensure_pos_slow(t);
}

int
_PyRegTr_Fresh(_PyRegTr *t, int *v)
{
    _PyRegCfg *cfg = t->cfg;
    const RegTrStackBuf *sbuf = (const RegTrStackBuf *)t->sbuf;
    int k = cfg->nvregs - _PyReg_FRESH0(cfg);
    RETURN_IF_ERROR(tr_grow((void **)&t->def, &t->adef, k + 1, sizeof(int),
                            sbuf->def));
    RETURN_IF_ERROR(tr_grow((void **)&t->natural, &t->anatural, k + 1,
                            sizeof(int), sbuf->natural));
    RETURN_IF_ERROR(tr_grow((void **)&t->maybe, &t->amaybe, k + 1, 1,
                            sbuf->maybe));
    t->def[k] = t->nops;
    t->natural[k] = -1;
    t->maybe[k] = 0;
    *v = cfg->nvregs++;
    return SUCCESS;
}

int
_PyRegTr_Pop(_PyRegTr *t, int n, int *ids)
{
    if (n > t->sp) {
        PyErr_SetString(PyExc_SystemError, "translator stack underflow");
        return ERROR;
    }
    t->sp -= n;
    for (int k = 0; ids != NULL && k < n; k++) {
        ids[k] = t->stack[t->sp + k];
    }
    return SUCCESS;
}

int
_PyRegTr_Push(_PyRegTr *t, int id)
{
    const RegTrStackBuf *sbuf = (const RegTrStackBuf *)t->sbuf;
    RETURN_IF_ERROR(tr_grow((void **)&t->stack, &t->astack, t->sp + 2,
                            sizeof(int), sbuf->stack));
    if (id < 0) {
        t->stack[t->sp++] = id;
        return SUCCESS;
    }
    if (t->sp + 1 > t->apos && t->sp < IR_MAX_SLOTS) {
        RETURN_IF_ERROR(tr_ensure_pos(t, t->sp + 1));
    }
    _PyRegCfg *cfg = t->cfg;
    if (id >= _PyReg_FRESH0(cfg)) {
        int *natural = &t->natural[id - _PyReg_FRESH0(cfg)];
        if (*natural < 0) {
            *natural = t->sp;
        }
    }
    t->stack[t->sp++] = id;
    t->touched = Py_MAX(t->touched, t->sp);
    return SUCCESS;
}

/* The stack position where identity v was defined: where the allocator
 * puts it, unless a parameter's home or a bump moves it */
static int
natural_pos(const _PyRegTr *t, int v)
{
    const _PyRegCfg *cfg = t->cfg;
    if (v < cfg->nlocalsplus) {
        return -1;
    }
    if (v < _PyReg_FRESH0(cfg)) {
        return v - cfg->nlocalsplus;
    }
    return t->natural[v - _PyReg_FRESH0(cfg)];
}

/* Whether the op that defines v can put it in the home of the parameter of
 * position k: at its own position always; elsewhere only an op whose one
 * new output the allocator places freely (a register-style op, a call, or
 * a window without inputs, whose base follows its output). */
static int
placeable(const _PyRegTr *t, int v, int k)
{
    const _PyRegCfg *cfg = t->cfg;
    int f = v - _PyReg_FRESH0(cfg);
    if (t->natural[f] == k) {
        return 1;
    }
    const _PyRegOp *op = &t->ops[t->def[f]];
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
    if (fmt->flags & _PyStack_WINDOW) {
        return op->nread == 0 && op->nout == 1;
    }
    return op->nout - _PyRegOp_Through(op, fmt) == 1;
}

/* Whether op i reads the parameter of position k at that position, so
 * that its output there may take the parameter's home: a handler may write
 * an output over the input at its own stack position only. */
static int
own_input(const _PyRegTr *t, int i, int k)
{
    const _PyRegCfg *cfg = t->cfg;
    const _PyRegOp *op = &t->ops[i];
    const int *in = _PyReg_IN(cfg, op);
    for (int q = 0; q < op->nread; q++) {
        if (in[q] == _PyReg_CANON(cfg, k)) {
            return op->depth - op->nread + q == k;
        }
    }
    return 0;
}

/* Track which parameters op holds and takes. */
void
_PyRegTr_NoteOp(_PyRegTr *t, const _PyRegOp *op)
{
    _PyRegCfg *cfg = t->cfg;
    const int *in = _PyReg_IN(cfg, op);
    const int *out = _PyReg_OUT(cfg, op);
    int index = (int)(op - t->ops);
    for (int k = op->nread - op->npop; k < op->nread + op->nimplicit; k++) {
        int v = in[k];
        if (!_PyReg_IS_CANON(cfg, v)) {
            continue;
        }
        int passed = 0;
        for (int j = 0; j < op->nout; j++) {
            passed |= out[j] == v;
        }
        if (!passed) {
            assert(v - cfg->nlocalsplus < t->apos);
            t->held[v - cfg->nlocalsplus] = 0;
            t->free_since[v - cfg->nlocalsplus] = index;
        }
    }
    for (int j = 0; j < op->nout; j++) {
        if (_PyReg_IS_CANON(cfg, out[j])) {
            assert(out[j] - cfg->nlocalsplus < t->apos);
            t->held[out[j] - cfg->nlocalsplus] = 1;
        }
    }
}

/* Whether the identity at stack position k is its block parameter, or can
 * be renamed to it: a fresh identity whose definition can put it in the
 * parameter's home, which no other value holds from there on.  Under last
 * in, first out that always holds. */
static int
rename_param_to(_PyRegTr *t, int *slot_ptr, int k, int conservative_reuse)
{
    _PyRegCfg *cfg = t->cfg;
    int v = *slot_ptr;
    int canon = _PyReg_CANON(cfg, k);
    if (v == canon) {
        return 1;
    }
    if (v < _PyReg_FRESH0(cfg) || k >= IR_MAX_SLOTS) {
        return 0;
    }
    int from_op = t->def[v - _PyReg_FRESH0(cfg)];
    if (t->held[k] || t->free_since[k] > from_op ||
        from_op < t->region_op || !placeable(t, v, k) ||
        (t->free_since[k] == from_op &&
         (conservative_reuse || !own_input(t, from_op, k))))
    {
        return 0;
    }
    _PyRegCfg_RenameOps(cfg, t->ops, Py_MAX(from_op, t->region_op), t->nops,
               v, canon);
    tr_note_canon(t, k);
    *slot_ptr = canon;
    t->held[k] = 1;
    return 1;
}

static int
rename_param(_PyRegTr *t, int k)
{
    return rename_param_to(t, &t->stack[k], k, 0);
}

static int
stack_error(int v, int k)
{
    PyErr_Format(PyExc_SystemError, "register %d at stack position %d", v, k);
    return ERROR;
}

static int
lazy_eager_is_set(const _PyRegTr *t, int b, int k)
{
    if (t->block_eager == NULL || k < 0) {
        return 0;
    }
    const _PyRegLazyEager *e = &t->block_eager[b];
    int w = k >> 6;
    return w < e->nwords && ((e->bits[w] >> (k & 63)) & 1ULL) != 0;
}

static int
lazy_eager_mark(_PyRegTr *t, int b, int k)
{
    if (k < 0) {
        return SUCCESS;
    }
    if (t->block_eager == NULL) {
        t->block_eager = PyMem_Calloc((size_t)t->cfg->nblocks,
                                      sizeof(_PyRegLazyEager));
        if (t->block_eager == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
    }
    _PyRegLazyEager *e = &t->block_eager[b];
    int w = k >> 6;
    if (w >= e->nwords) {
        int nw = Py_MAX(w + 1, e->nwords ? e->nwords * 2 : 4);
        uint64_t *nb = PyMem_Realloc(e->bits, (size_t)nw * sizeof(uint64_t));
        if (nb == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        memset(nb + e->nwords, 0, (size_t)(nw - e->nwords) * sizeof(uint64_t));
        e->bits = nb;
        e->nwords = nw;
    }
    uint64_t mask = 1ULL << (k & 63);
    if ((e->bits[w] & mask) == 0) {
        e->bits[w] |= mask;
        t->lazy_new_marks++;
    }
    t->lazy_retry = 1;
    return SUCCESS;
}

static int
lazy_eager_mark_all_lazy(_PyRegTr *t, int b)
{
    const _PyRegLazyEntry *entry = &t->block_lazy[b];
    for (int k = 0; k < entry->sp; k++) {
        if (entry->stack[k] < 0) {
            RETURN_IF_ERROR(lazy_eager_mark(t, b, k));
        }
    }
    return SUCCESS;
}

static int
lazy_materialize_for_target(_PyRegTr *t, const _PyRegOp *src, int b, int n)
{
    if (t->nlazy_live == 0) {
        return SUCCESS;
    }
    int all_eager = (t->block_seen_nonlazy != NULL && t->block_seen_nonlazy[b]);
    int has_mask = (t->block_eager != NULL && t->block_eager[b].bits != NULL);
    if (!all_eager && !has_mask) {
        return SUCCESS;
    }
    for (int k = 0; k < n && t->nlazy_live > 0; k++) {
        if (t->stack[k] < 0 && (all_eager || lazy_eager_is_set(t, b, k))) {
            RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, src, k));
        }
    }
    return SUCCESS;
}

/* Record a non-lazy edge entering block b.  Returns 1 if b already has a
 * conflicting lazy entry (scheduling a retry), 0 on normal agreement, -1 on OOM. */
static int
lazy_note_nonlazy_edge(_PyRegTr *t, int b)
{
    _PyRegCfg *cfg = t->cfg;
    if (b < 0 || b >= cfg->nblocks || cfg->blocks[b].continued) {
        return 0;
    }
    if (t->block_lazy != NULL && t->block_lazy[b].stack != NULL) {
        RETURN_IF_ERROR(lazy_eager_mark_all_lazy(t, b));
        return 1;
    }
    if (t->block_seen_nonlazy != NULL) {
        t->block_seen_nonlazy[b] = 1;
    }
    return 0;
}

static void
lazy_free_pass_entries(_PyRegTr *t)
{
    if (t->block_lazy != NULL) {
        int n = t->cfg->nblocks;
        for (int b = 0; b < n; b++) {
            PyMem_Free(t->block_lazy[b].stack);
            PyMem_Free(t->block_lazy[b].cids);
            PyMem_Free(t->block_lazy[b].cslots);
        }
        PyMem_Free(t->block_lazy);
        t->block_lazy = NULL;
    }
}

static void
lazy_free_eager(_PyRegTr *t)
{
    if (t->block_eager != NULL) {
        int n = t->cfg->nblocks;
        for (int b = 0; b < n; b++) {
            PyMem_Free(t->block_eager[b].bits);
        }
        PyMem_Free(t->block_eager);
        t->block_eager = NULL;
    }
}

/* Record or verify a compact lazy entry layout for exception handler h when
 * live lazy wide-unpack sentinels lie below _PyRegCfg_HandlerBase(cfg, h).
 * Unlike bind_edge_lazy(), this does not emit moves: exceptional edges carry
 * recipes built by handler_recipe() from the recorded compact layout. */
static int
record_handler_lazy(_PyRegTr *t, const _PyRegOp *src, int h, int hbase)
{
    _PyRegCfg *cfg = t->cfg;
    if (t->block_lazy == NULL) {
        t->block_lazy = PyMem_Calloc((size_t)cfg->nblocks,
                                     sizeof(_PyRegLazyEntry));
        if (t->block_lazy == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
    }
    _PyRegLazyEntry *entry = &t->block_lazy[h];
    if (entry->stack != NULL) {
        if (entry->sp != hbase) {
            return stack_error(hbase, entry->sp);
        }
        for (int k = 0; k < hbase; k++) {
            if (entry->stack[k] >= 0 && t->stack[k] < 0) {
                RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, src, k));
            }
        }
        for (int k = 0; k < hbase; k++) {
            int ev = entry->stack[k];
            int tv = t->stack[k];
            if (ev < 0) {
                if (tv != ev) {
                    RETURN_IF_ERROR(lazy_eager_mark(t, h, k));
                }
            }
            else {
                int cslot = ev - cfg->nlocalsplus;
                if (cslot < t->apos && _PyRegTr_MaybeAbsent(t, tv)) {
                    t->maybe_pos[cslot] = 1;
                }
            }
        }
        return SUCCESS;
    }

    int extra = 1 + cfg->blocks[h].preserve_lasti;
    int ccap = Py_MAX(t->nlazy_containers_live, 1);
    int *stack_copy = PyMem_Malloc((size_t)Py_MAX(hbase, 1) * sizeof(int));
    int *seen_cids = PyMem_Malloc((size_t)ccap * sizeof(int));
    int *seen_cslots = PyMem_Malloc((size_t)ccap * sizeof(int));
    if (stack_copy == NULL || seen_cids == NULL || seen_cslots == NULL) {
        PyMem_Free(stack_copy);
        PyMem_Free(seen_cids);
        PyMem_Free(seen_cslots);
        PyErr_NoMemory();
        return ERROR;
    }

    int err = SUCCESS;
    int ncompact = 0;
    int ncont = 0;
    for (int k = 0; k < hbase; k++) {
        int v = t->stack[k];
        if (v >= 0) {
            if (ncompact + extra >= IR_MAX_SLOTS) {
                err = stack_error(v, ncompact);
                break;
            }
            stack_copy[k] = _PyReg_CANON(cfg, ncompact);
            ncompact++;
        }
        else {
            stack_copy[k] = v;
            int idx = -(v + 1);
            assert(idx >= 0 && idx < t->nlazy_items);
            int cid = t->lazy_items[idx].cid;
            int found = 0;
            for (int m = 0; m < ncont; m++) {
                if (seen_cids[m] == cid) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                if (ncompact + extra >= IR_MAX_SLOTS) {
                    err = stack_error(t->lazy_containers[cid].container,
                                      ncompact);
                    break;
                }
                seen_cids[ncont] = cid;
                seen_cslots[ncont] = ncompact;
                ncompact++;
                ncont++;
            }
        }
    }
    if (err == SUCCESS && ncompact + extra > t->apos) {
        err = tr_ensure_pos(t, ncompact + extra);
    }
    if (err == SUCCESS) {
        for (int k = 0; k < hbase; k++) {
            if (stack_copy[k] >= 0 && _PyRegTr_MaybeAbsent(t, t->stack[k])) {
                t->maybe_pos[stack_copy[k] - cfg->nlocalsplus] = 1;
            }
        }
        entry->stack = stack_copy;
        entry->cids = seen_cids;
        entry->cslots = seen_cslots;
        entry->sp = hbase;
        entry->ncompact = ncompact;
        entry->ncontainers = ncont;
        return SUCCESS;
    }
    PyMem_Free(stack_copy);
    PyMem_Free(seen_cids);
    PyMem_Free(seen_cslots);
    return err;
}

/* The recipe of an exceptional edge to handler block h: each position below
 * its base whose identity is not its parameter */
static int
handler_recipe(_PyRegTr *t, int h)
{
    _PyRegCfg *cfg = t->cfg;
    const RegTrStackBuf *sbuf = (const RegTrStackBuf *)t->sbuf;
    if (t->block_lazy != NULL && t->block_lazy[h].stack != NULL) {
        const _PyRegLazyEntry *entry = &t->block_lazy[h];
        int n = Py_MIN(entry->sp, t->sp);
        t->nrec = 0;
        RETURN_IF_ERROR(tr_grow((void **)&t->rec, &t->arec,
                                Py_MAX(2 * entry->ncompact, 1),
                                sizeof(int), sbuf->rec));
        for (int m = 0; m < entry->ncontainers; m++) {
            int v = t->lazy_containers[entry->cids[m]].container;
            int cslot = entry->cslots[m];
            if (v == _PyReg_CANON(cfg, cslot)) {
                continue;
            }
            if (v < cfg->nlocalsplus || cslot >= IR_MAX_SLOTS) {
                if (t->lazy_retry) {
                    continue;
                }
                return stack_error(v, cslot);
            }
            t->rec[2 * t->nrec] = v;
            t->rec[2 * t->nrec + 1] = cslot;
            tr_note_canon(t, cslot);
            t->nrec++;
        }
        for (int k = 0; k < n; k++) {
            int ev = entry->stack[k];
            if (ev < 0) {
                continue;
            }
            int cslot = ev - cfg->nlocalsplus;
            int v = t->stack[k];
            if (v == ev) {
                continue;
            }
            if (v < cfg->nlocalsplus || cslot >= IR_MAX_SLOTS) {
                if (t->lazy_retry) {
                    continue;
                }
                return stack_error(v, cslot);
            }
            t->rec[2 * t->nrec] = v;
            t->rec[2 * t->nrec + 1] = cslot;
            tr_note_canon(t, cslot);
            t->nrec++;
        }
        return SUCCESS;
    }
    int base = _PyRegCfg_HandlerBase(cfg, h);
    int n = Py_MIN(base, t->sp);
    t->nrec = 0;
    RETURN_IF_ERROR(tr_grow((void **)&t->rec, &t->arec, Py_MAX(2 * n, 1),
                            sizeof(int), sbuf->rec));
    for (int k = 0; k < n; k++) {
        int v = t->stack[k];
        if (v == _PyReg_CANON(cfg, k)) {
            continue;
        }
        if (v < cfg->nlocalsplus || k >= IR_MAX_SLOTS) {
            return stack_error(v, k);
        }
        t->rec[2 * t->nrec] = v;
        t->rec[2 * t->nrec + 1] = k;
        tr_note_canon(t, k);
        t->nrec++;
    }
    return SUCCESS;
}

static int new_op(_PyRegTr *t, const _PyRegOp *src, int nuses, int ndefs,
                  _PyRegOp **result);

/* Preserve untouched lazy wide-unpack sentinels across an edge into target_b
 * by assigning compact canonical slots (< IR_MAX_SLOTS) to the non-lazy stack
 * entries and distinct live lazy containers, then recording target_b's entry
 * layout so target_b restores the same lazy sentinels without materializing
 * thousands of untouched elements. */
typedef struct {
    int **ptrs;
    int *cslots;
    int **mv_ptrs;
    int ncompact;
    int cap;
} LazyEdgePlan;

static int
lazy_edge_plan_push(LazyEdgePlan *p, int *ptr, int cslot)
{
    if (p->ncompact >= p->cap) {
        int ncap = p->cap * 2;
        int **np = PyMem_Realloc(p->ptrs, (size_t)ncap * sizeof(int *));
        int *nc = PyMem_Realloc(p->cslots, (size_t)ncap * sizeof(int));
        int **nm = PyMem_Realloc(p->mv_ptrs, (size_t)ncap * sizeof(int *));
        if (np != NULL) {
            p->ptrs = np;
        }
        if (nc != NULL) {
            p->cslots = nc;
        }
        if (nm != NULL) {
            p->mv_ptrs = nm;
        }
        if (np == NULL || nc == NULL || nm == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        p->cap = ncap;
    }
    p->ptrs[p->ncompact] = ptr;
    p->cslots[p->ncompact] = cslot;
    p->ncompact++;
    return SUCCESS;
}

static int
bind_edge_lazy_emit_moves(_PyRegTr *t, const _PyRegOp *src,
                          const LazyEdgePlan *p)
{
    _PyRegCfg *cfg = t->cfg;
    const RegTrStackBuf *sbuf = (const RegTrStackBuf *)t->sbuf;
    if (p->ncompact > t->apos) {
        RETURN_IF_ERROR(tr_ensure_pos(t, p->ncompact));
    }
    RETURN_IF_ERROR(tr_grow((void **)&t->mv, &t->amv,
                            Py_MAX(2 * p->ncompact, 1), sizeof(int), sbuf->mv));
    t->nmv = 0;
    for (int i = 0; i < p->ncompact; i++) {
        int cs = p->cslots[i];
        if (_PyRegTr_MaybeAbsent(t, *p->ptrs[i])) {
            t->maybe_pos[cs] = 1;
        }
        if (!rename_param_to(t, p->ptrs[i], cs, 1)) {
            t->mv[2 * t->nmv] = *p->ptrs[i];
            t->mv[2 * t->nmv + 1] = cs;
            p->mv_ptrs[t->nmv] = p->ptrs[i];
            t->nmv++;
        }
    }
    int nmv = t->nmv;
    if (nmv == 0) {
        return SUCCESS;
    }
    t->nrec = 0;
    if (src->except >= 0) {
        RETURN_IF_ERROR(handler_recipe(t, src->except));
    }
    int nrec = t->nrec;
    for (int q = 0; q < nmv; q++) {
        int pos = t->mv[2 * q + 1];
        tr_note_canon(t, pos);
        *p->mv_ptrs[q] = _PyReg_CANON(cfg, pos);
    }
    _PyRegOp *op;
    RETURN_IF_ERROR(new_op(t, src, nmv + nrec, nmv, &op));
    _PyRegOpCold *cold = _PyRegTr_OpCold(t, op);
    if (nrec) {
        RETURN_IF_ERROR(_PyRegCfg_AddOperandsFast(cfg, nrec, &cold->recipe));
    }
    op->opcode = SWAP;
    op->oparg = 0;
    op->flags = _PyReg_MOVES;
    op->target = -1;
    op->dst = -1;
    cold->reader = -1;
    cold->completion = 0;
    cold->kwnames = 0;
    op->nread = op->npop = 0;
    op->nimplicit = (int16_t)nmv;
    int *in = _PyReg_IN(cfg, op);
    int *out = _PyReg_OUT(cfg, op);
    for (int q = 0; q < nmv; q++) {
        in[q] = t->mv[2 * q];
        out[q] = _PyReg_CANON(cfg, t->mv[2 * q + 1]);
    }
    _PyRegTr_NoteOp(t, op);
    for (int q = 0; q < nrec; q++) {
        in[nmv + q] = t->rec[2 * q];
        cfg->operands[cold->recipe + q] = t->rec[2 * q + 1];
    }
    op->nimplicit = (int16_t)(nmv + nrec);
    op->nrecipe = (int16_t)nrec;
    return SUCCESS;
}

static int
bind_edge_lazy(_PyRegTr *t, int n, const _PyRegOp *src, int target_b)
{
    _PyRegCfg *cfg = t->cfg;
    if (t->block_lazy == NULL) {
        t->block_lazy = PyMem_Calloc((size_t)cfg->nblocks,
                                     sizeof(_PyRegLazyEntry));
        if (t->block_lazy == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
    }
    _PyRegLazyEntry *entry = &t->block_lazy[target_b];
    int first_visit = (entry->stack == NULL);

    int cap = Py_MAX(t->nlazy_containers_live + (n - t->nlazy_live) + 8, 16);
    LazyEdgePlan plan = {
        .ptrs = PyMem_Malloc((size_t)cap * sizeof(int *)),
        .cslots = PyMem_Malloc((size_t)cap * sizeof(int)),
        .mv_ptrs = PyMem_Malloc((size_t)cap * sizeof(int *)),
        .ncompact = 0,
        .cap = cap,
    };
    int *seen_cids = NULL;
    int *seen_cslots = NULL;
    if (first_visit) {
        int ccap = Py_MAX(t->nlazy_containers_live, 1);
        seen_cids = PyMem_Malloc((size_t)ccap * sizeof(int));
        seen_cslots = PyMem_Malloc((size_t)ccap * sizeof(int));
    }
    if (plan.ptrs == NULL || plan.cslots == NULL || plan.mv_ptrs == NULL ||
        (first_visit && (seen_cids == NULL || seen_cslots == NULL)))
    {
        PyMem_Free(plan.ptrs);
        PyMem_Free(plan.cslots);
        PyMem_Free(plan.mv_ptrs);
        PyMem_Free(seen_cids);
        PyMem_Free(seen_cslots);
        PyErr_NoMemory();
        return ERROR;
    }

    int err = SUCCESS;
    int ncont = 0;
    int conflict = 0;

    if (first_visit) {
        for (int k = 0; k < n && err == SUCCESS; k++) {
            int v = t->stack[k];
            if (v >= 0) {
                if (plan.ncompact >= IR_MAX_SLOTS) {
                    err = stack_error(v, plan.ncompact);
                    break;
                }
                err = lazy_edge_plan_push(&plan, &t->stack[k], plan.ncompact);
                continue;
            }
            int idx = -(v + 1);
            assert(idx >= 0 && idx < t->nlazy_items);
            int cid = t->lazy_items[idx].cid;
            int found = 0;
            for (int m = 0; m < ncont; m++) {
                if (seen_cids[m] == cid) {
                    found = 1;
                    break;
                }
            }
            if (found) {
                continue;
            }
            if (plan.ncompact >= IR_MAX_SLOTS) {
                err = stack_error(t->lazy_containers[cid].container,
                                  plan.ncompact);
                break;
            }
            seen_cids[ncont] = cid;
            seen_cslots[ncont] = plan.ncompact;
            ncont++;
            err = lazy_edge_plan_push(&plan,
                                      &t->lazy_containers[cid].container,
                                      plan.ncompact);
        }
    }
    else if (entry->sp != n) {
        err = stack_error(n, entry->sp);
    }
    else {
        for (int k = 0; k < n && err == SUCCESS; k++) {
            if (entry->stack[k] >= 0 && t->stack[k] < 0) {
                err = _PyRegTr_MaterializePos(t, src, k);
            }
        }
        for (int k = 0; k < n && err == SUCCESS; k++) {
            int ev = entry->stack[k];
            int tv = t->stack[k];
            if (ev < 0) {
                if (tv != ev) {
                    err = lazy_eager_mark(t, target_b, k);
                    conflict = 1;
                }
                continue;
            }
            err = lazy_edge_plan_push(&plan, &t->stack[k],
                                      ev - cfg->nlocalsplus);
        }
        for (int m = 0; err == SUCCESS && !conflict && m < entry->ncontainers; m++) {
            err = lazy_edge_plan_push(
                &plan, &t->lazy_containers[entry->cids[m]].container,
                entry->cslots[m]);
        }
    }

    if (err == SUCCESS && !conflict) {
        err = bind_edge_lazy_emit_moves(t, src, &plan);
    }

    if (err == SUCCESS && first_visit) {
        entry->stack = PyMem_Malloc((size_t)n * sizeof(int));
        entry->cids = PyMem_Malloc((size_t)Py_MAX(ncont, 1) * sizeof(int));
        entry->cslots = PyMem_Malloc((size_t)Py_MAX(ncont, 1) * sizeof(int));
        if (entry->stack == NULL || entry->cids == NULL || entry->cslots == NULL) {
            PyMem_Free(entry->stack);
            PyMem_Free(entry->cids);
            PyMem_Free(entry->cslots);
            entry->stack = NULL;
            entry->cids = NULL;
            entry->cslots = NULL;
            PyErr_NoMemory();
            err = ERROR;
        }
        else {
            memcpy(entry->stack, t->stack, (size_t)n * sizeof(int));
            if (ncont > 0) {
                memcpy(entry->cids, seen_cids, (size_t)ncont * sizeof(int));
                memcpy(entry->cslots, seen_cslots, (size_t)ncont * sizeof(int));
            }
            entry->sp = n;
            entry->ncompact = plan.ncompact;
            entry->ncontainers = ncont;
        }
    }

    PyMem_Free(plan.ptrs);
    PyMem_Free(plan.cslots);
    PyMem_Free(plan.mv_ptrs);
    PyMem_Free(seen_cids);
    PyMem_Free(seen_cslots);
    return err;
}

/* An edge's target finds the parameters below depth: rename where that is
 * legal, and move the other identities to their parameters in parallel,
 * in an op before the edge.  The move's recipe is the stack before it:
 * resolution gives each of its words the recipe of the state there. */
static int
bind_edge(_PyRegTr *t, int depth, const _PyRegOp *src, int target_b)
{
    _PyRegCfg *cfg = t->cfg;
    const RegTrStackBuf *sbuf = (const RegTrStackBuf *)t->sbuf;
    // Code that never runs may name a handler deeper than its stack
    int n = Py_MIN(depth, t->sp);
    int valid_tgt = target_b >= 0 && target_b < cfg->nblocks &&
                    !cfg->blocks[target_b].continued;
    if (t->nlazy_live > 0) {
        if (valid_tgt) {
            RETURN_IF_ERROR(lazy_materialize_for_target(t, src, target_b, n));
        }
        int has_lazy = 0;
        for (int k = 0; k < n; k++) {
            if (t->stack[k] < 0) {
                has_lazy = 1;
                break;
            }
        }
        if (has_lazy) {
            int can_preserve = valid_tgt &&
                               !cfg->blocks[target_b].is_handler &&
                               !(t->block_seen_nonlazy != NULL &&
                                 t->block_seen_nonlazy[target_b]) &&
                               (target_b > t->cur_block ||
                                (t->block_lazy != NULL &&
                                 t->block_lazy[target_b].stack != NULL));
            if (can_preserve) {
                return bind_edge_lazy(t, n, src, target_b);
            }
            for (int k = 0; k < n; k++) {
                if (t->stack[k] < 0) {
                    RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, src, k));
                }
            }
        }
    }
    if (valid_tgt) {
        int conflict = lazy_note_nonlazy_edge(t, target_b);
        if (conflict < 0) {
            return ERROR;
        }
        if (conflict > 0) {
            return SUCCESS;
        }
    }
    RETURN_IF_ERROR(tr_grow((void **)&t->mv, &t->amv, Py_MAX(2 * n, 1),
                            sizeof(int), sbuf->mv));
    t->nmv = 0;
    for (int k = 0; k < n; k++) {
        if (!rename_param(t, k)) {
            if (k >= IR_MAX_SLOTS) {
                return stack_error(t->stack[k], k);
            }
            t->mv[2 * t->nmv] = t->stack[k];
            t->mv[2 * t->nmv + 1] = k;
            t->nmv++;
        }
    }
    int nmv = t->nmv;
    if (nmv == 0) {
        return SUCCESS;
    }
    // A raise before the move finds the stack as it was
    t->nrec = 0;
    if (src->except >= 0) {
        RETURN_IF_ERROR(handler_recipe(t, src->except));
    }
    int nrec = t->nrec;
    for (int q = 0; q < nmv; q++) {
        int pos = t->mv[2 * q + 1];
        tr_note_canon(t, pos);
        t->stack[pos] = _PyReg_CANON(cfg, pos);
    }
    _PyRegOp *op;
    RETURN_IF_ERROR(new_op(t, src, nmv + nrec, nmv, &op));
    _PyRegOpCold *cold = _PyRegTr_OpCold(t, op);
    if (nrec) {
        RETURN_IF_ERROR(_PyRegCfg_AddOperandsFast(cfg, nrec, &cold->recipe));
    }
    op->opcode = SWAP;
    op->oparg = 0;
    op->flags = _PyReg_MOVES;
    op->target = -1;
    op->dst = -1;
    cold->reader = -1;
    cold->completion = 0;
    cold->kwnames = 0;
    // Its sources are implicit: no word reads them
    op->nread = op->npop = 0;
    op->nimplicit = (int16_t)nmv;
    int *in = _PyReg_IN(cfg, op);
    int *out = _PyReg_OUT(cfg, op);
    for (int q = 0; q < nmv; q++) {
        in[q] = t->mv[2 * q];
        out[q] = _PyReg_CANON(cfg, t->mv[2 * q + 1]);
    }
    _PyRegTr_NoteOp(t, op);
    for (int q = 0; q < nrec; q++) {
        in[nmv + q] = t->rec[2 * q];
        cfg->operands[cold->recipe + q] = t->rec[2 * q + 1];
    }
    op->nimplicit = (int16_t)(nmv + nrec);
    op->nrecipe = (int16_t)nrec;
    return SUCCESS;
}

/* Append an op that stands for the stack op src: a copy of src, with uses
 * and defs to be filled in by the caller. */
static int
new_op(_PyRegTr *t, const _PyRegOp *src, int nuses, int ndefs,
       _PyRegOp **result)
{
    if (nuses < 0 || nuses > INT16_MAX || ndefs < 0 || ndefs > INT16_MAX) {
        PyErr_Format(PyExc_RuntimeError,
                     "code object too large: instruction operand count "
                     "(%d inputs, %d outputs) exceeds the register IR limit",
                     nuses, ndefs);
        return ERROR;
    }
    _PyRegCfg *cfg = t->cfg;
    int in, out;
    int total = nuses + ndefs;
    if (cfg->noperands + total <= cfg->aoperands) {
        in = cfg->noperands;
        out = in + nuses;
        cfg->noperands = out + ndefs;
    }
    else {
        RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, nuses, &in));
        RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, ndefs, &out));
    }
    RETURN_IF_ERROR(_PyRegCfg_GrowOps(&t->ops, &t->op_cold, &t->aops,
                                      t->nops + 1));
    int idx = t->nops++;
    _PyRegOp *op = &t->ops[idx];
    _PyRegOpCold *cold = &t->op_cold[idx];
    *op = *src;
    *cold = *_PyRegTr_SrcCold(t, src);
    op->in = in;
    op->out = out;
    op->nread = (int16_t)nuses;
    op->npop = (int16_t)nuses;
    op->nimplicit = 0;
    op->nout = (int16_t)ndefs;
    op->nrecipe = 0;
    cold->recipe = 0;
    op->depth = t->nlazy_live
        ? (t->sp - t->nlazy_live + t->nlazy_containers_live)
        : t->sp;
    *result = op;
    return SUCCESS;
}

#ifndef NDEBUG
/* Whether identity v is at a stack position in [lo, hi) */
static inline int
on_stack(const _PyRegTr *t, int lo, int hi, int v)
{
    for (int k = lo; k < hi; k++) {
        if (t->stack[k] == v) {
            return 1;
        }
    }
    return 0;
}

static inline void
regtr_assert_uses_live(const _PyRegTr *t, const int *uses, int nuses)
{
    for (int k = 0; k < nuses; k++) {
        assert(!on_stack(t, t->sp, Py_MIN(t->src_sp, t->astack), uses[k]) ||
               on_stack(t, 0, t->sp, uses[k]));
    }
}

typedef struct {
    int operands[2];
    int n;
} regtr_edge_operands;

static inline regtr_edge_operands
regtr_edge_operands_save(const _PyRegTr *t, int below)
{
    regtr_edge_operands snap;
    snap.n = t->sp - below;
    assert(snap.n <= 2);
    for (int j = 0; j < snap.n; j++) {
        snap.operands[j] = t->stack[below + j];
    }
    return snap;
}

static inline void
regtr_edge_operands_assert(const _PyRegTr *t, int below,
                           const regtr_edge_operands *snap)
{
    for (int j = 0; j < snap->n; j++) {
        assert(t->stack[below + j] == snap->operands[j]);
    }
}
#else
static inline void
regtr_assert_uses_live(const _PyRegTr *Py_UNUSED(t),
                       const int *Py_UNUSED(uses), int Py_UNUSED(nuses))
{
}

typedef struct {
    int _unused;
} regtr_edge_operands;

static inline regtr_edge_operands
regtr_edge_operands_save(const _PyRegTr *Py_UNUSED(t), int Py_UNUSED(below))
{
    return (regtr_edge_operands){0};
}

static inline void
regtr_edge_operands_assert(const _PyRegTr *Py_UNUSED(t), int Py_UNUSED(below),
                           const regtr_edge_operands *Py_UNUSED(snap))
{
}
#endif

/* An op that reads uses and defines defs.  A rule emits an op before it
 * pops the op's stack inputs: the op's depth is the stack's with them, and
 * its handler's recipe is taken from that stack, so a raise finds every
 * position below the handler's depth where the stack op left it.  An input
 * that an earlier op of the same stack op already popped is an error,
 * unless the identity is still on the stack below. */
int
_PyRegTr_Emit(_PyRegTr *t, const _PyRegOp *src, int opcode,
              const int *uses, int nuses, const int *defs, int ndefs,
              _PyRegOp **result)
{
    return _PyRegTr_EmitTaking(t, src, opcode, uses, nuses, nuses, defs, ndefs,
                               result);
}

/* Emit, for an op that takes only the last ntaken of its nuses inputs and
 * leaves the others where they are.  The parameters that it holds and takes
 * (_PyRegTr_NoteOp) follow the taken inputs: an op that only reads a parameter
 * keeps it held, so that no later rename gives its home to another
 * identity. */
int
_PyRegTr_EmitTaking(_PyRegTr *t, const _PyRegOp *src, int opcode,
                    const int *uses, int nuses, int ntaken, const int *defs,
                    int ndefs, _PyRegOp **result)
{
    if (nuses < 0 || ntaken < 0 || ntaken > nuses || ndefs < 0) {
        PyErr_SetString(PyExc_SystemError, "invalid register op operand count");
        return ERROR;
    }
#ifndef NDEBUG
    for (int k = 0; k < nuses; k++) {
        assert(uses[k] >= 0);
    }
#endif
    _PyRegCfg *cfg = t->cfg;
    regtr_assert_uses_live(t, uses, nuses);
    // An op that may raise carries its handler's recipe
    t->nrec = 0;
    if (src->except >= 0 && !t->suppress_recipe) {
        RETURN_IF_ERROR(handler_recipe(t, src->except));
    }
    int nrec = t->nrec;
    _PyRegOp *op;
    RETURN_IF_ERROR(new_op(t, src, nuses + nrec, ndefs, &op));
    _PyRegOpCold *cold = _PyRegTr_OpCold(t, op);
    if (nrec) {
        RETURN_IF_ERROR(_PyRegCfg_AddOperandsFast(cfg, nrec, &cold->recipe));
    }
    op->opcode = opcode;
    op->nread = (int16_t)nuses;
    op->npop = (int16_t)ntaken;
    int *in = _PyReg_IN(cfg, op);
    if (nuses > 0) {
        memcpy(in, uses, nuses * sizeof(int));
    }
    if (ndefs > 0) {
        memcpy(_PyReg_OUT(cfg, op), defs, ndefs * sizeof(int));
    }
    _PyRegTr_NoteOp(t, op);
    for (int q = 0; q < nrec; q++) {
        in[nuses + q] = t->rec[2 * q];
        cfg->operands[cold->recipe + q] = t->rec[2 * q + 1];
    }
    op->nimplicit = (int16_t)nrec;
    op->nrecipe = (int16_t)nrec;
    if (result != NULL) {
        *result = op;
    }
    return SUCCESS;
}

/* Materialize a non-negative integer constant (up to 48 bits) using
 * Const.Small and 16-bit shift/or ops without mutating co_consts. */
int
_PyRegTr_EmitIntConst(_PyRegTr *t, const _PyRegOp *src, int64_t val, int *dst)
{
    assert(val >= 0);
    int shifts[3];
    int chunks[3];
    int nchunks = 0;
    uint64_t u = (uint64_t)val;
    if (u > 0xFFFFFFFFULL) {
        chunks[nchunks] = (int)((u >> 32) & 0xFFFFu);
        shifts[nchunks++] = 32;
    }
    if (u > 0xFFFFULL) {
        chunks[nchunks] = (int)((u >> 16) & 0xFFFFu);
        shifts[nchunks++] = 16;
    }
    chunks[nchunks] = (int)(u & 0xFFFFu);
    shifts[nchunks++] = 0;

    int acc;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &acc));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_SELECT_Const_small,
                                  NULL, 0, &acc, 1, &op));
    op->oparg = chunks[0];
    op->target = -1;
    op->flags = 0;
    for (int c = 1; c < nchunks; c++) {
        (void)shifts[c];
        int sh_reg, shifted;
        RETURN_IF_ERROR(_PyRegTr_Fresh(t, &sh_reg));
        RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_SELECT_Const_small,
                                      NULL, 0, &sh_reg, 1, &op));
        op->oparg = 16;
        op->target = -1;
        op->flags = 0;
        int sh_uses[2] = {acc, sh_reg};
        RETURN_IF_ERROR(_PyRegTr_Fresh(t, &shifted));
        RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Binary_Generic,
                                      sh_uses, 2, &shifted, 1, &op));
        op->oparg = NB_LSHIFT;
        op->target = -1;
        op->flags = 0;
        acc = shifted;
        if (chunks[c] != 0) {
            int lo_reg, combined;
            RETURN_IF_ERROR(_PyRegTr_Fresh(t, &lo_reg));
            RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_SELECT_Const_small,
                                          NULL, 0, &lo_reg, 1, &op));
            op->oparg = chunks[c];
            op->target = -1;
            op->flags = 0;
            int or_uses[2] = {acc, lo_reg};
            RETURN_IF_ERROR(_PyRegTr_Fresh(t, &combined));
            RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Binary_Generic,
                                          or_uses, 2, &combined, 1, &op));
            op->oparg = NB_OR;
            op->target = -1;
            op->flags = 0;
            acc = combined;
        }
    }
    *dst = acc;
    return SUCCESS;
}

int
_PyRegTr_PushLazyUnpack(_PyRegTr *t, int container, int count)
{
    assert(count > 0);
    RETURN_IF_ERROR(_PyRegCfg_Grow((void **)&t->lazy_containers,
                                   &t->alazy_containers,
                                   t->nlazy_containers + 1,
                                   sizeof(_PyRegLazyContainer)));
    int cid = t->nlazy_containers++;
    t->lazy_containers[cid] = (_PyRegLazyContainer){
        .container = container,
        .refcnt = count,
    };
    t->nlazy_containers_live++;
    RETURN_IF_ERROR(_PyRegCfg_Grow((void **)&t->lazy_items,
                                   &t->alazy_items,
                                   t->nlazy_items + count,
                                   sizeof(_PyRegLazyItem)));
    int base = t->nlazy_items;
    t->nlazy_items += count;
    for (int k = 0; k < count; k++) {
        /* The staging list stores elements in reverse target order: index k
         * matches stack position k (bottom = last target, top = first target),
         * so list_dealloc on unwind destroys remaining targets in LIFO order. */
        t->lazy_items[base + k] = (_PyRegLazyItem){
            .cid = cid,
            .index = k,
        };
        RETURN_IF_ERROR(_PyRegTr_Push(t, -(base + k + 1)));
    }
    t->nlazy_live += count;
    return SUCCESS;
}

int
_PyRegTr_PopLazy(_PyRegTr *t, const _PyRegOp *src)
{
    assert(t->sp >= 1 && t->stack[t->sp - 1] < 0);
    int sentinel = t->stack[t->sp - 1];
    int idx = -(sentinel + 1);
    assert(idx >= 0 && idx < t->nlazy_items);
    _PyRegLazyContainer *c = &t->lazy_containers[t->lazy_items[idx].cid];
    assert(c->refcnt > 0);
    if (c->refcnt == 1) {
        c->refcnt = 0;
        t->nlazy_live--;
        t->nlazy_containers_live--;
        _PyRegOp *op;
        RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Retire_Close,
                                      &c->container, 1, NULL, 0, &op));
        op->oparg = 0;
        op->target = -1;
        op->flags = 0;
        return _PyRegTr_Pop(t, 1, NULL);
    }
    /* Extract and close this slot immediately while other targets remain in
     * the staging list so its destructor runs at this POP_TOP. */
    RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, src, t->sp - 1));
    int val_reg = t->stack[t->sp - 1];
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Retire_Close,
                                  &val_reg, 1, NULL, 0, &op));
    op->oparg = 0;
    op->target = -1;
    op->flags = 0;
    return _PyRegTr_Pop(t, 1, NULL);
}

int
_PyRegTr_MaterializePos(_PyRegTr *t, const _PyRegOp *src, int pos)
{
    if (pos < 0 || pos >= t->sp || t->stack[pos] >= 0) {
        return SUCCESS;
    }
    int sentinel = t->stack[pos];
    int idx = -(sentinel + 1);
    assert(idx >= 0 && idx < t->nlazy_items);
    _PyRegLazyItem item = t->lazy_items[idx];
    _PyRegLazyContainer *c = &t->lazy_containers[item.cid];
    assert(c->refcnt > 0);
    int saved_suppress = t->suppress_recipe;
    if (src->except >= 0) {
        int hbase = Py_MIN(_PyRegCfg_HandlerBase(t->cfg, src->except), t->sp);
        for (int k = 0; k < hbase; k++) {
            if (t->stack[k] < 0) {
                t->suppress_recipe = 1;
                break;
            }
        }
    }
    c->refcnt--;
    if (c->refcnt == 0) {
        t->nlazy_containers_live--;
    }
    int src_container = c->container;
    int err = SUCCESS;
    if (c->refcnt > 0) {
        int copy_reg;
        _PyRegOp *copy_op;
        err = _PyRegTr_Fresh(t, &copy_reg);
        if (err == SUCCESS) {
            err = _PyRegTr_EmitTaking(t, src, ROP_SELECT_Move_copy,
                                      &c->container, 1, 0, &copy_reg, 1, &copy_op);
            if (err == SUCCESS) {
                copy_op->oparg = 0;
                copy_op->target = -1;
                copy_op->flags = 0;
                src_container = copy_reg;
            }
        }
    }
    int idx_reg = -1;
    if (err == SUCCESS) {
        err = _PyRegTr_EmitIntConst(t, src, (int64_t)item.index, &idx_reg);
    }
    int pair_reg = -1;
    if (err == SUCCESS) {
        err = _PyRegTr_Fresh(t, &pair_reg);
    }
    if (err == SUCCESS) {
        int pair_uses[2] = {src_container, idx_reg};
        _PyRegOp *pair_op;
        err = _PyRegTr_Emit(t, src, ROP_SELECT_Build_tuple,
                            pair_uses, 2, &pair_reg, 1, &pair_op);
        if (err == SUCCESS) {
            pair_op->oparg = 0;
            pair_op->target = -1;
            pair_op->flags = 0;
        }
    }
    int val_reg = -1;
    if (err == SUCCESS) {
        err = _PyRegTr_Fresh(t, &val_reg);
    }
    if (err == SUCCESS) {
        _PyRegOp *take_op;
        err = _PyRegTr_Emit(t, src, ROP_OP_Intrinsic_Unary,
                            &pair_reg, 1, &val_reg, 1, &take_op);
        if (err == SUCCESS) {
            take_op->oparg = _PyROP_INTRINSIC_UNPACK_TAKE;
            take_op->target = -1;
            take_op->flags = 0;
        }
    }
    t->suppress_recipe = saved_suppress;
    if (err != SUCCESS) {
        return err;
    }
    t->stack[pos] = val_reg;
    t->nlazy_live--;
    if (pos < IR_MAX_SLOTS) {
        if (pos + 1 > t->apos) {
            RETURN_IF_ERROR(tr_ensure_pos(t, pos + 1));
        }
        t->touched = Py_MAX(t->touched, pos + 1);
        if (val_reg >= _PyReg_FRESH0(t->cfg)) {
            t->natural[val_reg - _PyReg_FRESH0(t->cfg)] = pos;
        }
    }
    return SUCCESS;
}

/* How many times op names register v, as an input of any kind or an output */
static int
names_of(const _PyRegCfg *cfg, const _PyRegOp *op, int v)
{
    const int *in = _PyReg_IN(cfg, op);
    const int *out = _PyReg_OUT(cfg, op);
    int n = 0;
    for (int k = 0; k < op->nread + op->nimplicit; k++) {
        n += in[k] == v;
    }
    for (int j = 0; j < op->nout; j++) {
        n += out[j] == v;
    }
    return n;
}

/* The raise being translated leaves the value at stack position k to the
 * unwinder.  If that value is the source of a provisional Move.Copy whose
 * copy an op T has already taken, one owner covers both uses: T takes the
 * original instead, and the unwinder finds nothing to release.  This is
 * the cleanup of an except or with body, COPY 3; POP_EXCEPT; RERAISE 1,
 * where POP_EXCEPT spends the copy of the previous exception and RERAISE
 * leaves the original behind.  It holds when
 *
 *   - no op between the Move.Copy and the raise jumps or binds an edge,
 *     and the copy is not a parameter, so no other block sees either;
 *   - T names the copy once, among the inputs it takes, and does not name
 *     the original; no other op names the copy;
 *   - no op after T names the original: T is its last use;
 *   - the raise's handler, if any, does not find position k: k is at or
 *     above the handler's depth, so the unwinder clears its home, which T
 *     left empty.
 *
 * Then the copy becomes the original in T, the Move.Copy becomes a
 * source-only op, and the raise does not list the original as a value it
 * leaves.  Returns 1 if it merged, 0 if not. */
static int
collapse_unwound(_PyRegTr *t, const _PyRegOp *instr, int k)
{
    _PyRegCfg *cfg = t->cfg;
    int x = t->stack[k];
    if (instr->except >= 0 && k < _PyRegCfg_HandlerBase(cfg, instr->except)) {
        return 0;
    }
    for (int q = 0; q < t->ncopies; q++) {
        int c = t->copies[q];
        _PyRegOp *copy = &t->ops[c];
        if (copy->opcode != ROP_OP_Move_Copy || copy->nread != 1 ||
            copy->nout != 1 || _PyReg_IN(cfg, copy)[0] != x)
        {
            continue;
        }
        int y = _PyReg_OUT(cfg, copy)[0];
        if (y < _PyReg_FRESH0(cfg)) {
            return 0;
        }
        int taker = -1;
        for (int i = c + 1; i < t->nops; i++) {
            const _PyRegOp *op = &t->ops[i];
            if (op->opcode == _PyReg_DEAD) {
                continue;
            }
            if (op->target >= 0 || (op->flags & (_PyReg_MOVES | _PyReg_JUMP_OUTPUT))) {
                return 0;
            }
            int ny = names_of(cfg, op, y), nx = names_of(cfg, op, x);
            if (ny == 0) {
                if (nx != 0 && taker >= 0) {
                    return 0;
                }
                continue;
            }
            if (taker >= 0 || ny != 1 || nx != 0) {
                return 0;
            }
            const int *in = _PyReg_IN(cfg, op);
            int taken = 0;
            for (int j = op->nread - op->npop; j < op->nread; j++) {
                taken |= in[j] == y;
            }
            if (!taken) {
                return 0;
            }
            taker = i;
        }
        if (taker < 0) {
            return 0;
        }
        _PyRegOp *T = &t->ops[taker];
        int *in = _PyReg_IN(cfg, T);
        for (int j = 0; j < T->nread; j++) {
            if (in[j] == y) {
                in[j] = x;
            }
        }
        // The Move.Copy stays for its offset, as an op with no word: its
        // recipe follows its one use
        copy->opcode = NOP;
        copy->in++;
        copy->nread = copy->npop = 0;
        copy->nout = 0;
        t->copies[q] = t->copies[--t->ncopies];
        return 1;
    }
    return 0;
}

/* A raise that ends its block (RAISE_VARARGS, RERAISE).  The op reads the
 * identities at the stack positions pos[0..nuses) and takes the last ntaken
 * of them; the stack op pops nstack positions.  The values it leaves on the
 * stack are the unwinder's, and the op names them as implicit reads, so that
 * allocation keeps their homes until then, less those whose one owner a
 * copy already spent (collapse_unwound()).  The caller's positions name the
 * stack as it is on entry. */
int
_PyRegTr_EmitTerminalRaise(_PyRegTr *t, const _PyRegOp *src, int cfg_op,
                    const int *pos, int nuses, int ntaken, int nstack)
{
    _PyRegCfg *cfg = t->cfg;
    int depth = t->sp;
    // Every handler finds its parameters before the op can raise: renamed
    // while the region keeps stack order, else by the edge's recipe
    if (src->except >= 0 && !t->permuted &&
        (t->block_lazy == NULL || t->block_lazy[src->except].stack == NULL))
    {
        int hbase = Py_MIN(_PyRegCfg_HandlerBase(cfg, src->except), depth);
        for (int k = 0; k < hbase; k++) {
            (void)rename_param(t, k);
        }
    }
    t->nrec = 0;
    if (src->except >= 0) {
        RETURN_IF_ERROR(handler_recipe(t, src->except));
    }
    int nrec = t->nrec;
    int left_buf[64];
    int *left = depth <= 64 ? left_buf : PyMem_Malloc(depth * sizeof(int));
    if (left == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    int nleft = 0;
    for (int k = 0; k < depth; k++) {
        int used = 0;
        for (int q = 0; q < nuses; q++) {
            used |= pos[q] == k;
        }
        if (used) {
            continue;
        }
        int v = t->stack[k];
        if (v < 0) {
            int idx = -(v + 1);
            assert(idx >= 0 && idx < t->nlazy_items);
            int creg = t->lazy_containers[t->lazy_items[idx].cid].container;
            int seen = 0;
            for (int q = 0; q < nleft; q++) {
                if (left[q] == creg) {
                    seen = 1;
                    break;
                }
            }
            if (!seen) {
                left[nleft++] = creg;
            }
            continue;
        }
        if (k < IR_MAX_SLOTS && collapse_unwound(t, src, k)) {
            continue;
        }
        left[nleft++] = v;
    }
    _PyRegOp *op;
    int err = new_op(t, src, nuses + nleft + nrec, 0, &op);
    _PyRegOpCold *cold = (err == SUCCESS) ? _PyRegTr_OpCold(t, op) : NULL;
    if (err == SUCCESS && nrec) {
        err = _PyRegCfg_AddOperandsFast(cfg, nrec, &cold->recipe);
    }
    if (err == SUCCESS) {
        op->opcode = cfg_op;
        int *in = _PyReg_IN(cfg, op);
        for (int q = 0; q < nuses; q++) {
            in[q] = t->stack[pos[q]];
        }
        memcpy(in + nuses, left, nleft * sizeof(int));
        op->nread = (int16_t)nuses;
        op->npop = (int16_t)ntaken;
        op->nimplicit = (int16_t)nleft;
        _PyRegTr_NoteOp(t, op);
        for (int q = 0; q < nrec; q++) {
            in[nuses + nleft + q] = t->rec[2 * q];
            cfg->operands[cold->recipe + q] = t->rec[2 * q + 1];
        }
        op->nimplicit = (int16_t)(nleft + nrec);
        op->nrecipe = (int16_t)nrec;
        t->sp -= nstack;
    }
    if (left != left_buf) {
        PyMem_Free(left);
    }
    return err;
}

/* Emit one register op for a stack op, shaped by the stack op's format.  It
 * reads the top nread identities, the popped ones on top; a register-style
 * op's outputs below its dst pass their inputs through, and a window's are
 * its stack positions from its base.  The caller names the arm. */
int
_PyRegTr_Stack(_PyRegTr *t, const _PyRegOp *instr)
{
    _PyRegCfg *cfg = t->cfg;
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(instr->opcode);
    int window = (fmt->flags & _PyStack_WINDOW) != 0;
    int popped = tr_num_popped(instr->opcode, instr->oparg);
    int pushed = tr_num_pushed(instr->opcode, instr->oparg);
    // Every handler finds its parameters before the op can raise: renamed
    // while the region keeps stack order, else by the edge's recipe
    if (instr->except >= 0 && !t->permuted &&
        (t->block_lazy == NULL || t->block_lazy[instr->except].stack == NULL))
    {
        int hbase = Py_MIN(_PyRegCfg_HandlerBase(cfg, instr->except), t->sp);
        for (int k = 0; k < hbase; k++) {
            (void)rename_param(t, k);
        }
    }
    int depth = t->sp;
    assert(popped >= 0 && pushed >= 0 && popped <= depth);
    int jumps = _PyRegCfg_OpJumps(instr);
    if (jumps) {
        // The target finds its parameters.  Window jumps leave their window
        // outputs on top: FOR_ITER (popped=1, pushed=2) and SEND (2, 2) bind
        // up to depth, whereas CLEANUP_THROW (3, 2) shrinks the stack by 1
        // and enters END_SEND at depth - 1.
        int edge_depth = window ? Py_MIN(depth, depth - popped + pushed)
                                : depth - popped;
        if (edge_depth < depth) {
            // A jump with operands above edge_depth reads them AFTER
            // bind_edge() writes CANON(0..edge_depth-1) and renames fresh
            // identities below edge_depth.  Move any conflicting operand into
            // a fresh temporary first so bind_edge() cannot clobber or
            // invalidate it.
            for (int j = edge_depth; j < depth; j++) {
                int v = t->stack[j];
                int clobbered = _PyReg_IS_CANON(cfg, v) &&
                                v - cfg->nlocalsplus < edge_depth;
                int aliased = 0;
                for (int k = 0; k < edge_depth; k++) {
                    if (t->stack[k] == v) {
                        aliased = 1;
                        break;
                    }
                }
                if (clobbered || aliased) {
                    int tmp;
                    _PyRegOp *mv;
                    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &tmp));
                    if (aliased) {
                        RETURN_IF_ERROR(_PyRegTr_EmitTaking(
                            t, instr, ROP_SELECT_Move_copy,
                            &v, 1, 0, &tmp, 1, &mv));
                    }
                    else {
                        RETURN_IF_ERROR(_PyRegTr_Emit(
                            t, instr, ROP_OP_Move_Transfer,
                            &v, 1, &tmp, 1, &mv));
                    }
                    mv->oparg = 0;
                    mv->target = -1;
                    mv->flags = 0;
                    if (j < IR_MAX_SLOTS) {
                        t->natural[tmp - _PyReg_FRESH0(cfg)] = j;
                    }
                    t->stack[j] = tmp;
                }
            }
        }
        RETURN_IF_ERROR(bind_edge(t, edge_depth, instr, instr->target));
    }
    t->nrec = 0;
    if (instr->except >= 0) {
        RETURN_IF_ERROR(handler_recipe(t, instr->except));
    }
    int nrec = t->nrec;
    int nread = window ? popped : Py_MAX(popped, fmt->ninputs);
    if (nread > depth) {
        PyErr_Format(PyExc_SystemError, "stack underflow at line %d",
                     _PyRegTr_SrcCold(t, instr)->loc.lineno);
        return ERROR;
    }
    // Register style: the outputs below dst pass their inputs through
    int through = 0;
    if (!window) {
        through = _PyIR_CALL_SHAPED(fmt->operands) ? 0
                : fmt->dst == _PyStack_NO_DST ? pushed : popped + fmt->dst;
        if (through < 0 || through > pushed) {
            PyErr_Format(PyExc_SystemError, "bad format for opcode %d",
                         instr->opcode);
            return ERROR;
        }
    }
    // The outputs first: a fresh one records the op about to be appended
    int base = depth - popped;
    int lazy_jump = jumps && t->block_lazy != NULL &&
                    instr->target >= 0 &&
                    t->block_lazy[instr->target].stack != NULL;
    int cbase = base;
    if (lazy_jump) {
        const _PyRegLazyEntry *entry = &t->block_lazy[instr->target];
        cbase = entry->ncompact - (entry->sp - base);
    }
    int defs[4];
    int *out = pushed <= 4 ? defs : PyMem_Malloc(pushed * sizeof(int));
    if (out == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    if (jumps && cbase + pushed > t->apos) {
        RETURN_IF_ERROR(tr_ensure_pos(t, Py_MIN(cbase + pushed, IR_MAX_SLOTS)));
    }
    int err = SUCCESS;
    for (int j = 0; j < pushed && err == SUCCESS; j++) {
        if (j < through) {
            out[j] = t->stack[base + j];
        }
        else if (jumps) {
            int pos = cbase + j;
            if (pos < 0 || pos >= IR_MAX_SLOTS) {
                err = stack_error(pos, pos);
                break;
            }
            tr_note_canon(t, pos);
            out[j] = _PyReg_CANON(cfg, pos);
        }
        else {
            err = _PyRegTr_Fresh(t, &out[j]);
        }
    }
    _PyRegOp *op;
    if (err == SUCCESS) {
        err = new_op(t, instr, nread + nrec, pushed, &op);
    }
    _PyRegOpCold *cold = (err == SUCCESS) ? _PyRegTr_OpCold(t, op) : NULL;
    if (err == SUCCESS && nrec) {
        err = _PyRegCfg_AddOperandsFast(cfg, nrec, &cold->recipe);
    }
    if (err == SUCCESS) {
        int *in = _PyReg_IN(cfg, op);
        for (int k = 0; k < nread; k++) {
            in[k] = t->stack[depth - nread + k];
        }
        // A window's outputs go from its base: where its first input is,
        // unless allocation stages its inputs
        int wbase = window && nread > 0 ? natural_pos(t, in[0]) : -1;
        op->nread = (int16_t)nread;
        op->npop = (int16_t)popped;
        op->nimplicit = 0;
        memcpy(_PyReg_OUT(cfg, op), out, pushed * sizeof(int));
        _PyRegTr_NoteOp(t, op);
        // The recipe's identities live until the op, which takes none
        for (int q = 0; q < nrec; q++) {
            in[nread + q] = t->rec[2 * q];
            cfg->operands[cold->recipe + q] = t->rec[2 * q + 1];
        }
        op->nimplicit = (int16_t)nrec;
        op->nrecipe = (int16_t)nrec;
        for (int j = 0; wbase >= 0 && j < pushed; j++) {
            if (out[j] >= _PyReg_FRESH0(cfg)) {
                t->natural[out[j] - _PyReg_FRESH0(cfg)] = wbase + j;
            }
        }
        t->sp = base;
        for (int j = 0; j < pushed && err == SUCCESS; j++) {
            err = _PyRegTr_Push(t, out[j]);
        }
    }
    if (out != defs) {
        PyMem_Free(out);
    }
    return err;
}

/* An edge binds the parameters of the positions below depth: one that
 * holds a binding that may be absent gives its parameter that type */
static void
mark_maybe(_PyRegTr *t, int depth)
{
    for (int k = 0; k < depth && k < t->sp && k < IR_MAX_SLOTS; k++) {
        if (t->stack[k] >= 0 && _PyRegTr_MaybeAbsent(t, t->stack[k])) {
            t->maybe_pos[k] = 1;
        }
    }
}

static int
materialize_instr_inputs(_PyRegTr *t, const _PyRegOp *instr)
{
    int op = instr->opcode;
    if (op == POP_TOP || op == SWAP || op == COPY) {
        return SUCCESS;
    }
    switch (op) {
        case LIST_APPEND:
        case SET_ADD:
        case MAP_ADD:
        case LIST_EXTEND:
        case SET_UPDATE:
        case DICT_UPDATE:
        case DICT_MERGE: {
            int popped = op == MAP_ADD ? 2 : 1;
            int container = t->sp - popped - instr->oparg;
            if (op == DICT_MERGE) {
                RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, instr, container - 3));
            }
            RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, instr, container));
            for (int k = 0; k < popped; k++) {
                RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, instr, t->sp - 1 - k));
            }
            return SUCCESS;
        }
        case WITH_EXCEPT_START:
            RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, instr, t->sp - 5));
            RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, instr, t->sp - 4));
            return _PyRegTr_MaterializePos(t, instr, t->sp - 1);
        default: {
            int popped = tr_num_popped(op, instr->oparg);
            int ninputs = _PyRegCfg_FormatOf(op)->ninputs;
            int nread = Py_MAX(popped, ninputs);
            int lo = Py_MAX(0, t->sp - nread);
            for (int k = t->sp - 1; k >= lo; k--) {
                if (t->stack[k] < 0) {
                    RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, instr, k));
                }
            }
            return SUCCESS;
        }
    }
}

static int
translate_instr(_PyRegTr *t, const _PyRegOp *instr)
{
    _PyRegRule rule = instr->opcode > 255 ? NULL : _PyRegCfg_Rules[instr->opcode];
    if (rule == NULL) {
        rule = _PyRegCfg_RuleRefuse;
    }
    if (instr->except >= 0) {
        int h = instr->except;
        int hbase = Py_MIN(_PyRegCfg_HandlerBase(t->cfg, h), t->sp);
        if (t->nlazy_live > 0) {
            RETURN_IF_ERROR(lazy_materialize_for_target(t, instr, h, hbase));
        }
        int has_lazy = 0;
        if (t->nlazy_live > 0) {
            for (int k = 0; k < hbase; k++) {
                if (t->stack[k] < 0) {
                    has_lazy = 1;
                    break;
                }
            }
        }
        if (has_lazy) {
            if (!(t->block_seen_nonlazy != NULL && t->block_seen_nonlazy[h]) &&
                (h > t->cur_block ||
                 (t->block_lazy != NULL && t->block_lazy[h].stack != NULL)))
            {
                RETURN_IF_ERROR(record_handler_lazy(t, instr, h, hbase));
            }
            else {
                for (int k = 0; k < hbase; k++) {
                    if (t->stack[k] < 0) {
                        RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, instr, k));
                    }
                }
                if (lazy_note_nonlazy_edge(t, h) < 0) {
                    return ERROR;
                }
            }
        }
        else if (lazy_note_nonlazy_edge(t, h) < 0) {
            return ERROR;
        }
    }
    if (t->nlazy_live > 0) {
        RETURN_IF_ERROR(materialize_instr_inputs(t, instr));
    }
    t->src_sp = t->sp;
    // The edges of instr: its handler's, and its jump's
    if (instr->except >= 0) {
        mark_maybe(t, _PyRegCfg_HandlerBase(t->cfg, instr->except));
    }
    if (_PyRegCfg_OpJumps(instr)) {
        mark_maybe(t, t->sp);
    }
    return rule(t, instr);
}

/* A test that the conditional branch after it consumes, on the same line
 * and under the same handler: the pair that becomes one TestBranch.  The
 * result is a bool the branch pops, so the test has no other reader; a
 * COMPARE_OP whose result is not converted (bit 16) has a TO_BOOL between
 * and is not adjacent. */
static int
feeds_branch(const _PyRegCfg *cfg, const _PyRegOp *cmp, const _PyRegOp *next)
{
    switch (cmp->opcode) {
        case COMPARE_OP:
            if (!(cmp->oparg & 16)) {
                return 0;
            }
            break;
        case IS_OP:
        case CONTAINS_OP:
            break;
        default:
            return 0;
    }
    return (next->opcode == POP_JUMP_IF_FALSE || next->opcode == POP_JUMP_IF_TRUE)
           && _PyRegCfg_OpCold(cfg, next)->loc.lineno == _PyRegCfg_OpCold(cfg, cmp)->loc.lineno
           && next->except == cmp->except && _PyRegCfg_OpJumps(next);
}

/* The branch's target finds the parameters below the test's operands,
 * which the test leaves alone.  Their moves go before the test, so that
 * the pair stays adjacent and becomes one word: the moves hold on both
 * edges, as they did before the test.  The branch then finds its
 * parameters bound and emits no move.
 *
 * The moves write parameter homes and rename identities below the operands,
 * so the hoist stands only when the operands are disjoint from them: no
 * operand is a parameter below, or the identity of a position below.  Else
 * the moves stay with the branch, between the test and it, the two do not
 * fuse, and *stood is 0.  (A TestBranch word could not take them after it:
 * the jump edge has no block of its own to put them in.) */
static int
hoist_edge(_PyRegTr *t, const _PyRegOp *cmp, const _PyRegOp *branch,
           int *stood)
{
    _PyRegCfg *cfg = t->cfg;
    *stood = 0;
    if (t->nlazy_live > 0) {
        return SUCCESS;
    }
    int below = Py_MIN(t->sp - _PyOpcode_num_popped(cmp->opcode, cmp->oparg),
                       t->sp);
    for (int j = below; j < t->sp; j++) {
        int v = t->stack[j];
        if (_PyReg_IS_CANON(cfg, v)
            && v - cfg->nlocalsplus < below)
        {
            return SUCCESS;
        }
        for (int k = 0; k < below; k++) {
            if (t->stack[k] == v) {
                return SUCCESS;
            }
        }
    }
    regtr_edge_operands snap = regtr_edge_operands_save(t, below);
    mark_maybe(t, below + 1);
    RETURN_IF_ERROR(bind_edge(t, below, branch, branch->target));
    regtr_edge_operands_assert(t, below, &snap);
    *stood = 1;
    return SUCCESS;
}

/* A test and the conditional jump on its result as one register
 * instruction: TestBranch (Python/register_ops/tests.rop).  The word has
 * the test's origin, so a raise in the test and its line stay the test's,
 * and the jump's target; its source range runs on over the jump, where
 * instrumentation finds the offset that branch events report.  The test
 * names its operands and nothing names the bool between.  The edge's
 * moves were hoisted before the test (hoist_edge()). */
static int
translate_test_branch(_PyRegTr *t, const _PyRegOp *cmp, const _PyRegOp *jump)
{
    if (t->sp < 2) {
        return _PyRegTr_StackUnderflow(t, cmp);
    }
    _PyRegCfg *cfg = t->cfg;
    t->src_sp = t->sp;
    if (cmp->except >= 0) {
        if (lazy_note_nonlazy_edge(t, cmp->except) < 0) {
            return ERROR;
        }
        mark_maybe(t, _PyRegCfg_HandlerBase(cfg, cmp->except));
        if (!t->permuted) {
            int hbase = Py_MIN(_PyRegCfg_HandlerBase(cfg, cmp->except), t->sp);
            for (int k = 0; k < hbase; k++) {
                (void)rename_param(t, k);
            }
        }
    }
    // The branch is taken when the test's answer is the sense; `is not` and
    // `not in` invert the answer, which the sense absorbs
    int sense = jump->opcode == POP_JUMP_IF_TRUE;
    int cfg_op, test;
    switch (cmp->opcode) {
        case COMPARE_OP:
            cfg_op = ROP_OP_TestBranch_Generic;
            test = ROP_BRANCHTEST_TEST_LT + (cmp->oparg >> 5);
            break;
        case IS_OP:
            cfg_op = ROP_OP_TestBranch_Identity;
            test = ROP_BRANCHTEST_IDENTITY;
            sense ^= cmp->oparg;
            break;
        default:
            assert(cmp->opcode == CONTAINS_OP);
            cfg_op = ROP_OP_TestBranch_Generic;
            test = ROP_BRANCHTEST_CONTAINS;
            sense ^= cmp->oparg;
            break;
    }
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, cmp, cfg_op, &t->stack[t->sp - 2], 2,
                                  NULL, 0, &op));
    op->target = jump->target;
    op->oparg = ROP_PACK_TestBranch_test(test) | ROP_PACK_TestBranch_sense(sense);
    return _PyRegTr_Pop(t, 2, NULL);
}

static int
restore_lazy_block_entry(_PyRegTr *t, _PyRegBlock *blk, int b)
{
    _PyRegCfg *cfg = t->cfg;
    _PyRegLazyEntry *entry = &t->block_lazy[b];
    int extra = blk->startdepth - entry->sp;
    if (extra < 0 ||
        (blk->is_handler && extra != 1 + blk->preserve_lasti))
    {
        PyErr_Format(PyExc_SystemError,
                     "inconsistent lazy stack depth at block %d", b);
        return ERROR;
    }
    int new_startdepth = entry->ncompact + extra;
    blk->startdepth = new_startdepth;
    int used = Py_MIN(Py_MAX(t->touched, new_startdepth) + 1, IR_MAX_SLOTS);
    if (used > t->apos) {
        RETURN_IF_ERROR(tr_ensure_pos(t, used));
    }
    for (int k = 0; k < used; k++) {
        t->held[k] = k < new_startdepth;
        t->free_since[k] = -1;
    }
    if (new_startdepth > t->maxpos) {
        t->maxpos = new_startdepth;
    }
    t->sp = 0;
    for (int k = 0; k < entry->sp; k++) {
        RETURN_IF_ERROR(_PyRegTr_Push(t, entry->stack[k]));
    }
    for (int j = 0; j < extra; j++) {
        RETURN_IF_ERROR(_PyRegTr_Push(t, _PyReg_CANON(cfg, entry->ncompact + j)));
    }
    for (int cid = 0; cid < t->nlazy_containers; cid++) {
        t->lazy_containers[cid].refcnt = 0;
    }
    for (int m = 0; m < entry->ncontainers; m++) {
        t->lazy_containers[entry->cids[m]].container =
            _PyReg_CANON(cfg, entry->cslots[m]);
    }
    for (int k = 0; k < t->sp; k++) {
        if (t->stack[k] < 0) {
            int idx = -(t->stack[k] + 1);
            int cid = t->lazy_items[idx].cid;
            if (t->lazy_containers[cid].refcnt == 0) {
                t->nlazy_containers_live++;
            }
            t->lazy_containers[cid].refcnt++;
            t->nlazy_live++;
        }
    }
    return SUCCESS;
}

static void
lazy_reset_pass(_PyRegTr *t, const int *saved_startdepth,
                int saved_noperands, int saved_nvregs)
{
    _PyRegCfg *cfg = t->cfg;
    int n = cfg->nblocks;
    cfg->noperands = saved_noperands;
    cfg->nvregs = saved_nvregs;
    for (int b = 0; b < n; b++) {
        cfg->blocks[b].startdepth = saved_startdepth[b];
    }
    lazy_free_pass_entries(t);
    if (t->block_seen_nonlazy != NULL) {
        memset(t->block_seen_nonlazy, 0, (size_t)n * sizeof(uint8_t));
    }
    memset(t->maybe_pos, 0, (size_t)t->apos * sizeof(char));
    t->nops = 0;
    t->sp = 0;
    t->region_op = 0;
    t->block_op = 0;
    t->maxpos = 0;
    t->touched = 0;
    t->permuted = 0;
    t->ncopies = 0;
    t->nlazy_containers = 0;
    t->nlazy_containers_live = 0;
    t->nlazy_items = 0;
    t->nlazy_live = 0;
    t->suppress_recipe = 0;
    t->lazy_retry = 0;
    t->lazy_new_marks = 0;
}

static int
translate_blocks_pass(_PyRegTr *t, const int *range)
{
    _PyRegCfg *cfg = t->cfg;
    int n = cfg->nblocks;
    int err = SUCCESS;
    for (int b = 0; b < n && err == SUCCESS; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        assert(blk->reachable);
        t->cur_block = b;
        int start = range[2 * b], end = range[2 * b + 1];
        if (!blk->continued) {
            t->region_op = t->nops;
            t->permuted = 0;
            t->ncopies = 0;
            t->nlazy_live = 0;
            t->nlazy_containers_live = 0;
            if (t->block_lazy != NULL && t->block_lazy[b].stack != NULL) {
                err = restore_lazy_block_entry(t, blk, b);
                if (err != SUCCESS) {
                    break;
                }
            }
            else {
                int used = Py_MIN(Py_MAX(t->touched, blk->startdepth) + 1,
                                  IR_MAX_SLOTS);
                if (used > t->apos) {
                    err = tr_ensure_pos(t, used);
                    if (err != SUCCESS) {
                        break;
                    }
                }
                for (int k = 0; k < used; k++) {
                    t->held[k] = k < blk->startdepth;
                    t->free_since[k] = -1;
                }
                t->sp = 0;
                if (blk->startdepth > 0 && blk->startdepth > t->maxpos) {
                    t->maxpos = blk->startdepth;
                }
                for (int k = 0; err == SUCCESS && k < blk->startdepth; k++) {
                    err = _PyRegTr_Push(t, _PyReg_CANON(cfg, k));
                }
            }
        }
        else if (t->sp != blk->startdepth) {
            PyErr_Format(PyExc_SystemError,
                         "inconsistent stack depth at block %d", b);
            err = ERROR;
        }
        else if (t->nlazy_live > 0) {
            blk->startdepth = t->sp - t->nlazy_live + t->nlazy_containers_live;
        }
        blk->start = t->block_op = t->nops;
        const _PyRegOp *src_ops = cfg->ops;
        for (int i = start; err == SUCCESS && i < end; i++) {
            const _PyRegOp *src = &src_ops[i];
            int op = src->opcode;
            if (cfg->generator && i + 1 < end &&
                op == CALL_INTRINSIC_1 &&
                src->oparg == INTRINSIC_ASYNC_GEN_WRAP &&
                src[1].opcode == YIELD_VALUE && src[1].oparg == 0 &&
                src[1].except == src->except &&
                _PyRegCfg_OpCold(cfg, src + 1)->loc.lineno ==
                    _PyRegCfg_OpCold(cfg, src)->loc.lineno)
            {
                /* Elide INTRINSIC_ASYNC_GEN_WRAP before YIELD_VALUE 0: async
                 * generators discriminate direct `yield` vs delegated `await`
                 * via FRAME_SUSPENDED vs FRAME_SUSPENDED_YIELD_FROM, while
                 * _PyRop_YieldEvent wraps on demand when PY_YIELD is active. */
                err = translate_instr(t, src + 1);
                i++;
                continue;
            }
            if (i + 1 < end &&
                (op == COMPARE_OP || op == IS_OP || op == CONTAINS_OP) &&
                feeds_branch(cfg, src, src + 1))
            {
                int stood;
                err = hoist_edge(t, src, src + 1, &stood);
                if (err != SUCCESS) {
                    break;
                }
                if (stood) {
                    err = translate_test_branch(t, src, src + 1);
                    i++;
                    continue;
                }
            }
            err = translate_instr(t, src);
        }
        if (err == SUCCESS && blk->falls_through
            && !cfg->blocks[b + 1].continued)
        {
            // The moves of the edge into the next region go at the end of
            // the block, under the handler of its last op
            _PyRegOp edge = {.except = -1, .dst = -1, .target = -1,
                             .depth = -1, .fb = -1};
            mark_maybe(t, t->sp);
            err = bind_edge(t, t->sp, end > start ? &cfg->ops[end - 1] : &edge,
                            b + 1);
        }
        blk->end = t->nops;
    }
    return err;
}

int
_PyRegCfg_Translate(_PyRegCfg *cfg)
{
    RETURN_IF_ERROR(mark_blocks(cfg));
    resolve_next_locations(cfg);
    RETURN_IF_ERROR(_PyRegPass_DropUnreachable(cfg));
    RegTrStackBuf sbuf;
    memset(sbuf.held, 0, sizeof(sbuf.held));
    memset(sbuf.free_since, -1, sizeof(sbuf.free_since));
    memset(sbuf.maybe_pos, 0, sizeof(sbuf.maybe_pos));
    int n = cfg->nblocks;
    uint8_t seen_buf[64];
    int sdepth_buf[64];
    uint8_t *seen = n <= 64 ? seen_buf : PyMem_Calloc((size_t)n, sizeof(uint8_t));
    int *saved_sdepth = n <= 64 ? sdepth_buf : PyMem_Malloc((size_t)n * sizeof(int));
    if (n <= 64) {
        memset(seen_buf, 0, (size_t)n * sizeof(uint8_t));
    }
    _PyRegTr t = {
        .cfg = cfg,
        .stack = sbuf.stack,
        .astack = TR_STACK_CAP,
        .def = sbuf.def,
        .natural = sbuf.natural,
        .adef = TR_FRESH_CAP,
        .anatural = TR_FRESH_CAP,
        .held = sbuf.held,
        .free_since = sbuf.free_since,
        .apos = TR_POS_CAP,
        .sbuf = &sbuf,
        .rec = sbuf.rec,
        .arec = TR_STACK_CAP,
        .mv = sbuf.mv,
        .amv = TR_STACK_CAP,
        .maybe = sbuf.maybe,
        .amaybe = TR_FRESH_CAP,
        .maybe_pos = sbuf.maybe_pos,
        .block_seen_nonlazy = seen,
    };
    // The stack ops of each block: the translated ops replace them
    int range_buf[128];
    int *range = n <= 64 ? range_buf : PyMem_Malloc(2 * n * sizeof(int));
    if (seen == NULL || saved_sdepth == NULL || range == NULL) {
        if (seen != seen_buf) {
            PyMem_Free(seen);
        }
        if (saved_sdepth != sdepth_buf) {
            PyMem_Free(saved_sdepth);
        }
        if (range != range_buf) {
            PyMem_Free(range);
        }
        PyErr_NoMemory();
        return ERROR;
    }
    // Pre-size translated ops and operand pool to avoid repeated reallocs
    int init_ops = Py_MAX(cfg->nops + (cfg->nops >> 3) + 4, 16);
    if (_PyRegCfg_GrowOps(&t.ops, &t.op_cold, &t.aops, init_ops) < 0)
    {
        PyMem_Free(t.ops);
        PyMem_Free(t.op_cold);
        if (seen != seen_buf) {
            PyMem_Free(seen);
        }
        if (saved_sdepth != sdepth_buf) {
            PyMem_Free(saved_sdepth);
        }
        if (range != range_buf) {
            PyMem_Free(range);
        }
        return ERROR;
    }
    int init_opds = Py_MAX(cfg->nops * 3, 32);
    if (cfg->aoperands < init_opds &&
        _PyRegCfg_Grow((void **)&cfg->operands, &cfg->aoperands, init_opds,
                       sizeof(int)) < 0)
    {
        PyMem_Free(t.ops);
        PyMem_Free(t.op_cold);
        if (seen != seen_buf) {
            PyMem_Free(seen);
        }
        if (saved_sdepth != sdepth_buf) {
            PyMem_Free(saved_sdepth);
        }
        if (range != range_buf) {
            PyMem_Free(range);
        }
        return ERROR;
    }
    int saved_noperands = cfg->noperands;
    int saved_nvregs = cfg->nvregs;
    for (int b = 0; b < n; b++) {
        range[2 * b] = cfg->blocks[b].start;
        range[2 * b + 1] = cfg->blocks[b].end;
        saved_sdepth[b] = cfg->blocks[b].startdepth;
    }
    int err = SUCCESS;
    for (int pass = 0; ; pass++) {
        err = translate_blocks_pass(&t, range);
        if (err == SUCCESS && !t.lazy_retry) {
            break;
        }
        if (!t.lazy_retry || t.lazy_new_marks == 0 || pass >= n) {
            if (err == SUCCESS) {
                err = stack_error(-1, 0);
            }
            break;
        }
        if (PyErr_Occurred()) {
            PyErr_Clear();
        }
        lazy_reset_pass(&t, saved_sdepth, saved_noperands, saved_nvregs);
    }
    if (seen != seen_buf) {
        PyMem_Free(seen);
    }
    if (saved_sdepth != sdepth_buf) {
        PyMem_Free(saved_sdepth);
    }
    if (range != range_buf) {
        PyMem_Free(range);
    }
    if (t.stack != sbuf.stack) {
        PyMem_Free(t.stack);
    }
    if (t.def != sbuf.def) {
        PyMem_Free(t.def);
    }
    if (t.natural != sbuf.natural) {
        PyMem_Free(t.natural);
    }
    if (t.held != sbuf.held) {
        PyMem_Free(t.held);
    }
    if (t.free_since != sbuf.free_since) {
        PyMem_Free(t.free_since);
    }
    if (t.rec != sbuf.rec) {
        PyMem_Free(t.rec);
    }
    if (t.mv != sbuf.mv) {
        PyMem_Free(t.mv);
    }
    if (t.maybe != sbuf.maybe) {
        PyMem_Free(t.maybe);
    }
    if (t.maybe_pos != sbuf.maybe_pos) {
        PyMem_Free(t.maybe_pos);
    }
    PyMem_Free(t.copies);
    PyMem_Free(t.lazy_containers);
    PyMem_Free(t.lazy_items);
    lazy_free_pass_entries(&t);
    lazy_free_eager(&t);
    if (err != SUCCESS) {
        PyMem_Free(t.ops);
        PyMem_Free(t.op_cold);
        return ERROR;
    }
    PyMem_Free(cfg->ops);
    PyMem_Free(cfg->op_cold);
    cfg->ops = t.ops;
    cfg->op_cold = t.op_cold;
    cfg->nops = t.nops;
    cfg->aops = t.aops;
    // The passes rename registers to parameters that exist, so no register
    // of a higher position appears after translation
    cfg->ncanon = Py_MIN(t.maxpos, IR_MAX_SLOTS);
    return SUCCESS;
}


/* ---- Structured _PyIRScope emission ---- */

#define SCOPE_MAX_ACTIVE 64

typedef struct {
    uint32_t word;
    uint16_t local;
    uint16_t dst_slot;
} ScopeSaveInfo;

typedef struct {
    uint16_t sid;
    uint16_t reg;
} ScopeActive;

typedef struct {
    uint8_t reached;
    uint8_t ambiguous;
    uint8_t count;
    ScopeActive items[SCOPE_MAX_ACTIVE];
} ScopeState;

static int
scope_find_save(const ScopeSaveInfo *saves, int nsaves, uint32_t word)
{
    int lo = 0, hi = nsaves;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (saves[mid].word < word) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    return (lo < nsaves && saves[lo].word == word) ? lo : -1;
}

static int
scope_state_join(ScopeState *dst, const ScopeState *src)
{
    if (!dst->reached) {
        *dst = *src;
        dst->reached = 1;
        return 1;
    }
    if (dst->ambiguous) {
        return 0;
    }
    if (src->ambiguous || dst->count != src->count ||
        (dst->count > 0 &&
         memcmp(dst->items, src->items,
                (size_t)dst->count * sizeof(ScopeActive)) != 0))
    {
        dst->ambiguous = 1;
        dst->count = 0;
        return 1;
    }
    return 0;
}

static void
scope_apply_move(ScopeState *st, const _PyIRWord *wp)
{
    if (st->ambiguous || st->count == 0) {
        return;
    }
    int nd, ns;
    _PyIR_MoveCounts(wp, &nd, &ns);
    int h = IR_HANDLER(*wp);
    int is_copy = (h == ROP_HANDLER_Move_Copy);
    int is_rot = _PyIR_IsRotateWord(wp);
    for (int i = 0; i < st->count; i++) {
        int reg = st->items[i].reg;
        int moved_to = -1;
        if (is_rot) {
            for (int k = 0; k < ns; k++) {
                if (_PyIR_SpanElement(wp, h, k) == reg) {
                    moved_to = _PyIR_SpanElement(wp, h, (k + 1) % ns);
                    break;
                }
            }
            if (moved_to >= 0) {
                st->items[i].reg = (uint16_t)moved_to;
            }
            continue;
        }
        int overwritten = 0;
        for (int k = 0; k < nd; k++) {
            int dst = _PyIR_SpanElement(wp, h, k);
            int src = _PyIR_SpanElement(wp, h, nd + k);
            if (src == reg && moved_to < 0) {
                moved_to = dst;
            }
            if (dst == reg) {
                overwritten = 1;
            }
        }
        if (moved_to >= 0) {
            st->items[i].reg = (uint16_t)moved_to;
        }
        else if (overwritten || (!is_copy && _PyIR_MoveReads(wp, reg))) {
            st->ambiguous = 1;
            st->count = 0;
            return;
        }
    }
}

static void
scope_apply_recipe_unwind(ScopeState *st, const _PyRegCfg *cfg,
                          const _PyRegOp *op, int nfixed, int handler_blk)
{
    if (st->ambiguous || st->count == 0) {
        return;
    }
    int floor = nfixed + _PyRegCfg_HandlerBase(cfg, handler_blk);
    const _PyRegOpCold *cold = _PyRegCfg_OpCold(cfg, op);
    const int *src = &cfg->operands[op->in + op->nread + op->nimplicit
                                    - op->nrecipe];
    uint8_t out_n = 0;
    for (int i = 0; i < st->count; i++) {
        int reg = st->items[i].reg;
        int new_reg = reg;
        if (op->nrecipe > 0) {
            int moved = -1;
            int overwritten = 0;
            for (int q = 0; q < op->nrecipe; q++) {
                int from, home;
                if (op->flags & _PyReg_SLOT_RECIPE) {
                    from = cfg->operands[cold->recipe + 2 * q];
                    home = cfg->operands[cold->recipe + 2 * q + 1];
                }
                else {
                    from = _PyRegCfg_Slot(cfg, src[q]);
                    home = _PyRegCfg_Slot(
                        cfg, _PyReg_CANON(cfg, cfg->operands[cold->recipe + q]));
                }
                if (from == home) {
                    continue;
                }
                if (from == reg && moved < 0) {
                    moved = home;
                }
                if (home == reg) {
                    overwritten = 1;
                }
            }
            if (moved >= 0) {
                new_reg = moved;
            }
            else if (overwritten) {
                new_reg = -1;
            }
        }
        if (new_reg >= nfixed && new_reg < floor) {
            st->items[out_n++] = (ScopeActive){
                .sid = st->items[i].sid,
                .reg = (uint16_t)new_reg,
            };
        }
    }
    st->count = out_n;
}

static void
scope_step_normal(ScopeState *st, const _PyIRWord *wp, int edge,
                  const ScopeSaveInfo *saves, int nsaves,
                  int nfixed, int nslots, uint32_t word_idx)
{
    if (st->ambiguous) {
        return;
    }
    _PyIRWord word = *wp;
    if (_PyIR_IsMoveWord(word)) {
        scope_apply_move(st, wp);
        return;
    }
    int h = IR_HANDLER(word);
    if (h == ROP_HANDLER_LocalWrite_Restore) {
        uint16_t local = (uint16_t)IR_A(word);
        uint16_t val_slot = (uint16_t)IR_B(word);
        for (int i = st->count - 1; i >= 0; i--) {
            if (st->items[i].reg == val_slot) {
                if (saves[st->items[i].sid].local != local) {
                    st->ambiguous = 1;
                    st->count = 0;
                    return;
                }
                for (int j = i + 1; j < st->count; j++) {
                    if (saves[st->items[j].sid].local == local) {
                        st->ambiguous = 1;
                        st->count = 0;
                        return;
                    }
                }
                for (int j = i; j + 1 < st->count; j++) {
                    st->items[j] = st->items[j + 1];
                }
                st->count--;
                break;
            }
        }
    }
    if (st->count > 0) {
        _PyIRHomes view;
        _PyIR_WordHomes(word, &view);
        int is_span = (view.fmt->operands == _PyIR_OPERANDS_SPANS);
        int nspans = is_span ? _PyIR_SpanCountFields(view.fmt) : 0;
        for (int i = 0; i < st->count; i++) {
            int reg = st->items[i].reg;
            int after = _PyIR_HomeAfter(&view, edge, reg);
            int clobbered = _PyIR_ReadsHome(wp, reg) ||
                            (after >= 0 && after != _PyIR_HOME_PRESERVE);
            for (int k = 0; !clobbered && k < nspans; k++) {
                int first, is_source;
                int count = _PyIR_SpanBoundsForHandle(wp, h,
                                                      _PyIR_SpanHandle(k),
                                                      &first, &is_source);
                if (!is_source) {
                    for (int q = 0; q < count; q++) {
                        if (_PyIR_SpanElement(wp, h, first + q) == reg) {
                            clobbered = 1;
                            break;
                        }
                    }
                }
            }
            if (clobbered) {
                st->ambiguous = 1;
                st->count = 0;
                return;
            }
        }
    }
    if (h == ROP_HANDLER_SaveLocal_Take) {
        int sid = scope_find_save(saves, nsaves, word_idx);
        if (sid < 0 || saves[sid].dst_slot < nfixed ||
            saves[sid].dst_slot >= nslots ||
            st->count >= SCOPE_MAX_ACTIVE)
        {
            st->ambiguous = 1;
            st->count = 0;
            return;
        }
        for (int i = 0; i < st->count; i++) {
            if (st->items[i].sid == (uint16_t)sid) {
                st->ambiguous = 1;
                st->count = 0;
                return;
            }
        }
        st->items[st->count++] = (ScopeActive){
            .sid = (uint16_t)sid,
            .reg = saves[sid].dst_slot,
        };
    }
}

static int
scope_push(_PyIRScope **arr, uint32_t *len, uint32_t *cap, _PyIRScope sc)
{
    if (*len >= *cap) {
        uint32_t ncap = *cap ? *cap * 2 : 8;
        if (ncap < *len + 1) {
            PyErr_NoMemory();
            return ERROR;
        }
        _PyIRScope *p = PyMem_Realloc(*arr, (size_t)ncap * sizeof(_PyIRScope));
        if (p == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        *arr = p;
        *cap = ncap;
    }
    (*arr)[(*len)++] = sc;
    return SUCCESS;
}

static void
scope_run_worklist(const _PyRegCfg *cfg, const _PyIRWord *words,
                   const ScopeSaveInfo *saves, int nsaves,
                   int nfixed, int nslots, ScopeState *block_in,
                   int *worklist, uint8_t *in_wl, int wl_cap)
{
    /* Strictly O(B + E) worklist fixpoint: each block changes at most twice
     * (unreached -> exact -> ambiguous). */
    int wl_head = 0, wl_tail = 0;
    block_in[0].reached = 1;
    worklist[wl_tail++] = 0;
    in_wl[0] = 1;
    while (wl_head != wl_tail) {
        int b = worklist[wl_head];
        wl_head = (wl_head + 1) % wl_cap;
        in_wl[b] = 0;
        const _PyRegBlock *blk = &cfg->blocks[b];
        ScopeState cur = block_in[b];
        int fell_through = 1;
        for (int i = blk->start; i < blk->end; i++) {
            const _PyRegOp *op = &cfg->ops[i];
            if (op->nwords == 0) {
                if ((op->flags & _PyReg_SOURCE_ORIGIN) &&
                    (op->opcode == NOP || (op->flags & _PyReg_ELIDED_NOP)) &&
                    op->except >= 0 && op->except < cfg->nblocks)
                {
                    ScopeState err = cur;
                    scope_apply_recipe_unwind(&err, cfg, op, nfixed, op->except);
                    if (scope_state_join(&block_in[op->except], &err) &&
                        !in_wl[op->except])
                    {
                        worklist[wl_tail] = op->except;
                        wl_tail = (wl_tail + 1) % wl_cap;
                        in_wl[op->except] = 1;
                    }
                }
                continue;
            }
            const _PyIRWord *wp = &words[op->word];
            int fam = _PyIR_HandlerFamily[IR_HANDLER(*wp)];
            if (op->except >= 0 && op->except < cfg->nblocks &&
                fam != IR_FAMILY_ExceptEnter &&
                fam != IR_FAMILY_ExceptLeave &&
                fam != IR_FAMILY_LocalWrite &&
                fam != IR_FAMILY_SaveLocal)
            {
                ScopeState err = cur;
                scope_apply_recipe_unwind(&err, cfg, op, nfixed, op->except);
                if (scope_state_join(&block_in[op->except], &err) &&
                    !in_wl[op->except])
                {
                    worklist[wl_tail] = op->except;
                    wl_tail = (wl_tail + 1) % wl_cap;
                    in_wl[op->except] = 1;
                }
            }
            int jumps = _PyRegCfg_OpJumps(op);
            int ends = _PyRegOp_EndsFlow(op->opcode) ||
                (jumps && (_PyIR_FormatOf(op->handler)->flags & _PyIR_JUMP_ALWAYS));
            if (jumps && op->target >= 0 && op->target < cfg->nblocks) {
                ScopeState tgt = cur;
                scope_step_normal(&tgt, wp, ends ? 0 : 1, saves, nsaves,
                                  nfixed, nslots, (uint32_t)op->word);
                if (scope_state_join(&block_in[op->target], &tgt) &&
                    !in_wl[op->target])
                {
                    worklist[wl_tail] = op->target;
                    wl_tail = (wl_tail + 1) % wl_cap;
                    in_wl[op->target] = 1;
                }
            }
            if (ends) {
                fell_through = 0;
                break;
            }
            scope_step_normal(&cur, wp, 0, saves, nsaves,
                              nfixed, nslots, (uint32_t)op->word);
        }
        if (fell_through && blk->falls_through && b + 1 < cfg->nblocks) {
            if (scope_state_join(&block_in[b + 1], &cur) && !in_wl[b + 1]) {
                worklist[wl_tail] = b + 1;
                wl_tail = (wl_tail + 1) % wl_cap;
                in_wl[b + 1] = 1;
            }
        }
    }
}

static int
scope_emit_fragments(const _PyRegCfg *cfg, const _PyIRWord *words, int nwords,
                     const ScopeSaveInfo *saves, int nsaves,
                     int nfixed, int nslots, const ScopeState *block_in,
                     _PyIRScope **out_scopes, uint32_t *out_nscopes)
{
    _PyIRScope *scopes = NULL;
    uint32_t nscopes = 0, ascopes = 0;
    uint16_t open_idx[SCOPE_MAX_ACTIVE];
    uint16_t open_sid[SCOPE_MAX_ACTIVE];
    for (int d = 0; d < SCOPE_MAX_ACTIVE; d++) {
        open_idx[d] = _PyIR_NO_SCOPE;
        open_sid[d] = 0;
    }
    uint16_t open_ambig = _PyIR_NO_SCOPE;
    int overflow = 0;
    for (int b = 0; b < cfg->nblocks && !overflow; b++) {
        const _PyRegBlock *blk = &cfg->blocks[b];
        if (!block_in[b].reached) {
            continue;
        }
        uint8_t cflag = blk->is_handler ? _PyIR_SCOPE_F_CLEANUP : 0;
        ScopeState cur = block_in[b];
        for (int i = blk->start; i < blk->end; i++) {
            const _PyRegOp *op = &cfg->ops[i];
            if (op->nwords == 0) {
                continue;
            }
            uint32_t w_start = (uint32_t)op->word;
            uint32_t w_end = w_start + (uint32_t)op->nwords;
            if (cur.ambiguous) {
                for (int d = 0; d < SCOPE_MAX_ACTIVE; d++) {
                    open_idx[d] = _PyIR_NO_SCOPE;
                }
                if (open_ambig != _PyIR_NO_SCOPE &&
                    scopes[open_ambig].end_word == w_start)
                {
                    scopes[open_ambig].end_word = w_end;
                }
                else {
                    if (nscopes >= _PyIR_NO_SCOPE) {
                        overflow = 1;
                        break;
                    }
                    open_ambig = (uint16_t)nscopes;
                    if (scope_push(&scopes, &nscopes, &ascopes, (_PyIRScope){
                            .start_word = w_start,
                            .end_word = w_end,
                            .parent = _PyIR_NO_SCOPE,
                            .kind = _PyIR_SCOPE_SAVE_LOCAL,
                            .flags = _PyIR_SCOPE_F_AMBIGUOUS,
                        }) < 0)
                    {
                        PyMem_Free(scopes);
                        return ERROR;
                    }
                }
            }
            else {
                open_ambig = _PyIR_NO_SCOPE;
                int match = 0;
                while (match < cur.count && open_idx[match] != _PyIR_NO_SCOPE) {
                    const _PyIRScope *prev = &scopes[open_idx[match]];
                    if (prev->end_word != w_start ||
                        open_sid[match] != cur.items[match].sid ||
                        prev->save_reg != cur.items[match].reg ||
                        prev->flags != cflag)
                    {
                        break;
                    }
                    match++;
                }
                for (int d = match; d < SCOPE_MAX_ACTIVE; d++) {
                    open_idx[d] = _PyIR_NO_SCOPE;
                }
                for (int d = 0; d < match; d++) {
                    scopes[open_idx[d]].end_word = w_end;
                }
                for (int d = match; d < cur.count; d++) {
                    if (nscopes >= _PyIR_NO_SCOPE) {
                        overflow = 1;
                        break;
                    }
                    uint16_t idx = (uint16_t)nscopes;
                    uint16_t parent = (d == 0) ? _PyIR_NO_SCOPE : open_idx[d - 1];
                    if (scope_push(&scopes, &nscopes, &ascopes, (_PyIRScope){
                            .start_word = w_start,
                            .end_word = w_end,
                            .parent = parent,
                            .local_slot = saves[cur.items[d].sid].local,
                            .save_reg = cur.items[d].reg,
                            .kind = _PyIR_SCOPE_SAVE_LOCAL,
                            .flags = cflag,
                        }) < 0)
                    {
                        PyMem_Free(scopes);
                        return ERROR;
                    }
                    open_idx[d] = idx;
                    open_sid[d] = cur.items[d].sid;
                }
                if (overflow) {
                    break;
                }
            }
            int jumps = _PyRegCfg_OpJumps(op);
            int ends = _PyRegOp_EndsFlow(op->opcode) ||
                (jumps && (_PyIR_FormatOf(op->handler)->flags & _PyIR_JUMP_ALWAYS));
            if (ends) {
                break;
            }
            scope_step_normal(&cur, &words[op->word], 0, saves, nsaves,
                              nfixed, nslots, w_start);
        }
    }
    if (overflow) {
        nscopes = 0;
        if (scope_push(&scopes, &nscopes, &ascopes, (_PyIRScope){
                .start_word = 0,
                .end_word = (uint32_t)nwords,
                .parent = _PyIR_NO_SCOPE,
                .kind = _PyIR_SCOPE_SAVE_LOCAL,
                .flags = _PyIR_SCOPE_F_AMBIGUOUS,
            }) < 0)
        {
            PyMem_Free(scopes);
            return ERROR;
        }
    }
    *out_scopes = scopes;
    *out_nscopes = nscopes;
    return SUCCESS;
}

int
_PyRegCfg_BuildScopes(const _PyRegCfg *cfg, const _PyIRWord *words,
                      int nwords, int nfixed, int nslots,
                      _PyIRScope **out_scopes, uint32_t *out_nscopes)
{
    *out_scopes = NULL;
    *out_nscopes = 0;
    if (!cfg->has_save_local || cfg->nblocks <= 0 || nwords <= 0) {
        return SUCCESS;
    }
    int nsaves = 0;
    for (int b = 0; b < cfg->nblocks; b++) {
        const _PyRegBlock *blk = &cfg->blocks[b];
        for (int i = blk->start; i < blk->end; i++) {
            const _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == ROP_OP_SaveLocal_Take && op->nwords > 0) {
                nsaves++;
            }
        }
    }
    if (nsaves == 0) {
        return SUCCESS;
    }
    if (nsaves >= _PyIR_NO_SCOPE) {
        _PyIRScope *amb = PyMem_Malloc(sizeof(_PyIRScope));
        if (amb == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        amb[0] = (_PyIRScope){
            .start_word = 0,
            .end_word = (uint32_t)nwords,
            .parent = _PyIR_NO_SCOPE,
            .kind = _PyIR_SCOPE_SAVE_LOCAL,
            .flags = _PyIR_SCOPE_F_AMBIGUOUS,
        };
        *out_scopes = amb;
        *out_nscopes = 1;
        return SUCCESS;
    }
    ScopeSaveInfo *saves = PyMem_Malloc((size_t)nsaves * sizeof(ScopeSaveInfo));
    ScopeState *block_in = PyMem_Calloc((size_t)cfg->nblocks, sizeof(ScopeState));
    int wl_cap = cfg->nblocks + 1;
    int *worklist = PyMem_Malloc((size_t)wl_cap * sizeof(int));
    uint8_t *in_wl = PyMem_Calloc((size_t)cfg->nblocks, 1);
    if (saves == NULL || block_in == NULL || worklist == NULL || in_wl == NULL) {
        PyErr_NoMemory();
        PyMem_Free(saves);
        PyMem_Free(block_in);
        PyMem_Free(worklist);
        PyMem_Free(in_wl);
        return ERROR;
    }
    int si = 0;
    for (int b = 0; b < cfg->nblocks; b++) {
        const _PyRegBlock *blk = &cfg->blocks[b];
        for (int i = blk->start; i < blk->end; i++) {
            const _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == ROP_OP_SaveLocal_Take && op->nwords > 0) {
                _PyIRWord w = words[op->word];
                saves[si++] = (ScopeSaveInfo){
                    .word = (uint32_t)op->word,
                    .local = (uint16_t)IR_B(w),
                    .dst_slot = (uint16_t)IR_A(w),
                };
            }
        }
    }
    scope_run_worklist(cfg, words, saves, nsaves, nfixed, nslots,
                       block_in, worklist, in_wl, wl_cap);
    int res = scope_emit_fragments(cfg, words, nwords, saves, nsaves,
                                   nfixed, nslots, block_in,
                                   out_scopes, out_nscopes);
    PyMem_Free(saves);
    PyMem_Free(block_in);
    PyMem_Free(worklist);
    PyMem_Free(in_wl);
    return res;
}
