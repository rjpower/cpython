#ifndef Py_REGCFG_INTERNAL_H
#define Py_REGCFG_INTERNAL_H

#include "pycore_regcfg.h"

// The CFG names an arm by its tagged ROP_OP_ number, not its handler id
#undef ROP_ARM
#define ROP_ARM(name) ROP_OP_##name

#undef SUCCESS
#undef ERROR
#define SUCCESS 0
#define ERROR -1

#define RETURN_IF_ERROR(X)  \
    if ((X) < 0) {          \
        return ERROR;       \
    }

/* The translator's per-function working state (Python/regcfg_translate.c,
 * Python/regcfg_rules.c).  It keeps, only while translation runs, the stack
 * of value identities: the virtual register at each stack position. */
struct _PyRegTr {
    _PyRegCfg *cfg;
    _PyRegOp *ops;          // the translated ops
    int nops;
    int aops;
    int *stack;             // the identity at each stack position
    int sp;
    int astack;
    int region_op;          // the first op of the current region
    int block_op;           // the first op of the current block
    int *def;               // per fresh register, the op that defines it
    int *natural;           // per fresh register, its stack position there
    int adef;
    int anatural;
    int maxpos;             // the deepest stack position numbered
    int touched;            // ... in any translation, kept or not
    /* Per parameter CANON(k): whether an identity holds it now, and the op
     * that last took it in this region (-1: none) */
    char *held;
    int *free_since;
    int apos;               // capacity of held, free_since, maybe_pos
    void *sbuf;             // stack scratch buffers owned by _PyRegCfg_Translate
    int permuted;           // the region elided a SWAP
    int src_sp;             // the depth before the stack op being translated
    /* The recipe of the op being translated, and the moves of an edge:
     * pairs of an identity and the stack position of the parameter that it
     * becomes */
    int *rec;
    int nrec;
    int arec;
    int *mv;
    int nmv;
    int amv;
    /* Per fresh register, whether it holds a binding that SaveLocal took,
     * which may be absent; per stack position, whether such a binding was
     * ever there, so that its parameter may hold one */
    char *maybe;
    int amaybe;
    char *maybe_pos;
    /* The Move.Copy ops of this region that rule_copy() emitted and that
     * collapse_unwound() may still merge, by op index */
    int *copies;
    int ncopies;
    int acopies;
};

/* Whether op jumps to its target.  END_ASYNC_FOR names the SEND of its
 * loop, for sys.monitoring, but does not go there (_PyIR_NAMES_TARGET). */
static inline int
_PyRegCfg_OpJumps(const _PyRegOp *op)
{
    return op->target >= 0
           && !(_PyRegCfg_FormatOf(op->opcode)->flags & _PyIR_NAMES_TARGET);
}

/* The stack depth at the entry of exception handler block h, without the
 * exception and lasti: the depth the unwinder pops to. */
static inline int
_PyRegCfg_HandlerBase(const _PyRegCfg *cfg, int h)
{
    const _PyRegBlock *hb = &cfg->blocks[h];
    return hb->startdepth - 1 - hb->preserve_lasti;
}

static inline int
_PyRegTr_StackUnderflow(const _PyRegOp *src)
{
    PyErr_Format(PyExc_SystemError, "stack underflow at line %d",
                 src->loc.lineno);
    return ERROR;
}

/* Whether identity v may hold an absent binding (a Maybe value): one that
 * SaveLocal took, or a parameter of a position where one has been.  The
 * positions over-approximate the edges, which is safe: a Restore of a
 * present value is a Store. */
static inline int
_PyRegTr_MaybeAbsent(const _PyRegTr *t, int v)
{
    const _PyRegCfg *cfg = t->cfg;
    if (v >= _PyReg_FRESH0(cfg)) {
        return t->maybe[v - _PyReg_FRESH0(cfg)];
    }
    return _PyReg_IS_CANON(cfg, v) && (v - cfg->nlocalsplus) < t->apos
           && t->maybe_pos[v - cfg->nlocalsplus];
}

/* Python/regcfg.c */
int _PyRegCfg_GrowSlow(void **array, int *alloc, int needed, size_t item);

static inline int
_PyRegCfg_Grow(void **array, int *alloc, int needed, size_t item)
{
    if (needed <= *alloc) {
        return SUCCESS;
    }
    return _PyRegCfg_GrowSlow(array, alloc, needed, item);
}

static inline int
_PyRegCfg_AddOperandsFast(_PyRegCfg *cfg, int n, int *index)
{
    int cur = cfg->noperands;
    if (cur + n <= cfg->aoperands) {
        *index = cur;
        cfg->noperands = cur + n;
        return SUCCESS;
    }
    return _PyRegCfg_AddOperands(cfg, n, index);
}

void _PyRegCfg_RenameOps(_PyRegCfg *cfg, _PyRegOp *ops, int from_op, int to_op,
                         int from, int to);

/* Slot extraction with caller-supplied _PyStackFormat (avoids redundant
 * format lookups in hot loops like _PyRegCfg_Compact). */
static inline void
_PyRegCfg_OpSlotsWithFmt(const _PyRegCfg *cfg, const _PyRegOp *op,
                         const _PyStackFormat *fmt, _PyRegSlots *slots)
{
    const int *in = _PyReg_IN(cfg, op);
    const int *out = _PyReg_OUT(cfg, op);
    int nl = cfg->nlocalsplus;
    int top = nl + op->depth;
    slots->in[0] = 0;
    slots->in[1] = 0;
    slots->in[2] = 0;
    slots->in[3] = 0;
    slots->out[1] = 0;
    if (ROP_CFG_IS_ARM(op->opcode) && op->nout > 1) {
        slots->out[1] = (op->flags & _PyReg_DISCARD) ? IR_NO_DST
                    : _PyRegCfg_Slot(cfg, out[1]);
    }
    if (fmt->flags & _PyStack_WINDOW) {
        slots->base = op->nread > 0 ? _PyRegCfg_Slot(cfg, in[0]) : op->base;
        int first = op->nread - fmt->ninputs;
        for (int k = 0; k < fmt->ninputs && k < 4; k++) {
            slots->in[k] = first + k >= 0 ? _PyRegCfg_Slot(cfg, in[first + k]) : 0;
        }
        slots->out[0] = (op->flags & _PyReg_DISCARD) ? IR_NO_DST
                   : op->dst >= 0 ? op->dst : slots->base + fmt->dst;
        return;
    }
    slots->base = top - op->npop;
    if (_PyIR_CALL_SHAPED(fmt->operands)) {
        slots->in[0] = _PyRegCfg_Slot(cfg, in[0]);
        if (op->flags & _PyReg_DISCARD) {
            slots->out[0] = IR_NO_DST;
        }
        else if (op->dst >= 0) {
            slots->out[0] = op->dst;
        }
        else {
            slots->out[0] = _PyRegCfg_Slot(cfg, out[0]);
        }
        return;
    }
    int first = op->nread - fmt->ninputs;
    for (int k = 0; k < fmt->ninputs && k < 4; k++) {
        slots->in[k] = first + k >= 0 ? _PyRegCfg_Slot(cfg, in[first + k]) : 0;
    }
    if (fmt->operands == _PyIR_OPERANDS_SPANS) {
        slots->out[0] = (op->flags & _PyReg_DISCARD) ? IR_NO_DST
                      : op->dst >= 0 ? op->dst
                      : op->nout > 0 ? _PyRegCfg_Slot(cfg, out[0]) : 0;
        return;
    }
    if (op->flags & _PyReg_DISCARD) {
        slots->out[0] = IR_NO_DST;
    }
    else if (op->dst >= 0) {
        slots->out[0] = op->dst;
    }
    else if (fmt->dst == _PyStack_NO_DST) {
        slots->out[0] = 0;
    }
    else {
        int j = Py_MAX(op->npop + fmt->dst, 0);
        slots->out[0] = j < op->nout ? _PyRegCfg_Slot(cfg, out[j]) : top + fmt->dst;
    }
}

static inline void
_PyRegCfg_OpSlotsInline(const _PyRegCfg *cfg, const _PyRegOp *op,
                        _PyRegSlots *slots)
{
    _PyRegCfg_OpSlotsWithFmt(cfg, op, _PyRegCfg_FormatOf(op->opcode), slots);
}

/* Python/regcfg_translate.c */
int _PyRegCfg_Translate(_PyRegCfg *cfg);
int _PyRegTr_Stack(_PyRegTr *t, const _PyRegOp *instr);
void _PyRegTr_NoteOp(_PyRegTr *t, const _PyRegOp *op);
int _PyRegTr_EmitTerminalRaise(_PyRegTr *t, const _PyRegOp *src, int cfg_op,
                               const int *pos, int nuses, int ntaken,
                               int nstack);

/* Python/regcfg_rules.c */
extern const _PyRegRule _PyRegCfg_Rules[256];
int _PyRegCfg_RuleRefuse(_PyRegTr *t, const _PyRegOp *src);

/* Python/regcfg_compact.c */
int _PyRegCfg_ResolveMoves(_PyRegCfg *cfg);

#endif /* !Py_REGCFG_INTERNAL_H */
