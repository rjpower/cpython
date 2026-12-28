/*
 * Per-opcode stack-to-register translation rules (_PyRegCfg_Rules[]) invoked
 * by the translation engine in Python/regcfg/translate.c.
 *
 * Each rule consumes value identities from _PyRegTr's abstract stack, emits
 * register ops naming them, and pushes the identities it produces while keeping
 * stack identities unique so edges, call windows, and retirements see each
 * owner once. Block discovery and TestBranch fusion live in translate.c.
 */

#include "Python.h"

#include "pycore_bitutils.h"          // _Py_popcount32()
#include "pycore_intrinsics.h"        // MAX_INTRINSIC_1
#include "pycore_ir.h"                // _PyIR_PURE
#include "pycore_jit_config.h"        // _PyJIT_OFF
#include "pycore_opcode_utils.h"
#include "pycore_pystate.h"           // _PyInterpreterState_GET()
#include "pycore_regcfg.h"
#include "pycore_rop_externs_frame.h" // _PyROP_INTRINSIC_UNPACK_STAGE
#include "pycore_rop_metadata.h"      // ROP_OP_*

#include "internal.h"

/* COPY n pushes a second use of the value n - 1 below the top.  One owner
 * covers both uses where that is proved; a second owner exists only where
 * two consumers each spend the value.  The rule takes the first of these
 * that applies:
 *
 *   1. The value is a read of local x on the COPY's line, and no op since
 *      that read may change x (a write to it, or code that may rebind it
 *      through frame.f_locals, or a line start, where a trace function
 *      may).  The copy is a second read of x, and x owns the
 *      value for both uses.  CopyProp folds that read into its reader's
 *      field, which borrows x in place, under the same proof carried on to
 *      the reader; where it cannot, the read stays a LocalRead word.
 *   2. The value is a constant that an op of this region loaded.  The copy
 *      is the same Const op again, which yields the same object.
 *   3. Otherwise a Move.Copy into a fresh register: the second owner.  It
 *      is provisional.  Where one owner turns out to cover both uses (the
 *      copy is spent, and the original is left to the unwinder at a raise
 *      with nothing reading it in between), collapse_unwound() merges the
 *      two and the Move.Copy goes.
 *
 * In every case the stack never holds one identity at two positions, so
 * edges, recipes, windows and retirements see each owner once. */

static int read_local(_PyRegTr *t, const _PyRegOp *src, int local,
                      int cfg_op);

/* Whether op may change the binding of local x: write, clear or vacate it,
 * or run code that may rebind it through frame.f_locals (the rule of
 * CopyProp and of check_folded_load()) */
static int
may_change_local(const _PyRegCfg *cfg, const _PyRegOp *op, int x)
{
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
    int role = _PyStack_OpargRole(fmt);
    return _PyRegOp_WritesLocal(cfg, op, x)
        || (op->oparg == x
            && (op->opcode == ROP_OP_SaveLocal_Take
                || role == _PyIR_ROLE_LOCAL_OUT
                || role == _PyIR_ROLE_LOCAL_CLEAR
                || role == _PyIR_ROLE_LOCAL_MOVE))
        || _PyStack_MayRunPython(fmt, op->dst >= 0);
}

/* The local whose binding identity v still is when src runs: v was read
 * from it in this region and nothing since may have changed it; else -1.
 * Like CopyProp, it also asks that no line starts in between, where a
 * trace function could rebind the local through frame.f_locals. */
static int
stable_local(const _PyRegTr *t, int v, const _PyRegOp *src)
{
    const _PyRegCfg *cfg = t->cfg;
    if (v < _PyReg_FRESH0(cfg)) {
        return -1;
    }
    int p = t->def[v - _PyReg_FRESH0(cfg)];
    if (p < t->region_op || p >= t->nops) {
        return -1;
    }
    const _PyRegOp *read = &t->ops[p];
    if ((read->opcode != ROP_OP_LocalRead_Bound &&
         read->opcode != ROP_OP_LocalRead_Checked) ||
        read->nout != 1 || _PyReg_OUT(cfg, read)[0] != v)
    {
        return -1;
    }
    int x = read->oparg;
    int read_lineno = t->op_cold[p].loc.lineno;
    if (_PyRegTr_SrcCold(t, src)->loc.lineno != read_lineno) {
        return -1;
    }
    for (int i = p + 1; i < t->nops; i++) {
        const _PyRegOp *op = &t->ops[i];
        if (op->opcode != _PyReg_DEAD &&
            (t->op_cold[i].loc.lineno != read_lineno || may_change_local(t->cfg, op, x)))
        {
            return -1;
        }
    }
    return x;
}

/* The Const op of this region that defined identity v, or NULL */
static const _PyRegOp *
const_producer(const _PyRegTr *t, int v)
{
    const _PyRegCfg *cfg = t->cfg;
    if (v < _PyReg_FRESH0(cfg)) {
        return NULL;
    }
    int p = t->def[v - _PyReg_FRESH0(cfg)];
    if (p < t->region_op || p >= t->nops) {
        return NULL;
    }
    const _PyRegOp *op = &t->ops[p];
    switch (op->opcode) {
        case ROP_OP_Const_Pool:
        case ROP_OP_Const_Small:
        case ROP_OP_Const_Common:
            break;
        default:
            return NULL;
    }
    return op->nout == 1 && _PyReg_OUT(cfg, op)[0] == v ? op : NULL;
}

static int
rule_copy(_PyRegTr *t, const _PyRegOp *src)
{
    int n = src->oparg;
    if (n < 1 || n > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int v = t->stack[t->sp - n];
    if (v < 0) {
        /* Materialize before copying so every staging-list slot has a single
         * unique owner and can be transferred out cleanly on first read. */
        RETURN_IF_ERROR(_PyRegTr_MaterializePos(t, src, t->sp - n));
        v = t->stack[t->sp - n];
    }
    int x = stable_local(t, v, src);
    if (x >= 0) {
        return read_local(t, src, x, ROP_SELECT_LocalRead_bound);
    }
    const _PyRegOp *k = const_producer(t, v);
    if (k != NULL) {
        int opcode = k->opcode, oparg = k->oparg;
        int dst;
        _PyRegOp *op;
        RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
        RETURN_IF_ERROR(_PyRegTr_Emit(t, src, opcode, NULL, 0, &dst, 1, &op));
        op->oparg = oparg;
        return _PyRegTr_Push(t, dst);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_EmitTaking(t, src, ROP_SELECT_Move_copy,
                                        &v, 1, 0, &dst, 1, &op));
    op->oparg = 0;
    RETURN_IF_ERROR(_PyRegCfg_Grow((void **)&t->copies, &t->acopies, t->ncopies + 1,
                         sizeof(int)));
    t->copies[t->ncopies++] = (int)(op - t->ops);
    return _PyRegTr_Push(t, dst);
}

/* NOP runs nothing.  It stays a source-only op: the assembler gives it a
 * position record and its line event, and no word. */
static int
rule_nop(_PyRegTr *t, const _PyRegOp *src)
{
    return _PyRegTr_Emit(t, src, NOP, NULL, 0, NULL, 0, NULL);
}

/* SWAP n exchanges the identities at the top and n - 1 below it.  No word
 * runs; a NOP keeps its origin for the source map and line events. */
static int
rule_swap(_PyRegTr *t, const _PyRegOp *src)
{
    int n = src->oparg;
    if (n < 2 || n > t->sp) {
        PyErr_Format(PyExc_SystemError, "stack underflow at line %d",
                     _PyRegTr_SrcCold(t, src)->loc.lineno);
        return ERROR;
    }
    int top = t->stack[t->sp - 1];
    t->stack[t->sp - 1] = t->stack[t->sp - n];
    t->stack[t->sp - n] = top;
    t->permuted = 1;
    return _PyRegTr_Emit(t, src, NOP, NULL, 0, NULL, 0, NULL);
}

/* POP_TOP removes a use of the value on top and owes its release.  It
 * runs no instruction of its own: the rule discharges the obligation at
 * once, the first way that applies.
 *
 *   1. Nothing to release.  The producer only makes the value (a local
 *      read, a constant, a second owner, a pure op over locals), takes no
 *      temporary, and nothing else read the value: the producer goes too.
 *      It must share the POP_TOP's line and handler, so no line event goes.
 *   2. The producer absorbs it: an op that may discard its result
 *      (_PyStack_DISCARDS), which nothing else read, and whose result is
 *      guaranteed to be an uncounted/immortal value (never a heap object
 *      whose finalization or reference-cycle lifetime would be delayed in
 *      the frame's discard slot) writes it to the discard slot
 *      (_PyReg_DISCARD).
 *   3. A retirement: Retire.Close of the value, which closes it and may run
 *      Python.  A retirement right after another on the same line and
 *      under the same handler joins it: one word closes both, in pop
 *      order.  An edge's Move set that follows takes it in (bind_edge()).
 *
 * The obligation never waits past the POP_TOP's own op, so every value is
 * released where it was, or in the next word with no op between: a raise,
 * a call, a yield or a join never sees it pending.  A POP_TOP that left no
 * word of its own stays a source-only op, for its line and offset. */

/* Whether the op only makes its one value, so that dropping both is
 * unobservable */
static int
only_makes_value(const _PyRegCfg *cfg, const _PyRegOp *p)
{
    switch (p->opcode) {
        case ROP_OP_LocalRead_Bound:
        case ROP_OP_Const_Pool:
        case ROP_OP_Const_Small:
        case ROP_OP_Const_Common:
        case ROP_OP_Move_Copy:
            break;
        default: {
            const _PyStackFormat *fmt = _PyRegCfg_FormatOf(p->opcode);
            if (!(fmt->effects & _PyIR_PURE) ||
                (fmt->effects & (_PyIR_RAISES | _PyIR_ESCAPES)))
            {
                return 0;
            }
        }
    }
    // It takes no temporary: its taken inputs are locals, which it borrows
    const int *in = _PyReg_IN(cfg, p);
    for (int k = p->nread - p->npop; k < p->nread; k++) {
        if (in[k] >= cfg->nlocalsplus) {
            return 0;
        }
    }
    return 1;
}

/* The op in this region that made v, its only output, if no later op reads
 * v; else NULL */
static _PyRegOp *
sole_producer(_PyRegTr *t, int v)
{
    _PyRegCfg *cfg = t->cfg;
    if (v < _PyReg_FRESH0(cfg)) {
        return NULL;
    }
    int p = t->def[v - _PyReg_FRESH0(cfg)];
    if (p < t->region_op || p >= t->nops) {
        return NULL;
    }
    _PyRegOp *prod = &t->ops[p];
    if (prod->opcode == _PyReg_DEAD || prod->nout != 1 ||
        _PyReg_OUT(cfg, prod)[0] != v || prod->dst >= 0 ||
        (prod->flags & (_PyReg_MOVES | _PyReg_DISCARD)))
    {
        return NULL;
    }
    for (int i = p + 1; i < t->nops; i++) {
        const _PyRegOp *op = &t->ops[i];
        const int *in = _PyReg_IN(cfg, op);
        for (int k = 0; k < op->nread + op->nimplicit; k++) {
            if (in[k] == v) {
                return NULL;
            }
        }
    }
    // v is on top; no position below holds it too
    for (int k = 0; k < t->sp - 1; k++) {
        if (t->stack[k] == v) {
            return NULL;
        }
    }
    return prod;
}

/* The retirement that the op being translated may join: the last op of the
 * block, past source-only ops, if it is a Retire.Close on src's line under
 * src's handler */
static _PyRegOp *
joinable_retire(_PyRegTr *t, const _PyRegOp *src)
{
    int src_lineno = _PyRegTr_SrcCold(t, src)->loc.lineno;
    for (int i = t->nops - 1; i >= t->block_op; i--) {
        _PyRegOp *op = &t->ops[i];
        if (t->op_cold[i].loc.lineno != src_lineno || op->except != src->except) {
            return NULL;
        }
        if (op->opcode == ROP_OP_Retire_Close) {
            return op->nout == 0 ? op : NULL;
        }
        if (op->opcode != NOP || op->nread != 0 || op->nout != 0) {
            return NULL;
        }
    }
    return NULL;
}

/* Retirement op also closes v, after its other sources */
static int
retire_also(_PyRegTr *t, _PyRegOp *op, int v)
{
    _PyRegCfg *cfg = t->cfg;
    int n = op->nread + op->nimplicit;
    int in;
    RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, n + 1, &in));
    int *old = &cfg->operands[op->in];
    int *new = &cfg->operands[in];
    memcpy(new, old, op->nread * sizeof(int));
    new[op->nread] = v;
    memcpy(new + op->nread + 1, old + op->nread, op->nimplicit * sizeof(int));
    op->in = in;
    op->nread++;
    op->npop++;
    _PyRegTr_NoteOp(t, op);
    return SUCCESS;
}

/* The module that the last IMPORT_FROM of a statement reads is popped
 * after it (`from m import a, b` and `import p.q as r`).  If the last op of
 * this block that reads v is an ImportFrom.From of v, the read spends the
 * module and no retirement follows.  No op between may need v at its
 * handler (v at or above its base), and the read may not carry v in its own
 * recipe, so that v is dead when the read has run. */
static int
spend_import_module(_PyRegTr *t, int v)
{
    _PyRegCfg *cfg = t->cfg;
    int pos = t->sp - 1;
    for (int i = t->nops - 1; i >= t->block_op; i--) {
        _PyRegOp *op = &t->ops[i];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        const int *in = _PyReg_IN(cfg, op);
        int reads = 0;
        for (int k = 0; k < op->nread + op->nimplicit; k++) {
            reads |= in[k] == v;
        }
        if (!reads) {
            if (op->except >= 0 && _PyRegCfg_HandlerBase(cfg, op->except) > pos) {
                return 0;
            }
            continue;
        }
        if (op->opcode != ROP_OP_ImportFrom_From || op->nread != 1 ||
            in[0] != v || op->nimplicit != 0)
        {
            return 0;
        }
        if (op->except >= 0 && _PyRegCfg_HandlerBase(cfg, op->except) > pos) {
            return 0;
        }
        op->opcode = ROP_OP_ImportFrom_FromLast;
        op->npop = 1;
        return 1;
    }
    return 0;
}

/* Whether an opcode's sole result is guaranteed to be an uncounted or
 * immortal value (so parking it in the frame's discard slot can never delay
 * a finalizer or pin a reference cycle). */
static int
result_is_always_uncounted(int opcode)
{
    switch (opcode) {
        case RETURN_GENERATOR:
        case ROP_OP_ExceptMatch_Match:
        case ROP_OP_Identity_Test:
        case ROP_OP_Contains_Generic:
        case ROP_OP_Truth_Generic:
        case ROP_OP_Pattern_Flag:
        case PUSH_NULL:
        case ROP_OP_Const_Small:
        case ROP_OP_Const_Common:
            return 1;
        default:
            return 0;
    }
}

static int
rule_pop_top(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int v = t->stack[t->sp - 1];
    if (v < 0) {
        return _PyRegTr_PopLazy(t, src);
    }
    _PyRegOp *prod = sole_producer(t, v);
    _PyRegOp *retire = NULL;
    int emitted = NOP;  // a CFG op number: NOP or the tagged Retire.Close
    int src_lineno = _PyRegTr_SrcCold(t, src)->loc.lineno;
    _Py_SourceLocation dead_loc = NO_LOCATION;
    uint32_t dead_src_flag = 0;
    int has_dead = 0;
    if (prod != NULL && _PyRegTr_OpCold(t, prod)->loc.lineno == src_lineno &&
        prod->except == src->except && only_makes_value(t->cfg, prod))
    {
        prod->opcode = _PyReg_DEAD;
        dead_loc = _PyRegTr_OpCold(t, prod)->loc;
        dead_src_flag = prod->flags & _PyReg_SOURCE_ORIGIN;
        has_dead = 1;
    }
    else if (prod != NULL &&
             (_PyRegCfg_FormatOf(prod->opcode)->flags & _PyStack_DISCARDS) &&
             result_is_always_uncounted(prod->opcode))
    {
        prod->flags |= _PyReg_DISCARD;
    }
    else if (prod == NULL && spend_import_module(t, v)) {
        // The read of the module spent it: only the origin remains
    }
    else if ((retire = joinable_retire(t, src)) != NULL) {
        RETURN_IF_ERROR(retire_also(t, retire, v));
    }
    else {
        emitted = ROP_OP_Retire_Close;
    }
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, emitted, &v,
                                  emitted == NOP ? 0 : 1, NULL, 0, &op));
    if (has_dead) {
        // The source-only op stands for both, with the producer's span
        _PyRegTr_OpCold(t, op)->loc = dead_loc;
        op->flags |= dead_src_flag;
    }
    return _PyRegTr_Pop(t, 1, NULL);
}

/* LOAD_ATTR is the GetAttr family, or GetMethod when oparg's low bit asks
 * for a method.  The rule names its operands: the receiver is the one use;
 * GetAttr defines dst, GetMethod the callable and then self, pushed in the
 * order the stack held them, so the legacy CALL finds them as its window.
 * Every site starts under the family's Generic arm, which adapts it. */
static int
rule_load_attr(_PyRegTr *t, const _PyRegOp *src)
{
    // The family's name operand is the index into co_names; the stack op's
    // oparg carries the method flag below it
    int name = src->oparg >> 1;
    _PyRegOp *op;
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int obj = t->stack[t->sp - 1];
    if (!(src->oparg & 1)) {
        int dst;
        RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
        RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_GetAttr_Generic,
                                      &obj, 1, &dst, 1, &op));
        op->oparg = name;
        RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
        return _PyRegTr_Push(t, dst);
    }
    int defs[2];
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[0]));
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[1]));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_GetMethod_Generic,
                                  &obj, 1, defs, 2, &op));
    op->oparg = name;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    RETURN_IF_ERROR(_PyRegTr_Push(t, defs[0]));
    return _PyRegTr_Push(t, defs[1]);
}

/* LOAD_GLOBAL is the GlobalRead family (Python/register_ops/names.rop).  The
 * name is oparg >> 1.  The low bit asks for the NULL that a call takes as its
 * absent self; it is not a value of the family, so the rule pushes a PUSH_NULL
 * after the result, as the stack held them.  ElideNull gives it no word. */
static int
rule_load_global(_PyRegTr *t, const _PyRegOp *src)
{
    int dst;
    _PyRegOp *op;
    int name = src->oparg >> 1;
    int cfg_op = name > IR_FIELD_MAX
        ? ROP_SELECT_NamespaceRead_global_read_scope
        : ROP_OP_GlobalRead_Generic;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op,
                                  NULL, 0, &dst, 1, &op));
    op->oparg = name;
    RETURN_IF_ERROR(_PyRegTr_Push(t, dst));
    if (!(src->oparg & 1)) {
        return SUCCESS;
    }
    _PyRegOp null = *src;
    null.opcode = PUSH_NULL;
    null.oparg = 0;
    RETURN_IF_ERROR(_PyRegTr_Stack(t, &null));
    t->op_cold[t->nops - 1].loc = _PyRegTr_SrcCold(t, src)->loc;
    return SUCCESS;
}

/* BINARY_OP.  The selector routes to a family; this is the one place that
 * does.  Addition is the Add family (Python/register_ops/add.rop) and
 * subscription the GetItem family (items.rop); every other operation is the
 * Binary family (numeric.rop), which takes the selector as its op operand.
 * The register instruction is the family's Generic arm, with the operands in
 * their declared order (x and y, or obj and key) in and dst out.  The word
 * starts on that arm, which installs the arm the operands call for. */
static int
rule_binary_op(_PyRegTr *t, const _PyRegOp *src)
{
    if (src->oparg < 0 || src->oparg > NB_OPARG_LAST) {
        PyErr_SetString(PyExc_SystemError, "invalid BINARY_OP selector");
        return ERROR;
    }
    int cfg_op = src->oparg == NB_ADD ? ROP_OP_Add_Generic
        : src->oparg == NB_SUBSCR ? ROP_OP_GetItem_Generic
        : ROP_OP_Binary_Generic;
    if (t->sp < 2) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op,
                                  &t->stack[t->sp - 2], 2, &dst, 1, &op));
    op->oparg = cfg_op == ROP_OP_Binary_Generic ? src->oparg : 0;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 2, NULL));
    return _PyRegTr_Push(t, dst);
}

/* UNARY_NEGATIVE and UNARY_INVERT, and the intrinsic that is unary plus,
 * are the Unary family (numeric.rop); the operation is its op operand. */
static int
emit_unary(_PyRegTr *t, const _PyRegOp *src, int op_kind)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Unary_Generic,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    op->oparg = op_kind;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

static int
rule_unary(_PyRegTr *t, const _PyRegOp *src)
{
    return emit_unary(t, src, src->opcode == UNARY_NEGATIVE ? ROP_UNARYOP_NEGATIVE
                                                            : ROP_UNARYOP_INVERT);
}

/* The item and slice stack ops (Python/register_ops/items.rop).  The uses
 * are named in the family's operand order, which is not always the stack's:
 * the stored value is below the container.  Each word starts on the
 * family's Generic arm. */
static int
item_op(_PyRegTr *t, const _PyRegOp *src, int cfg_op, const int *depth,
        int nuses, int has_dst)
{
    if (t->sp < nuses) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int uses[4];
    for (int i = 0; i < nuses; i++) {
        uses[i] = t->stack[t->sp - depth[i]];
    }
    int dst = -1;
    if (has_dst) {
        RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    }
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, uses, nuses,
                                  has_dst ? &dst : NULL, has_dst, NULL));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, nuses, NULL));
    return has_dst ? _PyRegTr_Push(t, dst) : SUCCESS;
}

/* STORE_SUBSCR: value, container, key (top) */
static int
rule_store_subscr(_PyRegTr *t, const _PyRegOp *src)
{
    static const int depth[] = {2, 1, 3};
    return item_op(t, src, ROP_OP_SetItem_Generic, depth, 3, 0);
}

/* DELETE_SUBSCR: container, key (top) */
static int
rule_delete_subscr(_PyRegTr *t, const _PyRegOp *src)
{
    static const int depth[] = {2, 1};
    return item_op(t, src, ROP_OP_DelItem_Generic, depth, 2, 0);
}

/* BINARY_SLICE: container, start, stop (top) */
static int
rule_binary_slice(_PyRegTr *t, const _PyRegOp *src)
{
    static const int depth[] = {3, 2, 1};
    return item_op(t, src, ROP_OP_SliceRead_Generic, depth, 3, 1);
}

/* STORE_SLICE: value, container, start, stop (top) */
static int
rule_store_slice(_PyRegTr *t, const _PyRegOp *src)
{
    static const int depth[] = {3, 2, 1, 4};
    return item_op(t, src, ROP_OP_SliceWrite_Generic, depth, 4, 0);
}

/* BUILD_SLICE: two or three parts, as the span of the family */
static int
rule_build_slice(_PyRegTr *t, const _PyRegOp *src)
{
    int n = src->oparg;
    if (t->sp < n) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_BuildSlice_Generic,
                                  &t->stack[t->sp - n], n, &dst, 1, NULL));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, n, NULL));
    return _PyRegTr_Push(t, dst);
}

/* TO_BOOL and UNARY_NOT: the Truth family (Python/register_ops/truth.rop),
 * whose register instruction starts on Truth.Generic with the operand in,
 * dst out and the sense in the immediate; the word installs the arm the
 * operand calls for. */
static int
rule_truth(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Truth_Generic,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    op->oparg = src->opcode == UNARY_NOT;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* COMPARE_OP, IS_OP and CONTAINS_OP: the Compare, Identity and Contains
 * families (Python/register_ops/tests.rop).  The register instruction of a
 * compare starts on Compare.Generic, which installs the arm the operands
 * call for; the immediate is the relation and whether the result is a bool.
 * IS_OP and CONTAINS_OP carry their inversion (is not, not in) as the
 * sense. */
static int
rule_test(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 2) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int cfg_op, imm;
    switch (src->opcode) {
        case COMPARE_OP:
            cfg_op = ROP_OP_Compare_Generic;
            imm = ROP_PACK_Compare_relation(src->oparg >> 5)
                  | ROP_PACK_Compare_result(src->oparg & 16 ? ROP_COMPARERESULT_TRUTH
                                                             : ROP_COMPARERESULT_RICH);
            break;
        case IS_OP:
            cfg_op = ROP_OP_Identity_Test, imm = src->oparg;
            break;
        default:
            assert(src->opcode == CONTAINS_OP);
            cfg_op = ROP_OP_Contains_Generic, imm = src->oparg;
            break;
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - 2], 2,
                                  &dst, 1, &op));
    op->oparg = imm;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 2, NULL));
    return _PyRegTr_Push(t, dst);
}

/* The conditional jumps.  A branch reads its operand and, on the jump
 * edge, binds the target's parameters as the stack op did, so the rule is
 * the stack op's with the register instruction's handler and immediate:
 * the mode of BranchTruth (the jump is taken when the test is true or
 * false), the sense of BranchNone (the jump is taken when the operand is
 * None). */
static int
rule_branch(_PyRegTr *t, const _PyRegOp *src)
{
    int cfg_op, imm;
    switch (src->opcode) {
        case POP_JUMP_IF_FALSE:
            cfg_op = ROP_OP_BranchTruth_Generic, imm = ROP_BRANCHMODE_BRANCH_IF_FALSE;
            break;
        case POP_JUMP_IF_TRUE:
            cfg_op = ROP_OP_BranchTruth_Generic, imm = ROP_BRANCHMODE_BRANCH_IF_TRUE;
            break;
        case POP_JUMP_IF_NONE:
            cfg_op = ROP_OP_BranchNone_Test, imm = 1;
            break;
        default:
            assert(src->opcode == POP_JUMP_IF_NOT_NONE);
            cfg_op = ROP_OP_BranchNone_Test, imm = 0;
            break;
    }
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == src->opcode);
    op->opcode = cfg_op;
    op->oparg = imm;
    return SUCCESS;
}

/* The loop words.  GET_ITER opens the iterator and its cursor, FOR_ITER
 * steps them, and an early exit's POP_ITER closes them (the exhaustion
 * edge's END_FOR and POP_ITER are FOR_ITER's completion and get no word):
 * Python/register_ops/iteration.rop.  The stack op's translation is the
 * arm's: the pair is the window of FOR_ITER and the outputs of GET_ITER. */
static int
rule_get_iter(_PyRegTr *t, const _PyRegOp *src)
{
    int mode;
    switch (src->oparg) {
        case 0:
            mode = ROP_ITERMODE_ORDINARY_ITER;
            break;
        case GET_ITER_YIELD_FROM_NO_CHECK:
            mode = ROP_ITERMODE_DELEGATE_COROUTINE_OK;
            break;
        default:
            assert(src->oparg == GET_ITER_YIELD_FROM_CORO_CHECK);
            mode = ROP_ITERMODE_DELEGATE_NO_COROUTINE;
            break;
    }
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == GET_ITER);
    op->opcode = ROP_OP_IterOpen_Generic;
    op->oparg = mode;
    return SUCCESS;
}

static int
rule_for_iter(_PyRegTr *t, const _PyRegOp *src)
{
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == FOR_ITER);
    op->opcode = ROP_OP_ForIter_Generic;
    return SUCCESS;
}

static int
rule_pop_iter(_PyRegTr *t, const _PyRegOp *src)
{
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == POP_ITER);
    op->opcode = ROP_OP_IterClose_Retire;
    return SUCCESS;
}

/* SEND: the Send family (Python/register_ops/suspend.rop).  The window of
 * the stack op is the family's window, and the END_SEND that follows is the
 * word's completion, which gets no word (lower_completions). */
static int
rule_send(_PyRegTr *t, const _PyRegOp *src)
{
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == SEND);
    op->opcode = ROP_OP_Send_Generic;
    return SUCCESS;
}

/* CLEANUP_THROW, END_ASYNC_FOR: the CleanupThrow and EndAsyncFor families
 * (Python/register_ops/cleanup.rop).  The stack op's window is the family's
 * operands; CleanupThrow's END_SEND completion gets no word
 * (lower_completions). */
static int
rule_cleanup_throw(_PyRegTr *t, const _PyRegOp *src)
{
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == CLEANUP_THROW);
    op->opcode = ROP_OP_CleanupThrow_Generic;
    return SUCCESS;
}

static int
rule_end_async_for(_PyRegTr *t, const _PyRegOp *src)
{
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == END_ASYNC_FOR);
    op->opcode = ROP_OP_EndAsyncFor_Generic;
    return SUCCESS;
}

/* WITH_EXCEPT_START: the WithExit family.  The exit function, its context
 * (NULL when the function is bound) and the handled exception are read in
 * place, with the saved lasti and exception between them untouched, and the
 * result is pushed over all of them. */
static int
rule_with_except_start(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 5) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int uses[3] = {t->stack[t->sp - 5], t->stack[t->sp - 4], t->stack[t->sp - 1]};
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_EmitTaking(t, src, ROP_OP_WithExit_Generic,
                                        uses, 3, 0, &dst, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* The jumps: the Jump family (Python/register_ops/truth.rop).  A backedge
 * that polls is the arm that the baseline JIT's setting selects: the one
 * that is also its warm-up event while the JIT is on. */
static int
rule_jump(_PyRegTr *t, const _PyRegOp *src)
{
    int interrupt = src->opcode == JUMP_BACKWARD ? ROP_SELECT_INTERRUPTIBLE
                                                 : ROP_SELECT_UNINTERRUPTED;
    int jit = _PyInterpreterState_GET()->ceval.jit_config.jit != _PyJIT_OFF
                  ? ROP_SELECT_JIT_ON : ROP_SELECT_JIT_OFF;
    int cfg_op = _PyRop_SelectJump(interrupt, jit);
    assert(cfg_op >= 0);
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == src->opcode);
    op->opcode = cfg_op;
    return SUCCESS;
}

/* RESUME: the Resume family (Python/register_ops/resume.rop).  With the
 * baseline JIT on, the gate is also the code's warm-up event: the arm that
 * the JIT's setting selects. */
static int
rule_resume(_PyRegTr *t, const _PyRegOp *src)
{
    int jit = _PyInterpreterState_GET()->ceval.jit_config.jit != _PyJIT_OFF
                  ? ROP_SELECT_JIT_ON : ROP_SELECT_JIT_OFF;
    int cfg_op = _PyRop_SelectResume(jit);
    assert(cfg_op >= 0);
    RETURN_IF_ERROR(_PyRegTr_Stack(t, src));
    _PyRegOp *op = &t->ops[t->nops - 1];
    assert(op->opcode == src->opcode);
    op->opcode = cfg_op;
    return SUCCESS;
}

/* Locals are homes: a read names the local as its source and a store as
 * its destination (Python/register_ops/values.rop). */

/* LOAD_FAST, LOAD_FAST_BORROW and LOAD_FAST_CHECK: the local's binding
 * into a fresh temporary.  CopyProp later folds a read into the field of
 * its one reader where nothing between can change the local. */
static int
read_local(_PyRegTr *t, const _PyRegOp *src, int local, int cfg_op)
{
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &local, 1, &dst, 1, &op));
    op->oparg = local;
    return _PyRegTr_Push(t, dst);
}

/* STORE_FAST: the value into the local, which releases its old binding.
 * A binding that SaveLocal took may be absent: Restore. */
static int
write_local(_PyRegTr *t, const _PyRegOp *src, int local)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int value = t->stack[t->sp - 1];
    _PyRegOp *op;
    int cfg_op = _PyRegTr_MaybeAbsent(t, value) ? ROP_SELECT_LocalWrite_restore
                                         : ROP_SELECT_LocalWrite_store;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &value, 1, &local, 1, &op));
    op->oparg = local;
    op->dst = local;
    t->sp--;
    return SUCCESS;
}

static int
rule_load_fast(_PyRegTr *t, const _PyRegOp *src)
{
    return read_local(t, src, src->oparg, ROP_SELECT_LocalRead_bound);
}

static int
rule_load_fast_check(_PyRegTr *t, const _PyRegOp *src)
{
    return read_local(t, src, src->oparg, ROP_SELECT_LocalRead_checked);
}

static int
rule_load_fast_load_fast(_PyRegTr *t, const _PyRegOp *src)
{
    RETURN_IF_ERROR(read_local(t, src, src->oparg >> 4,
                               ROP_SELECT_LocalRead_bound));
    return read_local(t, src, src->oparg & 15, ROP_SELECT_LocalRead_bound);
}

static int
rule_store_fast(_PyRegTr *t, const _PyRegOp *src)
{
    return write_local(t, src, src->oparg);
}

static int
rule_store_fast_load_fast(_PyRegTr *t, const _PyRegOp *src)
{
    RETURN_IF_ERROR(write_local(t, src, src->oparg >> 4));
    return read_local(t, src, src->oparg & 15, ROP_SELECT_LocalRead_bound);
}

static int
rule_store_fast_store_fast(_PyRegTr *t, const _PyRegOp *src)
{
    RETURN_IF_ERROR(write_local(t, src, src->oparg >> 4));
    return write_local(t, src, src->oparg & 15);
}

/* LOAD_FAST_AND_CLEAR: the comprehension takes the local's binding, which
 * may be absent, and leaves the local vacant */
static int
rule_load_fast_and_clear(_PyRegTr *t, const _PyRegOp *src)
{
    int dst, local = src->oparg;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_SaveLocal_Take,
                                  &local, 1, &dst, 1, &op));
    op->oparg = local;
    t->cfg->has_save_local = 1;
    t->maybe[dst - _PyReg_FRESH0(t->cfg)] = 1;
    return _PyRegTr_Push(t, dst);
}

static int
rule_delete_fast(_PyRegTr *t, const _PyRegOp *src)
{
    int local = src->oparg;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_LocalDelete_Checked,
                                  NULL, 0, &local, 1, &op));
    op->oparg = local;
    op->dst = local;
    return SUCCESS;
}

/* Cells and free variables (Python/register_ops/cells.rop).  The home of a
 * cell is a slot, named by the oparg; the word reads the cell through it
 * and never writes it, except MAKE_CELL, which wraps the local's binding. */

/* MAKE_CELL: the local's binding into a new cell in the same home */
static int
rule_make_cell(_PyRegTr *t, const _PyRegOp *src)
{
    int local = src->oparg;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_CellMake_Wrap,
                                  NULL, 0, &local, 1, &op));
    op->oparg = local;
    op->dst = local;
    return SUCCESS;
}

/* LOAD_DEREF: the cell's contents into a fresh temporary */
static int
rule_load_deref(_PyRegTr *t, const _PyRegOp *src)
{
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_CellRead_Get,
                                  NULL, 0, &dst, 1, &op));
    op->oparg = src->oparg;
    return _PyRegTr_Push(t, dst);
}

/* LOAD_FROM_DICT_OR_DEREF: the mapping is the one use */
static int
rule_load_from_dict_or_deref(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_CellMapRead_Lookup,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    op->oparg = src->oparg;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* STORE_DEREF: the value into the cell, whose old contents are closed */
static int
rule_store_deref(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_CellStore_Set,
                                  &t->stack[t->sp - 1], 1, NULL, 0, &op));
    op->oparg = src->oparg;
    return _PyRegTr_Pop(t, 1, NULL);
}

static int
rule_delete_deref(_PyRegTr *t, const _PyRegOp *src)
{
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_CellDelete_Unbind,
                                  NULL, 0, NULL, 0, &op));
    op->oparg = src->oparg;
    return SUCCESS;
}

/* COPY_FREE_VARS: frame entry copies the closure's cells
 * (_PyFrame_CopyFreeVars), so the stack op has no word and no origin: it is
 * the code's first op and has no location */
static int
rule_copy_free_vars(_PyRegTr *t, const _PyRegOp *src)
{
    (void)t;
    (void)src;
    return SUCCESS;
}

/* LOAD_CONST, LOAD_SMALL_INT and LOAD_COMMON_CONSTANT: the Const arm of
 * the kind, its index in the oparg.  ConstSlots later gives most constants
 * hidden homes. */
static int
load_const(_PyRegTr *t, const _PyRegOp *src, int cfg_op)
{
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, NULL, 0, &dst, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

static int
rule_load_const(_PyRegTr *t, const _PyRegOp *src)
{
    return load_const(t, src, ROP_SELECT_Const_pool);
}

static int
rule_load_small_int(_PyRegTr *t, const _PyRegOp *src)
{
    return load_const(t, src, ROP_SELECT_Const_small);
}

static int
rule_load_common_constant(_PyRegTr *t, const _PyRegOp *src)
{
    return load_const(t, src, ROP_SELECT_Const_common);
}

/* CALL is the Call family (Python/register_ops/calls.rop): fn, then the
 * arguments, self first, in; dst out.  The word starts on Call.Generic,
 * which installs the arm the call calls for. */
static int
rule_call(_PyRegTr *t, const _PyRegOp *src)
{
    int nuses = 2 + src->oparg;
    if (nuses > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    // The call that follows a special-method lookup (`with` and `async
    // with`) does not poll when it returns: the body runs before a pending
    // signal or collection does.  Source-only ops between them (an elided
    // PUSH_NULL) do not count.
    int after_lookup = 0;
    for (int i = t->nops - 1; i >= t->block_op; i--) {
        const _PyRegOp *prev = &t->ops[i];
        if (prev->opcode == NOP && prev->nread == 0 && prev->nout == 0) {
            continue;
        }
        after_lookup = prev->opcode == ROP_OP_SpecialLookup_Generic;
        break;
    }
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Call_Generic,
                                  &t->stack[t->sp - nuses], nuses, &dst, 1,
                                  &op));
    if (after_lookup) {
        op->flags |= _PyReg_CALL_UNINTERRUPTED;
    }
    t->sp -= nuses;
    return _PyRegTr_Push(t, dst);
}

/* The pseudo op that PrepareKwargs puts before a read of a lazy **kwargs
 * local is MaterializeKwargs: the home it may write is the local's. */
static int
rule_materialize_kwargs(_PyRegTr *t, const _PyRegOp *src)
{
    int local = src->oparg;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_MaterializeKwargs_Pending,
                                  NULL, 0, &local, 1, &op));
    op->oparg = local;
    op->dst = local;
    return SUCCESS;
}

/* CALL_KW is CallKw (Python/register_ops/calls.rop): fn, self, the arguments
 * and the constant tuple of the names (which pass f0 reads off the load
 * before it) in; dst out. */
static int
rule_call_kw(_PyRegTr *t, const _PyRegOp *src)
{
    int nuses = 3 + src->oparg;
    if (nuses > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_CallKw_Generic,
                                  &t->stack[t->sp - nuses], nuses, &dst, 1,
                                  NULL));
    t->sp -= nuses;
    return _PyRegTr_Push(t, dst);
}

/* CALL_FUNCTION_EX is CallEx: fn, the reserved NULL, the positional
 * arguments and the kwargs (virtual NULL for none) in; dst out. */
static int
rule_call_function_ex(_PyRegTr *t, const _PyRegOp *src)
{
    if (4 > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_CallEx_Generic,
                                  &t->stack[t->sp - 4], 4, &dst, 1, NULL));
    t->sp -= 4;
    return _PyRegTr_Push(t, dst);
}

/* MAKE_FUNCTION is Function.Make: the code in, the function out.  The
 * SET_FUNCTION_ATTRIBUTEs after it add their attributes to the word
 * (rule_set_function_attribute). */
static int
rule_make_function(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Function_Make,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    // The attributes of the SET_FUNCTION_ATTRIBUTEs that follow join the word
    op->oparg = 0;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* SET_FUNCTION_ATTRIBUTE adds an attribute to the Function.Make that made
 * the function: the compiler computes every attribute before the code, so
 * the word reads them all.  The attribute (below the function) joins the
 * word's span at the place of its bit, and the stack op stays as a
 * source-only op, for its line and offset.  The oparg is the compiler's
 * flag, 1 << k for bit k of the word's `present`. */
static int
rule_set_function_attribute(_PyRegTr *t, const _PyRegOp *src)
{
    _PyRegCfg *cfg = t->cfg;
    int flag = src->oparg;
    if (t->sp < 2) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    if (flag <= 0 || flag > MAKE_FUNCTION_ANNOTATE || (flag & (flag - 1))) {
        PyErr_SetString(PyExc_SystemError, "bad SET_FUNCTION_ATTRIBUTE flag");
        return ERROR;
    }
    int attr = t->stack[t->sp - 2];
    int func = t->stack[t->sp - 1];
    // The word that made the function: the last of the block, past source-only ops
    _PyRegOp *make = NULL;
    for (int i = t->nops - 1; i >= t->block_op; i--) {
        _PyRegOp *op = &t->ops[i];
        if (op->opcode == NOP && op->nread == 0 && op->nout == 0) {
            continue;
        }
        make = op;
        break;
    }
    if (make == NULL || make->opcode != ROP_OP_Function_Make ||
        _PyReg_OUT(cfg, make)[0] != func || (make->oparg & flag))
    {
        PyErr_Format(PyExc_SystemError,
                     "SET_FUNCTION_ATTRIBUTE at line %d does not follow its MAKE_FUNCTION",
                     _PyRegTr_SrcCold(t, src)->loc.lineno);
        return ERROR;
    }
    int n = make->nread + make->nimplicit;
    int in;
    RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, n + 1, &in));
    const int *old = &cfg->operands[make->in];
    int *new = &cfg->operands[in];
    // The code, the attributes of lower bits, this one, the rest
    int at = 1 + _Py_popcount32((unsigned)(make->oparg & (flag - 1)));
    memcpy(new, old, at * sizeof(int));
    new[at] = attr;
    memcpy(new + at + 1, old + at, (n - at) * sizeof(int));
    make->in = in;
    make->nread++;
    make->npop++;
    make->oparg |= flag;
    _PyRegTr_NoteOp(t, make);
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, NOP, NULL, 0, NULL, 0, NULL));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 2, NULL));
    return _PyRegTr_Push(t, func);
}

/* CALL_INTRINSIC_1 is the Intrinsic family and CALL_INTRINSIC_2 IntrinsicPair
 * (functions.rop).  The compiler's number is the member of IntrinsicId: n - 1
 * for the unary table below unary plus, n - 2 above it, and n + 10 for the
 * binary one, whose escapes (comparisons, GETATTR, SETATTR) follow its seven
 * functions.  The number also picks the arm.  Unary plus is the Unary family. */
static int
rule_call_intrinsic(_PyRegTr *t, const _PyRegOp *src)
{
    int unary = src->opcode == CALL_INTRINSIC_1;
    int n = src->oparg;
    int nuses = unary ? 1 : 2;
    int id, cfg_op;
    if (unary) {
        if (n < 1 || n > MAX_INTRINSIC_1) {
            PyErr_SetString(PyExc_SystemError, "invalid intrinsic function");
            return ERROR;
        }
        if (n == INTRINSIC_UNARY_POSITIVE) {
            return emit_unary(t, src, ROP_UNARYOP_POSITIVE);
        }
        id = n < INTRINSIC_UNARY_POSITIVE ? n - 1 : n - 2;
        cfg_op = _PyRop_SelectIntrinsic(
            n == INTRINSIC_IMPORT_STAR ? ROP_SELECT_IMPORT_STAR
            : n == INTRINSIC_STOPITERATION_ERROR ? ROP_SELECT_STOPITERATION
            : ROP_SELECT_UNARY);
    }
    else {
        if (n < 1 || n > MAX_INTRINSIC_2) {
            PyErr_SetString(PyExc_SystemError, "invalid intrinsic function");
            return ERROR;
        }
        // The ids of IntrinsicId follow the unary ones in order; the
        // numbers 8 to 21 are unused
        id = n < INTRINSIC_GETATTR ? n + 10 : n - 4;
        cfg_op = _PyRop_SelectIntrinsicPair(
            n < INTRINSIC_GETATTR ? ROP_SELECT_BINARY : ROP_SELECT_ATTR);
    }
    if (t->sp < nuses) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - nuses],
                                  nuses, &dst, 1, &op));
    op->oparg = id;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, nuses, NULL));
    return _PyRegTr_Push(t, dst);
}

/* Await and asynchronous iteration (Python/register_ops/suspend.rop) */

/* GET_AWAITABLE: the iterator of the source, with the source's origin */
static int
rule_get_awaitable(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Awaitable_Await,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    op->oparg = src->oparg;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* GET_AITER: the asynchronous iterator replaces its source */
static int
rule_get_aiter(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_AsyncIterOpen_Open,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* GET_ANEXT: the awaitable of the next item goes above the iterator, which
 * stays */
static int
rule_get_anext(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_AsyncIterNext_Next,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    return _PyRegTr_Push(t, dst);
}

/* YIELD_VALUE: the value goes out and the value sent in takes its place.  A
 * delegated yield (oparg 1) leaves the receiver and cursor of its SEND below
 * the value, where they stay. */
static int
rule_yield_value(_PyRegTr *t, const _PyRegOp *src)
{
    int delegated = src->oparg == 1;
    if (t->sp < (delegated ? 3 : 1)) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src,
                                  delegated ? ROP_OP_YieldFrom_Delegated
                                            : ROP_OP_Yield_Ordinary,
                                  &t->stack[t->sp - 1], 1, &dst, 1, NULL));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* RETURN_VALUE is the Return family: value in.  The frame it leaves and
 * whether a scratch slot may still own a value select the arm: a return
 * that finds only its value on the stack leaves none, since each op
 * retires the inputs it takes and the unwinder the stack above a
 * handler's depth.  A frame of code that keeps a locals namespace takes the
 * general retire (live_scratch admits a vacant scratch), so the fixed
 * retire of Return.Empty never meets f_locals. */
static int
rule_return_value(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int cfg_op = _PyRop_SelectReturn(
        t->cfg->generator ? ROP_SELECT_GENERATOR_FRAME
                          : ROP_SELECT_THREAD_FRAME,
        t->sp == 1 && !t->cfg->namespace_locals ? ROP_SELECT_VACANT_SCRATCH
                                                : ROP_SELECT_LIVE_SCRATCH);
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - 1], 1,
                                  NULL, 0, NULL));
    t->sp--;
    return SUCCESS;
}

/* The namespace and import stack ops (Python/register_ops/namespaces.rop).
 * Each names its namespace statically, so the rule picks the arm. */

static int
read_namespace(_PyRegTr *t, const _PyRegOp *src, int cfg_op, int name)
{
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, NULL, 0, &dst, 1, &op));
    op->oparg = name;
    return _PyRegTr_Push(t, dst);
}

static int
rule_load_name(_PyRegTr *t, const _PyRegOp *src)
{
    return read_namespace(t, src, ROP_SELECT_NamespaceRead_named, src->oparg);
}

static int
rule_load_locals(_PyRegTr *t, const _PyRegOp *src)
{
    return read_namespace(t, src, ROP_SELECT_NamespaceRead_locals_scope, 0);
}

static int
rule_load_build_class(_PyRegTr *t, const _PyRegOp *src)
{
    return read_namespace(t, src, ROP_SELECT_NamespaceRead_build_class_scope, 0);
}

/* LOAD_FROM_DICT_OR_GLOBALS: the mapping is the one use */
static int
rule_load_from_dict_or_globals(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_NamespaceReadFrom_Mapping,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    op->oparg = src->oparg;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* STORE_NAME and STORE_GLOBAL.  The compiler writes `del name` as PUSH_NULL
 * and the store: the elided PUSH_NULL's register holds NULL, which the
 * word's optional value reads as absent, so the arm deletes. */
static int
store_namespace(_PyRegTr *t, const _PyRegOp *src, int cfg_op)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - 1], 1,
                                  NULL, 0, &op));
    op->oparg = src->oparg;
    return _PyRegTr_Pop(t, 1, NULL);
}

static int
rule_store_name(_PyRegTr *t, const _PyRegOp *src)
{
    return store_namespace(t, src, ROP_SELECT_NamespaceWrite_name_scope);
}

static int
rule_store_global(_PyRegTr *t, const _PyRegOp *src)
{
    return store_namespace(t, src, ROP_SELECT_NamespaceWrite_global_scope);
}

static int
rule_setup_annotations(_PyRegTr *t, const _PyRegOp *src)
{
    return _PyRegTr_Emit(t, src, ROP_OP_SetupAnnotations_Setup,
                         NULL, 0, NULL, 0, NULL);
}

/* STORE_ATTR (Python/register_ops/attrs.rop).  The word starts on
 * AttrWrite.Generic with the owner and the value in the family's order.  The
 * compiler writes `del o.x` as PUSH_NULL and the store: the elided
 * PUSH_NULL's register holds NULL, which the arm's optional value reads as
 * absent, so the same word deletes. */
static int
rule_store_attr(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 2) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int uses[2] = {t->stack[t->sp - 1], t->stack[t->sp - 2]};
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_AttrWrite_Generic,
                                  uses, 2, NULL, 0, &op));
    op->oparg = src->oparg;
    return _PyRegTr_Pop(t, 2, NULL);
}

/* LOAD_SUPER_ATTR is SuperAttr (`super()`) or SuperAttrExplicit
 * (`super(C, self)`): the loaded super, the class and the receiver in, the
 * attribute out.  The oparg's bit 1 says the class was written, the rest is
 * the name.  Its bit 0 asks for a method: SuperMethod or SuperMethodExplicit
 * then define the callable and the self the call takes, which is absent when
 * the lookup bound the result. */
static int
rule_load_super_attr(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 3) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    bool method = src->oparg & 1;
    bool explicit = src->oparg & 2;
    int defs[2];
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[0]));
    if (method) {
        RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[1]));
    }
    int cfg_op = method
        ? (explicit ? ROP_OP_SuperMethodExplicit_Generic
                    : ROP_OP_SuperMethod_Generic)
        : (explicit ? ROP_OP_SuperAttrExplicit_Generic
                    : ROP_OP_SuperAttr_Generic);
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - 3], 3,
                                  defs, method ? 2 : 1, &op));
    op->oparg = src->oparg >> 2;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 3, NULL));
    RETURN_IF_ERROR(_PyRegTr_Push(t, defs[0]));
    if (method) {
        RETURN_IF_ERROR(_PyRegTr_Push(t, defs[1]));
    }
    return SUCCESS;
}

/* LOAD_SPECIAL: the method and its self, as the call that follows reads
 * them */
static int
rule_load_special(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int defs[2];
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[0]));
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[1]));
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_SpecialLookup_Generic,
                                  &t->stack[t->sp - 1], 1, defs, 2, &op));
    op->oparg = src->oparg;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    RETURN_IF_ERROR(_PyRegTr_Push(t, defs[0]));
    return _PyRegTr_Push(t, defs[1]);
}

/* IMPORT_NAME: level and fromlist are the two uses; the oparg's low bits
 * say how the import may be lazy, and the rest is the name. */
static int
rule_import_name(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 2) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int cfg_op = (src->oparg & 0x02) ? ROP_SELECT_Import_eager_import
                : (src->oparg & 0x01) ? ROP_SELECT_Import_lazy_import
                                      : ROP_SELECT_Import_policy_import;
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - 2], 2,
                                  &dst, 1, &op));
    op->oparg = src->oparg >> 2;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 2, NULL));
    return _PyRegTr_Push(t, dst);
}

/* IMPORT_FROM reads the module and leaves it on the stack; the POP_TOP
 * after the last read turns the word into ImportFrom.FromLast */
static int
rule_import_from(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_EmitTaking(t, src, ROP_SELECT_ImportFrom_module_kept,
                                        &t->stack[t->sp - 1], 1, 0, &dst, 1,
                                        &op));
    op->oparg = src->oparg;
    return _PyRegTr_Push(t, dst);
}

/* The display families (Python/register_ops/displays.rop).  A span is the
 * homes of the identities it names, wherever allocation puts them, so no
 * rule here stages a value to make its inputs adjacent. */

/* BUILD_TUPLE, BUILD_LIST, BUILD_SET and BUILD_MAP: the items are the top
 * identities (a map's are its keys and values in order), the container the
 * one output.  The kind is the arm. */
static int
rule_build(_PyRegTr *t, const _PyRegOp *src)
{
    int n = src->opcode == BUILD_MAP ? 2 * src->oparg : src->oparg;
    if (n > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int cfg_op;
    switch (src->opcode) {
        case BUILD_TUPLE: cfg_op = ROP_SELECT_Build_tuple; break;
        case BUILD_LIST: cfg_op = ROP_SELECT_Build_list; break;
        case BUILD_SET: cfg_op = ROP_SELECT_Build_set; break;
        default: cfg_op = ROP_SELECT_Build_map; break;
    }
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - n], n,
                                  &dst, 1, NULL));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, n, NULL));
    return _PyRegTr_Push(t, dst);
}

/* Wide unpacks above this threshold stage the iterable into a single mutable
 * list (in reverse target order) and move elements out on demand so peak
 * register slot usage stays O(1) without pinning consumed elements. */
#define WIDE_UNPACK_THRESHOLD 255

/* UNPACK_SEQUENCE and UNPACK_EX: the Unpack and UnpackStar families
 * (Python/register_ops/displays.rop).  The one input is the source.  The
 * outputs are the registers the op pushes, bottom first, as the allocator
 * places them: the first target is on top, so it is the last output.  The
 * row makes its owners in that order. */
static int
rule_unpack(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int star = src->opcode == UNPACK_EX;
    if (src->oparg < 0) {
        PyErr_SetString(PyExc_SystemError, "negative unpack operand");
        return ERROR;
    }
    int before = star ? (src->oparg & 0xFF) : src->oparg;
    int after = star ? (src->oparg >> 8) : -1;
    int64_t total = star ? ((int64_t)before + 1 + (int64_t)after) : (int64_t)before;
    if (total > INT_MAX) {
        PyErr_SetString(PyExc_RuntimeError,
                        "code object too large: unpack count exceeds limit");
        return ERROR;
    }
    int n = (int)total;
    if (n > WIDE_UNPACK_THRESHOLD) {
        int64_t spec = star
            ? (1LL | ((int64_t)before << 1) | ((int64_t)after << 9))
            : ((int64_t)n << 1);
        int spec_reg;
        RETURN_IF_ERROR(_PyRegTr_EmitIntConst(t, src, spec, &spec_reg));
        int pair_reg;
        RETURN_IF_ERROR(_PyRegTr_Fresh(t, &pair_reg));
        int pair_uses[2] = {t->stack[t->sp - 1], spec_reg};
        _PyRegOp *pair_op;
        RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_SELECT_Build_tuple,
                                      pair_uses, 2, &pair_reg, 1, &pair_op));
        pair_op->oparg = 0;
        pair_op->target = -1;
        pair_op->flags = 0;
        int container;
        RETURN_IF_ERROR(_PyRegTr_Fresh(t, &container));
        _PyRegOp *op;
        RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Intrinsic_Unary,
                                      &pair_reg, 1, &container, 1, &op));
        op->oparg = _PyROP_INTRINSIC_UNPACK_STAGE;
        op->target = -1;
        op->flags = 0;
        RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
        return _PyRegTr_PushLazyUnpack(t, container, n);
    }
    int *outs = n ? PyMem_Malloc(n * sizeof(int)) : NULL;
    if (n && outs == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    int res = SUCCESS;
    for (int k = 0; k < n && res == SUCCESS; k++) {
        res = _PyRegTr_Fresh(t, &outs[k]);
    }
    if (res == SUCCESS) {
        res = _PyRegTr_Emit(t, src,
                            star ? ROP_OP_UnpackStar_Iterable
                                 : ROP_OP_Unpack_Generic,
                            &t->stack[t->sp - 1], 1, outs, n, NULL);
    }
    if (res == SUCCESS) {
        res = _PyRegTr_Pop(t, 1, NULL);
    }
    for (int k = 0; k < n && res == SUCCESS; k++) {
        res = _PyRegTr_Push(t, outs[k]);
    }
    PyMem_Free(outs);
    return res;
}

/* LIST_APPEND, SET_ADD, MAP_ADD, LIST_EXTEND, SET_UPDATE, DICT_UPDATE and
 * DICT_MERGE: the container lies oparg positions below the top operand (the
 * callable of DICT_MERGE three below the container) and stays; the top
 * operands go.  The instruction names the container's home, so no stack
 * depth is an operand.  The reads are in stack order, the popped ones last. */
static int
rule_insert(_PyRegTr *t, const _PyRegOp *src)
{
    int cfg_op, popped, extra = 0;
    switch (src->opcode) {
        case LIST_APPEND: cfg_op = ROP_SELECT_AddElement_append; popped = 1; break;
        case SET_ADD: cfg_op = ROP_SELECT_AddElement_add; popped = 1; break;
        case MAP_ADD: cfg_op = ROP_OP_AddEntry_Put; popped = 2; break;
        case LIST_EXTEND: cfg_op = ROP_SELECT_UpdateContainer_extend; popped = 1; break;
        case SET_UPDATE: cfg_op = ROP_SELECT_UpdateContainer_union; popped = 1; break;
        case DICT_UPDATE: cfg_op = ROP_SELECT_UpdateContainer_overlay; popped = 1; break;
        default:
            cfg_op = ROP_OP_MergeKeywords_Merge;
            popped = 1;
            extra = 3;
            break;
    }
    int oparg = src->oparg;
    int container = t->sp - popped - oparg;
    if (oparg < 1 || container - extra < 0) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int uses[3], n = 0;
    if (extra) {
        uses[n++] = t->stack[container - extra];
    }
    uses[n++] = t->stack[container];
    for (int k = 0; k < popped; k++) {
        uses[n++] = t->stack[t->sp - popped + k];
    }
    RETURN_IF_ERROR(_PyRegTr_EmitTaking(t, src, cfg_op, uses, n, popped, NULL,
                                        0, NULL));
    return _PyRegTr_Pop(t, popped, NULL);
}

/* The text families (Python/register_ops/text.rop).  BUILD_STRING,
 * BUILD_INTERPOLATION and BUILD_TEMPLATE are BuildText: the parts are the
 * top identities, the stack op's operand is the word's flags (a conversion
 * and a format bit for an interpolation, which says how many parts), and
 * the arm is the kind of text. */
static int
rule_build_text(_PyRegTr *t, const _PyRegOp *src)
{
    int n, cfg_op, flags = 0;
    switch (src->opcode) {
        case BUILD_STRING:
            n = src->oparg;
            cfg_op = ROP_SELECT_BuildText_join;
            break;
        case BUILD_INTERPOLATION:
            n = 2 + (src->oparg & 1);
            cfg_op = (src->oparg & 1) ? ROP_SELECT_BuildText_interpolation_format
                                      : ROP_SELECT_BuildText_interpolation;
            flags = src->oparg;
            break;
        default:
            assert(src->opcode == BUILD_TEMPLATE);
            n = 2;
            cfg_op = ROP_SELECT_BuildText_template;
            break;
    }
    if (n > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - n], n,
                                  &dst, 1, &op));
    op->oparg = flags;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, n, NULL));
    return _PyRegTr_Push(t, dst);
}

/* CONVERT_VALUE: one use; its operand is FVC_STR, FVC_REPR or FVC_ASCII,
 * the family's kind counted from 0 */
static int
rule_convert_value(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    assert(src->oparg >= FVC_STR && src->oparg <= FVC_ASCII);
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_Convert_Text,
                                  &t->stack[t->sp - 1], 1, &dst, 1, &op));
    op->oparg = src->oparg - FVC_STR;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* FORMAT_SIMPLE has the value as its one use, FORMAT_WITH_SPEC the value
 * and then the specification */
static int
rule_format(_PyRegTr *t, const _PyRegOp *src)
{
    int n = src->opcode == FORMAT_WITH_SPEC ? 2 : 1;
    if (n > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int cfg_op = n == 2 ? ROP_OP_FormatSpec_Value : ROP_OP_Format_Simple;
    int dst;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, cfg_op, &t->stack[t->sp - n], n,
                                  &dst, 1, NULL));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, n, NULL));
    return _PyRegTr_Push(t, dst);
}

/* GET_LEN, MATCH_MAPPING, MATCH_SEQUENCE, MATCH_KEYS and MATCH_CLASS: the
 * word reads the top nuses stack positions and leaves them, except that
 * MATCH_CLASS spends them, and defines the value that the stack op pushed.
 * imm is the word's immediate. */
static int
peek_rule(_PyRegTr *t, const _PyRegOp *src, int cfg_op, int nuses, int npop,
          int imm)
{
    if (t->sp < nuses) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    // What the word leaves on the stack it only reads
    RETURN_IF_ERROR(_PyRegTr_EmitTaking(t, src, cfg_op,
                                        &t->stack[t->sp - nuses], nuses, npop,
                                        &dst, 1, &op));
    op->oparg = imm;
    if (npop > 0) {
        RETURN_IF_ERROR(_PyRegTr_Pop(t, npop, NULL));
    }
    return _PyRegTr_Push(t, dst);
}

static int
rule_get_len(_PyRegTr *t, const _PyRegOp *src)
{
    return peek_rule(t, src, ROP_OP_Length_Size, 1, 0, 0);
}

static int
rule_match_flag(_PyRegTr *t, const _PyRegOp *src)
{
    // The family's kind: Mapping is 0, Sequence 1
    int kind = src->opcode == MATCH_MAPPING ? 0 : 1;
    return peek_rule(t, src, ROP_OP_Pattern_Flag, 1, 0, kind);
}

static int
rule_match_keys(_PyRegTr *t, const _PyRegOp *src)
{
    return peek_rule(t, src, ROP_OP_PatternKeys_Match, 2, 0, 0);
}

static int
rule_match_class(_PyRegTr *t, const _PyRegOp *src)
{
    return peek_rule(t, src, ROP_OP_PatternClass_Match, 3, 3, src->oparg);
}

/* The exception stack ops (Python/register_ops/exceptions.rop) */

/* RAISE_VARARGS: the exception and the cause, if any, are the span, all
 * taken */
static int
rule_raise_varargs(_PyRegTr *t, const _PyRegOp *src)
{
    int n = src->oparg;
    if (n > 2 || n > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int pos[2] = {t->sp - n, t->sp - n + 1};
    return _PyRegTr_EmitTerminalRaise(t, src, ROP_OP_Raise_Throw, pos, n, n, n);
}

/* RERAISE n: the exception (top) is taken.  For n > 0 the origin is the
 * identity n below it, which the unwinder wrote; for n = 2 the value between
 * them is left to the unwinder. */
static int
rule_reraise(_PyRegTr *t, const _PyRegOp *src)
{
    int n = src->oparg;
    if (n > 2 || n + 1 > t->sp) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int top = t->sp - 1;
    int pos[2] = {top - n, top};
    int cfg_op = n > 0 ? ROP_SELECT_Reraise_present : ROP_SELECT_Reraise_absent;
    return _PyRegTr_EmitTerminalRaise(t, src, cfg_op, n > 0 ? pos : pos + 1,
                               n > 0 ? 2 : 1, 1, n + 1);
}

/* PUSH_EXC_INFO: the exception becomes the handled one.  The previous
 * handled exception is pushed under the handler's exception. */
static int
rule_push_exc_info(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int defs[2];
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[0]));
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[1]));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_ExceptEnter_Install,
                                  &t->stack[t->sp - 1], 1, defs, 2, NULL));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    RETURN_IF_ERROR(_PyRegTr_Push(t, defs[0]));
    return _PyRegTr_Push(t, defs[1]);
}

static int
rule_pop_except(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 1) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_ExceptLeave_Restore,
                                  &t->stack[t->sp - 1], 1, NULL, 0, NULL));
    return _PyRegTr_Pop(t, 1, NULL);
}

/* CHECK_EXC_MATCH: the exception (below) stays; the pattern (top) goes */
static int
rule_check_exc_match(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 2) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int dst;
    _PyRegOp *op;
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &dst));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_ExceptMatch_Match,
                                  &t->stack[t->sp - 2], 2, &dst, 1, &op));
    op->npop = 1;
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 1, NULL));
    return _PyRegTr_Push(t, dst);
}

/* CHECK_EG_MATCH: both operands go; the rest is pushed, then the match */
static int
rule_check_eg_match(_PyRegTr *t, const _PyRegOp *src)
{
    if (t->sp < 2) {
        return _PyRegTr_StackUnderflow(t, src);
    }
    int defs[2];  // the rest, then the match: the stack order
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[0]));
    RETURN_IF_ERROR(_PyRegTr_Fresh(t, &defs[1]));
    RETURN_IF_ERROR(_PyRegTr_Emit(t, src, ROP_OP_ExceptGroupMatch_Split,
                                  &t->stack[t->sp - 2], 2, defs, 2, NULL));
    RETURN_IF_ERROR(_PyRegTr_Pop(t, 2, NULL));
    RETURN_IF_ERROR(_PyRegTr_Push(t, defs[0]));
    return _PyRegTr_Push(t, defs[1]);
}

/* The rules, by opcode.  NULL is the legacy rule. */
/* A stack op that the translator never receives: the compiler does not emit
 * it, or only code that is already lowered holds it */
int
_PyRegCfg_RuleRefuse(_PyRegTr *t, const _PyRegOp *src)
{
    (void)t;
    PyErr_Format(PyExc_SystemError, "the translator does not receive opcode %d",
                 src->opcode);
    return ERROR;
}

const _PyRegRule _PyRegCfg_Rules[256] = {
    /* Translator-internal ops: the op is emitted as the stack format shapes
     * it, and a later pass elides or consumes it */
    [END_FOR] = _PyRegTr_Stack,
    [END_SEND] = _PyRegTr_Stack,
    [PUSH_NULL] = _PyRegTr_Stack,
    [RETURN_GENERATOR] = _PyRegTr_Stack,
    /* Ops that only code which is already lowered, or instrumentation, holds */
    [EXIT_INIT_CHECK] = _PyRegCfg_RuleRefuse,
    [INTERPRETER_EXIT] = _PyRegCfg_RuleRefuse,
    [JUMP_IF_FALSE_OR_POP] = _PyRegCfg_RuleRefuse,
    [JUMP_IF_TRUE_OR_POP] = _PyRegCfg_RuleRefuse,
    [INSTRUMENTED_LINE] = _PyRegCfg_RuleRefuse,
    [INSTRUMENTED_INSTRUCTION] = _PyRegCfg_RuleRefuse,
    [BINARY_OP] = rule_binary_op,
    [UNARY_NEGATIVE] = rule_unary,
    [UNARY_INVERT] = rule_unary,
    [COMPARE_OP] = rule_test,
    [IS_OP] = rule_test,
    [CONTAINS_OP] = rule_test,
    [TO_BOOL] = rule_truth,
    [UNARY_NOT] = rule_truth,
    [POP_JUMP_IF_FALSE] = rule_branch,
    [POP_JUMP_IF_TRUE] = rule_branch,
    [POP_JUMP_IF_NONE] = rule_branch,
    [POP_JUMP_IF_NOT_NONE] = rule_branch,
    [GET_ITER] = rule_get_iter,
    [FOR_ITER] = rule_for_iter,
    [POP_ITER] = rule_pop_iter,
    [SEND] = rule_send,
    [RESUME] = rule_resume,
    [JUMP_FORWARD] = rule_jump,
    [JUMP_BACKWARD] = rule_jump,
    [JUMP_BACKWARD_NO_INTERRUPT] = rule_jump,
    [CALL] = rule_call,
    [CALL_KW] = rule_call_kw,
    [MATERIALIZE_KWARGS] = rule_materialize_kwargs,
    [CALL_FUNCTION_EX] = rule_call_function_ex,
    [COPY] = rule_copy,
    [DELETE_FAST] = rule_delete_fast,
    [MAKE_CELL] = rule_make_cell,
    [LOAD_DEREF] = rule_load_deref,
    [LOAD_FROM_DICT_OR_DEREF] = rule_load_from_dict_or_deref,
    [STORE_DEREF] = rule_store_deref,
    [DELETE_DEREF] = rule_delete_deref,
    [COPY_FREE_VARS] = rule_copy_free_vars,
    [LOAD_COMMON_CONSTANT] = rule_load_common_constant,
    [LOAD_CONST] = rule_load_const,
    [LOAD_FAST] = rule_load_fast,
    [LOAD_FAST_AND_CLEAR] = rule_load_fast_and_clear,
    [LOAD_FAST_BORROW] = rule_load_fast,
    [LOAD_FAST_BORROW_LOAD_FAST_BORROW] = rule_load_fast_load_fast,
    [LOAD_FAST_CHECK] = rule_load_fast_check,
    [LOAD_FAST_LOAD_FAST] = rule_load_fast_load_fast,
    [LOAD_SMALL_INT] = rule_load_small_int,
    [NOP] = rule_nop,
    [POP_TOP] = rule_pop_top,
    [RETURN_VALUE] = rule_return_value,
    [YIELD_VALUE] = rule_yield_value,
    [STORE_FAST] = rule_store_fast,
    [STORE_FAST_LOAD_FAST] = rule_store_fast_load_fast,
    [STORE_FAST_STORE_FAST] = rule_store_fast_store_fast,
    [SWAP] = rule_swap,
    [LOAD_ATTR] = rule_load_attr,
    [STORE_SUBSCR] = rule_store_subscr,
    [DELETE_SUBSCR] = rule_delete_subscr,
    [BINARY_SLICE] = rule_binary_slice,
    [STORE_SLICE] = rule_store_slice,
    [BUILD_SLICE] = rule_build_slice,
    [MAKE_FUNCTION] = rule_make_function,
    [SET_FUNCTION_ATTRIBUTE] = rule_set_function_attribute,
    [GET_AWAITABLE] = rule_get_awaitable,
    [GET_AITER] = rule_get_aiter,
    [GET_ANEXT] = rule_get_anext,
    [CALL_INTRINSIC_1] = rule_call_intrinsic,
    [CALL_INTRINSIC_2] = rule_call_intrinsic,
    [LOAD_NAME] = rule_load_name,
    [LOAD_LOCALS] = rule_load_locals,
    [LOAD_BUILD_CLASS] = rule_load_build_class,
    [LOAD_FROM_DICT_OR_GLOBALS] = rule_load_from_dict_or_globals,
    [STORE_NAME] = rule_store_name,
    [STORE_GLOBAL] = rule_store_global,
    [SETUP_ANNOTATIONS] = rule_setup_annotations,
    [IMPORT_NAME] = rule_import_name,
    [IMPORT_FROM] = rule_import_from,
    [STORE_ATTR] = rule_store_attr,
    [LOAD_SUPER_ATTR] = rule_load_super_attr,
    [LOAD_SPECIAL] = rule_load_special,
    [BUILD_TUPLE] = rule_build,
    [BUILD_LIST] = rule_build,
    [BUILD_SET] = rule_build,
    [BUILD_MAP] = rule_build,
    [UNPACK_SEQUENCE] = rule_unpack,
    [UNPACK_EX] = rule_unpack,
    [LIST_APPEND] = rule_insert,
    [SET_ADD] = rule_insert,
    [MAP_ADD] = rule_insert,
    [LIST_EXTEND] = rule_insert,
    [SET_UPDATE] = rule_insert,
    [DICT_UPDATE] = rule_insert,
    [DICT_MERGE] = rule_insert,
    [LOAD_GLOBAL] = rule_load_global,
    [BUILD_STRING] = rule_build_text,
    [BUILD_INTERPOLATION] = rule_build_text,
    [BUILD_TEMPLATE] = rule_build_text,
    [CONVERT_VALUE] = rule_convert_value,
    [FORMAT_SIMPLE] = rule_format,
    [FORMAT_WITH_SPEC] = rule_format,
    [GET_LEN] = rule_get_len,
    [MATCH_MAPPING] = rule_match_flag,
    [MATCH_SEQUENCE] = rule_match_flag,
    [MATCH_KEYS] = rule_match_keys,
    [MATCH_CLASS] = rule_match_class,
    [RAISE_VARARGS] = rule_raise_varargs,
    [RERAISE] = rule_reraise,
    [CLEANUP_THROW] = rule_cleanup_throw,
    [END_ASYNC_FOR] = rule_end_async_for,
    [WITH_EXCEPT_START] = rule_with_except_start,
    [PUSH_EXC_INFO] = rule_push_exc_info,
    [POP_EXCEPT] = rule_pop_except,
    [CHECK_EXC_MATCH] = rule_check_exc_match,
    [CHECK_EG_MATCH] = rule_check_eg_match,
};
