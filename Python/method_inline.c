/* Small-callee inliner for the direct-lowering SSA method JIT
 * (Python/method_inline.c).
 *
 * Inlines hot Call.Exact and Call.BoundExact sites targeting small acyclic
 * Python callees (<= 32 IR words, no closures/cells/exception handlers/
 * generators, up to depth 2) directly into the caller's CFG using a virtual
 * callee frame whose slots hold borrowed SSA/tpl_slot values until commit.
 *
 * Soundness invariants:
 *   1. Entry guards verify exact function/method type, compile-time
 *      func_version, self presence, no method weakrefs, callee instrumentation
 *      and eval-breaker currency (tstate->eval_breaker ==
 *      callee_code->_co_instrumentation_version), and recursion depth headroom.
 *   2. Every guard miss or error before commit jumps directly to the
 *      un-inlined Call.Exact / Call.BoundExact fallback block with all caller
 *      homes untouched and zero leaked references (virtual slots are borrowed).
 *   3. Callee feedback scalars/poly entries are snapshotted at compile time so
 *      later feedback re-specialization or poly-table reallocation in the
 *      callee cannot corrupt or dangle inlined code.
 *   4. Controlled-mutation callees (straight-line AttrWrite.Shape tail) use
 *      two-phase commit: every guard (including any trailing GetAttr.Shape and
 *      uncounted checks on overwritten values when followed by a read) runs
 *      before any store executes.  Once committed, stores cannot fail; old
 *      owners and caller temporaries are closed after the return value is
 *      duped and published to the caller's dst slot. */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_frame.h"
#include "pycore_function.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit_log.h"
#include "pycore_object.h"
#include "pycore_pystate.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_trace_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "method_jit_internal.h"
#include "trace_template.h"

#define MJ_INLINE_MAX_WORDS      32
#define MJ_INLINE_MAX_SLOTS      32
#define MJ_INLINE_MAX_ARGS       8
#define MJ_INLINE_MAX_DEPTH      2
#define MJ_INLINE_MAX_WRITES     4
#define MJ_INLINE_MAX_TPL_BLOCKS 64
#define MJ_INLINE_REF_RECIPE     0xF000u
#define MJ_INLINE_REF_VFRAME     0xFFFEu

static inline MJBlock *
inl_block(MJBlockEmit *be)
{
    return &be->m->blocks[be->bid];
}

/* ---- Snapshot & eligibility classification ----------------------------- */

static int
is_attrwrite_shape_handler(int h)
{
    return h == ROP_HANDLER_AttrWrite_Shape ||
           h == ROP_HANDLER_AttrWrite_Shape_LL ||
           h == ROP_HANDLER_AttrWrite_Shape_TT;
}

static int
is_getattr_shape_handler(int h)
{
    return h == ROP_HANDLER_GetAttr_Shape ||
           h == ROP_HANDLER_GetAttr_Shape_TL;
}

static int
is_getattr_polyshape_handler(int h)
{
    return h == ROP_HANDLER_GetAttr_PolyShape ||
           h == ROP_HANDLER_GetAttr_PolyShape_TL;
}

/* Map a Binary.Generic word on float-friendly arithmetic ops to the
 * corresponding Binary.Float_NB_* template (speculative float path whose
 * val.FloatOperands guard bails cleanly to the un-inlined call fallback). */
static int
speculative_float_handler(const _PyCodeExec *exec, uint32_t cw, int h)
{
    if (h == ROP_HANDLER_Binary_Generic) {
        _PyIRWord word = exec->words[cw];
        uint32_t op = IR_D(word);
        switch (op) {
            case NB_MULTIPLY:
                return ROP_HANDLER_Binary_Float_NB_MULTIPLY;
            case NB_SUBTRACT:
                return ROP_HANDLER_Binary_Float_NB_SUBTRACT;
            case NB_TRUE_DIVIDE:
                return ROP_HANDLER_Binary_Float_NB_TRUE_DIVIDE;
            case NB_INPLACE_ADD:
                return ROP_HANDLER_Binary_Float_NB_INPLACE_ADD;
            case NB_INPLACE_SUBTRACT:
                return ROP_HANDLER_Binary_Float_NB_INPLACE_SUBTRACT;
            case NB_INPLACE_MULTIPLY:
                return ROP_HANDLER_Binary_Float_NB_INPLACE_MULTIPLY;
            case NB_INPLACE_TRUE_DIVIDE:
                return ROP_HANDLER_Binary_Float_NB_INPLACE_TRUE_DIVIDE;
            default:
                return 0;
        }
    }
    if (h == ROP_HANDLER_Add_Generic) {
        return ROP_HANDLER_Add_Float;
    }
    return 0;
}

/* Snapshot a compile-time constant field from a callee feedback entry.
 * Returns 1 and writes *out_val if supported and live, else 0. */
static int
snapshot_fb_field(const _PyFbHeader *fb, uint16_t field, int64_t *out_val)
{
    if (fb == NULL) {
        return 0;
    }
    switch (fb->kind) {
        case FB_ATTR: {
            const _PyFbAttr *afb = (const _PyFbAttr *)fb;
            switch (field) {
                case _PyTRACE_FIELD_AttrEntry_type_version:
                    *out_val = (int64_t)afb->type_version;
                    return 1;
                case _PyTRACE_FIELD_AttrEntry_keys_version:
                case _PyTRACE_FIELD_AttrEntry_shape:
                    *out_val = (int64_t)afb->shape;
                    return 1;
                case _PyTRACE_FIELD_AttrEntry_offset:
                case _PyTRACE_FIELD_AttrEntry_index:
                    *out_val = (int64_t)afb->offset;
                    return 1;
                case _PyTRACE_FIELD_AttrEntry_kind:
                    *out_val = (int64_t)afb->read_kind;
                    return 1;
                case _PyTRACE_FIELD_AttrEntry_class_value:
                    *out_val = (int64_t)_PyValue_Word(_PyValueGuarded_Load(afb->class_value));
                    return 1;
                default:
                    return 0;
            }
        }
        case FB_GLOBAL: {
            const _PyFbGlobal *gfb = (const _PyFbGlobal *)fb;
            switch (field) {
                case _PyTRACE_FIELD_GlobalEntry_globals_version:
                    *out_val = (int64_t)gfb->globals_version;
                    return 1;
                case _PyTRACE_FIELD_GlobalEntry_builtins_version:
                    *out_val = (int64_t)gfb->builtins_version;
                    return 1;
                case _PyTRACE_FIELD_GlobalEntry_index:
                    *out_val = (int64_t)gfb->index;
                    return 1;
                default:
                    return 0;
            }
        }
        case FB_COMPARE: {
            const _PyFbCompare *cfb = (const _PyFbCompare *)fb;
            if (field == _PyTRACE_FIELD_CompareEntry_kind) {
                *out_val = (int64_t)cfb->kind;
                return 1;
            }
            return 0;
        }
        case FB_UNARY: {
            const _PyFbUnary *ufb = (const _PyFbUnary *)fb;
            if (field == _PyTRACE_FIELD_TruthEntry_type_version) {
                *out_val = (int64_t)ufb->type_version;
                return 1;
            }
            return 0;
        }
        default:
            return 0;
    }
}

typedef struct {
    int count;
    uint32_t tv[FB_POLY_SIZE];
    uint32_t shape[FB_POLY_SIZE];
    uint32_t offset[FB_POLY_SIZE];
    uint8_t vlayout[FB_POLY_SIZE];
    int64_t cval[FB_POLY_SIZE];
} MJPolySnap;

static int
snapshot_poly_entries(const _PyCodeExec *exec, const _PyFbHeader *fb,
                      int is_shape, MJPolySnap *out)
{
    out->count = 0;
    if (fb == NULL || fb->poly == 0) {
        return 0;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock(exec->words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, fb);
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        uint32_t tv = poly->type_version[i];
        if (tv == 0) {
            continue;
        }
        if (is_shape) {
            if (poly->payload[i].read_kind != _Py_FB_READ_SHAPE) {
                continue;
            }
            int k = out->count++;
            out->tv[k] = tv;
            out->shape[k] = poly->aux[i];
            out->offset[k] = poly->index[i];
            out->vlayout[k] = 1;
            out->cval[k] = 0;
        }
        else {
            int k = out->count++;
            out->tv[k] = tv;
            out->shape[k] = 0;
            out->offset[k] = 0;
            out->vlayout[k] = (h == ROP_HANDLER_GetMethod_MethodValues ||
                               h == ROP_HANDLER_GetMethod_MethodValues_TTL) ? 1 : 0;
            out->cval[k] = (int64_t)_PyValue_Word(
                _PyValueGuarded_Load(poly->payload[i].class_value));
        }
    }
    return out->count > 0;
}

static int
tpl_arg_static_int(const uint64_t *opd, const int64_t *consts,
                   const _PyTraceTplArg *a, int64_t *out)
{
    if (a->kind == _PyTRACE_TPLARG_IMM) {
        *out = (int64_t)opd[a->index];
        return 1;
    }
    if (a->kind == _PyTRACE_TPLARG_CONST) {
        *out = consts[a->index];
        return 1;
    }
    return 0;
}

/* Check whether template block bi exits immediately to a callee word (cw+wlen
 * or branch target) after only borrowed-mode retirement no-ops and/or
 * compile-time constant arith.Eq dispatch (cf.Match).  Returns target callee
 * word >= 0 if so, else -1. */
static int32_t
tpl_trivial_exit_word(const _PyTraceTpl *t, const uint64_t *opd,
                      const int64_t *consts, uint32_t cw, uint32_t wlen,
                      int bi, int depth)
{
    if (depth > 8 || bi == _PyTRACE_TPL_NO_BLOCK || bi < 0 || bi >= t->nblocks) {
        return -1;
    }
    const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
    if (b->nparams != 0) {
        return -1;
    }
    uint16_t eq_dst = _PyTRACE_TPL_NO_VALUE;
    int8_t eq_val = -1;
    for (int i = 0; i < b->nops; i++) {
        const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
        switch (op->code) {
            case _PyTRACE_TPL_HOME_TAKE:
            case _PyTRACE_TPL_HOME_CLEAR:
            case _PyTRACE_TPL_RETIRE:
            case _PyTRACE_TPL_CLOSE:
            case _PyTRACE_TPL_POINT:
                continue;
            case _PyTRACE_TPL_OP:
                if (op->op == _PyTRACE_OP_own_Close) {
                    continue;
                }
                if (op->op == _PyTRACE_OP_arith_Eq && op->nargs == 2 &&
                    op->dst != _PyTRACE_TPL_NO_VALUE) {
                    int64_t v0, v1;
                    if (tpl_arg_static_int(opd, consts, TPL_ARG(t, op, 0), &v0) &&
                        tpl_arg_static_int(opd, consts, TPL_ARG(t, op, 1), &v1)) {
                        eq_dst = op->dst;
                        eq_val = (v0 == v1) ? 1 : 0;
                        continue;
                    }
                }
                return -1;
            case _PyTRACE_TPL_EXIT:
                if (op->aux == 0) {
                    return (int32_t)(cw + wlen);
                }
                if (op->aux == 1) {
                    return (int32_t)opd[TPL_ARG(t, op, 0)->index];
                }
                return -1;
            case _PyTRACE_TPL_GOTO: {
                const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                if (ge->nargs == 0 && ge->block != bi) {
                    return tpl_trivial_exit_word(t, opd, consts, cw, wlen,
                                                 ge->block, depth + 1);
                }
                return -1;
            }
            case _PyTRACE_TPL_BRANCH: {
                const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                if (a0->kind == _PyTRACE_TPLARG_VALUE &&
                    a0->index == eq_dst && eq_val >= 0) {
                    const _PyTraceTplEdge *te = TPL_EDGE(t, op->aux + (eq_val ? 0 : 1));
                    if (te->nargs == 0 && te->block != bi) {
                        return tpl_trivial_exit_word(t, opd, consts, cw, wlen,
                                                     te->block, depth + 1);
                    }
                }
                return -1;
            }
            default:
                return -1;
        }
    }
    return -1;
}

static void
tpl_compute_pure_miss(const _PyTraceTpl *t, const int64_t *consts,
                      uint8_t *tb_pure_miss)
{
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        tb_pure_miss[bi] = (b->nops == 1 &&
            (TPL_OP(t, b->ops)->code == _PyTRACE_TPL_MISS ||
             (TPL_OP(t, b->ops)->code == _PyTRACE_TPL_EXIT &&
              TPL_OP(t, b->ops)->aux == _PyTRACE_TPL_EXIT_RAISE)));
    }
    for (int pass = 0; pass < 4; pass++) {
        int changed = 0;
        for (int bi = 1; bi < t->nblocks; bi++) {
            if (tb_pure_miss[bi]) continue;
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            if (b->nops != 1) continue;
            const _PyTraceTplOp *op0 = TPL_OP(t, b->ops);
            if (op0->code != _PyTRACE_TPL_GOTO) continue;
            const _PyTraceTplEdge *ge = TPL_EDGE(t, op0->aux);
            if (ge->block == _PyTRACE_TPL_NO_BLOCK || tb_pure_miss[ge->block]) {
                tb_pure_miss[bi] = 1;
                changed = 1;
                continue;
            }
            if (ge->block == bi) continue;
            const _PyTraceTplBlock *dst = TPL_BLOCK(t, ge->block);
            if (dst->nops == 0 || dst->nparams != ge->nargs) continue;
            const _PyTraceTplOp *dop = TPL_OP(t, dst->ops);
            if ((dop->code == _PyTRACE_TPL_CHECK || dop->code == _PyTRACE_TPL_BRANCH) &&
                dop->nargs >= 1) {
                const _PyTraceTplArg *da = TPL_ARG(t, dop, 0);
                if (da->kind != _PyTRACE_TPLARG_VALUE) continue;
                int match_p = -1;
                for (int p = 0; p < dst->nparams; p++) {
                    if (TPL_PARAM(t, dst, p) == da->index) {
                        match_p = p;
                        break;
                    }
                }
                if (match_p < 0) continue;
                const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, ge, match_p);
                if (ea->kind != _PyTRACE_TPLARG_CONST) continue;
                int64_t cv = consts[ea->index];
                if (dop->code == _PyTRACE_TPL_CHECK && cv == 0) {
                    tb_pure_miss[bi] = 1;
                    changed = 1;
                }
                else if (dop->code == _PyTRACE_TPL_BRANCH) {
                    const _PyTraceTplEdge *te = TPL_EDGE(t, dop->aux + (cv != 0 ? 0 : 1));
                    if (te->block == _PyTRACE_TPL_NO_BLOCK || tb_pure_miss[te->block]) {
                        tb_pure_miss[bi] = 1;
                        changed = 1;
                    }
                }
            }
        }
        if (!changed) break;
    }
}

/* Check whether template t for callee word cw can be expanded purely in
 * virtual-frame borrowed mode. */
static int
can_inline_pure_word(const _PyCodeExec *exec, uint32_t cw, int handler)
{
    const _PyTraceTpl *t = template_of(handler);
    if (t == NULL || t->backedge || t->ncands > 0 ||
        t->nblocks == 0 || t->nblocks > MJ_INLINE_MAX_TPL_BLOCKS ||
        t->nvalues > _PyTRACE_TPL_MAX_VALUES) {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(exec->words[cw]);
    if (wlen == 0 || cw + wlen > exec->nwords) {
        return 0;
    }
    if (t->size != 0 && t->size > wlen) {
        return 0;
    }
    /* Decode FB operand if present */
    const _PyFbHeader *fb = NULL;
    const _PyIRWord *wp = &exec->words[cw];
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    tpl_init_consts(consts);
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyTRACE_TPLOPD_CALL_HOME) {
            return 0;
        }
        if ((uint32_t)(o->offset + o->bits) > wlen * 64u) {
            return 0;
        }
        if (o->kind == _PyTRACE_TPLOPD_FB) {
            uint64_t v = field_bits(wp, o->offset, o->bits);
            if (v == IR_FB_SHARED) {
                return 0;
            }
            fb = _PyIR_FbEntry(exec->words, (uint32_t)v);
            if (fb == NULL) {
                return 0;
            }
        }
    }
    uint8_t tb_pure_miss[MJ_INLINE_MAX_TPL_BLOCKS];
    tpl_compute_pure_miss(t, consts, tb_pure_miss);

    /* Check all ops in template blocks reachable along non-cold edges */
    uint8_t reach[MJ_INLINE_MAX_TPL_BLOCKS] = {0};
    int16_t q[MJ_INLINE_MAX_TPL_BLOCKS];
    int qh = 0, qt = 0;
    reach[0] = 1;
    q[qt++] = 0;
    while (qh < qt) {
        int bi = q[qh++];
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            /* Reject any op that needs co_names or a physical Frame.slots pointer */
            for (int j = 0; j < op->nargs; j++) {
                const _PyTraceTplArg *a = TPL_ARG(t, op, j);
                if (a->kind == _PyTRACE_TPLARG_NAME ||
                    a->kind == _PyTRACE_TPLARG_HOME ||
                    a->kind == _PyTRACE_TPLARG_SITE ||
                    a->kind == _PyTRACE_TPLARG_NEXT) {
                    return 0;
                }
            }
            switch (op->code) {
                case _PyTRACE_TPL_UNSUPPORTED:
                case _PyTRACE_TPL_TAKE_RANGE:
                case _PyTRACE_TPL_PUBLISH_ITEMS:
                case _PyTRACE_TPL_TAKE_HOMES:
                case _PyTRACE_TPL_CLOSE_ITEMS:
                case _PyTRACE_TPL_ARGS_SPEND:
                case _PyTRACE_TPL_DISCARD:
                    return 0;
                case _PyTRACE_TPL_MOVE_HOMES:
                case _PyTRACE_TPL_COPY_HOMES:
                    break;
                case _PyTRACE_TPL_FB_LOAD: {
                    const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                    if (a0->kind == _PyTRACE_TPLARG_FB) {
                        int64_t dummy;
                        if (!snapshot_fb_field(fb, op->aux, &dummy)) {
                            return 0;
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_OP: {
                    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
                    if (op->op == _PyTRACE_OP_own_Dup || op->op == _PyTRACE_OP_own_Close ||
                        op->op == _PyTRACE_OP_val_InlineIntKey) {
                        break;
                    }
                    if (op->op == _PyTRACE_OP_obj_StoreField ||
                        op->op == _PyTRACE_OP_obj_InitField ||
                        op->op == _PyTRACE_OP_frame_Allocate) {
                        return 0;
                    }
                    if (op->op == _PyTRACE_OP_obj_LoadField) {
                        const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                        if (a0->kind == _PyTRACE_TPLARG_FRAME &&
                            op->aux != _PyTRACE_FIELD_Frame_globals &&
                            op->aux != _PyTRACE_FIELD_Frame_executable &&
                            op->aux != _PyTRACE_FIELD_Frame_funcobj) {
                            return 0;
                        }
                        break;
                    }
                    if (info->lowering != _PyTRACE_LOWER_MACHINE || info->held != 0 ||
                        info->ncases > 1) {
                        return 0;
                    }
                    break;
                }
                case _PyTRACE_TPL_CASES: {
                    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
                    if (op->op == _PyTRACE_OP_fb_PolyMethod ||
                        mj_is_poly_shape_op(op->op)) {
                        MJPolySnap ps;
                        if (op->flags != 2 ||
                            !snapshot_poly_entries(exec, fb,
                                mj_is_poly_shape_op(op->op), &ps)) {
                            return 0;
                        }
                        const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                        if (e0->nargs != 0) {
                            return 0;
                        }
                        if (e0->block != _PyTRACE_TPL_NO_BLOCK && !reach[e0->block]) {
                            reach[e0->block] = 1;
                            q[qt++] = (int16_t)e0->block;
                        }
                        break;
                    }
                    if (info->lowering != _PyTRACE_LOWER_MACHINE || info->held != 0 ||
                        info->ncases < 2 || info->ncases > MJ_MAX_CASES) {
                        return 0;
                    }
                    /* Only case 0 (success) stays inlined; non-0 bails to fallback */
                    const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    if (e0->block != _PyTRACE_TPL_NO_BLOCK && !reach[e0->block]) {
                        reach[e0->block] = 1;
                        q[qt++] = (int16_t)e0->block;
                    }
                    break;
                }
                case _PyTRACE_TPL_BRANCH:
                case _PyTRACE_TPL_GOTO: {
                    int nedges = op->code == _PyTRACE_TPL_BRANCH ? 2 : 1;
                    for (int ei = 0; ei < nedges; ei++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        if (e->freq == 2 || e->block == _PyTRACE_TPL_NO_BLOCK ||
                            tb_pure_miss[e->block]) {
                            continue;
                        }
                        if (!reach[e->block]) {
                            reach[e->block] = 1;
                            q[qt++] = (int16_t)e->block;
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_EXIT:
                    if (op->aux != 0 && op->aux != 1 &&
                        op->aux != _PyTRACE_TPL_EXIT_RAISE) {
                        return 0;
                    }
                    break;
                default:
                    break;
            }
        }
    }
    return 1;
}

/* ---- Callee plan produced by static eligibility analysis --------------- */

typedef struct {
    uint32_t w;
    uint16_t obj_slot;
    uint16_t val_slot;
    uint32_t type_version;
    uint32_t shape;
    uint32_t offset;
} MJInlineWrite;

typedef struct {
    const _PyCodeExec *exec;
    PyCodeObject *code;
    uint32_t func_version;
    uint8_t is_bound;
    uint8_t self_present;
    uint8_t first_arg;
    uint8_t argc;
    uint16_t nslots;
    uint32_t start_w;
    uint8_t has_branches;
    uint8_t nreturns;
    uint8_t max_depth_used;

    uint8_t is_head[MJ_INLINE_MAX_WORDS];
    uint8_t wlen[MJ_INLINE_MAX_WORDS];
    uint8_t leader[MJ_INLINE_MAX_WORDS];
    uint8_t reach[MJ_INLINE_MAX_WORDS];
    uint16_t eff_handler[MJ_INLINE_MAX_WORDS];
    uint8_t is_nested_call[MJ_INLINE_MAX_WORDS];
    uint8_t is_commit_tail[MJ_INLINE_MAX_WORDS];

    /* Straight-line commit tail (only at depth 0, 0..MJ_INLINE_MAX_WRITES writes) */
    int32_t commit_start_w;     /* -1 if pure callee */
    uint8_t nwrites;
    MJInlineWrite writes[MJ_INLINE_MAX_WRITES];
    /* Optional single trailing GetAttr.Shape or GetAttr.PolyShape after writes */
    int32_t trailing_get_w;     /* -1 if none */
    uint8_t trailing_is_poly;
    uint16_t trailing_dst;
    uint16_t trailing_obj;
    uint32_t trailing_tv;
    uint32_t trailing_shape;
    uint32_t trailing_offset;
    MJPolySnap trailing_poly;
    uint16_t commit_ret_slot;
} MJInlinePlan;

static int
analyze_callee(const _PyIRWord *caller_words, uint32_t call_w, int call_handler,
               int depth, const _PyCodeExec *const *ancestors, MJInlinePlan *plan)
{
    if (depth >= MJ_INLINE_MAX_DEPTH) {
        return 0;
    }
    _PyIRWord head = caller_words[call_w];
    uint32_t fb_idx = IR_D(head);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(caller_words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    uint32_t fver = cfb->func_version;
    const _PyFbCallee *ce = &cfb->callee;
    if (!_PyFunction_IsVersionValid(fver) || ce->exec == NULL || ce->closure) {
        return 0;
    }
    /* Verify the callee function & code are still live via func_version_cache
     * before dereferencing ce->exec (which is a non-owning pointer guarded by
     * func_version at runtime and may dangle if the old callee was collected). */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
    PyFunctionObject *live_func = vslot->func;
    if (live_func == NULL || live_func->func_version != fver) {
        return 0;
    }
    PyCodeObject *code = (PyCodeObject *)live_func->func_code;
    if (code == NULL || !PyCode_Check(code)) {
        return 0;
    }
    const _PyCodeExec *exec = code->_co_exec;
    if (exec == NULL || exec != ce->exec || exec->code != code) {
        return 0;
    }
    for (int i = 0; i <= depth; i++) {
        if (ancestors[i] == exec) {
            return 0;  /* direct or mutual recursion */
        }
    }
    if (exec->nwords < 3 || exec->nwords > MJ_INLINE_MAX_WORDS) {
        return 0;
    }
    if (code->co_ncellvars != 0 || code->co_nfreevars != 0 ||
        code->co_kwonlyargcount != 0) {
        return 0;
    }
    if ((code->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                           CO_VARARGS | CO_VARKEYWORDS)) != 0) {
        return 0;
    }
    if (code->co_exceptiontable != NULL &&
        (!PyBytes_Check(code->co_exceptiontable) ||
         PyBytes_GET_SIZE(code->co_exceptiontable) != 0)) {
        return 0;
    }
    if (_PyCode_IsObserved(code)) {
        return 0;
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(code);
    if (nslots <= 0 || nslots > MJ_INLINE_MAX_SLOTS) {
        return 0;
    }
    int argc = code->co_argcount;
    if (argc < 0 || argc > MJ_INLINE_MAX_ARGS) {
        return 0;
    }
    int is_bound = (call_handler == ROP_HANDLER_Call_BoundExact);
    int expected_opds = is_bound ? argc - 1 : argc;
    if (expected_opds < 0 || ce->operands != (uint16_t)expected_opds) {
        return 0;
    }
    uint32_t total_opds = IR_C(head);
    if (ce->first > 1 || (uint32_t)ce->first + (uint32_t)ce->operands != total_opds) {
        return 0;
    }
    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(head);
    if (total_opds > 0 &&
        1u + (total_opds - 1u) / IR_OPERANDS_PER_WORD >= call_wlen) {
        return 0;
    }
    if (IR_HANDLER(exec->words[0]) != ROP_HANDLER_Start_Frame) {
        return 0;
    }
    int start_w = _PyMethodJit_StaticTarget(exec->words, 0);
    if (start_w < 2 || (uint32_t)start_w >= exec->nwords) {
        return 0;
    }

    plan->exec = exec;
    plan->code = code;
    plan->func_version = fver;
    plan->is_bound = (uint8_t)is_bound;
    plan->self_present = ce->self_present;
    plan->first_arg = ce->first;
    plan->argc = (uint8_t)argc;
    plan->nslots = (uint16_t)nslots;
    plan->start_w = (uint32_t)start_w;
    plan->has_branches = 0;
    plan->nreturns = 0;
    plan->max_depth_used = (uint8_t)(depth + 1);
    plan->commit_start_w = -1;
    plan->nwrites = 0;
    plan->trailing_get_w = -1;
    plan->trailing_is_poly = 0;
    plan->commit_ret_slot = 0;

    for (uint32_t i = 0; i < exec->nwords; i++) {
        plan->is_head[i] = 0;
        plan->wlen[i] = 0;
        plan->leader[i] = 0;
        plan->reach[i] = 0;
        plan->eff_handler[i] = 0;
        plan->is_nested_call[i] = 0;
        plan->is_commit_tail[i] = 0;
    }

    /* Decode word boundaries and check acyclicity */
    for (uint32_t cw = (uint32_t)start_w; cw < exec->nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(exec->words[cw]);
        if (len == 0 || cw + len > exec->nwords) {
            return 0;
        }
        plan->is_head[cw] = 1;
        plan->wlen[cw] = (uint8_t)len;
        cw += len;
    }

    /* Reachability BFS + leader discovery from start_w */
    plan->leader[start_w] = 1;
    plan->reach[start_w] = 1;
    uint32_t q[MJ_INLINE_MAX_WORDS];
    int qh = 0, qt = 0;
    q[qt++] = (uint32_t)start_w;

    const _PyCodeExec *next_ancestors[MJ_INLINE_MAX_DEPTH + 1];
    for (int i = 0; i <= depth; i++) {
        next_ancestors[i] = ancestors[i];
    }
    next_ancestors[depth + 1] = exec;

    while (qh < qt) {
        uint32_t cw = q[qh++];
        if (!plan->is_head[cw]) {
            return 0;
        }
        int h = IR_HANDLER(exec->words[cw]);
        uint32_t len = plan->wlen[cw];

        if (h == ROP_HANDLER_Return_Empty) {
            plan->eff_handler[cw] = (uint16_t)h;
            plan->nreturns++;
            continue;
        }
        if (h == ROP_HANDLER_Jump_Warm) {
            return 0;  /* no loops */
        }
        if (h == ROP_HANDLER_Jump_Direct) {
            int tgt = _PyMethodJit_StaticTarget(exec->words, cw);
            if (tgt <= (int)cw || (uint32_t)tgt >= exec->nwords || !plan->is_head[tgt]) {
                return 0;
            }
            plan->eff_handler[cw] = (uint16_t)h;
            plan->leader[tgt] = 1;
            plan->has_branches = 1;
            if (!plan->reach[tgt]) {
                plan->reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
            continue;
        }

        /* Straight-line AttrWrite.Shape commit tail (depth == 0 only) */
        if (is_attrwrite_shape_handler(h)) {
            if (depth != 0 || plan->commit_start_w >= 0) {
                return 0;
            }
            /* Scan from cw straight to Return.Empty: only AttrWrite.Shape*,
             * Move/LocalRead (not needed if none), optional single trailing
             * GetAttr.Shape*, then Return.Empty. */
            plan->commit_start_w = (int32_t)cw;
            uint32_t tw = cw;
            int saw_trailing_get = 0;
            int reached_ret = 0;
            while (tw < exec->nwords && plan->is_head[tw]) {
                int th = IR_HANDLER(exec->words[tw]);
                uint32_t tlen = plan->wlen[tw];
                plan->is_commit_tail[tw] = 1;
                plan->reach[tw] = 1;
                plan->eff_handler[tw] = (uint16_t)th;
                if (is_attrwrite_shape_handler(th)) {
                    if (saw_trailing_get || plan->nwrites >= MJ_INLINE_MAX_WRITES) {
                        return 0;
                    }
                    _PyIRWord w0 = exec->words[tw];
                    uint32_t afb_idx = IR_D(w0);
                    if (afb_idx == IR_FB_SHARED) {
                        return 0;
                    }
                    const _PyFbHeader *afh = _PyIR_FbEntry(exec->words, afb_idx);
                    if (afh == NULL || afh->kind != FB_ATTR) {
                        return 0;
                    }
                    const _PyFbAttr *afb = (const _PyFbAttr *)afh;
                    if (afb->type_version == 0) {
                        return 0;
                    }
                    MJInlineWrite *wr = &plan->writes[plan->nwrites++];
                    wr->w = tw;
                    wr->obj_slot = (uint16_t)IR_A(w0);
                    wr->val_slot = (uint16_t)IR_C(w0);
                    wr->type_version = afb->type_version;
                    wr->shape = afb->shape;
                    wr->offset = afb->offset;
                    tw += tlen;
                    continue;
                }
                if ((is_getattr_shape_handler(th) || is_getattr_polyshape_handler(th)) &&
                    !saw_trailing_get) {
                    _PyIRWord w0 = exec->words[tw];
                    uint32_t afb_idx = IR_D(w0);
                    if (afb_idx == IR_FB_SHARED) {
                        return 0;
                    }
                    const _PyFbHeader *afh = _PyIR_FbEntry(exec->words, afb_idx);
                    if (afh == NULL || afh->kind != FB_ATTR) {
                        return 0;
                    }
                    if (is_getattr_polyshape_handler(th)) {
                        if (!snapshot_poly_entries(exec, afh, 1, &plan->trailing_poly)) {
                            return 0;
                        }
                        plan->trailing_is_poly = 1;
                        plan->trailing_tv = 0;
                        plan->trailing_shape = 0;
                        plan->trailing_offset = 0;
                    }
                    else {
                        const _PyFbAttr *afb = (const _PyFbAttr *)afh;
                        if (afb->type_version == 0 || afb->read_kind != _Py_FB_READ_SHAPE) {
                            return 0;
                        }
                        plan->trailing_is_poly = 0;
                        plan->trailing_tv = afb->type_version;
                        plan->trailing_shape = afb->shape;
                        plan->trailing_offset = afb->offset;
                    }
                    saw_trailing_get = 1;
                    plan->trailing_get_w = (int32_t)tw;
                    plan->trailing_dst = (uint16_t)IR_A(w0);
                    plan->trailing_obj = (uint16_t)IR_B(w0);
                    tw += tlen;
                    continue;
                }
                if (th == ROP_HANDLER_Return_Empty) {
                    plan->commit_ret_slot = (uint16_t)IR_A(exec->words[tw]);
                    plan->nreturns++;
                    reached_ret = 1;
                    break;
                }
                return 0;
            }
            if (!reached_ret || plan->nwrites == 0) {
                return 0;
            }
            continue;
        }

        /* Nested Call.Exact / Call.BoundExact (must be pure!) */
        if (h == ROP_HANDLER_Call_Exact || h == ROP_HANDLER_Call_BoundExact) {
            MJInlinePlan nested;
            if (!analyze_callee(exec->words, cw, h, depth + 1, next_ancestors, &nested)) {
                return 0;
            }
            if (nested.nwrites != 0) {
                return 0;  /* only pure nested callees */
            }
            plan->is_nested_call[cw] = 1;
            plan->eff_handler[cw] = (uint16_t)h;
            if (nested.has_branches) {
                plan->has_branches = 1;
            }
            if (nested.max_depth_used > plan->max_depth_used) {
                plan->max_depth_used = nested.max_depth_used;
            }
            uint32_t next_w = cw + len;
            if (next_w >= exec->nwords || !plan->is_head[next_w]) {
                return 0;
            }
            if (!plan->reach[next_w]) {
                plan->reach[next_w] = 1;
                q[qt++] = next_w;
            }
            continue;
        }

        int eff = h;
        int spec = speculative_float_handler(exec, cw, h);
        if (spec != 0) {
            eff = spec;
        }
        if (!can_inline_pure_word(exec, cw, eff)) {
            return 0;
        }
        plan->eff_handler[cw] = (uint16_t)eff;

        int tgt = _PyMethodJit_StaticTarget(exec->words, cw);
        if (tgt >= 0) {
            if (tgt <= (int)cw || (uint32_t)tgt >= exec->nwords || !plan->is_head[tgt]) {
                return 0;  /* backward jump or invalid target */
            }
            plan->leader[tgt] = 1;
            plan->has_branches = 1;
            if (!plan->reach[tgt]) {
                plan->reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
        }
        uint32_t next_w = cw + len;
        if (next_w < exec->nwords) {
            if (!plan->is_head[next_w]) {
                return 0;
            }
            if (tgt >= 0) {
                plan->leader[next_w] = 1;
            }
            if (!plan->reach[next_w]) {
                plan->reach[next_w] = 1;
                q[qt++] = next_w;
            }
        }
    }

    if (plan->nreturns == 0) {
        return 0;
    }
    /* If there is a commit tail, disallow any OTHER return paths so we never
     * mix committed and pure returns in one callee. */
    if (plan->commit_start_w >= 0 && plan->nreturns != 1) {
        return 0;
    }
    return 1;
}

/* ---- Virtual-frame expansion context ----------------------------------- */

typedef struct {
    MJMethod *m;
    const MJInlinePlan *plan;
    int depth;
    int32_t fallback_bid;
    int32_t merge_bid;              /* >= 0 when multiple returns or branching nested call */
    int16_t ret_tpl_slot;           /* tpl_slot receiving return value if merge_bid >= 0 */
    _PyTraceRef single_ret_val;     /* return value when single-block inline */
    uint8_t single_ret_set;

    /* Per-callee-word block id for callee CFG leaders */
    int32_t word_bid[MJ_INLINE_MAX_WORDS];

    /* Virtual slots: cur SSA ref in current block + persistent tpl_slot if branching */
    _PyTraceRef vslot[MJ_INLINE_MAX_SLOTS];
    int16_t vslot_tpl[MJ_INLINE_MAX_SLOTS];

    /* Callee function object (and persistent tpl_slot if branching) */
    _PyTraceRef callee_func;
    int16_t func_tpl_slot;

    uint16_t *next_tpl_slot;
    const _PyCodeExec *const *ancestors;
} MJInlineCtx;

static int16_t
inl_alloc_tpl(MJInlineCtx *ic)
{
    uint16_t s = (*ic->next_tpl_slot)++;
    if ((uint32_t)s + 1u > ic->m->max_tpl_slots) {
        ic->m->max_tpl_slots = (uint32_t)s + 1u;
    }
    return (int16_t)s;
}

static _PyTraceRef
inl_get_callee_func(MJInlineCtx *ic, MJBlockEmit *be)
{
    if (ic->callee_func != _PyTRACE_NO_REF) {
        return ic->callee_func;
    }
    assert(ic->func_tpl_slot >= 0);
    ic->callee_func = _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->func_tpl_slot, _PyTRACE_REP_PTR);
    return ic->callee_func;
}

static _PyTraceRef
inl_read_vslot(MJInlineCtx *ic, MJBlockEmit *be, int slot)
{
    const _PyCodeExec *exec = ic->plan->exec;
    if (exec->const_image != NULL &&
        slot >= (int)exec->const_first &&
        slot < (int)(exec->const_first + exec->nconst)) {
        PyValueBorrow cv = exec->const_image[slot - exec->const_first];
        if (PyValue_IsNull(cv) || PyValue_IsInline(cv) ||
            (PyValue_IsObject(cv) && !_PyValue_PointerOwnsCount(cv))) {
            return _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, (int64_t)_PyValue_Word(cv));
        }
        /* Mortal constant: load dynamically through callee_func->func_code->_co_exec->const_image
         * (100% GC-safe because callee_func passed the func_version guard). */
        _PyTraceRef fn = inl_get_callee_func(ic, be);
        _PyTraceRef code = _PyMethodJit_BeLoadFieldCached(
            be, fn, _PyTRACE_FIELD_Function_code, _PyTRACE_REP_PTR, -1);
        _PyTraceRef cexec = _PyMethodJit_BeLoadAtOff(
            be, code, (int64_t)offsetof(PyCodeObject, _co_exec), _PyTRACE_REP_PTR);
        _PyTraceRef cimg = _PyMethodJit_BeLoadAtOff(
            be, cexec, (int64_t)offsetof(_PyCodeExec, const_image), _PyTRACE_REP_PTR);
        int64_t off = (int64_t)(slot - (int)exec->const_first) * (int64_t)sizeof(PyValueBorrow);
        return _PyMethodJit_BeLoadAtOff(be, cimg, off, _PyTRACE_REP_WORD);
    }
    if (slot < 0 || slot >= (int)ic->plan->nslots) {
        ic->m->failed = 1;
        return _PyTRACE_NO_REF;
    }
    if (ic->vslot[slot] != _PyTRACE_NO_REF) {
        return ic->vslot[slot];
    }
    if (ic->vslot_tpl[slot] >= 0) {
        _PyTraceRef r = _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->vslot_tpl[slot], _PyTRACE_REP_WORD);
        ic->vslot[slot] = r;
        return r;
    }
    return _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0);
}

static void
inl_write_vslot(MJInlineCtx *ic, MJBlockEmit *be, int slot, _PyTraceRef val)
{
    if (slot < 0 || slot >= (int)ic->plan->nslots) {
        return;
    }
    ic->vslot[slot] = val;
    if (ic->vslot_tpl[slot] >= 0) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ic->vslot_tpl[slot], val);
    }
}

/* ---- Single-word template expander inside virtual frame ---------------- */

typedef struct {
    uint16_t field[MAX_RECIPE_FIELDS];
    _PyTraceRef ref[MAX_RECIPE_FIELDS];
    uint8_t rep[MAX_RECIPE_FIELDS];
    int n;
} InlRecipe;

typedef struct {
    MJInlineCtx *ic;
    uint32_t cw;
    uint32_t wlen;
    const _PyTraceTpl *tpl;
    const _PyFbHeader *fb;
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS];
    _PyTraceRef cur_val[_PyTRACE_TPL_MAX_VALUES];
    int8_t val_recipe[_PyTRACE_TPL_MAX_VALUES];
    uint8_t tb_pure_miss[MJ_INLINE_MAX_TPL_BLOCKS];
    InlRecipe recipes[MAX_RECIPES];
    int nrecipes;
} InlWordCtx;

static _PyTraceRef
iwc_arg_ref(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplArg *a, uint8_t rep)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_VALUE:
            if (iwc->val_recipe[a->index] >= 0) {
                return (_PyTraceRef)(MJ_INLINE_REF_RECIPE + (uint32_t)iwc->val_recipe[a->index]);
            }
            return iwc->cur_val[a->index];
        case _PyTRACE_TPLARG_CONST:
            return _PyMethodJit_BeConst(be, rep == _PyTRACE_REP_NONE ? _PyTRACE_REP_I64 : rep,
                            iwc->consts[a->index]);
        case _PyTRACE_TPLARG_IMM:
            return _PyMethodJit_BeConst(be, rep == _PyTRACE_REP_NONE ? _PyTRACE_REP_I64 : rep,
                            (int64_t)iwc->opd[a->index]);
        case _PyTRACE_TPLARG_THREAD:
            return _PyMethodJit_BeThread(be);
        case _PyTRACE_TPLARG_FRAME:
            return (_PyTraceRef)MJ_INLINE_REF_VFRAME;
        case _PyTRACE_TPLARG_NULL:
            return _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0);
        default:
            iwc->ic->m->failed = 1;
            return _PyTRACE_NO_REF;
    }
}

static void
iwc_bind_edge(InlWordCtx *iwc, MJBlockEmit *be, int edge_idx, _PyTraceRef payload_ref)
{
    const _PyTraceTpl *t = iwc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;
    _PyTraceRef vals[_PyTRACE_TPL_MAX_VALUES];
    int8_t rec[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && iwc->val_recipe[ea->index] >= 0) {
            rec[i] = iwc->val_recipe[ea->index];
            vals[i] = _PyTRACE_NO_REF;
        }
        else {
            rec[i] = -1;
            vals[i] = iwc_arg_ref(iwc, be, ea, _PyTRACE_TPLV_REP(TPL_VALUE(t, pv)));
        }
    }
    if (npayload >= 1 && payload_ref != _PyTRACE_NO_REF) {
        uint16_t pv0 = TPL_PARAM(t, tb, 0);
        iwc->val_recipe[pv0] = -1;
        iwc->cur_val[pv0] = payload_ref;
    }
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        if (rec[i] >= 0) {
            iwc->val_recipe[pv] = rec[i];
            iwc->cur_val[pv] = _PyTRACE_NO_REF;
        }
        else {
            iwc->val_recipe[pv] = -1;
            iwc->cur_val[pv] = vals[i];
        }
    }
}

/* Inline snapshotted 1..4-entry poly probe for fb.PolyShape / fb.PolyMethod
 * inside an inlined callee (zero runtime reads from callee's _PyFbPoly table!). */
static int
iwc_expand_poly(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                int *out_next_bi)
{
    MJPolySnap ps;
    int is_shape = mj_is_poly_shape_op(op->op);
    if (!snapshot_poly_entries(iwc->ic->plan->exec, iwc->fb, is_shape, &ps) ||
        iwc->nrecipes >= MAX_RECIPES) {
        iwc->ic->m->failed = 1;
        return -1;
    }
    const _PyTraceTplEdge *e0 = TPL_EDGE(iwc->tpl, op->aux + 0);
    _PyTraceRef o_ref = iwc_arg_ref(iwc, be, TPL_ARG(iwc->tpl, op, 2), _PyTRACE_REP_PTR);
    if (iwc->ic->m->failed) {
        return -1;
    }
    _PyTraceRef tp = _PyMethodJit_BeLoadFieldCached(
        be, o_ref, _PyTRACE_FIELD_Object_type, _PyTRACE_REP_PTR, -1);
    _PyTraceRef ver = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyTRACE_FIELD_Type_version, _PyTRACE_REP_I64, -1);
    _PyTraceRef zero = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 0);

    _PyTraceRef m[FB_POLY_SIZE];
    _PyTraceRef any = _PyTRACE_NO_REF;
    for (int i = 0; i < ps.count; i++) {
        m[i] = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                             ver, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps.tv[i]));
        any = (i == 0) ? m[i] : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, any, m[i]);
    }
    _PyTraceRef hit = (ps.count == 1)
        ? m[0]
        : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Ne, _PyTRACE_REP_BOOL, any, zero);
    if (_PyMethodJit_BeEmitGuard(be, hit, iwc->ic->fallback_bid) < 0) {
        return -1;
    }

    int ridx = iwc->nrecipes++;
    InlRecipe *rec = &iwc->recipes[ridx];
    rec->n = 0;

    if (is_shape) {
        int same_shape = 1, same_off = 1;
        for (int i = 1; i < ps.count; i++) {
            if (ps.shape[i] != ps.shape[0]) same_shape = 0;
            if (ps.offset[i] != ps.offset[0]) same_off = 0;
        }
        _PyTraceRef want_shape, slot_off;
        if (same_shape) {
            want_shape = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps.shape[0]);
        }
        else {
            want_shape = zero;
            for (int i = 0; i < ps.count; i++) {
                _PyTraceRef mask = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64, zero, m[i]);
                _PyTraceRef part = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_And, _PyTRACE_REP_I64,
                                                 mask, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps.shape[i]));
                want_shape = (i == 0) ? part : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, want_shape, part);
            }
        }
        if (same_off) {
            slot_off = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps.offset[0]);
        }
        else {
            slot_off = zero;
            for (int i = 0; i < ps.count; i++) {
                _PyTraceRef mask = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64, zero, m[i]);
                _PyTraceRef part = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_And, _PyTRACE_REP_I64,
                                                 mask, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps.offset[i]));
                slot_off = (i == 0) ? part : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, slot_off, part);
            }
        }
        _PyTraceRef bsize = _PyMethodJit_BeLoadFieldCached(
            be, tp, _PyTRACE_FIELD_Type_basicsize, _PyTRACE_REP_SIZE, -1);
        _PyTraceRef iv = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, o_ref, bsize);
        _PyTraceRef obj_shape = _PyMethodJit_BeLoadFieldCached(
            be, iv, _PyTRACE_FIELD_InlineValues_shape, _PyTRACE_REP_I64, -1);
        _PyTraceRef sh_ok = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL, obj_shape, want_shape);
        if (_PyMethodJit_BeEmitGuard(be, sh_ok, iwc->ic->fallback_bid) < 0) {
            return -1;
        }
        uint16_t fids[5] = {
            _PyTRACE_FIELD_AttrRecipe_type_version,
            _PyTRACE_FIELD_AttrRecipe_aux,
            _PyTRACE_FIELD_AttrRecipe_offset,
            _PyTRACE_FIELD_AttrRecipe_read_kind,
            _PyTRACE_FIELD_AttrRecipe_values_layout,
        };
        _PyTraceRef fvals[5] = {
            ver, want_shape, slot_off,
            _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, _Py_FB_READ_SHAPE),
            _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1),
        };
        for (int fi = 0; fi < 5; fi++) {
            rec->field[fi] = fids[fi];
            rec->ref[fi] = fvals[fi];
            rec->rep[fi] = _PyTrace_Fields[fids[fi]].rep;
        }
        rec->n = 5;
    }
    else {
        /* fb.PolyMethod */
        int same_vl = 1, same_cv = 1;
        for (int i = 1; i < ps.count; i++) {
            if (ps.vlayout[i] != ps.vlayout[0]) same_vl = 0;
            if (ps.cval[i] != ps.cval[0]) same_cv = 0;
        }
        _PyTraceRef vlayout, cval;
        if (same_vl) {
            vlayout = _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, ps.vlayout[0]);
        }
        else {
            vlayout = zero;
            for (int i = 0; i < ps.count; i++) {
                if (!ps.vlayout[i]) continue;
                vlayout = (vlayout == zero) ? m[i]
                    : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, vlayout, m[i]);
            }
            vlayout = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Ne, _PyTRACE_REP_BOOL, vlayout, zero);
        }
        if (same_cv) {
            cval = _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, ps.cval[0]);
        }
        else {
            cval = zero;
            for (int i = 0; i < ps.count; i++) {
                _PyTraceRef mask = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64, zero, m[i]);
                _PyTraceRef part = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_And, _PyTRACE_REP_WORD,
                                                 mask, _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, ps.cval[i]));
                cval = (i == 0) ? part : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_WORD, cval, part);
            }
        }
        uint16_t fids[6] = {
            _PyTRACE_FIELD_AttrRecipe_type_version,
            _PyTRACE_FIELD_AttrRecipe_aux,
            _PyTRACE_FIELD_AttrRecipe_offset,
            _PyTRACE_FIELD_AttrRecipe_read_kind,
            _PyTRACE_FIELD_AttrRecipe_values_layout,
            _PyTRACE_FIELD_AttrRecipe_class_value,
        };
        _PyTraceRef fvals[6] = {ver, zero, zero, zero, vlayout, cval};
        for (int fi = 0; fi < 6; fi++) {
            rec->field[fi] = fids[fi];
            rec->ref[fi] = fvals[fi];
            rec->rep[fi] = _PyTrace_Fields[fids[fi]].rep;
        }
        rec->n = 6;
    }

    const _PyTraceTplBlock *tb = TPL_BLOCK(iwc->tpl, e0->block);
    if (tb->nparams >= 1) {
        uint16_t pv0 = TPL_PARAM(iwc->tpl, tb, 0);
        iwc->val_recipe[pv0] = (int8_t)ridx;
        iwc->cur_val[pv0] = _PyTRACE_NO_REF;
    }
    *out_next_bi = e0->block;
    return iwc->ic->m->failed ? -1 : 0;
}

static int
inl_span_first(const InlWordCtx *iwc, int i)
{
    int first = 0;
    for (int p = TPL_OPERAND(iwc->tpl, i)->prior; p != _PyTRACE_TPL_NO_OPERAND;
         p = TPL_OPERAND(iwc->tpl, p)->prior) {
        first += (int)iwc->opd[p];
    }
    return first;
}

static int
inl_span_slot(const InlWordCtx *iwc, int i, int j)
{
    const _PyTraceTplOperand *o = TPL_OPERAND(iwc->tpl, i);
    return _PyIR_SpanElementAt(&iwc->ic->plan->exec->words[iwc->cw],
                               o->nhead, o->fixed,
                               inl_span_first(iwc, i) + j);
}

/* Expand one pure callee word cw into *be.
 * Returns:
 *   >= 0: next callee word index if control stays straight-line in *be
 *   -1:   block terminated (MJ_TERM_BRANCH or MJ_TERM_JUMP to a leader block)
 *   -2:   fatal error (m->failed = 1) */
static int32_t
inl_expand_pure_word(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw)
{
    const MJInlinePlan *plan = ic->plan;
    int eff_h = plan->eff_handler[cw];
    if (eff_h == ROP_HANDLER_Jump_Direct) {
        int tgt = _PyMethodJit_StaticTarget(plan->exec->words, cw);
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = ic->word_bid[tgt];
        return -1;
    }

    InlWordCtx iwc;
    iwc.ic = ic;
    iwc.cw = cw;
    iwc.wlen = plan->wlen[cw];
    iwc.tpl = template_of(eff_h);
    iwc.fb = NULL;
    iwc.nrecipes = 0;
    tpl_init_consts(iwc.consts);

    const _PyTraceTpl *t = iwc.tpl;
    const _PyIRWord *wp = &plan->exec->words[cw];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        uint64_t v = field_bits(wp, o->offset, o->bits);
        switch (o->kind) {
            case _PyTRACE_TPLOPD_HOME:
                iwc.opd[i] = v + o->part;
                break;
            case _PyTRACE_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(
                    int64_t, (int64_t)(v << (64 - o->bits)), 64 - o->bits);
                iwc.opd[i] = (uint64_t)((int64_t)cw + 1 + d);
                break;
            }
            case _PyTRACE_TPLOPD_FB:
                iwc.opd[i] = v;
                iwc.fb = _PyIR_FbEntry(plan->exec->words, (uint32_t)v);
                break;
            default:
                iwc.opd[i] = v;
                break;
        }
    }
    for (int v = 0; v < t->nvalues; v++) {
        iwc.cur_val[v] = _PyTRACE_NO_REF;
        iwc.val_recipe[v] = -1;
    }
    tpl_compute_pure_miss(t, iwc.consts, iwc.tb_pure_miss);

    int cur_bi = 0;
    int steps = 0;
    while (cur_bi >= 0 && !ic->m->failed && steps++ < 64) {
        const _PyTraceTplBlock *tb = TPL_BLOCK(t, cur_bi);
        int next_bi = -1;
        for (int i = 0; i < tb->nops && !ic->m->failed; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, tb->ops + i);
            switch (op->code) {
                case _PyTRACE_TPL_USE:
                case _PyTRACE_TPL_TAKE:
                case _PyTRACE_TPL_EVICT:
                case _PyTRACE_TPL_HOME_OLD:
                    /* Virtual frame borrowed read (no own.Dup, no clear) */
                    iwc.cur_val[op->dst] = inl_read_vslot(ic, be, (int)iwc.opd[op->aux]);
                    iwc.val_recipe[op->dst] = -1;
                    break;
                case _PyTRACE_TPL_HOME_WRITE: {
                    _PyTraceRef v = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyTRACE_REP_WORD);
                    inl_write_vslot(ic, be, (int)iwc.opd[op->aux], v);
                    break;
                }
                case _PyTRACE_TPL_MOVE_HOMES:
                case _PyTRACE_TPL_COPY_HOMES: {
                    int n = (int)iwc.opd[op->aux];
                    for (int k = 0; k < n; k++) {
                        int from = inl_span_slot(&iwc, op->flags, k);
                        int to = inl_span_slot(&iwc, op->aux, k);
                        _PyTraceRef v = inl_read_vslot(ic, be, from);
                        inl_write_vslot(ic, be, to, v);
                    }
                    break;
                }
                case _PyTRACE_TPL_HOME_TAKE:
                case _PyTRACE_TPL_HOME_CLEAR:
                case _PyTRACE_TPL_RETIRE:
                case _PyTRACE_TPL_CLOSE:
                case _PyTRACE_TPL_POINT:
                    /* Virtual slots are borrowed: zero refcount traffic until commit */
                    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                        iwc.cur_val[op->dst] = _PyTRACE_NO_REF;
                        iwc.val_recipe[op->dst] = -1;
                    }
                    break;
                case _PyTRACE_TPL_CONST:
                    iwc.cur_val[op->dst] = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), op->rep);
                    iwc.val_recipe[op->dst] = -1;
                    break;
                case _PyTRACE_TPL_COUNT:
                    iwc.cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyTRACE_REP_SIZE, (int64_t)iwc.opd[op->aux]);
                    iwc.val_recipe[op->dst] = -1;
                    break;
                case _PyTRACE_TPL_SLOT:
                    iwc.cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)iwc.opd[op->aux]);
                    iwc.val_recipe[op->dst] = -1;
                    break;
                case _PyTRACE_TPL_VIEW: {
                    _PyTraceRef r = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyTRACE_REP_WORD);
                    if (r != _PyTRACE_NO_REF && op->rep == _PyTRACE_REP_PTR &&
                        r < inl_block(be)->ir->nins &&
                        inl_block(be)->ir->ins[r].rep == _PyTRACE_REP_WORD) {
                        _PyTraceRef a0[1] = {r};
                        _PyTraceRef folded = _PyMethodJit_BeTryFoldOp(
                            be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR, 0, 0, a0, 1);
                        if (folded != _PyTRACE_NO_REF) {
                            r = folded;
                        }
                        else {
                            _PyTraceIns ins = {
                                .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR,
                                .nargs = 1, .own = _PyTRACE_OWN_NONE,
                                .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                            };
                            r = _PyMethodJit_BeEmit(be, &ins, a0);
                            _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_AsObject,
                                                _PyTRACE_REP_PTR, 0, 0, a0, 1, r);
                        }
                    }
                    iwc.cur_val[op->dst] = r;
                    iwc.val_recipe[op->dst] = -1;
                    break;
                }
                case _PyTRACE_TPL_FB_LOAD: {
                    const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                    if (a0->kind == _PyTRACE_TPLARG_VALUE && iwc.val_recipe[a0->index] >= 0) {
                        const InlRecipe *rec = &iwc.recipes[iwc.val_recipe[a0->index]];
                        int found = 0;
                        for (int ri = 0; ri < rec->n; ri++) {
                            if (rec->field[ri] == op->aux) {
                                iwc.cur_val[op->dst] = rec->ref[ri];
                                iwc.val_recipe[op->dst] = -1;
                                found = 1;
                                break;
                            }
                        }
                        if (!found) {
                            ic->m->failed = 1;
                            return -2;
                        }
                        break;
                    }
                    if (a0->kind == _PyTRACE_TPLARG_FB) {
                        int64_t val = 0;
                        if (!snapshot_fb_field(iwc.fb, op->aux, &val)) {
                            ic->m->failed = 1;
                            return -2;
                        }
                        uint8_t rep = (op->flags & _PyTRACE_TPL_FB_GUARDED)
                            ? _PyTRACE_REP_WORD : op->rep;
                        iwc.cur_val[op->dst] = _PyMethodJit_BeConst(be, rep, val);
                        iwc.val_recipe[op->dst] = -1;
                        break;
                    }
                    ic->m->failed = 1;
                    return -2;
                }
                case _PyTRACE_TPL_RECIPE: {
                    if (iwc.nrecipes >= MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
                        ic->m->failed = 1;
                        return -2;
                    }
                    int ridx = iwc.nrecipes++;
                    InlRecipe *rec = &iwc.recipes[ridx];
                    rec->n = 0;
                    for (int k = 0; k + 1 < op->nargs; k += 2) {
                        int field = (int)iwc.consts[TPL_ARG(t, op, k)->index];
                        const _PyTraceTplArg *va = TPL_ARG(t, op, k + 1);
                        uint8_t rep = _PyTrace_Fields[field].rep;
                        _PyTraceRef v = iwc_arg_ref(&iwc, be, va, rep);
                        rec->field[rec->n] = (uint16_t)field;
                        rec->ref[rec->n] = v;
                        rec->rep[rec->n] = rep;
                        rec->n++;
                    }
                    iwc.val_recipe[op->dst] = (int8_t)ridx;
                    iwc.cur_val[op->dst] = _PyTRACE_NO_REF;
                    break;
                }
                case _PyTRACE_TPL_OP: {
                    if (op->op == _PyTRACE_OP_own_Dup) {
                        /* Virtual frame borrowed mode: no dup */
                        _PyTraceRef v = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyTRACE_REP_WORD);
                        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                            iwc.cur_val[op->dst] = v;
                            iwc.val_recipe[op->dst] = -1;
                        }
                        break;
                    }
                    if (op->op == _PyTRACE_OP_own_Close) {
                        break;
                    }
                    /* Virtual frame field substitution */
                    if (op->op == _PyTRACE_OP_obj_LoadField && op->nargs >= 1 &&
                        TPL_ARG(t, op, 0)->kind == _PyTRACE_TPLARG_FRAME) {
                        _PyTraceRef fn = inl_get_callee_func(ic, be);
                        _PyTraceRef r = _PyTRACE_NO_REF;
                        if (op->aux == _PyTRACE_FIELD_Frame_globals) {
                            r = _PyMethodJit_BeLoadFieldCached(be, fn, _PyTRACE_FIELD_Function_globals,
                                                     _PyTRACE_REP_PTR, -1);
                        }
                        else if (op->aux == _PyTRACE_FIELD_Frame_executable) {
                            r = _PyMethodJit_BeLoadFieldCached(be, fn, _PyTRACE_FIELD_Function_code,
                                                     _PyTRACE_REP_PTR, -1);
                        }
                        else if (op->aux == _PyTRACE_FIELD_Frame_funcobj) {
                            r = fn;
                        }
                        else {
                            ic->m->failed = 1;
                            return -2;
                        }
                        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                            iwc.cur_val[op->dst] = r;
                            iwc.val_recipe[op->dst] = -1;
                        }
                        break;
                    }
                    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
                    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
                    int n = 0;
                    int64_t imm = 0;
                    for (int ai = 0; ai < op->nargs; ai++) {
                        const _PyTraceTplArg *a = TPL_ARG(t, op, ai);
                        if (is_field_op(op->op) && ai == 1) {
                            if (a->kind == _PyTRACE_TPLARG_NOINDEX) { imm = -1; continue; }
                            if (a->kind == _PyTRACE_TPLARG_CONST) { imm = iwc.consts[a->index]; continue; }
                            if (a->kind == _PyTRACE_TPLARG_IMM) { imm = (int64_t)iwc.opd[a->index]; continue; }
                            args[n++] = iwc_arg_ref(&iwc, be, a, _PyTRACE_REP_SIZE);
                            continue;
                        }
                        int j = is_field_op(op->op) && ai > 1 ? ai - 1 : ai;
                        uint8_t arep = j < info->nargs ? info->args[j] : _PyTRACE_REP_I64;
                        args[n++] = iwc_arg_ref(&iwc, be, a, arep);
                    }
                    if (ic->m->failed) return -2;

                    /* Constant fold val.FromInlineInt */
                    if (op->op == _PyTRACE_OP_val_FromInlineInt && n == 1 &&
                        op->dst != _PyTRACE_TPL_NO_VALUE) {
                        const _PyTraceIR *ir = inl_block(be)->ir;
                        if (ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
                            _PyValue_IntFitsInline(ir->ins[args[0]].imm)) {
                            PyValue iv = PyValue_FromInlineInt(ir->ins[args[0]].imm);
                            iwc.cur_val[op->dst] = _PyMethodJit_BeConst(
                                be, _PyTRACE_REP_WORD, (int64_t)_PyValue_Word(iv));
                            iwc.val_recipe[op->dst] = -1;
                            break;
                        }
                    }

                    uint8_t rep;
                    if (op->dst == _PyTRACE_TPL_NO_VALUE) {
                        rep = _PyTRACE_REP_NONE;
                    }
                    else if (is_field_op(op->op)) {
                        rep = op->rep;
                    }
                    else {
                        rep = info->cases[0];
                        if (rep == _PyTRACE_REP_ANY) {
                            rep = n > 0 ? inl_block(be)->ir->ins[args[0]].rep : _PyTRACE_REP_I64;
                        }
                    }
                    uint16_t fld = is_field_op(op->op) ? op->aux : 0;
                    int64_t fimm = is_field_op(op->op) ? imm : 0;
                    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                        _PyTraceRef folded = _PyMethodJit_BeTryFoldOp(be, op->op, rep, fld, fimm, args, n);
                        if (folded != _PyTRACE_NO_REF) {
                            iwc.cur_val[op->dst] = folded;
                            iwc.val_recipe[op->dst] = -1;
                            break;
                        }
                    }
                    _PyTraceIns ins = {
                        .op = op->op, .rep = rep, .nargs = (uint8_t)n,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
                        .snap = _PyTRACE_NO_SNAP, .field = fld, .imm = fimm,
                    };
                    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
                    _PyMethodJit_BeRecordOpResult(be, op->op, rep, fld, fimm, args, n, r);
                    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                        iwc.cur_val[op->dst] = r;
                        iwc.val_recipe[op->dst] = -1;
                    }
                    break;
                }
                case _PyTRACE_TPL_CHECK: {
                    _PyTraceRef cond = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyTRACE_REP_BOOL);
                    if (_PyMethodJit_BeEmitGuard(be, cond, ic->fallback_bid) < 0) {
                        return -2;
                    }
                    break;
                }
                case _PyTRACE_TPL_CASES: {
                    if (op->op == _PyTRACE_OP_fb_PolyMethod ||
                        mj_is_poly_shape_op(op->op)) {
                        if (iwc_expand_poly(&iwc, be, op, &next_bi) < 0) {
                            return -2;
                        }
                        break;
                    }
                    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
                    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
                    for (int ai = 0; ai < op->nargs; ai++) {
                        uint8_t arep = ai < info->nargs ? info->args[ai] : _PyTRACE_REP_I64;
                        args[ai] = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, ai), arep);
                    }
                    if (ic->m->failed) return -2;
                    int g = _PyMethodJit_AddGuard(ic->m, inl_block(be), ic->fallback_bid);
                    if (g < 0) return -2;
                    _PyTraceIns ins = {
                        .op = op->op, .rep = info->cases[0], .nargs = (uint8_t)op->nargs,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
                        .snap = (uint16_t)g, .imm = 0,
                    };
                    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
                    if (op->op == _PyTRACE_OP_val_FloatWord && be->ebb != NULL &&
                        r < MJ_EBB_MAX_REFS && op->nargs == 1) {
                        _PyMethodJit_EbbInitRef(be->ebb, r);
                        be->ebb->flags[r] |= MJ_FACT_FLOAT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                        be->ebb->f64_of[r] = args[0];
                    }
                    const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    iwc_bind_edge(&iwc, be, op->aux + 0, r);
                    next_bi = e0->block;
                    break;
                }
                case _PyTRACE_TPL_GOTO: {
                    const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                    if (ge->block == _PyTRACE_TPL_NO_BLOCK || iwc.tb_pure_miss[ge->block]) {
                        inl_block(be)->term = MJ_TERM_JUMP;
                        inl_block(be)->succ[0] = ic->fallback_bid;
                        return -1;
                    }
                    iwc_bind_edge(&iwc, be, op->aux, _PyTRACE_NO_REF);
                    next_bi = ge->block;
                    break;
                }
                case _PyTRACE_TPL_BRANCH: {
                    _PyTraceRef cond = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyTRACE_REP_BOOL);
                    const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                    if (cond < inl_block(be)->ir->nins &&
                        inl_block(be)->ir->ins[cond].op == _PyTRACE_OP_trace_Const) {
                        int taken = inl_block(be)->ir->ins[cond].imm != 0 ? 0 : 1;
                        const _PyTraceTplEdge *te = TPL_EDGE(t, op->aux + taken);
                        if (te->block == _PyTRACE_TPL_NO_BLOCK || iwc.tb_pure_miss[te->block]) {
                            inl_block(be)->term = MJ_TERM_JUMP;
                            inl_block(be)->succ[0] = ic->fallback_bid;
                            return -1;
                        }
                        iwc_bind_edge(&iwc, be, op->aux + taken, _PyTRACE_NO_REF);
                        next_bi = te->block;
                        break;
                    }
                    int e0_miss = (e0->block == _PyTRACE_TPL_NO_BLOCK || e0->freq == 2 ||
                                   iwc.tb_pure_miss[e0->block]);
                    int e1_miss = (e1->block == _PyTRACE_TPL_NO_BLOCK || e1->freq == 2 ||
                                   iwc.tb_pure_miss[e1->block]);
                    if (!e0_miss && e1_miss) {
                        if (_PyMethodJit_BeEmitGuard(be, cond, ic->fallback_bid) < 0) return -2;
                        iwc_bind_edge(&iwc, be, op->aux + 0, _PyTRACE_NO_REF);
                        next_bi = e0->block;
                        break;
                    }
                    if (e0_miss && !e1_miss) {
                        _PyTraceRef nc = _PyMethodJit_BeEmitBinop(
                            be, _PyTRACE_OP_arith_SameBool, _PyTRACE_REP_BOOL,
                            cond, _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 0));
                        if (_PyMethodJit_BeEmitGuard(be, nc, ic->fallback_bid) < 0) return -2;
                        iwc_bind_edge(&iwc, be, op->aux + 1, _PyTRACE_NO_REF);
                        next_bi = e1->block;
                        break;
                    }
                    /* Genuine 2-way branch (e.g. TestBranch / BranchTruth): both arms
                     * exit cleanly to callee words (cw + wlen vs target). */
                    int32_t w0 = tpl_trivial_exit_word(t, iwc.opd, iwc.consts, cw, iwc.wlen, e0->block, 0);
                    int32_t w1 = tpl_trivial_exit_word(t, iwc.opd, iwc.consts, cw, iwc.wlen, e1->block, 0);
                    if (w0 >= 0 && w1 >= 0 &&
                        ic->word_bid[w0] >= 0 && ic->word_bid[w1] >= 0) {
                        inl_block(be)->term = MJ_TERM_BRANCH;
                        inl_block(be)->cond = cond;
                        inl_block(be)->succ[0] = ic->word_bid[w0];
                        inl_block(be)->succ[1] = ic->word_bid[w1];
                        return -1;
                    }
                    /* Fallback for rare non-trivial internal template diamonds */
                    ic->m->failed = 1;
                    return -2;
                }
                case _PyTRACE_TPL_MISS:
                    inl_block(be)->term = MJ_TERM_JUMP;
                    inl_block(be)->succ[0] = ic->fallback_bid;
                    return -1;
                case _PyTRACE_TPL_EXIT: {
                    if (op->aux == 0) {
                        uint32_t nw = cw + iwc.wlen;
                        if (plan->leader[nw]) {
                            inl_block(be)->term = MJ_TERM_JUMP;
                            inl_block(be)->succ[0] = ic->word_bid[nw];
                            return -1;
                        }
                        return (int32_t)nw;
                    }
                    if (op->aux == 1) {
                        uint32_t tw = (uint32_t)iwc.opd[TPL_ARG(t, op, 0)->index];
                        inl_block(be)->term = MJ_TERM_JUMP;
                        inl_block(be)->succ[0] = ic->word_bid[tw];
                        return -1;
                    }
                    /* Cold raise before any mutation -> fallback runs real callee for exact TB */
                    inl_block(be)->term = MJ_TERM_JUMP;
                    inl_block(be)->succ[0] = ic->fallback_bid;
                    return -1;
                }
                default:
                    ic->m->failed = 1;
                    return -2;
            }
        }
        cur_bi = next_bi;
    }
    ic->m->failed = 1;
    return -2;
}

/* ---- Two-phase AttrWrite.Shape commit tail (depth == 0 only) ----------- */

/* Guard that word v is uncounted (not a counted heap object): either non-object
 * (inline int/float/NULL/tagged index) or immortal (ob_refcnt high bit set).
 * Only used when a trailing GetAttr.Shape follows an AttrWrite.Shape so that
 * no __del__ finalizer can run between the store and the trailing read. */
static int
inl_guard_uncounted(MJInlineCtx *ic, MJBlockEmit *be, _PyTraceRef v)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return 0;
    }
    /* Fast check: exact inline int, exact bool, or exact None (covers 99.9% of
     * counters/flags like Task.hold's holdCount and task_holding). */
    _PyTraceRef a1[1] = {v};
    _PyTraceIns i_int = {
        .op = _PyTRACE_OP_val_ExactInt, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef is_int = _PyMethodJit_BeEmit(be, &i_int, a1);
    _PyTraceIns i_bool = {
        .op = _PyTRACE_OP_val_ExactBool, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef is_bool = _PyMethodJit_BeEmit(be, &i_bool, a1);
    _PyTraceIns i_none = {
        .op = _PyTRACE_OP_val_ExactNone, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef is_none = _PyMethodJit_BeEmit(be, &i_none, a1);
    _PyTraceRef u01 = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, is_int, is_bool);
    _PyTraceRef u012 = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, u01, is_none);
    _PyTraceRef ok = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Ne, _PyTRACE_REP_BOOL,
                                   u012, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 0));
    return _PyMethodJit_BeEmitGuard(be, ok, ic->fallback_bid);
}

static int
inl_emit_attr_shape_guard(MJInlineCtx *ic, MJBlockEmit *be, _PyTraceRef obj_word,
                          uint32_t tv, uint32_t shape, uint32_t offset,
                          _PyTraceRef *out_slot_base, _PyTraceRef *out_slot_val)
{
    _PyTraceRef a1[1] = {obj_word};
    _PyTraceRef is_obj = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_val_IsObject, _PyTRACE_REP_BOOL,
                                        0, 0, a1, 1);
    if (is_obj == _PyTRACE_NO_REF) {
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_val_IsObject, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        is_obj = _PyMethodJit_BeEmit(be, &ins, a1);
        _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_IsObject, _PyTRACE_REP_BOOL, 0, 0, a1, 1, is_obj);
    }
    if (_PyMethodJit_BeEmitGuard(be, is_obj, ic->fallback_bid) < 0) return -1;

    _PyTraceRef obj = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR,
                                     0, 0, a1, 1);
    if (obj == _PyTRACE_NO_REF) {
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        obj = _PyMethodJit_BeEmit(be, &ins, a1);
        _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR, 0, 0, a1, 1, obj);
    }
    _PyTraceRef tp = _PyMethodJit_BeLoadFieldCached(be, obj, _PyTRACE_FIELD_Object_type,
                                          _PyTRACE_REP_PTR, -1);
    _PyTraceRef cur_tv = _PyMethodJit_BeLoadFieldCached(be, tp, _PyTRACE_FIELD_Type_version,
                                              _PyTRACE_REP_I64, -1);
    _PyTraceRef tv_ok = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                                      cur_tv, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)tv));
    if (_PyMethodJit_BeEmitGuard(be, tv_ok, ic->fallback_bid) < 0) return -1;

    _PyTraceRef bsize = _PyMethodJit_BeLoadFieldCached(be, tp, _PyTRACE_FIELD_Type_basicsize,
                                             _PyTRACE_REP_SIZE, -1);
    _PyTraceRef iv = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, obj, bsize);
    _PyTraceRef cur_sh = _PyMethodJit_BeLoadFieldCached(be, iv, _PyTRACE_FIELD_InlineValues_shape,
                                              _PyTRACE_REP_I64, -1);
    _PyTraceRef sh_ok = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                                      cur_sh, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)shape));
    if (_PyMethodJit_BeEmitGuard(be, sh_ok, ic->fallback_bid) < 0) return -1;

    /* afb->offset is a byte offset from obj to the PyValue slot.
     * Compute slot_base = obj + (offset - offsetof(PyDictValues, values))
     * so InlineValues.values[0] addresses *(PyValue *)((char *)obj + offset). */
    int64_t base_off = (int64_t)offset -
        (int64_t)_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values].offset;
    _PyTraceRef slot_base = _PyMethodJit_BeEmitBinop(
        be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
        obj, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, base_off));
    _PyTraceRef la[1] = {slot_base};
    _PyTraceIns li = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_WORD, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_InlineValues_values, .imm = 0,
    };
    _PyTraceRef cur_v = _PyMethodJit_BeEmit(be, &li, la);
    _PyTraceRef pa[1] = {cur_v};
    _PyTraceIns pi = {
        .op = _PyTRACE_OP_val_Present, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef pres = _PyMethodJit_BeEmit(be, &pi, pa);
    if (_PyMethodJit_BeEmitGuard(be, pres, ic->fallback_bid) < 0) return -1;

    *out_slot_base = slot_base;
    *out_slot_val = cur_v;
    return ic->m->failed ? -1 : 0;
}

static int
inl_emit_attr_polyshape_guard(MJInlineCtx *ic, MJBlockEmit *be, _PyTraceRef obj_word,
                              const MJPolySnap *ps, _PyTraceRef *out_slot_base)
{
    _PyTraceRef a1[1] = {obj_word};
    _PyTraceRef is_obj = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_val_IsObject, _PyTRACE_REP_BOOL,
                                        0, 0, a1, 1);
    if (is_obj == _PyTRACE_NO_REF) {
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_val_IsObject, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        is_obj = _PyMethodJit_BeEmit(be, &ins, a1);
        _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_IsObject, _PyTRACE_REP_BOOL, 0, 0, a1, 1, is_obj);
    }
    if (_PyMethodJit_BeEmitGuard(be, is_obj, ic->fallback_bid) < 0) return -1;

    _PyTraceRef obj = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR,
                                     0, 0, a1, 1);
    if (obj == _PyTRACE_NO_REF) {
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        obj = _PyMethodJit_BeEmit(be, &ins, a1);
        _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR, 0, 0, a1, 1, obj);
    }
    _PyTraceRef tp = _PyMethodJit_BeLoadFieldCached(be, obj, _PyTRACE_FIELD_Object_type,
                                          _PyTRACE_REP_PTR, -1);
    _PyTraceRef ver = _PyMethodJit_BeLoadFieldCached(be, tp, _PyTRACE_FIELD_Type_version,
                                           _PyTRACE_REP_I64, -1);
    _PyTraceRef zero = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 0);

    _PyTraceRef m[FB_POLY_SIZE];
    _PyTraceRef any = _PyTRACE_NO_REF;
    for (int i = 0; i < ps->count; i++) {
        m[i] = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                             ver, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps->tv[i]));
        any = (i == 0) ? m[i] : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, any, m[i]);
    }
    _PyTraceRef hit = (ps->count == 1)
        ? m[0]
        : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Ne, _PyTRACE_REP_BOOL, any, zero);
    if (_PyMethodJit_BeEmitGuard(be, hit, ic->fallback_bid) < 0) return -1;

    int same_shape = 1, same_off = 1;
    for (int i = 1; i < ps->count; i++) {
        if (ps->shape[i] != ps->shape[0]) same_shape = 0;
        if (ps->offset[i] != ps->offset[0]) same_off = 0;
    }
    _PyTraceRef want_shape, byte_off;
    if (same_shape) {
        want_shape = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps->shape[0]);
    }
    else {
        want_shape = zero;
        for (int i = 0; i < ps->count; i++) {
            _PyTraceRef mask = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64, zero, m[i]);
            _PyTraceRef part = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_And, _PyTRACE_REP_I64,
                                             mask, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps->shape[i]));
            want_shape = (i == 0) ? part : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, want_shape, part);
        }
    }
    int64_t iv_vals_off = (int64_t)_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values].offset;
    if (same_off) {
        byte_off = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps->offset[0] - iv_vals_off);
    }
    else {
        byte_off = zero;
        for (int i = 0; i < ps->count; i++) {
            _PyTraceRef mask = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64, zero, m[i]);
            _PyTraceRef part = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_And, _PyTRACE_REP_I64,
                                             mask, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)ps->offset[i] - iv_vals_off));
            byte_off = (i == 0) ? part : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, byte_off, part);
        }
    }

    _PyTraceRef bsize = _PyMethodJit_BeLoadFieldCached(be, tp, _PyTRACE_FIELD_Type_basicsize,
                                             _PyTRACE_REP_SIZE, -1);
    _PyTraceRef iv = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, obj, bsize);
    _PyTraceRef obj_shape = _PyMethodJit_BeLoadFieldCached(be, iv, _PyTRACE_FIELD_InlineValues_shape,
                                                 _PyTRACE_REP_I64, -1);
    _PyTraceRef sh_ok = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL, obj_shape, want_shape);
    if (_PyMethodJit_BeEmitGuard(be, sh_ok, ic->fallback_bid) < 0) return -1;

    _PyTraceRef slot_base = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, obj, byte_off);
    _PyTraceRef la[1] = {slot_base};
    _PyTraceIns li = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_WORD, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_InlineValues_values, .imm = 0,
    };
    _PyTraceRef cur_v = _PyMethodJit_BeEmit(be, &li, la);
    _PyTraceRef pa[1] = {cur_v};
    _PyTraceIns pi = {
        .op = _PyTRACE_OP_val_Present, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef pres = _PyMethodJit_BeEmit(be, &pi, pa);
    if (_PyMethodJit_BeEmitGuard(be, pres, ic->fallback_bid) < 0) return -1;

    *out_slot_base = slot_base;
    return ic->m->failed ? -1 : 0;
}

/* ---- Caller commit / publish / operand retirement ---------------------- */

static int
inl_emit_caller_commit(MJMethod *m, uint32_t call_w, MJBlockEmit *be,
                       _PyTraceRef ret_val,
                       const _PyTraceRef *extra_closes, int nextra_closes,
                       int32_t next_bid)
{
    const _PyIRWord *head = &m->words[call_w];
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int fn_local = (head[0] & IR_F_LOCAL_B) != 0;

    /* 1. Take an owned reference to the return value BEFORE releasing any
     *    overwritten attributes, old dst, or temporary call operands! */
    _PyTraceRef ret_owned = _PyMethodJit_BeDup(be, ret_val);

    /* 2. Publish ret_owned into caller's dst_slot (saving old_dst). */
    _PyTraceRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
    _PyMethodJit_BeStoreHome(be, dst_slot, ret_owned);

    /* 3. Clear temporary caller fn_slot and temporary operand homes (deduping
     *    against dst_slot and each other so nothing is double-closed). */
    _PyTraceRef closes[MJ_INLINE_MAX_ARGS + 2];
    int closed_slots[MJ_INLINE_MAX_ARGS + 2];
    int ncloses = 0;

    if (!fn_local && fn_slot != dst_slot) {
        closes[ncloses] = _PyMethodJit_BeLoadHome(be, fn_slot);
        closed_slots[ncloses] = fn_slot;
        ncloses++;
        _PyMethodJit_BeStoreHome(be, fn_slot, _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0));
    }

    int nops = _PyIR_CallSlotOperands(head[0]);
    for (int oi = 0; oi < nops; oi++) {
        _PyIRWord ops = head[1 + oi / IR_OPERANDS_PER_WORD];
        int k = oi % IR_OPERANDS_PER_WORD;
        int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
        int is_local = (ops & (IR_F_LOCAL_A << k)) != 0;
        if (is_local || slot == dst_slot) {
            continue;
        }
        int dup_slot = 0;
        for (int ci = 0; ci < ncloses; ci++) {
            if (closed_slots[ci] == slot) {
                dup_slot = 1;
                break;
            }
        }
        if (dup_slot) {
            continue;
        }
        closes[ncloses] = _PyMethodJit_BeLoadHome(be, slot);
        closed_slots[ncloses] = slot;
        ncloses++;
        _PyMethodJit_BeStoreHome(be, slot, _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0));
    }

    /* 4. Close overwritten attribute values, old_dst, and spent caller temps.
     *    Preserve ret_owned in MJEbbState->slot_val[dst_slot] if NO close
     *    actually emits an effect (all uncounted!). */
    for (int i = 0; i < nextra_closes; i++) {
        _PyMethodJit_BeClose(be, extra_closes[i]);
    }
    _PyMethodJit_BeClose(be, old_dst);
    for (int i = ncloses - 1; i >= 0; i--) {
        _PyMethodJit_BeClose(be, closes[i]);
    }

    inl_block(be)->term = MJ_TERM_JUMP;
    inl_block(be)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

/* ---- Recursive callee body expander ------------------------------------ */

static int inl_expand_nested_call(MJInlineCtx *outer_ic, MJBlockEmit *be, uint32_t cw);

static int
inl_emit_entry_guards(MJMethod *m, MJBlockEmit *be, const MJInlinePlan *plan,
                      _PyTraceRef fn_word, int has_self, _PyTraceRef self_word,
                      int32_t fallback_bid,
                      _PyTraceRef *out_callee_func, _PyTraceRef *out_receiver)
{
    *out_callee_func = _PyTRACE_NO_REF;
    *out_receiver = _PyTRACE_NO_REF;

    if (!plan->is_bound) {
        /* Call.Exact: guard exact PyFunctionObject + func_version + self presence */
        _PyTraceRef a1[1] = {fn_word};
        _PyTraceRef is_obj = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_val_IsObject, _PyTRACE_REP_BOOL,
                                            0, 0, a1, 1);
        if (is_obj == _PyTRACE_NO_REF) {
            _PyTraceIns ins = {
                .op = _PyTRACE_OP_val_IsObject, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            };
            is_obj = _PyMethodJit_BeEmit(be, &ins, a1);
            _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_IsObject, _PyTRACE_REP_BOOL, 0, 0, a1, 1, is_obj);
        }
        if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) return -1;

        _PyTraceRef fn_obj = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR,
                                            0, 0, a1, 1);
        if (fn_obj == _PyTRACE_NO_REF) {
            _PyTraceIns ins = {
                .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR, .nargs = 1,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            };
            fn_obj = _PyMethodJit_BeEmit(be, &ins, a1);
            _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR, 0, 0, a1, 1, fn_obj);
        }
        _PyTraceRef tp = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyTRACE_FIELD_Object_type,
                                              _PyTRACE_REP_PTR, -1);
        _PyTraceRef tp_ok = _PyMethodJit_BeEmitBinop(
            be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
            tp, _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&PyFunction_Type));
        if (_PyMethodJit_BeEmitGuard(be, tp_ok, fallback_bid) < 0) return -1;

        _PyTraceRef ver = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyTRACE_FIELD_Function_version,
                                               _PyTRACE_REP_I64, -1);
        _PyTraceRef ver_ok = _PyMethodJit_BeEmitBinop(
            be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
            ver, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)plan->func_version));
        if (_PyMethodJit_BeEmitGuard(be, ver_ok, fallback_bid) < 0) return -1;

        if (has_self) {
            _PyTraceRef sa[1] = {self_word};
            _PyTraceIns si = {
                .op = _PyTRACE_OP_val_Present, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            };
            _PyTraceRef pres = _PyMethodJit_BeEmit(be, &si, sa);
            _PyTraceRef s_ok = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_SameBool, _PyTRACE_REP_BOOL,
                pres, _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, plan->self_present ? 1 : 0));
            if (_PyMethodJit_BeEmitGuard(be, s_ok, fallback_bid) < 0) return -1;
        }
        *out_callee_func = fn_obj;
    }
    else {
        /* Call.BoundExact: guard self absent, exact PyMethodObject, no weakrefs,
         * exact PyFunctionObject im_func, func_version match. */
        if (has_self) {
            _PyTraceRef sa[1] = {self_word};
            _PyTraceIns si = {
                .op = _PyTRACE_OP_val_Present, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            };
            _PyTraceRef pres = _PyMethodJit_BeEmit(be, &si, sa);
            _PyTraceRef absent = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_SameBool, _PyTRACE_REP_BOOL,
                pres, _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 0));
            if (_PyMethodJit_BeEmitGuard(be, absent, fallback_bid) < 0) return -1;
        }
        _PyTraceRef a1[1] = {fn_word};
        _PyTraceRef is_obj = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_val_IsObject, _PyTRACE_REP_BOOL,
                                            0, 0, a1, 1);
        if (is_obj == _PyTRACE_NO_REF) {
            _PyTraceIns ins = {
                .op = _PyTRACE_OP_val_IsObject, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            };
            is_obj = _PyMethodJit_BeEmit(be, &ins, a1);
            _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_IsObject, _PyTRACE_REP_BOOL, 0, 0, a1, 1, is_obj);
        }
        if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) return -1;

        _PyTraceRef m_obj = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR,
                                           0, 0, a1, 1);
        if (m_obj == _PyTRACE_NO_REF) {
            _PyTraceIns ins = {
                .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR, .nargs = 1,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            };
            m_obj = _PyMethodJit_BeEmit(be, &ins, a1);
            _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR, 0, 0, a1, 1, m_obj);
        }
        _PyTraceRef mtp = _PyMethodJit_BeLoadFieldCached(be, m_obj, _PyTRACE_FIELD_Object_type,
                                               _PyTRACE_REP_PTR, -1);
        _PyTraceRef mtp_ok = _PyMethodJit_BeEmitBinop(
            be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
            mtp, _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&PyMethod_Type));
        if (_PyMethodJit_BeEmitGuard(be, mtp_ok, fallback_bid) < 0) return -1;

        _PyTraceRef wrefs = _PyMethodJit_BeLoadFieldCached(be, m_obj, _PyTRACE_FIELD_Method_weakrefs,
                                                 _PyTRACE_REP_PTR, -1);
        _PyTraceRef no_wr = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                                          wrefs, _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR, 0));
        if (_PyMethodJit_BeEmitGuard(be, no_wr, fallback_bid) < 0) return -1;

        _PyTraceRef fn_obj = _PyMethodJit_BeLoadFieldCached(be, m_obj, _PyTRACE_FIELD_Method_func,
                                                  _PyTRACE_REP_PTR, -1);
        _PyTraceRef ftp = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyTRACE_FIELD_Object_type,
                                               _PyTRACE_REP_PTR, -1);
        _PyTraceRef ftp_ok = _PyMethodJit_BeEmitBinop(
            be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
            ftp, _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&PyFunction_Type));
        if (_PyMethodJit_BeEmitGuard(be, ftp_ok, fallback_bid) < 0) return -1;

        _PyTraceRef ver = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyTRACE_FIELD_Function_version,
                                               _PyTRACE_REP_I64, -1);
        _PyTraceRef ver_ok = _PyMethodJit_BeEmitBinop(
            be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
            ver, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)plan->func_version));
        if (_PyMethodJit_BeEmitGuard(be, ver_ok, fallback_bid) < 0) return -1;

        *out_callee_func = fn_obj;
        *out_receiver = _PyMethodJit_BeLoadFieldCached(be, m_obj, _PyTRACE_FIELD_Method_self,
                                             _PyTRACE_REP_WORD, -1);
    }

    /* Monitoring / tracing / eval-breaker guard:
     * tstate->eval_breaker == callee_func->func_code->_co_instrumentation_version.
     * Proves callee is unobserved, instrumentation is current, and no eval-breaker
     * events (signals/GC/tracing) are pending. */
    static_assert(sizeof(((PyCodeObject *)0)->_co_instrumentation_version) == sizeof(int64_t),
                  "_co_instrumentation_version must be 64-bit");
    _PyTraceRef tstate = _PyMethodJit_BeThread(be);
    _PyTraceRef ccode = _PyMethodJit_BeLoadFieldCached(be, *out_callee_func,
                                             _PyTRACE_FIELD_Function_code,
                                             _PyTRACE_REP_PTR, -1);
    _PyTraceRef cver = _PyMethodJit_BeLoadAtOff(
        be, ccode, (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
        _PyTRACE_REP_I64);
    _PyTraceRef a_brk[1] = {tstate};
    _PyTraceIns i_brk = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Thread_eval_breaker, .imm = -1,
    };
    _PyTraceRef brk = _PyMethodJit_BeEmit(be, &i_brk, a_brk);
    _PyTraceRef mon_ok = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL, brk, cver);
    if (_PyMethodJit_BeEmitGuard(be, mon_ok, fallback_bid) < 0) return -1;

    return m->failed ? -1 : 0;
}

static int
inl_expand_body(MJInlineCtx *ic, MJBlockEmit *be,
                uint32_t root_call_w, int32_t root_next_bid)
{
    const MJInlinePlan *plan = ic->plan;
    MJMethod *m = ic->m;

    /* Pre-allocate MJBlocks for callee CFG leaders (> start_w) */
    for (uint32_t cw = 0; cw < plan->exec->nwords; cw++) {
        ic->word_bid[cw] = -1;
    }
    ic->word_bid[plan->start_w] = be->bid;
    for (uint32_t cw = plan->start_w + 1; cw < plan->exec->nwords; cw++) {
        if (plan->reach[cw] && plan->leader[cw] &&
            !(plan->commit_start_w >= 0 && (int32_t)cw > plan->commit_start_w)) {
            int32_t bid = _PyMethodJit_NewBlock(m, -1, 0);
            if (bid < 0) return -1;
            ic->word_bid[cw] = bid;
        }
    }

    /* Emit each leader's straight-line run */
    MJEbbState *local_ebb = _PyTraceZone_Alloc(&m->zone, sizeof(*local_ebb));
    if (local_ebb == NULL) {
        m->failed = 1;
        return -1;
    }
    for (uint32_t lw = plan->start_w; lw < plan->exec->nwords; lw++) {
        if (!plan->reach[lw] || !plan->leader[lw] ||
            (plan->commit_start_w >= 0 && (int32_t)lw > plan->commit_start_w)) {
            continue;
        }
        MJBlockEmit cur_be;
        MJBlockEmit *pbe;
        if (lw == plan->start_w) {
            pbe = be;
        }
        else {
            _PyMethodJit_BeInit(&cur_be, m, ic->word_bid[lw], be->py_word, 0, local_ebb);
            pbe = &cur_be;
            ic->callee_func = _PyTRACE_NO_REF;
            for (int s = 0; s < (int)plan->nslots; s++) {
                ic->vslot[s] = _PyTRACE_NO_REF;
            }
        }

        uint32_t cw = lw;
        while (cw < plan->exec->nwords && !m->failed) {
            /* Commit tail (AttrWrite.Shape* [+ optional trailing GetAttr.Shape] + Return.Empty) */
            if (plan->commit_start_w >= 0 && (int32_t)cw == plan->commit_start_w) {
                assert(ic->depth == 0);
                /* Phase 1: check ALL guards before ANY store! */
                _PyTraceRef wr_sbase[MJ_INLINE_MAX_WRITES];
                _PyTraceRef wr_old_pre[MJ_INLINE_MAX_WRITES];
                _PyTraceRef wr_val[MJ_INLINE_MAX_WRITES];
                for (int wi = 0; wi < plan->nwrites; wi++) {
                    const MJInlineWrite *wr = &plan->writes[wi];
                    _PyTraceRef ow = inl_read_vslot(ic, pbe, wr->obj_slot);
                    wr_val[wi] = inl_read_vslot(ic, pbe, wr->val_slot);
                    /* Guard value is present (NULL means delattr, must bail to fallback) */
                    _PyTraceRef va[1] = {wr_val[wi]};
                    _PyTraceIns vi = {
                        .op = _PyTRACE_OP_val_Present, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                    };
                    _PyTraceRef vpres = _PyMethodJit_BeEmit(pbe, &vi, va);
                    if (_PyMethodJit_BeEmitGuard(pbe, vpres, ic->fallback_bid) < 0) {
                        return -1;
                    }
                    if (inl_emit_attr_shape_guard(ic, pbe, ow, wr->type_version,
                                                  wr->shape, wr->offset,
                                                  &wr_sbase[wi], &wr_old_pre[wi]) < 0) {
                        return -1;
                    }
                    if (plan->trailing_get_w >= 0) {
                        /* Ensure closing overwritten value cannot run __del__ before trailing read */
                        if (inl_guard_uncounted(ic, pbe, wr_old_pre[wi]) < 0) {
                            return -1;
                        }
                    }
                }
                _PyTraceRef tg_sbase = _PyTRACE_NO_REF;
                _PyTraceRef tg_pre = _PyTRACE_NO_REF;
                if (plan->trailing_get_w >= 0) {
                    _PyTraceRef tow = inl_read_vslot(ic, pbe, plan->trailing_obj);
                    if (plan->trailing_is_poly) {
                        if (inl_emit_attr_polyshape_guard(ic, pbe, tow, &plan->trailing_poly,
                                                          &tg_sbase) < 0) {
                            return -1;
                        }
                    }
                    else {
                        if (inl_emit_attr_shape_guard(ic, pbe, tow, plan->trailing_tv,
                                                      plan->trailing_shape, plan->trailing_offset,
                                                      &tg_sbase, &tg_pre) < 0) {
                            return -1;
                        }
                    }
                }

                /* Phase 2: COMMIT! Zero guards remain; perform all stores in order. */
                _PyTraceRef old_to_close[MJ_INLINE_MAX_WRITES];
                for (int wi = 0; wi < plan->nwrites; wi++) {
                    _PyTraceRef nv = _PyMethodJit_BeDup(pbe, wr_val[wi]);
                    _PyTraceRef la[1] = {wr_sbase[wi]};
                    _PyTraceIns li = {
                        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_WORD, .nargs = 1,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                        .field = _PyTRACE_FIELD_InlineValues_values, .imm = 0,
                    };
                    old_to_close[wi] = _PyMethodJit_BeEmit(pbe, &li, la);
                    _PyMethodJit_BeInitField(pbe, wr_sbase[wi], _PyTRACE_FIELD_InlineValues_values, 0, nv);
                }
                if (plan->trailing_get_w >= 0) {
                    _PyTraceRef la[1] = {tg_sbase};
                    _PyTraceIns li = {
                        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_WORD, .nargs = 1,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                        .field = _PyTRACE_FIELD_InlineValues_values, .imm = 0,
                    };
                    _PyTraceRef tv = _PyMethodJit_BeEmit(pbe, &li, la);
                    inl_write_vslot(ic, pbe, plan->trailing_dst, tv);
                }
                _PyTraceRef ret_v = inl_read_vslot(ic, pbe, plan->commit_ret_slot);
                if (inl_emit_caller_commit(m, root_call_w, pbe, ret_v,
                                           old_to_close, plan->nwrites,
                                           root_next_bid) < 0) {
                    return -1;
                }
                break;
            }

            /* Return.Empty */
            if (plan->eff_handler[cw] == ROP_HANDLER_Return_Empty) {
                int rslot = (int)IR_A(plan->exec->words[cw]);
                _PyTraceRef rv = inl_read_vslot(ic, pbe, rslot);
                if (ic->merge_bid >= 0) {
                    _PyMethodJit_BeStoreTpl(pbe, (uint16_t)ic->ret_tpl_slot, rv);
                    inl_block(pbe)->term = MJ_TERM_JUMP;
                    inl_block(pbe)->succ[0] = ic->merge_bid;
                }
                else if (ic->depth == 0) {
                    if (inl_emit_caller_commit(m, root_call_w, pbe, rv, NULL, 0,
                                               root_next_bid) < 0) {
                        return -1;
                    }
                }
                else {
                    ic->single_ret_val = rv;
                    ic->single_ret_set = 1;
                }
                break;
            }

            /* Nested pure Call.Exact / Call.BoundExact */
            if (plan->is_nested_call[cw]) {
                int32_t old_bid = pbe->bid;
                if (inl_expand_nested_call(ic, pbe, cw) < 0) {
                    return -1;
                }
                if (pbe->bid != old_bid) {
                    /* Nested call branched and merged into a fresh block: invalidate
                     * outer block-local SSA cache so subsequent reads reload from tpl_slots. */
                    ic->callee_func = _PyTRACE_NO_REF;
                    for (int s = 0; s < (int)plan->nslots; s++) {
                        ic->vslot[s] = _PyTRACE_NO_REF;
                    }
                    /* Restore dst slot value if already written in the new block */
                    int dst_s = (int)IR_A(plan->exec->words[cw]);
                    if (dst_s < (int)plan->nslots && ic->vslot_tpl[dst_s] >= 0) {
                        ic->vslot[dst_s] = _PyMethodJit_BeLoadTpl(
                            pbe, (uint16_t)ic->vslot_tpl[dst_s], _PyTRACE_REP_WORD);
                    }
                }
                uint32_t nw = cw + plan->wlen[cw];
                if (plan->leader[nw]) {
                    inl_block(pbe)->term = MJ_TERM_JUMP;
                    inl_block(pbe)->succ[0] = ic->word_bid[nw];
                    break;
                }
                cw = nw;
                continue;
            }

            /* Pure word template expansion */
            int32_t next_cw = inl_expand_pure_word(ic, pbe, cw);
            if (next_cw == -2) {
                return -1;
            }
            if (next_cw < 0) {
                break;
            }
            cw = (uint32_t)next_cw;
        }
    }
    return m->failed ? -1 : 0;
}

static int
inl_expand_nested_call(MJInlineCtx *outer_ic, MJBlockEmit *be, uint32_t cw)
{
    const _PyCodeExec *outer_exec = outer_ic->plan->exec;
    int h = IR_HANDLER(outer_exec->words[cw]);
    MJInlinePlan nested;
    if (!analyze_callee(outer_exec->words, cw, h, outer_ic->depth + 1,
                        outer_ic->ancestors, &nested)) {
        outer_ic->m->failed = 1;
        return -1;
    }

    const _PyIRWord *head = &outer_exec->words[cw];
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int has_self = _PyIR_CallHasSelf(head[0]);
    _PyTraceRef fn_word = inl_read_vslot(outer_ic, be, fn_slot);
    _PyTraceRef self_word = has_self
        ? inl_read_vslot(outer_ic, be, _PyIR_CallOperand(head, 0))
        : _PyTRACE_NO_REF;

    _PyTraceRef cfunc = _PyTRACE_NO_REF, receiver = _PyTRACE_NO_REF;
    if (inl_emit_entry_guards(outer_ic->m, be, &nested, fn_word, has_self, self_word,
                              outer_ic->fallback_bid, &cfunc, &receiver) < 0) {
        return -1;
    }

    MJInlineCtx nic;
    nic.m = outer_ic->m;
    nic.plan = &nested;
    nic.depth = outer_ic->depth + 1;
    nic.fallback_bid = outer_ic->fallback_bid;
    nic.next_tpl_slot = outer_ic->next_tpl_slot;
    nic.single_ret_val = _PyTRACE_NO_REF;
    nic.single_ret_set = 0;

    const _PyCodeExec *anc[MJ_INLINE_MAX_DEPTH + 1];
    for (int i = 0; i <= outer_ic->depth + 1; i++) {
        anc[i] = outer_ic->ancestors[i];
    }
    anc[nic.depth] = outer_exec;
    nic.ancestors = anc;

    int need_merge = (nested.has_branches || nested.nreturns > 1);
    if (need_merge) {
        nic.merge_bid = _PyMethodJit_NewBlock(nic.m, -1, 0);
        if (nic.merge_bid < 0) return -1;
        nic.ret_tpl_slot = inl_alloc_tpl(&nic);
        nic.func_tpl_slot = inl_alloc_tpl(&nic);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)nic.func_tpl_slot, cfunc);
    }
    else {
        nic.merge_bid = -1;
        nic.ret_tpl_slot = -1;
        nic.func_tpl_slot = -1;
    }
    nic.callee_func = cfunc;

    /* Bind nested callee arguments from outer virtual frame */
    _PyTraceRef zero_w = _PyTRACE_NO_REF;
    for (int s = 0; s < (int)nested.nslots; s++) {
        nic.vslot[s] = _PyTRACE_NO_REF;
        nic.vslot_tpl[s] = need_merge ? inl_alloc_tpl(&nic) : -1;
    }
    int dst_arg = 0;
    if (nested.is_bound) {
        inl_write_vslot(&nic, be, 0, receiver);
        dst_arg = 1;
    }
    int n_opd = nested.argc - dst_arg;
    for (int ai = 0; ai < n_opd; ai++) {
        int oslot = _PyIR_CallOperand(head, (int)nested.first_arg + ai);
        _PyTraceRef av = inl_read_vslot(outer_ic, be, oslot);
        inl_write_vslot(&nic, be, dst_arg + ai, av);
    }
    if (need_merge) {
        for (int s = nested.argc; s < (int)nested.nslots; s++) {
            if (s >= (int)nested.exec->const_first &&
                s < (int)(nested.exec->const_first + nested.exec->nconst)) {
                continue;
            }
            if (zero_w == _PyTRACE_NO_REF) {
                zero_w = _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0);
            }
            _PyMethodJit_BeStoreTpl(be, (uint16_t)nic.vslot_tpl[s], zero_w);
        }
    }

    if (inl_expand_body(&nic, be, 0, -1) < 0) {
        return -1;
    }

    _PyTraceRef ret_v;
    if (need_merge) {
        MJEbbState *ebb = be->ebb;
        _PyMethodJit_BeInit(be, outer_ic->m, nic.merge_bid, be->py_word, 0, ebb);
        ret_v = _PyMethodJit_BeLoadTpl(be, (uint16_t)nic.ret_tpl_slot, _PyTRACE_REP_WORD);
    }
    else {
        if (!nic.single_ret_set) {
            outer_ic->m->failed = 1;
            return -1;
        }
        ret_v = nic.single_ret_val;
    }
    if (dst_slot < (int)outer_ic->plan->nslots) {
        inl_write_vslot(outer_ic, be, dst_slot, ret_v);
    }
    return outer_ic->m->failed ? -1 : 0;
}

/* ---- Public entry point called from Python/method_expand.c ------------- */

int
_PyMethodJit_TryInlineCall(MJMethod *m, uint32_t w, int handler, MJBlockEmit *ebb_be)
{
    if (handler != ROP_HANDLER_Call_Exact && handler != ROP_HANDLER_Call_BoundExact) {
        return 0;
    }
    if (inl_block(ebb_be)->nguards >= MJ_MAX_BLOCK_GUARDS - 32) {
        return 0;
    }

    const _PyCodeExec *ancestors[MJ_INLINE_MAX_DEPTH + 1] = { m->exec, NULL, NULL };
    MJInlinePlan plan;
    if (!analyze_callee(m->words, w, handler, 0, ancestors, &plan)) {
        return 0;
    }

    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + call_wlen);
    if (next_bid < 0) {
        return -1;
    }

    /* Create cold fallback block running the normal un-inlined Call.Exact /
     * Call.BoundExact word (which handles misses, tracing, recursion errors,
     * monkey-patching, etc.). */
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    if (_PyMethodJit_ExpandTemplateWord(m, w, handler, fallback_bid, 1, -1, NULL) < 0) {
        return -1;
    }

    /* Entry guards in caller's entry block */
    const _PyIRWord *head = &m->words[w];
    int fn_slot = (int)IR_B(head[0]);
    int has_self = _PyIR_CallHasSelf(head[0]);
    _PyTraceRef fn_word = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
    _PyTraceRef self_word = has_self
        ? _PyMethodJit_BeLoadHome(ebb_be, _PyIR_CallOperand(head, 0))
        : _PyTRACE_NO_REF;

    _PyTraceRef cfunc = _PyTRACE_NO_REF, receiver = _PyTRACE_NO_REF;
    if (inl_emit_entry_guards(m, ebb_be, &plan, fn_word, has_self, self_word,
                              fallback_bid, &cfunc, &receiver) < 0) {
        return -1;
    }

    /* Recursion depth guard: caller->depth + max_depth_used <= tstate->depth_soft
     * (equivalently depth < soft for depth 1, depth + 1 < soft for depth 2). */
    _PyTraceRef tstate = _PyMethodJit_BeThread(ebb_be);
    _PyTraceRef frame = _PyMethodJit_BeFrame(ebb_be);
    _PyTraceRef depth = _PyMethodJit_BeLoadFieldCached(ebb_be, frame, _PyTRACE_FIELD_Frame_depth,
                                             _PyTRACE_REP_I64, -1);
    _PyTraceRef a_soft[1] = {tstate};
    _PyTraceIns i_soft = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Thread_depth_soft, .imm = -1,
    };
    _PyTraceRef soft = _PyMethodJit_BeEmit(ebb_be, &i_soft, a_soft);
    _PyTraceRef need_depth = _PyMethodJit_BeEmitBinop(
        ebb_be, _PyTRACE_OP_arith_Add, _PyTRACE_REP_I64,
        depth, _PyMethodJit_BeConst(ebb_be, _PyTRACE_REP_I64, (int64_t)plan.max_depth_used));
    _PyTraceRef depth_ok = _PyMethodJit_BeEmitBinop(
        ebb_be, _PyTRACE_OP_arith_Le, _PyTRACE_REP_BOOL, need_depth, soft);
    if (_PyMethodJit_BeEmitGuard(ebb_be, depth_ok, fallback_bid) < 0) {
        return -1;
    }

    /* Set up virtual callee frame */
    uint16_t next_tpl = 0;
    MJInlineCtx ic;
    ic.m = m;
    ic.plan = &plan;
    ic.depth = 0;
    ic.fallback_bid = fallback_bid;
    ic.next_tpl_slot = &next_tpl;
    ic.ancestors = ancestors;
    ic.single_ret_val = _PyTRACE_NO_REF;
    ic.single_ret_set = 0;

    int need_merge = (plan.nreturns > 1);
    if (need_merge) {
        ic.merge_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (ic.merge_bid < 0) return -1;
        ic.ret_tpl_slot = inl_alloc_tpl(&ic);
    }
    else {
        ic.merge_bid = -1;
        ic.ret_tpl_slot = -1;
    }
    if (plan.has_branches) {
        ic.func_tpl_slot = inl_alloc_tpl(&ic);
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.func_tpl_slot, cfunc);
    }
    else {
        ic.func_tpl_slot = -1;
    }
    ic.callee_func = cfunc;

    for (int s = 0; s < (int)plan.nslots; s++) {
        ic.vslot[s] = _PyTRACE_NO_REF;
        ic.vslot_tpl[s] = plan.has_branches ? inl_alloc_tpl(&ic) : -1;
    }
    int dst_arg = 0;
    if (plan.is_bound) {
        inl_write_vslot(&ic, ebb_be, 0, receiver);
        dst_arg = 1;
    }
    int n_opd = plan.argc - dst_arg;
    for (int ai = 0; ai < n_opd; ai++) {
        int oslot = _PyIR_CallOperand(head, (int)plan.first_arg + ai);
        _PyTraceRef av = _PyMethodJit_BeLoadHome(ebb_be, oslot);
        inl_write_vslot(&ic, ebb_be, dst_arg + ai, av);
    }
    if (plan.has_branches) {
        _PyTraceRef zero_w = _PyTRACE_NO_REF;
        for (int s = plan.argc; s < (int)plan.nslots; s++) {
            if (s >= (int)plan.exec->const_first &&
                s < (int)(plan.exec->const_first + plan.exec->nconst)) {
                continue;
            }
            if (zero_w == _PyTRACE_NO_REF) {
                zero_w = _PyMethodJit_BeConst(ebb_be, _PyTRACE_REP_WORD, 0);
            }
            _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.vslot_tpl[s], zero_w);
        }
    }

    if (inl_expand_body(&ic, ebb_be, w, next_bid) < 0) {
        return -1;
    }

    if (need_merge) {
        MJEbbState *ebb = ebb_be->ebb;
        _PyMethodJit_BeInit(ebb_be, m, ic.merge_bid, w, 0, ebb);
        _PyTraceRef rv = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)ic.ret_tpl_slot, _PyTRACE_REP_WORD);
        if (inl_emit_caller_commit(m, w, ebb_be, rv, NULL, 0, next_bid) < 0) {
            return -1;
        }
    }

    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyJitLog_Enabled(interp, _PyJIT_LOG_METHOD_INLINE, m->code)) {
        char caller_name[256], callee_name[256];
        _PyJitLog_CodeName(m->code, caller_name, sizeof(caller_name));
        _PyJitLog_CodeName(plan.code, callee_name, sizeof(callee_name));
        _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_INLINE,
                         "[method-jit:inline] %s w%u -> %s (%u words, branches=%u, writes=%u, depth=%u)\n",
                         caller_name, w, callee_name,
                         plan.exec->nwords, (unsigned)plan.has_branches,
                         (unsigned)plan.nwrites, (unsigned)plan.max_depth_used);
    }

    return m->failed ? -1 : 1;
}

#endif  /* _PY_JIT_SUPPORTED */
