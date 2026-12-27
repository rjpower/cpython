/*
 * Private declarations shared by the RegCFG translation, pass, compaction, and
 * verification units (Python/regcfg/). Public _PyRegCfg structures and entry
 * points live in Include/internal/pycore_regcfg.h.
 *
 * _PyRegTr holds transient per-function stack-to-register translation state
 * owned and freed by _PyRegCfg_Translate(). ROP_ARM() is redefined here so the
 * CFG names opcode arms by their tagged ROP_OP_ numbers rather than handler IDs.
 */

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

typedef struct {
    int container;          // virtual register holding the staged tuple
    int refcnt;             // lazy stack entries still referencing container
} _PyRegLazyContainer;

typedef struct {
    int cid;                // index into lazy_containers
    int index;              // element index in target order (0 .. count - 1)
} _PyRegLazyItem;

typedef struct {
    int sp;                 // virtual stack depth at block entry
    int ncompact;           // physical canonical slot count (= block startdepth)
    int ncontainers;        // distinct live lazy containers at block entry
    int *stack;             // saved virtual stack[0..sp-1]
    int *cids;              // container ids [0..ncontainers-1]
    int *cslots;            // canonical slot assigned to each container id
} _PyRegLazyEntry;

typedef struct {
    int nwords;             // length of bits[] (each word covers 64 positions)
    uint64_t *bits;         // bit k set => materialize stack position k on entry
} _PyRegLazyEager;

/* The translator's per-function working state (Python/regcfg/translate.c,
 * Python/regcfg/rules.c).  It keeps, only while translation runs, the stack
 * of value identities: the virtual register at each stack position, or a
 * negative sentinel -(lazy_idx + 1) for a deferred wide-unpack element. */
struct _PyRegTr {
    _PyRegCfg *cfg;
    _PyRegOp *ops;          // the translated ops
    _PyRegOpCold *op_cold;  // parallel cold fields for translated ops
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
    /* Deferred wide-unpack state: staged tuple containers and lazy entries
     * pushed onto stack[] as negative sentinels -(idx + 1). */
    _PyRegLazyContainer *lazy_containers;
    int nlazy_containers;
    int alazy_containers;
    int nlazy_containers_live;
    _PyRegLazyItem *lazy_items;
    int nlazy_items;
    int alazy_items;
    int nlazy_live;
    int suppress_recipe;    // nonzero while materializing below handler base
    int cur_block;          // index of block currently being translated
    _PyRegLazyEntry *block_lazy; // per-block lazy entry state (allocated on demand)
    uint8_t *block_seen_nonlazy; // per-block flag: entered by a non-lazy edge
    _PyRegLazyEager *block_eager; // per-block forced-eager bitsets across retries
    int lazy_retry;         // nonzero when a lazy join conflict requires retry
    int lazy_new_marks;     // new forced-eager bits set during the current pass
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

static inline const _PyRegOpCold *
_PyRegTr_SrcCold(const _PyRegTr *t, const _PyRegOp *src)
{
    const _PyRegCfg *cfg = t->cfg;
    if (src >= cfg->ops && src < cfg->ops + cfg->nops) {
        return &cfg->op_cold[src - cfg->ops];
    }
    static const _PyRegOpCold zero_cold = {.reader = -1};
    return &zero_cold;
}

static inline _PyRegOpCold *
_PyRegTr_OpCold(const _PyRegTr *t, const _PyRegOp *op)
{
    return &t->op_cold[op - t->ops];
}

static inline int
_PyRegTr_StackUnderflow(const _PyRegTr *t, const _PyRegOp *src)
{
    PyErr_Format(PyExc_SystemError, "stack underflow at line %d",
                 _PyRegTr_SrcCold(t, src)->loc.lineno);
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

/* Python/regcfg/regcfg.c */
int _PyRegCfg_GrowSlow(void **array, int *alloc, int needed, size_t item);
int _PyRegCfg_GrowOpsSlow(_PyRegOp **ops, _PyRegOpCold **cold,
                          int *alloc, int needed);

static inline int
_PyRegCfg_Grow(void **array, int *alloc, int needed, size_t item)
{
    if (needed <= *alloc) {
        return SUCCESS;
    }
    return _PyRegCfg_GrowSlow(array, alloc, needed, item);
}

static inline int
_PyRegCfg_GrowOps(_PyRegOp **ops, _PyRegOpCold **cold, int *alloc, int needed)
{
    if (needed <= *alloc) {
        return SUCCESS;
    }
    return _PyRegCfg_GrowOpsSlow(ops, cold, alloc, needed);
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

/* Python/regcfg/translate.c */
int _PyRegPass_DropUnreachable(_PyRegCfg *cfg);
int _PyRegCfg_Translate(_PyRegCfg *cfg);
int _PyRegTr_Stack(_PyRegTr *t, const _PyRegOp *instr);
void _PyRegTr_NoteOp(_PyRegTr *t, const _PyRegOp *op);
int _PyRegTr_EmitTerminalRaise(_PyRegTr *t, const _PyRegOp *src, int cfg_op,
                               const int *pos, int nuses, int ntaken,
                               int nstack);
int _PyRegTr_EmitIntConst(_PyRegTr *t, const _PyRegOp *src, int64_t val,
                          int *dst);
int _PyRegTr_PushLazyUnpack(_PyRegTr *t, int container, int count);
int _PyRegTr_PopLazy(_PyRegTr *t, const _PyRegOp *src);
int _PyRegTr_MaterializePos(_PyRegTr *t, const _PyRegOp *src, int pos);

/* Python/regcfg/rules.c */
extern const _PyRegRule _PyRegCfg_Rules[256];
int _PyRegCfg_RuleRefuse(_PyRegTr *t, const _PyRegOp *src);

/* Python/regcfg/compact.c */
int _PyRegCfg_ResolveMoves(_PyRegCfg *cfg);

#endif /* !Py_REGCFG_INTERNAL_H */
