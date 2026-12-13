/* The register CFG (InternalDocs/compiler.md): construction, formats,
 * debug dump and pipeline driver.  Translation is in Python/regcfg/translate.c
 * and Python/regcfg/rules.c, the passes in Python/regcfg/passes.c, compaction
 * and move resolution in Python/regcfg/compact.c, and liveness and
 * verification in Python/regcfg/verify.c.  Include/internal/pycore_regcfg.h
 * describes the representation.
 *
 * The flowgraph optimiser hands over its blocks in layout order after it
 * has finished (_PyCfg_OptimizedCfgToRegCfg() in Python/flowgraph.c): the
 * pseudo-instructions are gone, the jumps are normalised and
 * optimize_load_fast() has decided which loads borrow.  _PyRegCfg_Build()
 * then
 *
 *   1. translates every stack op into register ops over value identities
 *      (_PyRegCfg_Translate());
 *   2. runs the passes, once each, in a fixed order (run_passes());
 *   3. computes liveness and assigns each temporary a frame slot
 *      (_PyRegCfg_Compact()).
 *
 * Debug builds verify the CFG after each pass, and every build checks what
 * the encoding relies on after compaction.
 */

#include "Python.h"

#include "pycore_ir.h"                // _PyIR_FormatOf()
#include "jit_log.h"           // _PyJitLog_ChannelOn(), JIT_LOG_CONT()
#include "jit_pipeline.h"      // _PyJitPassMeta, _PyJIT_PASS_F_REQUIRED
#include "pycore_lock.h"              // _PyOnceFlag, _PyOnceFlag_CallOnce()
#include "pycore_opcode_metadata.h"   // _PyOpcode_OpName
#include "pycore_opcode_utils.h"      // IS_PSEUDO_INSTR()
#include "pycore_pystate.h"           // _PyInterpreterState_GET()
#include "pycore_regcfg.h"
#include "pycore_regcfg_metadata.h"   // _PyStack_Formats
#include "pycore_rop_metadata.h"      // ROP_CFG_IS_ARM()

#include "internal.h"

/* Building */

_PyRegCfg *
_PyRegCfg_New(int nlocalsplus, int maxdepth)
{
    _PyRegCfg *cfg = PyMem_Calloc(1, sizeof(_PyRegCfg));
    if (cfg == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    cfg->nlocalsplus = nlocalsplus;
    cfg->maxdepth = maxdepth;
    cfg->ncanon = IR_MAX_SLOTS;
    cfg->nvregs = _PyReg_FRESH0(cfg);
    return cfg;
}

void
_PyRegCfg_Free(_PyRegCfg *cfg)
{
    if (cfg == NULL) {
        return;
    }
    PyMem_Free(cfg->ops);
    PyMem_Free(cfg->op_cold);
    PyMem_Free(cfg->operands);
    PyMem_Free(cfg->blocks);
    PyMem_Free(cfg->slot);
    PyMem_Free(cfg->const_values);
    PyMem_Free(cfg);
}

static int
kwargs_read(const _PyRegOp *op, int slot)
{
    return op->oparg == slot &&
        (op->opcode == LOAD_FAST || op->opcode == LOAD_FAST_CHECK ||
         op->opcode == LOAD_FAST_BORROW);
}

/* Run before conversion and load folding. An immutable kwargs binding needs
 * a barrier on its read paths only; unrelated local loads keep their ABI. */
int
_PyRegCfg_PrepareKwargs(_PyRegCfg *cfg, int slot)
{
    int reads = 0;
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        if (op->oparg != slot) {
            continue;
        }
        if (kwargs_read(op, slot)) {
            reads++;
        }
        else if (OPCODE_HAS_LOCAL(op->opcode) || op->opcode == MAKE_CELL ||
                 op->opcode == LOAD_DEREF || op->opcode == STORE_DEREF ||
                 op->opcode == DELETE_DEREF || op->opcode == LOAD_CLOSURE)
        {
            return SUCCESS;
        }
    }
    _PyRegOp *ops = PyMem_Calloc((size_t)cfg->nops + reads, sizeof(*ops));
    _PyRegOpCold *op_cold = PyMem_Calloc((size_t)cfg->nops + reads, sizeof(*op_cold));
    if (ops == NULL || op_cold == NULL) {
        PyMem_Free(ops);
        PyMem_Free(op_cold);
        PyErr_NoMemory();
        return ERROR;
    }
    int next = 0;
    for (int b = 0; b < cfg->nblocks; b++) {
        _PyRegBlock *block = &cfg->blocks[b];
        int start = block->start, end = block->end;
        block->start = next;
        for (int i = start; i < end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            const _PyRegOpCold *cold = &cfg->op_cold[i];
            if (kwargs_read(op, slot)) {
                ops[next] = (_PyRegOp) {
                    .opcode = MATERIALIZE_KWARGS,
                    .oparg = slot,
                    .target = -1,
                    .except = op->except,
                    .dst = -1,
                };
                op_cold[next] = (_PyRegOpCold) {
                    .loc = cold->loc,
                    .srcoff = cold->srcoff,
                    .reader = -1,
                };
                next++;
            }
            ops[next] = *op;
            op_cold[next] = *cold;
            next++;
        }
        block->end = next;
    }
    PyMem_Free(cfg->ops);
    PyMem_Free(cfg->op_cold);
    cfg->ops = ops;
    cfg->op_cold = op_cold;
    cfg->nops = cfg->aops = next;
    cfg->virtual_kwargs = 1;
    return SUCCESS;
}

int
_PyRegCfg_GrowSlow(void **array, int *alloc, int needed, size_t item)
{
    int n = Py_MAX(32, *alloc);
    while (n < needed) {
        if (n > INT_MAX / 2) {
            PyErr_NoMemory();
            return ERROR;
        }
        n *= 2;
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

int
_PyRegCfg_GrowOpsSlow(_PyRegOp **ops, _PyRegOpCold **cold, int *alloc, int needed)
{
    int n = Py_MAX(32, *alloc);
    while (n < needed) {
        if (n > INT_MAX / 2) {
            PyErr_NoMemory();
            return ERROR;
        }
        n *= 2;
    }
    _PyRegOp *new_ops = PyMem_Realloc(*ops, (size_t)n * sizeof(_PyRegOp));
    if (new_ops == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    *ops = new_ops;
    _PyRegOpCold *new_cold = PyMem_Realloc(*cold, (size_t)n * sizeof(_PyRegOpCold));
    if (new_cold == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    *cold = new_cold;
    *alloc = n;
    return SUCCESS;
}

/* Add a block after the others.  handler_depth is the stack depth at its
 * entry if it is an exception handler, exception and lasti included, or
 * -1; depth_hint is the depth that the flowgraph found, which only
 * unreachable code uses, or -1. */
int
_PyRegCfg_AddBlock(_PyRegCfg *cfg, int handler_depth, int preserve_lasti,
                   int depth_hint)
{
    RETURN_IF_ERROR(_PyRegCfg_Grow((void **)&cfg->blocks, &cfg->ablocks,
                         cfg->nblocks + 1, sizeof(_PyRegBlock)));
    _PyRegBlock *b = &cfg->blocks[cfg->nblocks++];
    *b = (_PyRegBlock){
        .start = cfg->nops,
        .end = cfg->nops,
        .startdepth = handler_depth,
        .word = depth_hint,   // until mark_blocks() has the depths
        .is_handler = handler_depth >= 0,
        .preserve_lasti = preserve_lasti != 0,
    };
    return SUCCESS;
}

/* Add a stack instruction to the last block.  target and except are block
 * indices or -1. */
int
_PyRegCfg_AddInstr(_PyRegCfg *cfg, int opcode, int oparg,
                   _Py_SourceLocation loc, int srcoff, int target, int except)
{
    assert(cfg->nblocks > 0);
    RETURN_IF_ERROR(_PyRegCfg_GrowOps(&cfg->ops, &cfg->op_cold, &cfg->aops,
                                      cfg->nops + 1));
    int self = cfg->nblocks - 1;
    // The direction of an unconditional jump follows from the layout
    if (opcode == JUMP) {
        opcode = target > self ? JUMP_FORWARD : JUMP_BACKWARD;
    }
    else if (opcode == JUMP_NO_INTERRUPT) {
        opcode = target > self ? JUMP_FORWARD : JUMP_BACKWARD_NO_INTERRUPT;
    }
    assert(!IS_PSEUDO_INSTR(opcode));
    int op_idx = cfg->nops++;
    _PyRegOp *op = &cfg->ops[op_idx];
    *op = (_PyRegOp){
        .opcode = opcode,
        .oparg = oparg,
        .dst = -1,
        // The oparg names a word: the target, or for END_ASYNC_FOR the SEND
        .target = (_PyRegCfg_FormatOf(opcode)->flags
                   & (_PyIR_JUMPS | _PyIR_FORWARD)) ? target : -1,
        .except = except,
        .depth = -1,
        .fb = -1,
    };
    cfg->op_cold[op_idx] = (_PyRegOpCold){
        .loc = loc,
        .srcoff = srcoff,
        .reader = -1,
    };
    cfg->blocks[self].end = cfg->nops;
    return SUCCESS;
}

int
_PyRegCfg_AddOperands(_PyRegCfg *cfg, int n, int *index)
{
    RETURN_IF_ERROR(_PyRegCfg_Grow((void **)&cfg->operands, &cfg->aoperands,
                         cfg->noperands + n, sizeof(int)));
    *index = cfg->noperands;
    cfg->noperands += n;
    return SUCCESS;
}

void
_PyRegCfg_RenameOps(_PyRegCfg *cfg, _PyRegOp *ops, int from_op, int to_op,
           int from, int to)
{
    for (int i = from_op; i < to_op; i++) {
        _PyRegOp *op = &ops[i];
        int *in = &cfg->operands[op->in];
        for (int k = 0; k < op->nread + op->nimplicit; k++) {
            if (in[k] == from) {
                in[k] = to;
            }
        }
        int *out = &cfg->operands[op->out];
        for (int j = 0; j < op->nout; j++) {
            if (out[j] == from) {
                out[j] = to;
            }
        }
        if (op->nstage > 0) {
            int *stage = &cfg->operands[_PyRegCfg_OpCold(cfg, op)->stage];
            for (int q = 0; q < op->nstage; q++) {
                if (stage[2 * q] == from) {
                    stage[2 * q] = to;
                }
            }
        }
    }
}

void
_PyRegCfg_Rename(_PyRegCfg *cfg, int b, int from, int to)
{
    int start = b;
    while (start > 0 && cfg->blocks[start].continued) {
        start--;
    }
    int end = b + 1;
    while (end < cfg->nblocks && cfg->blocks[end].continued) {
        end++;
    }
    _PyRegCfg_RenameOps(cfg, cfg->ops, cfg->blocks[start].start,
                         cfg->blocks[end - 1].end, from, to);
}


/* Formats */

const _PyStackFormat *const _PyRegCfg_StackFormats = _PyStack_Formats;
const _PyStackFormat *_PyRegCfg_ArmFormats = NULL;

static _PyStackFormat arm_formats_cache[IR_NUM_HANDLERS];
static _PyOnceFlag arm_formats_once = {0};

/* The translator's row of an arm: its word format's flags, effects, imm and
 * operands, its fields' translator roles (_PyRegCfg_ArmRole), and the
 * inputs and result those roles give.  A window's result is part 2 of its
 * group, and part 0 passes through where the family's edge 0 keeps it. */
static void
compute_arm_format(int handler, _PyStackFormat *row)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    memset(row, 0, sizeof(*row));
    row->flags = fmt->flags & ~_PyIR_GROUP_OUT;
    row->effects = fmt->effects;
    row->imm = fmt->imm;
    row->operands = fmt->operands;
    row->through = (_PyStackExtent){0, _PyStack_EXT_FIXED};
    int window = -1, result = 0, own_dst = 0, ninputs = 0;
    for (int f = 0; f < 4; f++) {
        int role = _PyRegCfg_ArmRole(fmt, f);
        row->roles[f] = (uint8_t)role;
        if (role == _PyIR_ROLE_GROUP) {
            window = f;
        }
        else if (role >= _PyIR_ROLE_SRC) {
            ninputs += fmt->roles[f] == _PyIR_ROLE_GROUP ? fmt->group : 1;
        }
        else if (role == _PyIR_ROLE_DST) {
            result = 1;
            own_dst |= fmt->roles[f] == _PyIR_ROLE_DST;
        }
    }
    row->ninputs = (uint8_t)ninputs;
    row->borrow_mask = (uint8_t)((1 << ninputs) - 1);
    if (window >= 0) {
        int kept = ((fmt->edges >> (2 * window)) & 3) == _PyIR_HOME_PRESERVE;
        row->flags |= _PyStack_WINDOW;
        row->dst = 2;
        row->through.k = (int8_t)((fmt->normal & 1) && kept);
    }
    else {
        row->dst = result ? (int8_t)-ninputs : _PyStack_NO_DST;
    }
    if (window >= 0 || own_dst) {
        row->flags |= _PyStack_STORE_DST | _PyStack_DISCARDS;
    }
}

static int
init_arm_formats_cache(void *Py_UNUSED(arg))
{
    for (int h = 0; h < IR_NUM_HANDLERS; h++) {
        if (_PyIR_Formats[h].flags & _PyIR_VALID) {
            compute_arm_format(h, &arm_formats_cache[h]);
        }
    }
    _Py_atomic_store_ptr_release(&_PyRegCfg_ArmFormats, arm_formats_cache);
    return 0;
}

const _PyStackFormat *
_PyRegCfg_ArmFormatSlow(int handler)
{
    (void)_PyOnceFlag_CallOnce(&arm_formats_once, init_arm_formats_cache, NULL);
    assert(handler >= 0 && handler < IR_NUM_HANDLERS);
    assert(_PyIR_Formats[handler].flags & _PyIR_VALID);
    return &arm_formats_cache[handler];
}

const _PyStackFormat *
_PyRegCfg_FormatInto(int opcode, _PyStackFormat *row)
{
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(opcode);
    if (ROP_CFG_IS_ARM(opcode) && row != NULL) {
        *row = *fmt;
        return row;
    }
    return fmt;
}

void
_PyRegCfg_ArmFormat(int handler, _PyStackFormat *row)
{
    const _PyStackFormat *tbl =
        (const _PyStackFormat *)_Py_atomic_load_ptr_acquire(&_PyRegCfg_ArmFormats);
    if (tbl != NULL) {
        assert(handler >= 0 && handler < IR_NUM_HANDLERS);
        assert(_PyIR_Formats[handler].flags & _PyIR_VALID);
        *row = tbl[handler];
        return;
    }
    *row = *_PyRegCfg_ArmFormatSlow(handler);
}


/* Slots of an op's fields */

void
_PyRegCfg_OpSlots(const _PyRegCfg *cfg, const _PyRegOp *op,
                  _PyRegSlots *slots)
{
    _PyRegCfg_OpSlotsWithFmt(cfg, op, _PyRegCfg_FormatOf(op->opcode), slots);
}


/* A listing of the CFG, for debugging: set PYTHONREGCFGDUMP=1. */
static void
dump_reg(const PyInterpreterState *interp, const _PyRegCfg *cfg, int v)
{
    if (v < cfg->nlocalsplus) {
        JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " L%d", v);
    }
    else if (v < _PyReg_FRESH0(cfg)) {
        JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " C%d", v - cfg->nlocalsplus);
    }
    else {
        JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " t%d", v - _PyReg_FRESH0(cfg));
    }
    if (v >= cfg->nlocalsplus && cfg->slot != NULL) {
        JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, "@%d", _PyRegCfg_Slot(cfg, v));
    }
}

static void
dump(const PyInterpreterState *interp, const _PyRegCfg *cfg, const char *after)
{
    JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG,
                 "--- register CFG after %s (nlocalsplus %d)\n", after,
                 cfg->nlocalsplus);
    for (int b = 0; b < cfg->nblocks; b++) {
        const _PyRegBlock *blk = &cfg->blocks[b];
        JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, "%B depth %d%s%s%s%s\n",
                     b, blk->startdepth,
                     blk->continued ? " continued" : "",
                     blk->is_handler ? " handler" : "",
                     blk->reachable ? "" : " unreachable",
                     blk->falls_through ? "" : " ends");
        for (int i = blk->start; i < blk->end; i++) {
            const _PyRegOp *op = &cfg->ops[i];
            const _PyRegOpCold *cold = &cfg->op_cold[i];
            const char *name = op->opcode == _PyReg_DEAD ? "(dead)"
                               : op->opcode >= ROP_CFG_BASE ? "(arm)"
                               : _PyOpcode_OpName[op->opcode];
            JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, "  %4d %-24s %3d",
                         cold->loc.lineno, name, op->oparg);
            const int *out = _PyReg_OUT(cfg, op);
            for (int j = 0; j < op->nout; j++) {
                dump_reg(interp, cfg, out[j]);
            }
            if (op->dst >= 0) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " dst=L%d", op->dst);
            }
            JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " <-");
            const int *in = _PyReg_IN(cfg, op);
            for (int k = 0; k < op->nread + op->nimplicit; k++) {
                if (k == op->nread) {
                    JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " |");
                }
                dump_reg(interp, cfg, in[k]);
            }
            if (op->target >= 0) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " -> %B", op->target);
            }
            if (op->except >= 0) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " except %B", op->except);
            }
            if (op->flags & _PyReg_MOVES) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " moves");
            }
            for (int q = 0; q < op->nstage; q++) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, q ? "," : " staged");
                dump_reg(interp, cfg, cfg->operands[cold->stage + 2 * q]);
                JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " ->");
                dump_reg(interp, cfg, cfg->operands[cold->stage + 2 * q + 1]);
            }
            if (op->opcode != _PyReg_DEAD && op->nread == 0
                && (_PyRegCfg_FormatOf(op->opcode)->flags
                    & _PyStack_WINDOW))
            {
                JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " base %d", op->base);
            }
            for (int q = 0; q < op->nrecipe; q++) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, q ? "," : " recipe");
                if (op->flags & _PyReg_SLOT_RECIPE) {
                    JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " %d->%d",
                                 cfg->operands[cold->recipe + 2 * q],
                                 cfg->operands[cold->recipe + 2 * q + 1]);
                }
                else {
                    JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, " C%d",
                                 cfg->operands[cold->recipe + q]);
                }
            }
            JIT_LOG_CONT(interp, _PyJIT_LOG_REGCFG, "\n");
        }
    }
}

static inline void
maybe_dump(const _PyRegCfg *cfg, const char *after)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyJitLog_ChannelOn(interp, _PyJIT_LOG_REGCFG)) {
        dump(interp, cfg, after);
    }
}


/* The driver */

/* Whether to verify the CFG after conversion, after each pass and after
 * compaction: configured once per interpreter in Python/jit/core/config.c
 * (always enabled in Py_DEBUG, or when PYTHONREGCFGVERIFY is set). */
static inline int
verify_wanted(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    return interp != NULL && interp->ceval.jit_config.regcfg_verify;
}

typedef struct {
    _PyJitPassMeta meta;
    int (*run)(_PyRegCfg *cfg);
} _PyRegPassDesc;

static const _PyRegPassDesc regcfg_passes[] = {
    {{"copy_prop",   0, 0,                      0, 0}, _PyRegPass_CopyProp},
    {{"store_elim",  0, 0,                      0, 0}, _PyRegPass_StoreElim},
    {{"truth_fold",  0, 0,                      0, 0}, _PyRegPass_TruthFold},
    {{"kw_names",    0, _PyJIT_PASS_F_REQUIRED, 0, 0}, _PyRegPass_KwNames},
    {{"elide_null",  0, _PyJIT_PASS_F_REQUIRED, 0, 0}, _PyRegPass_ElideNull},
    {{"call_roles",  0, _PyJIT_PASS_F_REQUIRED, 0, 0}, _PyRegPass_CallRoles},
};

static int
run_passes(_PyRegCfg *cfg)
{
    maybe_dump(cfg, "conversion");
    int verify = verify_wanted();
    if (verify) {
        RETURN_IF_ERROR(_PyRegCfg_Verify(cfg, "conversion", 0));
    }
    for (size_t i = 0; i < Py_ARRAY_LENGTH(regcfg_passes); i++) {
        const _PyRegPassDesc *p = &regcfg_passes[i];
        if (cfg->fast_lower && !_PyJitPassMeta_IsRequired(&p->meta)) {
            continue;
        }
        RETURN_IF_ERROR(p->run(cfg));
        if (verify) {
            RETURN_IF_ERROR(_PyRegCfg_Verify(cfg, p->meta.name, 0));
        }
    }
    return SUCCESS;
}

int
_PyRegCfg_Build(_PyRegCfg *cfg)
{
    RETURN_IF_ERROR(_PyRegCfg_Translate(cfg));
    RETURN_IF_ERROR(run_passes(cfg));
    int err = _PyRegCfg_Compact(cfg);
    maybe_dump(cfg, "compaction");
    RETURN_IF_ERROR(err);
    if (verify_wanted()) {
        RETURN_IF_ERROR(_PyRegCfg_Verify(cfg, "compaction", 1));
    }
    return SUCCESS;
}


/* Constant slots (G6), after the passes and compaction have run */

int
_PyRegCfg_AssignConstSlots(_PyRegCfg *cfg, PyObject *consts)
{
    int n = 0;
    if (!cfg->fast_lower) {
        n = _PyRegPass_ConstSlots(cfg, consts);
        RETURN_IF_ERROR(n);
    }
    _PyRegPass_DiscardSlot(cfg);
    maybe_dump(cfg, "constant slots");
    if (verify_wanted()) {
        RETURN_IF_ERROR(_PyRegCfg_Verify(cfg, "constant slots", 0));
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int max_slots = interp != NULL
                    ? interp->ceval.jit_config.regcfg_max_slots : IR_MAX_SLOTS;
    int err;
    if (n == 0 && cfg->slot != NULL && cfg->ntemps <= max_slots) {
        /* No constant loads were folded: _PyRegPass_DiscardSlot only shifted
         * all temporary registers by +1, so shifting every assigned slot and
         * window base by +1 preserves compaction identically. */
        int nregs = cfg->ncanon + (cfg->nvregs - _PyReg_FRESH0(cfg));
        for (int i = 0; i < nregs; i++) {
            if (cfg->slot[i] >= 0) {
                cfg->slot[i] += 1;
            }
        }
        for (int i = 0; i < cfg->nops; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode != _PyReg_DEAD &&
                (_PyRegCfg_FormatOf(op->opcode)->flags & _PyStack_WINDOW))
            {
                op->base += 1;
            }
        }
        err = SUCCESS;
    }
    else {
        err = _PyRegCfg_Compact(cfg);
    }
    maybe_dump(cfg, "second compaction");
    RETURN_IF_ERROR(err);
    if (verify_wanted()) {
        RETURN_IF_ERROR(_PyRegCfg_Verify(cfg, "second compaction", 1));
    }
    err = _PyRegCfg_ResolveMoves(cfg);
    maybe_dump(cfg, "resolution");
    return err;
}
