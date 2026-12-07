/* General small-callee inliner for the direct-lowering SSA method JIT
 * (Python/method_inline.c).
 *
 * Inlines hot Call.Exact, Call.BoundExact, Call.Init, Call.PyGeneral
 * (positional + default arguments), and monomorphic/bimorphic Call.PolyExact
 * sites targeting acyclic Python callees (<= 64 IR words, <= 40 slots,
 * per-caller inline word budget) directly into the caller's CFG.
 *
 * Two execution modes:
 *   Mode 0 (Pure / Two-Phase Commit, borrowed virtual slots):
 *     Zero refcount traffic inside the callee; every guard miss or error
 *     before commit jumps directly to the un-inlined Call.* fallback block
 *     with all caller homes untouched.  Supports nested pure inlining up to
 *     depth 2 and straight-line AttrWrite.Shape tails.
 *   Mode 1 (Owned Virtual Frame + Lazy Materialization, depth 0):
 *     Supports general heap writes (AttrWrite.*, SetItem.*, List.Append, ...),
 *     non-reentering LOWER_CALL ops (reentry == _PyJIT_REENTRY_NONE: len,
 *     isinstance, Build.*, GetItem.Dict, Call.Bound*, ...), Call.Init,
 *     default arguments, callees with co_exceptiontable, and cold un-inlinable
 *     branches (e.g. cold raise / helper calls).  After entry guards (including
 *     frame.Space) pass, virtual slots live in contiguous caller tpl_slots as
 *     owned PyValues.  On any post-entry guard miss, cold un-inlined word, or
 *     exception, a cold MJ_TERM_MATERIALIZE stub calls
 *     _PyMethodJit_MaterializeInlined() to push the real callee
 *     _PyInterpreterFrame on top of the caller and resume/miss/raise with
 *     exact Python semantics and tracebacks. */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_finalizer_queue.h"
#include "pycore_frame.h"
#include "pycore_function.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit_log.h"
#include "pycore_lazyimportobject.h"
#include "pycore_object.h"
#include "pycore_pystate.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_jit_ir.h"
#include "pycore_jit_pass.h"
#include "pycore_method_jit.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "trace_template.h"
#include "method_expand_internal.h"

#define MJ_INLINE_MAX_WORDS       96
#define MJ_INLINE_MAX_SLOTS       48
#define MJ_INLINE_MAX_ARGS        8
#define MJ_INLINE_MAX_DEPTH       2
#define MJ_INLINE_MAX_WRITES      4
#define MJ_INLINE_CALLER_BUDGET   200
#define MJ_INLINE_MAX_CALLER_BLKS 512
#define MJ_INLINE_MAX_TPL_BLOCKS  MJ_MAX_TPL_BLOCKS
#define MJ_INLINE_REF_RECIPE      _PyJIT_REF_RECIPE_BASE
#define MJ_INLINE_REF_VFRAME      _PyJIT_REF_VFRAME_BASE
static_assert(MJ_INLINE_REF_RECIPE >= _PyJIT_MAX_INS,
              "MJ_INLINE_REF_RECIPE must not overlap IR instruction refs");
static_assert(MJ_INLINE_REF_RECIPE + MAX_RECIPES <= MJ_INLINE_REF_VFRAME,
              "MJ_INLINE_REF_RECIPE range must not overlap MJ_INLINE_REF_VFRAME");
static_assert(MJ_INLINE_REF_VFRAME < _PyTRACE_RULE_RETRY,
              "MJ_INLINE_REF_VFRAME must not overlap pass sentinels");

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
    return _PyFbPoly_KindOfArm(h) == _PyFB_POLY_SHAPE;
}

static int
speculative_float_handler(const _PyCodeExec *exec, uint32_t cw, int h)
{
    if (h == ROP_HANDLER_Binary_Generic) {
        uint32_t op = IR_D(exec->words[cw]);
        if (op == ROP_NUMERIC_NB_ADD) {
            return 0;
        }
        const _PyJitNumericBinop *bi = _PyJit_NumericBinopInfo((int)op);
        return bi != NULL ? (int)bi->float_handler : 0;
    }
    if (h == ROP_HANDLER_Add_Generic) {
        return ROP_HANDLER_Add_Float;
    }
    return 0;
}

static inline int
inl_frame_field_derivable(uint16_t field)
{
    uint8_t d = _PyJit_Fields[field].derive;
    return d == _PyJIT_DERIVE_FUNCTION ||
           d == _PyJIT_DERIVE_CODE ||
           d == _PyJIT_DERIVE_VIA;
}

/* Snapshot a compile-time constant field from a callee feedback entry. */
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
                case _PyJIT_FIELD_AttrEntry_type_version:
                    *out_val = (int64_t)afb->type_version;
                    return 1;
                case _PyJIT_FIELD_AttrEntry_keys_version:
                    *out_val = (int64_t)afb->dict_version;
                    return 1;
                case _PyJIT_FIELD_AttrEntry_shape:
                    *out_val = (int64_t)afb->shape;
                    return 1;
                case _PyJIT_FIELD_AttrEntry_shape_to:
                    *out_val = (int64_t)afb->shape_to;
                    return 1;
                case _PyJIT_FIELD_AttrEntry_offset:
                    *out_val = (int64_t)afb->offset;
                    return 1;
                case _PyJIT_FIELD_AttrEntry_index:
                    *out_val = (int64_t)afb->index;
                    return 1;
                case _PyJIT_FIELD_AttrEntry_kind:
                    *out_val = (int64_t)afb->read_kind;
                    return 1;
                case _PyJIT_FIELD_AttrEntry_class_value:
                    *out_val = (int64_t)_PyValue_Word(_PyValueGuarded_Load(afb->class_value));
                    return 1;
                default:
                    return 0;
            }
        }
        case FB_GLOBAL: {
            const _PyFbGlobal *gfb = (const _PyFbGlobal *)fb;
            switch (field) {
                case _PyJIT_FIELD_GlobalEntry_globals_version:
                    *out_val = (int64_t)gfb->globals_version;
                    return 1;
                case _PyJIT_FIELD_GlobalEntry_builtins_version:
                    *out_val = (int64_t)gfb->builtins_version;
                    return 1;
                case _PyJIT_FIELD_GlobalEntry_index:
                    *out_val = (int64_t)gfb->index;
                    return 1;
                default:
                    return 0;
            }
        }
        case FB_COMPARE: {
            const _PyFbCompare *cfb = (const _PyFbCompare *)fb;
            if (field == _PyJIT_FIELD_CompareEntry_kind) {
                *out_val = (int64_t)cfb->kind;
                return 1;
            }
            return 0;
        }
        case FB_CONTAINS: {
            const _PyFbContains *cfb = (const _PyFbContains *)fb;
            if (field == _PyJIT_FIELD_ContainsEntry_kind) {
                *out_val = (int64_t)cfb->kind;
                return 1;
            }
            if (field == _PyJIT_FIELD_ContainsEntry_type_version) {
                *out_val = (int64_t)cfb->type_version;
                return 1;
            }
            return 0;
        }
        case FB_UNARY: {
            const _PyFbUnary *ufb = (const _PyFbUnary *)fb;
            if (field == _PyJIT_FIELD_TruthEntry_type_version) {
                *out_val = (int64_t)ufb->type_version;
                return 1;
            }
            return 0;
        }
        case FB_CALL: {
            const _PyFbCall *cfb = (const _PyFbCall *)fb;
            if (field == _PyJIT_FIELD_CallEntry_bound_def) {
                if (cfb->bound.def == NULL) return 0;
                *out_val = (int64_t)(uintptr_t)cfb->bound.def;
                return 1;
            }
            if (field == _PyJIT_FIELD_CallEntry_binding) {
                if (cfb->bound.binding == NULL) return 0;
                *out_val = (int64_t)(uintptr_t)cfb->bound.binding;
                return 1;
            }
            return 0;
        }
        default:
            return 0;
    }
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

static int32_t
tpl_trivial_exit_word(const _PyTraceTpl *t, const uint64_t *opd,
                      const int64_t *consts, uint32_t cw, uint32_t wlen,
                      int bi, int depth, int allow_retire_ops)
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
                if (!allow_retire_ops) {
                    return -1;
                }
                continue;
            case _PyTRACE_TPL_POINT:
                continue;
            case _PyTRACE_TPL_OP:
                if (op->op == _PyJIT_OP_own_Close) {
                    if (!allow_retire_ops) return -1;
                    continue;
                }
                if (op->op == _PyJIT_OP_arith_Eq && op->nargs == 2 &&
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
                                                 ge->block, depth + 1, allow_retire_ops);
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
                                                     te->block, depth + 1, allow_retire_ops);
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

static int
inl_is_call_query_op(uint16_t op)
{
    return op == _PyJIT_OP_frame_HasSelf ||
           op == _PyJIT_OP_frame_CallOperands ||
           op == _PyJIT_OP_frame_SelfOperand ||
           op == _PyJIT_OP_frame_CallArg;
}

/* Check whether an error/cold template block cleanly exits via cf.Raise with
 * only allowed cleanup ops (close / home clear / retire) and no unsupported
 * references.  Returns 1 and fills *out_entry if so. */
static int
tpl_block_is_clean_raise(const _PyTraceTpl *t, const int64_t *consts,
                         const uint64_t *opd, int bi, int depth,
                         uint32_t *out_entry)
{
    if (depth > 4 || bi == _PyTRACE_TPL_NO_BLOCK || bi < 0 || bi >= t->nblocks) {
        return 0;
    }
    const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
    for (int i = 0; i < b->nops; i++) {
        const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
        switch (op->code) {
            case _PyTRACE_TPL_POINT:
            case _PyTRACE_TPL_CLOSE:
            case _PyTRACE_TPL_HOME_CLEAR:
            case _PyTRACE_TPL_RETIRE:
                break;
            case _PyTRACE_TPL_OP:
                if (op->op == _PyJIT_OP_own_Close) {
                    break;
                }
                return 0;
            case _PyTRACE_TPL_GOTO: {
                const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                if (ge->nargs != 0 || ge->block == bi) {
                    return 0;
                }
                return tpl_block_is_clean_raise(t, consts, opd, ge->block,
                                                depth + 1, out_entry);
            }
            case _PyTRACE_TPL_EXIT:
                if (op->aux == _PyTRACE_TPL_EXIT_RAISE) {
                    const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                    *out_entry = (uint32_t)(a0->kind == _PyTRACE_TPLARG_CONST
                        ? consts[a0->index] : (int64_t)opd[a0->index]);
                    return 1;
                }
                return 0;
            default:
                return 0;
        }
    }
    return 0;
}

/* Check whether template t for callee word cw can be expanded in pure borrowed
 * mode (owned_mode == 0) or owned virtual-frame mode (owned_mode == 1). */
static int
can_inline_word(const _PyCodeExec *exec, uint32_t cw, int handler, int owned_mode)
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
    const _PyFbHeader *fb = NULL;
    const _PyIRWord *wp = &exec->words[cw];
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS] = {0};
    tpl_init_consts(consts);
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyTRACE_TPLOPD_CALL_HOME) {
            if (!owned_mode) {
                return 0;
            }
            int idx = _PyIR_CallHasSelf(wp[0]) + (int)o->offset - 1;
            if (idx < 0 || idx >= _PyIR_CallSlotOperands(wp[0])) {
                return 0;
            }
            opd[i] = (uint64_t)_PyIR_CallOperand(wp, idx);
            continue;
        }
        if ((uint32_t)(o->offset + o->bits) > wlen * 64u) {
            return 0;
        }
        uint64_t v = field_bits(wp, o->offset, o->bits);
        opd[i] = v;
        if (o->kind == _PyTRACE_TPLOPD_FB) {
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
    _PyMethodJit_ComputePureMiss(t, consts, tb_pure_miss, !owned_mode);

    uint8_t reach[MJ_INLINE_MAX_TPL_BLOCKS] = {0};
    int16_t q[MJ_INLINE_MAX_TPL_BLOCKS];
    int qh = 0, qt = 0;
    reach[0] = 1;
    q[qt++] = 0;
    int saw_mutation = 0;
    int has_self_val = -1;
    while (qh < qt) {
        int bi = q[qh++];
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            int is_call_q = (op->code == _PyTRACE_TPL_OP && inl_is_call_query_op(op->op));
            for (int j = 0; j < op->nargs; j++) {
                const _PyTraceTplArg *a = TPL_ARG(t, op, j);
                if (a->kind == _PyTRACE_TPLARG_HOME ||
                    a->kind == _PyTRACE_TPLARG_NEXT) {
                    return 0;
                }
                if (a->kind == _PyTRACE_TPLARG_SITE && !is_call_q) {
                    return 0;
                }
                if (a->kind == _PyTRACE_TPLARG_NAME) {
                    if (!owned_mode || exec->code->co_names == NULL ||
                        !PyTuple_Check(exec->code->co_names) ||
                        opd[a->index] >= (uint64_t)PyTuple_GET_SIZE(exec->code->co_names)) {
                        return 0;
                    }
                }
            }
            switch (op->code) {
                case _PyTRACE_TPL_UNSUPPORTED:
                case _PyTRACE_TPL_DISCARD:
                    return 0;
                case _PyTRACE_TPL_TAKE_RANGE:
                    if (!owned_mode || op->aux != _PyJIT_FIELD_Tuple_items ||
                        opd[op->flags] > 16) {
                        return 0;
                    }
                    saw_mutation = 1;
                    break;
                case _PyTRACE_TPL_PUBLISH_ITEMS:
                case _PyTRACE_TPL_TAKE_HOMES:
                case _PyTRACE_TPL_CLOSE_ITEMS:
                case _PyTRACE_TPL_TAKE_SPAN:
                    if (!owned_mode) {
                        return 0;
                    }
                    if (op->code == _PyTRACE_TPL_TAKE_SPAN && opd[op->aux] > 16) {
                        return 0;
                    }
                    saw_mutation = 1;
                    break;
                case _PyTRACE_TPL_ARGS_SPEND:
                    if (!owned_mode) {
                        return 0;
                    }
                    if (_PyIR_CallSlotOperands(wp[0]) > 8) {
                        return 0;
                    }
                    saw_mutation = 1;
                    break;
                case _PyTRACE_TPL_TAKE:
                case _PyTRACE_TPL_EVICT:
                case _PyTRACE_TPL_HOME_WRITE:
                case _PyTRACE_TPL_HOME_TAKE:
                case _PyTRACE_TPL_HOME_CLEAR:
                case _PyTRACE_TPL_RETIRE:
                case _PyTRACE_TPL_MOVE_HOMES:
                case _PyTRACE_TPL_COPY_HOMES:
                    if (owned_mode) {
                        saw_mutation = 1;
                    }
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
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    if (_PyJitOp_IsRc(op->op) ||
                        op->op == _PyJIT_OP_val_InlineIntKey) {
                        break;
                    }
                    if (is_call_q) {
                        if (!owned_mode) {
                            return 0;
                        }
                        if (op->op == _PyJIT_OP_frame_HasSelf &&
                            op->dst != _PyTRACE_TPL_NO_VALUE) {
                            has_self_val = (int)op->dst;
                        }
                        if (op->op == _PyJIT_OP_frame_SelfOperand &&
                            !_PyIR_CallHasSelf(wp[0])) {
                            return 0;
                        }
                        if (op->op == _PyJIT_OP_frame_CallArg) {
                            int64_t cidx;
                            if (op->nargs < 3 ||
                                !tpl_arg_static_int(opd, consts, TPL_ARG(t, op, 2), &cidx) ||
                                cidx < 0 || cidx >= _PyIR_CallSlotOperands(wp[0])) {
                                return 0;
                            }
                        }
                        break;
                    }
                    if (op->op == _PyJIT_OP_frame_Allocate) {
                        return 0;
                    }
                    if (_PyJitOp_IsHeapStore(op->op)) {
                        if (!owned_mode) {
                            return 0;
                        }
                        if (_PyJitOp_IsFieldOp(op->op) &&
                            TPL_ARG(t, op, 0)->kind == _PyTRACE_TPLARG_FRAME) {
                            return 0;
                        }
                        saw_mutation = 1;
                        break;
                    }
                    if (_PyJitOp_IsHeapLoad(op->op)) {
                        const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                        if (_PyJitOp_IsFieldOp(op->op) &&
                            a0->kind == _PyTRACE_TPLARG_FRAME &&
                            !inl_frame_field_derivable(op->aux)) {
                            return 0;
                        }
                        break;
                    }
                    /* Reject any op taking TPLARG_FRAME or TPLARG_FB directly */
                    for (int j = 0; j < op->nargs; j++) {
                        uint8_t ak = TPL_ARG(t, op, j)->kind;
                        if (ak == _PyTRACE_TPLARG_FRAME || ak == _PyTRACE_TPLARG_FB) {
                            return 0;
                        }
                    }
                    if (info->held != 0 || info->ncases > 1) {
                        return 0;
                    }
                    if (info->lowering == _PyJIT_LOWER_MACHINE) {
                        break;
                    }
                    if (owned_mode && info->lowering == _PyJIT_LOWER_CALL &&
                        info->reentry == _PyJIT_REENTRY_NONE &&
                        info->out == _PyTRACE_OUT_NONE) {
                        if (info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_releases |
                                             _PyJIT_EFFECT_allocates)) {
                            saw_mutation = 1;
                        }
                        break;
                    }
                    return 0;
                }
                case _PyTRACE_TPL_CASES: {
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    _PyFbPolyKind pkind = _PyJitOp_PolyKind(op->op);
                    if (pkind != _PyFB_POLY_NONE) {
                        _PyFbPolySnap ps;
                        if (op->flags != 2 ||
                            !_PyFbPoly_SnapshotFromWords(
                                exec->words, fb, pkind,
                                _PyFB_POLY_SNAP_CHECK_PAYLOAD, &ps)) {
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
                    for (int j = 0; j < op->nargs; j++) {
                        uint8_t ak = TPL_ARG(t, op, j)->kind;
                        if (ak == _PyTRACE_TPLARG_FRAME || ak == _PyTRACE_TPLARG_FB) {
                            return 0;
                        }
                    }
                    if (info->held != 0 || info->ncases < 1 || info->ncases > MJ_MAX_CASES) {
                        return 0;
                    }
                    if (info->lowering == _PyJIT_LOWER_MACHINE) {
                        if (info->ncases < 2 || (owned_mode && saw_mutation)) {
                            return 0;
                        }
                        const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                        if (e0->block != _PyTRACE_TPL_NO_BLOCK && !reach[e0->block]) {
                            reach[e0->block] = 1;
                            q[qt++] = (int16_t)e0->block;
                        }
                        break;
                    }
                    if (owned_mode && info->lowering == _PyJIT_LOWER_CALL &&
                        info->reentry == _PyJIT_REENTRY_NONE &&
                        info->out != _PyTRACE_OUT_SLOT &&
                        info->outcomes != NULL && op->flags <= info->ncases) {
                        /* Case 0 stays inlined; non-0 edges must be either pre-mutation
                         * materialize-resume (miss/slow) or clean cf.Raise! */
                        for (int ci = 1; ci < op->flags; ci++) {
                            const _PyTraceTplEdge *ec = TPL_EDGE(t, op->aux + ci);
                            uint32_t dummy_entry = 0;
                            if (ec->block != _PyTRACE_TPL_NO_BLOCK &&
                                tpl_block_is_clean_raise(t, consts, opd, ec->block, 0, &dummy_entry)) {
                                continue;
                            }
                            if (saw_mutation) {
                                return 0;
                            }
                        }
                        const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                        if (e0->block != _PyTRACE_TPL_NO_BLOCK && !reach[e0->block]) {
                            reach[e0->block] = 1;
                            q[qt++] = (int16_t)e0->block;
                        }
                        if (info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_releases |
                                             _PyJIT_EFFECT_allocates)) {
                            saw_mutation = 1;
                        }
                        break;
                    }
                    return 0;
                }
                case _PyTRACE_TPL_CHECK:
                case _PyTRACE_TPL_MISS:
                    if (owned_mode && saw_mutation) {
                        return 0;
                    }
                    break;
                case _PyTRACE_TPL_BRANCH:
                case _PyTRACE_TPL_GOTO: {
                    int nedges = op->code == _PyTRACE_TPL_BRANCH ? 2 : 1;
                    int only_ei = -1;
                    if (op->code == _PyTRACE_TPL_BRANCH && has_self_val >= 0 &&
                        op->nargs >= 1 &&
                        TPL_ARG(t, op, 0)->kind == _PyTRACE_TPLARG_VALUE &&
                        (int)TPL_ARG(t, op, 0)->index == has_self_val) {
                        only_ei = _PyIR_CallHasSelf(wp[0]) ? 0 : 1;
                    }
                    for (int ei = 0; ei < nedges; ei++) {
                        if (only_ei >= 0 && ei != only_ei) {
                            continue;
                        }
                        const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        if (e->freq == 2 || e->block == _PyTRACE_TPL_NO_BLOCK ||
                            tb_pure_miss[e->block]) {
                            if (owned_mode && saw_mutation && e->block != _PyTRACE_TPL_NO_BLOCK) {
                                uint32_t dummy_entry = 0;
                                if (!tpl_block_is_clean_raise(t, consts, opd, e->block, 0, &dummy_entry)) {
                                    return 0;
                                }
                            }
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
    uint32_t type_version;      /* Call.Init class tp_version_tag */
    uint8_t call_kind;          /* 0=Exact, 1=BoundExact, 2=Init, 3=PyGeneral(defaults) */
    uint8_t use_owned;          /* 0=Mode 0 pure/2PC, 1=Mode 1 owned+materialize */
    uint8_t self_present;
    uint8_t first_arg;
    uint8_t argc;               /* total positional params of callee */
    uint8_t filled_args;        /* args supplied by caller (incl. bound self / init self) */
    uint8_t ndefaults;          /* argc - filled_args */
    uint8_t snap_def_len;       /* expected len(func->__defaults__) */
    uint16_t nslots;
    uint32_t start_w;
    uint8_t has_branches;
    uint8_t nreturns;
    uint8_t max_depth_used;

    uint8_t is_head[MJ_INLINE_MAX_WORDS];
    uint8_t wlen[MJ_INLINE_MAX_WORDS];
    uint8_t leader[MJ_INLINE_MAX_WORDS];
    uint8_t reach[MJ_INLINE_MAX_WORDS];
    uint8_t mat_only[MJ_INLINE_MAX_WORDS];
    uint16_t eff_handler[MJ_INLINE_MAX_WORDS];
    uint8_t is_nested_call[MJ_INLINE_MAX_WORDS];
    uint8_t is_commit_tail[MJ_INLINE_MAX_WORDS];
    uint8_t vslot_touched[MJ_INLINE_MAX_SLOTS];

    /* Straight-line commit tail (Mode 0, depth == 0 only) */
    int32_t commit_start_w;
    uint8_t nwrites;
    MJInlineWrite writes[MJ_INLINE_MAX_WRITES];
    int32_t trailing_get_w;
    uint8_t trailing_is_poly;
    uint16_t trailing_dst;
    uint16_t trailing_obj;
    uint32_t trailing_tv;
    uint32_t trailing_shape;
    uint32_t trailing_offset;
    _PyFbPolySnap trailing_poly;
    uint16_t commit_ret_slot;
} MJInlinePlan;

enum {
    MJ_INL_EXACT = 0,
    MJ_INL_BOUND = 1,
    MJ_INL_INIT  = 2,
    MJ_INL_PLAN  = 3,
};

/* Validate live callee function/code/exec and extract call binding shape. */
static int
extract_call_target(const _PyIRWord *caller_words, uint32_t call_w,
                    int call_handler, uint32_t fver, uint32_t type_ver,
                    const _PyFbCallee *ce, const _PyBindPlan *bp,
                    int depth, const _PyCodeExec *const *ancestors,
                    MJInlinePlan *plan)
{
    if (!_PyFunction_IsVersionValid(fver)) {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
    PyFunctionObject *live_func = vslot->func;
    PyCodeObject *code = NULL;
    const _PyCodeExec *exec = NULL;
    if (live_func != NULL && live_func->func_version == fver) {
        code = (PyCodeObject *)live_func->func_code;
        if (code == NULL || !PyCode_Check(code)) {
            return 0;
        }
        exec = code->_co_exec;
    }
    else if (ce != NULL && ce->exec != NULL &&
             _PyMethodJit_IsLiveExec(interp, ce->exec)) {
        live_func = NULL;
        exec = ce->exec;
        code = exec->code;
        if (code == NULL || !PyCode_Check(code)) {
            return 0;
        }
    }
    else {
        return 0;
    }
    if (exec == NULL || exec->code != code) {
        return 0;
    }
    if (ce != NULL && (ce->exec != exec || ce->closure)) {
        return 0;
    }
    for (int i = 0; i <= depth; i++) {
        if (ancestors[i] == exec) {
            return 0;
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
    _PyIRWord head = caller_words[call_w];
    uint32_t total_opds = IR_C(head);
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

    memset(plan, 0, sizeof(*plan));
    plan->exec = exec;
    plan->code = code;
    plan->func_version = fver;
    plan->type_version = type_ver;
    plan->argc = (uint8_t)argc;
    plan->nslots = (uint16_t)nslots;
    plan->start_w = (uint32_t)start_w;
    plan->max_depth_used = (uint8_t)(depth + 1);
    plan->commit_start_w = -1;
    plan->trailing_get_w = -1;

    if (call_handler == ROP_HANDLER_Call_Exact) {
        if (ce == NULL || ce->operands != (uint16_t)argc ||
            ce->first > 1 || (uint32_t)ce->first + ce->operands != total_opds) {
            return 0;
        }
        plan->call_kind = MJ_INL_EXACT;
        plan->self_present = ce->self_present;
        plan->first_arg = ce->first;
        plan->filled_args = (uint8_t)argc;
    }
    else if (call_handler == ROP_HANDLER_Call_BoundExact) {
        if (ce == NULL || argc < 1 || ce->operands != (uint16_t)(argc - 1) ||
            ce->first > 1 || (uint32_t)ce->first + ce->operands != total_opds) {
            return 0;
        }
        plan->call_kind = MJ_INL_BOUND;
        plan->self_present = 0;
        plan->first_arg = ce->first;
        plan->filled_args = (uint8_t)argc;
    }
    else if (call_handler == ROP_HANDLER_Call_Init) {
        if (depth != 0 || ce == NULL || type_ver == 0 || argc < 1 ||
            (head & IR_F_LOCAL_B) != 0 ||
            ce->operands != (uint16_t)(argc - 1) ||
            ce->first > 1 || (uint32_t)ce->first + ce->operands != total_opds) {
            return 0;
        }
        plan->call_kind = MJ_INL_INIT;
        plan->self_present = 0;
        plan->first_arg = ce->first;
        plan->filled_args = (uint8_t)argc;
        plan->use_owned = 1;
    }
    else if (call_handler == ROP_HANDLER_Call_PyGeneral) {
        if (depth != 0 || bp == NULL ||
            !(bp->flags & _Py_CALL_BIND_VALID) ||
            (bp->flags & (_Py_CALL_BIND_VARARGS | _Py_CALL_BIND_NEW_KWARGS |
                          _Py_CALL_BIND_VIRTUAL_KWARGS | _Py_CALL_BIND_GENERATOR |
                          _Py_CALL_BIND_LEAD | _Py_CALL_BIND_GENERAL)) != 0 ||
            bp->keywords != 0 || bp->kwonly_mask != 0 ||
            bp->filled > (uint8_t)argc || bp->need == 0 ||
            (uint8_t)(argc - bp->filled) != bp->need) {
            return 0;
        }
        int skip = (bp->flags & _Py_CALL_BIND_SKIP) ? 1 : 0;
        int has_self = _PyIR_CallHasSelf(head);
        if (skip && !has_self) {
            return 0;
        }
        if ((uint32_t)skip + (uint32_t)bp->filled != total_opds) {
            return 0;
        }
        if (live_func == NULL || live_func->func_defaults == NULL ||
            !PyTuple_CheckExact(live_func->func_defaults)) {
            return 0;
        }
        Py_ssize_t dlen = PyTuple_GET_SIZE(live_func->func_defaults);
        if (dlen < (Py_ssize_t)bp->need || dlen > 64) {
            return 0;
        }
        plan->call_kind = MJ_INL_PLAN;
        plan->self_present = (uint8_t)(has_self && !skip);
        plan->first_arg = (uint8_t)skip;
        plan->filled_args = bp->filled;
        plan->ndefaults = bp->need;
        plan->snap_def_len = (uint8_t)dlen;
    }
    else {
        return 0;
    }
    return 1;
}

/* Scan a straight-line AttrWrite.Shape commit tail starting at cw (Mode 0). */
static int
analyze_commit_tail(const _PyCodeExec *exec, uint32_t cw, MJInlinePlan *plan)
{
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
            if (afb_idx == IR_FB_SHARED) return 0;
            const _PyFbHeader *afh = _PyIR_FbEntry(exec->words, afb_idx);
            if (afh == NULL || afh->kind != FB_ATTR) return 0;
            const _PyFbAttr *afb = (const _PyFbAttr *)afh;
            if (afb->type_version == 0) return 0;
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
            if (afb_idx == IR_FB_SHARED) return 0;
            const _PyFbHeader *afh = _PyIR_FbEntry(exec->words, afb_idx);
            if (afh == NULL || afh->kind != FB_ATTR) return 0;
            if (is_getattr_polyshape_handler(th)) {
                if (!_PyFbPoly_SnapshotFromWords(
                        exec->words, afh, _PyFB_POLY_SHAPE,
                        _PyFB_POLY_SNAP_CHECK_PAYLOAD, &plan->trailing_poly)) {
                    return 0;
                }
                plan->trailing_is_poly = 1;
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
    return reached_ret && plan->nwrites > 0;
}

static int analyze_callee(const _PyIRWord *caller_words, uint32_t call_w,
                          int call_handler, int depth,
                          const _PyCodeExec *const *ancestors,
                          MJInlinePlan *plan);

/* Analyze callee CFG in Mode 0 (pure / 2PC) or Mode 1 (owned + materialize). */
static int
analyze_callee_cfg(MJInlinePlan *plan, int depth,
                   const _PyCodeExec *const *ancestors, int owned_mode)
{
    const _PyCodeExec *exec = plan->exec;
    uint32_t start_w = plan->start_w;

    plan->use_owned = (uint8_t)owned_mode;
    plan->has_branches = 0;
    plan->nreturns = 0;
    plan->commit_start_w = -1;
    plan->nwrites = 0;
    plan->trailing_get_w = -1;
    plan->trailing_is_poly = 0;
    memset(plan->is_head, 0, exec->nwords);
    memset(plan->wlen, 0, exec->nwords);
    memset(plan->leader, 0, exec->nwords);
    memset(plan->reach, 0, exec->nwords);
    memset(plan->mat_only, 0, exec->nwords);
    memset(plan->eff_handler, 0, exec->nwords * sizeof(uint16_t));
    memset(plan->is_nested_call, 0, exec->nwords);
    memset(plan->is_commit_tail, 0, exec->nwords);
    memset(plan->vslot_touched, 0, plan->nslots);
    for (int s = 0; s < (int)plan->argc; s++) {
        plan->vslot_touched[s] = 1;
    }

    for (uint32_t cw = start_w; cw < exec->nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(exec->words[cw]);
        if (len == 0 || cw + len > exec->nwords) {
            return 0;
        }
        plan->is_head[cw] = 1;
        plan->wlen[cw] = (uint8_t)len;
        cw += len;
    }

    plan->leader[start_w] = 1;
    plan->reach[start_w] = 1;
    uint32_t q[MJ_INLINE_MAX_WORDS];
    int qh = 0, qt = 0;
    q[qt++] = start_w;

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
        if (h == ROP_HANDLER_Jump_Warm || h == ROP_HANDLER_Jump_Poll) {
            if (!owned_mode || cw == start_w) {
                return 0;
            }
            plan->mat_only[cw] = 1;
            plan->leader[cw] = 1;
            continue;
        }
        if (h == ROP_HANDLER_Jump_Direct) {
            int tgt = _PyMethodJit_StaticTarget(exec->words, cw);
            if (tgt <= (int)cw || (uint32_t)tgt >= exec->nwords || !plan->is_head[tgt]) {
                if (!owned_mode || cw == start_w) {
                    return 0;
                }
                plan->mat_only[cw] = 1;
                plan->leader[cw] = 1;
                continue;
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

        /* Mode 0 straight-line AttrWrite.Shape commit tail */
        if (!owned_mode && is_attrwrite_shape_handler(h)) {
            if (depth != 0 || plan->commit_start_w >= 0 ||
                !analyze_commit_tail(exec, cw, plan)) {
                return 0;
            }
            continue;
        }

        /* Nested pure Call.Exact / Call.BoundExact (supported in both Mode 0 & Mode 1!) */
        if (h == ROP_HANDLER_Call_Exact || h == ROP_HANDLER_Call_BoundExact) {
            /* Do not inline a callee whose body calls back into itself or an
             * ancestor (direct/mutual recursion): marking a recursive call
             * mat_only turns zero-handoff JIT-to-JIT calls into per-step
             * frame materializations and interpreter handoffs. */
            uint32_t cfb_idx = IR_D(exec->words[cw]);
            if (cfb_idx != IR_FB_SHARED) {
                const _PyFbHeader *cfh = _PyIR_FbEntry(exec->words, cfb_idx);
                if (cfh != NULL && cfh->kind == FB_CALL) {
                    const _PyFbCall *cfb = (const _PyFbCall *)cfh;
                    for (int ai = 0; ai <= depth + 1; ai++) {
                        if (cfb->callee.exec == next_ancestors[ai]) {
                            return 0;
                        }
                    }
                }
            }
            MJInlinePlan nested;
            if (analyze_callee(exec->words, cw, h, depth + 1, next_ancestors, &nested) &&
                !nested.use_owned && nested.nwrites == 0) {
                plan->is_nested_call[cw] = 1;
                plan->eff_handler[cw] = (uint16_t)h;
                if (nested.has_branches) plan->has_branches = 1;
                if (nested.max_depth_used > plan->max_depth_used) {
                    plan->max_depth_used = nested.max_depth_used;
                }
                uint32_t next_w = cw + len;
                if (next_w >= exec->nwords || !plan->is_head[next_w]) return 0;
                if (!plan->reach[next_w]) {
                    plan->reach[next_w] = 1;
                    q[qt++] = next_w;
                }
                continue;
            }
            if (!owned_mode || cw == start_w) {
                return 0;
            }
            plan->mat_only[cw] = 1;
            plan->leader[cw] = 1;
            continue;
        }

        int eff = h;
        int spec = speculative_float_handler(exec, cw, h);
        if (spec != 0) {
            eff = spec;
        }
        if (!can_inline_word(exec, cw, eff, owned_mode)) {
            if (!owned_mode || cw == start_w) {
                return 0;
            }
            /* Mode 1 cold/un-inlinable word: bail to materialize_resume(cw)! */
            plan->mat_only[cw] = 1;
            plan->leader[cw] = 1;
            continue;
        }
        plan->eff_handler[cw] = (uint16_t)eff;

        int tgt = _PyMethodJit_StaticTarget(exec->words, cw);
        if (tgt >= 0) {
            if (tgt <= (int)cw || (uint32_t)tgt >= exec->nwords || !plan->is_head[tgt]) {
                if (!owned_mode || cw == start_w) return 0;
                plan->mat_only[cw] = 1;
                plan->leader[cw] = 1;
                continue;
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
            if (!plan->is_head[next_w]) return 0;
            if (tgt >= 0) plan->leader[next_w] = 1;
            if (!plan->reach[next_w]) {
                plan->reach[next_w] = 1;
                q[qt++] = next_w;
            }
        }
    }

    if (plan->nreturns == 0) {
        return 0;
    }
    if (!owned_mode && plan->commit_start_w >= 0 && plan->nreturns != 1) {
        return 0;
    }
    return 1;
}

static int
analyze_callee_from_parts(const _PyIRWord *caller_words, uint32_t call_w,
                          int call_handler, uint32_t fver, uint32_t type_ver,
                          const _PyFbCallee *ce, const _PyBindPlan *bp,
                          int depth, const _PyCodeExec *const *ancestors,
                          MJInlinePlan *plan)
{
    if (depth >= MJ_INLINE_MAX_DEPTH) {
        return 0;
    }
    if (!extract_call_target(caller_words, call_w, call_handler, fver, type_ver,
                             ce, bp, depth, ancestors, plan)) {
        return 0;
    }
    /* Try Mode 0 (pure / 2PC) first when eligible (zero RC overhead). */
    if (!plan->use_owned &&
        analyze_callee_cfg(plan, depth, ancestors, 0)) {
        return 1;
    }
    /* Fall back to Mode 1 (owned virtual frame + lazy materialization) at depth 0. */
    if (depth == 0 && call_w <= 0xFFFFFu &&
        analyze_callee_cfg(plan, 0, ancestors, 1)) {
        return 1;
    }
    return 0;
}

static int
analyze_callee(const _PyIRWord *caller_words, uint32_t call_w, int call_handler,
               int depth, const _PyCodeExec *const *ancestors, MJInlinePlan *plan)
{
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
    const _PyFbCallee *ce = (call_handler == ROP_HANDLER_Call_PyGeneral)
        ? NULL : &cfb->callee;
    const _PyBindPlan *bp = (call_handler == ROP_HANDLER_Call_PyGeneral)
        ? &cfb->plan : NULL;
    uint32_t tv = (call_handler == ROP_HANDLER_Call_Init) ? cfb->type_version : 0;
    return analyze_callee_from_parts(caller_words, call_w, call_handler,
                                     cfb->func_version, tv, ce, bp,
                                     depth, ancestors, plan);
}

/* ---- Virtual-frame expansion context ----------------------------------- */

typedef struct {
    MJMethod *m;
    MJInlinePlan *plan;
    int depth;
    uint32_t root_call_w;
    uint32_t root_ret_w;
    uint16_t root_dst_slot;
    uint8_t mat_base_flags;         /* MJ_MAT_F_IS_INIT / FN_OWNED / BOUND_OWNED */

    int32_t fallback_bid;
    int32_t merge_bid;
    int16_t ret_tpl_slot;
    _PyJitRef single_ret_val;
    uint8_t single_ret_set;

    int32_t word_bid[MJ_INLINE_MAX_WORDS];
    int32_t mat_resume_bid[MJ_INLINE_MAX_WORDS];
    int32_t mat_miss_bid[MJ_INLINE_MAX_WORDS];

    _PyJitRef vslot[MJ_INLINE_MAX_SLOTS];
    int16_t vslot_tpl[MJ_INLINE_MAX_SLOTS];
    uint16_t vframe_tpl_base;

    _PyJitRef callee_func;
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

static void
inl_invalidate_ssa_cache(MJInlineCtx *ic)
{
    ic->callee_func = _PyJIT_NO_REF;
    for (int s = 0; s < (int)ic->plan->nslots; s++) {
        ic->vslot[s] = _PyJIT_NO_REF;
    }
}

static _PyJitRef
inl_get_callee_func(MJInlineCtx *ic, MJBlockEmit *be)
{
    if (ic->callee_func != _PyJIT_NO_REF) {
        return ic->callee_func;
    }
    assert(ic->func_tpl_slot >= 0);
    _PyJitRef raw = _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->func_tpl_slot, _PyJIT_REP_WORD);
    ic->callee_func = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                               _PyJIT_REP_PTR, raw);
    return ic->callee_func;
}

static _PyJitRef
inl_read_vslot(MJInlineCtx *ic, MJBlockEmit *be, int slot)
{
    const _PyCodeExec *exec = ic->plan->exec;
    if (exec->const_image != NULL &&
        slot >= (int)exec->const_first &&
        slot < (int)(exec->const_first + exec->nconst)) {
        PyValueBorrow cv = exec->const_image[slot - exec->const_first];
        if (PyValue_IsNull(cv) || PyValue_IsInline(cv) ||
            (PyValue_IsObject(cv) && !_PyValue_PointerOwnsCount(cv))) {
            return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(cv));
        }
        _PyJitRef fn = inl_get_callee_func(ic, be);
        _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
            be, fn, _PyJIT_FIELD_Function_code, _PyJIT_REP_PTR, -1);
        _PyJitRef cexec = _PyMethodJit_BeLoadAtOff(
            be, code, (int64_t)offsetof(PyCodeObject, _co_exec), _PyJIT_REP_PTR);
        _PyJitRef cimg = _PyMethodJit_BeLoadAtOff(
            be, cexec, (int64_t)offsetof(_PyCodeExec, const_image), _PyJIT_REP_PTR);
        int64_t off = (int64_t)(slot - (int)exec->const_first) * (int64_t)sizeof(PyValueBorrow);
        return _PyMethodJit_BeLoadAtOff(be, cimg, off, _PyJIT_REP_WORD);
    }
    if (slot < 0 || slot >= (int)ic->plan->nslots) {
        ic->m->failed = 1;
        return _PyJIT_NO_REF;
    }
    if (ic->vslot[slot] != _PyJIT_NO_REF) {
        return ic->vslot[slot];
    }
    if (ic->vslot_tpl[slot] >= 0) {
        _PyJitRef r = _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->vslot_tpl[slot], _PyJIT_REP_WORD);
        ic->vslot[slot] = r;
        return r;
    }
    return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
}

static void
inl_write_vslot(MJInlineCtx *ic, MJBlockEmit *be, int slot, _PyJitRef val)
{
    if (slot < 0 || slot >= (int)ic->plan->nslots) {
        return;
    }
    ic->plan->vslot_touched[slot] = 1;
    ic->vslot[slot] = val;
    if (ic->vslot_tpl[slot] >= 0) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ic->vslot_tpl[slot], val);
    }
}

/* Create or reuse a cold MJ_TERM_MATERIALIZE block for callee word cw. */
static int32_t
inl_new_mat_block(MJInlineCtx *ic, uint32_t cw, uint32_t raise_entry, uint8_t extra_flags)
{
    MJMethod *m = ic->m;
    MJMatDesc *md = _PyJitZone_Alloc(&m->zone, sizeof(*md));
    if (md == NULL) {
        m->failed = 1;
        return -1;
    }
    md->callee_exec = ic->plan->exec;
    md->call_w = ic->root_call_w;
    md->ret_w = ic->root_ret_w;
    md->resume_cw = cw;
    md->raise_entry = raise_entry;
    md->return_slot = ic->root_dst_slot;
    md->nslots = ic->plan->nslots;
    md->tpl_base = ic->vframe_tpl_base;
    md->tpl_count = (uint16_t)(2u + ic->plan->nslots);
    md->flags = (uint8_t)(ic->mat_base_flags | extra_flags | MJ_MAT_F_DRAIN);

    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    m->blocks[bid].term = MJ_TERM_MATERIALIZE;
    m->blocks[bid].mat = md;
    return bid;
}

static int32_t
inl_get_mat_resume(MJInlineCtx *ic, uint32_t cw, int is_miss)
{
    int32_t *slot = is_miss ? &ic->mat_miss_bid[cw] : &ic->mat_resume_bid[cw];
    if (*slot >= 0) {
        return *slot;
    }
    uint8_t fl = 0;
    if (is_miss) {
        int h = IR_HANDLER(ic->plan->exec->words[cw]);
        if (_PyJit_GenericOf(h) != h) {
            fl = MJ_MAT_F_MISS;
        }
    }
    *slot = inl_new_mat_block(ic, cw, 0, fl);
    return *slot;
}

/* ---- Single-word template expander inside virtual frame ---------------- */

typedef struct {
    uint16_t field[MAX_RECIPE_FIELDS];
    _PyJitRef ref[MAX_RECIPE_FIELDS];
    int16_t tpl_slot[MAX_RECIPE_FIELDS];
    uint8_t rep[MAX_RECIPE_FIELDS];
    uint8_t flushed;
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
    uint8_t opd_local[_PyTRACE_TPL_MAX_OPERANDS];
    _PyJitRef cur_val[_PyTRACE_TPL_MAX_VALUES];
    int16_t val_tpl[_PyTRACE_TPL_MAX_VALUES];
    uint8_t val_rep[_PyTRACE_TPL_MAX_VALUES];
    int8_t val_recipe[_PyTRACE_TPL_MAX_VALUES];
    uint8_t tb_pure_miss[MJ_INLINE_MAX_TPL_BLOCKS];
    InlRecipe recipes[MAX_RECIPES];
    int nrecipes;
    int16_t items_old_slot[MAX_PENDING];
    int nitems_old;
} InlWordCtx;

static _PyJitRef
iwc_arg_ref(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplArg *a, uint8_t rep)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_VALUE:
            if (iwc->val_recipe[a->index] >= 0) {
                return (_PyJitRef)(MJ_INLINE_REF_RECIPE + (uint32_t)iwc->val_recipe[a->index]);
            }
            if (iwc->cur_val[a->index] == _PyJIT_NO_REF && iwc->val_tpl[a->index] >= 0) {
                uint8_t vr = iwc->val_rep[a->index];
                iwc->cur_val[a->index] = _PyMethodJit_BeLoadTpl(
                    be, (uint16_t)iwc->val_tpl[a->index],
                    vr == _PyJIT_REP_NONE ? _PyJIT_REP_WORD : vr);
            }
            return iwc->cur_val[a->index];
        case _PyTRACE_TPLARG_CONST:
            return _PyMethodJit_BeConst(be, rep == _PyJIT_REP_NONE ? _PyJIT_REP_I64 : rep,
                                        iwc->consts[a->index]);
        case _PyTRACE_TPLARG_IMM:
            return _PyMethodJit_BeConst(be, rep == _PyJIT_REP_NONE ? _PyJIT_REP_I64 : rep,
                                        (int64_t)iwc->opd[a->index]);
        case _PyTRACE_TPLARG_THREAD:
            return _PyMethodJit_BeThread(be);
        case _PyTRACE_TPLARG_FRAME:
            return (_PyJitRef)MJ_INLINE_REF_VFRAME;
        case _PyTRACE_TPLARG_NULL:
            return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        case _PyTRACE_TPLARG_NAME: {
            _PyJitRef fn = inl_get_callee_func(iwc->ic, be);
            _PyJitRef code = _PyMethodJit_BeLoadFieldCached(
                be, fn, _PyJIT_FIELD_Function_code, _PyJIT_REP_PTR, -1);
            _PyJitRef names = _PyMethodJit_BeLoadAtOff(
                be, code, (int64_t)offsetof(PyCodeObject, co_names), _PyJIT_REP_PTR);
            int64_t off = (int64_t)offsetof(PyTupleObject, ob_item) +
                          (int64_t)iwc->opd[a->index] * (int64_t)sizeof(PyValue);
            return _PyMethodJit_BeLoadAtOff(be, names, off, _PyJIT_REP_PTR);
        }
        default:
            iwc->ic->m->failed = 1;
            return _PyJIT_NO_REF;
    }
}

static void
iwc_bind_edge(InlWordCtx *iwc, MJBlockEmit *be, int edge_idx, _PyJitRef payload_ref)
{
    const _PyTraceTpl *t = iwc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;
    _PyJitRef vals[_PyTRACE_TPL_MAX_VALUES];
    int8_t rec[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && iwc->val_recipe[ea->index] >= 0) {
            rec[i] = iwc->val_recipe[ea->index];
            vals[i] = _PyJIT_NO_REF;
        }
        else {
            rec[i] = -1;
            vals[i] = iwc_arg_ref(iwc, be, ea, _PyTRACE_TPLV_REP(TPL_VALUE(t, pv)));
        }
    }
    if (npayload >= 1 && payload_ref != _PyJIT_NO_REF) {
        uint16_t pv0 = TPL_PARAM(t, tb, 0);
        iwc->val_recipe[pv0] = -1;
        iwc->cur_val[pv0] = payload_ref;
    }
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        if (rec[i] >= 0) {
            iwc->val_recipe[pv] = rec[i];
            iwc->cur_val[pv] = _PyJIT_NO_REF;
        }
        else {
            iwc->val_recipe[pv] = -1;
            iwc->cur_val[pv] = vals[i];
        }
    }
}

/* Spill live template values and recipes across an MJBlock split (MJ_TERM_CASES). */
static void
iwc_spill_for_split(InlWordCtx *iwc, MJBlockEmit *be, int edge_idx,
                    int16_t *out_payload_slot)
{
    const _PyTraceTpl *t = iwc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;

    for (int v = 0; v < t->nvalues; v++) {
        if (iwc->cur_val[v] != _PyJIT_NO_REF && iwc->val_recipe[v] < 0) {
            if (iwc->val_tpl[v] < 0) {
                iwc->val_tpl[v] = inl_alloc_tpl(iwc->ic);
            }
            _PyMethodJit_BeStoreTpl(be, (uint16_t)iwc->val_tpl[v], iwc->cur_val[v]);
        }
    }
    for (int ri = 0; ri < iwc->nrecipes; ri++) {
        InlRecipe *rec = &iwc->recipes[ri];
        if (!rec->flushed) {
            for (int fi = 0; fi < rec->n; fi++) {
                rec->tpl_slot[fi] = inl_alloc_tpl(iwc->ic);
                _PyMethodJit_BeStoreTpl(be, (uint16_t)rec->tpl_slot[fi], rec->ref[fi]);
            }
            rec->flushed = 1;
        }
    }
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && iwc->val_recipe[ea->index] >= 0) {
            iwc->val_recipe[pv] = iwc->val_recipe[ea->index];
        }
        else {
            _PyJitRef v = iwc_arg_ref(iwc, be, ea, _PyTRACE_TPLV_REP(TPL_VALUE(t, pv)));
            if (iwc->val_tpl[pv] < 0) {
                iwc->val_tpl[pv] = inl_alloc_tpl(iwc->ic);
            }
            _PyMethodJit_BeStoreTpl(be, (uint16_t)iwc->val_tpl[pv], v);
            iwc->val_recipe[pv] = -1;
        }
    }
    *out_payload_slot = -1;
    if (npayload >= 1) {
        uint16_t pv0 = TPL_PARAM(t, tb, 0);
        if (iwc->val_tpl[pv0] < 0) {
            iwc->val_tpl[pv0] = inl_alloc_tpl(iwc->ic);
        }
        iwc->val_recipe[pv0] = -1;
        *out_payload_slot = iwc->val_tpl[pv0];
    }
}

static void
iwc_reset_block_refs(InlWordCtx *iwc)
{
    for (int v = 0; v < iwc->tpl->nvalues; v++) {
        iwc->cur_val[v] = _PyJIT_NO_REF;
    }
    inl_invalidate_ssa_cache(iwc->ic);
}

/* ---- Poly probes inside inlined callees -------------------------------- */

static int
inl_emit_poly_type_match(MJBlockEmit *be, _PyJitRef o_ref,
                         const _PyFbPolySnap *ps, int32_t bail_bid,
                         _PyJitRef *out_tp, _PyJitRef *out_ver,
                         _PyJitRef *out_zero, _PyJitRef m[FB_POLY_SIZE])
{
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, o_ref, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_version, _PyJIT_REP_I64, -1);
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);

    _PyJitRef any = _PyJIT_NO_REF;
    for (int i = 0; i < ps->count; i++) {
        m[i] = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)ps->type_version[i]));
        any = (i == 0)
            ? m[i]
            : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, any, m[i]);
    }
    _PyJitRef hit = (ps->count == 1)
        ? m[0]
        : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, any, zero);
    if (_PyMethodJit_BeEmitGuard(be, hit, bail_bid) < 0) {
        return -1;
    }
    *out_tp = tp;
    *out_ver = ver;
    *out_zero = zero;
    return 0;
}

static _PyJitRef
inl_emit_poly_select(MJBlockEmit *be, _PyJitRef zero, const _PyJitRef *m,
                     int count, uint8_t rep, const int64_t *vals)
{
    int all_same = 1;
    for (int i = 1; i < count; i++) {
        if (vals[i] != vals[0]) {
            all_same = 0;
            break;
        }
    }
    if (all_same) {
        return _PyMethodJit_BeConst(be, rep, vals[0]);
    }
    _PyJitRef acc = _PyJIT_NO_REF;
    for (int i = 0; i < count; i++) {
        _PyJitRef mask = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64, zero, m[i]);
        _PyJitRef part = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_And, rep,
            _PyMethodJit_BeConst(be, rep, vals[i]), mask);
        acc = (i == 0)
            ? part
            : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, rep, acc, part);
    }
    return acc;
}

static int
inl_emit_inline_shape_guard(MJBlockEmit *be, _PyJitRef o_ref, _PyJitRef tp,
                            _PyJitRef want_shape, int32_t bail_bid)
{
    _PyJitRef bsize = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_basicsize, _PyJIT_REP_SIZE, -1);
    _PyJitRef iv = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, o_ref, bsize);
    _PyJitRef obj_shape = _PyMethodJit_BeLoadFieldCached(
        be, iv, _PyJIT_FIELD_InlineValues_shape, _PyJIT_REP_I64, -1);
    _PyJitRef sh_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, obj_shape, want_shape);
    return _PyMethodJit_BeEmitGuard(be, sh_ok, bail_bid);
}

static int
inl_emit_poly_shape_probe(MJBlockEmit *be, _PyJitRef o_ref,
                          const _PyFbPolySnap *ps, int32_t bail_bid,
                          _PyJitRef *out_ver, _PyJitRef *out_want_shape,
                          _PyJitRef *out_slot_off)
{
    _PyJitRef tp, ver, zero, m[FB_POLY_SIZE];
    if (inl_emit_poly_type_match(be, o_ref, ps, bail_bid,
                                 &tp, &ver, &zero, m) < 0) {
        return -1;
    }
    int64_t shapes[FB_POLY_SIZE], offs[FB_POLY_SIZE];
    for (int i = 0; i < ps->count; i++) {
        shapes[i] = (int64_t)ps->aux[i];
        offs[i] = (int64_t)ps->offset[i];
    }
    _PyJitRef want_shape = inl_emit_poly_select(be, zero, m, ps->count, _PyJIT_REP_I64, shapes);
    _PyJitRef slot_off = inl_emit_poly_select(be, zero, m, ps->count, _PyJIT_REP_I64, offs);
    if (inl_emit_inline_shape_guard(be, o_ref, tp, want_shape, bail_bid) < 0) {
        return -1;
    }
    if (out_ver != NULL) *out_ver = ver;
    if (out_want_shape != NULL) *out_want_shape = want_shape;
    if (out_slot_off != NULL) *out_slot_off = slot_off;
    return 0;
}

static int
iwc_expand_poly(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                int32_t bail_bid, int *out_next_bi)
{
    _PyFbPolySnap ps;
    _PyFbPolyKind pkind = _PyJitOp_PolyKind(op->op);
    if (pkind == _PyFB_POLY_NONE ||
        !_PyFbPoly_SnapshotFromWords(iwc->ic->plan->exec->words, iwc->fb, pkind,
                                     _PyFB_POLY_SNAP_CHECK_PAYLOAD, &ps) ||
        iwc->nrecipes >= MAX_RECIPES) {
        iwc->ic->m->failed = 1;
        return -1;
    }
    const _PyTraceTplEdge *e0 = TPL_EDGE(iwc->tpl, op->aux + 0);
    _PyJitRef o_ref = iwc_arg_ref(iwc, be, TPL_ARG(iwc->tpl, op, 2), _PyJIT_REP_PTR);
    if (iwc->ic->m->failed) {
        return -1;
    }

    int ridx = iwc->nrecipes++;
    InlRecipe *rec = &iwc->recipes[ridx];
    rec->n = 0;
    rec->flushed = 0;

    if (pkind == _PyFB_POLY_SHAPE) {
        _PyJitRef ver, want_shape, slot_off;
        if (inl_emit_poly_shape_probe(be, o_ref, &ps, bail_bid,
                                      &ver, &want_shape, &slot_off) < 0) {
            return -1;
        }
        _PyJitRef fvals[5] = {
            ver, want_shape, slot_off,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_FB_READ_SHAPE),
            _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1),
        };
        _PyMethodJit_PackAttrRecipeFields(rec->field, rec->ref, rec->rep,
                                          &rec->n, fvals, 5);
    }
    else if (pkind == _PyFB_POLY_INSTANCE) {
        _PyJitRef tp, ver, zero, m[FB_POLY_SIZE];
        if (inl_emit_poly_type_match(be, o_ref, &ps, bail_bid,
                                     &tp, &ver, &zero, m) < 0) {
            return -1;
        }
        int64_t offs[FB_POLY_SIZE];
        for (int i = 0; i < ps.count; i++) offs[i] = (int64_t)ps.offset[i];
        _PyJitRef slot_off = inl_emit_poly_select(be, zero, m, ps.count, _PyJIT_REP_I64, offs);
        _PyJitRef fvals[5] = {
            ver, zero, slot_off, zero,
            _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1),
        };
        _PyMethodJit_PackAttrRecipeFields(rec->field, rec->ref, rec->rep,
                                          &rec->n, fvals, 5);
    }
    else {
        _PyJitRef tp, ver, zero, m[FB_POLY_SIZE];
        if (inl_emit_poly_type_match(be, o_ref, &ps, bail_bid,
                                     &tp, &ver, &zero, m) < 0) {
            return -1;
        }
        _PyJitRef vlayout;
        if (ps.all_values_layout >= 0) {
            vlayout = _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, ps.all_values_layout);
        }
        else {
            vlayout = zero;
            for (int i = 0; i < ps.count; i++) {
                if (!ps.values_layout[i]) continue;
                vlayout = (vlayout == zero) ? m[i]
                    : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, vlayout, m[i]);
            }
            vlayout = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, vlayout, zero);
        }
        int64_t cvals[FB_POLY_SIZE];
        for (int i = 0; i < ps.count; i++) cvals[i] = (int64_t)ps.class_value[i];
        _PyJitRef cval = inl_emit_poly_select(be, zero, m, ps.count, _PyJIT_REP_WORD, cvals);
        _PyJitRef fvals[6] = {ver, zero, zero, zero, vlayout, cval};
        _PyMethodJit_PackAttrRecipeFields(rec->field, rec->ref, rec->rep,
                                          &rec->n, fvals, 6);
    }

    const _PyTraceTplBlock *tb = TPL_BLOCK(iwc->tpl, e0->block);
    if (tb->nparams >= 1) {
        uint16_t pv0 = TPL_PARAM(iwc->tpl, tb, 0);
        iwc->val_recipe[pv0] = (int8_t)ridx;
        iwc->cur_val[pv0] = _PyJIT_NO_REF;
    }
    *out_next_bi = e0->block;
    return iwc->ic->m->failed ? -1 : 0;
}

static inline int
inl_span_slot(const InlWordCtx *iwc, int i, int j)
{
    return tpl_span_slot(iwc->tpl, iwc->opd,
                         &iwc->ic->plan->exec->words[iwc->cw], i, j);
}

/* ---- Unified word expander (Mode 0 borrowed & Mode 1 owned) ------------ */

static void
iwc_init(InlWordCtx *iwc, MJInlineCtx *ic, uint32_t cw, int eff_h)
{
    const MJInlinePlan *plan = ic->plan;
    iwc->ic = ic;
    iwc->cw = cw;
    iwc->wlen = plan->wlen[cw];
    iwc->tpl = template_of(eff_h);
    iwc->fb = NULL;
    iwc->nrecipes = 0;
    iwc->nitems_old = 0;
    tpl_init_consts(iwc->consts);

    const _PyTraceTpl *t = iwc->tpl;
    const _PyIRWord *wp = &plan->exec->words[cw];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyTRACE_TPLOPD_CALL_HOME) {
            iwc->opd[i] = (uint64_t)_PyIR_CallOperand(
                wp, _PyIR_CallHasSelf(wp[0]) + (int)o->offset - 1);
            iwc->opd_local[i] = 0;
            continue;
        }
        uint64_t v = field_bits(wp, o->offset, o->bits);
        iwc->opd_local[i] = 0;
        switch (o->kind) {
            case _PyTRACE_TPLOPD_HOME:
                iwc->opd[i] = v + o->part;
                iwc->opd_local[i] = (uint8_t)(
                    o->local == 1 || (o->local == 0 && ((wp[0] >> o->flag) & 1)));
                break;
            case _PyTRACE_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(
                    int64_t, (int64_t)(v << (64 - o->bits)), 64 - o->bits);
                iwc->opd[i] = (uint64_t)((int64_t)cw + 1 + d);
                break;
            }
            case _PyTRACE_TPLOPD_FB:
                iwc->opd[i] = v;
                iwc->fb = _PyIR_FbEntry(plan->exec->words, (uint32_t)v);
                break;
            default:
                iwc->opd[i] = v;
                break;
        }
    }
    for (int v = 0; v < t->nvalues; v++) {
        iwc->cur_val[v] = _PyJIT_NO_REF;
        iwc->val_tpl[v] = -1;
        iwc->val_rep[v] = _PyTRACE_TPLV_REP(TPL_VALUE(t, v));
        iwc->val_recipe[v] = -1;
    }
    _PyMethodJit_ComputePureMiss(t, iwc->consts, iwc->tb_pure_miss, !plan->use_owned);
}

static _PyJitRef
iwc_struct_arg(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplArg *a, uint16_t size)
{
    if (a->kind == _PyTRACE_TPLARG_VALUE && iwc->val_recipe[a->index] >= 0) {
        const InlRecipe *rec = &iwc->recipes[iwc->val_recipe[a->index]];
        _PyJitIns si_slot = {
            .op = _PyJIT_OP_trace_Slot, .rep = _PyJIT_REP_PTR, .nargs = 0,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .imm = (int64_t)size,
        };
        _PyJitRef slot = _PyMethodJit_BeEmit(be, &si_slot, NULL);
        for (int i = 0; i < rec->n; i++) {
            _PyJitRef v = rec->flushed
                ? _PyMethodJit_BeLoadTpl(be, (uint16_t)rec->tpl_slot[i], rec->rep[i])
                : rec->ref[i];
            _PyJitRef sa[2] = {slot, v};
            _PyJitIns si = {
                .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE, .nargs = 2,
                .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
                .field = rec->field[i], .imm = -1,
            };
            (void)_PyMethodJit_BeEmit(be, &si, sa);
        }
        return slot;
    }
    return iwc_arg_ref(iwc, be, a, _PyJIT_REP_PTR);
}

static int
iwc_expand_op_ins(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    int owned = ic->plan->use_owned;

    if (op->op == _PyJIT_OP_own_Dup) {
        _PyJitRef v = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
        if (owned) {
            v = _PyMethodJit_BeDup(be, v);
        }
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = v;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_own_Close) {
        if (owned) {
            _PyJitRef v = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            _PyMethodJit_BeCloseEx(be, v, 1);
        }
        return ic->m->failed ? -1 : 0;
    }
    if (owned && inl_is_call_query_op(op->op)) {
        const _PyIRWord *wp = &ic->plan->exec->words[iwc->cw];
        _PyJitRef r = _PyJIT_NO_REF;
        if (op->op == _PyJIT_OP_frame_HasSelf) {
            r = _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, _PyIR_CallHasSelf(wp[0]));
        }
        else if (op->op == _PyJIT_OP_frame_CallOperands) {
            r = _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, (int64_t)IR_C(wp[0]));
        }
        else if (op->op == _PyJIT_OP_frame_SelfOperand) {
            r = inl_read_vslot(ic, be, _PyIR_CallOperand(wp, 0));
        }
        else {
            int64_t cidx = 0;
            (void)tpl_arg_static_int(iwc->opd, iwc->consts, TPL_ARG(t, op, 2), &cidx);
            r = inl_read_vslot(ic, be, _PyIR_CallOperand(wp, (int)cidx));
        }
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = r;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_obj_LoadField && op->nargs >= 1 &&
        TPL_ARG(t, op, 0)->kind == _PyTRACE_TPLARG_FRAME) {
        const _PyJitFieldInfo *fi = &_PyJit_Fields[op->aux];
        _PyJitRef fn = inl_get_callee_func(ic, be);
        _PyJitRef r = _PyJIT_NO_REF;
        if (fi->derive == _PyJIT_DERIVE_FUNCTION) {
            r = fn;
        }
        else if (fi->derive == _PyJIT_DERIVE_VIA) {
            r = _PyMethodJit_BeLoadFieldCached(be, fn, fi->derive_via, fi->rep, -1);
        }
        else if (fi->derive == _PyJIT_DERIVE_CODE) {
            r = _PyMethodJit_BeLoadFieldCached(be, fn, _PyJIT_FIELD_Function_code, fi->rep, -1);
        }
        else {
            ic->m->failed = 1;
            return -1;
        }
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            iwc->cur_val[op->dst] = r;
            iwc->val_recipe[op->dst] = -1;
        }
        return ic->m->failed ? -1 : 0;
    }

    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int n = 0;
    int64_t imm = 0;
    for (int ai = 0; ai < op->nargs; ai++) {
        const _PyTraceTplArg *a = TPL_ARG(t, op, ai);
        if (_PyJitOp_IsFieldOp(op->op) && ai == 1) {
            if (a->kind == _PyTRACE_TPLARG_NOINDEX) { imm = -1; continue; }
            if (a->kind == _PyTRACE_TPLARG_CONST) { imm = iwc->consts[a->index]; continue; }
            if (a->kind == _PyTRACE_TPLARG_IMM) { imm = (int64_t)iwc->opd[a->index]; continue; }
            args[n++] = iwc_arg_ref(iwc, be, a, _PyJIT_REP_SIZE);
            continue;
        }
        int j = _PyJitOp_IsFieldOp(op->op) && ai > 1 ? ai - 1 : ai;
        uint8_t arep = j < info->nargs ? info->args[j] : _PyJIT_REP_I64;
        if (_PyJitOp_IsFieldOp(op->op) && ai == 2) {
            arep = _PyJit_Fields[op->aux].rep;
            if (_PyJit_Fields[op->aux].owned && arep == _PyJIT_REP_PTR &&
                a->kind == _PyTRACE_TPLARG_VALUE &&
                _PyTRACE_TPLV_REP(TPL_VALUE(t, a->index)) == _PyJIT_REP_WORD) {
                arep = _PyJIT_REP_WORD;
            }
        }
        if (!_PyJitOp_IsFieldOp(op->op) && ((info->structs >> j) & 1)) {
            args[n++] = iwc_struct_arg(iwc, be, a, info->struct_size);
            continue;
        }
        args[n++] = iwc_arg_ref(iwc, be, a, arep);
    }
    if (ic->m->failed) return -1;

    if (op->op == _PyJIT_OP_val_NullBorrow && n == 0 && op->dst != _PyTRACE_TPL_NO_VALUE) {
        iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        iwc->val_recipe[op->dst] = -1;
        return ic->m->failed ? -1 : 0;
    }
    if (op->op == _PyJIT_OP_val_MaybeBorrow && n == 1 && op->dst != _PyTRACE_TPL_NO_VALUE) {
        iwc->cur_val[op->dst] = args[0];
        iwc->val_recipe[op->dst] = -1;
        return ic->m->failed ? -1 : 0;
    }

    uint8_t rep;
    if (op->dst == _PyTRACE_TPL_NO_VALUE) {
        rep = _PyJIT_REP_NONE;
    }
    else if (_PyJitOp_IsFieldOp(op->op)) {
        rep = op->rep;
    }
    else {
        rep = info->cases[0];
        if (rep == _PyJIT_REP_ANY) {
            rep = n > 0 ? inl_block(be)->ir->ins[args[0]].rep : _PyJIT_REP_I64;
        }
    }
    uint16_t fld = _PyJitOp_IsFieldOp(op->op) ? op->aux : 0;
    int64_t fimm = _PyJitOp_IsFieldOp(op->op) ? imm : 0;
    _PyJitRef r = _PyMethodJit_BeEmitOp(be, op->op, rep, fld, fimm, args, n);
    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
        iwc->cur_val[op->dst] = r;
        iwc->val_recipe[op->dst] = -1;
    }
    return ic->m->failed ? -1 : 0;
}

/* Emit a cold cleanup + MJ_TERM_MATERIALIZE(RAISE) block for a clean raise
 * block inside an owned-mode template word. */
static int32_t
iwc_emit_raise_block(InlWordCtx *iwc, int raise_bi)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    uint32_t entry = 0;
    if (!tpl_block_is_clean_raise(t, iwc->consts, iwc->opd, raise_bi, 0, &entry)) {
        ic->m->failed = 1;
        return -1;
    }
    const _PyTraceTplBlock *rb = TPL_BLOCK(t, raise_bi);
    int has_cleanup = 0;
    for (int i = 0; i < rb->nops; i++) {
        uint8_t c = TPL_OP(t, rb->ops + i)->code;
        if (c == _PyTRACE_TPL_CLOSE || c == _PyTRACE_TPL_HOME_CLEAR ||
            c == _PyTRACE_TPL_RETIRE || c == _PyTRACE_TPL_OP) {
            has_cleanup = 1;
            break;
        }
    }
    if (!has_cleanup) {
        return inl_new_mat_block(ic, iwc->cw, entry, MJ_MAT_F_RAISE);
    }
    int32_t cbid = _PyMethodJit_NewBlock(ic->m, -1, 1);
    int32_t mbid = inl_new_mat_block(ic, iwc->cw, entry, MJ_MAT_F_RAISE);
    if (cbid < 0 || mbid < 0) {
        return -1;
    }
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, ic->m, cbid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
    InlWordCtx tmp = *iwc;
    for (int v = 0; v < t->nvalues; v++) tmp.cur_val[v] = _PyJIT_NO_REF;
    _PyJitRef saved_vslot[MJ_INLINE_MAX_SLOTS];
    memcpy(saved_vslot, ic->vslot, sizeof(saved_vslot));
    _PyJitRef saved_fn = ic->callee_func;
    inl_invalidate_ssa_cache(ic);

    int cur = raise_bi;
    while (cur >= 0 && !ic->m->failed) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, cur);
        int nxt = -1;
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyTRACE_TPL_CLOSE ||
                (op->code == _PyTRACE_TPL_OP && op->op == _PyJIT_OP_own_Close)) {
                _PyJitRef v = iwc_arg_ref(&tmp, &cbe, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
                if (v != _PyJIT_NO_REF) {
                    _PyMethodJit_BeCloseEx(&cbe, v, 1);
                }
            }
            else if (op->code == _PyTRACE_TPL_HOME_CLEAR && !tmp.opd_local[op->aux]) {
                inl_write_vslot(ic, &cbe, (int)tmp.opd[op->aux],
                                _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
            }
            else if (op->code == _PyTRACE_TPL_RETIRE) {
                _PyJitRef cls[_PyJIT_MAX_ARGS];
                int nc = 0;
                for (int j = 0; j < op->nargs; j++) {
                    int oi = TPL_ARG(t, op, j)->index;
                    if (!tmp.opd_local[oi]) {
                        int sl = (int)tmp.opd[oi];
                        cls[nc++] = inl_read_vslot(ic, &cbe, sl);
                        inl_write_vslot(ic, &cbe, sl,
                                        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
                    }
                }
                for (int j = 0; j < nc; j++) {
                    _PyMethodJit_BeCloseEx(&cbe, cls[j], 1);
                }
            }
            else if (op->code == _PyTRACE_TPL_GOTO) {
                nxt = TPL_EDGE(t, op->aux)->block;
            }
        }
        cur = nxt;
    }
    memcpy(ic->vslot, saved_vslot, sizeof(saved_vslot));
    ic->callee_func = saved_fn;
    ic->m->blocks[cbid].term = MJ_TERM_JUMP;
    ic->m->blocks[cbid].succ[0] = mbid;
    return ic->m->failed ? -1 : cbid;
}

static int
iwc_expand_cases(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op,
                 int32_t bail_bid, int *out_next_bi)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    if (_PyJitOp_PolyKind(op->op) != _PyFB_POLY_NONE) {
        return iwc_expand_poly(iwc, be, op, bail_bid, out_next_bi);
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    _PyJitRef args[_PyJIT_MAX_ARGS + 1];
    int nargs = 0;
    for (int ai = 0; ai < op->nargs; ai++) {
        const _PyTraceTplArg *a = TPL_ARG(t, op, ai);
        if ((info->structs >> ai) & 1) {
            args[nargs++] = iwc_struct_arg(iwc, be, a, info->struct_size);
        }
        else {
            uint8_t arep = ai < info->nargs ? info->args[ai] : _PyJIT_REP_I64;
            args[nargs++] = iwc_arg_ref(iwc, be, a, arep);
        }
    }
    _PyJitRef out_slot = _PyJIT_NO_REF;
    if (info->out_size != 0) {
        _PyJitIns osi = {
            .op = _PyJIT_OP_trace_Slot, .rep = _PyJIT_REP_PTR, .nargs = 0,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .imm = (int64_t)info->out_size,
        };
        out_slot = _PyMethodJit_BeEmit(be, &osi, NULL);
        args[nargs++] = out_slot;
    }
    if (ic->m->failed) return -1;

    if (info->lowering == _PyJIT_LOWER_MACHINE) {
        int g = _PyMethodJit_AddGuard(ic->m, inl_block(be), bail_bid);
        if (g < 0) return -1;
        _PyJitIns ins = {
            .op = op->op, .rep = info->cases[0], .nargs = (uint8_t)nargs,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = (uint16_t)g, .imm = 0,
        };
        _PyJitRef r = _PyMethodJit_BeEmit(be, &ins, args);
        _PyMethodJit_BeRecordOpResult(be, op->op, info->cases[0],
                                      0, 0, args, nargs, r);
        const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
        iwc_bind_edge(iwc, be, op->aux + 0, r);
        *out_next_bi = e0->block;
        return ic->m->failed ? -1 : 0;
    }

    /* Owned-mode LOWER_CALL CASES: emit MJ_TERM_CASES and continue case 0 in a
     * fresh hot MJBlock. */
    assert(ic->plan->use_owned && info->lowering == _PyJIT_LOWER_CALL);
    int32_t cont_bid = _PyMethodJit_NewBlock(ic->m, -1, 0);
    if (cont_bid < 0) return -1;
    int16_t pslot0 = -1;
    iwc_spill_for_split(iwc, be, op->aux + 0, &pslot0);

    int32_t case_succ[MJ_MAX_CASES];
    case_succ[0] = cont_bid;
    for (int ci = 1; ci < op->flags; ci++) {
        const _PyTraceTplEdge *ec = TPL_EDGE(t, op->aux + ci);
        uint32_t dummy = 0;
        int32_t tgt;
        if (ec->block != _PyTRACE_TPL_NO_BLOCK &&
            tpl_block_is_clean_raise(t, iwc->consts, iwc->opd, ec->block, 0, &dummy)) {
            tgt = iwc_emit_raise_block(iwc, ec->block);
        }
        else {
            int is_miss = (ec->block == _PyTRACE_TPL_NO_BLOCK || iwc->tb_pure_miss[ec->block]);
            tgt = inl_get_mat_resume(ic, iwc->cw, is_miss);
        }
        if (tgt < 0) return -1;
        case_succ[ci] = tgt;
    }

    MJBlock *b = inl_block(be);
    b->term = MJ_TERM_CASES;
    b->call_op = op->op;
    b->call_nargs = (uint8_t)nargs;
    b->ncases = op->flags;
    b->drain_after = 0;
    b->call_out_slot = out_slot;
    for (int ai = 0; ai < nargs; ai++) b->call_args[ai] = args[ai];
    for (int ci = 0; ci < op->flags; ci++) {
        b->succ[ci] = case_succ[ci];
        b->payload_slot[ci] = (ci == 0) ? pslot0 : -1;
        b->second_slot[ci] = -1;
    }

    /* Switch *be into the continuation block */
    MJEbbState *ebb = be->ebb;
    _PyMethodJit_BeInit(be, ic->m, cont_bid, ic->root_call_w, MJ_FRAME_LIVE, ebb);
    iwc_reset_block_refs(iwc);
    *out_next_bi = TPL_EDGE(t, op->aux + 0)->block;
    return ic->m->failed ? -1 : 0;
}

static void
iwc_expand_owned_home_op(InlWordCtx *iwc, MJBlockEmit *be, const _PyTraceTplOp *op)
{
    MJInlineCtx *ic = iwc->ic;
    const _PyTraceTpl *t = iwc->tpl;
    switch (op->code) {
        case _PyTRACE_TPL_TAKE: {
            int slot = (int)iwc->opd[op->aux];
            _PyJitRef v = inl_read_vslot(ic, be, slot);
            if (iwc->opd_local[op->aux]) {
                v = _PyMethodJit_BeDup(be, v);
            }
            else {
                inl_write_vslot(ic, be, slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            iwc->cur_val[op->dst] = v;
            iwc->val_recipe[op->dst] = -1;
            break;
        }
        case _PyTRACE_TPL_EVICT: {
            int slot = (int)iwc->opd[op->aux];
            _PyJitRef v = inl_read_vslot(ic, be, slot);
            inl_write_vslot(ic, be, slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            iwc->cur_val[op->dst] = v;
            iwc->val_recipe[op->dst] = -1;
            break;
        }
        case _PyTRACE_TPL_HOME_TAKE: {
            if (!iwc->opd_local[op->aux]) {
                int slot = (int)iwc->opd[op->aux];
                _PyJitRef v = inl_read_vslot(ic, be, slot);
                inl_write_vslot(ic, be, slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                iwc->cur_val[op->dst] = v;
                iwc->val_recipe[op->dst] = -1;
            }
            else {
                iwc->cur_val[op->dst] = _PyJIT_NO_REF;
                iwc->val_recipe[op->dst] = -1;
            }
            break;
        }
        case _PyTRACE_TPL_HOME_CLEAR:
            if (!iwc->opd_local[op->aux]) {
                inl_write_vslot(ic, be, (int)iwc->opd[op->aux],
                                _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            break;
        case _PyTRACE_TPL_CLOSE: {
            _PyJitRef v = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
            if (v != _PyJIT_NO_REF) {
                _PyMethodJit_BeCloseEx(be, v, 1);
            }
            break;
        }
        case _PyTRACE_TPL_RETIRE: {
            _PyJitRef to_close[_PyJIT_MAX_ARGS];
            int nc = 0;
            for (int j = 0; j < op->nargs; j++) {
                int oi = TPL_ARG(t, op, j)->index;
                if (!iwc->opd_local[oi]) {
                    int sl = (int)iwc->opd[oi];
                    to_close[nc++] = inl_read_vslot(ic, be, sl);
                    inl_write_vslot(ic, be, sl, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
            }
            for (int j = 0; j < nc; j++) {
                _PyMethodJit_BeCloseEx(be, to_close[j], 1);
            }
            break;
        }
        case _PyTRACE_TPL_MOVE_HOMES:
        case _PyTRACE_TPL_COPY_HOMES: {
            int n = (int)iwc->opd[op->aux];
            int is_copy = (op->code == _PyTRACE_TPL_COPY_HOMES);
            for (int k = 0; k < n; k++) {
                int from = inl_span_slot(iwc, op->flags, k);
                int to = inl_span_slot(iwc, op->aux, k);
                _PyJitRef v = inl_read_vslot(ic, be, from);
                if (is_copy) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    inl_write_vslot(ic, be, from, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
                inl_write_vslot(ic, be, to, v);
            }
            break;
        }
        case _PyTRACE_TPL_TAKE_RANGE: {
            _PyJitRef obj = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
            int64_t d = 0, first = 0, n = 0;
            (void)tpl_arg_static_int(iwc->opd, iwc->consts, TPL_ARG(t, op, 1), &d);
            (void)tpl_arg_static_int(iwc->opd, iwc->consts, TPL_ARG(t, op, 2), &first);
            const _PyTraceTplArg *an = TPL_ARG(t, op, 3);
            if (!tpl_arg_static_int(iwc->opd, iwc->consts, an, &n)) {
                n = (int64_t)iwc->opd[op->flags];
            }
            int nfixed = _PyCode_IRFixed(ic->plan->code);
            for (int64_t k = 0; k < n; k++) {
                int sl = inl_span_slot(iwc, op->flags, (int)(first + k));
                _PyJitRef v = inl_read_vslot(ic, be, sl);
                if (sl < nfixed) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    inl_write_vslot(ic, be, sl, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                }
                _PyJitRef ia[2] = {obj, v};
                _PyJitIns ii = {
                    .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE, .nargs = 2,
                    .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
                    .field = op->aux, .imm = d + k,
                };
                (void)_PyMethodJit_BeEmit(be, &ii, ia);
            }
            break;
        }
        case _PyTRACE_TPL_TAKE_SPAN: {
            int n = (int)iwc->opd[op->aux];
            if (n == 0) {
                iwc->cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0);
            }
            else {
                _PyJitIns si = {
                    .op = _PyJIT_OP_trace_Slot, .rep = _PyJIT_REP_PTR, .nargs = 0,
                    .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .imm = (int64_t)((size_t)n * sizeof(PyValue)),
                };
                _PyJitRef sref = _PyMethodJit_BeEmit(be, &si, NULL);
                int nfixed = _PyCode_IRFixed(ic->plan->code);
                for (int k = 0; k < n; k++) {
                    int sl = inl_span_slot(iwc, op->aux, k);
                    _PyJitRef v = inl_read_vslot(ic, be, sl);
                    if (sl < nfixed) {
                        v = _PyMethodJit_BeDup(be, v);
                    }
                    else {
                        inl_write_vslot(ic, be, sl, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                    }
                    _PyMethodJit_BeStoreAtOff(be, sref,
                                              (int64_t)((size_t)k * sizeof(PyValue)), v);
                }
                iwc->cur_val[op->dst] = sref;
            }
            iwc->val_recipe[op->dst] = -1;
            break;
        }
        case _PyTRACE_TPL_PUBLISH_ITEMS: {
            _PyJitRef items = iwc_arg_ref(iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_PTR);
            int n = (int)iwc->opd[op->aux];
            for (int k = 0; k < n; k++) {
                int sl = inl_span_slot(iwc, op->aux, k);
                _PyJitRef old = inl_read_vslot(ic, be, sl);
                if (iwc->nitems_old >= MAX_PENDING) { ic->m->failed = 1; return; }
                int16_t ts = inl_alloc_tpl(ic);
                _PyMethodJit_BeStoreTpl(be, (uint16_t)ts, old);
                iwc->items_old_slot[iwc->nitems_old++] = ts;
                _PyJitRef item = _PyMethodJit_BeLoadAtOff(
                    be, items, (int64_t)((size_t)k * sizeof(PyValue)), _PyJIT_REP_WORD);
                _PyJitRef dup = _PyMethodJit_BeDup(be, item);
                inl_write_vslot(ic, be, sl, dup);
            }
            break;
        }
        case _PyTRACE_TPL_TAKE_HOMES: {
            int n = (int)iwc->opd[op->aux];
            for (int k = 0; k < n; k++) {
                int sl = inl_span_slot(iwc, op->aux, k);
                _PyJitRef v = inl_read_vslot(ic, be, sl);
                inl_write_vslot(ic, be, sl, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
                if (iwc->nitems_old >= MAX_PENDING) { ic->m->failed = 1; return; }
                int16_t ts = inl_alloc_tpl(ic);
                _PyMethodJit_BeStoreTpl(be, (uint16_t)ts, v);
                iwc->items_old_slot[iwc->nitems_old++] = ts;
            }
            break;
        }
        case _PyTRACE_TPL_CLOSE_ITEMS:
            for (int k = 0; k < iwc->nitems_old; k++) {
                _PyJitRef old = _PyMethodJit_BeLoadTpl(
                    be, (uint16_t)iwc->items_old_slot[k], _PyJIT_REP_WORD);
                _PyMethodJit_BeCloseEx(be, old, 1);
            }
            iwc->nitems_old = 0;
            break;
        case _PyTRACE_TPL_ARGS_SPEND: {
            int64_t kept = (op->aux == _PyTRACE_TPL_NO_VALUE) ? -1 : (int64_t)iwc->opd[op->aux];
            const _PyIRWord *head = &ic->plan->exec->words[iwc->cw];
            int nops = _PyIR_CallSlotOperands(head[0]);
            _PyJitRef to_close[8];
            int nc = 0;
            for (int oi = 0; oi < nops; oi++) {
                _PyIRWord ops = head[1 + oi / IR_OPERANDS_PER_WORD];
                int k = oi % IR_OPERANDS_PER_WORD;
                int sl = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
                if (sl == kept || (ops & (IR_F_LOCAL_A << k)) != 0) continue;
                to_close[nc++] = inl_read_vslot(ic, be, sl);
                inl_write_vslot(ic, be, sl, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
            }
            for (int j = nc - 1; j >= 0; j--) {
                _PyMethodJit_BeCloseEx(be, to_close[j], 1);
            }
            break;
        }
        default:
            break;
    }
}

/* Watched-dict global baking inside inlined callees (mirrors method_expand.c).
 * Returns 1 if cw was emitted as a baked global read, 0 to fall through to
 * generic template expansion, -1 on error. */
static int
inl_try_baked_global(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw,
                     int eff_h, int32_t bail_miss)
{
    int is_builtin;
    if (eff_h == ROP_HANDLER_GlobalRead_Module ||
        eff_h == ROP_HANDLER_GlobalRead_Module_T) {
        is_builtin = 0;
    }
    else if (eff_h == ROP_HANDLER_GlobalRead_Builtin ||
             eff_h == ROP_HANDLER_GlobalRead_Builtin_T) {
        is_builtin = 1;
    }
    else {
        return 0;
    }
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    if (m->compile_globals == NULL || !PyDict_CheckExact(m->compile_globals)) {
        return 0;
    }
    if (is_builtin &&
        (m->compile_builtins == NULL || !PyDict_CheckExact(m->compile_builtins))) {
        return 0;
    }
    _PyIRWord word = plan->exec->words[cw];
    uint32_t name_idx = IR_B(word);
    if (plan->code->co_names == NULL || !PyTuple_Check(plan->code->co_names) ||
        name_idx >= (uint32_t)PyTuple_GET_SIZE(plan->code->co_names)) {
        return 0;
    }
    PyObject *name = _PyTrace_NameAt(plan->code, name_idx);
    if (name == NULL || !PyUnicode_CheckExact(name)) {
        return 0;
    }
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
    if (hash == -1) {
        return 0;
    }
    _PyFbHeader *fh = _PyIR_FbEntry(plan->exec->words, IR_C(word));
    if (fh == NULL || fh->kind != FB_GLOBAL) {
        return 0;
    }
    const _PyFbGlobal *fb = (const _PyFbGlobal *)fh;
    if (fb->globals_version == 0) {
        return 0;
    }
    PyDictObject *gd = (PyDictObject *)m->compile_globals;
    PyDictKeysObject *gk = gd->ma_keys;
    if (gd->ma_values != NULL || gk->dk_kind != DICT_KEYS_UNICODE ||
        gk->dk_version != fb->globals_version) {
        return 0;
    }
    PyDictKeysObject *target_keys = gk;
    if (is_builtin) {
        if (fb->builtins_version == 0) {
            return 0;
        }
        PyDictObject *bd = (PyDictObject *)m->compile_builtins;
        PyDictKeysObject *bk = bd->ma_keys;
        if (bd->ma_values != NULL || bk->dk_kind != DICT_KEYS_UNICODE ||
            bk->dk_version != fb->builtins_version) {
            return 0;
        }
        int in_globals = _PyDict_Contains_KnownHash(m->compile_globals, name, hash);
        if (in_globals != 0) {
            if (in_globals < 0) PyErr_Clear();
            return 0;
        }
        target_keys = bk;
    }
    if (fb->index >= (uint32_t)target_keys->dk_nentries) {
        return 0;
    }
    const PyDictUnicodeEntry *ep = &DK_UNICODE_ENTRIES(target_keys)[fb->index];
    if (ep->me_key != name) {
        return 0;
    }
    PyValue val = ep->me_value;
    if (PyValue_IsNull(val) ||
        (PyValue_IsObject(val) &&
         PyLazyImport_CheckExact(PyValue_AsKnownObjectBorrow(val)))) {
        return 0;
    }

    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (m->globals_cell == NULL) {
        m->globals_cell = _PyMethodJit_AcquireDictCell(interp, m->compile_globals);
        if (m->globals_cell == NULL) return 0;
    }
    if (_PyMethodJit_DictCellAddKey(m->globals_cell, hash) < 0) return 0;
    if (is_builtin) {
        if (m->builtins_cell == NULL) {
            m->builtins_cell = _PyMethodJit_AcquireDictCell(interp, m->compile_builtins);
            if (m->builtins_cell == NULL) return 0;
        }
        if (_PyMethodJit_DictCellAddKey(m->builtins_cell, hash) < 0) return 0;
    }

    _PyJitRef fn = inl_get_callee_func(ic, be);
    _PyJitRef gdict = _PyMethodJit_BeLoadFieldCached(
        be, fn, _PyJIT_FIELD_Function_globals, _PyJIT_REP_PTR, -1);
    _PyJitRef g_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        gdict, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)m->compile_globals));
    if (_PyMethodJit_BeEmitGuard(be, g_ok, bail_miss) < 0) return -1;

    _PyJitRef vptr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->globals_cell->valid);
    _PyJitRef vbyte = _PyMethodJit_BeLoadU8At(be, vptr, 0);
    _PyJitRef gv_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        vbyte, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, gv_ok, bail_miss) < 0) return -1;

    if (is_builtin) {
        _PyJitRef bdict = _PyMethodJit_BeLoadFieldCached(
            be, fn, _PyJIT_FIELD_Function_builtins, _PyJIT_REP_PTR, -1);
        _PyJitRef b_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            bdict, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)m->compile_builtins));
        if (_PyMethodJit_BeEmitGuard(be, b_ok, bail_miss) < 0) return -1;

        _PyJitRef bvptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->builtins_cell->valid);
        _PyJitRef bvbyte = _PyMethodJit_BeLoadU8At(be, bvptr, 0);
        _PyJitRef bv_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            bvbyte, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, bv_ok, bail_miss) < 0) return -1;
    }

    int dst_slot = (int)IR_A(word);
    _PyJitRef vref = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(val));
    if (plan->use_owned) {
        if (PyValue_IsObject(val) && _PyValue_PointerOwnsCount(val)) {
            vref = _PyMethodJit_BeDup(be, vref);
        }
        _PyJitRef old_dst = inl_read_vslot(ic, be, dst_slot);
        inl_write_vslot(ic, be, dst_slot, vref);
        _PyMethodJit_BeCloseEx(be, old_dst, 1);
    }
    else {
        inl_write_vslot(ic, be, dst_slot, vref);
    }
    return m->failed ? -1 : 1;
}

/* Expand one callee word cw into *be (works for both Mode 0 and Mode 1).
 * Returns >= 0 next callee word if straight-line, -1 if terminated, -2 on error. */
static int32_t
inl_expand_word(MJInlineCtx *ic, MJBlockEmit *be, uint32_t cw)
{
    const MJInlinePlan *plan = ic->plan;
    int owned = plan->use_owned;
    int eff_h = plan->eff_handler[cw];
    if (eff_h == ROP_HANDLER_Jump_Direct) {
        int tgt = _PyMethodJit_StaticTarget(plan->exec->words, cw);
        inl_block(be)->term = MJ_TERM_JUMP;
        inl_block(be)->succ[0] = ic->word_bid[tgt];
        return -1;
    }

    InlWordCtx iwc;
    iwc_init(&iwc, ic, cw, eff_h);
    const _PyTraceTpl *t = iwc.tpl;
    int32_t bail_miss = owned ? inl_get_mat_resume(ic, cw, 1) : ic->fallback_bid;
    int32_t bail_interp = owned ? inl_get_mat_resume(ic, cw, 0) : ic->fallback_bid;
    if (bail_miss < 0 || bail_interp < 0) return -2;

    int baked = inl_try_baked_global(ic, be, cw, eff_h, bail_miss);
    if (baked < 0) return -2;
    if (baked > 0) {
        uint32_t nw = cw + plan->wlen[cw];
        if (plan->leader[nw]) {
            inl_block(be)->term = MJ_TERM_JUMP;
            inl_block(be)->succ[0] = ic->word_bid[nw];
            return -1;
        }
        return (int32_t)nw;
    }

    int cur_bi = 0;
    int steps = 0;
    while (cur_bi >= 0 && !ic->m->failed && steps++ < 64) {
        const _PyTraceTplBlock *tb = TPL_BLOCK(t, cur_bi);
        int next_bi = -1;
        for (int i = 0; i < tb->nops && !ic->m->failed; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, tb->ops + i);
            switch (op->code) {
                case _PyTRACE_TPL_USE:
                case _PyTRACE_TPL_HOME_OLD:
                    iwc.cur_val[op->dst] = inl_read_vslot(ic, be, (int)iwc.opd[op->aux]);
                    iwc.val_recipe[op->dst] = -1;
                    break;
                case _PyTRACE_TPL_HOME_WRITE:
                    inl_write_vslot(ic, be, (int)iwc.opd[op->aux],
                                    iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD));
                    break;
                case _PyTRACE_TPL_TAKE:
                case _PyTRACE_TPL_EVICT:
                    if (owned) {
                        iwc_expand_owned_home_op(&iwc, be, op);
                    }
                    else {
                        iwc.cur_val[op->dst] = inl_read_vslot(ic, be, (int)iwc.opd[op->aux]);
                        iwc.val_recipe[op->dst] = -1;
                    }
                    break;
                case _PyTRACE_TPL_HOME_TAKE:
                case _PyTRACE_TPL_HOME_CLEAR:
                case _PyTRACE_TPL_RETIRE:
                case _PyTRACE_TPL_CLOSE:
                case _PyTRACE_TPL_MOVE_HOMES:
                case _PyTRACE_TPL_COPY_HOMES:
                case _PyTRACE_TPL_TAKE_RANGE:
                case _PyTRACE_TPL_TAKE_SPAN:
                case _PyTRACE_TPL_PUBLISH_ITEMS:
                case _PyTRACE_TPL_TAKE_HOMES:
                case _PyTRACE_TPL_CLOSE_ITEMS:
                case _PyTRACE_TPL_ARGS_SPEND:
                    if (owned) {
                        iwc_expand_owned_home_op(&iwc, be, op);
                    }
                    else if (op->code == _PyTRACE_TPL_MOVE_HOMES ||
                             op->code == _PyTRACE_TPL_COPY_HOMES) {
                        int n = (int)iwc.opd[op->aux];
                        for (int k = 0; k < n; k++) {
                            inl_write_vslot(ic, be, inl_span_slot(&iwc, op->aux, k),
                                            inl_read_vslot(ic, be, inl_span_slot(&iwc, op->flags, k)));
                        }
                    }
                    else if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                        iwc.cur_val[op->dst] = _PyJIT_NO_REF;
                        iwc.val_recipe[op->dst] = -1;
                    }
                    break;
                case _PyTRACE_TPL_POINT:
                    break;
                case _PyTRACE_TPL_CONST:
                    iwc.cur_val[op->dst] = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), op->rep);
                    iwc.val_recipe[op->dst] = -1;
                    break;
                case _PyTRACE_TPL_COUNT:
                    iwc.cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, (int64_t)iwc.opd[op->aux]);
                    iwc.val_recipe[op->dst] = -1;
                    break;
                case _PyTRACE_TPL_SLOT:
                    iwc.cur_val[op->dst] = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)iwc.opd[op->aux]);
                    iwc.val_recipe[op->dst] = -1;
                    break;
                case _PyTRACE_TPL_VIEW: {
                    _PyJitRef r = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_WORD);
                    if (r != _PyJIT_NO_REF && op->rep == _PyJIT_REP_PTR &&
                        r < inl_block(be)->ir->nins &&
                        inl_block(be)->ir->ins[r].rep == _PyJIT_REP_WORD) {
                        r = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, r);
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
                                iwc.cur_val[op->dst] = rec->flushed
                                    ? _PyMethodJit_BeLoadTpl(be, (uint16_t)rec->tpl_slot[ri], rec->rep[ri])
                                    : rec->ref[ri];
                                iwc.val_recipe[op->dst] = -1;
                                found = 1;
                                break;
                            }
                        }
                        if (!found) { ic->m->failed = 1; return -2; }
                        break;
                    }
                    if (a0->kind == _PyTRACE_TPLARG_FB) {
                        int64_t val = 0;
                        if (!snapshot_fb_field(iwc.fb, op->aux, &val)) { ic->m->failed = 1; return -2; }
                        uint8_t rep = ((op->flags & _PyTRACE_TPL_FB_GUARDED) ||
                                       op->aux == _PyJIT_FIELD_AttrEntry_class_value)
                            ? _PyJIT_REP_WORD : op->rep;
                        iwc.cur_val[op->dst] = _PyMethodJit_BeConst(be, rep, val);
                        iwc.val_recipe[op->dst] = -1;
                        break;
                    }
                    ic->m->failed = 1;
                    return -2;
                }
                case _PyTRACE_TPL_RECIPE: {
                    if (iwc.nrecipes >= MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
                        ic->m->failed = 1; return -2;
                    }
                    int ridx = iwc.nrecipes++;
                    InlRecipe *rec = &iwc.recipes[ridx];
                    rec->n = 0;
                    rec->flushed = 0;
                    for (int k = 0; k + 1 < op->nargs; k += 2) {
                        int field = (int)iwc.consts[TPL_ARG(t, op, k)->index];
                        uint8_t rep = _PyJit_Fields[field].rep;
                        rec->field[rec->n] = (uint16_t)field;
                        rec->ref[rec->n] = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, k + 1), rep);
                        rec->rep[rec->n] = rep;
                        rec->n++;
                    }
                    iwc.val_recipe[op->dst] = (int8_t)ridx;
                    iwc.cur_val[op->dst] = _PyJIT_NO_REF;
                    break;
                }
                case _PyTRACE_TPL_OP:
                    if (iwc_expand_op_ins(&iwc, be, op) < 0) return -2;
                    break;
                case _PyTRACE_TPL_CHECK: {
                    _PyJitRef cond = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
                    if (_PyMethodJit_BeEmitGuard(be, cond, bail_miss) < 0) return -2;
                    break;
                }
                case _PyTRACE_TPL_CASES:
                    if (iwc_expand_cases(&iwc, be, op, bail_miss, &next_bi) < 0) return -2;
                    break;
                case _PyTRACE_TPL_GOTO: {
                    const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                    if (ge->block == _PyTRACE_TPL_NO_BLOCK || ge->freq == 2 ||
                        iwc.tb_pure_miss[ge->block]) {
                        int32_t fb = (ge->block == _PyTRACE_TPL_NO_BLOCK || iwc.tb_pure_miss[ge->block])
                            ? bail_miss : bail_interp;
                        if (owned && ge->block != _PyTRACE_TPL_NO_BLOCK) {
                            uint32_t dummy = 0;
                            if (tpl_block_is_clean_raise(t, iwc.consts, iwc.opd, ge->block, 0, &dummy)) {
                                fb = iwc_emit_raise_block(&iwc, ge->block);
                                if (fb < 0) return -2;
                            }
                        }
                        inl_block(be)->term = MJ_TERM_JUMP;
                        inl_block(be)->succ[0] = fb;
                        return -1;
                    }
                    iwc_bind_edge(&iwc, be, op->aux, _PyJIT_NO_REF);
                    next_bi = ge->block;
                    break;
                }
                case _PyTRACE_TPL_BRANCH: {
                    _PyJitRef cond = iwc_arg_ref(&iwc, be, TPL_ARG(t, op, 0), _PyJIT_REP_BOOL);
                    const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                    if (cond < inl_block(be)->ir->nins &&
                        inl_block(be)->ir->ins[cond].op == _PyJIT_OP_trace_Const) {
                        int taken = inl_block(be)->ir->ins[cond].imm != 0 ? 0 : 1;
                        const _PyTraceTplEdge *te = TPL_EDGE(t, op->aux + taken);
                        if (te->block == _PyTRACE_TPL_NO_BLOCK || te->freq == 2 ||
                            iwc.tb_pure_miss[te->block]) {
                            int32_t fb = (te->block == _PyTRACE_TPL_NO_BLOCK || iwc.tb_pure_miss[te->block])
                                ? bail_miss : bail_interp;
                            if (owned && te->block != _PyTRACE_TPL_NO_BLOCK) {
                                uint32_t dummy = 0;
                                if (tpl_block_is_clean_raise(t, iwc.consts, iwc.opd, te->block, 0, &dummy)) {
                                    fb = iwc_emit_raise_block(&iwc, te->block);
                                    if (fb < 0) return -2;
                                }
                            }
                            inl_block(be)->term = MJ_TERM_JUMP;
                            inl_block(be)->succ[0] = fb;
                            return -1;
                        }
                        iwc_bind_edge(&iwc, be, op->aux + taken, _PyJIT_NO_REF);
                        next_bi = te->block;
                        break;
                    }
                    int e0_miss = (e0->block == _PyTRACE_TPL_NO_BLOCK || e0->freq == 2 ||
                                   iwc.tb_pure_miss[e0->block]);
                    int e1_miss = (e1->block == _PyTRACE_TPL_NO_BLOCK || e1->freq == 2 ||
                                   iwc.tb_pure_miss[e1->block]);
                    if (!e0_miss && e1_miss) {
                        int32_t fb = (e1->block == _PyTRACE_TPL_NO_BLOCK || iwc.tb_pure_miss[e1->block])
                            ? bail_miss : bail_interp;
                        if (owned && e1->block != _PyTRACE_TPL_NO_BLOCK) {
                            uint32_t dummy = 0;
                            if (tpl_block_is_clean_raise(t, iwc.consts, iwc.opd, e1->block, 0, &dummy)) {
                                fb = iwc_emit_raise_block(&iwc, e1->block);
                                if (fb < 0) return -2;
                            }
                        }
                        if (_PyMethodJit_BeEmitGuard(be, cond, fb) < 0) return -2;
                        iwc_bind_edge(&iwc, be, op->aux + 0, _PyJIT_NO_REF);
                        next_bi = e0->block;
                        break;
                    }
                    if (e0_miss && !e1_miss) {
                        int32_t fb = (e0->block == _PyTRACE_TPL_NO_BLOCK || iwc.tb_pure_miss[e0->block])
                            ? bail_miss : bail_interp;
                        if (owned && e0->block != _PyTRACE_TPL_NO_BLOCK) {
                            uint32_t dummy = 0;
                            if (tpl_block_is_clean_raise(t, iwc.consts, iwc.opd, e0->block, 0, &dummy)) {
                                fb = iwc_emit_raise_block(&iwc, e0->block);
                                if (fb < 0) return -2;
                            }
                        }
                        _PyJitRef nc = _PyMethodJit_BeEmitBinop(
                            be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
                            cond, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
                        if (_PyMethodJit_BeEmitGuard(be, nc, fb) < 0) return -2;
                        iwc_bind_edge(&iwc, be, op->aux + 1, _PyJIT_NO_REF);
                        next_bi = e1->block;
                        break;
                    }
                    int32_t w0 = tpl_trivial_exit_word(t, iwc.opd, iwc.consts, cw, iwc.wlen, e0->block, 0, !owned);
                    int32_t w1 = tpl_trivial_exit_word(t, iwc.opd, iwc.consts, cw, iwc.wlen, e1->block, 0, !owned);
                    if (w0 >= 0 && w1 >= 0 && ic->word_bid[w0] >= 0 && ic->word_bid[w1] >= 0) {
                        inl_block(be)->term = MJ_TERM_BRANCH;
                        inl_block(be)->cond = cond;
                        inl_block(be)->succ[0] = ic->word_bid[w0];
                        inl_block(be)->succ[1] = ic->word_bid[w1];
                        return -1;
                    }
                    /* Owned-mode 2-way branch (e.g. TestBranch / BranchTruth) where
                     * arms perform TPL_RETIRE/HOME_CLEAR before exiting to w0/w1: */
                    if (owned) {
                        int32_t tw0 = tpl_trivial_exit_word(t, iwc.opd, iwc.consts, cw, iwc.wlen, e0->block, 0, 1);
                        int32_t tw1 = tpl_trivial_exit_word(t, iwc.opd, iwc.consts, cw, iwc.wlen, e1->block, 0, 1);
                        if (tw0 >= 0 && tw1 >= 0 && ic->word_bid[tw0] >= 0 && ic->word_bid[tw1] >= 0) {
                            /* Emit the two tiny arm blocks performing their retire ops */
                            int32_t arm_bid[2];
                            int arm_bi[2] = {e0->block, e1->block};
                            int32_t arm_w[2] = {tw0, tw1};
                            for (int ai = 0; ai < 2; ai++) {
                                arm_bid[ai] = _PyMethodJit_NewBlock(ic->m, -1, 0);
                                if (arm_bid[ai] < 0) return -2;
                                MJBlockEmit abe;
                                _PyMethodJit_BeInit(&abe, ic->m, arm_bid[ai], ic->root_call_w,
                                                    MJ_FRAME_LIVE, NULL);
                                _PyJitRef saved_vs[MJ_INLINE_MAX_SLOTS];
                                memcpy(saved_vs, ic->vslot, sizeof(saved_vs));
                                _PyJitRef saved_fn = ic->callee_func;
                                inl_invalidate_ssa_cache(ic);
                                int ab = arm_bi[ai];
                                for (int k = 0; k < TPL_BLOCK(t, ab)->nops; k++) {
                                    const _PyTraceTplOp *aop = TPL_OP(t, TPL_BLOCK(t, ab)->ops + k);
                                    if (aop->code == _PyTRACE_TPL_RETIRE ||
                                        aop->code == _PyTRACE_TPL_HOME_CLEAR ||
                                        aop->code == _PyTRACE_TPL_HOME_TAKE ||
                                        aop->code == _PyTRACE_TPL_CLOSE) {
                                        iwc_expand_owned_home_op(&iwc, &abe, aop);
                                    }
                                }
                                memcpy(ic->vslot, saved_vs, sizeof(saved_vs));
                                ic->callee_func = saved_fn;
                                ic->m->blocks[arm_bid[ai]].term = MJ_TERM_JUMP;
                                ic->m->blocks[arm_bid[ai]].succ[0] = ic->word_bid[arm_w[ai]];
                            }
                            inl_block(be)->term = MJ_TERM_BRANCH;
                            inl_block(be)->cond = cond;
                            inl_block(be)->succ[0] = arm_bid[0];
                            inl_block(be)->succ[1] = arm_bid[1];
                            return -1;
                        }
                    }
                    ic->m->failed = 1;
                    return -2;
                }
                case _PyTRACE_TPL_MISS:
                    inl_block(be)->term = MJ_TERM_JUMP;
                    inl_block(be)->succ[0] = bail_miss;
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
                    if (owned && op->aux == _PyTRACE_TPL_EXIT_RAISE) {
                        const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                        uint32_t entry = (uint32_t)(a0->kind == _PyTRACE_TPLARG_CONST
                            ? iwc.consts[a0->index] : (int64_t)iwc.opd[a0->index]);
                        int32_t rb = inl_new_mat_block(ic, cw, entry, MJ_MAT_F_RAISE);
                        if (rb < 0) return -2;
                        inl_block(be)->term = MJ_TERM_JUMP;
                        inl_block(be)->succ[0] = rb;
                        return -1;
                    }
                    inl_block(be)->term = MJ_TERM_JUMP;
                    inl_block(be)->succ[0] = bail_interp;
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

/* ---- Mode 0 two-phase AttrWrite.Shape commit tail helpers -------------- */

static int
inl_guard_uncounted(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef v)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return 0;
    }
    _PyJitRef is_int = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_ExactInt, _PyJIT_REP_BOOL, v);
    _PyJitRef is_bool = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_ExactBool, _PyJIT_REP_BOOL, v);
    _PyJitRef is_none = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_ExactNone, _PyJIT_REP_BOOL, v);
    _PyJitRef u01 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, is_int, is_bool);
    _PyJitRef u012 = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or, _PyJIT_REP_I64, u01, is_none);
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
                                            u012, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    return _PyMethodJit_BeEmitGuard(be, ok, ic->fallback_bid);
}

static int
inl_guard_as_object(MJBlockEmit *be, _PyJitRef word, int32_t fallback_bid,
                    _PyJitRef *out_obj)
{
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                _PyJIT_REP_BOOL, word);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    *out_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                        _PyJIT_REP_PTR, word);
    return 0;
}

static int
inl_emit_attr_shape_guard(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef obj_word,
                          uint32_t tv, uint32_t shape, uint32_t offset,
                          _PyJitRef *out_slot_base, _PyJitRef *out_slot_val)
{
    _PyJitRef obj;
    if (inl_guard_as_object(be, obj_word, ic->fallback_bid, &obj) < 0) return -1;
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, obj, _PyJIT_FIELD_Object_type,
                                                  _PyJIT_REP_PTR, -1);
    _PyJitRef cur_tv = _PyMethodJit_BeLoadFieldCached(be, tp, _PyJIT_FIELD_Type_version,
                                                      _PyJIT_REP_I64, -1);
    _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                                               cur_tv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)tv));
    if (_PyMethodJit_BeEmitGuard(be, tv_ok, ic->fallback_bid) < 0) return -1;
    if (inl_emit_inline_shape_guard(be, obj, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)shape),
            ic->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef slot_base = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
        obj, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)offset));
    _PyJitRef cur_v = _PyMethodJit_BeLoadAtOff(be, slot_base, 0, _PyJIT_REP_WORD);
    _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                              _PyJIT_REP_BOOL, cur_v);
    if (_PyMethodJit_BeEmitGuard(be, pres, ic->fallback_bid) < 0) return -1;
    *out_slot_base = slot_base;
    *out_slot_val = cur_v;
    return ic->m->failed ? -1 : 0;
}

static int
inl_emit_attr_polyshape_guard(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef obj_word,
                              const _PyFbPolySnap *ps, _PyJitRef *out_slot_base)
{
    _PyJitRef obj;
    if (inl_guard_as_object(be, obj_word, ic->fallback_bid, &obj) < 0) return -1;
    _PyJitRef byte_off;
    if (inl_emit_poly_shape_probe(be, obj, ps, ic->fallback_bid,
                                  NULL, NULL, &byte_off) < 0) {
        return -1;
    }
    _PyJitRef slot_base = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj, byte_off);
    _PyJitRef cur_v = _PyMethodJit_BeLoadAtOff(be, slot_base, 0, _PyJIT_REP_WORD);
    _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                              _PyJIT_REP_BOOL, cur_v);
    if (_PyMethodJit_BeEmitGuard(be, pres, ic->fallback_bid) < 0) return -1;
    *out_slot_base = slot_base;
    return ic->m->failed ? -1 : 0;
}

/* ---- Caller commit / publish / operand retirement ---------------------- */

static int
inl_emit_caller_commit(MJMethod *m, uint32_t call_w, MJBlockEmit *be,
                       _PyJitRef ret_val,
                       const _PyJitRef *extra_closes, int nextra_closes,
                       int32_t next_bid)
{
    const _PyIRWord *head = &m->words[call_w];
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int fn_local = (head[0] & IR_F_LOCAL_B) != 0;

    _PyJitRef ret_owned = _PyMethodJit_BeDup(be, ret_val);
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
    _PyMethodJit_BeStoreHome(be, dst_slot, ret_owned);

    _PyJitRef closes[MJ_INLINE_MAX_ARGS + 2];
    int closed_slots[MJ_INLINE_MAX_ARGS + 2];
    int ncloses = 0;

    if (!fn_local && fn_slot != dst_slot) {
        closes[ncloses] = _PyMethodJit_BeLoadHome(be, fn_slot);
        closed_slots[ncloses++] = fn_slot;
        _PyMethodJit_BeStoreHome(be, fn_slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    }

    int nops = _PyIR_CallSlotOperands(head[0]);
    for (int oi = 0; oi < nops; oi++) {
        _PyIRWord ops = head[1 + oi / IR_OPERANDS_PER_WORD];
        int k = oi % IR_OPERANDS_PER_WORD;
        int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
        if ((ops & (IR_F_LOCAL_A << k)) != 0 || slot == dst_slot) continue;
        int dup = 0;
        for (int ci = 0; ci < ncloses; ci++) {
            if (closed_slots[ci] == slot) { dup = 1; break; }
        }
        if (dup) continue;
        closes[ncloses] = _PyMethodJit_BeLoadHome(be, slot);
        closed_slots[ncloses++] = slot;
        _PyMethodJit_BeStoreHome(be, slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    }

    for (int i = 0; i < nextra_closes; i++) _PyMethodJit_BeClose(be, extra_closes[i]);
    _PyMethodJit_BeClose(be, old_dst);
    for (int i = ncloses - 1; i >= 0; i--) _PyMethodJit_BeClose(be, closes[i]);

    inl_block(be)->term = MJ_TERM_JUMP;
    inl_block(be)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

/* Mode 1 (owned virtual frame) return epilogue: retire touched vslots + owned
 * func/bound method, deliver return value (or instance for Call.Init) into
 * caller's dst_slot, drain any queued finalizers, and jump to root_next_bid. */
static int
inl_emit_owned_return(MJInlineCtx *ic, MJBlockEmit *be, _PyJitRef rv,
                      int32_t root_next_bid)
{
    MJMethod *m = ic->m;
    const MJInlinePlan *plan = ic->plan;
    const _PyCodeExec *exec = plan->exec;
    int cfirst = (int)exec->const_first;
    int cend = cfirst + (int)exec->nconst;

    for (int s = 0; s < (int)plan->nslots; s++) {
        if ((s >= cfirst && s < cend) || !plan->vslot_touched[s]) {
            continue;
        }
        _PyJitRef sv = _PyMethodJit_BeLoadTpl(be, (uint16_t)ic->vslot_tpl[s], _PyJIT_REP_WORD);
        _PyMethodJit_BeCloseEx(be, sv, 1);
    }
    if (ic->mat_base_flags & MJ_MAT_F_FN_OWNED) {
        _PyJitRef fv = _PyMethodJit_BeLoadTpl(be, ic->vframe_tpl_base, _PyJIT_REP_WORD);
        _PyMethodJit_BeCloseEx(be, fv, 1);
    }
    if (ic->mat_base_flags & MJ_MAT_F_BOUND_OWNED) {
        _PyJitRef bv = _PyMethodJit_BeLoadTpl(be, (uint16_t)(ic->vframe_tpl_base + 1), _PyJIT_REP_WORD);
        _PyMethodJit_BeCloseEx(be, bv, 1);
    }

    int dst_slot = (int)ic->root_dst_slot;
    if (plan->call_kind == MJ_INL_INIT) {
        int fn_slot = (int)IR_B(m->words[ic->root_call_w]);
        _PyJitRef is_none = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_OwnerIsNone,
                                                     _PyJIT_REP_BOOL, rv);
        int32_t bad_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (bad_bid < 0) return -1;
        int16_t rv_err_slot = inl_alloc_tpl(ic);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)rv_err_slot, rv);
        if (_PyMethodJit_BeEmitGuard(be, is_none, bad_bid) < 0) return -1;

        MJBlockEmit ebe;
        _PyMethodJit_BeInit(&ebe, m, bad_bid, ic->root_call_w, MJ_FRAME_LIVE, NULL);
        _PyMethodJit_BePublishIp(&ebe);
        _PyJitRef bad_rv = _PyMethodJit_BeLoadTpl(&ebe, (uint16_t)rv_err_slot, _PyJIT_REP_WORD);
        _PyJitRef ea[1] = {bad_rv};
        (void)_PyMethodJit_BeEmitOp(&ebe, _PyJIT_OP_call_InitResultError,
                                    _PyJIT_REP_NONE, 0, 0, ea, 1);
        MJBlock *bb = &m->blocks[bad_bid];
        bb->term = MJ_TERM_EXIT_RAISE;
        bb->exit_word = ic->root_call_w;
        bb->raise_entry = ROP_POINT_Call_InitFailed;
        bb->raise_use_frame_ip = 0;

        _PyMethodJit_BeCloseEx(be, rv, 1);
        _PyJitRef inst = _PyMethodJit_BeLoadHome(be, fn_slot);
        _PyMethodJit_BeStoreHome(be, fn_slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, inst);
        _PyMethodJit_BeCloseEx(be, old_dst, 1);
    }
    else {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, rv);
        _PyMethodJit_BeCloseEx(be, old_dst, 1);
    }

    /* Single fast check for any deferred finalizers queued during the callee. */
    int32_t drain_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t interp_next = _PyMethodJit_GetInterpretBlock(m, ic->root_ret_w);
    if (drain_bid < 0 || interp_next < 0) return -1;
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef a_brk[1] = {tstate};
    _PyJitIns i_brk = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_eval_breaker, .imm = -1,
    };
    _PyJitRef brk = _PyMethodJit_BeEmit(be, &i_brk, a_brk);
    _PyJitRef pend = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        brk, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PY_FINALIZERS_PENDING_BIT));
    _PyJitRef quiet = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        pend, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, quiet, drain_bid) < 0) return -1;

    MJBlockEmit dbe;
    _PyMethodJit_BeInit(&dbe, m, drain_bid, ic->root_ret_w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&dbe);
    _PyJitRef da[1] = {_PyMethodJit_BeThread(&dbe)};
    (void)_PyMethodJit_BeEmitOp(&dbe, _PyJIT_OP_frame_DrainFinalizers,
                                _PyJIT_REP_NONE, 0, 0, da, 1);
    m->blocks[drain_bid].term = MJ_TERM_JUMP;
    m->blocks[drain_bid].succ[0] = interp_next;

    inl_block(be)->term = MJ_TERM_JUMP;
    inl_block(be)->succ[0] = root_next_bid;
    return m->failed ? -1 : 0;
}

/* ---- Entry guards (callable, version, defaults, instrumentation, space) */

static int
inl_emit_entry_guards(MJMethod *m, MJBlockEmit *be, const MJInlinePlan *plan,
                      _PyJitRef fn_word, int has_self, _PyJitRef self_word,
                      int32_t fallback_bid,
                      _PyJitRef *out_callee_func, _PyJitRef *out_receiver,
                      _PyJitRef *out_defaults, _PyJitRef *out_cls)
{
    *out_callee_func = _PyJIT_NO_REF;
    *out_receiver = _PyJIT_NO_REF;
    *out_defaults = _PyJIT_NO_REF;
    *out_cls = _PyJIT_NO_REF;

    if (plan->call_kind == MJ_INL_EXACT || plan->call_kind == MJ_INL_PLAN) {
        _PyJitRef fn_obj;
        if (inl_guard_as_object(be, fn_word, fallback_bid, &fn_obj) < 0) return -1;
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyJIT_FIELD_Object_type,
                                                      _PyJIT_REP_PTR, -1);
        _PyJitRef tp_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            tp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFunction_Type));
        if (_PyMethodJit_BeEmitGuard(be, tp_ok, fallback_bid) < 0) return -1;

        _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyJIT_FIELD_Function_version,
                                                       _PyJIT_REP_I64, -1);
        _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->func_version));
        if (_PyMethodJit_BeEmitGuard(be, ver_ok, fallback_bid) < 0) return -1;

        if (has_self) {
            _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                                      _PyJIT_REP_BOOL, self_word);
            _PyJitRef s_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
                pres, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, plan->self_present ? 1 : 0));
            if (_PyMethodJit_BeEmitGuard(be, s_ok, fallback_bid) < 0) return -1;
        }
        if (plan->ndefaults > 0) {
            _PyJitRef defs = _PyMethodJit_BeLoadAtOff(
                be, fn_obj, (int64_t)offsetof(PyFunctionObject, func_defaults), _PyJIT_REP_PTR);
            _PyJitRef d_nn = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
                defs, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
            if (_PyMethodJit_BeEmitGuard(be, d_nn, fallback_bid) < 0) return -1;
            _PyJitRef dsz = _PyMethodJit_BeLoadFieldCached(
                be, defs, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
            _PyJitRef d_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                dsz, _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, (int64_t)plan->snap_def_len));
            if (_PyMethodJit_BeEmitGuard(be, d_ok, fallback_bid) < 0) return -1;
            *out_defaults = defs;
        }
        *out_callee_func = fn_obj;
    }
    else if (plan->call_kind == MJ_INL_BOUND) {
        if (has_self) {
            _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                                      _PyJIT_REP_BOOL, self_word);
            _PyJitRef absent = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
                pres, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
            if (_PyMethodJit_BeEmitGuard(be, absent, fallback_bid) < 0) return -1;
        }
        _PyJitRef m_obj;
        if (inl_guard_as_object(be, fn_word, fallback_bid, &m_obj) < 0) return -1;
        _PyJitRef mtp = _PyMethodJit_BeLoadFieldCached(be, m_obj, _PyJIT_FIELD_Object_type,
                                                       _PyJIT_REP_PTR, -1);
        _PyJitRef mtp_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            mtp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyMethod_Type));
        if (_PyMethodJit_BeEmitGuard(be, mtp_ok, fallback_bid) < 0) return -1;
        _PyJitRef wrefs = _PyMethodJit_BeLoadFieldCached(be, m_obj, _PyJIT_FIELD_Method_weakrefs,
                                                         _PyJIT_REP_PTR, -1);
        _PyJitRef no_wr = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                                                   wrefs, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
        if (_PyMethodJit_BeEmitGuard(be, no_wr, fallback_bid) < 0) return -1;
        _PyJitRef fn_obj = _PyMethodJit_BeLoadFieldCached(be, m_obj, _PyJIT_FIELD_Method_func,
                                                          _PyJIT_REP_PTR, -1);
        _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyJIT_FIELD_Object_type,
                                                       _PyJIT_REP_PTR, -1);
        _PyJitRef ftp_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ftp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFunction_Type));
        if (_PyMethodJit_BeEmitGuard(be, ftp_ok, fallback_bid) < 0) return -1;
        _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyJIT_FIELD_Function_version,
                                                       _PyJIT_REP_I64, -1);
        _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->func_version));
        if (_PyMethodJit_BeEmitGuard(be, ver_ok, fallback_bid) < 0) return -1;
        *out_callee_func = fn_obj;
        *out_receiver = _PyMethodJit_BeLoadFieldCached(be, m_obj, _PyJIT_FIELD_Method_self,
                                                       _PyJIT_REP_WORD, -1);
    }
    else {
        /* MJ_INL_INIT */
        if (has_self) {
            _PyJitRef pres = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_Present,
                                                      _PyJIT_REP_BOOL, self_word);
            _PyJitRef absent = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
                pres, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
            if (_PyMethodJit_BeEmitGuard(be, absent, fallback_bid) < 0) return -1;
        }
        _PyJitRef cls_obj;
        if (inl_guard_as_object(be, fn_word, fallback_bid, &cls_obj) < 0) return -1;
        _PyJitRef ctp = _PyMethodJit_BeLoadFieldCached(be, cls_obj, _PyJIT_FIELD_Object_type,
                                                       _PyJIT_REP_PTR, -1);
        _PyJitRef is_type = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ctp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
        if (_PyMethodJit_BeEmitGuard(be, is_type, fallback_bid) < 0) return -1;
        _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(be, cls_obj, _PyJIT_FIELD_Type_version,
                                                      _PyJIT_REP_I64, -1);
        _PyJitRef tv_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            tv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->type_version));
        if (_PyMethodJit_BeEmitGuard(be, tv_ok, fallback_bid) < 0) return -1;
        _PyJitRef fn_obj = _PyMethodJit_BeLoadFieldCached(be, cls_obj, _PyJIT_FIELD_HeapType_init,
                                                          _PyJIT_REP_PTR, -1);
        _PyJitRef fn_nn = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            fn_obj, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
        if (_PyMethodJit_BeEmitGuard(be, fn_nn, fallback_bid) < 0) return -1;
        _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(be, fn_obj, _PyJIT_FIELD_Function_version,
                                                       _PyJIT_REP_I64, -1);
        _PyJitRef ver_ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ver, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->func_version));
        if (_PyMethodJit_BeEmitGuard(be, ver_ok, fallback_bid) < 0) return -1;
        *out_callee_func = fn_obj;
        *out_cls = cls_obj;
    }

    /* Monitoring / eval-breaker guard */
    static_assert(sizeof(((PyCodeObject *)0)->_co_instrumentation_version) == sizeof(int64_t),
                  "_co_instrumentation_version must be 64-bit");
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef ccode = _PyMethodJit_BeLoadFieldCached(be, *out_callee_func,
                                                     _PyJIT_FIELD_Function_code,
                                                     _PyJIT_REP_PTR, -1);
    _PyJitRef cver = _PyMethodJit_BeLoadAtOff(
        be, ccode, (int64_t)offsetof(PyCodeObject, _co_instrumentation_version),
        _PyJIT_REP_I64);
    _PyJitRef a_brk[1] = {tstate};
    _PyJitIns i_brk = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_eval_breaker, .imm = -1,
    };
    _PyJitRef brk = _PyMethodJit_BeEmit(be, &i_brk, a_brk);
    _PyJitRef mon_ok = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, brk, cver);
    if (_PyMethodJit_BeEmitGuard(be, mon_ok, fallback_bid) < 0) return -1;

    return m->failed ? -1 : 0;
}

static int
inl_emit_depth_and_space_guards(MJBlockEmit *be, const MJInlinePlan *plan,
                                int32_t fallback_bid)
{
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef depth = _PyMethodJit_BeLoadFieldCached(be, frame, _PyJIT_FIELD_Frame_depth,
                                                     _PyJIT_REP_I64, -1);
    _PyJitRef a_soft[1] = {tstate};
    _PyJitIns i_soft = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_depth_soft, .imm = -1,
    };
    _PyJitRef soft = _PyMethodJit_BeEmit(be, &i_soft, a_soft);
    _PyJitRef need_depth = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Add, _PyJIT_REP_I64,
        depth, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)plan->max_depth_used));
    _PyJitRef depth_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL, need_depth, soft);
    if (_PyMethodJit_BeEmitGuard(be, depth_ok, fallback_bid) < 0) return -1;

    if (plan->use_owned) {
        _PyJitRef a_ts[1] = {tstate};
        _PyJitIns i_top = {
            .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_PTR, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Thread_datastack_top, .imm = -1,
        };
        _PyJitIns i_lim = {
            .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_PTR, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Thread_datastack_limit, .imm = -1,
        };
        _PyJitRef top = _PyMethodJit_BeEmit(be, &i_top, a_ts);
        _PyJitRef lim = _PyMethodJit_BeEmit(be, &i_lim, a_ts);
        int64_t need_bytes = (int64_t)((size_t)(plan->nslots + FRAME_SPECIALS_SIZE) * sizeof(PyObject *));
        _PyJitRef end = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
            top, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, need_bytes));
        _PyJitRef fits = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL, end, lim);
        if (_PyMethodJit_BeEmitGuard(be, fits, fallback_bid) < 0) return -1;
    }
    return be->m->failed ? -1 : 0;
}

/* ---- Callee body expander (Mode 0 & Mode 1) ---------------------------- */

static int inl_expand_nested_call(MJInlineCtx *outer_ic, MJBlockEmit *be, uint32_t cw);

static int
inl_emit_commit_tail(MJInlineCtx *ic, MJBlockEmit *pbe,
                     uint32_t root_call_w, int32_t root_next_bid)
{
    const MJInlinePlan *plan = ic->plan;
    assert(ic->depth == 0 && !plan->use_owned);
    _PyJitRef wr_sbase[MJ_INLINE_MAX_WRITES];
    _PyJitRef wr_old_pre[MJ_INLINE_MAX_WRITES];
    _PyJitRef wr_val[MJ_INLINE_MAX_WRITES];
    for (int wi = 0; wi < plan->nwrites; wi++) {
        const MJInlineWrite *wr = &plan->writes[wi];
        _PyJitRef ow = inl_read_vslot(ic, pbe, wr->obj_slot);
        wr_val[wi] = inl_read_vslot(ic, pbe, wr->val_slot);
        _PyJitRef vpres = _PyMethodJit_BeEmitUnary(pbe, _PyJIT_OP_val_Present,
                                                   _PyJIT_REP_BOOL, wr_val[wi]);
        if (_PyMethodJit_BeEmitGuard(pbe, vpres, ic->fallback_bid) < 0) return -1;
        if (inl_emit_attr_shape_guard(ic, pbe, ow, wr->type_version,
                                      wr->shape, wr->offset,
                                      &wr_sbase[wi], &wr_old_pre[wi]) < 0) return -1;
        if (plan->trailing_get_w >= 0 && inl_guard_uncounted(ic, pbe, wr_old_pre[wi]) < 0) {
            return -1;
        }
    }
    _PyJitRef tg_sbase = _PyJIT_NO_REF, tg_pre = _PyJIT_NO_REF;
    if (plan->trailing_get_w >= 0) {
        _PyJitRef tow = inl_read_vslot(ic, pbe, plan->trailing_obj);
        int rc = plan->trailing_is_poly
            ? inl_emit_attr_polyshape_guard(ic, pbe, tow, &plan->trailing_poly, &tg_sbase)
            : inl_emit_attr_shape_guard(ic, pbe, tow, plan->trailing_tv,
                                        plan->trailing_shape, plan->trailing_offset,
                                        &tg_sbase, &tg_pre);
        if (rc < 0) return -1;
    }
    _PyJitRef old_to_close[MJ_INLINE_MAX_WRITES];
    for (int wi = 0; wi < plan->nwrites; wi++) {
        _PyJitRef nv = _PyMethodJit_BeDup(pbe, wr_val[wi]);
        old_to_close[wi] = _PyMethodJit_BeLoadAtOff(pbe, wr_sbase[wi], 0, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreAtOff(pbe, wr_sbase[wi], 0, nv);
    }
    if (plan->trailing_get_w >= 0) {
        _PyJitRef tv = _PyMethodJit_BeLoadAtOff(pbe, tg_sbase, 0, _PyJIT_REP_WORD);
        inl_write_vslot(ic, pbe, plan->trailing_dst, tv);
    }
    _PyJitRef ret_v = inl_read_vslot(ic, pbe, plan->commit_ret_slot);
    return inl_emit_caller_commit(ic->m, root_call_w, pbe, ret_v,
                                  old_to_close, plan->nwrites, root_next_bid);
}

static int
inl_expand_body(MJInlineCtx *ic, MJBlockEmit *be,
                uint32_t root_call_w, int32_t root_next_bid)
{
    const MJInlinePlan *plan = ic->plan;
    MJMethod *m = ic->m;

    for (uint32_t cw = 0; cw < plan->exec->nwords; cw++) {
        ic->word_bid[cw] = -1;
        ic->mat_resume_bid[cw] = -1;
        ic->mat_miss_bid[cw] = -1;
    }
    ic->word_bid[plan->start_w] = be->bid;
    for (uint32_t cw = plan->start_w + 1; cw < plan->exec->nwords; cw++) {
        if (!plan->reach[cw] || !plan->leader[cw]) continue;
        if (plan->commit_start_w >= 0 && (int32_t)cw > plan->commit_start_w) continue;
        if (plan->mat_only[cw]) {
            int32_t mb = inl_get_mat_resume(ic, cw, 0);
            if (mb < 0) return -1;
            ic->word_bid[cw] = mb;
        }
        else {
            int32_t bid = _PyMethodJit_NewBlock(m, -1, 0);
            if (bid < 0) return -1;
            ic->word_bid[cw] = bid;
        }
    }

    MJEbbState *local_ebb = _PyJitZone_Alloc(&m->zone, sizeof(*local_ebb));
    if (local_ebb == NULL) { m->failed = 1; return -1; }

    for (uint32_t lw = plan->start_w; lw < plan->exec->nwords; lw++) {
        if (!plan->reach[lw] || !plan->leader[lw] || plan->mat_only[lw] ||
            (plan->commit_start_w >= 0 && (int32_t)lw > plan->commit_start_w)) {
            continue;
        }
        MJBlockEmit cur_be;
        MJBlockEmit *pbe;
        if (lw == plan->start_w) {
            pbe = be;
        }
        else {
            _PyMethodJit_BeInit(&cur_be, m, ic->word_bid[lw], be->py_word,
                                MJ_FRAME_LIVE, local_ebb);
            pbe = &cur_be;
            inl_invalidate_ssa_cache(ic);
        }

        uint32_t cw = lw;
        while (cw < plan->exec->nwords && !m->failed) {
            if (plan->mat_only[cw]) {
                inl_block(pbe)->term = MJ_TERM_JUMP;
                inl_block(pbe)->succ[0] = ic->word_bid[cw];
                break;
            }
            if (plan->commit_start_w >= 0 && (int32_t)cw == plan->commit_start_w) {
                if (inl_emit_commit_tail(ic, pbe, root_call_w, root_next_bid) < 0) return -1;
                break;
            }
            if (plan->eff_handler[cw] == ROP_HANDLER_Return_Empty) {
                _PyIRWord rw = plan->exec->words[cw];
                int rslot = (int)IR_A(rw);
                _PyJitRef rv = inl_read_vslot(ic, pbe, rslot);
                if (plan->use_owned) {
                    if ((rw & IR_F_LOCAL_A) != 0) {
                        rv = _PyMethodJit_BeDup(pbe, rv);
                    }
                    else {
                        inl_write_vslot(ic, pbe, rslot,
                                        _PyMethodJit_BeConst(pbe, _PyJIT_REP_WORD, 0));
                    }
                }
                if (ic->merge_bid >= 0) {
                    _PyMethodJit_BeStoreTpl(pbe, (uint16_t)ic->ret_tpl_slot, rv);
                    inl_block(pbe)->term = MJ_TERM_JUMP;
                    inl_block(pbe)->succ[0] = ic->merge_bid;
                }
                else if (plan->use_owned) {
                    if (inl_emit_owned_return(ic, pbe, rv, root_next_bid) < 0) return -1;
                }
                else if (ic->depth == 0) {
                    if (inl_emit_caller_commit(m, root_call_w, pbe, rv, NULL, 0,
                                               root_next_bid) < 0) return -1;
                }
                else {
                    ic->single_ret_val = rv;
                    ic->single_ret_set = 1;
                }
                break;
            }
            if (plan->is_nested_call[cw]) {
                int32_t old_bid = pbe->bid;
                if (inl_expand_nested_call(ic, pbe, cw) < 0) return -1;
                if (pbe->bid != old_bid) {
                    inl_invalidate_ssa_cache(ic);
                    int dst_s = (int)IR_A(plan->exec->words[cw]);
                    if (dst_s < (int)plan->nslots && ic->vslot_tpl[dst_s] >= 0) {
                        ic->vslot[dst_s] = _PyMethodJit_BeLoadTpl(
                            pbe, (uint16_t)ic->vslot_tpl[dst_s], _PyJIT_REP_WORD);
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
            int32_t next_cw = inl_expand_word(ic, pbe, cw);
            if (next_cw == -2) return -1;
            if (next_cw < 0) break;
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
                        outer_ic->ancestors, &nested) || nested.use_owned) {
        outer_ic->m->failed = 1;
        return -1;
    }

    const _PyIRWord *head = &outer_exec->words[cw];
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int has_self = _PyIR_CallHasSelf(head[0]);
    _PyJitRef fn_word = inl_read_vslot(outer_ic, be, fn_slot);
    _PyJitRef self_word = has_self
        ? inl_read_vslot(outer_ic, be, _PyIR_CallOperand(head, 0))
        : _PyJIT_NO_REF;

    int32_t nested_fb = outer_ic->plan->use_owned
        ? inl_get_mat_resume(outer_ic, cw, 1)
        : outer_ic->fallback_bid;
    if (nested_fb < 0) return -1;

    _PyJitRef cfunc = _PyJIT_NO_REF, receiver = _PyJIT_NO_REF;
    _PyJitRef dummy_defs = _PyJIT_NO_REF, dummy_cls = _PyJIT_NO_REF;
    if (inl_emit_entry_guards(outer_ic->m, be, &nested, fn_word, has_self, self_word,
                              nested_fb, &cfunc, &receiver,
                              &dummy_defs, &dummy_cls) < 0) {
        return -1;
    }

    MJInlineCtx nic;
    memset(&nic, 0, sizeof(nic));
    nic.m = outer_ic->m;
    nic.plan = &nested;
    nic.depth = outer_ic->depth + 1;
    nic.fallback_bid = nested_fb;
    nic.next_tpl_slot = outer_ic->next_tpl_slot;
    nic.single_ret_val = _PyJIT_NO_REF;

    const _PyCodeExec *anc[MJ_INLINE_MAX_DEPTH + 1];
    for (int i = 0; i <= outer_ic->depth + 1; i++) anc[i] = outer_ic->ancestors[i];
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

    _PyJitRef zero_w = _PyJIT_NO_REF;
    for (int s = 0; s < (int)nested.nslots; s++) {
        nic.vslot[s] = _PyJIT_NO_REF;
        nic.vslot_tpl[s] = need_merge ? inl_alloc_tpl(&nic) : -1;
    }
    int dst_arg = 0;
    if (nested.call_kind == MJ_INL_BOUND) {
        inl_write_vslot(&nic, be, 0, receiver);
        dst_arg = 1;
    }
    int n_opd = nested.argc - dst_arg;
    for (int ai = 0; ai < n_opd; ai++) {
        int oslot = _PyIR_CallOperand(head, (int)nested.first_arg + ai);
        inl_write_vslot(&nic, be, dst_arg + ai, inl_read_vslot(outer_ic, be, oslot));
    }
    if (need_merge) {
        for (int s = nested.argc; s < (int)nested.nslots; s++) {
            if (s >= (int)nested.exec->const_first &&
                s < (int)(nested.exec->const_first + nested.exec->nconst)) continue;
            if (zero_w == _PyJIT_NO_REF) zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)nic.vslot_tpl[s], zero_w);
        }
    }
    if (inl_expand_body(&nic, be, 0, -1) < 0) return -1;

    _PyJitRef ret_v;
    if (need_merge) {
        MJEbbState *ebb = be->ebb;
        _PyMethodJit_BeInit(be, outer_ic->m, nic.merge_bid, be->py_word, MJ_FRAME_LIVE, ebb);
        inl_invalidate_ssa_cache(outer_ic);
        ret_v = _PyMethodJit_BeLoadTpl(be, (uint16_t)nic.ret_tpl_slot, _PyJIT_REP_WORD);
    }
    else {
        if (!nic.single_ret_set) { outer_ic->m->failed = 1; return -1; }
        ret_v = nic.single_ret_val;
    }
    if (outer_ic->plan->use_owned) {
        /* Mode 1 outer callee: dup borrowed result before retiring any temp args/fn! */
        _PyJitRef ret_owned = _PyMethodJit_BeDup(be, ret_v);
        _PyJitRef old_dst = inl_read_vslot(outer_ic, be, dst_slot);
        inl_write_vslot(outer_ic, be, dst_slot, ret_owned);

        _PyJitRef closes[MJ_INLINE_MAX_ARGS + 2];
        int closed_slots[MJ_INLINE_MAX_ARGS + 2];
        int ncloses = 0;
        _PyJitRef zero_w = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        if ((head[0] & IR_F_LOCAL_B) == 0 && fn_slot != dst_slot) {
            closes[ncloses] = inl_read_vslot(outer_ic, be, fn_slot);
            closed_slots[ncloses++] = fn_slot;
            inl_write_vslot(outer_ic, be, fn_slot, zero_w);
        }
        int total_opds = (int)IR_C(head[0]);
        for (int oi = 0; oi < total_opds; oi++) {
            _PyIRWord ops = head[1 + oi / IR_OPERANDS_PER_WORD];
            int k = oi % IR_OPERANDS_PER_WORD;
            if ((ops & (IR_F_LOCAL_A << k)) != 0) continue;
            int sl = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
            if (sl == dst_slot) continue;
            int dup = 0;
            for (int ci = 0; ci < ncloses; ci++) {
                if (closed_slots[ci] == sl) { dup = 1; break; }
            }
            if (dup) continue;
            closes[ncloses] = inl_read_vslot(outer_ic, be, sl);
            closed_slots[ncloses++] = sl;
            inl_write_vslot(outer_ic, be, sl, zero_w);
        }
        _PyMethodJit_BeCloseEx(be, old_dst, 1);
        for (int ci = ncloses - 1; ci >= 0; ci--) {
            _PyMethodJit_BeCloseEx(be, closes[ci], 1);
        }
    }
    else if (dst_slot < (int)outer_ic->plan->nslots) {
        inl_write_vslot(outer_ic, be, dst_slot, ret_v);
    }
    return outer_ic->m->failed ? -1 : 0;
}

/* ---- Emit one analyzed call arm (Mode 0 or Mode 1) --------------------- */

static int
inl_emit_call_arm(MJMethod *m, uint32_t w, MJInlinePlan *plan,
                  MJBlockEmit *ebb_be, int32_t fallback_bid, int32_t next_bid,
                  const _PyCodeExec *const *ancestors)
{
    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    const _PyIRWord *head = &m->words[w];
    int dst_slot = (int)IR_A(head[0]);
    int fn_slot = (int)IR_B(head[0]);
    int fn_local = (head[0] & IR_F_LOCAL_B) != 0;
    int has_self = _PyIR_CallHasSelf(head[0]);
    _PyJitRef fn_word = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
    _PyJitRef self_word = has_self
        ? _PyMethodJit_BeLoadHome(ebb_be, _PyIR_CallOperand(head, 0))
        : _PyJIT_NO_REF;

    _PyJitRef cfunc = _PyJIT_NO_REF, receiver = _PyJIT_NO_REF;
    _PyJitRef defs_ptr = _PyJIT_NO_REF, cls_ptr = _PyJIT_NO_REF;
    if (inl_emit_entry_guards(m, ebb_be, plan, fn_word, has_self, self_word,
                              fallback_bid, &cfunc, &receiver,
                              &defs_ptr, &cls_ptr) < 0) {
        return -1;
    }
    if (inl_emit_depth_and_space_guards(ebb_be, plan, fallback_bid) < 0) {
        return -1;
    }

    uint16_t next_tpl = 0;
    MJInlineCtx ic;
    memset(&ic, 0, sizeof(ic));
    ic.m = m;
    ic.plan = plan;
    ic.depth = 0;
    ic.root_call_w = w;
    ic.root_ret_w = w + call_wlen;
    ic.root_dst_slot = (uint16_t)dst_slot;
    ic.fallback_bid = fallback_bid;
    ic.next_tpl_slot = &next_tpl;
    ic.ancestors = ancestors;
    ic.single_ret_val = _PyJIT_NO_REF;

    if (!plan->use_owned) {
        /* Mode 0: pure / two-phase commit (borrowed virtual slots) */
        int need_merge = (plan->nreturns > 1);
        ic.merge_bid = need_merge ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
        if (need_merge && ic.merge_bid < 0) return -1;
        ic.ret_tpl_slot = need_merge ? inl_alloc_tpl(&ic) : -1;
        ic.func_tpl_slot = plan->has_branches ? inl_alloc_tpl(&ic) : -1;
        if (ic.func_tpl_slot >= 0) {
            _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.func_tpl_slot, cfunc);
        }
        ic.callee_func = cfunc;
        for (int s = 0; s < (int)plan->nslots; s++) {
            ic.vslot[s] = _PyJIT_NO_REF;
            ic.vslot_tpl[s] = plan->has_branches ? inl_alloc_tpl(&ic) : -1;
        }
        int dst_arg = 0;
        if (plan->call_kind == MJ_INL_BOUND) {
            inl_write_vslot(&ic, ebb_be, 0, receiver);
            dst_arg = 1;
        }
        int n_opd = (int)plan->filled_args - dst_arg;
        for (int ai = 0; ai < n_opd; ai++) {
            int oslot = _PyIR_CallOperand(head, (int)plan->first_arg + ai);
            inl_write_vslot(&ic, ebb_be, dst_arg + ai, _PyMethodJit_BeLoadHome(ebb_be, oslot));
        }
        for (int di = 0; di < (int)plan->ndefaults; di++) {
            int def_idx = (int)plan->snap_def_len - (int)plan->ndefaults + di;
            int64_t off = (int64_t)offsetof(PyTupleObject, ob_item) +
                          (int64_t)def_idx * (int64_t)sizeof(PyValue);
            inl_write_vslot(&ic, ebb_be, (int)plan->filled_args + di,
                            _PyMethodJit_BeLoadAtOff(ebb_be, defs_ptr, off, _PyJIT_REP_WORD));
        }
        if (plan->has_branches) {
            _PyJitRef zero_w = _PyJIT_NO_REF;
            for (int s = plan->argc; s < (int)plan->nslots; s++) {
                if (s >= (int)plan->exec->const_first &&
                    s < (int)(plan->exec->const_first + plan->exec->nconst)) continue;
                if (zero_w == _PyJIT_NO_REF) zero_w = _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0);
                _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.vslot_tpl[s], zero_w);
            }
        }
        if (inl_expand_body(&ic, ebb_be, w, next_bid) < 0) return -1;
        if (need_merge) {
            MJEbbState *ebb = ebb_be->ebb;
            _PyMethodJit_BeInit(ebb_be, m, ic.merge_bid, w, MJ_FRAME_LIVE, ebb);
            _PyJitRef rv = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)ic.ret_tpl_slot, _PyJIT_REP_WORD);
            if (inl_emit_caller_commit(m, w, ebb_be, rv, NULL, 0, next_bid) < 0) return -1;
        }
        return m->failed ? -1 : 0;
    }

    /* Mode 1: Owned virtual frame + lazy materialization!
     * Reserve contiguous tpl_slots: [func, bound_method, vslot[0..nslots-1]]. */
    ic.vframe_tpl_base = next_tpl;
    ic.func_tpl_slot = inl_alloc_tpl(&ic);
    int16_t bound_tpl_slot = inl_alloc_tpl(&ic);
    for (int s = 0; s < (int)plan->nslots; s++) {
        ic.vslot[s] = _PyJIT_NO_REF;
        ic.vslot_tpl[s] = inl_alloc_tpl(&ic);
    }

    _PyJitRef init_self = _PyJIT_NO_REF;
    if (plan->call_kind == MJ_INL_INIT) {
        /* Allocate instance BEFORE mutating caller homes (on OOM -> InitFailed). */
        int32_t post_alloc = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (post_alloc < 0 || err_bid < 0) return -1;
        int16_t self_slot = inl_alloc_tpl(&ic);
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.func_tpl_slot, cfunc);
        _PyMethodJit_BePublishIp(ebb_be);
        MJBlock *ab = inl_block(ebb_be);
        ab->term = MJ_TERM_ALLOC_INIT;
        ab->helper_word = w;
        ab->helper_child = cls_ptr;
        ab->succ[0] = post_alloc;
        ab->succ[1] = err_bid;
        ab->payload_slot[0] = self_slot;

        m->blocks[err_bid].term = MJ_TERM_EXIT_RAISE;
        m->blocks[err_bid].exit_word = w;
        m->blocks[err_bid].raise_entry = ROP_POINT_Call_InitFailed;
        m->blocks[err_bid].raise_use_frame_ip = 0;

        MJEbbState *ebb = ebb_be->ebb;
        _PyMethodJit_BeInit(ebb_be, m, post_alloc, w, MJ_FRAME_IP_PUBLISHED, ebb);
        init_self = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)self_slot, _PyJIT_REP_WORD);
        _PyJitRef cfunc_raw = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)ic.func_tpl_slot, _PyJIT_REP_WORD);
        /* Dup init_func (owned) and replace caller's class slot with dup(instance). */
        _PyJitRef cfunc_w = _PyMethodJit_BeDup(ebb_be, cfunc_raw);
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.func_tpl_slot, cfunc_w);
        cfunc = _PyMethodJit_BeEmitUnary(ebb_be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cfunc_w);
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)bound_tpl_slot,
                                _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0));
        _PyJitRef old_cls = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
        _PyJitRef inst_dup = _PyMethodJit_BeDup(ebb_be, init_self);
        _PyMethodJit_BeStoreHome(ebb_be, fn_slot, inst_dup);
        _PyMethodJit_BeCloseEx(ebb_be, old_cls, 1);
        ic.mat_base_flags = MJ_MAT_F_IS_INIT | MJ_MAT_F_FN_OWNED;
        ic.callee_func = cfunc;
    }
    else if (plan->call_kind == MJ_INL_BOUND) {
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.func_tpl_slot, cfunc);
        if (!fn_local) {
            _PyJitRef bm = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
            _PyMethodJit_BeStoreHome(ebb_be, fn_slot, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0));
            _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)bound_tpl_slot, bm);
            ic.mat_base_flags = MJ_MAT_F_BOUND_OWNED;
        }
        else {
            _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)bound_tpl_slot,
                                    _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0));
        }
        ic.callee_func = cfunc;
    }
    else {
        /* Call.Exact / Call.PyGeneral */
        if (!fn_local) {
            _PyJitRef fn_own = _PyMethodJit_BeLoadHome(ebb_be, fn_slot);
            _PyMethodJit_BeStoreHome(ebb_be, fn_slot, _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0));
            _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.func_tpl_slot, fn_own);
            ic.mat_base_flags = MJ_MAT_F_FN_OWNED;
        }
        else {
            _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.func_tpl_slot, cfunc);
        }
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)bound_tpl_slot,
                                _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0));
        ic.callee_func = cfunc;
    }

    /* Bind owned arguments into vslot[0..argc-1] and zero remaining non-const vslots. */
    _PyJitRef zero_w = _PyMethodJit_BeConst(ebb_be, _PyJIT_REP_WORD, 0);
    int dst_arg = 0;
    if (plan->call_kind == MJ_INL_BOUND) {
        inl_write_vslot(&ic, ebb_be, 0, _PyMethodJit_BeDup(ebb_be, receiver));
        dst_arg = 1;
    }
    else if (plan->call_kind == MJ_INL_INIT) {
        inl_write_vslot(&ic, ebb_be, 0, init_self);
        dst_arg = 1;
    }
    int n_opd = (int)plan->filled_args - dst_arg;
    for (int ai = 0; ai < n_opd; ai++) {
        int oi = (int)plan->first_arg + ai;
        _PyIRWord ops = head[1 + oi / IR_OPERANDS_PER_WORD];
        int k = oi % IR_OPERANDS_PER_WORD;
        int oslot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
        int is_local = (ops & (IR_F_LOCAL_A << k)) != 0;
        _PyJitRef av = _PyMethodJit_BeLoadHome(ebb_be, oslot);
        if (is_local) {
            av = _PyMethodJit_BeDup(ebb_be, av);
        }
        else {
            _PyMethodJit_BeStoreHome(ebb_be, oslot, zero_w);
        }
        inl_write_vslot(&ic, ebb_be, dst_arg + ai, av);
    }
    for (int di = 0; di < (int)plan->ndefaults; di++) {
        int def_idx = (int)plan->snap_def_len - (int)plan->ndefaults + di;
        int64_t off = (int64_t)offsetof(PyTupleObject, ob_item) +
                      (int64_t)def_idx * (int64_t)sizeof(PyValue);
        _PyJitRef dv = _PyMethodJit_BeLoadAtOff(ebb_be, defs_ptr, off, _PyJIT_REP_WORD);
        inl_write_vslot(&ic, ebb_be, (int)plan->filled_args + di, _PyMethodJit_BeDup(ebb_be, dv));
    }
    for (int s = plan->argc; s < (int)plan->nslots; s++) {
        if (s >= (int)plan->exec->const_first &&
            s < (int)(plan->exec->const_first + plan->exec->nconst)) continue;
        _PyMethodJit_BeStoreTpl(ebb_be, (uint16_t)ic.vslot_tpl[s], zero_w);
    }

    int need_merge = (plan->nreturns > 1);
    ic.merge_bid = need_merge ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
    if (need_merge && ic.merge_bid < 0) return -1;
    ic.ret_tpl_slot = need_merge ? inl_alloc_tpl(&ic) : -1;

    if (inl_expand_body(&ic, ebb_be, w, next_bid) < 0) return -1;
    if (need_merge) {
        MJEbbState *ebb = ebb_be->ebb;
        _PyMethodJit_BeInit(ebb_be, m, ic.merge_bid, w, MJ_FRAME_LIVE, ebb);
        _PyJitRef rv = _PyMethodJit_BeLoadTpl(ebb_be, (uint16_t)ic.ret_tpl_slot, _PyJIT_REP_WORD);
        if (inl_emit_owned_return(&ic, ebb_be, rv, next_bid) < 0) return -1;
    }
    return m->failed ? -1 : 0;
}

/* ---- Public entry points called from method_expand.c / method_special.c */

int
_PyMethodJit_TryInlineCall(MJMethod *m, uint32_t w, int handler, MJBlockEmit *ebb_be)
{
    if (handler != ROP_HANDLER_Call_Exact &&
        handler != ROP_HANDLER_Call_BoundExact &&
        handler != ROP_HANDLER_Call_Init &&
        handler != ROP_HANDLER_Call_PyGeneral) {
        return 0;
    }
    if (m->nblocks >= MJ_INLINE_MAX_CALLER_BLKS ||
        m->inline_words_used >= MJ_INLINE_CALLER_BUDGET ||
        inl_block(ebb_be)->nguards >= MJ_MAX_BLOCK_GUARDS - 32) {
        return 0;
    }

    const _PyCodeExec *ancestors[MJ_INLINE_MAX_DEPTH + 1] = { m->exec, NULL, NULL };
    MJInlinePlan plan;
    if (!analyze_callee(m->words, w, handler, 0, ancestors, &plan)) {
        return 0;
    }
    if (m->inline_words_used + plan.exec->nwords > MJ_INLINE_CALLER_BUDGET) {
        return 0;
    }

    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + call_wlen);
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (next_bid < 0 || fallback_bid < 0) return -1;
    if (_PyMethodJit_ExpandTemplateWord(m, w, handler, fallback_bid, 1, -1,
                                        NULL, UINT32_MAX, NULL) < 0) {
        return -1;
    }

    if (inl_emit_call_arm(m, w, &plan, ebb_be, fallback_bid, next_bid, ancestors) < 0) {
        return -1;
    }
    m->inline_words_used += plan.exec->nwords;

    JIT_LOG(_PyInterpreterState_GET(), _PyJIT_LOG_METHOD_INLINE, m->code,
            "[method-jit:inline] %C w%u -> %C (%u words, owned=%u, kind=%u, branches=%u, writes=%u, depth=%u)\n",
            m->code, w, plan.code,
            plan.exec->nwords, (unsigned)plan.use_owned, (unsigned)plan.call_kind,
            (unsigned)plan.has_branches, (unsigned)plan.nwrites,
            (unsigned)plan.max_depth_used);

    return m->failed ? -1 : 1;
}

int
_PyMethodJit_TryInlineCallPoly(MJMethod *m, uint32_t w)
{
    if (m->nblocks >= MJ_INLINE_MAX_CALLER_BLKS ||
        m->inline_words_used >= MJ_INLINE_CALLER_BUDGET) {
        return 0;
    }
    _PyIRWord head = m->words[w];
    uint32_t fb_idx = IR_D(head);
    if (fb_idx == IR_FB_SHARED) return 0;
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL || fh->poly == 0) return 0;

    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(m->words), fh);
    if (poly == NULL) return 0;

    const _PyCodeExec *ancestors[MJ_INLINE_MAX_DEPTH + 1] = { m->exec, NULL, NULL };
    MJInlinePlan plans[2];
    int nplans = 0;
    int total_entries = 0;
    uint32_t total_words = 0;
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t ph = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        uint32_t pver = poly->type_version[i];
        if ((ph != ROP_HANDLER_Call_Exact && ph != ROP_HANDLER_Call_BoundExact) ||
            pver == 0) {
            continue;
        }
        total_entries++;
        if (nplans < 2) {
            _PyFbCallee ce_snap = poly->payload[i].callee;
            if (analyze_callee_from_parts(m->words, w, (int)ph, pver, 0, &ce_snap,
                                          NULL, 0, ancestors, &plans[nplans])) {
                total_words += plans[nplans].exec->nwords;
                nplans++;
            }
        }
    }
    /* Inline only monomorphic or bimorphic Call.PolyExact (<= 2 total arms)
     * within a tight 64-word combined cap. */
    if (nplans == 0 || total_entries > 2 || total_words > MJ_INLINE_MAX_WORDS ||
        m->inline_words_used + total_words > MJ_INLINE_CALLER_BUDGET) {
        return 0;
    }

    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(head);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + call_wlen);
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (next_bid < 0 || fallback_bid < 0) return -1;
    if (_PyMethodJit_ExpandCallPolyExactAt(m, w, fallback_bid, 1) < 0) {
        return -1;
    }

    int32_t arm_bid[2];
    arm_bid[0] = m->winfo[w].entry_block;
    arm_bid[1] = (nplans == 2) ? _PyMethodJit_NewBlock(m, -1, 0) : fallback_bid;
    if (arm_bid[1] < 0) return -1;

    MJEbbState *ebb = _PyJitZone_Alloc(&m->zone, sizeof(*ebb));
    if (ebb == NULL) { m->failed = 1; return -1; }

    for (int ai = 0; ai < nplans; ai++) {
        int32_t miss_tgt = (ai + 1 < nplans) ? arm_bid[ai + 1] : fallback_bid;
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, arm_bid[ai], w, MJ_FRAME_LIVE, ebb);
        if (inl_emit_call_arm(m, w, &plans[ai], &be, miss_tgt, next_bid, ancestors) < 0) {
            return -1;
        }
        JIT_LOG(_PyInterpreterState_GET(), _PyJIT_LOG_METHOD_INLINE, m->code,
                "[method-jit:inline] %C w%u (poly %d/%d) -> %C (%u words, owned=%u)\n",
                m->code, w, ai + 1, nplans, plans[ai].code,
                plans[ai].exec->nwords, (unsigned)plans[ai].use_owned);
    }
    m->inline_words_used += total_words;
    return m->failed ? -1 : 1;
}

#endif  /* _PY_JIT_SUPPORTED */
