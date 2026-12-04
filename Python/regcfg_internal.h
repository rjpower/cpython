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
    return _PyReg_IS_CANON(cfg, v) && t->maybe_pos[v - cfg->nlocalsplus];
}

/* Python/regcfg.c */
int _PyRegCfg_Grow(void **array, int *alloc, int needed, size_t item);
void _PyRegCfg_RenameOps(_PyRegCfg *cfg, _PyRegOp *ops, int from_op, int to_op,
                         int from, int to);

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
