/*
 * Intra-region optimization passes over _PyRegCfg, run once each in fixed order
 * by regcfg.c after translation and before slot compaction.
 *
 * Passes rewrite fresh temporaries only, which live within a single region. A
 * canonical temporary carries a value across a block edge or to an exception
 * handler, so its definitions and uses stay as translation created them. Debug
 * builds verify CFG invariants (verify.c) after each pass.
 */

#include "Python.h"

#include "pycore_interp.h"
#include "pycore_ir.h"
#include "pycore_opcode_metadata.h"
#include "pycore_opcode_utils.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_tuple.h"           // PyTuple_GET_VALUE()
#include "pycore_rop_metadata.h"    // ROP_OP_Call_Generic
#include "pycore_value.h"           // PyValue_FromInlineInt()

#include "internal.h"

static inline int
is_fresh(const _PyRegCfg *cfg, int v)
{
    return v >= _PyReg_FRESH0(cfg);
}

static int reads_count(const _PyRegCfg *cfg, const _PyRegOp *op, int v);


/* The regions of the CFG, as ranges of ops: calls fn on each,
 * last first, so that a pass that looks forward from an op sees the ops
 * after it already rewritten. */
static int
for_each_region_backward(_PyRegCfg *cfg, int (*fn)(_PyRegCfg *, int, int))
{
    int end = cfg->nblocks;
    for (int b = cfg->nblocks - 1; b >= 0; b--) {
        if (cfg->blocks[b].continued) {
            continue;
        }
        // Blocks b .. end - 1 form a region
        RETURN_IF_ERROR(fn(cfg, cfg->blocks[b].start,
                           cfg->blocks[end - 1].end));
        end = b;
    }
    return SUCCESS;
}


/* Copy propagation (pass a).
 *
 * A load of a local whose value an op reads through a field that may name
 * a local becomes that field: the op reads the local in place, borrowed,
 * when it runs rather than when the load would have.  So nothing in
 * between may change the local.  A pending load dies at a write to the
 * local, and at an op that may run Python code, which may rebind it
 * through frame.f_locals (_PyStack_MayRunPython()): a call, a generic
 * LOAD_GLOBAL or LOAD_ATTR, a binary op, anything whose family
 * declares _PyIR_RUNS_CODE, and a write that releases the old value of a local.  The
 * verifier checks the same rule (check_folded_load() in
 * Python/regcfg/verify.c).  The load may sit
 * under constants, other locals, cells and the like.  A load also keeps its
 * op if the line changes before its reader, so that line events, and the
 * stack that f_lineno assignment sees at a line start, stay where they
 * were.
 *
 * Only LOAD_FAST_BORROW folds: optimize_load_fast() makes a load strong
 * when its value outlives the local's reference or escapes, as into a
 * store or a container, and a handler that reads a field as borrowed
 * relies on neither happening.  The value must be the reader's popped
 * input and nothing else may read it, so the temporary disappears with
 * the load. */

typedef struct {
    _PyRegOp *load;
    int reg;                // the fresh temporary the load defines
} pending_load;

/* The field of op that reads in[k], or -1 if in[k] is not a field that
 * may name a local and that the op consumes. */
static int
borrow_field(const _PyRegCfg *cfg, const _PyRegOp *op, int k)
{
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
    if (_PyIR_CALL_SHAPED(fmt->operands)) {
        // A call's operand words name any local that its handler reads
        // before it can run Python code (calls80, section 2)
        return k < op->nread && _PyRegOp_CallBorrows(op, k) ? k : -1;
    }
    if (fmt->borrow_mask == 0) {
        return -1;
    }
    int f = k - (op->nread - fmt->ninputs);
    if (k >= op->nread || k < op->nread - op->npop || f < 0
        || !(fmt->borrow_mask & (1 << f)))
    {
        return -1;
    }
    return f;
}

/* The local op writes, besides through dst, or -1: its oparg, if the
 * oparg's role says the handler stores to it, clears it or moves it out */
static int
written_local(const _PyRegOp *op)
{
    // SaveLocal names the local it vacates as its source
    if (op->opcode == ROP_OP_SaveLocal_Take) {
        return op->oparg;
    }
    int role = _PyStack_OpargRole(_PyRegCfg_FormatOf(op->opcode));
    if (role == _PyIR_ROLE_LOCAL_OUT || role == _PyIR_ROLE_LOCAL_CLEAR
        || role == _PyIR_ROLE_LOCAL_MOVE)
    {
        return op->oparg;
    }
    return -1;
}

static int
reads_count(const _PyRegCfg *cfg, const _PyRegOp *op, int v)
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
    // A staging move that allocation put before op reads its source
    if (op->nstage > 0) {
        const int *stage = &cfg->operands[_PyRegCfg_OpCold(cfg, op)->stage];
        for (int q = 0; q < op->nstage; q++) {
            n += stage[2 * q] == v;
        }
    }
    return n;
}

int
_PyRegPass_SetKeepAcrossCode(int keep)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int old = interp->ceval.jit_config.regcfg_keep_across_code;
    interp->ceval.jit_config.regcfg_keep_across_code = keep;
    return old;
}

int
_PyRegPass_CopyProp(_PyRegCfg *cfg)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int keep_across_code = interp != NULL
                           ? interp->ceval.jit_config.regcfg_keep_across_code : 0;
    pending_load pend_buf[64];
    pending_load *pend = cfg->nops <= 64
        ? pend_buf
        : PyMem_Malloc(Py_MAX(cfg->nops, 1) * sizeof(pending_load));
    if (pend == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    int npend = 0;
    for (int b = 0; b < cfg->nblocks; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        if (!blk->continued) {
            npend = 0;
        }
        for (int i = blk->start; i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == _PyReg_DEAD) {
                continue;
            }
            if (npend > 0) {
                int *in = _PyReg_IN(cfg, op);
                int written = written_local(op);
                int runs_code = !keep_across_code
                    && _PyStack_MayRunPython(_PyRegCfg_FormatOf(op->opcode),
                                             op->dst >= 0);
                int n = 0;
                for (int p = 0; p < npend; p++) {
                    _PyRegOp *load = pend[p].load;
                    int v = pend[p].reg;
                    if (_PyRegCfg_OpCold(cfg, load)->loc.lineno != cfg->op_cold[i].loc.lineno ||
                        load->except != op->except) {
                        continue;
                    }
                    int uses = reads_count(cfg, op, v);
                    if (uses == 0) {
                        // Nothing here reads it; the local must keep its value
                        if (load->oparg != written && load->oparg != op->dst
                            && !runs_code)
                        {
                            pend[n++] = pend[p];
                        }
                        continue;
                    }
                    if (uses != 1 || load->except != op->except) {
                        continue;
                    }
                    for (int k = 0; k < op->nread; k++) {
                        if (in[k] == v && borrow_field(cfg, op, k) >= 0) {
                            in[k] = load->oparg;
                            op->flags |= load->flags & _PyReg_SOURCE_ORIGIN;
                            load->opcode = _PyReg_DEAD;
                            load->flags |= _PyReg_LOAD_FOLDED;
                            _PyRegOpCold *lcold = _PyRegCfg_OpCold(cfg, load);
                            lcold->reader = i;
                            lcold->reader_k = k;
                        }
                    }
                }
                npend = n;
            }
            if (op->opcode == ROP_OP_LocalRead_Bound
                && is_fresh(cfg, _PyReg_OUT(cfg, op)[0]))
            {
                pend[npend].load = op;
                pend[npend].reg = _PyReg_OUT(cfg, op)[0];
                npend++;
            }
        }
    }
    if (pend != pend_buf) {
        PyMem_Free(pend);
    }
    return SUCCESS;
}


/* Store elimination (pass b).
 *
 * A STORE_FAST z of the value an op produces, where the op's format lets
 * dst name a local: the op writes z, and its handler releases z's old
 * value as STORE_FAST would.  The ops in between, if any, must not read or
 * write z, must not read the value, and must not raise, jump or run other
 * code, so that nothing can see z change early: if the producer itself
 * raises, as in z = f(z), z keeps its old value. */

/* Whether op reads or writes local z */
static int
touches_local(const _PyRegCfg *cfg, const _PyRegOp *op, int z)
{
    if (_PyRegOp_WritesLocal(cfg, op, z) || written_local(op) == z) {
        return 1;
    }
    // A handler that reads the slot its oparg names
    int role = _PyStack_OpargRole(_PyRegCfg_FormatOf(op->opcode));
    if ((role == _PyIR_ROLE_LOCAL_IN || role == _PyIR_ROLE_CELL)
        && op->oparg == z)
    {
        return 1;
    }
    return reads_count(cfg, op, z) > 0;
}

/* The op that may write the value of store into its local, or NULL */
static _PyRegOp *
store_producer(_PyRegCfg *cfg, int region_start, int s)
{
    _PyRegOp *store = &cfg->ops[s];
    int value = _PyReg_IN(cfg, store)[0];
    int z = store->oparg;
    if (value < cfg->nlocalsplus) {
        return NULL;
    }
    for (int i = s - 1; i >= region_start; i--) {
        _PyRegOp *op = &cfg->ops[i];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        const int *out = _PyReg_OUT(cfg, op);
        if (op->nout > 0 && out[op->nout - 1] == value) {
            return op;
        }
        // An unpack's outputs are all its targets', in any order
        if (op->nout > 1
            && _PyStack_IsDstSpan(_PyRegCfg_FormatOf(op->opcode)))
        {
            for (int j = 0; j < op->nout; j++) {
                if (out[j] == value) {
                    return op;
                }
            }
        }
        // An op that writes a local releases its old value, which may run
        // other code, as STORE_FAST does
        if (cfg->op_cold[i].loc.lineno != cfg->op_cold[s].loc.lineno || op->target >= 0
            || op->dst >= 0 || written_local(op) >= 0
            || (_PyRegCfg_FormatOf(op->opcode)->effects
                & (_PyIR_RAISES | _PyIR_ESCAPES))
            || reads_count(cfg, op, value) > 0 || touches_local(cfg, op, z))
        {
            return NULL;
        }
    }
    return NULL;
}

/* Find the nearest non-dead defining op of temporary slot v in [region_start, p_idx). */
static const _PyRegOp *
store_elim_find_def(const _PyRegCfg *cfg, int region_start, int p_idx, int v)
{
    for (int j = p_idx - 1; j >= region_start; j--) {
        const _PyRegOp *cand = &cfg->ops[j];
        if (cand->opcode == _PyReg_DEAD) {
            continue;
        }
        const int *out = _PyReg_OUT(cfg, cand);
        for (int o = 0; o < cand->nout; o++) {
            if (out[o] == v) {
                return cand;
            }
        }
    }
    return NULL;
}

/* Whether a value slot v produced in [region_start, idx) is guaranteed not to
 * be a dying temporary that can run Python finalizers when closed. */
static int
store_elim_slot_immortal_or_kept(const _PyRegCfg *cfg, int region_start,
                                 int idx, int v)
{
    if (v < cfg->nlocalsplus) {
        return 1;
    }
    const _PyRegOp *def = store_elim_find_def(cfg, region_start, idx, v);
    if (def == NULL) {
        return 0;
    }
    return def->opcode == PUSH_NULL ||
           def->opcode == ROP_OP_Const_Small ||
           def->opcode == ROP_OP_Const_Common ||
           def->opcode == ROP_OP_Const_Pool ||
           def->opcode == ROP_OP_GlobalRead_Generic ||
           def->opcode == ROP_OP_CellRead_Get;
}

/* Whether op's temporary inputs cannot trigger a Python finalizer after
 * frame.Publish writes op->dst: either op retires spent temporaries before
 * writing dst (Add, Binary, GetItem), moves inputs into a new container
 * without closing them (Build.Tuple, Build.List), pops no inputs (ForIter),
 * keeps its specialized local-store contract (GetAttr), or every consumed
 * input is a local/cell/freevar, a code-pinned constant, PUSH_NULL, or (for
 * Call's callable/self slots) a global/cell/module-attr/bound-method read on
 * a kept receiver.  Refusing to fold otherwise preserves upstream CPython and
 * FAST-vs-OPT parity when a temporary operand's __del__ inspects the target
 * local via f_locals. */
static int
store_elim_inputs_safe(const _PyRegCfg *cfg, int region_start,
                       const _PyRegOp *p)
{
    if (p->opcode == ROP_OP_Add_Generic ||
        p->opcode == ROP_OP_Binary_Generic ||
        p->opcode == ROP_OP_GetItem_Generic ||
        p->opcode == ROP_OP_GetAttr_Generic ||
        p->opcode == ROP_OP_ForIter_Generic ||
        p->opcode == ROP_OP_Build_Tuple ||
        p->opcode == ROP_OP_Build_List ||
        p->npop == 0)
    {
        return 1;
    }
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(p->opcode);
    int call_shaped = _PyIR_CALL_SHAPED(fmt->operands);
    const int *in = _PyReg_IN(cfg, p);
    int p_idx = (int)(p - cfg->ops);
    int first_pop = call_shaped ? 0 : (p->nread - p->npop);
    if (first_pop < 0) {
        first_pop = 0;
    }
    for (int k = first_pop; k < p->nread; k++) {
        int v = in[k];
        if (v < cfg->nlocalsplus) {
            continue;
        }
        const _PyRegOp *def = store_elim_find_def(cfg, region_start, p_idx, v);
        if (def == NULL) {
            return 0;
        }
        if (def->opcode == PUSH_NULL ||
            def->opcode == ROP_OP_Const_Small ||
            def->opcode == ROP_OP_Const_Common ||
            def->opcode == ROP_OP_Const_Pool)
        {
            continue;
        }
        if (call_shaped && k == 0 &&
            (def->opcode == ROP_OP_GlobalRead_Generic ||
             def->opcode == ROP_OP_CellRead_Get))
        {
            continue;
        }
        if (call_shaped && (k == 0 || k == 1) &&
            def->opcode == ROP_OP_GetMethod_Generic && def->nread >= 1 &&
            store_elim_slot_immortal_or_kept(cfg, region_start,
                                             (int)(def - cfg->ops),
                                             _PyReg_IN(cfg, def)[0]))
        {
            continue;
        }
        if (call_shaped && k == 0 &&
            def->opcode == ROP_OP_GetAttr_Generic && def->nread >= 1)
        {
            const _PyRegOp *recv = store_elim_find_def(
                cfg, region_start, (int)(def - cfg->ops), _PyReg_IN(cfg, def)[0]);
            if (recv != NULL && recv->opcode == ROP_OP_GlobalRead_Generic) {
                continue;
            }
        }
        return 0;
    }
    return 1;
}

int
_PyRegPass_StoreElim(_PyRegCfg *cfg)
{
    int region_start = 0;
    for (int b = 0; b < cfg->nblocks; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        if (!blk->continued) {
            region_start = blk->start;
        }
        for (int i = blk->start; i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode != ROP_OP_LocalWrite_Store) {
                continue;
            }
            _PyRegOp *p = store_producer(cfg, region_start, i);
            if (p == NULL
                || p->opcode == PUSH_NULL || p->dst >= 0
                || _PyRegCfg_OpCold(cfg, p)->loc.lineno != cfg->op_cold[i].loc.lineno)
            {
                continue;
            }
            const _PyStackFormat *fmt = _PyRegCfg_FormatOf(p->opcode);
            if (_PyStack_IsDstSpan(fmt)) {
                // The store of one of an unpack's outputs names that output
                // the local: the publish writes it and closes its old
                // binding with the others', after every target is written
                int *outs = _PyReg_OUT(cfg, p);
                int k = 0;
                while (k < p->nout && outs[k] != _PyReg_IN(cfg, op)[0]) {
                    k++;
                }
                int twice = 0;
                for (int j = 0; j < p->nout; j++) {
                    twice |= outs[j] == op->oparg;
                }
                if (k == p->nout || twice) {
                    continue;
                }
                outs[k] = op->oparg;
                op->opcode = _PyReg_DEAD;
                op->flags |= _PyReg_STORE_FOLDED;
                continue;
            }
            if (!(fmt->flags & _PyStack_STORE_DST) || fmt->dst == _PyStack_NO_DST
                || !store_elim_inputs_safe(cfg, region_start, p))
            {
                continue;
            }
            int j = fmt->flags & _PyStack_WINDOW ? fmt->dst
                                              : _PyRegOp_Through(p, fmt);
            // The result is the producer's last output, on top
            if (j != p->nout - 1) {
                continue;
            }
            p->dst = op->oparg;
            // `s += t` into the local that holds s: the word starts on the
            // family that appends in place (numeric.rop AppendText)
            if (p->opcode == ROP_OP_Binary_Generic
                && p->oparg == NB_INPLACE_ADD
                && _PyReg_IN(cfg, p)[0] == p->dst)
            {
                p->opcode = ROP_OP_AppendText_Generic;
            }
            // A jump's outputs stay canonical for its target, where the
            // handler leaves the slot of the result NULL
            if (!(p->target >= 0)) {
                _PyReg_OUT(cfg, p)[j] = op->oparg;
            }
            op->opcode = _PyReg_DEAD;
            op->flags |= _PyReg_STORE_FOLDED;
        }
    }
    return SUCCESS;
}


/* Neighbours.  The live op before or after op i in a region, and whether
 * a neighbour holds the line that an op would otherwise give. */

static _PyRegOp *
live_neighbour(_PyRegCfg *cfg, int start, int end, int i, int step)
{
    for (int j = i + step; j >= start && j < end; j += step) {
        if (cfg->ops[j].opcode != _PyReg_DEAD) {
            return &cfg->ops[j];
        }
    }
    return NULL;
}

/* Whether neighbour keeps the line event that op would otherwise give: it
 * is on the line under the same handler and either states its span or has
 * op's own, which is all that a propagated location can be. */
static int
holds_line(const _PyRegCfg *cfg, const _PyRegOp *neighbour, const _PyRegOp *op)
{
    if (neighbour == NULL) {
        return 0;
    }
    const _Py_SourceLocation *nloc = &_PyRegCfg_OpCold(cfg, neighbour)->loc;
    const _Py_SourceLocation *oloc = &_PyRegCfg_OpCold(cfg, op)->loc;
    return nloc->lineno == oloc->lineno &&
           neighbour->except == op->except &&
           ((neighbour->flags & _PyReg_SOURCE_ORIGIN) ||
            (nloc->end_lineno == oloc->end_lineno &&
             nloc->col_offset == oloc->col_offset &&
             nloc->end_col_offset == oloc->end_col_offset));
}


/* Truth folding in value context (pass d).
 *
 * "a.x and b" tests a copy of its first value and pops the value where it
 * goes on:
 *
 *     COPY 1; POP_JUMP_IF_FALSE L; POP_TOP; <b>; L:
 *
 * which translates to
 *
 *     <a.x> (v); Move.Copy c <- v; POP_JUMP_IF_FALSE <- c; POP_TOP v
 *
 * JUMP_IF_FALSE_OR_POP does all three: it keeps the value where it jumps
 * and releases it where it falls through.  The POP_TOP must be the next op
 * on the fall-through path, which only the jump reaches, and all three on
 * one line, so that no line's event goes.  For a value loaded from a
 * local the flowgraph turns the COPY into a second load, which copy
 * propagation folds into the jump:
 *
 *     LOAD_FAST x; POP_JUMP_IF_FALSE L <- x; POP_TOP; <b>; L:
 *
 * and the jump becomes JUMP_IF_FALSE_OR_POP of the first load's value.
 * Either way the producer of v gives the jump a fresh register to take. */

/* The retirement of v alone where jump falls through, on jump's line: the
 * Retire.Close that the POP_TOP after the jump became */
static _PyRegOp *
fall_through_pop(_PyRegCfg *cfg, int start, int end, _PyRegOp *jump, int v)
{
    int j = (int)(jump - cfg->ops);
    _PyRegOp *next = live_neighbour(cfg, start, end, j, 1);
    if (next == NULL || next->opcode != ROP_OP_Retire_Close
        || next->nread != 1 || next->nout != 0
        || _PyRegCfg_OpCold(cfg, next)->loc.lineno != cfg->op_cold[j].loc.lineno
        || _PyReg_IN(cfg, next)[0] != v)
    {
        return NULL;
    }
    return next;
}

/* Whether op is the BranchTruth that a POP_JUMP_IF_FALSE (0) or
 * POP_JUMP_IF_TRUE (1) became, which jumps when its operand is false or
 * true; -1 if it is not one */
static inline int
plain_branch_sense(const _PyRegOp *op)
{
    if (op->opcode != ROP_OP_BranchTruth_Generic) {
        return -1;
    }
    return op->oparg == ROP_BRANCHMODE_BRANCH_IF_FALSE ? 0
        : op->oparg == ROP_BRANCHMODE_BRANCH_IF_TRUE ? 1 : -1;
}

/* The mode of the BranchTruth that keeps its operand where the plain branch
 * jumps (JUMP_IF_FALSE_OR_POP, JUMP_IF_TRUE_OR_POP), or -1 */
static inline int
keep_mode(const _PyRegOp *jump)
{
    int sense = plain_branch_sense(jump);
    return sense < 0 ? -1
        : sense ? ROP_BRANCHMODE_BRANCH_KEEP_IF_TRUE : ROP_BRANCHMODE_BRANCH_KEEP_IF_FALSE;
}

/* The jump takes the value of prod's output v, which pop releases where
 * the jump falls through: prod gets a fresh register for the jump to take,
 * and the jump gives the value v where it goes */
static int
make_truth_jump(_PyRegCfg *cfg, _PyRegOp *prod, _PyRegOp *jump,
                _PyRegOp *pop)
{
    int in, out;
    RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, 1, &in));
    RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, 1, &out));
    int t = cfg->nvregs++;
    cfg->operands[out] = _PyReg_OUT(cfg, prod)[0];
    _PyReg_OUT(cfg, prod)[0] = t;
    cfg->operands[in] = t;
    jump->oparg = keep_mode(jump);
    jump->in = in;
    jump->out = out;
    jump->nread = jump->npop = 1;
    jump->nout = 1;
    jump->depth = pop->depth;
    jump->flags |= _PyReg_JUMP_OUTPUT;
    pop->opcode = _PyReg_DEAD;
    return SUCCESS;
}

/* LOAD_FAST x (v); POP_JUMP_IF_* <- x; POP_TOP v */
static int
fold_local_truth(_PyRegCfg *cfg, int start, int end, _PyRegOp *load)
{
    int v = _PyReg_OUT(cfg, load)[0];
    _PyRegOp *jump = live_neighbour(cfg, start, end,
                                    (int)(load - cfg->ops), 1);
    if (jump == NULL || keep_mode(jump) < 0 || jump->nread != 1
        || _PyRegCfg_OpCold(cfg, jump)->loc.lineno != _PyRegCfg_OpCold(cfg, load)->loc.lineno
        || _PyReg_IN(cfg, jump)[0] != load->oparg
        || !_PyReg_IS_CANON(cfg, v))
    {
        return SUCCESS;
    }
    _PyRegOp *pop = fall_through_pop(cfg, start, end, jump, v);
    if (pop == NULL) {
        return SUCCESS;
    }
    return make_truth_jump(cfg, load, jump, pop);
}

static int
truth_fold_region(_PyRegCfg *cfg, int start, int end)
{
    for (int i = start; i < end; i++) {
        _PyRegOp *copy = &cfg->ops[i];
        if (copy->opcode == ROP_OP_LocalRead_Bound && copy->nout == 1
            && copy->dst < 0)
        {
            RETURN_IF_ERROR(fold_local_truth(cfg, start, end, copy));
            continue;
        }
        if (copy->opcode != ROP_OP_Move_Copy || copy->nread != 1
            || copy->nout != 1)
        {
            continue;
        }
        int v = _PyReg_IN(cfg, copy)[0];
        _PyRegOp *prod = live_neighbour(cfg, start, end, i, -1);
        _PyRegOp *jump = live_neighbour(cfg, start, end, i, 1);
        if (prod == NULL || jump == NULL
            || _PyRegCfg_OpCold(cfg, jump)->loc.lineno != cfg->op_cold[i].loc.lineno
            || keep_mode(jump) < 0 || jump->nread != 1
            || _PyReg_IN(cfg, jump)[0] != _PyReg_OUT(cfg, copy)[0]
            || !_PyReg_IS_CANON(cfg, v) || prod->nout != 1
            || _PyReg_OUT(cfg, prod)[0] != v || prod->dst >= 0
            || reads_count(cfg, prod, v) != 1)
        {
            continue;
        }
        _PyRegOp *pop = fall_through_pop(cfg, start, end, jump, v);
        if (pop == NULL) {
            continue;
        }
        copy->opcode = _PyReg_DEAD;
        RETURN_IF_ERROR(make_truth_jump(cfg, prod, jump, pop));
    }
    return SUCCESS;
}

int
_PyRegPass_TruthFold(_PyRegCfg *cfg)
{
    return for_each_region_backward(cfg, truth_fold_region);
}


/* Constant slots (G6).
 *
 * An inline scalar constant (small or inline int, inline float, None, True,
 * False) or an immortal one that a register operand reads through a field
 * that may name a local becomes a hidden local, filled when the frame is
 * pushed (CO_FAST_CONST, _PyFrame_Initialize()): the load goes, as a load of
 * a local does under copy propagation, and the reader names the slot.  The
 * same conditions apply as there, less the rules about writes: nobody writes
 * a constant slot.  So a `return None` or an `n - 1` names a slot wherever
 * it is, in a loop or not.  The readers include a call's operand words,
 * which borrow like any register field (a constant slot is a local to
 * them).  A code object has at most CONST_SLOTS_MAX constant slots, given in
 * order of static use; window inputs (the BUILD_* ops, SEND) and every other
 * constant keep their loads.
 *
 * The slots follow the locals, cells and free variables, so the temporaries
 * move up, and so do the opargs that name them.  The pass runs after
 * compaction, which the caller repeats. */

#define CONST_SLOTS_MAX 8

typedef struct {
    int load;               // the op of the load
    int reader;
    int reader_k;
    uintptr_t bits;         // the constant
    PyValueBorrow value;
} const_fold;

/* Whether value may live in a constant slot: it needs no count, being an
 * inline scalar or an immortal object, so that the frame's slot holds it as
 * it is. */
static int
slot_value(PyValueBorrow value)
{
    return !PyValue_IsNull(value) && !PyValue_RefcountOnObject(value);
}

/* Whether load is a load of a constant that can live in a slot, and if so
 * its value and bits.  The frame borrows the value: it is not counted, so
 * that nothing needs to keep it alive. */
static int
const_of_load(const _PyRegOp *load, PyObject *consts, PyValueBorrow *value,
              uintptr_t *bits)
{
    if (load->opcode == ROP_OP_Const_Pool) {
        if (load->oparg >= PyTuple_GET_SIZE(consts)) {
            return 0;
        }
        *value = PyTuple_GET_VALUE(consts, load->oparg);
        if (!slot_value(*value)) {
            return 0;
        }
        *bits = _PyValue_Identity(*value);
        return 1;
    }
    if (load->opcode == ROP_OP_Const_Small) {
        *value = PyValue_Borrow(PyValue_FromInlineInt(load->oparg));
    }
    else if (load->opcode == ROP_OP_Const_Common
             && (load->oparg == CONSTANT_NONE || load->oparg == CONSTANT_TRUE
                 || load->oparg == CONSTANT_FALSE
                 || load->oparg == CONSTANT_MINUS_ONE
                 || load->oparg == CONSTANT_EMPTY_STR
                 || load->oparg == CONSTANT_EMPTY_TUPLE))
    {
        *value = PyValue_Borrow(
            _PyInterpreterState_GET()->common_consts[load->oparg]);
    }
    else {
        return 0;
    }
    *bits = _PyValue_Identity(*value);
    return 1;
}

static int
find_const_folds(_PyRegCfg *cfg, PyObject *consts, const_fold *folds_buf,
                 int folds_buf_cap, const_fold **folds, int *nfolds)
{
    pending_load pend_buf[64];
    pending_load *pend = cfg->nops <= 64
        ? pend_buf
        : PyMem_Malloc(Py_MAX(cfg->nops, 1) * sizeof(pending_load));
    *folds = cfg->nops <= folds_buf_cap
        ? folds_buf
        : PyMem_Malloc(Py_MAX(cfg->nops, 1) * sizeof(const_fold));
    if (pend == NULL || *folds == NULL) {
        if (pend != pend_buf) {
            PyMem_Free(pend);
        }
        if (*folds != folds_buf) {
            PyMem_Free(*folds);
        }
        *folds = NULL;
        PyErr_NoMemory();
        return ERROR;
    }
    *nfolds = 0;
    int npend = 0;
    for (int b = 0; b < cfg->nblocks; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        if (!blk->continued) {
            npend = 0;
        }
        for (int i = blk->start; i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == _PyReg_DEAD) {
                continue;
            }
            if (npend > 0) {
                int *in = _PyReg_IN(cfg, op);
                int n = 0;
                for (int p = 0; p < npend; p++) {
                    _PyRegOp *load = pend[p].load;
                    int v = pend[p].reg;
                    if (_PyRegCfg_OpCold(cfg, load)->loc.lineno != cfg->op_cold[i].loc.lineno ||
                        load->except != op->except) {
                        continue;
                    }
                    int uses = reads_count(cfg, op, v);
                    if (uses == 0) {
                        pend[n++] = pend[p];
                        continue;
                    }
                    if (uses != 1) {
                        continue;
                    }
                    for (int k = 0; k < op->nread; k++) {
                        if (in[k] == v && borrow_field(cfg, op, k) >= 0) {
                            const_fold *f = &(*folds)[(*nfolds)++];
                            f->load = (int)(load - cfg->ops);
                            f->reader = i;
                            f->reader_k = k;
                            const_of_load(load, consts, &f->value, &f->bits);
                        }
                    }
                }
                npend = n;
            }
            PyValueBorrow value;
            uintptr_t bits;
            if ((op->opcode == ROP_OP_Const_Pool
                 || op->opcode == ROP_OP_Const_Small
                 || op->opcode == ROP_OP_Const_Common)
                && is_fresh(cfg, _PyReg_OUT(cfg, op)[0])
                && const_of_load(op, consts, &value, &bits))
            {
                pend[npend].load = op;
                pend[npend].reg = _PyReg_OUT(cfg, op)[0];
                npend++;
            }
        }
    }
    if (pend != pend_buf) {
        PyMem_Free(pend);
    }
    return SUCCESS;
}

/* Move the registers from first_free up, and the opargs that name slots
 * from there, up by k. */
static void
shift_slots(_PyRegCfg *cfg, int first_free, int k)
{
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        int *in = _PyReg_IN(cfg, op);
        for (int j = 0; j < op->nread + op->nimplicit; j++) {
            if (in[j] >= first_free) {
                in[j] += k;
            }
        }
        int *out = _PyReg_OUT(cfg, op);
        for (int j = 0; j < op->nout; j++) {
            if (out[j] >= first_free) {
                out[j] += k;
            }
        }
        if (op->dst >= first_free) {
            op->dst += k;
        }
        if (op->nstage > 0) {
            int *stage = &cfg->operands[cfg->op_cold[i].stage];
            for (int j = 0; j < 2 * op->nstage; j++) {
                if (stage[j] >= first_free) {
                    stage[j] += k;
                }
            }
        }
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        int role = _PyStack_OpargRole(_PyRegCfg_FormatOf(op->opcode));
        if ((role == _PyIR_ROLE_LOCAL_IN || role == _PyIR_ROLE_LOCAL_OUT
             || role == _PyIR_ROLE_LOCAL_CLEAR || role == _PyIR_ROLE_LOCAL_MOVE
             || role == _PyIR_ROLE_CELL)
            && op->oparg >= first_free)
        {
            op->oparg += k;
        }
    }
    cfg->nlocalsplus += k;
    cfg->nvregs += k;
}

/* The discard slot, a hidden local that results nothing reads go to, after
 * the constant slots.  Every code has one. */
void
_PyRegPass_DiscardSlot(_PyRegCfg *cfg)
{
    shift_slots(cfg, cfg->nlocalsplus, 1);
}

int
_PyRegPass_ConstSlots(_PyRegCfg *cfg, PyObject *consts)
{
    const_fold folds_buf[64];
    const_fold *folds = NULL;
    int nfolds = 0;
    int nconst = 0;
    uintptr_t keys_buf[64];
    PyValueBorrow key_value_buf[64];
    int fold_slot_buf[64];
    uintptr_t *keys = keys_buf;
    PyValueBorrow *key_value = key_value_buf;
    int *fold_slot = fold_slot_buf;
    if (find_const_folds(cfg, consts, folds_buf, 64, &folds, &nfolds) < 0) {
        return ERROR;
    }
    if (nfolds == 0) {
        goto done;
    }
    // One slot per distinct constant, in order of use, while the frame fits
    if (nfolds > 64) {
        keys = PyMem_Malloc(nfolds * sizeof(uintptr_t));
        key_value = PyMem_Malloc(nfolds * sizeof(PyValueBorrow));
        fold_slot = PyMem_Malloc(nfolds * sizeof(int));
        if (keys == NULL || key_value == NULL || fold_slot == NULL) {
            PyErr_NoMemory();
            goto error;
        }
    }
    // less the discard slot
    int room = IR_MAX_SLOTS - 1 - cfg->nlocalsplus - cfg->ntemps;
    room = Py_MIN(room, CONST_SLOTS_MAX);
    for (int f = 0; f < nfolds; f++) {
        int j;
        for (j = 0; j < nconst && keys[j] != folds[f].bits; j++) {
        }
        if (j == nconst) {
            if (nconst >= room) {
                fold_slot[f] = -1;
                continue;
            }
            keys[nconst] = folds[f].bits;
            key_value[nconst] = folds[f].value;
            nconst++;
        }
        fold_slot[f] = j;
    }
    if (nconst == 0) {
        goto done;
    }
    int first_free = cfg->nlocalsplus;
    shift_slots(cfg, first_free, nconst);
    for (int f = 0; f < nfolds; f++) {
        if (fold_slot[f] < 0) {
            continue;
        }
        _PyRegOp *load = &cfg->ops[folds[f].load];
        _PyRegOp *reader = &cfg->ops[folds[f].reader];
        int slot = first_free + fold_slot[f];
        _PyReg_IN(cfg, reader)[folds[f].reader_k] = slot;
        load->oparg = slot;
        load->opcode = _PyReg_DEAD;
        load->flags |= _PyReg_LOAD_FOLDED;
        _PyRegOpCold *lcold = &cfg->op_cold[folds[f].load];
        lcold->reader = folds[f].reader;
        lcold->reader_k = folds[f].reader_k;
    }
    cfg->const_first = first_free;
    cfg->nconst = nconst;
    cfg->const_values = PyMem_Malloc(nconst * sizeof(PyValueBorrow));
    if (cfg->const_values == NULL) {
        PyErr_NoMemory();
        goto error;
    }
    memcpy(cfg->const_values, key_value, nconst * sizeof(PyValueBorrow));
done:
    if (folds != folds_buf) {
        PyMem_Free(folds);
    }
    if (keys != keys_buf) {
        PyMem_Free(keys);
    }
    if (key_value != key_value_buf) {
        PyMem_Free(key_value);
    }
    if (fold_slot != fold_slot_buf) {
        PyMem_Free(fold_slot);
    }
    return nconst;
error:
    if (folds != folds_buf) {
        PyMem_Free(folds);
    }
    if (keys != keys_buf) {
        PyMem_Free(keys);
    }
    if (key_value != key_value_buf) {
        PyMem_Free(key_value);
    }
    if (fold_slot != fold_slot_buf) {
        PyMem_Free(fold_slot);
    }
    return ERROR;
}


/* The names of a CALL_KW (pass f0).
 *
 * The call's last input is the tuple of its keyword names, which the
 * LOAD_CONST just before it pushes.  The call's word names the tuple by its
 * index in co_consts (calls80, section 1), so that load has no word of its
 * own: it is elided like a PUSH_NULL, which keeps its register and so its
 * slot, which nothing writes.  A call whose names are not so loaded cannot
 * be compiled. */

static int
kw_names_region(_PyRegCfg *cfg, int start, int end)
{
    for (int i = start; i < end; i++) {
        _PyRegOp *call = &cfg->ops[i];
        if (call->opcode != ROP_OP_CallKw_Generic) {
            continue;
        }
        int v = _PyReg_IN(cfg, call)[call->nread - 1];
        _PyRegOp *load = live_neighbour(cfg, start, end, i, -1);
        if (load == NULL || load->opcode != ROP_OP_Const_Pool || load->dst >= 0
            || load->nout != 1 || _PyReg_OUT(cfg, load)[0] != v
            || load->except != call->except)
        {
            PyErr_Format(PyExc_SystemError, "the names of the call at line "
                         "%d are not a constant", cfg->op_cold[i].loc.lineno);
            return ERROR;
        }
        cfg->op_cold[i].kwnames = load->oparg + 1;
        load->flags |= _PyReg_KWNAMES;
    }
    return SUCCESS;
}

int
_PyRegPass_KwNames(_PyRegCfg *cfg)
{
    return for_each_region_backward(cfg, kw_names_region);
}


/* PUSH_NULL goes (pass f).
 *
 * PUSH_NULL writes NULL into a temporary, and the NULL invariant
 * (register-ir.md section 1) says that a temporary nothing has written, or
 * that a handler has consumed, is NULL.  The op keeps its register and so
 * its slot, which compaction takes and the verifier checks like any other
 * (two live temporaries never share a slot), but the assembler gives it no
 * word.  If it alone holds its line, a NOP keeps the line's event. */

static int
elide_null_region(_PyRegCfg *cfg, int start, int end)
{
    for (int i = start; i < end; i++) {
        _PyRegOp *op = &cfg->ops[i];
        if (op->opcode != PUSH_NULL && !(op->flags & _PyReg_KWNAMES)) {
            continue;
        }
        assert(op->dst < 0 && op->nout == 1);
        _PyRegOp *before = live_neighbour(cfg, start, end, i, -1);
        _PyRegOp *after = live_neighbour(cfg, start, end, i, 1);
        int keeps_line = holds_line(cfg, before, op) || holds_line(cfg, after, op);
        op->flags |= _PyReg_ELIDED | (keeps_line ? 0 : _PyReg_ELIDED_NOP);
    }
    return SUCCESS;
}

int
_PyRegPass_ElideNull(_PyRegCfg *cfg)
{
    RETURN_IF_ERROR(for_each_region_backward(cfg, elide_null_region));
    // Unreachable code never runs, but must not name a handler that is gone
    for (int i = 0; i < cfg->nops; i++) {
        if (cfg->ops[i].opcode == PUSH_NULL) {
            cfg->ops[i].flags |= _PyReg_ELIDED;
        }
    }
    return SUCCESS;
}

/* This is logical producer provenance, not a test of the compacted slot.
 * Canonical registers can have several definitions. Intersect predecessor
 * facts before selecting a role, including the retained exception prefix. */
typedef struct {
    int nwords, nblocks, count, head, tail;
    uint64_t *entries;
    int *queue;
    uint8_t *reached, *queued;
} call_null_proof;

static inline int
call_null_get(const _PyRegCfg *cfg, const uint64_t *state, int v)
{
    int bit = v - cfg->nlocalsplus;
    return bit >= 0 && v < cfg->nvregs &&
        ((state[(unsigned)bit >> 6] >> ((unsigned)bit & 63)) & 1);
}

static inline void
call_null_set(const _PyRegCfg *cfg, uint64_t *state, int *nnull, int v, int value)
{
    int bit = v - cfg->nlocalsplus;
    if (bit >= 0 && v < cfg->nvregs) {
        unsigned idx = (unsigned)bit >> 6;
        uint64_t mask = UINT64_C(1) << ((unsigned)bit & 63);
        uint64_t old = state[idx];
        if (value) {
            if (!(old & mask)) {
                state[idx] = old | mask;
                (*nnull)++;
            }
        }
        else if (old & mask) {
            state[idx] = old & ~mask;
            (*nnull)--;
        }
    }
}

static inline int
call_null_load_entry(uint64_t *state, const uint64_t *entry, int nwords,
                     int work_words, int prev_nnull)
{
    if (prev_nnull > 0 && work_words > nwords) {
        memset(state + nwords, 0, (size_t)(work_words - nwords) * sizeof(uint64_t));
    }
    int nnull = 0;
    for (int w = 0; w < nwords; w++) {
        uint64_t v = entry[w];
        state[w] = v;
        while (v != 0) {
            v &= v - 1;
            nnull++;
        }
    }
    return nnull;
}

static void
call_null_merge(call_null_proof *proof, int block, const uint64_t *state,
                int limit)
{
    uint64_t *entry = proof->entries + (size_t)block * proof->nwords;
    int changed = !proof->reached[block];
    for (int w = 0; w < proof->nwords; w++) {
        int bits = Py_MIN(Py_MAX(limit - w * 64, 0), 64);
        uint64_t mask = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
        uint64_t incoming = state[w] & mask;
        uint64_t next = proof->reached[block] ? entry[w] & incoming : incoming;
        changed |= entry[w] != next;
        entry[w] = next;
    }
    proof->reached[block] = 1;
    if (changed && !proof->queued[block]) {
        proof->queued[block] = 1;
        proof->queue[proof->tail] = block;
        proof->tail = (proof->tail + 1) % proof->nblocks;
        proof->count++;
    }
}

static inline void
call_null_step(_PyRegCfg *cfg, _PyRegOp *op, uint64_t *state, int *nnull,
               uint8_t *outputs)
{
    if (*nnull == 0) {
        if (op->opcode != PUSH_NULL) {
            return;
        }
        if (op->nout == 1 && op->npop == 0 && !(op->flags & _PyReg_MOVES)) {
            call_null_set(cfg, state, nnull, _PyReg_OUT(cfg, op)[0], 1);
            return;
        }
    }
    int *in = _PyReg_IN(cfg, op), *out = _PyReg_OUT(cfg, op);
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
    int through = _PyStack_Extent(fmt->through, op->oparg);
    for (int j = 0; j < op->nout; j++) {
        int value = 0;
        if (op->opcode == PUSH_NULL) {
            value = 1;
        }
        else if (op->opcode == COPY || op->opcode == ROP_OP_Move_Copy) {
            int k = j < op->nread ? j : 0;
            value = call_null_get(cfg, state, in[k]);
        }
        else if (op->flags & _PyReg_MOVES) {
            value = call_null_get(cfg, state, in[j]);
        }
        else if (op->opcode == SWAP) {
            int k = j == 0 ? op->nread - 1 : j == op->nout - 1 ? 0 : j;
            value = call_null_get(cfg, state, in[k]);
        }
        else if (j < through && j < op->nread) {
            value = call_null_get(cfg, state, in[j]);
        }
        outputs[j] = (uint8_t)value;
    }
    for (int k = op->nread - op->npop; k < op->nread; k++) {
        call_null_set(cfg, state, nnull, in[k], 0);
    }
    // A move takes its sources
    for (int k = 0; (op->flags & _PyReg_MOVES) && k < op->nout; k++) {
        call_null_set(cfg, state, nnull, in[k], 0);
    }
    for (int j = 0; j < op->nout; j++) {
        call_null_set(cfg, state, nnull, out[j], outputs[j]);
    }
}

static int
call_roles(_PyRegCfg *cfg, int verify)
{
    int n = cfg->nblocks;
    if (n == 0) {
        return SUCCESS;
    }
    int needed = 0;
    int has_push_null = 0;
    int max_outputs = 1;
    const _PyRegOp *const ops = cfg->ops;
    for (int i = 0; i < cfg->nops; i++) {
        const _PyRegOp *op = &ops[i];
        int opcode = op->opcode;
        if (opcode == PUSH_NULL) {
            has_push_null = 1;
        }
        needed |= verify
            ? (op->flags & (_PyReg_CALL_NO_SELF | _PyReg_CALL_NO_KWARGS)) != 0
            : opcode == ROP_OP_Call_Generic || opcode == ROP_OP_CallKw_Generic ||
              opcode == ROP_OP_CallEx_Generic;
        if (op->nout > max_outputs) {
            max_outputs = op->nout;
        }
    }
    if (!needed) {
        return SUCCESS;
    }
    const int role_mask = _PyReg_CALL_NO_SELF | _PyReg_CALL_NO_KWARGS;
    if (!has_push_null) {
        if (verify) {
            PyErr_SetString(PyExc_SystemError,
                            "call role lacks virtual NULL provenance");
            return ERROR;
        }
        for (int i = 0; i < cfg->nops; i++) {
            cfg->ops[i].flags &= ~role_mask;
        }
        return SUCCESS;
    }
    int canonical = Py_MIN(cfg->ncanon, IR_MAX_SLOTS);
    int nwords = Py_MAX(1, (canonical + 63) / 64);
    int nbits = cfg->nvregs - cfg->nlocalsplus;
    int work_words = Py_MAX(1, nbits / 64 + (nbits % 64 != 0));
    if ((size_t)n > SIZE_MAX / sizeof(uint64_t) / nwords) {
        PyErr_NoMemory();
        return ERROR;
    }
    uint64_t state_buf[16];
    uint8_t outputs_buf[32];
    uint64_t *state = work_words <= 16
        ? state_buf
        : PyMem_Calloc((size_t)work_words, sizeof(uint64_t));
    uint8_t *outputs = max_outputs <= 32
        ? outputs_buf
        : PyMem_New(uint8_t, max_outputs);
    if (state == NULL || outputs == NULL) {
        if (state != state_buf) PyMem_Free(state);
        if (outputs != outputs_buf) PyMem_Free(outputs);
        PyErr_NoMemory();
        return ERROR;
    }
    if (state == state_buf) {
        memset(state, 0, (size_t)work_words * sizeof(uint64_t));
    }

    /* Single acyclic region fast path: one forward pass with zero worklist. */
    int single_region = !cfg->blocks[0].is_target && !cfg->blocks[0].is_handler;
    for (int b = 1; single_region && b < n; b++) {
        if (!cfg->blocks[b].continued) {
            single_region = 0;
        }
    }
    if (single_region) {
        int nnull = 0;
        int result = SUCCESS;
        for (int i = cfg->blocks[0].start; i < cfg->blocks[n - 1].end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == _PyReg_DEAD) {
                continue;
            }
            int roles = 0;
            if (nnull > 0 && (op->opcode == ROP_OP_Call_Generic ||
                              op->opcode == ROP_OP_CallKw_Generic ||
                              op->opcode == ROP_OP_CallEx_Generic))
            {
                int *in = _PyReg_IN(cfg, op);
                if (op->opcode == ROP_OP_CallEx_Generic) {
                    if (call_null_get(cfg, state, in[3])) {
                        roles |= _PyReg_CALL_NO_KWARGS;
                    }
                }
                else if (call_null_get(cfg, state, in[1])) {
                    roles |= _PyReg_CALL_NO_SELF;
                }
            }
            if (verify) {
                if ((op->flags & role_mask) & ~roles) {
                    PyErr_SetString(PyExc_SystemError,
                                    "call role lacks virtual NULL provenance");
                    result = ERROR;
                    break;
                }
            }
            else {
                op->flags = (op->flags & ~role_mask) | roles;
            }
            call_null_step(cfg, op, state, &nnull, outputs);
        }
        if (state != state_buf) PyMem_Free(state);
        if (outputs != outputs_buf) PyMem_Free(outputs);
        return result;
    }

    uint64_t entries_buf[128];
    int queue_buf[128];
    uint8_t reached_buf[256];
    size_t entries_len = (size_t)n * (size_t)nwords;
    call_null_proof proof = {.nwords = nwords, .nblocks = n};
    proof.entries = entries_len <= 128
        ? entries_buf
        : PyMem_Calloc(entries_len, sizeof(uint64_t));
    proof.queue = n <= 128 ? queue_buf : PyMem_New(int, n);
    proof.reached = n <= 128 ? reached_buf : PyMem_Calloc((size_t)n * 2, 1);
    int result = ERROR;
    if (proof.entries == NULL || proof.queue == NULL || proof.reached == NULL) {
        PyErr_NoMemory();
        goto done;
    }
    if (proof.entries == entries_buf) {
        memset(proof.entries, 0, entries_len * sizeof(uint64_t));
    }
    if (proof.reached == reached_buf) {
        memset(proof.reached, 0, (size_t)n * 2);
    }
    proof.queued = proof.reached + n;
    call_null_merge(&proof, 0, state, canonical);
    int nnull = 0;
    while (proof.count) {
        int b = proof.queue[proof.head];
        proof.head = (proof.head + 1) % n;
        proof.count--;
        proof.queued[b] = 0;
        assert(!cfg->blocks[b].continued);
        int next = b + 1;
        while (next < n && cfg->blocks[next].continued) {
            next++;
        }
        /* Fresh registers are defined before use within this region. Each
         * definition replaces its fact, so only canonical entry bits join. */
        nnull = call_null_load_entry(state, proof.entries + (size_t)b * nwords,
                                     nwords, work_words, nnull);
        for (int i = cfg->blocks[b].start; i < cfg->blocks[next - 1].end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == _PyReg_DEAD) {
                continue;
            }
            if (op->except >= 0) {
                _PyRegBlock *handler = &cfg->blocks[op->except];
                int depth = handler->startdepth - 1 - handler->preserve_lasti;
                call_null_merge(&proof, op->except, state, depth);
            }
            call_null_step(cfg, op, state, &nnull, outputs);
            const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
            if ((fmt->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) &&
                !(fmt->flags & _PyIR_NAMES_TARGET))
            {
                call_null_merge(&proof, op->target, state, canonical);
            }
        }
        if (cfg->blocks[next - 1].falls_through) {
            call_null_merge(&proof, next, state, canonical);
        }
    }
    /* Only the stable meet can select a canonical input role. */
    for (int b = 0; b < n; b++) {
        if (cfg->blocks[b].continued) {
            continue;
        }
        int next = b + 1;
        while (next < n && cfg->blocks[next].continued) {
            next++;
        }
        nnull = call_null_load_entry(state, proof.entries + (size_t)b * nwords,
                                     nwords, work_words, nnull);
        for (int i = cfg->blocks[b].start; i < cfg->blocks[next - 1].end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == _PyReg_DEAD) {
                continue;
            }
            int roles = 0;
            if (nnull > 0 && proof.reached[b] &&
                (op->opcode == ROP_OP_Call_Generic ||
                 op->opcode == ROP_OP_CallKw_Generic ||
                 op->opcode == ROP_OP_CallEx_Generic))
            {
                // CALL_FUNCTION_EX has no self operand, whatever its
                // reserved input is; its kwargs input may be absent
                int *in = _PyReg_IN(cfg, op);
                if (op->opcode == ROP_OP_CallEx_Generic) {
                    if (call_null_get(cfg, state, in[3])) {
                        roles |= _PyReg_CALL_NO_KWARGS;
                    }
                }
                else if (call_null_get(cfg, state, in[1])) {
                    roles |= _PyReg_CALL_NO_SELF;
                }
            }
            if (verify) {
                if ((op->flags & role_mask) & ~roles) {
                    PyErr_SetString(PyExc_SystemError,
                                    "call role lacks virtual NULL provenance");
                    goto done;
                }
            }
            else {
                op->flags = (op->flags & ~role_mask) | roles;
            }
            call_null_step(cfg, op, state, &nnull, outputs);
        }
    }
    result = SUCCESS;
done:
    if (proof.entries != entries_buf) PyMem_Free(proof.entries);
    if (state != state_buf) PyMem_Free(state);
    if (proof.queue != queue_buf) PyMem_Free(proof.queue);
    if (proof.reached != reached_buf) PyMem_Free(proof.reached);
    if (outputs != outputs_buf) PyMem_Free(outputs);
    return result;
}

int
_PyRegPass_CallRoles(_PyRegCfg *cfg)
{
    return call_roles(cfg, 0);
}

int
_PyRegCfg_VerifyCallRoles(_PyRegCfg *cfg)
{
    return call_roles(cfg, 1);
}
