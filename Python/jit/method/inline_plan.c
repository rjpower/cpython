/*
 * Profitability, admissibility, and CFG analysis for the Method JIT
 * small-callee inliner, producing an MJInlinePlan for inline_vframe.c and
 * inline_call.c.
 *
 * Mode-0 plans permit no observable side effects (aside from a bounded
 * straight-line commit tail) so guard misses abort straight to the caller
 * fallback; Mode-1 plans own virtual-frame slots and cap nested
 * materialization depth at 2 levels.
 */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_code.h"
#include "pycore_collections.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_frame.h"
#include "pycore_function.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_ir_exception.h"
#include "pycore_opcode_utils.h"
#include "pycore_pystate.h"
#include "pycore_rop_metadata.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"
#include "pycore_value_ops.h"
#include "jit_intrinsics.h"
#include "jit_ir.h"
#include "jit_method.h"
#include "jit_osr.h"
#include "jit_policy.h"
#include "jit_simplify.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_template.h"
#include "inline.h"

/* ---- Snapshot and eligibility classification ---- */

/* Return 1 if `call_w` lies within any static Jump.Warm / Jump.Poll loop
 * interval [target, backedge] in `caller_exec`. Returns 0 in O(1) for all
 * loop-free callers. */
static int
inl_site_in_caller_loop(const _PyCodeExec *caller_exec, uint32_t call_w)
{
    if (caller_exec == NULL || !caller_exec->jit_has_loop) {
        return 0;
    }
    uint32_t nw = caller_exec->nwords;
    for (uint32_t w = 0; w < nw; ) {
        _PyIRWord word = caller_exec->words[w];
        uint32_t wl = (uint32_t)_PyIR_WordLength(word);
        if (wl == 0 || w + wl > nw) {
            break;
        }
        int h = IR_HANDLER(word);
        if (h == ROP_HANDLER_Jump_Warm || h == ROP_HANDLER_Jump_Poll) {
            int tgt = _PyIR_StaticTarget(caller_exec->words, w);
            if (tgt >= 0 && (uint32_t)tgt <= call_w && call_w <= w) {
                return 1;
            }
        }
        w += wl;
    }
    return 0;
}

static int
is_attrwrite_shape_handler(int h)
{
    return h == ROP_HANDLER_AttrWrite_Shape ||
           h == ROP_HANDLER_AttrWrite_Shape_LL ||
           h == ROP_HANDLER_AttrWrite_Shape_TT;
}

static int
is_attrwrite_slot_handler(int h)
{
    return h == ROP_HANDLER_AttrWrite_Slot ||
           h == ROP_HANDLER_AttrWrite_Slot_LT ||
           h == ROP_HANDLER_AttrWrite_Slot_TT;
}

static int
can_inline_attrwrite_slot(const _PyCodeExec *exec, uint32_t cw)
{
    uint32_t fb_idx = IR_D(exec->words[cw]);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
    if (fh == NULL || fh->kind != FB_ATTR) {
        return 0;
    }
    const _PyFbAttr *afb = (const _PyFbAttr *)fh;
    return afb->type_version != 0 && afb->offset >= (uint32_t)sizeof(PyObject);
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

static inline int
inl_is_noncall_handler(int h)
{
    return h == ROP_HANDLER_Binary_PyMethod ||
           h == ROP_HANDLER_Add_PyMethod ||
           h == ROP_HANDLER_GetAttr_Property ||
           h == ROP_HANDLER_GetItem_Getitem;
}

/* Validate a non-owning _PyFbBinary.method pointer against the live LHS
 * heap type version and its current dunder descriptor before dereferencing. */
static PyFunctionObject *
inl_resolve_live_binary_method(const _PyFbBinary *bfb, uint32_t op)
{
    if (bfb == NULL || bfb->method == NULL || bfb->lhs_version == 0 ||
        !_PyFunction_IsVersionValid(bfb->func_version))
    {
        return NULL;
    }
    PyTypeObject *tp = _PyType_LookupByVersion(bfb->lhs_version);
    if (tp == NULL || !PyType_Check(tp) ||
        !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        tp->tp_version_tag != bfb->lhs_version)
    {
        return NULL;
    }
    PyObject *name = _PyRop_BinaryDunderName(op);
    if (name == NULL) {
        return NULL;
    }
    PyValue desc = PyValue_NULL;
    unsigned int tv = 0;
    PyFunctionObject *live = NULL;
    if (_PyType_TryLookupValueNoAlloc(tp, name, &desc, &tv) == 1) {
        if (tv == bfb->lhs_version && PyValue_IsObject(desc)) {
            PyObject *obj = PyValue_AsKnownObjectBorrow(desc);
            if (obj == (PyObject *)bfb->method &&
                Py_IS_TYPE(obj, &PyFunction_Type) &&
                ((PyFunctionObject *)obj)->func_version == bfb->func_version)
            {
                live = (PyFunctionObject *)obj;
            }
        }
        PyValue_CLOSE(desc);
    }
    return live;
}

/* Snapshot a compile-time constant field from a callee feedback entry. */
int
_PyMethodInline_AttrClassValueLive(uint32_t guard_tv, PyValueBorrow cv)
{
    if (PyValue_IsNull(cv) || !PyValue_IsPointerSpace(cv)) {
        return 1;
    }
    if (PyValue_IsMalformed(cv) || guard_tv == 0) {
        return 0;
    }
    PyTypeObject *tp = _PyType_LookupByVersion(guard_tv);
    return tp != NULL && tp->tp_version_tag == guard_tv;
}

int
_PyMethodInline_SnapshotFbFieldOrigin(const _PyFbHeader *fb, uint16_t field,
                                      int handler, int64_t *out_val,
                                      MJConstOrigin *out_origin)
{
    if (out_origin != NULL) {
        *out_origin = MJ_CONST_IMMEDIATE;
    }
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
                case _PyJIT_FIELD_AttrEntry_class_value: {
                    PyValueBorrow cv = _PyValueGuarded_Load(afb->class_value);
                    /* Borrowed class_value pointers are only live while the
                     * guarding type version is still registered; classify their
                     * exact provenance so callers never bake an unpinned heap
                     * pointer as an untyped trace.Const. */
                    int arm = (handler >= 0) ? _PyIR_DeclaredArm(handler) : -1;
                    uint32_t guard_tv =
                        (arm == ROP_HANDLER_GetAttr_Class ||
                         arm == ROP_HANDLER_GetMethod_ClassMethod)
                        ? afb->class_version : afb->type_version;
                    if (!_PyMethodInline_AttrClassValueLive(guard_tv, cv)) {
                        return 0;
                    }
                    if (out_origin != NULL) {
                        if (!PyValue_IsNull(cv) && PyValue_IsPointerSpace(cv) &&
                            !PyValue_IsMalformed(cv))
                        {
                            PyObject *co = PyValue_AsKnownObjectBorrow(cv);
                            *out_origin = _Py_IsImmortal(co)
                                ? MJ_CONST_IMMORTAL : MJ_CONST_PINNED;
                        }
                        else {
                            *out_origin = MJ_CONST_IMMEDIATE;
                        }
                    }
                    *out_val = (int64_t)_PyValue_Word(cv);
                    return 1;
                }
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

int
_PyMethodInline_SnapshotFbField(const _PyFbHeader *fb, uint16_t field,
                                int handler, int64_t *out_val)
{
    return _PyMethodInline_SnapshotFbFieldOrigin(fb, field, handler,
                                                 out_val, NULL);
}

static int32_t
tpl_trivial_exit_word_impl(const _PyJitTpl *t, const uint64_t *opd,
                           const int64_t *consts, uint32_t cw, uint32_t wlen,
                           int bi, int depth, int allow_retire_ops,
                           uint8_t *arm_defined)
{
    if (depth > 8 || bi == _PyJIT_TPL_NO_BLOCK || bi < 0 || bi >= t->nblocks) {
        return -1;
    }
    const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
    if (b->nparams != 0) {
        return -1;
    }
    uint16_t eq_dst = _PyJIT_TPL_NO_VALUE;
    int8_t eq_val = -1;
    for (int i = 0; i < b->nops; i++) {
        const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
        switch (op->code) {
            case _PyJIT_TPL_HOME_TAKE:
                if (!allow_retire_ops) {
                    return -1;
                }
                if (arm_defined != NULL && op->dst < _PyJIT_TPL_MAX_VALUES) {
                    arm_defined[op->dst] = 1;
                }
                continue;
            case _PyJIT_TPL_HOME_CLEAR:
            case _PyJIT_TPL_RETIRE:
                if (!allow_retire_ops) {
                    return -1;
                }
                continue;
            case _PyJIT_TPL_CLOSE:
                if (!allow_retire_ops) {
                    return -1;
                }
                if (arm_defined != NULL) {
                    const _PyJitTplArg *a0 = TPL_ARG(t, op, 0);
                    if (a0->kind != _PyJIT_TPLARG_VALUE ||
                        a0->index >= _PyJIT_TPL_MAX_VALUES ||
                        !arm_defined[a0->index]) {
                        return -1;
                    }
                }
                continue;
            case _PyJIT_TPL_POINT:
                continue;
            case _PyJIT_TPL_OP:
                if (op->op == _PyJIT_OP_own_Close) {
                    if (!allow_retire_ops) {
                        return -1;
                    }
                    if (arm_defined != NULL) {
                        const _PyJitTplArg *a0 = TPL_ARG(t, op, 0);
                        if (a0->kind != _PyJIT_TPLARG_VALUE ||
                            a0->index >= _PyJIT_TPL_MAX_VALUES ||
                            !arm_defined[a0->index]) {
                            return -1;
                        }
                    }
                    continue;
                }
                if (op->op == _PyJIT_OP_arith_Eq && op->nargs == 2 &&
                    op->dst != _PyJIT_TPL_NO_VALUE) {
                    int64_t v0, v1;
                    if (inl_tpl_arg_static_int(opd, consts, TPL_ARG(t, op, 0), &v0) &&
                        inl_tpl_arg_static_int(opd, consts, TPL_ARG(t, op, 1), &v1)) {
                        eq_dst = op->dst;
                        eq_val = (v0 == v1) ? 1 : 0;
                        continue;
                    }
                }
                return -1;
            case _PyJIT_TPL_EXIT:
                if (op->aux == 0) {
                    return (int32_t)(cw + wlen);
                }
                if (op->aux == 1) {
                    return (int32_t)opd[TPL_ARG(t, op, 0)->index];
                }
                return -1;
            case _PyJIT_TPL_GOTO: {
                const _PyJitTplEdge *ge = TPL_EDGE(t, op->aux);
                if (ge->nargs == 0 && ge->block != bi) {
                    return tpl_trivial_exit_word_impl(
                        t, opd, consts, cw, wlen, ge->block, depth + 1,
                        allow_retire_ops, arm_defined);
                }
                return -1;
            }
            case _PyJIT_TPL_BRANCH: {
                const _PyJitTplArg *a0 = TPL_ARG(t, op, 0);
                if (a0->kind == _PyJIT_TPLARG_VALUE &&
                    a0->index == eq_dst && eq_val >= 0) {
                    const _PyJitTplEdge *te = TPL_EDGE(t, op->aux + (eq_val ? 0 : 1));
                    if (te->nargs == 0 && te->block != bi) {
                        return tpl_trivial_exit_word_impl(
                            t, opd, consts, cw, wlen, te->block, depth + 1,
                            allow_retire_ops, arm_defined);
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

int32_t
_PyMethodInline_TplTrivialExitWord(const _PyJitTpl *t, const uint64_t *opd,
                                   const int64_t *consts, uint32_t cw,
                                   uint32_t wlen, int bi, int depth,
                                   int allow_retire_ops)
{
    if (allow_retire_ops > 1) {
        uint8_t arm_defined[_PyJIT_TPL_MAX_VALUES];
        memset(arm_defined, 0, sizeof(arm_defined));
        return tpl_trivial_exit_word_impl(
            t, opd, consts, cw, wlen, bi, depth, 1, arm_defined);
    }
    return tpl_trivial_exit_word_impl(
        t, opd, consts, cw, wlen, bi, depth, allow_retire_ops, NULL);
}

static int
tpl_block_is_clean_raise_rec(const _PyJitTpl *t, const int64_t *consts,
                             const uint64_t *opd, int bi, int depth,
                             int forbid_val_args, uint32_t *out_entry)
{
    if (depth > 4 || bi == _PyJIT_TPL_NO_BLOCK || bi < 0 || bi >= t->nblocks) {
        return 0;
    }
    const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
    for (int i = 0; i < b->nops; i++) {
        const _PyJitTplOp *op = TPL_OP(t, b->ops + i);
        switch (op->code) {
            case _PyJIT_TPL_POINT:
            case _PyJIT_TPL_HOME_CLEAR:
            case _PyJIT_TPL_RETIRE:
                break;
            case _PyJIT_TPL_CLOSE:
                if (forbid_val_args &&
                    TPL_ARG(t, op, 0)->kind == _PyJIT_TPLARG_VALUE)
                {
                    return 0;
                }
                break;
            case _PyJIT_TPL_OP:
                if (op->op == _PyJIT_OP_own_Close) {
                    if (forbid_val_args &&
                        TPL_ARG(t, op, 0)->kind == _PyJIT_TPLARG_VALUE)
                    {
                        return 0;
                    }
                    break;
                }
                return 0;
            case _PyJIT_TPL_GOTO: {
                const _PyJitTplEdge *ge = TPL_EDGE(t, op->aux);
                if (ge->block == bi) {
                    return 0;
                }
                return tpl_block_is_clean_raise_rec(
                    t, consts, opd, ge->block, depth + 1,
                    forbid_val_args || ge->nargs != 0, out_entry);
            }
            case _PyJIT_TPL_EXIT:
                if (op->aux == _PyJIT_TPL_EXIT_RAISE) {
                    const _PyJitTplArg *a0 = TPL_ARG(t, op, 0);
                    if (a0->kind != _PyJIT_TPLARG_CONST &&
                        a0->kind != _PyJIT_TPLARG_IMM)
                    {
                        return 0;
                    }
                    *out_entry = (uint32_t)(a0->kind == _PyJIT_TPLARG_CONST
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

/* Check whether an error/cold template block cleanly exits via cf.Raise with
 * only allowed cleanup ops (close / home clear / retire) and no unsupported
 * references.  Returns 1 and fills *out_entry if so. */
int
_PyMethodInline_TplBlockIsCleanRaise(const _PyJitTpl *t, const int64_t *consts,
                                     const uint64_t *opd, int bi, int depth,
                                     uint32_t *out_entry)
{
    return tpl_block_is_clean_raise_rec(t, consts, opd, bi, depth, 0, out_entry);
}

/* ---- Word-level admissibility helpers ---- */

typedef struct {
    const _PyCodeExec *exec;
    const _PyJitTpl *t;
    const _PyIRWord *wp;
    const _PyFbHeader *fb;
    uint32_t cw;
    uint32_t wlen;
    int handler;
    int32_t static_tgt;
    int64_t consts[_PyJIT_TPL_NCONSTS];
    uint64_t opd[_PyJIT_TPL_MAX_OPERANDS];
    uint8_t tb_pure_miss[MJ_INLINE_MAX_TPL_BLOCKS];
    uint8_t reach[MJ_INLINE_MAX_TPL_BLOCKS];
    int16_t q[MJ_INLINE_MAX_TPL_BLOCKS];
    uint8_t val_is_const[_PyJIT_TPL_MAX_VALUES];
    uint8_t val_is_both_inline_int[_PyJIT_TPL_MAX_VALUES];
    int64_t val_const[_PyJIT_TPL_MAX_VALUES];
    int qt;
    int owned_mode;
    int saw_mutation;
    int may_alloc;
} InlWordCheck;

static inline void
iwcheck_record_const(InlWordCheck *ck, uint16_t dst, int64_t val)
{
    if (dst < _PyJIT_TPL_MAX_VALUES) {
        ck->val_is_const[dst] = 1;
        ck->val_const[dst] = val;
    }
}

static inline int
iwcheck_arg_const(const InlWordCheck *ck, const _PyJitTplArg *a, int64_t *out)
{
    switch (a->kind) {
        case _PyJIT_TPLARG_CONST:
            *out = ck->consts[a->index];
            return 1;
        case _PyJIT_TPLARG_IMM:
            *out = (int64_t)ck->opd[a->index];
            return 1;
        case _PyJIT_TPLARG_NULL:
            *out = 0;
            return 1;
        case _PyJIT_TPLARG_VALUE:
            if (a->index < ck->t->nvalues && ck->val_is_const[a->index]) {
                *out = ck->val_const[a->index];
                return 1;
            }
            return 0;
        default:
            return 0;
    }
}

static void
iwcheck_enqueue(InlWordCheck *ck, int block)
{
    if (block != _PyJIT_TPL_NO_BLOCK && !ck->reach[block]) {
        ck->reach[block] = 1;
        ck->q[ck->qt++] = (int16_t)block;
    }
}

static int
iwcheck_args_ok(const InlWordCheck *ck, const _PyJitTplOp *op, int is_call_q)
{
    for (int j = 0; j < op->nargs; j++) {
        const _PyJitTplArg *a = TPL_ARG(ck->t, op, j);
        if (a->kind == _PyJIT_TPLARG_HOME || a->kind == _PyJIT_TPLARG_NEXT) {
            return 0;
        }
        if (a->kind == _PyJIT_TPLARG_SITE && !is_call_q) {
            return 0;
        }
        if (a->kind == _PyJIT_TPLARG_NAME) {
            PyObject *names = ck->exec->code->co_names;
            if (!ck->owned_mode || names == NULL || !PyTuple_Check(names) ||
                ck->opd[a->index] >= (uint64_t)PyTuple_GET_SIZE(names)) {
                return 0;
            }
        }
    }
    return 1;
}

static int
iwcheck_no_frame_or_fb_args(const _PyJitTpl *t, const _PyJitTplOp *op)
{
    for (int j = 0; j < op->nargs; j++) {
        uint8_t ak = TPL_ARG(t, op, j)->kind;
        if (ak == _PyJIT_TPLARG_FRAME || ak == _PyJIT_TPLARG_FB) {
            return 0;
        }
    }
    return 1;
}

static int
iwcheck_tpl_op(InlWordCheck *ck, const _PyJitTplOp *op, int is_call_q)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    if (_PyJitOp_IsRc(op->op)) {
        return 1;
    }
    if (is_call_q) {
        if (!ck->owned_mode) {
            return 0;
        }
        switch (inl_call_query_kind(op->op)) {
            case INL_CALL_Q_HAS_SELF:
                iwcheck_record_const(ck, op->dst, _PyIR_CallHasSelf(ck->wp[0]));
                break;
            case INL_CALL_Q_OPERANDS:
                iwcheck_record_const(ck, op->dst, (int64_t)IR_C(ck->wp[0]));
                break;
            case INL_CALL_Q_SELF_OPD:
                if (!_PyIR_CallHasSelf(ck->wp[0])) {
                    return 0;
                }
                break;
            case INL_CALL_Q_ARG: {
                int64_t cidx;
                if (op->nargs < 3 ||
                    !inl_tpl_arg_static_int(ck->opd, ck->consts, TPL_ARG(ck->t, op, 2), &cidx) ||
                    cidx < 0 || cidx >= _PyIR_CallSlotOperands(ck->wp[0])) {
                    return 0;
                }
                break;
            }
            default:
                return 0;
        }
        return 1;
    }
    if (op->op == _PyJIT_OP_frame_Allocate) {
        return 0;
    }
    if (_PyJitOp_IsHeapStore(op->op)) {
        if (!ck->owned_mode) {
            return 0;
        }
        if (_PyJitOp_IsFieldOp(op->op) &&
            TPL_ARG(ck->t, op, 0)->kind == _PyJIT_TPLARG_FRAME) {
            return 0;
        }
        ck->saw_mutation = 1;
        return 1;
    }
    if (_PyJitOp_IsHeapLoad(op->op)) {
        const _PyJitTplArg *a0 = TPL_ARG(ck->t, op, 0);
        if (_PyJitOp_IsFieldOp(op->op) &&
            a0->kind == _PyJIT_TPLARG_FRAME &&
            !inl_frame_field_derivable(op->aux)) {
            return 0;
        }
        return 1;
    }
    if (!iwcheck_no_frame_or_fb_args(ck->t, op) ||
        info->held != 0 || info->ncases > 1) {
        return 0;
    }
    if (info->lowering == _PyJIT_LOWER_MACHINE) {
        if (op->op == _PyJIT_OP_val_BothInlineInt &&
            op->dst < _PyJIT_TPL_MAX_VALUES) {
            ck->val_is_both_inline_int[op->dst] = 1;
        }
        if (op->dst != _PyJIT_TPL_NO_VALUE) {
            if (op->op == _PyJIT_OP_val_NullBorrow) {
                iwcheck_record_const(ck, op->dst, 0);
            }
            else if (op->op == _PyJIT_OP_val_MaybeBorrow && op->nargs == 1) {
                int64_t v0;
                if (iwcheck_arg_const(ck, TPL_ARG(ck->t, op, 0), &v0)) {
                    iwcheck_record_const(ck, op->dst, v0);
                }
            }
            else if (op->nargs > 0 && op->nargs <= _PyJIT_MAX_ARGS) {
                uint64_t cv[_PyJIT_MAX_ARGS];
                int all_const = 1;
                for (int ai = 0; ai < op->nargs; ai++) {
                    int64_t v;
                    if (!iwcheck_arg_const(ck, TPL_ARG(ck->t, op, ai), &v)) {
                        all_const = 0;
                        break;
                    }
                    cv[ai] = (uint64_t)v;
                }
                int64_t out = 0;
                if (all_const && _PyJitFold_EvalPureOp(op->op, cv, op->nargs, &out)) {
                    iwcheck_record_const(ck, op->dst, out);
                }
            }
        }
        return 1;
    }
    if (ck->owned_mode && info->lowering == _PyJIT_LOWER_CALL &&
        _PyJitOp_IsPureNoReentry(info) && info->out == _PyTRACE_OUT_NONE) {
        if (info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_releases |
                             _PyJIT_EFFECT_allocates)) {
            ck->saw_mutation = 1;
        }
        return 1;
    }
    return 0;
}

static int
iwcheck_tpl_cases(InlWordCheck *ck, const _PyJitTplOp *op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    _PyFbPolyKind pkind = _PyJitOp_PolyKind(op->op);
    if (pkind != _PyFB_POLY_NONE) {
        _PyFbPolySnap ps;
        if (op->flags != 2 ||
            !_PyFbPoly_SnapshotFromWords(ck->exec->words, ck->fb, pkind,
                                         _PyFB_POLY_SNAP_CHECK_PAYLOAD, &ps)) {
            return 0;
        }
        if (pkind == _PyFB_POLY_METHOD) {
            for (int pi = 0; pi < ps.count; pi++) {
                PyValueBorrow cv = {ps.class_value[pi]};
                if (!_PyMethodInline_AttrClassValueLive(ps.type_version[pi], cv)) {
                    return 0;
                }
            }
        }
        const _PyJitTplEdge *e0 = TPL_EDGE(ck->t, op->aux + 0);
        if (e0->nargs != 0) {
            return 0;
        }
        iwcheck_enqueue(ck, e0->block);
        return 1;
    }
    if (!iwcheck_no_frame_or_fb_args(ck->t, op) ||
        info->held != 0 || info->ncases < 1 || info->ncases > MJ_MAX_CASES) {
        return 0;
    }
    if (info->lowering == _PyJIT_LOWER_MACHINE) {
        if (info->ncases < 2 || (ck->owned_mode && ck->saw_mutation)) {
            return 0;
        }
        iwcheck_enqueue(ck, TPL_EDGE(ck->t, op->aux + 0)->block);
        return 1;
    }
    if (ck->owned_mode && info->lowering == _PyJIT_LOWER_CALL &&
        _PyJitOp_IsPureNoReentry(info) &&
        info->out != _PyTRACE_OUT_SLOT &&
        info->outcomes != NULL && op->flags <= info->ncases) {
        /* Case 0 stays inlined; non-0 edges must be pre-mutation materialize-resume
         * or clean cf.Raise. */
        for (int ci = 1; ci < op->flags; ci++) {
            const _PyJitTplEdge *ec = TPL_EDGE(ck->t, op->aux + ci);
            uint32_t dummy_entry = 0;
            if (ec->block != _PyJIT_TPL_NO_BLOCK &&
                _PyMethodInline_TplBlockIsCleanRaise(
                    ck->t, ck->consts, ck->opd, ec->block, 0, &dummy_entry)) {
                continue;
            }
            if (ck->saw_mutation) {
                return 0;
            }
        }
        iwcheck_enqueue(ck, TPL_EDGE(ck->t, op->aux + 0)->block);
        if (info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_releases |
                             _PyJIT_EFFECT_allocates)) {
            ck->saw_mutation = 1;
        }
        return 1;
    }
    return 0;
}

static inline int
iwcheck_edge_is_cold(const InlWordCheck *ck, const _PyJitTplEdge *e)
{
    return e->freq == 2 || e->block == _PyJIT_TPL_NO_BLOCK ||
           ck->tb_pure_miss[e->block];
}

static int
iwcheck_cold_edge_ok(const InlWordCheck *ck, const _PyJitTplEdge *e)
{
    if (ck->owned_mode && ck->saw_mutation && e->block != _PyJIT_TPL_NO_BLOCK) {
        uint32_t dummy_entry = 0;
        if (!_PyMethodInline_TplBlockIsCleanRaise(
                ck->t, ck->consts, ck->opd, e->block, 0, &dummy_entry)) {
            return 0;
        }
    }
    return 1;
}

static int
iwcheck_tpl_branch(InlWordCheck *ck, const _PyJitTplOp *op)
{
    if (op->code == _PyJIT_TPL_GOTO) {
        const _PyJitTplEdge *e = TPL_EDGE(ck->t, op->aux);
        if (iwcheck_edge_is_cold(ck, e)) {
            return iwcheck_cold_edge_ok(ck, e);
        }
        iwcheck_enqueue(ck, e->block);
        return 1;
    }

    int64_t cval = 0;
    if (op->nargs >= 1 && iwcheck_arg_const(ck, TPL_ARG(ck->t, op, 0), &cval)) {
        const _PyJitTplEdge *te = TPL_EDGE(ck->t, op->aux + (cval != 0 ? 0 : 1));
        if (iwcheck_edge_is_cold(ck, te)) {
            return iwcheck_cold_edge_ok(ck, te);
        }
        iwcheck_enqueue(ck, te->block);
        return 1;
    }

    const _PyJitTplEdge *e0 = TPL_EDGE(ck->t, op->aux + 0);
    const _PyJitTplEdge *e1 = TPL_EDGE(ck->t, op->aux + 1);
    int e0_cold = iwcheck_edge_is_cold(ck, e0);
    int e1_cold = iwcheck_edge_is_cold(ck, e1);
    if (!e0_cold && !e1_cold) {
        /* Specialize inline-int fast path (e.g. BranchTruth.Int / Truth.Int)
         * before any mutation: guard val.BothInlineInt and bail on heap int. */
        const _PyJitTplArg *ca0 =
            (op->nargs >= 1) ? TPL_ARG(ck->t, op, 0) : NULL;
        if (!(ck->owned_mode && ck->saw_mutation) && ca0 != NULL &&
            ca0->kind == _PyJIT_TPLARG_VALUE &&
            ca0->index < ck->t->nvalues &&
            ck->val_is_both_inline_int[ca0->index]) {
            iwcheck_enqueue(ck, e0->block);
            return 1;
        }
        /* Dynamic two-hot-arm branches are only expandable when both arms exit
         * trivially to forward/fallthrough leader words of the callee CFG. */
        int ret_mode = ck->owned_mode ? 2 : 1;
        int32_t w0 = _PyMethodInline_TplTrivialExitWord(
            ck->t, ck->opd, ck->consts, ck->cw, ck->wlen, e0->block, 0, ret_mode);
        int32_t w1 = _PyMethodInline_TplTrivialExitWord(
            ck->t, ck->opd, ck->consts, ck->cw, ck->wlen, e1->block, 0, ret_mode);
        uint32_t next_w = ck->cw + ck->wlen;
        int valid_tgt = (ck->static_tgt > (int)ck->cw &&
                         (uint32_t)ck->static_tgt < ck->exec->nwords);
        if (w0 < 0 || w1 < 0 || !valid_tgt) {
            return 0;
        }
        if ((w0 != (int32_t)next_w && w0 != ck->static_tgt) ||
            (w1 != (int32_t)next_w && w1 != ck->static_tgt)) {
            return 0;
        }
        return 1;
    }
    if (e0_cold) {
        if (!iwcheck_cold_edge_ok(ck, e0)) {
            return 0;
        }
    }
    else {
        iwcheck_enqueue(ck, e0->block);
    }
    if (e1_cold) {
        if (!iwcheck_cold_edge_ok(ck, e1)) {
            return 0;
        }
    }
    else {
        iwcheck_enqueue(ck, e1->block);
    }
    return 1;
}

static int
iwcheck_block_op(InlWordCheck *ck, const _PyJitTplOp *op)
{
    int is_call_q = (op->code == _PyJIT_TPL_OP && inl_is_call_query_op(op->op));
    if (!iwcheck_args_ok(ck, op, is_call_q)) {
        return 0;
    }
    switch (op->code) {
        case _PyJIT_TPL_UNSUPPORTED:
        case _PyJIT_TPL_DISCARD:
            return 0;
        case _PyJIT_TPL_TAKE_RANGE:
            if (!ck->owned_mode || op->aux != _PyJIT_FIELD_Tuple_items ||
                ck->opd[op->flags] > 16) {
                return 0;
            }
            ck->saw_mutation = 1;
            return 1;
        case _PyJIT_TPL_PUBLISH_ITEMS:
        case _PyJIT_TPL_TAKE_HOMES:
            if (!ck->owned_mode || ck->opd[op->aux] > MAX_PENDING) {
                return 0;
            }
            ck->saw_mutation = 1;
            return 1;
        case _PyJIT_TPL_CLOSE_ITEMS:
        case _PyJIT_TPL_TAKE_SPAN:
            if (!ck->owned_mode) {
                return 0;
            }
            if (op->code == _PyJIT_TPL_TAKE_SPAN && ck->opd[op->aux] > 16) {
                return 0;
            }
            ck->saw_mutation = 1;
            return 1;
        case _PyJIT_TPL_CONST: {
            int64_t v;
            if (iwcheck_arg_const(ck, TPL_ARG(ck->t, op, 0), &v)) {
                iwcheck_record_const(ck, op->dst, v);
            }
            return 1;
        }
        case _PyJIT_TPL_COUNT:
        case _PyJIT_TPL_SLOT:
            iwcheck_record_const(ck, op->dst, (int64_t)ck->opd[op->aux]);
            return 1;
        case _PyJIT_TPL_RECIPE:
            return op->nargs / 2 <= MAX_RECIPE_FIELDS;
        case _PyJIT_TPL_ARGS_SPEND:
            if (!ck->owned_mode || _PyIR_CallSlotOperands(ck->wp[0]) > 8) {
                return 0;
            }
            ck->saw_mutation = 1;
            return 1;
        case _PyJIT_TPL_TAKE:
        case _PyJIT_TPL_EVICT:
        case _PyJIT_TPL_HOME_WRITE:
        case _PyJIT_TPL_HOME_TAKE:
        case _PyJIT_TPL_HOME_CLEAR:
        case _PyJIT_TPL_RETIRE:
        case _PyJIT_TPL_MOVE_HOMES:
        case _PyJIT_TPL_COPY_HOMES:
            if (ck->owned_mode) {
                ck->saw_mutation = 1;
            }
            return 1;
        case _PyJIT_TPL_FB_LOAD: {
            const _PyJitTplArg *a0 = TPL_ARG(ck->t, op, 0);
            if (a0->kind == _PyJIT_TPLARG_FB) {
                int64_t val = 0;
                if (!_PyMethodInline_SnapshotFbField(ck->fb, op->aux,
                                                     ck->handler, &val)) {
                    return 0;
                }
                iwcheck_record_const(ck, op->dst, val);
                return 1;
            }
            return 1;
        }
        case _PyJIT_TPL_OP:
            if ((_PyJit_Ops[op->op].effects &
                 (_PyJIT_EFFECT_allocates | _PyJIT_EFFECT_runs_python)) != 0) {
                ck->may_alloc = 1;
            }
            return iwcheck_tpl_op(ck, op, is_call_q);
        case _PyJIT_TPL_CASES:
            if ((_PyJit_Ops[op->op].effects &
                 (_PyJIT_EFFECT_allocates | _PyJIT_EFFECT_runs_python)) != 0) {
                ck->may_alloc = 1;
            }
            return iwcheck_tpl_cases(ck, op);
        case _PyJIT_TPL_CHECK:
        case _PyJIT_TPL_MISS:
            return !(ck->owned_mode && ck->saw_mutation);
        case _PyJIT_TPL_BRANCH:
        case _PyJIT_TPL_GOTO:
            return iwcheck_tpl_branch(ck, op);
        case _PyJIT_TPL_EXIT:
            return op->aux == 0 || op->aux == 1 || op->aux == _PyJIT_TPL_EXIT_RAISE;
        default:
            return 1;
    }
}

/* Check whether template t for callee word cw can be expanded in pure borrowed
 * mode (owned_mode == 0) or owned virtual-frame mode (owned_mode == 1). */
static int
can_inline_word(const _PyCodeExec *exec, uint32_t cw, int handler, int owned_mode,
                uint8_t *out_may_alloc)
{
    const _PyJitTpl *t = template_of(handler);
    if (t == NULL || t->backedge || t->ncands > 0 ||
        t->nblocks == 0 || t->nblocks > MJ_INLINE_MAX_TPL_BLOCKS ||
        t->nvalues > _PyJIT_TPL_MAX_VALUES) {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(exec->words[cw]);
    if (wlen == 0 || cw + wlen > exec->nwords || (t->size != 0 && t->size > wlen)) {
        return 0;
    }
    InlWordCheck ck;
    ck.exec = exec;
    ck.t = t;
    ck.wp = &exec->words[cw];
    ck.fb = NULL;
    ck.cw = cw;
    ck.wlen = wlen;
    ck.handler = handler;
    ck.static_tgt = _PyIR_StaticTarget(exec->words, cw);
    ck.qt = 0;
    ck.owned_mode = owned_mode;
    ck.saw_mutation = 0;
    ck.may_alloc = 0;
    if (t->noperands > 0) {
        memset(ck.opd, 0, (size_t)t->noperands * sizeof(uint64_t));
    }
    memset(ck.reach, 0, (size_t)t->nblocks);
    if (t->nvalues > 0) {
        memset(ck.val_is_const, 0, (size_t)t->nvalues);
        memset(ck.val_is_both_inline_int, 0, (size_t)t->nvalues);
    }
    tpl_init_consts(ck.consts);

    for (int i = 0; i < t->noperands; i++) {
        const _PyJitTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyJIT_TPLOPD_CALL_HOME) {
            if (!owned_mode) {
                return 0;
            }
            int idx = _PyIR_CallHasSelf(ck.wp[0]) + (int)o->offset - 1;
            if (idx < 0 || idx >= _PyIR_CallSlotOperands(ck.wp[0])) {
                return 0;
            }
            ck.opd[i] = (uint64_t)_PyIR_CallOperand(ck.wp, idx);
            continue;
        }
        if ((uint32_t)(o->offset + o->bits) > wlen * 64u) {
            return 0;
        }
        uint64_t v = field_bits(ck.wp, o->offset, o->bits);
        switch (o->kind) {
            case _PyJIT_TPLOPD_HOME:
                ck.opd[i] = v + o->part;
                break;
            case _PyJIT_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(
                    int64_t, (int64_t)(v << (64 - o->bits)), 64 - o->bits);
                ck.opd[i] = (uint64_t)((int64_t)cw + 1 + d);
                break;
            }
            case _PyJIT_TPLOPD_FB:
                ck.opd[i] = v;
                if (v == IR_FB_SHARED) {
                    return 0;
                }
                ck.fb = _PyIR_FbEntry(exec->words, (uint32_t)v);
                if (ck.fb == NULL) {
                    return 0;
                }
                break;
            default:
                ck.opd[i] = v;
                break;
        }
    }
    _PyMethodJit_ComputePureMiss(t, ck.consts, ck.tb_pure_miss, !owned_mode);

    iwcheck_enqueue(&ck, 0);
    int qh = 0;
    while (qh < ck.qt) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, ck.q[qh++]);
        for (int i = 0; i < b->nops; i++) {
            if (!iwcheck_block_op(&ck, TPL_OP(t, b->ops + i))) {
                return 0;
            }
        }
    }
    if (ck.may_alloc && out_may_alloc != NULL) {
        *out_may_alloc = 1;
    }
    return 1;
}

/* ---- Callee target extraction and CFG analysis ---- */

static int
can_inline_pointer_slot(const _PyCodeExec *exec, uint32_t cw)
{
    uint32_t fb_idx = IR_D(exec->words[cw]);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
    if (fh == NULL || fh->kind != FB_ATTR) {
        return 0;
    }
    const _PyFbAttr *afb = (const _PyFbAttr *)fh;
    return afb->type_version != 0;
}

/* Snapshot positional default_mask and kwonly_mask dict layout for a plan. */
static int
extract_bind_plan_defaults(PyInterpreterState *interp,
                           PyFunctionObject *live_func, PyCodeObject *code,
                           uint16_t default_mask, uint8_t def_need,
                           uint16_t kwonly_mask, MJInlinePlan *plan)
{
    int argc = code->co_argcount;
    if (default_mask != 0) {
        if (live_func == NULL || live_func->func_defaults == NULL ||
            !PyTuple_CheckExact(live_func->func_defaults)) {
            return 0;
        }
        Py_ssize_t dlen = PyTuple_GET_SIZE(live_func->func_defaults);
        if (dlen < (Py_ssize_t)def_need || dlen > (Py_ssize_t)argc || dlen > 64) {
            return 0;
        }
        plan->default_mask = default_mask;
        plan->def_need = def_need;
        plan->snap_def_len = (uint8_t)dlen;
    }
    if (kwonly_mask != 0) {
        if (live_func == NULL || live_func->func_kwdefaults == NULL ||
            !PyDict_CheckExact(live_func->func_kwdefaults)) {
            return 0;
        }
        PyDictObject *kd = (PyDictObject *)live_func->func_kwdefaults;
        if (kd->ma_values != NULL || kd->ma_keys == NULL ||
            kd->ma_keys->dk_kind != DICT_KEYS_UNICODE) {
            return 0;
        }
        uint32_t dk_ver = _PyDict_GetKeysVersionForCurrentState(interp, kd);
        if (dk_ver == 0) {
            return 0;
        }
        PyDictKeysObject *keys = kd->ma_keys;
        size_t base_off = offsetof(PyDictKeysObject, dk_indices) +
                          ((size_t)1u << keys->dk_log2_index_bytes);
        PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(keys);
        for (unsigned int rest = kwonly_mask; rest; rest &= rest - 1) {
            int j = __builtin_ctz(rest);
            if (j >= code->co_kwonlyargcount || j >= 16) {
                return 0;
            }
            PyObject *name = _PyTuple_GET_OBJECT(code->co_localsplusnames, argc + j);
            if (name == NULL || !PyUnicode_CheckExact(name)) {
                return 0;
            }
            Py_ssize_t ix = _PyDictKeys_StringLookup(keys, name);
            if (ix < 0 || ix >= keys->dk_nentries ||
                PyValue_IsNull(entries[ix].me_value)) {
                return 0;
            }
            size_t val_off = base_off + (size_t)ix * sizeof(PyDictUnicodeEntry) +
                             offsetof(PyDictUnicodeEntry, me_value);
            if (val_off > UINT32_MAX) {
                return 0;
            }
            plan->kwdef_off[j] = (uint32_t)val_off;
        }
        plan->kwonly_mask = kwonly_mask;
        plan->kwdef_dk_ver = dk_ver;
    }
    return 1;
}

/* Populate call-kind binding shape on plan from caller head + feedback. */
static int
extract_call_binding(PyInterpreterState *interp, PyFunctionObject *live_func,
                     PyCodeObject *code, _PyIRWord head, int slot_opds,
                     int call_handler, uint32_t type_ver,
                     const _PyFbCallee *ce, const _PyBindPlan *bp,
                     int depth, MJInlinePlan *plan)
{
    int argc = (int)plan->argc;
    int kwonly = (int)plan->kwonly_count;
    int total_params = (int)plan->total_params;
    int has_self = _PyIR_CallHasSelf(head);

    switch (call_handler) {
        case ROP_HANDLER_Call_Exact:
        case ROP_HANDLER_Call_Generator:
            if (kwonly != 0 || ce == NULL || ce->operands != (uint16_t)argc ||
                ce->first > 1 || (uint32_t)ce->first + ce->operands != (uint32_t)slot_opds) {
                return 0;
            }
            plan->call_kind = MJ_INL_EXACT;
            plan->self_present = ce->self_present;
            plan->first_arg = ce->first;
            plan->filled_args = (uint8_t)argc;
            return 1;
        case ROP_HANDLER_Call_BoundExact:
            if (kwonly != 0 || ce == NULL || argc < 1 || ce->operands != (uint16_t)(argc - 1) ||
                ce->first > 1 || (uint32_t)ce->first + ce->operands != (uint32_t)slot_opds) {
                return 0;
            }
            plan->call_kind = MJ_INL_BOUND;
            plan->self_present = 0;
            plan->first_arg = ce->first;
            plan->filled_args = (uint8_t)argc;
            return 1;
        case ROP_HANDLER_Call_Init:
            if (depth >= 2 || kwonly != 0 || ce == NULL ||
                type_ver == 0 || argc < 1 ||
                (head & IR_F_LOCAL_B) != 0 ||
                ce->operands != (uint16_t)(argc - 1) ||
                ce->first > 1 || (uint32_t)ce->first + ce->operands != (uint32_t)slot_opds) {
                return 0;
            }
            plan->call_kind = MJ_INL_INIT;
            plan->self_present = 0;
            plan->first_arg = ce->first;
            plan->filled_args = (uint8_t)argc;
            plan->use_owned = 1;
            return 1;
        case ROP_HANDLER_Call_PyGeneral:
        case ROP_HANDLER_Call_PlanGenerator:
        case ROP_HANDLER_CallKw_Plan:
        case ROP_HANDLER_CallKw_Generator: {
            uint16_t bad_flags = _Py_CALL_BIND_VARARGS | _Py_CALL_BIND_NEW_KWARGS |
                                 _Py_CALL_BIND_VIRTUAL_KWARGS;
            if (!plan->is_sync_coro) {
                bad_flags |= _Py_CALL_BIND_GENERATOR;
            }
            if (bp == NULL || !(bp->flags & _Py_CALL_BIND_VALID) ||
                (bp->flags & bad_flags) != 0 ||
                bp->filled > (uint8_t)argc) {
                return 0;
            }
            int lead = (bp->flags & _Py_CALL_BIND_LEAD) != 0;
            if (lead) {
                if (argc < 1 || bp->filled != (uint8_t)(bp->positional + 1)) {
                    return 0;
                }
            }
            else if (bp->positional != bp->filled) {
                return 0;
            }
            if (call_handler == ROP_HANDLER_CallKw_Plan ||
                call_handler == ROP_HANDLER_CallKw_Generator) {
                if (bp->keywords == 0 || bp->keywords > _Py_CALL_BIND_KEYWORD_CAPACITY) {
                    return 0;
                }
                for (int ki = 0; ki < (int)bp->keywords; ki++) {
                    if (bp->keyword_dest[ki] == _Py_CALL_BIND_TO_KWARGS ||
                        bp->keyword_dest[ki] < (uint16_t)bp->filled ||
                        bp->keyword_dest[ki] >= (uint16_t)total_params) {
                        return 0;
                    }
                    plan->keyword_dest[ki] = bp->keyword_dest[ki];
                }
            }
            else if (bp->keywords != 0) {
                return 0;
            }
            int skip = (bp->flags & _Py_CALL_BIND_SKIP) ? 1 : 0;
            if ((skip && !has_self) || (lead && has_self && !skip) ||
                (uint32_t)skip + (uint32_t)bp->positional + (uint32_t)bp->keywords !=
                (uint32_t)slot_opds) {
                return 0;
            }
            if (!extract_bind_plan_defaults(interp, live_func, code,
                                            bp->default_mask, bp->need,
                                            bp->kwonly_mask, plan)) {
                return 0;
            }
            plan->call_kind = lead ? MJ_INL_BOUND : MJ_INL_PLAN;
            plan->self_present = (uint8_t)(!lead && has_self && !skip);
            plan->first_arg = (uint8_t)skip;
            plan->filled_args = bp->filled;
            plan->nkeywords = bp->keywords;
            return 1;
        }
        case ROP_HANDLER_Call_Generic: {
            if (depth >= 2) {
                return 0;
            }
            int first_arg = 0, self_present = 0, nargs = slot_opds;
            if (has_self) {
                if (slot_opds == argc) {
                    self_present = 1;
                }
                else if (slot_opds > 0 && slot_opds - 1 <= argc) {
                    first_arg = 1;
                    nargs = slot_opds - 1;
                }
                else if (slot_opds < argc) {
                    self_present = 1;
                }
                else {
                    return 0;
                }
            }
            if (nargs > argc) {
                return 0;
            }
            plan->self_present = (uint8_t)self_present;
            plan->first_arg = (uint8_t)first_arg;
            plan->filled_args = (uint8_t)nargs;
            if (nargs == argc && kwonly == 0) {
                plan->call_kind = MJ_INL_EXACT;
                return 1;
            }
            uint16_t dmask = (nargs < argc)
                ? (uint16_t)(((1u << argc) - (1u << nargs))) : 0;
            uint8_t dneed = (nargs < argc) ? (uint8_t)(argc - nargs) : 0;
            uint16_t kwmask = (kwonly > 0) ? (uint16_t)((1u << kwonly) - 1u) : 0;
            if (!extract_bind_plan_defaults(interp, live_func, code,
                                            dmask, dneed, kwmask, plan)) {
                return 0;
            }
            plan->call_kind = MJ_INL_PLAN;
            return 1;
        }
        case ROP_HANDLER_Call_BoundGeneral: {
            if (argc < 1) {
                return 0;
            }
            int first_arg = has_self ? 1 : 0;
            if (slot_opds < first_arg) {
                return 0;
            }
            int filled = 1 + (slot_opds - first_arg);
            if (filled > argc) {
                return 0;
            }
            uint16_t dmask = (filled < argc)
                ? (uint16_t)(((1u << argc) - (1u << filled))) : 0;
            uint8_t dneed = (filled < argc) ? (uint8_t)(argc - filled) : 0;
            uint16_t kwmask = (kwonly > 0) ? (uint16_t)((1u << kwonly) - 1u) : 0;
            if ((dmask != 0 || kwmask != 0) &&
                !extract_bind_plan_defaults(interp, live_func, code,
                                            dmask, dneed, kwmask, plan)) {
                return 0;
            }
            plan->call_kind = MJ_INL_BOUND;
            plan->self_present = 0;
            plan->first_arg = (uint8_t)first_arg;
            plan->filled_args = (uint8_t)filled;
            return 1;
        }
        case ROP_HANDLER_Add_PyMethod:
        case ROP_HANDLER_Binary_PyMethod: {
            const _PyFbBinary *bfb = (const _PyFbBinary *)plan->fb_ptr;
            if (kwonly != 0 || argc != 2 || type_ver == 0 || bfb == NULL ||
                bfb->rhs_kind > 2 || (bfb->rhs_kind == 0 && bfb->rhs_version == 0)) {
                return 0;
            }
            if ((head & IR_F_LOCAL_B) == 0 && (head & IR_F_LOCAL_C) == 0 &&
                IR_B(head) == IR_C(head)) {
                return 0;
            }
            plan->call_kind = MJ_INL_BINARY;
            plan->self_present = 0;
            plan->first_arg = 0;
            plan->filled_args = 2;
            plan->is_add = (uint8_t)(call_handler == ROP_HANDLER_Add_PyMethod);
            plan->bin_op = plan->is_add ? (uint8_t)NB_ADD : (uint8_t)IR_D(head);
            plan->rhs_version = bfb->rhs_version;
            plan->rhs_kind = (uint8_t)bfb->rhs_kind;
            return 1;
        }
        case ROP_HANDLER_GetAttr_Property:
            if (kwonly != 0 || argc != 1 || type_ver == 0 || plan->fb_ptr == NULL) {
                return 0;
            }
            plan->call_kind = MJ_INL_PROPERTY;
            plan->self_present = 0;
            plan->first_arg = 0;
            plan->filled_args = 1;
            return 1;
        case ROP_HANDLER_GetItem_Getitem: {
            const _PyFbBinary *bfb = (const _PyFbBinary *)plan->fb_ptr;
            if (kwonly != 0 || argc != 2 || type_ver == 0) {
                return 0;
            }
            if ((head & IR_F_LOCAL_B) == 0 && (head & IR_F_LOCAL_C) == 0 &&
                IR_B(head) == IR_C(head)) {
                return 0;
            }
            plan->call_kind = MJ_INL_GETITEM;
            plan->self_present = 0;
            plan->first_arg = 0;
            plan->filled_args = 2;
            plan->rhs_version = bfb != NULL ? bfb->rhs_version : 0;
            return 1;
        }
        default:
            return 0;
    }
}

/* Recognize the non-escaping `await coro(...)` idiom in the caller IR:
 *   call_w:   Call.{Generator,PlanGenerator,BoundGeneral,Generic,Kw.Plan} -> coro_slot
 *   w1:       Awaitable.Await(send_rcv_slot, coro_slot [non-local])
 *   w_const:  Const.Common[_T](send_rcv_slot + 2, CONSTANT_NONE)
 *   w_send:   Send.{Gen,Generic}(completed_slot, send_rcv_slot [non-local]) -> done_w
 */
static int
inl_match_sync_coro_await(const _PyCodeExec *caller_exec, uint32_t call_w,
                          uint32_t call_wlen, uint32_t *out_send_w,
                          uint32_t *out_done_w, uint16_t *out_completed_slot,
                          uint16_t *out_coro_slot, uint16_t *out_send_rcv_slot)
{
    if (caller_exec == NULL || caller_exec->code == NULL) {
        return 0;
    }
    const _PyIRWord *words = caller_exec->words;
    uint32_t nw = caller_exec->nwords;
    int nfixed = _PyCode_IRFixed(caller_exec->code);
    int nslots = _PyFrame_NumSlotsForCodeObject(caller_exec->code);
    uint16_t coro_slot = (uint16_t)IR_A(words[call_w]);
    if ((int)coro_slot < nfixed) {
        return 0;
    }

    uint32_t w1 = call_w + call_wlen;
    if (w1 >= nw) {
        return 0;
    }
    _PyIRWord await_w = words[w1];
    if (IR_HANDLER(await_w) != ROP_HANDLER_Awaitable_Await ||
        _PyIR_WordLength(await_w) != 1 ||
        (await_w & IR_F_LOCAL_B) != 0 ||
        IR_B(await_w) != coro_slot) {
        return 0;
    }
    uint16_t send_rcv_slot = (uint16_t)IR_A(await_w);
    if ((int)send_rcv_slot < nfixed || (int)send_rcv_slot + 2 >= nslots) {
        return 0;
    }

    uint32_t w_const = w1 + 1;
    if (w_const >= nw) {
        return 0;
    }
    _PyIRWord cw = words[w_const];
    int ch = IR_HANDLER(cw);
    uint32_t cidx = (uint32_t)IR_B(cw) | ((uint32_t)IR_C(cw) << 12);
    if ((ch != ROP_HANDLER_Const_Common && ch != ROP_HANDLER_Const_Common_T) ||
        _PyIR_WordLength(cw) != 1 ||
        IR_A(cw) != (uint32_t)(send_rcv_slot + 2) ||
        cidx != CONSTANT_NONE) {
        return 0;
    }

    uint32_t w_send = w_const + 1;
    if (w_send >= nw || w_send > 0xFFFFFu) {
        return 0;
    }
    _PyIRWord sw = words[w_send];
    int sh = IR_HANDLER(sw);
    if ((sh != ROP_HANDLER_Send_Gen && sh != ROP_HANDLER_Send_Generic) ||
        _PyIR_WordLength(sw) != 1 ||
        (sw & IR_F_LOCAL_B) != 0 ||
        IR_B(sw) != send_rcv_slot) {
        return 0;
    }
    int32_t done_w = _PyIR_StaticTarget(words, w_send);
    if (done_w <= (int32_t)w_send || (uint32_t)done_w >= nw ||
        (uint32_t)done_w > 0xFFFFFu) {
        return 0;
    }

    *out_send_w = w_send;
    *out_done_w = (uint32_t)done_w;
    *out_completed_slot = (uint16_t)IR_A(sw);
    *out_coro_slot = coro_slot;
    *out_send_rcv_slot = send_rcv_slot;
    return 1;
}

/* Validate live callee function/code/exec and extract call binding shape. */
static int
extract_call_target(const _PyIRWord *caller_words, uint32_t call_w,
                    int call_handler, uint32_t fver, uint32_t type_ver,
                    PyFunctionObject *known_func,
                    const _PyFbCallee *ce, const _PyBindPlan *bp,
                    const void *fb_ptr, int depth,
                    const _PyCodeExec *const *ancestors,
                    MJInlinePlan *plan)
{
    if (!_PyFunction_IsVersionValid(fver)) {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
    PyFunctionObject *live_func = NULL;
    PyCodeObject *code = NULL;
    const _PyCodeExec *exec = NULL;
    if (known_func != NULL && Py_IS_TYPE(known_func, &PyFunction_Type) &&
        known_func->func_version == fver) {
        live_func = known_func;
        code = (PyCodeObject *)live_func->func_code;
        if (code == NULL || !PyCode_Check(code)) {
            return 0;
        }
        exec = code->_co_exec;
    }
    else if (vslot->func != NULL && vslot->func->func_version == fver) {
        live_func = vslot->func;
        code = (PyCodeObject *)live_func->func_code;
        if (code == NULL || !PyCode_Check(code)) {
            return 0;
        }
        exec = code->_co_exec;
    }
    else if (vslot->code != NULL && PyCode_Check(vslot->code) &&
             ((PyCodeObject *)vslot->code)->co_version == fver) {
        live_func = NULL;
        code = (PyCodeObject *)vslot->code;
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
    if (exec != NULL && exec->code == code &&
        (exec->jit_lower_flags & (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
            _PyEXEC_F_FAST_LOWERED)
    {
        exec = _PyCode_TryUpgradeToOpt(_PyInterpreterState_GET(), code);
    }
    if (exec == NULL || exec->code != code || (ce != NULL && ce->exec != exec) ||
        !mj_callee_exec_is_stable(exec))
    {
        return 0;
    }
    for (int i = 0; i <= depth; i++) {
        if (ancestors[i] == exec) {
            return 0;
        }
    }
    int is_coro = (code->co_flags & (CO_GENERATOR | CO_COROUTINE |
                                     CO_ASYNC_GENERATOR)) == CO_COROUTINE;
    if (exec->nwords < 3 || exec->nwords > MJ_INLINE_MAX_WORDS ||
        code->co_nfreevars > MJ_INLINE_MAX_FREEVARS || code->co_ncellvars > 8 ||
        (code->co_flags & (CO_GENERATOR | CO_ASYNC_GENERATOR |
                           CO_VARARGS | CO_VARKEYWORDS)) != 0 ||
        (is_coro && code->co_ncellvars != 0) ||
        _PyCode_IsObserved(code)) {
        return 0;
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(code);
    if (nslots <= 0 || nslots > MJ_INLINE_MAX_SLOTS) {
        return 0;
    }
    if (code->co_nfreevars > 0 &&
        (code->co_nlocalsplus > nslots || code->co_nlocalsplus < code->co_nfreevars)) {
        return 0;
    }
    int argc = code->co_argcount;
    int kwonly = code->co_kwonlyargcount;
    int total_params = argc + kwonly;
    if (argc < 0 || kwonly < 0 || kwonly > 16 || total_params > MJ_INLINE_MAX_ARGS) {
        return 0;
    }
    _PyIRWord head = caller_words[call_w];
    uint32_t call_wlen = (uint32_t)_PyIR_WordLength(head);
    int slot_opds = 0;
    if (inl_is_noncall_handler(call_handler)) {
        if (is_coro) {
            return 0;
        }
        uint32_t expect_len = (call_handler == ROP_HANDLER_Binary_PyMethod) ? 2u : 1u;
        if (call_wlen != expect_len ||
            IR_HANDLER(exec->words[0]) != ROP_HANDLER_Start_Frame) {
            return 0;
        }
    }
    else {
        uint32_t total_opds = IR_C(head);
        slot_opds = _PyIR_CallSlotOperands(head);
        if (slot_opds < 0 ||
            (total_opds > 0 &&
             1u + (total_opds - 1u) / IR_OPERANDS_PER_WORD >= call_wlen) ||
            IR_HANDLER(exec->words[0]) != ROP_HANDLER_Start_Frame) {
            return 0;
        }
    }
    uint32_t sync_send_w = 0, sync_done_w = 0;
    uint16_t sync_completed_slot = 0;
    uint16_t sync_coro_slot = 0, sync_send_rcv_slot = 0;
    int start_w;
    if (is_coro) {
        if (call_handler != ROP_HANDLER_Call_Generator &&
            call_handler != ROP_HANDLER_Call_PlanGenerator &&
            call_handler != ROP_HANDLER_Call_BoundGeneral &&
            call_handler != ROP_HANDLER_Call_Generic &&
            call_handler != ROP_HANDLER_CallKw_Plan &&
            call_handler != ROP_HANDLER_CallKw_Generator) {
            return 0;
        }
        if (!inl_match_sync_coro_await(ancestors[depth], call_w, call_wlen,
                                       &sync_send_w, &sync_done_w,
                                       &sync_completed_slot,
                                       &sync_coro_slot, &sync_send_rcv_slot)) {
            return 0;
        }
        int ft = _PyCode_FirstTraceable(code);
        if (ft < 1 || (uint32_t)ft >= exec->nwords) {
            return 0;
        }
        int fth = IR_HANDLER(exec->words[ft]);
        if ((ft == 1 || ft == 2) &&
            (fth == ROP_HANDLER_Resume_Poll || fth == ROP_HANDLER_Resume_Warm)) {
            if (ft == 1) {
                start_w = _PyIR_StaticTarget(exec->words, 0);
            }
            else {
                uint32_t ftlen = (uint32_t)_PyIR_WordLength(exec->words[ft]);
                start_w = (ftlen > 0) ? (ft + (int)ftlen) : -1;
            }
            if (start_w < 2 || (uint32_t)start_w >= exec->nwords) {
                return 0;
            }
        }
        else {
            start_w = ft;
        }
    }
    else {
        int w1_h = IR_HANDLER(exec->words[1]);
        if (w1_h == ROP_HANDLER_Resume_Poll || w1_h == ROP_HANDLER_Resume_Warm) {
            start_w = _PyIR_StaticTarget(exec->words, 0);
            if (start_w < 2 || (uint32_t)start_w >= exec->nwords) {
                return 0;
            }
        }
        else {
            /* Start.Frame only skips words[1] when words[1] is Resume.Poll/Warm.
             * For callees with cellvars, words[1..] are CellMake.Wrap prologue
             * words that must execute before the Resume word. */
            start_w = 1;
        }
    }

    memset(plan, 0, sizeof(*plan));
    plan->exec = exec;
    plan->code = code;
    plan->func_version = fver;
    plan->type_version = type_ver;
    plan->fb_ptr = fb_ptr;
    plan->is_sync_coro = (uint8_t)is_coro;
    plan->sync_coro_send_w = sync_send_w;
    plan->sync_coro_done_w = sync_done_w;
    plan->sync_coro_completed_slot = sync_completed_slot;
    plan->sync_coro_slot = sync_coro_slot;
    plan->sync_coro_send_rcv_slot = sync_send_rcv_slot;
    plan->argc = (uint8_t)argc;
    plan->kwonly_count = (uint8_t)kwonly;
    plan->total_params = (uint8_t)total_params;
    plan->nfreevars = (uint8_t)code->co_nfreevars;
    plan->ncellvars = (uint8_t)code->co_ncellvars;
    plan->free_base = code->co_nfreevars > 0
        ? (uint16_t)(code->co_nlocalsplus - code->co_nfreevars) : 0;
    plan->nslots = (uint16_t)nslots;
    plan->max_mat_slots = (uint16_t)(nslots + FRAME_SPECIALS_SIZE);
    plan->start_w = (uint32_t)start_w;
    plan->max_depth_used = (uint8_t)(depth + 1);
    plan->caller_in_loop = (uint8_t)(
        depth == 0
        ? inl_site_in_caller_loop(ancestors[0], call_w)
        : (ancestors[0] != NULL && ancestors[0]->jit_has_loop != 0));
    plan->tiny_caller = (uint8_t)(
        ancestors[0] != NULL && ancestors[0]->nwords <= 16u);
    plan->commit_start_w = -1;
    plan->trailing_get_w = -1;
    uint32_t next_cw = is_coro ? sync_done_w : (call_w + call_wlen);
    if (ancestors[depth] != NULL && next_cw < ancestors[depth]->nwords) {
        _PyIRWord nw = caller_words[next_cw];
        int nh = IR_HANDLER(nw);
        int dst_slot = is_coro ? (int)sync_completed_slot : (int)IR_A(head);
        if ((nh == ROP_HANDLER_Unpack_Tuple || nh == ROP_HANDLER_Unpack_List ||
             nh == ROP_HANDLER_Unpack_Generic ||
             nh == ROP_HANDLER_GetItem_TupleIndex ||
             nh == ROP_HANDLER_GetItem_TupleIndex_TTL ||
             nh == ROP_HANDLER_GetItem_TupleIndex_TLL) &&
            (int)IR_B(nw) == dst_slot) {
            plan->caller_unpacks = 1;
        }
    }
    if (code->co_ncellvars > 0 || is_coro) {
        plan->use_owned = 1;
    }
    if (!extract_call_binding(interp, live_func, code, head, slot_opds,
                              call_handler, type_ver, ce, bp, depth, plan)) {
        return 0;
    }
    if (is_coro) {
        plan->sync_coro_bind_kind = (uint8_t)plan->call_kind;
        plan->call_kind = MJ_INL_SYNC_CORO;
    }
    return 1;
}

static int
has_prior_deque_pop_getmethod(const _PyCodeExec *exec, uint32_t cw,
                              const _PyCollectionsDequeAppendInfo *dq)
{
    if (dq->popleft_descr_word == 0 && dq->pop_descr_word == 0) {
        return 0;
    }
    for (uint32_t u = 0; u < cw; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(exec->words[u]);
        if (ulen == 0 || u + ulen > cw) {
            break;
        }
        int uh = IR_HANDLER(exec->words[u]);
        u += ulen;
        if (_PyIR_DeclaredArm(uh) != ROP_HANDLER_GetMethod_NoDict) {
            continue;
        }
        const _PyJitTpl *ut = template_of(uh);
        if (ut == NULL) {
            continue;
        }
        uint32_t gw = u - ulen;
        for (int oi = 0; oi < ut->noperands; oi++) {
            const _PyJitTplOperand *oo = TPL_OPERAND(ut, oi);
            if (oo->kind != _PyJIT_TPLOPD_FB) {
                continue;
            }
            uint32_t afb_idx = (uint32_t)field_bits(
                &exec->words[gw], oo->offset, oo->bits);
            if (afb_idx == IR_FB_SHARED) {
                continue;
            }
            const _PyFbHeader *afh = _PyIR_FbEntry(exec->words, afb_idx);
            if (afh != NULL && afh->kind == FB_ATTR &&
                ((const _PyFbAttr *)afh)->type_version == dq->deque_type_version) {
                uintptr_t cv = (uintptr_t)_PyValue_Word(
                    _PyValueGuarded_Load(((const _PyFbAttr *)afh)->class_value));
                if ((dq->popleft_descr_word != 0 && cv == dq->popleft_descr_word) ||
                    (dq->pop_descr_word != 0 && cv == dq->pop_descr_word)) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int
can_commit_tail_deque_call(const _PyCodeExec *exec, uint32_t cw, int h,
                           uint8_t *out_kind)
{
    int arm = _PyIR_DeclaredArm(h);
    if (arm != ROP_HANDLER_Call_DescriptorFast) {
        return 0;
    }
    _PyIRWord head = exec->words[cw];
    if (!_PyIR_CallHasSelf(head)) {
        return 0;
    }
    int total = (int)IR_C(head);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyCollectionsDequeAppendInfo dq;
    if (!_PyCollections_GetDequeAppendInfo(interp, &dq) ||
        dq.deque_type_version == 0) {
        return 0;
    }
    if (total == 2) {
        uint32_t fb_idx = IR_D(head);
        if (fb_idx == IR_FB_SHARED) {
            return 0;
        }
        const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
        if (fh == NULL || fh->kind != FB_CALL) {
            return 0;
        }
        _PyJitIntrinsicMatch match;
        if (_PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_METHOD,
                                  _PyJIT_INTRIN_DESCR_EXT, 1, NULL,
                                  _PyJIT_NO_REF, (const _PyFbCall *)fh,
                                  &match) &&
            match.desc->id == _PyJIT_INTRIN_DEQUE_APPEND) {
            *out_kind = 1;
            return 1;
        }
        return 0;
    }
    if (total == 1 && has_prior_deque_pop_getmethod(exec, cw, &dq)) {
        *out_kind = 2;
        return 1;
    }
    return 0;
}

/* Scan a straight-line AttrWrite.Shape or atomic deque commit tail (Mode 0). */
static int
analyze_commit_tail(const _PyCodeExec *exec, uint32_t cw, MJInlinePlan *plan)
{
    plan->commit_start_w = (int32_t)cw;
    plan->commit_kind = 0;
    plan->commit_call_w = -1;
    uint32_t tw = cw;
    int saw_trailing_get = 0;
    int reached_ret = 0;
    uint8_t dkind = 0;
    if (can_commit_tail_deque_call(exec, cw, IR_HANDLER(exec->words[cw]), &dkind)) {
        uint32_t tlen = plan->wlen[cw];
        uint32_t rw = cw + tlen;
        uint32_t retire_w = UINT32_MAX;
        /* deque.append (dkind == 1) always returns immortal None, so a
         * trailing single-slot Retire.Close on its discarded destination slot
         * is a no-op before Return.Empty. */
        if (dkind == 1 && rw < exec->nwords && plan->is_head[rw] &&
            IR_HANDLER(exec->words[rw]) == ROP_HANDLER_Retire_Close) {
            int first = 0, count = 0;
            if (_PyIR_SpanBoundsForHandle(&exec->words[rw],
                                          ROP_HANDLER_Retire_Close,
                                          _PyIR_SpanHandle(0),
                                          &first, &count) &&
                count == 1 &&
                _PyIR_SpanElement(&exec->words[rw], ROP_HANDLER_Retire_Close, 0) ==
                    (int)IR_A(exec->words[cw])) {
                retire_w = rw;
                rw += plan->wlen[rw];
            }
        }
        if (rw >= exec->nwords || !plan->is_head[rw] ||
            IR_HANDLER(exec->words[rw]) != ROP_HANDLER_Return_Empty) {
            return 0;
        }
        if ((retire_w != UINT32_MAX && plan->reach[retire_w]) ||
            plan->reach[rw]) {
            return 0;
        }
        if (retire_w != UINT32_MAX &&
            IR_A(exec->words[rw]) == IR_A(exec->words[cw])) {
            return 0;
        }
        if (dkind == 2 && IR_A(exec->words[rw]) != IR_A(exec->words[cw])) {
            return 0;
        }
        plan->is_commit_tail[cw] = 1;
        plan->reach[cw] = 1;
        plan->eff_handler[cw] = (uint16_t)IR_HANDLER(exec->words[cw]);
        if (retire_w != UINT32_MAX) {
            plan->is_commit_tail[retire_w] = 1;
            plan->reach[retire_w] = 1;
            plan->eff_handler[retire_w] = ROP_HANDLER_Retire_Close;
        }
        plan->is_commit_tail[rw] = 1;
        plan->reach[rw] = 1;
        plan->eff_handler[rw] = ROP_HANDLER_Return_Empty;
        plan->commit_kind = dkind;
        plan->commit_call_w = (int32_t)cw;
        plan->commit_ret_slot = (uint16_t)IR_A(exec->words[rw]);
        plan->nreturns++;
        return 1;
    }
    int saw_slot_write = 0;
    while (tw < exec->nwords && plan->is_head[tw]) {
        if (tw != cw && plan->reach[tw]) {
            return 0;
        }
        int th = IR_HANDLER(exec->words[tw]);
        uint32_t tlen = plan->wlen[tw];
        plan->is_commit_tail[tw] = 1;
        plan->reach[tw] = 1;
        plan->eff_handler[tw] = (uint16_t)th;
        if (is_attrwrite_shape_handler(th) || is_attrwrite_slot_handler(th)) {
            if (saw_trailing_get || plan->nwrites >= MJ_INLINE_MAX_WRITES) {
                return 0;
            }
            _PyIRWord w0 = exec->words[tw];
            uint32_t afb_idx = IR_D(w0);
            if (afb_idx == IR_FB_SHARED) return 0;
            const _PyFbHeader *afh = _PyIR_FbEntry(exec->words, afb_idx);
            if (afh == NULL || afh->kind != FB_ATTR) return 0;
            const _PyFbAttr *afb = (const _PyFbAttr *)afh;
            int is_slot = is_attrwrite_slot_handler(th);
            if (afb->type_version == 0 ||
                (is_slot && afb->offset < (uint32_t)sizeof(PyObject))) {
                return 0;
            }
            MJInlineWrite *wr = &plan->writes[plan->nwrites++];
            wr->w = tw;
            wr->obj_slot = (uint16_t)IR_A(w0);
            wr->val_slot = (uint16_t)IR_C(w0);
            wr->type_version = afb->type_version;
            wr->shape = is_slot ? UINT32_MAX : afb->shape;
            wr->offset = afb->offset;
            if (is_slot) {
                saw_slot_write = 1;
            }
            tw += tlen;
            continue;
        }
        if ((is_getattr_shape_handler(th) || is_getattr_polyshape_handler(th)) &&
            !saw_trailing_get && !saw_slot_write) {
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

static int
inl_mark_mat_only(MJInlinePlan *plan, uint32_t cw, int owned_mode)
{
    if (cw == plan->start_w || (!owned_mode && plan->commit_start_w >= 0)) {
        return 0;
    }
    plan->mat_only[cw] = 1;
    plan->leader[cw] = 1;
    return 1;
}

static int
inl_cfg_visit_nested_call(MJInlinePlan *plan, uint32_t cw, int h, uint32_t len,
                          int depth, const _PyCodeExec *const *next_ancestors,
                          int owned_mode, uint32_t *q, int *qt)
{
    const _PyCodeExec *exec = plan->exec;
    /* Do not inline a callee whose body calls back into itself or an ancestor
     * (direct/mutual recursion): marking a recursive call mat_only turns
     * zero-handoff JIT-to-JIT calls into per-step frame materializations. */
    if (h == ROP_HANDLER_Call_Exact || h == ROP_HANDLER_Call_BoundExact ||
        h == ROP_HANDLER_Call_Init || h == ROP_HANDLER_Call_Generator) {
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
    }
    else if (inl_is_noncall_handler(h)) {
        uint32_t fb_idx = (h == ROP_HANDLER_Binary_PyMethod)
            ? (uint32_t)(exec->words[cw + 1] & 0xFFFFu)
            : (uint32_t)IR_D(exec->words[cw]);
        if (fb_idx != IR_FB_SHARED) {
            const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
            PyFunctionObject *fn = NULL;
            if (fh != NULL && fh->kind == FB_BINARY &&
                (h == ROP_HANDLER_Binary_PyMethod || h == ROP_HANDLER_Add_PyMethod)) {
                uint32_t op = (h == ROP_HANDLER_Add_PyMethod)
                    ? (uint32_t)NB_ADD : (uint32_t)IR_D(exec->words[cw]);
                fn = inl_resolve_live_binary_method((const _PyFbBinary *)fh, op);
            }
            else if (fh != NULL && fh->kind == FB_ATTR &&
                     h == ROP_HANDLER_GetAttr_Property) {
                const _PyFbAttr *afb = (const _PyFbAttr *)fh;
                PyValueBorrow fv = _PyValueGuarded_Load(afb->class_value);
                if (PyValue_IsObject(fv) &&
                    _PyMethodInline_AttrClassValueLive(afb->type_version, fv) &&
                    Py_IS_TYPE(PyValue_AsKnownObjectBorrow(fv), &PyFunction_Type)) {
                    fn = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(fv);
                }
            }
            if (fn != NULL && Py_IS_TYPE(fn, &PyFunction_Type) &&
                fn->func_code != NULL && PyCode_Check(fn->func_code)) {
                const _PyCodeExec *ce = ((PyCodeObject *)fn->func_code)->_co_exec;
                for (int ai = 0; ai <= depth + 1; ai++) {
                    if (ce == next_ancestors[ai]) {
                        return 0;
                    }
                }
            }
        }
    }
    MJInlinePlan nested;
    int allow_nested_owned = (owned_mode && depth == 0 && cw <= 0xFFFFFu);
    if (_PyMethodInline_AnalyzeCallee(exec->words, cw, h, depth + 1,
                                      allow_nested_owned, next_ancestors,
                                      &nested) &&
        ((!nested.use_owned && (nested.commit_start_w < 0 || owned_mode)) ||
         (allow_nested_owned && nested.use_owned))) {
        /* Refuse nested inlining cleanly before committing when cumulative EBB
         * template-slot demand across the outer frame and nested callee chain
         * would exceed MJ_EBB_MAX_TPL. */
        uint32_t outer_own_tpl;
        if (owned_mode) {
            outer_own_tpl = (uint32_t)plan->nslots + 2u +
                (plan->call_kind == MJ_INL_INIT ? 1u : 0u) + 1u;
        }
        else if (plan->has_branches || nested.has_branches ||
                 nested.use_owned || plan->nreturns > 1) {
            outer_own_tpl = (uint32_t)plan->nslots + 2u;
        }
        else {
            outer_own_tpl = 0u;
        }
        if (outer_own_tpl + (uint32_t)nested.max_tpl_slots > MJ_EBB_MAX_TPL) {
            return inl_mark_mat_only(plan, cw, owned_mode);
        }
        plan->is_nested_call[cw] = 1;
        plan->eff_handler[cw] = (uint16_t)h;
        if (nested.max_tpl_slots > plan->nested_max_tpl_slots) {
            plan->nested_max_tpl_slots = nested.max_tpl_slots;
        }
        if (nested.has_branches || nested.use_owned) {
            plan->has_branches = 1;
        }
        if (nested.may_alloc) {
            plan->may_alloc = 1;
        }
        if (nested.has_user_exc_handler) {
            plan->has_user_exc_handler = 1;
        }
        if (nested.call_kind == MJ_INL_INIT || nested.has_nested_init) {
            plan->has_nested_init = 1;
        }
        uint32_t nh = (uint32_t)plan->nested_hot_bytes + (uint32_t)nested.est_hot_bytes;
        uint32_t nc = (uint32_t)plan->nested_cold_bytes + (uint32_t)nested.est_cold_bytes;
        plan->nested_hot_bytes = nh > UINT16_MAX ? UINT16_MAX : (uint16_t)nh;
        plan->nested_cold_bytes = nc > UINT16_MAX ? UINT16_MAX : (uint16_t)nc;
        if (nested.max_depth_used > plan->max_depth_used) {
            plan->max_depth_used = nested.max_depth_used;
        }
        if (nested.use_owned) {
            uint16_t chain_slots = (uint16_t)(
                plan->nslots + FRAME_SPECIALS_SIZE + nested.max_mat_slots);
            if (chain_slots > plan->max_mat_slots) {
                plan->max_mat_slots = chain_slots;
            }
        }
        uint32_t next_w = nested.is_sync_coro ? nested.sync_coro_done_w : (cw + len);
        plan->nested_next_w[cw] = (uint16_t)next_w;
        plan->nested_send_w[cw] = nested.is_sync_coro
            ? (uint16_t)nested.sync_coro_send_w
            : 0;
        plan->nested_dst_slot[cw] = nested.is_sync_coro
            ? nested.sync_coro_completed_slot
            : (uint16_t)IR_A(exec->words[cw]);
        if (next_w >= exec->nwords || !plan->is_head[next_w]) {
            return 0;
        }
        if (!plan->reach[next_w]) {
            plan->reach[next_w] = 1;
            q[(*qt)++] = next_w;
        }
        return 1;
    }
    return inl_mark_mat_only(plan, cw, owned_mode);
}

static inline int
inl_raw_is_raise(int h)
{
    return h == ROP_HANDLER_Raise_Throw ||
           h == ROP_HANDLER_Reraise_Plain ||
           h == ROP_HANDLER_Reraise_Origin;
}

static inline int
inl_raw_is_uncond_jump(int h)
{
    return h == ROP_HANDLER_Jump_Direct ||
           h == ROP_HANDLER_Jump_Trailing ||
           h == ROP_HANDLER_Jump_Poll ||
           h == ROP_HANDLER_Jump_Warm ||
           h == ROP_HANDLER_Jump_Observed;
}

static inline int
inl_raw_is_return(int h)
{
    return h == ROP_HANDLER_Return_Empty ||
           h == ROP_HANDLER_Return_Ordinary ||
           h == ROP_HANDLER_Return_Observed ||
           h == ROP_HANDLER_Return_External ||
           h == ROP_HANDLER_Return_Generator ||
           h == ROP_HANDLER_Return_GeneratorEmpty;
}

static inline int
inl_is_coro_suspend_handler(int h)
{
    int fam = _PyIR_HandlerFamily[h];
    return fam == ROP_FAMILY_Yield ||
           fam == ROP_FAMILY_YieldFrom ||
           fam == ROP_FAMILY_Send ||
           fam == ROP_FAMILY_Awaitable ||
           fam == ROP_FAMILY_AsyncIterNext ||
           fam == ROP_FAMILY_AsyncIterOpen ||
           fam == ROP_FAMILY_CleanupThrow ||
           fam == ROP_FAMILY_EndAsyncFor;
}

/* Compute raw_live[cw] = 1 iff word cw can reach a normal Return or a loop
 * backedge in the raw callee CFG (ignoring mat_only).  Words with raw_live == 0
 * are provably cold error/raise-only blocks. */
static void
inl_compute_raw_live_words(const MJInlinePlan *plan, uint8_t *raw_live)
{
    const _PyCodeExec *exec = plan->exec;
    uint32_t nw = exec->nwords;
    memset(raw_live, 0, nw);
    for (uint32_t cw = plan->start_w; cw < nw; cw++) {
        if (!plan->is_head[cw]) {
            continue;
        }
        int rh = IR_HANDLER(exec->words[cw]);
        int tgt = _PyIR_StaticTarget(exec->words, cw);
        if (inl_raw_is_return(rh) ||
            rh == ROP_HANDLER_Jump_Warm || rh == ROP_HANDLER_Jump_Poll ||
            (tgt >= 0 && (uint32_t)tgt <= cw)) {
            raw_live[cw] = 1;
        }
    }
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int32_t cw = (int32_t)nw - 1; cw >= (int32_t)plan->start_w; cw--) {
            if (!plan->is_head[cw] || raw_live[cw]) {
                continue;
            }
            int rh = IR_HANDLER(exec->words[cw]);
            if (inl_raw_is_raise(rh)) {
                continue;
            }
            int ok = 0;
            int tgt = _PyIR_StaticTarget(exec->words, (uint32_t)cw);
            if (tgt >= 0 && (uint32_t)tgt < nw && raw_live[tgt]) {
                ok = 1;
            }
            if (!ok && !inl_raw_is_uncond_jump(rh)) {
                uint32_t next_w = (uint32_t)cw + plan->wlen[cw];
                if (next_w < nw && raw_live[next_w]) {
                    ok = 1;
                }
            }
            if (ok) {
                raw_live[cw] = 1;
                changed = 1;
            }
        }
    }
}

/* Collapse provably cold error/raise-only blocks (!raw_live) to mat_only
 * before hot-word budgeting, and recompute reachability stopping at mat_only. */
static int
inl_prune_cold_error_words(MJInlinePlan *plan, const uint8_t *raw_live)
{
    const _PyCodeExec *exec = plan->exec;
    uint32_t nw = exec->nwords;
    if (!raw_live[plan->start_w]) {
        return 0;
    }
    for (uint32_t cw = plan->start_w + 1; cw < nw; cw++) {
        if (plan->reach[cw] && !plan->mat_only[cw] && !raw_live[cw]) {
            plan->mat_only[cw] = 1;
            plan->leader[cw] = 1;
        }
    }
    uint8_t new_reach[MJ_INLINE_MAX_WORDS];
    memset(new_reach, 0, nw);
    uint32_t q[MJ_INLINE_MAX_WORDS];
    int qh = 0, qt = 0;
    new_reach[plan->start_w] = 1;
    q[qt++] = plan->start_w;
    while (qh < qt) {
        uint32_t cw = q[qh++];
        if (plan->mat_only[cw] ||
            inl_is_return_handler(plan, (int)plan->eff_handler[cw])) {
            continue;
        }
        int h = (int)plan->eff_handler[cw];
        if (h == ROP_HANDLER_Jump_Direct ||
            h == ROP_HANDLER_Jump_Warm ||
            h == ROP_HANDLER_Jump_Poll) {
            int tgt = _PyIR_StaticTarget(exec->words, cw);
            if (tgt >= 0 && (uint32_t)tgt < nw && !new_reach[tgt]) {
                new_reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
            continue;
        }
        if (!plan->is_nested_call[cw] &&
            h != ROP_HANDLER_GetAttr_PointerSlot &&
            !is_attrwrite_slot_handler(h)) {
            int tgt = _PyIR_StaticTarget(exec->words, cw);
            if (tgt >= 0 && (uint32_t)tgt < nw && !new_reach[tgt]) {
                new_reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
        }
        uint32_t next_w = (plan->is_nested_call[cw] && plan->nested_next_w[cw] != 0)
            ? (uint32_t)plan->nested_next_w[cw]
            : (cw + plan->wlen[cw]);
        if (next_w < nw && !new_reach[next_w]) {
            new_reach[next_w] = 1;
            q[qt++] = next_w;
        }
    }
    memcpy(plan->reach, new_reach, nw);
    return 1;
}

static inline void
inl_record_slot_write(MJInlinePlan *plan, int sl, int tp, uint32_t *written)
{
    if (sl >= 0 && sl < (int)plan->nslots) {
        plan->vslot_touched[sl] = 1;
    }
    if (sl >= 0 && sl < tp && tp <= 32) {
        *written |= (1u << sl);
    }
}

static void
inl_mark_tpl_span_written(MJInlinePlan *plan, const _PyJitTpl *t,
                          const uint64_t *opd, const _PyIRWord *wp,
                          int span_opd, int n, int total_params,
                          uint32_t *written)
{
    for (int k = 0; k < n; k++) {
        int sl = tpl_span_slot(t, opd, wp, span_opd, k);
        inl_record_slot_write(plan, sl, total_params, written);
    }
}

static void
inl_mark_tpl_written_op(MJInlinePlan *plan, const _PyJitTpl *t,
                        const uint64_t *opd, const uint8_t *opd_local,
                        const _PyIRWord *wp, const _PyJitTplOp *op,
                        int total_params, uint32_t *written)
{
    switch (op->code) {
        case _PyJIT_TPL_HOME_WRITE:
        case _PyJIT_TPL_EVICT:
            inl_record_slot_write(plan, (int)opd[op->aux], total_params,
                                  written);
            break;
        case _PyJIT_TPL_TAKE:
        case _PyJIT_TPL_HOME_TAKE:
        case _PyJIT_TPL_HOME_CLEAR:
            if (!opd_local[op->aux]) {
                inl_record_slot_write(plan, (int)opd[op->aux], total_params,
                                      written);
            }
            break;
        case _PyJIT_TPL_RETIRE:
            for (int j = 0; j < op->nargs; j++) {
                int idx = TPL_ARG(t, op, j)->index;
                if (!opd_local[idx]) {
                    inl_record_slot_write(plan, (int)opd[idx], total_params,
                                          written);
                }
            }
            break;
        case _PyJIT_TPL_MOVE_HOMES:
            inl_mark_tpl_span_written(plan, t, opd, wp, op->flags,
                                      (int)opd[op->aux], total_params, written);
            inl_mark_tpl_span_written(plan, t, opd, wp, op->aux,
                                      (int)opd[op->aux], total_params, written);
            break;
        case _PyJIT_TPL_COPY_HOMES:
        case _PyJIT_TPL_PUBLISH_ITEMS:
        case _PyJIT_TPL_TAKE_HOMES:
            inl_mark_tpl_span_written(plan, t, opd, wp, op->aux,
                                      (int)opd[op->aux], total_params, written);
            break;
        case _PyJIT_TPL_ARGS_SPEND: {
            int nops = _PyIR_CallSlotOperands(wp[0]);
            for (int ci = 0; ci < nops; ci++) {
                if (!_PyIR_CallOperandIsLocal(wp, ci)) {
                    int sl = _PyIR_CallOperand(wp, ci);
                    inl_record_slot_write(plan, sl, total_params, written);
                }
            }
            break;
        }
        default:
            break;
    }
}

static void
inl_mark_tpl_written_slots(MJInlinePlan *plan, uint32_t cw, int eff_h,
                           int total_params, uint32_t *written)
{
    const _PyCodeExec *exec = plan->exec;
    const _PyJitTpl *t = template_of(eff_h);
    if (t == NULL) {
        memset(plan->vslot_touched, 1, plan->nslots);
        *written = ~0u;
        return;
    }
    const _PyIRWord *wp = &exec->words[cw];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(wp[0]);
    uint64_t opd[_PyJIT_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyJIT_TPL_MAX_OPERANDS];
    memset(opd, 0, sizeof(opd));
    memset(opd_local, 0, sizeof(opd_local));
    for (int i = 0; i < t->noperands; i++) {
        const _PyJitTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyJIT_TPLOPD_CALL_HOME) {
            int idx = _PyIR_CallHasSelf(wp[0]) + (int)o->offset - 1;
            if (idx >= 0 && idx < _PyIR_CallSlotOperands(wp[0])) {
                opd[i] = (uint64_t)_PyIR_CallOperand(wp, idx);
                opd_local[i] = 0;
            }
            continue;
        }
        if ((uint32_t)(o->offset + o->bits) > wlen * 64u) {
            continue;
        }
        uint64_t v = field_bits(wp, o->offset, o->bits);
        opd[i] = (o->kind == _PyJIT_TPLOPD_HOME) ? (v + o->part) : v;
        if (o->kind == _PyJIT_TPLOPD_HOME) {
            opd_local[i] = (uint8_t)(
                o->local == 1 || (o->local == 0 && ((wp[0] >> o->flag) & 1)));
        }
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
        for (int oi = 0; oi < b->nops; oi++) {
            inl_mark_tpl_written_op(plan, t, opd, opd_local, wp,
                                    TPL_OP(t, b->ops + oi), total_params,
                                    written);
        }
    }
}

static inline int
is_testbranch_set_contains(int h)
{
    return h == ROP_HANDLER_TestBranch_Set_CONTAINS ||
           h == ROP_HANDLER_TestBranch_Set_CONTAINS_TT;
}

static inline int
is_truth_plain_handler(int h)
{
    return h == ROP_HANDLER_Truth_Plain ||
           h == ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_FALSE ||
           h == ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_TRUE;
}

static inline int
is_truth_slot_deque_handler(int h)
{
    return h == ROP_HANDLER_Truth_Slot ||
           h == ROP_HANDLER_BranchTruth_Slot_BRANCH_IF_FALSE ||
           h == ROP_HANDLER_BranchTruth_Slot_BRANCH_IF_TRUE;
}

static int
can_inline_truth_plain(const _PyCodeExec *exec, uint32_t cw, int h)
{
    _PyIRWord w0 = exec->words[cw];
    uint32_t fb_idx = (h == ROP_HANDLER_Truth_Plain)
        ? (uint32_t)IR_D(w0) : (uint32_t)IR_B(w0);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
    if (fh == NULL || fh->kind != FB_UNARY) {
        return 0;
    }
    return ((const _PyFbUnary *)fh)->type_version != 0;
}

static int
can_inline_truth_slot_deque(const _PyCodeExec *exec, uint32_t cw, int h)
{
    _PyIRWord w0 = exec->words[cw];
    uint32_t fb_idx = (h == ROP_HANDLER_Truth_Slot)
        ? (uint32_t)IR_D(w0) : (uint32_t)IR_B(w0);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
    if (fh == NULL || fh->kind != FB_UNARY) {
        return 0;
    }
    uint32_t tv = ((const _PyFbUnary *)fh)->type_version;
    if (tv == 0) {
        return 0;
    }
    _PyCollectionsDequeAppendInfo dq;
    return _PyCollections_GetDequeAppendInfo(_PyInterpreterState_GET(), &dq) &&
           dq.deque_type_version != 0 && tv == dq.deque_type_version;
}

static int
is_pure_len_builtin_word(const _PyCodeExec *exec, uint32_t cw, int h)
{
    if (_PyIR_DeclaredArm(h) != ROP_HANDLER_Call_Bound1) {
        return 0;
    }
    _PyIRWord w0 = exec->words[cw];
    int has_self = _PyIR_CallHasSelf(w0);
    if ((int)IR_C(w0) != has_self + 1) {
        return 0;
    }
    uint32_t fb_idx = IR_D(w0);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    if (cfb->bound.def == NULL || cfb->bound.binding == NULL) {
        return 0;
    }
    _PyJitIntrinsicMatch match;
    return _PyJitIntrinsic_Match(_PyInterpreterState_GET(), _PyJIT_INTRIN_METHOD,
                                 _PyJIT_INTRIN_BOUND1, 1, NULL, _PyJIT_NO_REF,
                                 cfb, &match) &&
           match.desc->id == _PyJIT_INTRIN_LEN;
}

/* Pre-compute both plan->ro_param_mask and plan->vslot_touched[] across ALL
 * reachable non-mat_only words before any block emission so return-block
 * retirement never misses loop-assigned or out-of-order locals. */
static void
inl_compute_slot_writes(MJInlinePlan *plan)
{
    int tp = (int)plan->total_params;
    const _PyCodeExec *exec = plan->exec;
    PyCodeObject *code = plan->code;
    uint32_t written = 0;
    for (int s = 0; s < code->co_nlocalsplus; s++) {
        if ((_PyLocals_GetKind(code->co_localspluskinds, s) & CO_FAST_CELL) != 0) {
            inl_record_slot_write(plan, s, tp, &written);
        }
    }
    if (plan->trailing_get_w >= 0) {
        inl_record_slot_write(plan, (int)plan->trailing_dst, tp, &written);
    }
    for (uint32_t cw = plan->start_w; cw < exec->nwords; cw++) {
        if (!plan->reach[cw] || plan->mat_only[cw]) {
            continue;
        }
        int h = (int)plan->eff_handler[cw];
        _PyIRWord w0 = exec->words[cw];
        if (h == ROP_HANDLER_Jump_Direct ||
            h == ROP_HANDLER_Jump_Warm ||
            h == ROP_HANDLER_Jump_Poll ||
            h == ROP_HANDLER_Resume_Warm ||
            h == ROP_HANDLER_Resume_Poll) {
            continue;
        }
        if (inl_is_return_handler(plan, h)) {
            if ((w0 & IR_F_LOCAL_A) == 0) {
                inl_record_slot_write(plan, (int)IR_A(w0), tp, &written);
            }
            continue;
        }
        if (plan->is_nested_call[cw]) {
            inl_record_slot_write(plan, (int)IR_A(w0), tp, &written);
            inl_record_slot_write(plan, (int)plan->nested_dst_slot[cw], tp,
                                  &written);
            if ((w0 & IR_F_LOCAL_B) == 0 || h == ROP_HANDLER_Call_Init) {
                inl_record_slot_write(plan, (int)IR_B(w0), tp, &written);
            }
            if (plan->nested_send_w[cw] != 0) {
                uint32_t send_w = (uint32_t)plan->nested_send_w[cw];
                if (send_w < exec->nwords) {
                    _PyIRWord sw = exec->words[send_w];
                    int rcv = (int)IR_B(sw);
                    int sslots[4] = {(int)IR_A(sw), rcv, rcv + 1, rcv + 2};
                    for (int si = 0; si < 4; si++) {
                        if (sslots[si] >= 0 && sslots[si] < (int)plan->nslots) {
                            plan->vslot_touched[sslots[si]] = 1;
                        }
                    }
                }
            }
            if (inl_is_noncall_handler(h)) {
                if (h != ROP_HANDLER_GetAttr_Property &&
                    (w0 & IR_F_LOCAL_C) == 0) {
                    inl_record_slot_write(plan, (int)IR_C(w0), tp, &written);
                }
            }
            else {
                int nops = _PyIR_CallSlotOperands(w0);
                for (int oi = 0; oi < nops; oi++) {
                    if (!_PyIR_CallOperandIsLocal(&exec->words[cw], oi)) {
                        int sl = _PyIR_CallOperand(&exec->words[cw], oi);
                        inl_record_slot_write(plan, sl, tp, &written);
                    }
                }
            }
            continue;
        }
        if (plan->is_builtin_call[cw]) {
            inl_record_slot_write(plan, (int)IR_A(w0), tp, &written);
            if ((w0 & IR_F_LOCAL_B) == 0) {
                inl_record_slot_write(plan, (int)IR_B(w0), tp, &written);
            }
            int nops = _PyIR_CallSlotOperands(w0);
            int mutates_self = (plan->is_builtin_call[cw] == 2);
            for (int oi = 0; oi < nops; oi++) {
                if ((mutates_self && oi == 0) ||
                    !_PyIR_CallOperandIsLocal(&exec->words[cw], oi)) {
                    int sl = _PyIR_CallOperand(&exec->words[cw], oi);
                    inl_record_slot_write(plan, sl, tp, &written);
                }
            }
            continue;
        }
        if (is_testbranch_set_contains(h)) {
            int local_a = (h == ROP_HANDLER_TestBranch_Set_CONTAINS) &&
                          ((w0 & IR_F_LOCAL_A) != 0);
            int local_b = (h == ROP_HANDLER_TestBranch_Set_CONTAINS) &&
                          ((w0 & IR_F_LOCAL_B) != 0);
            if (!local_a) {
                inl_record_slot_write(plan, (int)IR_A(w0), tp, &written);
            }
            if (!local_b) {
                inl_record_slot_write(plan, (int)IR_B(w0), tp, &written);
            }
            continue;
        }
        if (h == ROP_HANDLER_GetAttr_PointerSlot) {
            inl_record_slot_write(plan, (int)IR_A(w0), tp, &written);
            if ((w0 & IR_F_LOCAL_B) == 0) {
                inl_record_slot_write(plan, (int)IR_B(w0), tp, &written);
            }
            continue;
        }
        if (is_attrwrite_slot_handler(h)) {
            if ((w0 & IR_F_LOCAL_A) == 0) {
                inl_record_slot_write(plan, (int)IR_A(w0), tp, &written);
            }
            if ((w0 & IR_F_LOCAL_C) == 0) {
                inl_record_slot_write(plan, (int)IR_C(w0), tp, &written);
            }
            continue;
        }
        if (is_truth_plain_handler(h) || is_truth_slot_deque_handler(h)) {
            if (h == ROP_HANDLER_Truth_Plain || h == ROP_HANDLER_Truth_Slot) {
                inl_record_slot_write(plan, (int)IR_A(w0), tp, &written);
                if ((w0 & IR_F_LOCAL_B) == 0) {
                    inl_record_slot_write(plan, (int)IR_B(w0), tp, &written);
                }
            }
            else if ((w0 & IR_F_LOCAL_A) == 0) {
                inl_record_slot_write(plan, (int)IR_A(w0), tp, &written);
            }
            continue;
        }
        inl_mark_tpl_written_slots(plan, cw, h, tp, &written);
    }
    if (tp <= 0 || tp > 32) {
        plan->ro_param_mask = 0;
    }
    else {
        uint32_t all_p = (tp == 32) ? ~0u : ((1u << tp) - 1u);
        plan->ro_param_mask = all_p & ~written;
    }
}

static int
inl_backedge_has_active_trace(const _PyCodeExec *exec, uint32_t word)
{
    return _PyJitOsr_BackedgeHasActiveTrace(exec, word);
}

static int
inl_validate_leaf_loop(const MJInlinePlan *plan, int has_non_err_mat)
{
    const _PyCodeExec *exec = plan->exec;
    if (exec->nwords > MJ_INLINE_MAX_LOOP_WORDS || has_non_err_mat) {
        return 0;
    }
    for (uint32_t cw = plan->start_w; cw < exec->nwords; cw++) {
        if (!plan->reach[cw]) {
            continue;
        }
        if (plan->is_nested_call[cw]) {
            return 0;
        }
        if (plan->mat_only[cw] &&
            cw >= plan->loop_hdr_w && cw <= plan->loop_back_w) {
            return 0;
        }
        if (cw < plan->loop_hdr_w && !plan->mat_only[cw]) {
            int tgt = _PyIR_StaticTarget(exec->words, cw);
            if (tgt > (int)plan->loop_hdr_w &&
                (uint32_t)tgt <= plan->loop_back_w) {
                return 0;
            }
        }
    }
    return 1;
}

static int
inl_word_fb_status(PyCodeObject *code, const _PyCodeExec *exec,
                   uint32_t cw, uint16_t warmup, uint16_t once)
{
    const _PyFbHeader *h = _PyIR_InstrFeedback(code, exec, &exec->words[cw]);
    if (h == NULL || h == _PyIR_FbEntry(exec->words, IR_FB_SHARED)) {
        return 0;
    }
    if (h->state == FB_COLD && !h->jit_missed && !h->jit_reached) {
        int rh = IR_HANDLER(exec->words[cw]);
        if (rh == ROP_HANDLER_Jump_Warm || rh == ROP_HANDLER_Jump_Poll) {
            uint16_t cnt = FT_ATOMIC_LOAD_UINT16_RELAXED(h->counter.value_and_backoff);
            return (cnt == warmup || cnt == once) ? 1 : 2;
        }
        return 1;
    }
    return 2;
}

static int
inl_callee_has_profile(const MJInlinePlan *plan, uint16_t warmup, uint16_t once)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (interp->ceval.jit_config.jit != _PyJIT_ON ||
        !interp->opt_config.specialization_enabled) {
        return 0;
    }
    const _PyCodeExec *exec = plan->exec;
    for (uint32_t cw = plan->start_w; cw < exec->nwords; cw++) {
        if (plan->is_head[cw] &&
            inl_word_fb_status(plan->code, exec, cw, warmup, once) == 2) {
            return 1;
        }
    }
    return 0;
}

/* Return 1 iff every reachable non-error mat_only branch in plan is proven
 * cold (0 or 1 execution during warmup, never specialized or JIT-reached)
 * via dedicated feedback. */
static int
inl_all_non_err_mat_branches_cold(const MJInlinePlan *plan,
                                  const uint8_t *raw_live)
{
    _Py_BackoffCounter wc = adaptive_counter_warmup();
    uint16_t warmup = wc.value_and_backoff;
    uint16_t once = advance_backoff_counter(wc).value_and_backoff;
    if (!inl_callee_has_profile(plan, warmup, once)) {
        return 0;
    }
    const _PyCodeExec *exec = plan->exec;
    uint32_t nw = exec->nwords;
    uint8_t is_tgt[MJ_INLINE_MAX_WORDS];
    memset(is_tgt, 0, nw);
    for (uint32_t cw = plan->start_w; cw < nw; cw++) {
        if (!plan->is_head[cw]) {
            continue;
        }
        int tgt = _PyIR_StaticTarget(exec->words, cw);
        if (tgt >= 0 && (uint32_t)tgt < nw) {
            is_tgt[tgt] = 1;
        }
    }
    for (uint32_t start_cw = plan->start_w; start_cw < nw; start_cw++) {
        if (!plan->reach[start_cw] || !plan->mat_only[start_cw] ||
            !raw_live[start_cw]) {
            continue;
        }
        uint32_t cw = start_cw;
        int saw_untouched = 0;
        int hops = 0;
        while (cw < nw && plan->is_head[cw]) {
            if (cw != start_cw && is_tgt[cw]) {
                break;
            }
            int rh = IR_HANDLER(exec->words[cw]);
            int st = inl_word_fb_status(plan->code, exec, cw, warmup, once);
            if (st == 2) {
                return 0;
            }
            if (st == 1) {
                saw_untouched = 1;
            }
            if (rh == ROP_HANDLER_Jump_Warm || rh == ROP_HANDLER_Jump_Poll) {
                if (st != 1) {
                    return 0;
                }
                break;
            }
            if (inl_raw_is_return(rh) || inl_raw_is_raise(rh)) {
                break;
            }
            if (rh == ROP_HANDLER_Jump_Direct ||
                rh == ROP_HANDLER_Jump_Trailing) {
                int tgt = _PyIR_StaticTarget(exec->words, cw);
                if (tgt <= (int)cw || (uint32_t)tgt >= nw || ++hops > 2) {
                    break;
                }
                cw = (uint32_t)tgt;
                continue;
            }
            if (_PyIR_StaticTarget(exec->words, cw) >= 0) {
                break;
            }
            cw += plan->wlen[cw];
        }
        if (!saw_untouched) {
            return 0;
        }
    }
    return 1;
}

static int
inl_allow_hot_mat_fastpath(const MJInlinePlan *plan)
{
    if (plan->has_loop || plan->nreturns == 0) {
        return 0;
    }
    /* Un-inlined GetItem.Getitem and GetAttr.Property always perform an
     * out-of-line PushGetItem/PushProperty + exit_dispatch frame switch.
     * Allow tiny fast-path bodies with a rare materializing slow arm (e.g.
     * __getitem__ slice handling when the call site passes a non-slice key,
     * or memoized @property getters). */
    if (plan->call_kind == MJ_INL_GETITEM && plan->hot_words <= 32u &&
        plan->rhs_version != 0 &&
        (PySlice_Type.tp_version_tag == 0 ||
         plan->rhs_version != PySlice_Type.tp_version_tag)) {
        return 1;
    }
    if (plan->call_kind == MJ_INL_PROPERTY && plan->hot_words <= 24u) {
        return 1;
    }
    if (plan->is_sync_coro && plan->hot_words <= 48u) {
        return 1;
    }
    return 0;
}

/* Return 1 if any non-inlined error/raise block or exception handler in the
 * callee has warm/specialized feedback (executed >1 time during warmup).
 * Inlining such a callee in Mode 1 triggers hot materialize_one_frame() calls
 * (e.g. Jinja2's Environment.getattr catching AttributeError or asyncio's
 * Queue.get_nowait raising QueueEmpty). */
static int
inl_has_hot_exception_or_raise_path(const MJInlinePlan *plan,
                                    const uint8_t *raw_live)
{
    /* Leaf-loop callees (e.g. `try: while src[i] in cs: i += 1 except IndexError: pass`)
     * amortize rare EOF exceptions over the inlined loop body. */
    if (plan->has_loop) {
        return 0;
    }
    _Py_BackoffCounter wc = adaptive_counter_warmup();
    uint16_t warmup = wc.value_and_backoff;
    uint16_t once = advance_backoff_counter(wc).value_and_backoff;
    if (!inl_callee_has_profile(plan, warmup, once)) {
        return 0;
    }
    const _PyCodeExec *exec = plan->exec;
    uint32_t nw = exec->nwords;
    for (uint32_t cw = plan->start_w; cw < nw; cw++) {
        if (!plan->is_head[cw]) {
            continue;
        }
        if (plan->reach[cw] && (!plan->mat_only[cw] || raw_live[cw])) {
            continue;
        }
        if (inl_word_fb_status(plan->code, exec, cw, warmup, once) == 2) {
            return 1;
        }
    }
    return 0;
}

/* Return 1 if `plan->code` has any user exception handler (target !=
 * Intrinsic.StopIteration) covering any reachable word in `plan->reach[]`. */
static int
inl_code_has_reachable_exc_handler(const MJInlinePlan *plan)
{
    const _PyCodeExec *exec = plan->exec;
    PyCodeObject *code = plan->code;
    if (code == NULL || code->_co_ir == NULL) {
        return 1;
    }
    _PyIRSemanticMap smap = _PyIRSemantic_Stored(code);
    const unsigned char *scan = smap.exceptions;
    const unsigned char *end = smap.exceptions + smap.exceptions_size;
    while (scan < end) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&scan, end, &entry) < 0) {
            return 1;
        }
        if (entry.target < 0 || (uint32_t)entry.target >= exec->nwords) {
            return 1;
        }
        if (IR_HANDLER(exec->words[entry.target]) ==
            ROP_HANDLER_Intrinsic_StopIteration)
        {
            continue;
        }
        int s = entry.start < 0 ? 0 : entry.start;
        int e = entry.end > (int)exec->nwords ? (int)exec->nwords : entry.end;
        for (int cw = s; cw < e; cw++) {
            if (plan->reach[cw]) {
                return 1;
            }
        }
    }
    return 0;
}

/* Cached per-template byte-weight table (packed (hot_bytes << 16) | cold_bytes,
 * zero = uncomputed). Derived deterministically from each ROP template's hot
 * vs. cold block ops so call/attr/generic-heavy words carry true code-size
 * weight rather than raw IR word count. */
static uint32_t inl_tpl_byte_cache[_PyJIT_TPL_NTEMPLATES];

static void
inl_compute_template_bytes(const _PyJitTpl *t, uint32_t *hot_out,
                           uint32_t *cold_out)
{
    uint32_t nb = (uint32_t)t->nblocks;
    if (nb == 0 || nb > MJ_INLINE_MAX_TPL_BLOCKS) {
        *hot_out = 48u;
        *cold_out = 48u;
        return;
    }
    /* BFS from entry block 0 along non-cold edges (freq != 2) to separate hot
     * fast-path blocks from cold miss/raise/slow-path blocks. */
    uint8_t is_hot[MJ_INLINE_MAX_TPL_BLOCKS];
    uint16_t q[MJ_INLINE_MAX_TPL_BLOCKS];
    memset(is_hot, 0, nb);
    int qh = 0, qt = 0;
    is_hot[0] = 1;
    q[qt++] = 0;
    while (qh < qt) {
        uint16_t bi = q[qh++];
        const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
        for (int oi = 0; oi < b->nops; oi++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + oi);
            if (op->code == _PyJIT_TPL_GOTO) {
                const _PyJitTplEdge *e = TPL_EDGE(t, op->aux);
                if (e->freq != 2 && e->block != _PyJIT_TPL_NO_BLOCK &&
                    e->block < nb && !is_hot[e->block])
                {
                    is_hot[e->block] = 1;
                    q[qt++] = e->block;
                }
            }
            else if (op->code == _PyJIT_TPL_BRANCH) {
                for (int ei = 0; ei < 2; ei++) {
                    const _PyJitTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->freq != 2 && e->block != _PyJIT_TPL_NO_BLOCK &&
                        e->block < nb && !is_hot[e->block])
                    {
                        is_hot[e->block] = 1;
                        q[qt++] = e->block;
                    }
                }
            }
            else if (op->code == _PyJIT_TPL_CASES) {
                int ne = (int)op->flags;
                for (int ei = 0; ei < ne; ei++) {
                    const _PyJitTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->freq != 2 && e->block != _PyJIT_TPL_NO_BLOCK &&
                        e->block < nb && !is_hot[e->block])
                    {
                        is_hot[e->block] = 1;
                        q[qt++] = e->block;
                    }
                }
            }
        }
    }

    uint32_t hb = 0u;
    uint32_t cb = 0u;
    for (uint32_t bi = 0; bi < nb; bi++) {
        const _PyJitTplBlock *b = TPL_BLOCK(t, bi);
        int hot_blk = is_hot[bi];
        for (int oi = 0; oi < b->nops; oi++) {
            const _PyJitTplOp *op = TPL_OP(t, b->ops + oi);
            if (!hot_blk) {
                if ((op->code == _PyJIT_TPL_OP ||
                     op->code == _PyJIT_TPL_CASES) &&
                    _PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL)
                {
                    cb += 40u;
                }
                else if (op->code != _PyJIT_TPL_POINT &&
                         op->code != _PyJIT_TPL_CONST)
                {
                    cb += 7u;
                }
                continue;
            }
            switch (op->code) {
                case _PyJIT_TPL_OP: {
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    if (info->lowering == _PyJIT_LOWER_CALL) {
                        hb += 40u;
                        cb += 16u;
                    }
                    else if (_PyJitOp_IsRc(op->op)) {
                        hb += 10u;
                        cb += 12u;
                    }
                    else if (_PyJitOp_IsFieldOp(op->op) ||
                             _PyJitOp_IsRawMem(op->op))
                    {
                        hb += 7u;
                    }
                    else {
                        hb += 5u;
                    }
                    break;
                }
                case _PyJIT_TPL_CHECK:
                    hb += 8u;
                    cb += 12u;
                    break;
                case _PyJIT_TPL_CASES: {
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    if (_PyJitOp_PolyKind(op->op) != _PyFB_POLY_NONE) {
                        hb += 88u;
                        cb += 112u;
                    }
                    else if (info->lowering == _PyJIT_LOWER_CALL) {
                        hb += 44u;
                        cb += 24u;
                    }
                    else {
                        hb += 16u;
                        cb += 20u;
                    }
                    break;
                }
                case _PyJIT_TPL_BRANCH:
                    hb += 10u;
                    break;
                case _PyJIT_TPL_CLOSE:
                case _PyJIT_TPL_RETIRE:
                case _PyJIT_TPL_RETIRE_SPAN:
                case _PyJIT_TPL_CLOSE_ITEMS:
                    hb += 12u;
                    cb += 12u;
                    break;
                case _PyJIT_TPL_HOME_WRITE:
                case _PyJIT_TPL_HOME_TAKE:
                case _PyJIT_TPL_HOME_CLEAR:
                case _PyJIT_TPL_EVICT:
                    hb += 5u;
                    break;
                case _PyJIT_TPL_USE:
                case _PyJIT_TPL_VIEW:
                case _PyJIT_TPL_TAKE:
                case _PyJIT_TPL_FB_LOAD:
                    hb += 2u;
                    break;
                case _PyJIT_TPL_ARGS_SPEND:
                case _PyJIT_TPL_MOVE_HOMES:
                case _PyJIT_TPL_COPY_HOMES:
                case _PyJIT_TPL_TAKE_HOMES:
                case _PyJIT_TPL_PUBLISH_ITEMS:
                case _PyJIT_TPL_TAKE_RANGE:
                case _PyJIT_TPL_TAKE_SPAN:
                    hb += 20u;
                    cb += 16u;
                    break;
                case _PyJIT_TPL_MISS:
                    cb += 24u;
                    break;
                default:
                    break;
            }
        }
    }
    if (hb < 12u) {
        hb = 12u;
    }
    else if (hb > 240u) {
        hb = 240u;
    }
    if (cb > 240u) {
        cb = 240u;
    }
    *hot_out = hb;
    *cold_out = cb;
}

static void
inl_template_byte_cost(const _PyJitTpl *t, uint32_t *hot_out, uint32_t *cold_out)
{
    if (t == NULL) {
        *hot_out = 32u;
        *cold_out = 32u;
        return;
    }
    ptrdiff_t tid = t - _PyJit_Templates;
    if (tid >= 0 && tid < _PyJIT_TPL_NTEMPLATES) {
        uint32_t packed = _Py_atomic_load_uint32_relaxed(&inl_tpl_byte_cache[tid]);
        if (packed != 0u) {
            *hot_out = packed >> 16;
            *cold_out = packed & 0xFFFFu;
            return;
        }
        uint32_t hb = 0u, cb = 0u;
        inl_compute_template_bytes(t, &hb, &cb);
        packed = ((hb & 0xFFFFu) << 16) | (cb & 0xFFFFu);
        _Py_atomic_store_uint32_relaxed(&inl_tpl_byte_cache[tid], packed);
        *hot_out = hb;
        *cold_out = cb;
        return;
    }
    inl_compute_template_bytes(t, hot_out, cold_out);
}

/* Estimate native hot and cold machine-code bytes for one IR word using
 * calibrated family overrides and the template-derived byte-weight table. */
static void
inl_word_byte_cost(int h, int is_builtin, uint32_t *hot_out, uint32_t *cold_out)
{
    if (h == ROP_HANDLER_Resume_Warm || h == ROP_HANDLER_Resume_Poll ||
        h == ROP_HANDLER_Jump_Direct)
    {
        *hot_out = 8u;
        *cold_out = 0u;
        return;
    }
    if (h == ROP_HANDLER_Return_Empty || h == ROP_HANDLER_Return_Generator ||
        h == ROP_HANDLER_Return_GeneratorEmpty)
    {
        *hot_out = 16u;
        *cold_out = 8u;
        return;
    }
    if (is_builtin) {
        *hot_out = 72u;
        *cold_out = 96u;
        return;
    }
    int arm = _PyIR_DeclaredArm(h);
    if (arm == ROP_HANDLER_AttrWrite_ShapeAdd) {
        *hot_out = 180u;
        *cold_out = 320u;
        return;
    }
    if (arm == ROP_HANDLER_GetAttr_Generic ||
        arm == ROP_HANDLER_AttrWrite_Generic ||
        arm == ROP_HANDLER_GetMethod_Generic ||
        arm == ROP_HANDLER_Call_Generic ||
        arm == ROP_HANDLER_Binary_Generic ||
        arm == ROP_HANDLER_Add_Generic ||
        arm == ROP_HANDLER_Build_Map)
    {
        *hot_out = 148u;
        *cold_out = 240u;
        return;
    }
    if (arm == ROP_HANDLER_Call_Exact ||
        arm == ROP_HANDLER_Call_BoundExact ||
        arm == ROP_HANDLER_Call_Init ||
        arm == ROP_HANDLER_Call_PyGeneral ||
        arm == ROP_HANDLER_Call_BoundGeneral ||
        arm == ROP_HANDLER_CallKw_Plan ||
        arm == ROP_HANDLER_Call_Generator ||
        arm == ROP_HANDLER_Call_PlanGenerator ||
        arm == ROP_HANDLER_CallKw_Generator)
    {
        *hot_out = 160u;
        *cold_out = 200u;
        return;
    }
    if (_PyFbPoly_KindOfArm(h) != _PyFB_POLY_NONE) {
        *hot_out = 112u;
        *cold_out = 152u;
        return;
    }
    if (arm == ROP_HANDLER_GetAttr_Shape ||
        arm == ROP_HANDLER_GetAttr_ValueSlot ||
        arm == ROP_HANDLER_GetAttr_PointerSlot ||
        ((_PyIR_HandlerFamily[h] == IR_FAMILY_Add ||
          _PyIR_HandlerFamily[h] == IR_FAMILY_Binary) &&
         arm != ROP_HANDLER_Add_PyMethod &&
         arm != ROP_HANDLER_Binary_PyMethod))
    {
        *hot_out = 26u;
        *cold_out = 28u;
        return;
    }
    if (arm == ROP_HANDLER_AttrWrite_Shape ||
        arm == ROP_HANDLER_AttrWrite_Slot)
    {
        *hot_out = 36u;
        *cold_out = 40u;
        return;
    }
    inl_template_byte_cost(template_of(h), hot_out, cold_out);
}

/* Estimate the root caller's own baseline hot bytes and count of inline-
 * candidate call sites so inlining never pushes hot units past the 32 KB L1i
 * cliff. Unexecuted cold words (dedicated FB_COLD feedback with no miss/reach)
 * are excluded when the caller has profile data. */
static uint32_t
inl_est_caller_hot_bytes(const _PyCodeExec *caller_exec, uint32_t *out_ncalls)
{
    *out_ncalls = 0u;
    if (caller_exec == NULL || caller_exec->words == NULL ||
        caller_exec->nwords == 0)
    {
        return 0u;
    }
    /* When a previous compiled unit already exists for the caller, use its
     * measured hot size directly as the lower bound if no smaller than the
     * template estimate. */
    PyCodeObject *code = caller_exec->code;
    uint32_t nw = caller_exec->nwords;
    uint32_t hot_b = 64u; /* prologue + epilogue baseline */
    uint32_t ncalls = 0u;
    const _PyFbHeader *shared_fb = _PyIR_FbEntry(caller_exec->words, IR_FB_SHARED);
    for (uint32_t w = 0; w < nw; ) {
        _PyIRWord word = caller_exec->words[w];
        uint32_t wl = (uint32_t)_PyIR_WordLength(word);
        if (wl == 0 || w + wl > nw) {
            break;
        }
        int h = IR_HANDLER(word);
        if (code != NULL) {
            const _PyFbHeader *fh = _PyIR_InstrFeedback(
                code, caller_exec, &caller_exec->words[w]);
            if (fh != NULL && fh != shared_fb &&
                fh->state == FB_COLD && !fh->jit_missed && !fh->jit_reached)
            {
                w += wl;
                continue;
            }
        }
        if (_PyMethodInline_IsCandidateHandler((uint16_t)h) ||
            h == ROP_HANDLER_Call_PolyExact)
        {
            ncalls++;
        }
        uint32_t wh = 0u, wc = 0u;
        inl_word_byte_cost(h, 0, &wh, &wc);
        hot_b += wh;
        w += wl;
    }
    *out_ncalls = ncalls;
    return hot_b;
}

/* Populate byte-calibrated hot/cold estimates and PEA scalar-replacement
 * classification on `plan`, then enforce callee and L1i-aware caller hot-byte
 * ceilings calibrated against native fast_call overhead. */
static int
inl_check_byte_budget(MJInlinePlan *plan, int owned_mode, int depth,
                      int has_non_err_mat, const _PyCodeExec *root_caller)
{
    const _PyCodeExec *exec = plan->exec;
    uint32_t hot_b = 32u + (uint32_t)plan->nested_hot_bytes;
    uint32_t cold_b = 48u + (uint32_t)plan->nested_cold_bytes;
    int has_generic_bloat = 0;
    if (owned_mode) {
        hot_b += 24u;
        cold_b += 80u + (uint32_t)plan->nslots * 8u;
    }
    for (uint32_t cw = plan->start_w; cw < exec->nwords; cw++) {
        if (!plan->reach[cw]) {
            continue;
        }
        if (plan->mat_only[cw]) {
            hot_b += 8u;
            cold_b += 48u;
            continue;
        }
        if (plan->is_nested_call[cw]) {
            hot_b += 16u;
            cold_b += 24u;
            continue;
        }
        int eh = (int)plan->eff_handler[cw];
        int arm = _PyIR_DeclaredArm(eh);
        if (arm == ROP_HANDLER_GetAttr_Generic ||
            arm == ROP_HANDLER_AttrWrite_Generic ||
            arm == ROP_HANDLER_GetMethod_Generic ||
            arm == ROP_HANDLER_Call_Generic)
        {
            has_generic_bloat = 1;
        }
        uint32_t wh = 0u, wc = 0u;
        inl_word_byte_cost(eh, plan->is_builtin_call[cw] != 0, &wh, &wc);
        hot_b += wh;
        cold_b += wc;
    }
    plan->est_hot_bytes = hot_b > UINT16_MAX ? UINT16_MAX : (uint16_t)hot_b;
    plan->est_cold_bytes = cold_b > UINT16_MAX ? UINT16_MAX : (uint16_t)cold_b;

    /* Clean shaped-instance constructors up to MJ_PEA_MAX_ATTRS (6) without
     * generic fallback bloat unlock PEA scalar replacement even in non-loop
     * callers (e.g. Point.__init__, Vec6.__init__), while bloated constructors
     * with generic fallbacks / cold tails (e.g. InstanceState.__init__) stay
     * on native fast_call (MJ_FC_POST_INIT). */
    int clean_init_pea =
        (plan->call_kind == MJ_INL_INIT && !has_non_err_mat &&
         !has_generic_bloat && plan->hot_words <= 24u && cold_b <= 3072u);
    int unlocks_pea =
        (plan->returns_tuple && plan->caller_unpacks) ||
        plan->call_kind == MJ_INL_BINARY ||
        plan->has_nested_init ||
        clean_init_pea;
    plan->unlocks_pea = (uint8_t)(unlocks_pea ? 1u : 0u);

    /* Tiny leaves always inline (comparable to or smaller than a call site). */
    if (hot_b <= MJ_INLINE_TINY_HOT_BYTES &&
        cold_b <= MJ_INLINE_TINY_COLD_BYTES)
    {
        return 1;
    }

    /* Enforce L1i-aware caller hot-byte ceiling at depth 0 so large callers
     * (approaching or past 32 KB L1i) never bloat from heavy callees while
     * compact leaves (accepted above) continue to inline aggressively. */
    uint32_t l1i_site_cap = MJ_INLINE_LOOP_MAX_HOT_BYTES;
    if (depth == 0 && root_caller != NULL) {
        uint32_t caller_ncalls = 0u;
        uint32_t caller_hot = inl_est_caller_hot_bytes(root_caller, &caller_ncalls);
        if (caller_hot >= MJ_INLINE_L1I_HOT_CEILING) {
            int compact_loop_leaf =
                (plan->caller_in_loop && plan->nested_hot_bytes == 0u &&
                 !has_generic_bloat &&
                 hot_b <= MJ_INLINE_L1I_FULL_LEAF_MAX &&
                 cold_b <= 768u);
            if (unlocks_pea && hot_b <= MJ_INLINE_L1I_FULL_PEA_MAX) {
                l1i_site_cap = MJ_INLINE_L1I_FULL_PEA_MAX;
            }
            else if (compact_loop_leaf) {
                l1i_site_cap = MJ_INLINE_L1I_FULL_LEAF_MAX;
            }
            else {
                return 0;
            }
        }
        else {
            uint32_t headroom = MJ_INLINE_L1I_HOT_CEILING - caller_hot;
            uint32_t div = caller_ncalls <= 2u ? 1u
                : (caller_ncalls > 6u ? 6u : caller_ncalls);
            uint32_t share = headroom / div;
            if (share < MJ_INLINE_L1I_LARGE_SITE_MAX && headroom >= 4096u) {
                share = MJ_INLINE_L1I_LARGE_SITE_MAX;
            }
            if (share < l1i_site_cap) {
                l1i_site_cap = share;
            }
            if (caller_hot >= MJ_INLINE_L1I_LARGE_CALLER_BYTES) {
                uint32_t large_cap = unlocks_pea
                    ? MJ_INLINE_L1I_LARGE_PEA_MAX : MJ_INLINE_L1I_LARGE_SITE_MAX;
                if (large_cap < l1i_site_cap) {
                    l1i_site_cap = large_cap;
                }
            }
            if (hot_b > headroom) {
                return 0;
            }
        }
    }

    /* Cap heavy-word-density callees (call/attr/generic-dense bodies whose
     * own average hot bytes per IR word exceeds MJ_INLINE_L1I_HEAVY_WORD_MIN_B)
     * more tightly than compact arithmetic/leaf bodies even inside loops.
     * Subtract nested_hot_bytes so nested inlined callees do not skew the
     * per-word density ratio against plan->hot_words (which counts own words). */
    uint32_t loop_hot_cap = l1i_site_cap;
    uint32_t own_hot_b = hot_b >= (uint32_t)plan->nested_hot_bytes
        ? (hot_b - (uint32_t)plan->nested_hot_bytes) : 0u;
    if (plan->hot_words > 0 &&
        own_hot_b >= (uint32_t)plan->hot_words * MJ_INLINE_L1I_HEAVY_WORD_MIN_B &&
        !unlocks_pea && !plan->is_sync_coro)
    {
        if (loop_hot_cap > MJ_INLINE_L1I_HEAVY_LOOP_MAX) {
            loop_hot_cap = MJ_INLINE_L1I_HEAVY_LOOP_MAX;
        }
    }

    if (plan->is_sync_coro || plan->has_loop) {
        return hot_b <= loop_hot_cap &&
               cold_b <= MJ_INLINE_LOOP_MAX_COLD_BYTES;
    }
    if (unlocks_pea || (plan->tiny_caller && depth < 2)) {
        uint32_t pea_cap = MJ_INLINE_PEA_MAX_HOT_BYTES;
        if (l1i_site_cap < pea_cap) {
            pea_cap = l1i_site_cap;
        }
        return hot_b <= pea_cap &&
               cold_b <= MJ_INLINE_PEA_MAX_COLD_BYTES;
    }
    if (plan->caller_in_loop) {
        return hot_b <= loop_hot_cap &&
               cold_b <= MJ_INLINE_LOOP_MAX_COLD_BYTES;
    }
    /* Non-loop callers: rely on native fast_call for larger or deep OOP
     * callees so cold tails and multi-level chains do not bloat i-cache. */
    if (depth >= 2) {
        return 0;
    }
    uint32_t nonloop_cap = MJ_INLINE_NONLOOP_MAX_HOT_BYTES;
    if (l1i_site_cap < nonloop_cap) {
        nonloop_cap = l1i_site_cap;
    }
    return hot_b <= nonloop_cap &&
           cold_b <= MJ_INLINE_NONLOOP_MAX_COLD_BYTES;
}

static uint32_t
inl_plan_own_tpl_slots(const MJInlinePlan *plan, int owned_mode)
{
    if (owned_mode) {
        return (uint32_t)plan->nslots + 2u +
            (plan->call_kind == MJ_INL_INIT ? 1u : 0u) +
            (plan->nreturns > 1 ? 1u : 0u);
    }
    if (plan->has_branches || plan->nreturns > 1) {
        return (uint32_t)plan->nslots + 2u;
    }
    return 0u;
}

/* Reject a Mode-0 commit tail if any reachable word outside the tail can
 * enter an interior commit-tail word (tw != commit_start_w), which has no
 * block mapping in inl_expand_body(). */
static int
inl_commit_tail_has_side_entry(const MJInlinePlan *plan)
{
    if (plan->use_owned || plan->commit_start_w < 0) {
        return 0;
    }
    const _PyCodeExec *exec = plan->exec;
    uint32_t nw = exec->nwords;
    uint32_t cstart = (uint32_t)plan->commit_start_w;
    for (uint32_t tw = plan->start_w; tw < nw; tw++) {
        if (plan->is_commit_tail[tw] && tw != cstart && plan->leader[tw]) {
            return 1;
        }
    }
    for (uint32_t cw = plan->start_w; cw < nw; cw++) {
        if (!plan->reach[cw] || plan->mat_only[cw] || plan->is_commit_tail[cw]) {
            continue;
        }
        int h = (int)plan->eff_handler[cw];
        if (inl_is_return_handler(plan, h)) {
            continue;
        }
        if (plan->is_nested_call[cw]) {
            uint32_t next_w = plan->nested_next_w[cw] != 0
                ? (uint32_t)plan->nested_next_w[cw]
                : (cw + plan->wlen[cw]);
            if (next_w < nw && plan->is_commit_tail[next_w] && next_w != cstart) {
                return 1;
            }
            continue;
        }
        int tgt = _PyIR_StaticTarget(exec->words, cw);
        if (tgt >= 0 && (uint32_t)tgt < nw &&
            plan->is_commit_tail[tgt] && (uint32_t)tgt != cstart)
        {
            return 1;
        }
        if (h != ROP_HANDLER_Jump_Direct &&
            h != ROP_HANDLER_Jump_Warm &&
            h != ROP_HANDLER_Jump_Poll)
        {
            uint32_t next_w = cw + plan->wlen[cw];
            if (next_w < nw && plan->is_commit_tail[next_w] && next_w != cstart) {
                return 1;
            }
        }
    }
    return 0;
}

static int
inl_finalize_plan_budget(MJInlinePlan *plan, int owned_mode, int depth,
                         const _PyCodeExec *root_caller)
{
    if (plan->nreturns == 0) {
        return 0;
    }
    if (!owned_mode && plan->commit_start_w >= 0 &&
        (plan->nreturns != 1 || inl_commit_tail_has_side_entry(plan))) {
        return 0;
    }
    uint8_t raw_live[MJ_INLINE_MAX_WORDS];
    inl_compute_raw_live_words(plan, raw_live);
    uint32_t own_tpl = inl_plan_own_tpl_slots(plan, owned_mode);
    uint32_t body_peak_tpl = own_tpl + 10u;
    uint32_t nested_peak_tpl = own_tpl + (uint32_t)plan->nested_max_tpl_slots;
    uint32_t peak_tpl = body_peak_tpl > nested_peak_tpl
        ? body_peak_tpl : nested_peak_tpl;
    if (peak_tpl > MJ_EBB_MAX_TPL) {
        return 0;
    }
    plan->max_tpl_slots = (uint16_t)peak_tpl;
    if (owned_mode) {
        if (!inl_prune_cold_error_words(plan, raw_live)) {
            return 0;
        }
    }
    const _PyCodeExec *exec = plan->exec;
    uint32_t hot_w = 0;
    uint32_t cold_mat_w = 0;
    uint32_t non_err_w = 0;
    int has_non_err_mat = 0;
    uint8_t nret = 0;
    uint8_t ret_tup = 0;
    for (uint32_t cw = plan->start_w; cw < exec->nwords; cw++) {
        if (plan->is_head[cw] && raw_live[cw]) {
            non_err_w += plan->wlen[cw];
        }
        if (!plan->reach[cw]) {
            continue;
        }
        if (plan->mat_only[cw]) {
            cold_mat_w += plan->wlen[cw];
            if (raw_live[cw]) {
                has_non_err_mat = 1;
            }
            continue;
        }
        hot_w += plan->wlen[cw];
        if (inl_is_return_handler(plan, (int)plan->eff_handler[cw])) {
            nret++;
        }
        else if (plan->eff_handler[cw] == ROP_HANDLER_Build_Tuple) {
            ret_tup = 1;
        }
    }
    plan->nreturns = nret;
    plan->returns_tuple = ret_tup;
    plan->hot_words = (uint16_t)hot_w;
    if (!owned_mode && has_non_err_mat) {
        if (plan->has_loop || plan->commit_start_w >= 0 ||
            !(hot_w <= 6u || inl_all_non_err_mat_branches_cold(plan, raw_live))) {
            return 0;
        }
    }
    if (owned_mode && !inl_allow_hot_mat_fastpath(plan)) {
        if (has_non_err_mat && !inl_all_non_err_mat_branches_cold(plan, raw_live)) {
            return 0;
        }
        if (inl_has_hot_exception_or_raise_path(plan, raw_live)) {
            return 0;
        }
    }
    uint32_t max_hot = (owned_mode && depth >= 1)
        ? 64u
        : (MJ_INLINE_MAX_HOT_WORDS +
           ((ret_tup && plan->caller_unpacks) ? MJ_INLINE_PEA_BONUS : 0));
    /* Charge cold materialization stubs at half weight against the callee
     * expansion cap so callees with massive cold tails do not bloat callers. */
    uint32_t weighted_words = hot_w + (cold_mat_w >> 1);
    if (nret == 0 || hot_w == 0 || hot_w > max_hot ||
        (!plan->is_sync_coro && weighted_words > max_hot) ||
        (!plan->is_sync_coro && !(has_non_err_mat && hot_w <= 6u) &&
         non_err_w > max_hot)) {
        return 0;
    }
    if (plan->has_loop && !inl_validate_leaf_loop(plan, has_non_err_mat)) {
        return 0;
    }
    if (!inl_check_byte_budget(plan, owned_mode, depth, has_non_err_mat,
                               root_caller))
    {
        return 0;
    }
    inl_compute_slot_writes(plan);
    if (inl_code_has_reachable_exc_handler(plan)) {
        plan->has_user_exc_handler = 1;
    }
    return 1;
}

static int
inl_cfg_enqueue_next(MJInlinePlan *plan, uint32_t cw, uint32_t len,
                     uint32_t *q, int *qt)
{
    uint32_t next_w = cw + len;
    if (next_w >= plan->exec->nwords) {
        return 1;
    }
    if (!plan->is_head[next_w]) {
        return 0;
    }
    if (!plan->reach[next_w]) {
        plan->reach[next_w] = 1;
        q[(*qt)++] = next_w;
    }
    return 1;
}

/* Record branch leader edges and enqueue fallthrough + taken targets. */
static int
inl_cfg_enqueue_branch(MJInlinePlan *plan, uint32_t next_w, int tgt,
                       int mark_next_leader, uint32_t *q, int *qt)
{
    if (mark_next_leader) {
        plan->leader[next_w] = 1;
        plan->has_branches = 1;
    }
    if (tgt >= 0) {
        plan->leader[tgt] = 1;
        plan->has_branches = 1;
        if (!plan->reach[tgt]) {
            plan->reach[tgt] = 1;
            q[(*qt)++] = (uint32_t)tgt;
        }
    }
    if (!plan->reach[next_w]) {
        plan->reach[next_w] = 1;
        q[(*qt)++] = next_w;
    }
    return 1;
}

/* Handle Truth.Slot(deque), Truth.Plain, and TestBranch.SetContains.
 * Returns 1 if handled, 0 if not applicable, -1 on fatal CFG rejection. */
static int
inl_cfg_visit_truth_or_contains(MJInlinePlan *plan, uint32_t cw, int h,
                                uint32_t len, int owned_mode,
                                uint32_t *q, int *qt)
{
    const _PyCodeExec *exec = plan->exec;
    uint32_t next_w = cw + len;
    int is_deque = is_truth_slot_deque_handler(h);
    int is_plain = owned_mode && is_truth_plain_handler(h);
    int is_set = owned_mode && is_testbranch_set_contains(h);
    if (!is_deque && !is_plain && !is_set) {
        return 0;
    }
    int is_branch = is_set ||
        (is_deque && h != ROP_HANDLER_Truth_Slot) ||
        (is_plain && h != ROP_HANDLER_Truth_Plain);
    int tgt = is_branch ? _PyIR_StaticTarget(exec->words, cw) : -1;
    int ok = is_deque ? can_inline_truth_slot_deque(exec, cw, h)
           : (is_plain ? can_inline_truth_plain(exec, cw, h) : 1);
    if (!ok || next_w >= exec->nwords || !plan->is_head[next_w] ||
        (is_branch && (tgt <= (int)cw || (uint32_t)tgt >= exec->nwords ||
                       !plan->is_head[tgt]))) {
        return inl_mark_mat_only(plan, cw, owned_mode) ? 1 : -1;
    }
    plan->eff_handler[cw] = (uint16_t)h;
    int mark_next = is_branch || is_plain;
    inl_cfg_enqueue_branch(plan, next_w, tgt, mark_next, q, qt);
    return 1;
}

static int
inl_reset_plan_cfg_state(MJInlinePlan *plan, int owned_mode, int reuse_heads)
{
    const _PyCodeExec *exec = plan->exec;
    uint32_t start_w = plan->start_w;

    plan->use_owned = (uint8_t)owned_mode;
    plan->est_hot_bytes = 0;
    plan->est_cold_bytes = 0;
    plan->nested_hot_bytes = 0;
    plan->nested_cold_bytes = 0;
    plan->unlocks_pea = 0;
    plan->has_nested_init = 0;
    plan->has_branches = 0;
    plan->has_loop = 0;
    plan->loop_hdr_w = 0;
    plan->loop_back_w = 0;
    plan->nreturns = 0;
    plan->commit_start_w = -1;
    plan->commit_kind = 0;
    plan->commit_call_w = -1;
    plan->nwrites = 0;
    plan->trailing_get_w = -1;
    plan->trailing_is_poly = 0;
    /* Pre-scan word boundaries once; fail closed if any instruction length is
     * invalid so a failed Mode-0 pass also prevents a Mode-1 retry. */
    if (!reuse_heads) {
        memset(plan->is_head, 0, exec->nwords);
        memset(plan->wlen, 0, exec->nwords);
        for (uint32_t cw = start_w; cw < exec->nwords; ) {
            uint32_t len = (uint32_t)_PyIR_WordLength(exec->words[cw]);
            if (len == 0 || cw + len > exec->nwords) {
                plan->is_head[start_w] = 0;
                return 0;
            }
            plan->is_head[cw] = 1;
            plan->wlen[cw] = (uint8_t)len;
            cw += len;
        }
    }
    memset(plan->leader, 0, exec->nwords);
    memset(plan->reach, 0, exec->nwords);
    memset(plan->mat_only, 0, exec->nwords);
    memset(plan->eff_handler, 0, exec->nwords * sizeof(uint16_t));
    memset(plan->is_nested_call, 0, exec->nwords);
    memset(plan->nested_next_w, 0, exec->nwords * sizeof(uint16_t));
    memset(plan->nested_send_w, 0, exec->nwords * sizeof(uint16_t));
    memset(plan->nested_dst_slot, 0, exec->nwords * sizeof(uint16_t));
    memset(plan->is_builtin_call, 0, exec->nwords);
    memset(plan->is_commit_tail, 0, exec->nwords);
    memset(plan->vslot_touched, 0, plan->nslots);
    plan->has_user_exc_handler = 0;
    /* Seed BFS from start_w; track every parameter and freevar slot as touched
     * so virtual-frame allocation covers the callee's ABI inputs. */
    for (int s = 0; s < (int)plan->total_params; s++) {
        plan->vslot_touched[s] = 1;
    }
    for (int i = 0; i < (int)plan->nfreevars; i++) {
        plan->vslot_touched[plan->free_base + i] = 1;
    }
    plan->max_mat_slots = (uint16_t)(plan->nslots + FRAME_SPECIALS_SIZE);
    plan->max_tpl_slots = 0;
    plan->nested_max_tpl_slots = 0;
    return 1;
}

/* Analyze callee CFG in Mode 0 (pure / 2PC) or Mode 1 (owned + materialize).
 * When reuse_heads is nonzero, plan->is_head and plan->wlen are already
 * populated from a failed Mode-0 attempt on the same callee. */
static int
analyze_callee_cfg(MJInlinePlan *plan, int depth,
                   const _PyCodeExec *const *ancestors, int owned_mode,
                   int reuse_heads)
{
    const _PyCodeExec *exec = plan->exec;
    uint32_t start_w = plan->start_w;

    if (!inl_reset_plan_cfg_state(plan, owned_mode, reuse_heads)) {
        return 0;
    }

    plan->leader[start_w] = 1;
    plan->reach[start_w] = 1;
    uint32_t q[MJ_INLINE_MAX_WORDS];
    int qh = 0, qt = 0;
    q[qt++] = start_w;

    const _PyCodeExec *next_ancestors[MJ_INLINE_MAX_DEPTH + 2];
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

        /* Resume headers fall straight through without splitting blocks. */
        if (h == ROP_HANDLER_Resume_Warm || h == ROP_HANDLER_Resume_Poll) {
            if (cw + len >= exec->nwords ||
                !inl_cfg_enqueue_next(plan, cw, len, q, &qt)) {
                return 0;
            }
            plan->eff_handler[cw] = (uint16_t)h;
            continue;
        }
        if (inl_is_return_handler(plan, h)) {
            plan->eff_handler[cw] = (uint16_t)h;
            plan->nreturns++;
            continue;
        }
        if (plan->is_sync_coro && inl_is_coro_suspend_handler(h)) {
            if (!inl_mark_mat_only(plan, cw, owned_mode)) return 0;
            continue;
        }
        /* Permit at most one small intra-callee loop in Mode 1 (depth <= 1)
         * when no trace is anchored on its backedge; other backedges become
         * cold materialization exits (Mode 1) or abort Mode-0 inlining. */
        if (h == ROP_HANDLER_Jump_Warm || h == ROP_HANDLER_Jump_Poll) {
            int tgt = _PyIR_StaticTarget(exec->words, cw);
            if (owned_mode && depth <= 1 &&
                exec->nwords <= MJ_INLINE_MAX_LOOP_WORDS &&
                !plan->has_loop && tgt >= (int)start_w &&
                (uint32_t)tgt < cw && plan->is_head[tgt] &&
                !inl_backedge_has_active_trace(exec, cw)) {
                plan->has_loop = 1;
                plan->loop_hdr_w = (uint32_t)tgt;
                plan->loop_back_w = cw;
                plan->eff_handler[cw] = (uint16_t)h;
                plan->leader[tgt] = 1;
                plan->has_branches = 1;
                if (!plan->reach[tgt]) {
                    plan->reach[tgt] = 1;
                    q[qt++] = (uint32_t)tgt;
                }
                continue;
            }
            if (!inl_mark_mat_only(plan, cw, owned_mode)) return 0;
            continue;
        }
        /* Forward Jump.Direct stays inline; backward/invalid jumps become
         * materialization exits so non-loop CFG remains a forward DAG. */
        if (h == ROP_HANDLER_Jump_Direct) {
            int tgt = _PyIR_StaticTarget(exec->words, cw);
            if (tgt <= (int)cw || (uint32_t)tgt >= exec->nwords || !plan->is_head[tgt]) {
                if (!inl_mark_mat_only(plan, cw, owned_mode)) return 0;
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
        /* Mode 0 absorbs a single straight-line write tail (AttrWrite or deque
         * append/popleft) via two-phase commit at depth <= 2, except
         * MJ_INL_BINARY whose reflection path requires a materialized frame. */
        uint8_t dkind = 0;
        if (!owned_mode &&
            (is_attrwrite_shape_handler(h) ||
             is_attrwrite_slot_handler(h) ||
             can_commit_tail_deque_call(exec, cw, h, &dkind))) {
            if (depth > 2 || plan->call_kind == MJ_INL_BINARY ||
                plan->commit_start_w >= 0 ||
                !analyze_commit_tail(exec, cw, plan)) {
                return 0;
            }
            continue;
        }
        if (h == ROP_HANDLER_Call_Exact || h == ROP_HANDLER_Call_BoundExact ||
            h == ROP_HANDLER_Call_PyGeneral || h == ROP_HANDLER_CallKw_Plan ||
            h == ROP_HANDLER_Call_BoundGeneral || h == ROP_HANDLER_Call_Generic ||
            h == ROP_HANDLER_Call_Generator || h == ROP_HANDLER_Call_PlanGenerator ||
            h == ROP_HANDLER_CallKw_Generator ||
            h == ROP_HANDLER_GetAttr_Property || h == ROP_HANDLER_GetItem_Getitem ||
            h == ROP_HANDLER_Add_PyMethod || h == ROP_HANDLER_Binary_PyMethod ||
            (owned_mode && depth == 0 && h == ROP_HANDLER_Call_Init)) {
            if (!inl_cfg_visit_nested_call(plan, cw, h, len, depth,
                                           next_ancestors, owned_mode, q, &qt)) {
                return 0;
            }
            continue;
        }
        if (h == ROP_HANDLER_GetAttr_PointerSlot) {
            if (!can_inline_pointer_slot(exec, cw)) {
                if (!inl_mark_mat_only(plan, cw, owned_mode)) return 0;
                continue;
            }
            plan->eff_handler[cw] = (uint16_t)h;
            if (!inl_cfg_enqueue_next(plan, cw, len, q, &qt)) return 0;
            continue;
        }
        if (owned_mode && is_attrwrite_slot_handler(h)) {
            if (!can_inline_attrwrite_slot(exec, cw)) {
                if (!inl_mark_mat_only(plan, cw, owned_mode)) return 0;
                continue;
            }
            plan->eff_handler[cw] = (uint16_t)h;
            if (!inl_cfg_enqueue_next(plan, cw, len, q, &qt)) return 0;
            continue;
        }
        int tc_rc = inl_cfg_visit_truth_or_contains(
            plan, cw, h, len, owned_mode, q, &qt);
        if (tc_rc != 0) {
            if (tc_rc < 0) {
                return 0;
            }
            continue;
        }
        if (owned_mode) {
            int bkind = (inl_classify_builtin_call_arm(h) !=
                         MJ_INL_BUILTIN_ARM_UNSUPPORTED)
                ? _PyMethodSpecial_CanInlineBuiltinWord(NULL, exec, cw, h)
                : 0;
            if (bkind > 0) {
                plan->is_builtin_call[cw] = (uint8_t)bkind;
                plan->eff_handler[cw] = (uint16_t)h;
                plan->has_branches = 1;
                plan->may_alloc = 1;
                if (!inl_cfg_enqueue_next(plan, cw, len, q, &qt)) return 0;
                continue;
            }
        }
        else if (inl_classify_builtin_call_arm(h) == MJ_INL_BUILTIN_ARM_BOUND1 &&
                 is_pure_len_builtin_word(exec, cw, h)) {
            plan->is_builtin_call[cw] = 1;
            plan->eff_handler[cw] = (uint16_t)h;
            plan->has_branches = 1;
            if (!inl_cfg_enqueue_next(plan, cw, len, q, &qt)) return 0;
            continue;
        }

        /* Apply speculative float narrowing before checking word eligibility;
         * un-inlineable words drop to mat_only (counted by budget below). */
        int eff = h;
        int spec = speculative_float_handler(exec, cw, h);
        if (spec != 0) {
            eff = spec;
        }
        if (!can_inline_word(exec, cw, eff, owned_mode, &plan->may_alloc)) {
            if (!inl_mark_mat_only(plan, cw, owned_mode)) return 0;
            continue;
        }
        plan->eff_handler[cw] = (uint16_t)eff;

        int tgt = _PyIR_StaticTarget(exec->words, cw);
        if (tgt >= 0) {
            if (tgt <= (int)cw || (uint32_t)tgt >= exec->nwords || !plan->is_head[tgt]) {
                if (!inl_mark_mat_only(plan, cw, owned_mode)) return 0;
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

    /* Enforce hot/cold word and L1i byte budgets, error-path pruning, and
     * ro_param_mask. */
    return inl_finalize_plan_budget(plan, owned_mode, depth,
                                    ancestors != NULL ? ancestors[0] : NULL);
}

/* Unpack instructions must retire temporary sources and drain displaced
 * destination finalizers sequentially between targets; Mode-1 virtual-frame
 * closes defer draining until word exit, so decline Mode-1 inlining for any
 * callee whose reachable non-materialized body executes an unpack with targets. */
/* A sync-inlined coroutine materializes its PyCoroObject lazily on
 * suspension, deopt, or exception.  If gen_alloc() hits OOM during
 * materialization, the runtime discards the virtual frame (and any nested
 * inlined callee frames in the chain) and unwinds directly to the caller
 * without entering any exception handler inside the coroutine or its nested
 * callees.  Decline sync-coro inlining whenever any reachable word in the
 * coroutine or any nested inlined callee is covered by a user exception
 * handler. */
static int
inl_sync_coro_has_reachable_exc_handler(const MJInlinePlan *plan)
{
    return plan->is_sync_coro && plan->has_user_exc_handler;
}

static int
inl_plan_has_deferred_unpack(const MJInlinePlan *plan)
{
    if (!plan->use_owned) {
        return 0;
    }
    const _PyCodeExec *exec = plan->exec;
    for (uint32_t cw = plan->start_w; cw < exec->nwords; ) {
        uint32_t wl = plan->wlen[cw] ? plan->wlen[cw] : 1u;
        if (plan->reach[cw] && !plan->mat_only[cw]) {
            uint16_t eh = plan->eff_handler[cw];
            if (eh >= ROP_FIRST_HANDLER &&
                eh - ROP_FIRST_HANDLER < ROP_NUM_ARMS)
            {
                int fam = _PyRop_Arms[eh - ROP_FIRST_HANDLER].family;
                if ((fam == ROP_FAMILY_Unpack || fam == ROP_FAMILY_UnpackStar) &&
                    IR_A(exec->words[cw]) > 0)
                {
                    return 1;
                }
            }
        }
        cw += wl;
    }
    return 0;
}

/* Mode-0 borrowed virtual frames do not own parameter references, so
 * overwriting or deleting any parameter slot only updates the borrowed vslot
 * and defers any synchronous __del__ side effect past the inlined callee body
 * (until the caller retires the argument temporary).  Require Mode-1 (owned
 * virtual frame) whenever any parameter slot is written or deleted so the
 * displaced owner closes and drains synchronously inside the callee. */
static int
inl_plan_has_mode0_param_write(const MJInlinePlan *plan)
{
    if (plan->use_owned) {
        return 0;
    }
    int tp = (int)plan->total_params;
    if (tp <= 0) {
        return 0;
    }
    if (tp > 32) {
        return 1;
    }
    uint32_t all_p = (tp == 32) ? ~0u : ((1u << tp) - 1u);
    if ((plan->ro_param_mask & all_p) != all_p) {
        return 1;
    }
    if (plan->trailing_get_w >= 0 && (int)plan->trailing_dst < tp) {
        return 1;
    }
    return 0;
}

int
_PyMethodInline_AnalyzeCalleeFromParts(const _PyIRWord *caller_words,
                                       uint32_t call_w, int call_handler,
                                       uint32_t fver, uint32_t type_ver,
                                       PyFunctionObject *known_func,
                                       const _PyFbCallee *ce,
                                       const _PyBindPlan *bp,
                                       const void *fb_ptr, int depth,
                                       int allow_owned,
                                       const _PyCodeExec *const *ancestors,
                                       MJInlinePlan *plan)
{
    if (depth >= MJ_INLINE_MAX_DEPTH + 1) {
        return 0;
    }
    if (ancestors != NULL && ancestors[0] != NULL &&
        _PyJitPolicy_DisableInlining(_PyInterpreterState_GET(), ancestors[0]))
    {
        return 0;
    }
    if (!extract_call_target(caller_words, call_w, call_handler, fver, type_ver,
                             known_func, ce, bp, fb_ptr, depth, ancestors, plan)) {
        return 0;
    }
    /* Try Mode 0 (pure / 2PC) first when eligible (zero RC overhead).
     * At depth >= 2, cap pure leaf callees tightly to guard L1i footprint;
     * depth == MJ_INLINE_MAX_DEPTH is restricted to tiny pure leaves (<= 16w). */
    int tried_mode0 = 0;
    if (!plan->use_owned) {
        tried_mode0 = 1;
        if (analyze_callee_cfg(plan, depth, ancestors, 0, 0) &&
            !inl_plan_has_mode0_param_write(plan) &&
            (depth < 2 ||
             (depth < MJ_INLINE_MAX_DEPTH && plan->hot_words <= 32u &&
              plan->nwrites <= 1) ||
             (depth == MJ_INLINE_MAX_DEPTH && plan->commit_start_w < 0 &&
              plan->hot_words <= 16u && plan->max_depth_used == (uint8_t)(depth + 1)))) {
            return 1;
        }
        if (!plan->is_head[plan->start_w]) {
            return 0;
        }
    }
    /* Fall back to Mode 1 (owned virtual frame + lazy materialization).
     * Mode-1 is capped at depth <= 1 (2-level MJMatChain); Binary/Add.PyMethod
     * Mode-1 requires depth == 0 so NotImplemented reflection runs
     * BinaryAfterFirst on a live caller frame. */
    if (allow_owned && depth <= 1 && call_w <= 0xFFFFFu &&
        !(plan->call_kind == MJ_INL_BINARY && depth > 0) &&
        analyze_callee_cfg(plan, depth, ancestors, 1, tried_mode0) &&
        !inl_plan_has_deferred_unpack(plan) &&
        !inl_sync_coro_has_reachable_exc_handler(plan)) {
        return 1;
    }
    return 0;
}

int
_PyMethodInline_AnalyzeCallee(const _PyIRWord *caller_words, uint32_t call_w,
                              int call_handler, int depth, int allow_owned,
                              const _PyCodeExec *const *ancestors,
                              MJInlinePlan *plan)
{
    _PyIRWord head = caller_words[call_w];
    if (call_handler == ROP_HANDLER_Add_PyMethod ||
        call_handler == ROP_HANDLER_Binary_PyMethod) {
        uint32_t fb_idx = (call_handler == ROP_HANDLER_Binary_PyMethod)
            ? (uint32_t)(caller_words[call_w + 1] & 0xFFFFu)
            : (uint32_t)IR_D(head);
        if (fb_idx == IR_FB_SHARED) {
            return 0;
        }
        const _PyFbHeader *fh = _PyIR_FbEntry(caller_words, fb_idx);
        if (fh == NULL || fh->kind != FB_BINARY) {
            return 0;
        }
        const _PyFbBinary *bfb = (const _PyFbBinary *)fh;
        uint32_t op = (call_handler == ROP_HANDLER_Add_PyMethod)
            ? (uint32_t)NB_ADD : (uint32_t)IR_D(head);
        PyFunctionObject *live_method = inl_resolve_live_binary_method(bfb, op);
        if (live_method == NULL ||
            bfb->rhs_kind > 2 || (bfb->rhs_kind == 0 && bfb->rhs_version == 0)) {
            return 0;
        }
        return _PyMethodInline_AnalyzeCalleeFromParts(
            caller_words, call_w, call_handler, bfb->func_version, bfb->lhs_version,
            live_method, NULL, NULL, bfb, depth, allow_owned, ancestors, plan);
    }
    if (call_handler == ROP_HANDLER_GetAttr_Property) {
        uint32_t fb_idx = IR_D(head);
        if (fb_idx == IR_FB_SHARED) {
            return 0;
        }
        const _PyFbHeader *fh = _PyIR_FbEntry(caller_words, fb_idx);
        if (fh == NULL || fh->kind != FB_ATTR) {
            return 0;
        }
        const _PyFbAttr *afb = (const _PyFbAttr *)fh;
        if (afb->type_version == 0 || !_PyFunction_IsVersionValid(afb->func_version)) {
            return 0;
        }
        PyValueBorrow fv = _PyValueGuarded_Load(afb->class_value);
        if (!PyValue_IsObject(fv) ||
            !_PyMethodInline_AttrClassValueLive(afb->type_version, fv)) {
            return 0;
        }
        PyObject *fobj = PyValue_AsKnownObjectBorrow(fv);
        if (!Py_IS_TYPE(fobj, &PyFunction_Type) ||
            ((PyFunctionObject *)fobj)->func_version != afb->func_version) {
            return 0;
        }
        return _PyMethodInline_AnalyzeCalleeFromParts(
            caller_words, call_w, call_handler, afb->func_version, afb->type_version,
            (PyFunctionObject *)fobj, NULL, NULL, afb, depth, allow_owned, ancestors, plan);
    }
    if (call_handler == ROP_HANDLER_GetItem_Getitem) {
        uint32_t fb_idx = IR_D(head);
        if (fb_idx == IR_FB_SHARED) {
            return 0;
        }
        const _PyFbHeader *fh = _PyIR_FbEntry(caller_words, fb_idx);
        if (fh == NULL || fh->kind != FB_BINARY) {
            return 0;
        }
        const _PyFbBinary *bfb = (const _PyFbBinary *)fh;
        uint32_t tv = bfb->lhs_version;
        if (tv == 0) {
            return 0;
        }
        PyTypeObject *tp = _PyType_LookupByVersion(tv);
        if (tp == NULL || !PyType_Check(tp) ||
            !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || tp->tp_version_tag != tv) {
            return 0;
        }
        PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
        PyFunctionObject *gi = (PyFunctionObject *)
            FT_ATOMIC_LOAD_PTR_ACQUIRE(ht->_spec_cache.getitem);
        uint32_t gv = FT_ATOMIC_LOAD_UINT32_RELAXED(ht->_spec_cache.getitem_version);
        if (gi == NULL || !_PyFunction_IsVersionValid(gv) || gi->func_version != gv) {
            return 0;
        }
        return _PyMethodInline_AnalyzeCalleeFromParts(
            caller_words, call_w, call_handler, gv, tv, gi,
            NULL, NULL, bfb, depth, allow_owned, ancestors, plan);
    }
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
    const _PyFbCallee *ce = NULL;
    const _PyBindPlan *bp = NULL;
    uint32_t tv = 0;
    if (call_handler == ROP_HANDLER_Call_PyGeneral ||
        call_handler == ROP_HANDLER_Call_PlanGenerator ||
        call_handler == ROP_HANDLER_CallKw_Plan ||
        call_handler == ROP_HANDLER_CallKw_Generator) {
        bp = &cfb->plan;
    }
    else if (call_handler == ROP_HANDLER_Call_Generic) {
        uint32_t sk = FT_ATOMIC_LOAD_UINT32_RELAXED(cfb->seen.key);
        uint32_t sc = FT_ATOMIC_LOAD_UINT32_RELAXED(cfb->seen.count);
        if (sc < 4 || sk < FUNC_VERSION_FIRST_VALID || sk == _PyFbCallKey_MEGA) {
            return 0;
        }
        fver = sk;
    }
    else if (call_handler == ROP_HANDLER_Call_BoundGeneral) {
        /* Uses cfb->func_version with no _PyFbCallee/_PyBindPlan */
    }
    else {
        ce = &cfb->callee;
        tv = (call_handler == ROP_HANDLER_Call_Init) ? cfb->type_version : 0;
    }
    return _PyMethodInline_AnalyzeCalleeFromParts(
        caller_words, call_w, call_handler, fver, tv, NULL, ce, bp, NULL,
        depth, allow_owned, ancestors, plan);
}

#endif  /* _PY_JIT_SUPPORTED */
