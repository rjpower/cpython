/*
 * Table-driven builtin and method intrinsic specializations (isinstance, len,
 * dict.get, list/deque append and pop0, str affixes, getattr/hasattr, int())
 * matched against Call.* words during Method-JIT expansion.
 *
 * Emits fast-path IR through MJIntrinsicSinkCtx after guarding exact callee
 * identity, arity, and argument shape; declines cleanly (returning 0) before
 * any observable effect so generic call lowering handles unmatched cases.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_frame.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_intrinsics.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_long_value.h"
#include "pycore_methodobject.h"
#include "pycore_object.h"
#include "pycore_pyhash.h"
#include "pycore_rop_bind.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_typecache.h"
#include "pycore_typeobject.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

static int
isinstance_extract_const_types(const MJInlineSite *site, const MJBlockEmit *be,
                               _PyJitRef cls_ref, int a1_slot,
                               const PyTypeObject *types[4],
                               int *out_ntypes, int *out_known_type,
                               int64_t *out_hint_word, int *out_from_hint,
                               int *out_hint_builtin, int *out_need_cell)
{
    *out_ntypes = 0;
    *out_known_type = 0;
    *out_hint_word = 0;
    *out_from_hint = 0;
    *out_hint_builtin = 0;
    *out_need_cell = 0;
    int64_t word = 0;
    int from_hint = 0, hint_builtin = 0;
    if (!_PyMethodSpecial_ResolveConstOrHintWord(site, be, cls_ref, a1_slot, &word,
                                    &from_hint, &hint_builtin)) {
        return 0;
    }
    PyValueBorrow cv = { (uintptr_t)word };
    if (!PyValue_IsObject(cv)) {
        return 0;
    }
    PyObject *co = PyValue_AsKnownObjectBorrow(cv);
    if (Py_IS_TYPE(co, &PyType_Type)) {
        const PyTypeObject *t = (const PyTypeObject *)co;
        if (!from_hint) {
            *out_known_type = 1;
        }
        if (_PyJitType_HasImmutableClass(t) &&
            (site->ic == NULL || !_PyValue_PointerOwnsCount(cv)) &&
            t->tp_primary_depth >= 1 &&
            t->tp_primary_depth <= _Py_PRIMARY_SUPERS_DEPTH) {
            types[0] = t;
            *out_ntypes = 1;
            *out_hint_word = word;
            *out_from_hint = from_hint;
            *out_hint_builtin = hint_builtin;
            *out_need_cell = from_hint && !(t->tp_flags & _Py_TPFLAGS_STATIC_BUILTIN);
            return 1;
        }
        return 0;
    }
    if (PyTuple_CheckExact(co)) {
        Py_ssize_t n = PyTuple_GET_SIZE(co);
        if (n < 1 || n > 4) {
            return 0;
        }
        for (Py_ssize_t i = 0; i < n; i++) {
            PyValueBorrow iv = PyTuple_GET_VALUE(co, i);
            if (!PyValue_IsObject(iv)) {
                return 0;
            }
            PyObject *io = PyValue_AsKnownObjectBorrow(iv);
            if (!Py_IS_TYPE(io, &PyType_Type)) {
                return 0;
            }
            const PyTypeObject *t = (const PyTypeObject *)io;
            if (!_PyJitType_HasImmutableClass(t) ||
                (site->ic != NULL && _PyValue_PointerOwnsCount(iv)) ||
                t->tp_primary_depth < 1 ||
                t->tp_primary_depth > _Py_PRIMARY_SUPERS_DEPTH) {
                return 0;
            }
            types[i] = t;
        }
        *out_ntypes = (int)n;
        *out_hint_word = word;
        *out_from_hint = from_hint;
        *out_hint_builtin = hint_builtin;
        *out_need_cell = from_hint;
        return 1;
    }
    return 0;
}

/* ---- Table-driven C-builtin and method intrinsics ---- */

typedef struct {
    const MJInlineSite *site;
    uint16_t *next_slot;
    MJBlockEmit *be;
    uint16_t call_op;
    const _PyJitRef *args;
    const _PyFbHeader *fh;
    const int32_t *succ;
    const int16_t *pslot;
    PyCFunction expected_meth;
    _PyCollectionsDequeAppendInfo deque_append;
    int arg_n;
    int self_slot;
    int arg_base;
    int fn_slot;
    int is_bound_cfunc;
} MJIntrinsicCtx;

typedef int (*MJIntrinsicEmitFn)(const MJIntrinsicCtx *ctx);

static int32_t emit_builtin_cvalue_fallback(const MJIntrinsicCtx *ctx);
static int32_t emit_cvalue_fallback(const MJIntrinsicCtx *ctx);

static inline int32_t
emit_method_cvalue_fallback(const MJIntrinsicCtx *ctx)
{
    return ctx->is_bound_cfunc
        ? emit_builtin_cvalue_fallback(ctx)
        : emit_cvalue_fallback(ctx);
}

static inline int
be_guard_bound_cfunc_self(MJBlockEmit *be, const MJIntrinsicCtx *ctx,
                          int32_t fallback_bid)
{
    if (!ctx->is_bound_cfunc) {
        return 0;
    }
    _PyJitRef present = mj_emit_node(be, _PyJitB_val_Present(ctx->args[1]), _PyJIT_REP_BOOL);
    return _PyMethodJit_BeEmitGuard(be, present, fallback_bid);
}

static int32_t
emit_bound2_call_fallback(const MJIntrinsicCtx *ctx, uint16_t call_op,
                          const _PyRopBinding *b, int a0_slot, int a1_slot)
{
    const MJInlineSite *site = ctx->site;
    if (site->ic != NULL) {
        return ctx->succ[1];
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    _PyJitRef fb_args[3] = {
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)b),
        site_load_slot(site, &fbe, a0_slot),
        site_load_slot(site, &fbe, a1_slot),
    };
    int16_t fb_pslots[2] = { ctx->pslot[0], -1 };
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), call_op,
                          fb_args, 3, _PyJIT_NO_REF, 2,
                          site_needs_drain(site, call_op),
                          ctx->succ, fb_pslots, NULL);
    return fallback_bid;
}

/* Return 1 when `cls_slot` is written by a local 2-element Build.Tuple in the
 * same code object, allowing PEA to scalarize `isinstance(x, (a, b))` even
 * outside hot loops without emitting cold tuple2 trees for dynamic `cls`. */
static int
isinstance_cls_is_local_tuple2(const MJInlineSite *site, int cls_slot)
{
    if (site == NULL || site->words == NULL || cls_slot < 0) {
        return 0;
    }
    uint32_t w = 0;
    while (w < site->word_idx) {
        int h = (int)IR_HANDLER(site->words[w]);
        uint32_t wlen = (uint32_t)_PyIR_WordLength(site->words[w]);
        if (wlen == 0) {
            break;
        }
        if (h == ROP_HANDLER_Build_Tuple &&
            (int)IR_A(site->words[w]) == cls_slot)
        {
            int first = 0, is_src = 0;
            int cnt = _PyIR_SpanBoundsForHandle(
                &site->words[w], ROP_HANDLER_Build_Tuple,
                _PyIR_SpanHandle(0), &first, &is_src);
            if (cnt == 2 && is_src) {
                return 1;
            }
        }
        w += wlen;
    }
    return 0;
}

static int
emit_isinstance_dynamic_in_block(const MJInlineSite *site, MJBlockEmit *be,
                                 int x_kind, _PyJitRef x_ref, _PyJitRef cls_ref,
                                 int a0_slot, int a1_slot, int cls_known_type,
                                 int32_t ok_bid, int16_t ok_pslot,
                                 int32_t fallback_bid)
{
    MJMethod *m = site->m;
    if (!cls_known_type) {
        _PyJitRef is_cobj = mj_emit_node(be, _PyJitB_val_IsObject(cls_ref), _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(be, is_cobj, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef co = mj_emit_node(be, _PyJitB_val_AsObject(cls_ref), _PyJIT_REP_PTR);

    /* Exact-type fast check (tp == co) for heap-object x: resolves exact
     * instances in one pointer compare (even for custom metaclasses, matching
     * PyObject_IsInstance) and lets PEA fold isinstance(virtual_obj, Cls) to
     * constant True. */
    MJBlockEmit ne_be;
    MJBlockEmit *cur_be = be;
    _PyJitRef cur_x = x_ref;
    _PyJitRef cur_cls = cls_ref;
    _PyJitRef cur_co = co;
    if (x_kind == _PyJIT_ISINSTANCE_X_KNOWN_OBJ) {
        _PyJitRef xo = mj_emit_node(be, _PyJitB_val_AsObject(x_ref), _PyJIT_REP_PTR);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            be, xo, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef exact = be_cmp_bool(be, _PyJIT_OP_arith_Eq, tp, co);
        int32_t true_bid = _PyMethodCfg_AddBlock(m, -1, _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))).v;
        int32_t non_exact_bid = _PyMethodCfg_AddBlock(m, -1, _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))).v;
        if (true_bid < 0 || non_exact_bid < 0) {
            return -1;
        }
        MJBlockEmit tbe;
        _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
        mj_store_tpl(&tbe, JIT_TPL_SLOT(ok_pslot),
            _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_True)));
        _PyMethodCfg_SetJump(tbe.m, jit_block_id(tbe.bid), jit_block_id(ok_bid));

        _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), exact,
                               jit_block_id(true_bid), jit_block_id(non_exact_bid));

        _PyMethodJit_BeInit(&ne_be, m, non_exact_bid, site->py_word,
                            be->frame_phase, NULL);
        cur_be = &ne_be;
        cur_x = site_load_slot(site, cur_be, a0_slot);
        cur_cls = site_load_slot(site, cur_be, a1_slot);
        cur_co = mj_emit_node(cur_be, _PyJitB_val_AsObject(cur_cls), _PyJIT_REP_PTR);
    }

    if (cls_known_type) {
        MJIntrinsicSinkCtx sctx = {cur_be, fallback_bid};
        _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
        _PyJitRef res = _PyJIT_NO_REF;
        if (_PyJitIntrinsic_EmitIsInstance(&sink, x_kind, cur_x, cur_cls,
                                           NULL, 0, 1, &res) < 0) {
            return -1;
        }
        mj_store_tpl(cur_be, JIT_TPL_SLOT(ok_pslot), res);
        _PyMethodCfg_SetJump(cur_be->m, jit_block_id(cur_be->bid), jit_block_id(ok_bid));
        return m->failed ? -1 : 0;
    }

    _PyJitRef ctp = _PyMethodJit_BeLoadFieldCached(
        cur_be, cur_co, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    if (!mj_should_expand_rich_fallback(
            m, site->py_word,
            _PyMethodCfg_IsCold(cur_be->m, jit_block_id(cur_be->bid))) &&
        !isinstance_cls_is_local_tuple2(site, a1_slot))
    {
        _PyJitRef caflags = _PyMethodJit_BeLoadFieldCached(
            cur_be, ctp, JIT_FIELD(Type_attr_flags), _PyJIT_REP_I64, -1);
        _PyJitRef has_plain = be_arith_i64(
            cur_be, _PyJIT_OP_arith_And, caflags,
            _PyMethodJit_BeConst(cur_be, _PyJIT_REP_I64,
                                 (int64_t)_Py_TPATTR_PLAIN_INSTANCECHECK));
        _PyJitRef is_plain = be_cmp_bool(
            cur_be, _PyJIT_OP_arith_Ne, has_plain,
            _PyMethodJit_BeConst(cur_be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(cur_be, is_plain, fallback_bid) < 0) {
            return -1;
        }
        MJIntrinsicSinkCtx ssctx = {cur_be, fallback_bid};
        _PyJitEmitSink ssink = mj_make_intrinsic_sink(&ssctx);
        _PyJitRef sres = _PyJIT_NO_REF;
        if (_PyJitIntrinsic_EmitIsInstance(&ssink, x_kind, cur_x, cur_cls,
                                           NULL, 0, 1, &sres) < 0) {
            return -1;
        }
        mj_store_tpl(cur_be, JIT_TPL_SLOT(ok_pslot), sres);
        _PyMethodCfg_SetJump(cur_be->m, jit_block_id(cur_be->bid),
                             jit_block_id(ok_bid));
        return m->failed ? -1 : 0;
    }

    /* Compare ctp == &PyTuple_Type before inspecting Type.attr_flags so PEA
     * constant-folds local 2-tuple cls arguments straight to tup2_bid and
     * eliminates the single-type arm without escaping the virtual tuple. */
    _PyJitRef is_tuple = be_cmp_bool(
        cur_be, _PyJIT_OP_arith_Eq, ctp,
        _PyMethodJit_BeConst(cur_be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyTuple_Type));
    int32_t single_bid = _PyMethodCfg_AddBlock(m, -1, _PyMethodCfg_IsCold(cur_be->m, jit_block_id(cur_be->bid))).v;
    int32_t tup2_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (single_bid < 0 || tup2_bid < 0) {
        return -1;
    }
    _PyMethodCfg_SetBranch(cur_be->m, jit_block_id(cur_be->bid), is_tuple,
                           jit_block_id(tup2_bid), jit_block_id(single_bid));

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, single_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef sx = site_load_slot(site, &sbe, a0_slot);
    _PyJitRef scls = site_load_slot(site, &sbe, a1_slot);
    _PyJitRef sco = mj_emit_node(&sbe, _PyJitB_val_AsObject(scls), _PyJIT_REP_PTR);
    _PyJitRef sctp = _PyMethodJit_BeLoadFieldCached(
        &sbe, sco, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef saflags = _PyMethodJit_BeLoadFieldCached(
        &sbe, sctp, JIT_FIELD(Type_attr_flags), _PyJIT_REP_I64, -1);
    _PyJitRef shas_plain = be_arith_i64(
        &sbe, _PyJIT_OP_arith_And, saflags,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64,
                             (int64_t)_Py_TPATTR_PLAIN_INSTANCECHECK));
    _PyJitRef sis_plain = be_cmp_bool(
        &sbe, _PyJIT_OP_arith_Ne, shas_plain,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&sbe, sis_plain, fallback_bid) < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx ssctx = {&sbe, fallback_bid};
    _PyJitEmitSink ssink = mj_make_intrinsic_sink(&ssctx);
    _PyJitRef sres = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitIsInstance(&ssink, x_kind, sx, scls,
                                       NULL, 0, 1, &sres) < 0) {
        return -1;
    }
    mj_store_tpl(&sbe, JIT_TPL_SLOT(ok_pslot), sres);
    _PyMethodCfg_SetJump(sbe.m, jit_block_id(sbe.bid), jit_block_id(ok_bid));

    MJBlockEmit t2be;
    _PyMethodJit_BeInit(&t2be, m, tup2_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef tx = site_load_slot(site, &t2be, a0_slot);
    _PyJitRef tcls = site_load_slot(site, &t2be, a1_slot);
    MJIntrinsicSinkCtx t2sctx = {&t2be, fallback_bid};
    _PyJitEmitSink t2sink = mj_make_intrinsic_sink(&t2sctx);
    _PyJitRef t2res = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitIsInstanceTuple2(&t2sink, x_kind, tx, tcls,
                                             &t2res) < 0) {
        return -1;
    }
    mj_store_tpl(&t2be, JIT_TPL_SLOT(ok_pslot), t2res);
    _PyMethodCfg_SetJump(t2be.m, jit_block_id(t2be.bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 0;
}

/* Pure-C cold rescue block for builtin isinstance(x, cls) when the inline
 * fast path declines (1-tuple / 3+-tuple cls such as ensure_list's
 * (list, tuple, set), multiple-inheritance x with tp_mro_in_primary == 0,
 * depth > 8, or uncached _tp_attr_flags).
 *
 * Uses only no-Python / no-alloc / no-raise builtins.* ops so inlined callees
 * (site->ic != NULL) resolve pure plain-metaclass / plain-__class__ checks
 * without materializing a virtual frame, while still routing any custom
 * __instancecheck__, custom __class__, UnionType, nested tuple, or TypeError
 * to fallback_bid (mat_interp for inlined sites). */
static int32_t
emit_isinstance_plain_rescue(const MJInlineSite *site, uint8_t frame_phase,
                             int a0_slot, int a1_slot,
                             int32_t ok_bid, int16_t ok_pslot,
                             int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int32_t rescue_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t rtup_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t rcls_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (rescue_bid < 0 || rtup_bid < 0 || rcls_bid < 0) {
        return -1;
    }

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, rescue_bid, site->py_word, frame_phase, NULL);
    _PyJitRef rcls = site_load_slot(site, &rbe, a1_slot);
    if (_PyMethodJit_BeEmitGuard(
            &rbe, mj_emit_node(&rbe, _PyJitB_val_Present(rcls), _PyJIT_REP_BOOL),
            fallback_bid) < 0 ||
        _PyMethodJit_BeEmitGuard(
            &rbe, mj_emit_node(&rbe, _PyJitB_val_IsObject(rcls), _PyJIT_REP_BOOL),
            fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef rco = mj_emit_node(&rbe, _PyJitB_val_AsObject(rcls), _PyJIT_REP_PTR);
    _PyJitRef rctp = _PyMethodJit_BeLoadFieldCached(
        &rbe, rco, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_tup = be_cmp_bool(
        &rbe, _PyJIT_OP_arith_Eq, rctp,
        _PyMethodJit_BeConst(&rbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyTuple_Type));
    _PyMethodCfg_SetBranch(m, jit_block_id(rescue_bid), is_tup,
                           jit_block_id(rtup_bid), jit_block_id(rcls_bid));

    /* Tuple of plain classes (len 0, 1, 2, 3, ...). */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, rtup_bid, site->py_word, frame_phase, NULL);
    _PyJitRef tx = site_load_slot(site, &tbe, a0_slot);
    _PyJitRef tcls = site_load_slot(site, &tbe, a1_slot);
    _PyJitRef tco = mj_emit_node(&tbe, _PyJitB_val_AsObject(tcls), _PyJIT_REP_PTR);
    _PyJitRef tok = mj_emit_node(&tbe, _PyJitB_builtins_PlainClasses(tco),
                                 _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&tbe, tok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef thit = mj_emit_node(&tbe, _PyJitB_builtins_IsInstanceOfAny(tx, tco),
                                  _PyJIT_REP_BOOL);
    _PyJitRef toc = mj_emit_node(&tbe, _PyJitB_builtins_HasObjectClass(tx),
                                 _PyJIT_REP_BOOL);
    _PyJitRef tdec = mj_emit_node(&tbe, _PyJitB_arith_Or(thit, toc),
                                  _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&tbe, tdec, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tres = mj_emit_node(
        &tbe,
        _PyJitB_val_TruthObject(thit, _PyMethodJit_BeConst(&tbe, _PyJIT_REP_BOOL, 0)),
        _PyJIT_REP_WORD);
    mj_store_tpl(&tbe, JIT_TPL_SLOT(ok_pslot), tres);
    _PyMethodCfg_SetJump(m, jit_block_id(rtup_bid), jit_block_id(ok_bid));

    /* Single plain-metaclass type (covers MI tp_mro_in_primary == 0, depth > 8,
     * and uncached _tp_attr_flags). */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, rcls_bid, site->py_word, frame_phase, NULL);
    _PyJitRef cx = site_load_slot(site, &cbe, a0_slot);
    _PyJitRef ccls = site_load_slot(site, &cbe, a1_slot);
    _PyJitRef cco = mj_emit_node(&cbe, _PyJitB_val_AsObject(ccls), _PyJIT_REP_PTR);
    _PyJitRef cctp = _PyMethodJit_BeLoadFieldCached(
        &cbe, cco, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef cok = mj_emit_node(&cbe, _PyJitB_builtins_PlainMetaclass(cctp),
                                 _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&cbe, cok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef chit = mj_emit_node(&cbe, _PyJitB_builtins_IsInstanceOf(cx, cco),
                                  _PyJIT_REP_BOOL);
    _PyJitRef coc = mj_emit_node(&cbe, _PyJitB_builtins_HasObjectClass(cx),
                                 _PyJIT_REP_BOOL);
    _PyJitRef cdec = mj_emit_node(&cbe, _PyJitB_arith_Or(chit, coc),
                                  _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&cbe, cdec, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cres = mj_emit_node(
        &cbe,
        _PyJitB_val_TruthObject(chit, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_BOOL, 0)),
        _PyJIT_REP_WORD);
    mj_store_tpl(&cbe, JIT_TPL_SLOT(ok_pslot), cres);
    _PyMethodCfg_SetJump(m, jit_block_id(rcls_bid), jit_block_id(ok_bid));

    return m->failed ? -1 : rescue_bid;
}

static int
emit_intrinsic_isinstance(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    _PyJitRef x_ref, cls_ref;
    int a0_slot, a1_slot;
    int32_t fallback_bid;
    if (ctx->call_op == _PyJIT_OP_call_Bound2) {
        if (ctx->fh == NULL || ctx->fh->kind != FB_CALL) {
            return 0;
        }
        const _PyRopBinding *b = ((const _PyFbCall *)ctx->fh)->bound.binding;
        const _PyRopBinding *isinstance_binding = _PyRop_BindingNamed("isinstance");
        int has_self = _PyIR_CallHasSelf(wp[0]);
        if (b == NULL || b != isinstance_binding || b->arity != 2 ||
            (int)IR_C(wp[0]) != has_self + 2) {
            return 0;
        }
        a0_slot = _PyIR_CallOperand(wp, has_self + 0);
        a1_slot = _PyIR_CallOperand(wp, has_self + 1);
        x_ref = ctx->args[1];
        cls_ref = ctx->args[2];
        fallback_bid = emit_bound2_call_fallback(
            ctx, _PyJIT_OP_call_Bound2, b, a0_slot, a1_slot);
        if (fallback_bid < 0) {
            return -1;
        }
    }
    else {
        if (ctx->arg_n != 2) {
            return 0;
        }
        a0_slot = _PyIR_CallOperand(wp, ctx->arg_base + 0);
        a1_slot = _PyIR_CallOperand(wp, ctx->arg_base + 1);
        x_ref = ctx->args[2];
        cls_ref = ctx->args[3];
        fallback_bid = emit_builtin_cvalue_fallback(ctx);
        if (fallback_bid < 0) {
            return -1;
        }
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)ctx->expected_meth),
                         fallback_bid) < 0) {
            return -1;
        }
    }

    int32_t rescue_bid = emit_isinstance_plain_rescue(
        site, be->frame_phase, a0_slot, a1_slot, ok_bid, ok_pslot, fallback_bid);
    if (rescue_bid < 0) {
        return -1;
    }

    const PyTypeObject *types[4] = {NULL, NULL, NULL, NULL};
    int ntypes = 0;
    int cls_known_type = 0;
    int64_t hint_word = 0;
    int from_hint = 0, hint_builtin = 0, need_cell = 0;
    int has_const = isinstance_extract_const_types(
        site, be, cls_ref, a1_slot, types, &ntypes, &cls_known_type,
        &hint_word, &from_hint, &hint_builtin, &need_cell);
    uint8_t xflags = (be->ebb != NULL) ? _PyMethodJit_EbbFlags(be->ebb, x_ref) : 0;

    if (has_const) {
        if (from_hint &&
            _PyMethodSpecial_EmitBakedHintGuard(be, cls_ref, hint_word, hint_builtin,
                                                need_cell, rescue_bid) < 0) {
            return -1;
        }
        MJIntrinsicSinkCtx sctx = {be, rescue_bid};
        _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
        _PyJitRef res = _PyJIT_NO_REF;
        if ((xflags & MJ_FACT_NUMBER) != 0) {
            if (_PyJitIntrinsic_EmitIsInstance(&sink, _PyJIT_ISINSTANCE_X_NONOBJ,
                                               x_ref, cls_ref, types, ntypes, 1,
                                               &res) < 0) {
                return -1;
            }
        }
        else {
            if ((xflags & MJ_FACT_OBJECT) == 0) {
                int has_num = 0;
                for (int i = 0; i < ntypes; i++) {
                    if (types[i] == &PyLong_Type || types[i] == &PyFloat_Type ||
                        types[i] == &PyBaseObject_Type) {
                        has_num = 1;
                    }
                }
                int32_t nonobj_bid = _PyMethodCfg_AddBlock(m, -1, has_num ? 0 : 1).v;
                if (nonobj_bid < 0) {
                    return -1;
                }
                MJBlockEmit nbe;
                _PyMethodJit_BeInit(&nbe, m, nonobj_bid, site->py_word,
                                    be->frame_phase, NULL);
                _PyJitRef nx = site_load_slot(site, &nbe, a0_slot);
                MJIntrinsicSinkCtx nsctx = {&nbe, rescue_bid};
                _PyJitEmitSink nsink = mj_make_intrinsic_sink(&nsctx);
                _PyJitRef nres = _PyJIT_NO_REF;
                if (_PyJitIntrinsic_EmitIsInstance(&nsink, _PyJIT_ISINSTANCE_X_NONOBJ,
                                                   nx, _PyJIT_NO_REF, types, ntypes, 1,
                                                   &nres) < 0) {
                    return -1;
                }
                mj_store_tpl(&nbe, JIT_TPL_SLOT(ok_pslot), nres);
                _PyMethodCfg_SetJump(nbe.m, jit_block_id(nbe.bid), jit_block_id(ok_bid));

                _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(x_ref), _PyJIT_REP_BOOL);
                if (_PyMethodJit_BeEmitGuard(be, is_obj, nonobj_bid) < 0) {
                    return -1;
                }
            }
            if (_PyJitIntrinsic_EmitIsInstance(&sink, _PyJIT_ISINSTANCE_X_KNOWN_OBJ,
                                               x_ref, cls_ref, types, ntypes, 1,
                                               &res) < 0) {
                return -1;
            }
        }
        mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
        return m->failed ? -1 : 1;
    }

    if ((xflags & MJ_FACT_NUMBER) != 0) {
        if (emit_isinstance_dynamic_in_block(site, be, _PyJIT_ISINSTANCE_X_NONOBJ,
                                             x_ref, cls_ref, a0_slot, a1_slot,
                                             cls_known_type, ok_bid, ok_pslot,
                                             rescue_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
    if ((xflags & MJ_FACT_OBJECT) == 0) {
        int32_t nonobj_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (nonobj_bid < 0) {
            return -1;
        }
        MJBlockEmit nbe;
        _PyMethodJit_BeInit(&nbe, m, nonobj_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef nx = site_load_slot(site, &nbe, a0_slot);
        _PyJitRef ncls = site_load_slot(site, &nbe, a1_slot);
        if (emit_isinstance_dynamic_in_block(site, &nbe, _PyJIT_ISINSTANCE_X_NONOBJ,
                                             nx, ncls, a0_slot, a1_slot,
                                             cls_known_type, ok_bid, ok_pslot,
                                             rescue_bid) < 0) {
            return -1;
        }
        _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(x_ref), _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(be, is_obj, nonobj_bid) < 0) {
            return -1;
        }
    }
    if (emit_isinstance_dynamic_in_block(site, be, _PyJIT_ISINSTANCE_X_KNOWN_OBJ,
                                         x_ref, cls_ref, a0_slot, a1_slot,
                                         cls_known_type, ok_bid, ok_pslot,
                                         rescue_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
emit_intrinsic_list_append(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int32_t fallback_bid;
    if (!ctx->is_bound_cfunc) {
        if (ctx->fh == NULL || ctx->fh->kind != FB_CALL) {
            return 0;
        }
        const _PyRopBinding *b = ((const _PyFbCall *)ctx->fh)->bound.binding;
        const _PyRopBinding *append_binding = _PyRop_BindingNamed("append");
        const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
        const _PyIRWord *wp = &site->words[site->word_idx];
        if (b == NULL || b != append_binding || b->arity != 2 ||
            fmt->operands != _PyIR_OPERANDS_CALL ||
            !_PyIR_CallHasSelf(wp[0]) || IR_C(wp[0]) != 2) {
            return 0;
        }
        fallback_bid = emit_bound2_call_fallback(
            ctx, _PyJIT_OP_call_BoundMethod2, b,
            _PyIR_CallOperand(wp, 0), _PyIR_CallOperand(wp, 1));
        if (fallback_bid < 0) {
            return -1;
        }
    }
    else {
        if (ctx->arg_n != 1) {
            return 0;
        }
        fallback_bid = emit_builtin_cvalue_fallback(ctx);
        if (fallback_bid < 0) {
            return -1;
        }
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)ctx->expected_meth),
                         fallback_bid) < 0 ||
            be_guard_bound_cfunc_self(be, ctx, fallback_bid) < 0) {
            return -1;
        }
    }
    MJIntrinsicSinkCtx sctx = {be, fallback_bid};
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef res = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitListAppend(&sink, ctx->args[1], ctx->args[2],
                                       &res) < 0) {
        return -1;
    }
    mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 1;
}

static int
emit_intrinsic_deque_append(const MJIntrinsicCtx *ctx)
{
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    MJMethod *m = ctx->site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (m->tier == MJ_TIER_BASELINE || _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) ||
        ok_pslot < 0 || ctx->arg_n != 1 ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 12) {
        return 0;
    }
    int32_t fallback_bid = emit_method_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0 ||
        be_guard_bound_cfunc_self(be, ctx, fallback_bid) < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx sctx = {be, fallback_bid};
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef res = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitDequeAppend(&sink, &ctx->deque_append,
                                        ctx->args[1], ctx->args[2], &res) < 0) {
        return -1;
    }
    mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 1;
#else
    (void)ctx;
    return 0;
#endif
}

/* Single-block fast path for len(x).  Top-level JIT-M lowers Call.Bound1(len)
 * directly from the .rop bound template (Python/bltinmodule.rop) via
 * plan.c:_PyMethodJit_TemplateForWord with zero C calls; this helper only
 * serves Mode-1 virtual-frame inlining (site->ic != NULL) and local
 * Build.Tuple/Build.List PEA candidates until inline_vframe.c and pea.c
 * handle bound .rop templates directly. */
static int
emit_intrinsic_len(const MJIntrinsicCtx *ctx)
{
    static_assert(offsetof(PyVarObject, ob_size) == 16 &&
                  offsetof(PyASCIIObject, length) == 16 &&
                  offsetof(PyDictObject, ma_used) == 16 &&
                  offsetof(PySetObject, used) == 24,
                  "inline len assumes size at +16 (list/tuple/str/dict) and +24 (set)");
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    int32_t miss_bid = ctx->succ[1];
    if (ok_pslot < 0 || ctx->fh == NULL || ctx->fh->kind != FB_CALL ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyRopBinding *b = ((const _PyFbCall *)ctx->fh)->bound.binding;
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (b == NULL || fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 1) {
        return 0;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self);

    int32_t set_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (set_bid < 0) {
        return -1;
    }
    int32_t fallback_bid = miss_bid;
    if (site->ic == NULL) {
        fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (fallback_bid < 0) {
            return -1;
        }
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef fb_args[2] = {
            _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)b),
            site_load_slot(site, &fbe, a0_slot),
        };
        int32_t fb_succs[2] = { ok_bid, miss_bid };
        int16_t fb_pslots[2] = { ok_pslot, -1 };
        _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), _PyJIT_OP_call_Bound1,
                              fb_args, 2, _PyJIT_NO_REF, 2,
                              site_needs_drain(site, _PyJIT_OP_call_Bound1),
                              fb_succs, fb_pslots, NULL);
    }

    /* Cold set/frozenset path: size at offset 24 */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, set_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef sx = site_load_slot(site, &sbe, a0_slot);
    _PyJitRef so = mj_emit_node(&sbe, _PyJitB_val_AsObject(sx), _PyJIT_REP_PTR);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &sbe, so, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_set = be_cmp_bool(
        &sbe, _PyJIT_OP_arith_Eq, stp,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PySet_Type));
    _PyJitRef is_fset = be_cmp_bool(
        &sbe, _PyJIT_OP_arith_Eq, stp,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFrozenSet_Type));
    _PyJitRef hit24 = mj_emit_node(&sbe, _PyJitB_arith_Or(is_set, is_fset), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&sbe, hit24, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef sn = _PyMethodJit_BeLoadFieldCached(
        &sbe, so, JIT_FIELD(Set_used), _PyJIT_REP_I64, -1);
    _PyJitRef sres = mj_emit_node(&sbe, _PyJitB_val_FromInlineInt(sn), _PyJIT_REP_WORD);
    mj_store_tpl(&sbe, JIT_TPL_SLOT(ok_pslot), sres);
    _PyMethodCfg_SetJump(sbe.m, jit_block_id(sbe.bid), jit_block_id(ok_bid));

    /* Hot path: exact list | str | dict | tuple -> size at offset 16 */
    _PyJitRef x = ctx->args[1];
    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(x), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(x), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef m_list = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type));
    _PyJitRef m_str = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyUnicode_Type));
    _PyJitRef m_dict = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyDict_Type));
    _PyJitRef m_tup = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
    _PyJitRef h0 = mj_emit_node(be, _PyJitB_arith_Or(m_list, m_str), _PyJIT_REP_BOOL);
    _PyJitRef h1 = mj_emit_node(be, _PyJitB_arith_Or(m_dict, m_tup), _PyJIT_REP_BOOL);
    _PyJitRef hit16 = mj_emit_node(be, _PyJitB_arith_Or(h0, h1), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, hit16, set_bid) < 0) {
        return -1;
    }
    _PyJitRef n = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(VarObject_size), _PyJIT_REP_I64, -1);
    _PyJitRef res = mj_emit_node(be, _PyJitB_val_FromInlineInt(n), _PyJIT_REP_WORD);
    mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 1;
}

static int32_t
emit_cvalue_fallback(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    if (site->ic != NULL) {
        return ctx->succ[1];
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    if (site->ic == NULL) {
        _PyMethodJit_BePublishIp(&fbe);
    }
    _PyJitRef fn_v = site_load_slot(site, &fbe, ctx->fn_slot);
    _PyJitRef md = mj_emit_node(&fbe, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
    _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
        &fbe, md, JIT_FIELD(MethodDescr_method), _PyJIT_REP_PTR, -1);
    _PyJitRef meth = _PyMethodJit_BeLoadFieldCached(
        &fbe, ml, JIT_FIELD(MethodDef_meth), _PyJIT_REP_PTR, -1);
    const _PyIRWord *wp = &site->words[site->word_idx];
    _PyJitRef fb_args[_PyJIT_MAX_ARGS + 1];
    fb_args[0] = meth;
    fb_args[1] = site_load_slot(site, &fbe, ctx->self_slot);
    for (int i = 0; i < ctx->arg_n; i++) {
        int aslot = _PyIR_CallOperand(wp, 1 + i);
        fb_args[2 + i] = site_load_slot(site, &fbe, aslot);
    }
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), ctx->call_op,
                          fb_args, (uint8_t)(2 + ctx->arg_n), _PyJIT_NO_REF, 2,
                          site_needs_drain(site, ctx->call_op),
                          ctx->succ, ctx->pslot, NULL);
    return fallback_bid;
}

static int
emit_intrinsic_list_pop0(const MJIntrinsicCtx *ctx)
{
    MJMethod *m = ctx->site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 0 ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int32_t fallback_bid = emit_method_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0 ||
        be_guard_bound_cfunc_self(be, ctx, fallback_bid) < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx sctx = {be, fallback_bid};
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef removed = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitListPop0(&sink, ctx->args[1], &removed) < 0) {
        return -1;
    }
    /* Ownership transfers directly from list->ob_item[new_n] to ok_pslot (0 RC). */
    mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), removed);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 1;
}

static int
resolve_call_arg_const_word(const MJInlineSite *site, const MJBlockEmit *be,
                            _PyJitRef ref, int slot, int64_t *out_word)
{
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (ref < sp.n && sp.ins[ref].op == _PyJIT_OP_core_Const &&
        sp.ins[ref].rep == _PyJIT_REP_WORD) {
        *out_word = sp.ins[ref].imm;
        return 1;
    }
    if (site->ic != NULL) {
        return _PyMethodInline_ConstWord(site->ic, slot, out_word);
    }
    MJMethod *m = site->m;
    if (m->exec != NULL && m->exec->const_image != NULL &&
        slot >= (int)m->exec->const_first &&
        slot < (int)(m->exec->const_first + m->exec->nconst)) {
        PyValueBorrow cv = m->exec->const_image[slot - m->exec->const_first];
        *out_word = (int64_t)_PyValue_Word(cv);
        return 1;
    }
    if (m->code == NULL || m->code->co_consts == NULL ||
        !PyTuple_CheckExact(m->code->co_consts)) {
        return 0;
    }
    uint32_t cur = site->word_idx;
    for (int steps = 0; steps < 4 && cur > 0 && !m->winfo[cur].is_leader; steps++) {
        uint32_t pw = cur - 1;
        while (pw > 0 && !m->winfo[pw].is_head) {
            pw--;
        }
        if (!m->winfo[pw].is_head) {
            break;
        }
        int arm = _PyIR_DeclaredArm(m->winfo[pw].handler);
        int dst = (int)IR_A(m->words[pw]);
        if (arm == ROP_HANDLER_Const_Pool && dst == slot) {
            Py_ssize_t cidx = (Py_ssize_t)IR_BC(m->words[pw]);
            if (cidx >= 0 && cidx < PyTuple_GET_SIZE(m->code->co_consts)) {
                *out_word = (int64_t)_PyValue_Word(
                    PyTuple_GET_VALUE(m->code->co_consts, cidx));
                return 1;
            }
            return 0;
        }
        if ((arm == ROP_HANDLER_Const_Pool || arm == ROP_HANDLER_Const_Small ||
             arm == ROP_HANDLER_LocalRead_Bound) && dst != slot) {
            cur = pw;
            continue;
        }
        break;
    }
    return 0;
}

static int
emit_intrinsic_dict_get(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || (ctx->arg_n != 1 && ctx->arg_n != 2) ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 20) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int key_slot = _PyIR_CallOperand(wp, ctx->arg_base);
    int def_slot = (ctx->arg_n == 2) ? _PyIR_CallOperand(wp, ctx->arg_base + 1) : -1;
    _PyJitRef key_ref = ctx->args[2];
    int64_t const_kword = 0;
    if (resolve_call_arg_const_word(site, be, key_ref, key_slot, &const_kword)) {
        key_ref = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, const_kword);
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(
        be, key_ref, &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }

    if (ctx->is_bound_cfunc) {
        int shared_kkind;
        switch (kkind) {
            case MJ_DKEY_CONST_STR: shared_kkind = _PyJIT_DICT_KEY_CONST_STR; break;
            case MJ_DKEY_CONST_INT: shared_kkind = _PyJIT_DICT_KEY_CONST_INT; break;
            case MJ_DKEY_CONST_PTR: shared_kkind = _PyJIT_DICT_KEY_CONST_PTR; break;
            case MJ_DKEY_DYNAMIC:
                shared_kkind = (be->ebb != NULL &&
                                (_PyMethodJit_EbbFlags(be->ebb, key_ref) & MJ_FACT_INT) != 0)
                    ? _PyJIT_DICT_KEY_DYN_INT : _PyJIT_DICT_KEY_DYN_STR;
                break;
            default:
                return 0;
        }
        int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
        if (fallback_bid < 0) {
            return -1;
        }
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)ctx->expected_meth),
                         fallback_bid) < 0 ||
            be_guard_bound_cfunc_self(be, ctx, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef def_val = (ctx->arg_n == 2)
            ? ctx->args[3]
            : _PyMethodJit_BeConst(be, _PyJIT_REP_WORD,
                                   (int64_t)_PyValue_Word(PyValue_None));
        MJIntrinsicSinkCtx sctx = {be, fallback_bid};
        _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
        _PyJitRef res = _PyJIT_NO_REF;
        if (_PyJitIntrinsic_EmitDictGetHit(&sink, shared_kkind, 1, ctx->args[1],
                                           key_ref, def_val, const_ko,
                                           const_hash, &res) < 0) {
            return -1;
        }
        mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
        return m->failed ? -1 : 1;
    }

    int32_t fallback_bid = emit_cvalue_fallback(ctx);
    int32_t empty_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (fallback_bid < 0 || empty_bid < 0) {
        return -1;
    }

    /* Empty block: return None (1-arg) or dup(default) (2-arg). */
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, empty_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef dval;
    if (def_slot >= 0) {
        dval = _PyMethodJit_BeDup(&ebe, site_load_slot(site, &ebe, def_slot));
    }
    else {
        dval = _PyMethodJit_BeConst(
            &ebe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None));
    }
    mj_store_tpl(&ebe, JIT_TPL_SLOT(ok_pslot), dval);
    _PyMethodCfg_SetJump(ebe.m, jit_block_id(ebe.bid), jit_block_id(ok_bid));

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dict_ref = ctx->args[1];
    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(dict_ref), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET_OWNED,
        .dict_slot = ctx->self_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = ok_bid,
        .hit_pslot = ok_pslot,
        .empty_bid = empty_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .allow_dict_subclass = 1,
        .next_slot = ctx->next_slot,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, dict_ref, key_ref,
                                        _PyJIT_NO_REF, kkind, const_ko,
                                        const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Unified str.startswith(prefix) / str.endswith(suffix) lowering via the
 * shared _PyJitIntrinsic_EmitStrAffix emitter (Python/jit/ir/intrinsic_emit.c).
 * Preserves compile-time constant 0..16-byte compact-ASCII immediate folding
 * (1-2 unaligned mem.Load* + immediate cmp, zero C calls) and branchless
 * 1-char dynamic compares.  Full .rop `bind method` migration awaits a .rop
 * constant-ASCII byte-fold primitive so django_template/docutils never regress
 * constant-prefix folding to an out-of-line C helper call. */
static int
emit_intrinsic_str_affix(const MJIntrinsicCtx *ctx, int is_suffix)
{
#ifdef _Py_COMPACT_ASCII_OBJECT
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 1 || !mj_has_compact_ascii_layout() ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int pat_slot = _PyIR_CallOperand(wp, ctx->arg_base);
    _PyJitRef pat_ref = ctx->args[2];
    int64_t const_pword = 0;
    if (resolve_call_arg_const_word(site, be, pat_ref, pat_slot, &const_pword)) {
        pat_ref = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, const_pword);
    }
    PyObject *pat_obj = NULL;
    Py_ssize_t pat_len = -1;
    uint8_t pat_ch0 = 0;
    Py_hash_t pat_hash = -1;
    int const_ascii = _PyMethodSpecial_ExtractConstCompactAscii(
        be, pat_ref, &pat_obj, &pat_len, &pat_ch0, &pat_hash);
    if (const_ascii && pat_len > 16) {
        return 0;
    }

    int32_t fallback_bid = emit_method_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0 ||
        be_guard_bound_cfunc_self(be, ctx, fallback_bid) < 0) {
        return -1;
    }

    const uint8_t *pdata = const_ascii
        ? (const uint8_t *)((const PyASCIIObject *)pat_obj + 1) : NULL;
    MJIntrinsicSinkCtx short_ctx = { .be = be, .fallback_bid = -1 };
    _PyJitEmitSink short_sink;
    const _PyJitEmitSink *short_sink_ptr = NULL;
    if (const_ascii && pat_len >= 2) {
        int32_t false_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (false_bid < 0) {
            return -1;
        }
        MJBlockEmit fls;
        _PyMethodJit_BeInit(&fls, m, false_bid, site->py_word, be->frame_phase, NULL);
        mj_store_tpl(&fls, JIT_TPL_SLOT(ok_pslot),
            _PyMethodJit_BeConst(&fls, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_False)));
        _PyMethodCfg_SetJump(fls.m, jit_block_id(fls.bid), jit_block_id(ok_bid));
        short_ctx.fallback_bid = false_bid;
        short_sink = mj_make_intrinsic_sink(&short_ctx);
        short_sink_ptr = &short_sink;
    }

    MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = fallback_bid };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef res = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitStrAffix(&sink, short_sink_ptr, is_suffix,
                                     ctx->args[1], pat_ref,
                                     pdata, pat_len, &res) < 0) {
        return -1;
    }
    mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 1;
#else
    (void)ctx;
    (void)is_suffix;
    return 0;
#endif
}

static int
emit_intrinsic_str_startswith(const MJIntrinsicCtx *ctx)
{
    return emit_intrinsic_str_affix(ctx, 0);
}

static int
emit_intrinsic_str_endswith(const MJIntrinsicCtx *ctx)
{
    return emit_intrinsic_str_affix(ctx, 1);
}


static int32_t
emit_builtin_cvalue_fallback(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    if (site->ic != NULL) {
        return ctx->succ[1];
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    _PyMethodJit_BePublishIp(&fbe);
    _PyJitRef fn_v = site_load_slot(site, &fbe, ctx->fn_slot);
    _PyJitRef cf = mj_emit_node(&fbe, _PyJitB_val_AsObject(fn_v), _PyJIT_REP_PTR);
    _PyJitRef meth, self_v;
    _PyMethodJit_BeLoadCFunctionTarget(&fbe, cf, &meth, &self_v);
    const _PyIRWord *wp = &site->words[site->word_idx];
    _PyJitRef fb_args[_PyJIT_MAX_ARGS + 1];
    fb_args[0] = meth;
    fb_args[1] = self_v;
    for (int i = 0; i < ctx->arg_n; i++) {
        int aslot = _PyIR_CallOperand(wp, ctx->arg_base + i);
        fb_args[2 + i] = site_load_slot(site, &fbe, aslot);
    }
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), ctx->call_op,
                          fb_args, (uint8_t)(2 + ctx->arg_n), _PyJIT_NO_REF, 2,
                          site_needs_drain(site, ctx->call_op),
                          ctx->succ, ctx->pslot, NULL);
    return fallback_bid;
}

static int
emit_intrinsic_issubclass(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (!mj_can_inline_typecache_l1() || ok_pslot < 0 || ctx->arg_n != 2 ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    int32_t true_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t sub_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t false_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (true_bid < 0 || sub_bid < 0 || false_bid < 0) {
        return -1;
    }

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cls_v = ctx->args[2];
    _PyJitRef cot_v = ctx->args[3];
    _PyJitRef cls_is_obj = mj_emit_node(be, _PyJitB_val_IsObject(cls_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, cls_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cot_is_obj = mj_emit_node(be, _PyJitB_val_IsObject(cot_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, cot_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cls_o = mj_emit_node(be, _PyJitB_val_AsObject(cls_v), _PyJIT_REP_PTR);
    _PyJitRef cot_o = mj_emit_node(be, _PyJitB_val_AsObject(cot_v), _PyJIT_REP_PTR);
    _PyJitRef cot_tp = _PyMethodJit_BeLoadFieldCached(
        be, cot_o, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cot_tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyType_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef same = be_cmp_bool(be, _PyJIT_OP_arith_Eq, cls_o, cot_o);
    _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), same,
                           jit_block_id(true_bid), jit_block_id(sub_bid));

    /* TRUE epilogue */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
    mj_store_tpl(&tbe, JIT_TPL_SLOT(ok_pslot),
        _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_True)));
    _PyMethodCfg_SetJump(tbe.m, jit_block_id(tbe.bid), jit_block_id(ok_bid));

    /* Subtype check via tp_primary_supers (matching _PyType_IsSubtypeFast) */
    const _PyIRWord *wp = &site->words[site->word_idx];
    int cls_slot = _PyIR_CallOperand(wp, 0);
    int cot_slot = _PyIR_CallOperand(wp, 1);
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, sub_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef s_cls = mj_emit_node(&sbe, _PyJitB_val_AsObject(site_load_slot(site, &sbe, cls_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef s_cot = mj_emit_node(&sbe, _PyJitB_val_AsObject(site_load_slot(site, &sbe, cot_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef s_clstp = _PyMethodJit_BeLoadFieldCached(
        &sbe, s_cls, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_Eq, s_clstp,
                     _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyType_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef d = _PyMethodJit_BeLoadFieldCached(
        &sbe, s_cot, JIT_FIELD(Type_primary_depth), _PyJIT_REP_I64, -1);
    _PyJitRef dm1 = mj_emit_node(
                        &sbe,
                        _PyJitB_arith_Sub(d, _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 1)),
                        _PyJIT_REP_I64);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, dm1,
                     _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64,
                                          _Py_PRIMARY_SUPERS_DEPTH),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        &sbe, s_cls, dm1, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup = _PyMethodJit_BeLoadAtOff(&sbe, saddr, 0, _PyJIT_REP_PTR);
    _PyJitRef hit = be_cmp_bool(&sbe, _PyJIT_OP_arith_Eq, sup, s_cot);
    _PyMethodCfg_SetBranch(sbe.m, jit_block_id(sbe.bid), hit,
                           jit_block_id(true_bid), jit_block_id(false_bid));

    /* FALSE epilogue: confirm tp_mro_in_primary != 0 (no MI fallback needed) */
    MJBlockEmit flbe;
    _PyMethodJit_BeInit(&flbe, m, false_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef f_cls = mj_emit_node(
                          &flbe,
                          _PyJitB_val_AsObject(site_load_slot(site, &flbe, cls_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef in_prim = _PyMethodJit_BeLoadFieldCached(
        &flbe, f_cls, JIT_FIELD(Type_mro_in_primary), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&flbe, _PyJIT_OP_arith_Ne, in_prim,
                     _PyMethodJit_BeConst(&flbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    mj_store_tpl(&flbe, JIT_TPL_SLOT(ok_pslot),
        _PyMethodJit_BeConst(&flbe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_False)));
    _PyMethodCfg_SetJump(flbe.m, jit_block_id(flbe.bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 1;
}

static int
resolve_call_arg_cacheable_name(const MJInlineSite *site, const MJBlockEmit *be,
                                _PyJitRef name_ref, int name_slot,
                                int64_t *out_word, PyObject **out_name)
{
    int64_t name_word = 0;
    if (!resolve_call_arg_const_word(site, be, name_ref, name_slot, &name_word)) {
        return 0;
    }
    PyValueBorrow nv = { (uintptr_t)name_word };
    if (!PyValue_IsObject(nv)) {
        return 0;
    }
    PyObject *name = PyValue_AsKnownObjectBorrow(nv);
    if (!PyUnicode_CheckExact(name) || !_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return 0;
    }
    *out_word = name_word;
    *out_name = name;
    return 1;
}

static int
be_guard_dyn_exact_str_name(MJBlockEmit *be, _PyJitRef name_ref,
                            int32_t fallback_bid, _PyJitRef *out_name_ptr)
{
    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(name_ref), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef name_obj = mj_emit_node(be, _PyJitB_val_AsObject(name_ref), _PyJIT_REP_PTR);
    _PyJitRef ntp = _PyMethodJit_BeLoadFieldCached(
        be, name_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ntp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef nhash = _PyMethodJit_BeLoadFieldCached(
        be, name_obj, JIT_FIELD(Unicode_hash), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, nhash,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    *out_name_ptr = name_obj;
    return 0;
}

static int
emit_intrinsic_getattr(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (!mj_can_inline_typecache_l1() || ok_pslot < 0 ||
        ctx->arg_n < 2 || ctx->arg_n > 3 ||
        *ctx->next_slot + 10u > MJ_EBB_MAX_TPL ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int obj_slot = _PyIR_CallOperand(wp, 0);
    int name_slot = _PyIR_CallOperand(wp, 1);
    int def_slot = (ctx->arg_n == 3) ? _PyIR_CallOperand(wp, 2) : -1;
    _PyJitRef name_ref = ctx->args[3];
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    int name_is_const = (name_ref < sp.n &&
                         sp.ins[name_ref].op == _PyJIT_OP_core_Const);
    int64_t name_word = 0;
    PyObject *name = NULL;
    int has_const_name = resolve_call_arg_cacheable_name(
        site, be, name_ref, name_slot, &name_word, &name);

    const MJTryHandlerInfo *try_th = (def_slot < 0 && site->ic == NULL)
        ? _PyMethodJit_FindTryHandler(m, site->py_word, PyExc_AttributeError)
        : NULL;

    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    int32_t absent_bid = fallback_bid;
    if (def_slot >= 0) {
        absent_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
        if (absent_bid < 0) {
            return -1;
        }
        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, m, absent_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef dval = _PyMethodJit_BeDup(&dbe, site_load_slot(site, &dbe, def_slot));
        mj_store_tpl(&dbe, JIT_TPL_SLOT(ok_pslot), dval);
        _PyMethodCfg_SetJump(dbe.m, jit_block_id(dbe.bid), jit_block_id(ok_bid));
    }
    else if (try_th != NULL) {
        absent_bid = _PyMethodJit_EmitTryElideBlock(
            m, site->py_word, be->frame_phase, try_th, fallback_bid);
        if (absent_bid < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dyn_name_ptr = _PyJIT_NO_REF;
    if (has_const_name) {
        if (!name_is_const &&
            be_guard_cmp(be, _PyJIT_OP_arith_Eq, name_ref,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, name_word),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    else if (be_guard_dyn_exact_str_name(be, name_ref, fallback_bid,
                                         &dyn_name_ptr) < 0) {
        return -1;
    }
    _PyJitRef obj_v = ctx->args[2];
    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(obj_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(obj_v), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    int32_t non_generic_bid = fallback_bid;
    if (has_const_name && _PyMethodSpecial_MetatypeNameHasNoDataDescr(&PyType_Type, name)) {
        non_generic_bid = _PyMethodSpecial_EmitTypeGetattrL1Block(
            site, be->frame_phase, ctx->next_slot, obj_slot, name, 0, ok_bid, ok_pslot,
            fallback_bid, 0);
        if (non_generic_bid < 0) {
            return -1;
        }
    }
    MJL1ProbeSpec pspec = {
        .obj_slot = obj_slot,
        .tp_reload_kind = 0,
        .name_slot = has_const_name ? -1 : name_slot,
        .dyn_name_ptr = dyn_name_ptr,
        .slot_guard_off = (int64_t)offsetof(PyTypeObject, tp_value.getattro),
        .slot_guard_fn = (uintptr_t)_PyObject_GenericGetAttrValue,
        .non_generic_bid = non_generic_bid,
        .fallback_bid = fallback_bid,
        .want_meta = 1,
        .want_val_ptr = 1,
    };
    MJL1ProbeResult probe;
    if (_PyMethodSpecial_EmitTypeCacheL1Probe(m, site->py_word, be->frame_phase, site,
                                   ctx->next_slot, be, tp, name, &pspec, &probe) < 0) {
        return -1;
    }
    if (_PyMethodSpecial_EmitGetattrL1HitBlocks(site, be->frame_phase, ctx->next_slot, &probe,
                                   obj_slot, name, ok_bid, ok_pslot,
                                   absent_bid, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Return 1 iff immutable PyType_Type has no attribute `name`, so type_getattro
 * on an exact PyType_Type instance cannot find a metaclass attribute on MRO
 * absence and cannot invoke a metaclass descriptor. */
static int
pytype_has_no_attr(PyObject *name)
{
    PyObject *meta_attr = _PyType_LookupRef(&PyType_Type, name);
    if (meta_attr != NULL) {
        Py_DECREF(meta_attr);
        return 0;
    }
    if (PyErr_Occurred()) {
        PyErr_Clear();
        return 0;
    }
    return 1;
}

/* L1 type-cache fast path for hasattr(cls, const_name) when cls is an exact
 * PyType_Type object and PyType_Type defines no attribute `name`. Resolves
 * cached-absent MRO lookups directly to False, plain/function/method_descr/
 * built-in self-returning descriptors directly to True, and falls back to C
 * for custom descriptors that may raise AttributeError. */
static int32_t
emit_type_hasattr_l1_block(const MJInlineSite *site, MJFramePhase phase,
                           uint16_t *next_slot, int obj_slot, PyObject *name,
                           int32_t true_bid, int32_t false_bid,
                           int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int32_t type_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t present_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t wrap_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (type_bid < 0 || present_bid < 0 || wrap_bid < 0) {
        return -1;
    }

    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, type_bid, site->py_word, phase, NULL);
    _PyJitRef tv = site_load_slot(site, &tbe, obj_slot);
    _PyJitRef to = mj_emit_node(&tbe, _PyJitB_val_AsObject(tv), _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &tbe, to, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyType_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    MJL1ProbeSpec tspec = {
        .obj_slot = obj_slot,
        .tp_reload_kind = 1,
        .fallback_bid = fallback_bid,
        .want_meta = 1,
        .want_val = 1,
    };
    MJL1ProbeResult tprobe;
    if (_PyMethodSpecial_EmitTypeCacheL1Probe(
            m, site->py_word, phase, site, next_slot, &tbe, to, name,
            &tspec, &tprobe) < 0) {
        return -1;
    }

    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, tprobe.hit_bid, site->py_word, phase, NULL);
    _PyJitRef val = mj_load_tpl(&hbe, tprobe.val_slot, _PyJIT_REP_WORD);
    _PyJitRef present = be_cmp_bool(
        &hbe, _PyJIT_OP_arith_Ne, val,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0));
    _PyMethodCfg_SetBranch(hbe.m, jit_block_id(hbe.bid), present,
                           jit_block_id(present_bid), jit_block_id(false_bid));

    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, present_bid, site->py_word, phase, NULL);
    _PyJitRef meta = mj_load_tpl(&pbe, tprobe.meta_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_LtU, meta,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_CLASS_DIRECT_END),
                     wrap_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(pbe.m, jit_block_id(pbe.bid), jit_block_id(true_bid));

    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, wrap_bid, site->py_word, phase, NULL);
    _PyJitRef wval = mj_load_tpl(&wbe, tprobe.val_slot, _PyJIT_REP_WORD);
    _PyJitRef w_is_obj = mj_emit_node(&wbe, _PyJitB_val_IsObject(wval), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&wbe, w_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef wo = mj_emit_node(&wbe, _PyJitB_val_AsObject(wval), _PyJIT_REP_PTR);
    _PyJitRef wtp = _PyMethodJit_BeLoadFieldCached(
        &wbe, wo, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_wrap = be_cmp_bool(
        &wbe, _PyJIT_OP_arith_Eq, wtp,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyWrapperDescr_Type));
    _PyJitRef is_mem = be_cmp_bool(
        &wbe, _PyJIT_OP_arith_Eq, wtp,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyMemberDescr_Type));
    _PyJitRef is_gs = be_cmp_bool(
        &wbe, _PyJIT_OP_arith_Eq, wtp,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyGetSetDescr_Type));
    _PyJitRef is_wm = mj_emit_node(&wbe, _PyJitB_arith_Or(is_wrap, is_mem), _PyJIT_REP_BOOL);
    _PyJitRef is_self_descr = mj_emit_node(&wbe, _PyJitB_arith_Or(is_wm, is_gs), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&wbe, is_self_descr, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(wbe.m, jit_block_id(wbe.bid), jit_block_id(true_bid));
    return type_bid;
}

/* Inline hasattr(obj, name) (constant or dynamic exact str) via the L1 type
 * cache for generic getattro types and exact PyType_Type class objects. Handles
 * DESCR_NONE (inline slot, no-dict, not-in-keys, both present and cached-absent)
 * and DESCR_FUNC (always True without allocating a bound method); descriptors
 * that may raise fall back to C. */
static int
emit_intrinsic_hasattr(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (!mj_can_inline_typecache_l1() || ok_pslot < 0 || ctx->arg_n != 2 ||
        *ctx->next_slot + 8u > MJ_EBB_MAX_TPL ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int obj_slot = _PyIR_CallOperand(wp, 0);
    int name_slot = _PyIR_CallOperand(wp, 1);
    _PyJitRef name_ref = ctx->args[3];
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    int name_is_const = (name_ref < sp.n &&
                         sp.ins[name_ref].op == _PyJIT_OP_core_Const);
    int64_t name_word = 0;
    PyObject *name = NULL;
    int has_const_name = resolve_call_arg_cacheable_name(
        site, be, name_ref, name_slot, &name_word, &name);

    uint8_t sec_cold = has_const_name ? 1 : _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid));
    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    int32_t true_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t false_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t check_cval_bid = _PyMethodCfg_AddBlock(m, -1, sec_cold).v;
    int32_t other_kind_bid = _PyMethodCfg_AddBlock(m, -1, sec_cold).v;
    int32_t not_in_keys_bid = _PyMethodCfg_AddBlock(m, -1, sec_cold).v;
    if (fallback_bid < 0 || true_bid < 0 || false_bid < 0 ||
        check_cval_bid < 0 || other_kind_bid < 0 || not_in_keys_bid < 0) {
        return -1;
    }

    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
    mj_store_tpl(&tbe, JIT_TPL_SLOT(ok_pslot),
        _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_True)));
    _PyMethodCfg_SetJump(tbe.m, jit_block_id(tbe.bid), jit_block_id(ok_bid));

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, false_bid, site->py_word, be->frame_phase, NULL);
    mj_store_tpl(&fbe, JIT_TPL_SLOT(ok_pslot),
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_False)));
    _PyMethodCfg_SetJump(fbe.m, jit_block_id(fbe.bid), jit_block_id(ok_bid));

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dyn_name_ptr = _PyJIT_NO_REF;
    if (has_const_name) {
        if (!name_is_const &&
            be_guard_cmp(be, _PyJIT_OP_arith_Eq, name_ref,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, name_word),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    else if (be_guard_dyn_exact_str_name(be, name_ref, fallback_bid,
                                         &dyn_name_ptr) < 0) {
        return -1;
    }
    _PyJitRef obj_v = ctx->args[2];
    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(obj_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(obj_v), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    int32_t non_generic_bid = fallback_bid;
    if (has_const_name && pytype_has_no_attr(name)) {
        non_generic_bid = emit_type_hasattr_l1_block(
            site, be->frame_phase, ctx->next_slot, obj_slot, name,
            true_bid, false_bid, fallback_bid);
        if (non_generic_bid < 0) {
            return -1;
        }
    }
    MJL1ProbeSpec pspec = {
        .obj_slot = obj_slot,
        .tp_reload_kind = 0,
        .name_slot = has_const_name ? -1 : name_slot,
        .dyn_name_ptr = dyn_name_ptr,
        .slot_guard_off = (int64_t)offsetof(PyTypeObject, tp_value.getattro),
        .slot_guard_fn = (uintptr_t)_PyObject_GenericGetAttrValue,
        .non_generic_bid = non_generic_bid,
        .fallback_bid = fallback_bid,
        .want_meta = 1,
        .want_val_ptr = 1,
    };
    MJL1ProbeResult probe;
    if (_PyMethodSpecial_EmitTypeCacheL1Probe(m, site->py_word, be->frame_phase, site,
                                   ctx->next_slot, be, tp, name, &pspec, &probe) < 0) {
        return -1;
    }

    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, probe.hit_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef meta = mj_load_tpl(&hbe, probe.meta_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, meta,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_INLINE_NONE_16_END),
                     other_kind_bid) < 0) {
        return -1;
    }
    _PyJitRef h_obj = mj_emit_node(&hbe, _PyJitB_val_AsObject(site_load_slot(site, &hbe, obj_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef values = be_emit_obj_inline_values_ptr(&hbe, h_obj, 1);
    _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
        &hbe, values, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadFieldCached(
        &hbe, values, JIT_FIELD(InlineValues_capacity), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, meta, cap, check_cval_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        &hbe, values, meta, 3, (int64_t)offsetof(PyDictValues, values));
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(&hbe, saddr, 0, _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0),
                     check_cval_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(hbe.m, jit_block_id(hbe.bid), jit_block_id(true_bid));

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, check_cval_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef c_vptr = mj_load_tpl(&cbe, probe.val_ptr_slot, _PyJIT_REP_PTR);
    _PyJitRef cval = _PyMethodJit_BeLoadAtOff(&cbe, c_vptr, 0, _PyJIT_REP_WORD);
    _PyJitRef present = be_cmp_bool(
        &cbe, _PyJIT_OP_arith_Ne, cval,
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
    _PyMethodCfg_SetBranch(cbe.m, jit_block_id(cbe.bid), present,
                           jit_block_id(true_bid), jit_block_id(false_bid));

    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, not_in_keys_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef n_obj = mj_emit_node(&nbe, _PyJitB_val_AsObject(site_load_slot(site, &nbe, obj_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef n_vals = be_emit_obj_inline_values_ptr(&nbe, n_obj, 0);
    _PyJitRef n_valid = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_vals, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, n_valid,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(nbe.m, jit_block_id(nbe.bid), jit_block_id(check_cval_bid));

    MJBlockEmit okbe;
    _PyMethodJit_BeInit(&okbe, m, other_kind_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef ok_meta = mj_load_tpl(&okbe, probe.meta_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Ne, ok_meta,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_NO_DICT_NONE),
                     check_cval_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Ne, ok_meta,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_NOT_IN_KEYS_NONE),
                     not_in_keys_bid) < 0) {
        return -1;
    }
    _PyJitRef ok_fn_off = be_arith_i64(
        &okbe, _PyJIT_OP_arith_Sub, ok_meta,
        _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                             (int64_t)_Py_TYPECACHE_META_FUNC_RANGE_BASE));
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_LtU, ok_fn_off,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_FUNC_RANGE_LEN),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(okbe.m, jit_block_id(okbe.bid), jit_block_id(true_bid));
    return m->failed ? -1 : 1;
}

static int32_t
emit_class_values_fallback(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    if (site->ic != NULL) {
        return ctx->succ[1];
    }
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    _PyMethodJit_BePublishIp(&fbe);
    const _PyIRWord *wp = &site->words[site->word_idx];
    _PyJitRef fb_args[4] = {
        _PyMethodJit_BeThread(&fbe),
        _PyMethodJit_BeFrame(&fbe),
        site_load_slot(site, &fbe, ctx->fn_slot),
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)wp),
    };
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), _PyJIT_OP_call_ClassValues,
                          fb_args, 4, _PyJIT_NO_REF, 2,
                          site_needs_drain(site, _PyJIT_OP_call_ClassValues),
                          ctx->succ, ctx->pslot, NULL);
    return fallback_bid;
}

/* Inline float/int51 -> int51 conversion for int(x).  Hot path handles inline
 * float via round_op (machine op lowered to cvttsd2si+int51 check); cold path
 * handles inline int51 unchanged; everything else jumps to fail_bid. */
static int
emit_inline_float_or_int_to_int51(const MJInlineSite *site, MJBlockEmit *be,
                                  _PyJitRef x, int a0_slot, uint16_t round_op,
                                  int32_t ok_bid, int16_t ok_pslot,
                                  int32_t fail_bid)
{
    MJMethod *m = site->m;
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));

    /* Fast path when x is already known to be an inline int51. */
    int known_int = (be->ebb != NULL &&
                     (_PyMethodJit_EbbFlags(be->ebb, x) & MJ_FACT_INT) != 0);
    if (!known_int && x < sp.n && sp.ins[x].op == _PyJIT_OP_core_Const) {
        PyValueBorrow cv = {(uint64_t)sp.ins[x].imm};
        if (PyValue_IsInlineInt(cv)) {
            known_int = 1;
        }
    }
    if (known_int) {
        mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), x);
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
        return m->failed ? -1 : 1;
    }

    int known_float = (be->ebb != NULL &&
                       (_PyMethodJit_EbbFlags(be->ebb, x) & MJ_FACT_FLOAT) != 0);
    int32_t not_float_bid = fail_bid;
    if (!known_float) {
        int32_t int_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (int_bid < 0) {
            return -1;
        }
        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, int_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef ix = site_load_slot(site, &ibe, a0_slot);
        _PyJitRef is_int = mj_emit_node(&ibe, _PyJitB_val_BothInlineInt(ix, ix), _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&ibe, is_int, fail_bid) < 0) {
            return -1;
        }
        mj_store_tpl(&ibe, JIT_TPL_SLOT(ok_pslot), ix);
        _PyMethodCfg_SetJump(ibe.m, jit_block_id(ibe.bid), jit_block_id(ok_bid));
        not_float_bid = int_bid;
    }

    _PyJitRef is_float = mj_emit_node(be, _PyJitB_val_BothInlineFloat(x, x), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_float, not_float_bid) < 0) {
        return -1;
    }
    _PyJitRef d = mj_emit_node(be, _PyJitB_val_AsDouble(x), _PyJIT_REP_F64);
    _PyJitRef scaled = _PyMethodJit_BeTryFoldOp(
        be, round_op, _PyJIT_REP_SCALED, 0, 0, &d, 1);
    if (scaled == _PyJIT_NO_REF) {
        int g = _PyMethodCfg_AddGuard(m, jit_block_id(be->bid),
                                      jit_block_id(fail_bid));
        if (g < 0) {
            return -1;
        }
        _PyJitIns rins = {
            .op = round_op,
            .rep = _PyJIT_REP_SCALED,
            .nargs = 1,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = (uint16_t)g,
            .imm = 0,
        };
        scaled = _PyMethodJit_BeEmit(be, &rins, &d);
        _PyMethodJit_BeRecordOpResult(be, round_op, _PyJIT_REP_SCALED,
                                      0, 0, &d, 1, scaled);
    }
    _PyJitRef res = mj_emit_node(be, _PyJitB_val_FromIntScaled(scaled), _PyJIT_REP_WORD);
    mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 1;
}

static int
emit_intrinsic_int_call(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 10) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    int total = (int)IR_C(wp[0]);
    if (total != has_self + 1) {
        return 0;
    }
    int32_t fallback_bid = emit_class_values_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    if (has_self) {
        _PyJitRef self_v = site_load_slot(site, be, _PyIR_CallOperand(wp, 0));
        _PyJitRef sp = mj_emit_node(be, _PyJitB_val_Present(self_v), _PyJIT_REP_BOOL);
        _PyJitRef sa = mj_emit_node(
                           be,
                           _PyJitB_arith_SameBool(sp, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0)),
                           _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(be, sa, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef fn = ctx->args[2];
    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(fn), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_obj = mj_emit_node(be, _PyJitB_val_AsObject(fn), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, fn_obj,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyLong_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self);
    _PyJitRef x = site_load_slot(site, be, a0_slot);
    return emit_inline_float_or_int_to_int51(
        site, be, x, a0_slot, _PyJIT_OP_arith_TruncDoubleToInt51,
        ok_bid, ok_pslot, fallback_bid);
}

static MJIntrinsicEmitFn
mj_builtin_emitter(_PyJitIntrinsicId id)
{
    switch (id) {
        case _PyJIT_INTRIN_LEN:            return emit_intrinsic_len;
        case _PyJIT_INTRIN_ISINSTANCE:     return emit_intrinsic_isinstance;
        case _PyJIT_INTRIN_INT_CALL:       return emit_intrinsic_int_call;
        case _PyJIT_INTRIN_LIST_APPEND:    return emit_intrinsic_list_append;
        case _PyJIT_INTRIN_DEQUE_APPEND:   return emit_intrinsic_deque_append;
        case _PyJIT_INTRIN_LIST_POP0:      return emit_intrinsic_list_pop0;
        case _PyJIT_INTRIN_DICT_GET:       return emit_intrinsic_dict_get;
        case _PyJIT_INTRIN_STR_STARTSWITH: return emit_intrinsic_str_startswith;
        case _PyJIT_INTRIN_STR_ENDSWITH:   return emit_intrinsic_str_endswith;
        case _PyJIT_INTRIN_ISSUBCLASS:     return emit_intrinsic_issubclass;
        case _PyJIT_INTRIN_GETATTR:        return emit_intrinsic_getattr;
        case _PyJIT_INTRIN_HASATTR:        return emit_intrinsic_hasattr;
        default:                           return NULL;
    }
}

static int
mj_match_intrinsic(PyInterpreterState *interp, uint8_t kind, int arg_n,
                   int allow_builtin_fast, const _PyJitIR *ir,
                   _PyJitRef match_ref, const _PyFbCall *cfb,
                   _PyJitIntrinsicMatch *out, int *out_is_bound_cfunc)
{
    if (out_is_bound_cfunc != NULL) {
        *out_is_bound_cfunc = 0;
    }
    if (kind == _PyJIT_INTRIN_DESCR_FAST) {
        if (_PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_METHOD,
                                  _PyJIT_INTRIN_DESCR_FAST, arg_n,
                                  ir, match_ref, cfb, out)) {
            return 1;
        }
        if (arg_n == 1) {
            return _PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_METHOD,
                                         _PyJIT_INTRIN_DESCR_EXT, 1,
                                         ir, match_ref, cfb, out);
        }
        return 0;
    }
    if (kind == _PyJIT_INTRIN_BUILTIN_FAST) {
        if (allow_builtin_fast &&
            _PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_METHOD,
                                  _PyJIT_INTRIN_BUILTIN_FAST, arg_n,
                                  ir, match_ref, cfb, out)) {
            return 1;
        }
        if (arg_n <= 2 &&
            _PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_METHOD,
                                  _PyJIT_INTRIN_BOUND_CFUNC, arg_n,
                                  ir, match_ref, cfb, out)) {
            if (out_is_bound_cfunc != NULL) {
                *out_is_bound_cfunc = 1;
            }
            return 1;
        }
        return 0;
    }
    return _PyJitIntrinsic_Match(interp, _PyJIT_INTRIN_METHOD,
                                 kind, arg_n, ir, match_ref, cfb, out);
}

int
_PyMethodSpecial_TryDispatchBuiltinIntrinsic(const MJInlineSite *site, uint16_t *next_slot,
                               MJBlockEmit *be, uint16_t call_op,
                               const _PyJitRef *args, int nargs, int ncases,
                               const _PyFbHeader *fh, const int32_t *succ,
                               const int16_t *pslot)
{
    uint8_t kind;
    int match_arg_n = 0;
    int cval_arg_n = -1;
    _PyJitRef match_ref = args[0];
    if (call_op == _PyJIT_OP_call_Bound1 && ncases == 2 && nargs == 2) {
        kind = _PyJIT_INTRIN_BOUND1;
        match_arg_n = 1;
    }
    else if (call_op == _PyJIT_OP_call_Bound2 && ncases == 2 && nargs == 3) {
        kind = _PyJIT_INTRIN_BOUND2;
        match_arg_n = 2;
    }
    else if (call_op == _PyJIT_OP_call_BoundMethod2 && ncases == 2 && nargs == 3) {
        kind = _PyJIT_INTRIN_BOUND_METHOD2;
        match_arg_n = 1;
    }
    else if (call_op == _PyJIT_OP_call_ClassValues && ncases == 2 && nargs == 4 &&
             _PyIR_DeclaredArm(site->handler) == ROP_HANDLER_Call_BuiltinClass) {
        kind = _PyJIT_INTRIN_TYPE_CALL;
        match_arg_n = 1;
        match_ref = args[2];
    }
    else if (ncases == 2 &&
             call_op >= _PyJIT_OP_call_CValue0 &&
             call_op <= _PyJIT_OP_call_CValue3 &&
             nargs == (int)(call_op - _PyJIT_OP_call_CValue0) + 2) {
        int arm = _PyIR_DeclaredArm(site->handler);
        if (arm == ROP_HANDLER_Call_DescriptorFast ||
            arm == ROP_HANDLER_Call_DescriptorFastKeywords) {
            kind = _PyJIT_INTRIN_DESCR_FAST;
        }
        else if (arm == ROP_HANDLER_Call_BuiltinFast ||
                 arm == ROP_HANDLER_Call_BuiltinFastKeywords) {
            kind = _PyJIT_INTRIN_BUILTIN_FAST;
        }
        else {
            return 0;
        }
        cval_arg_n = nargs - 2;
        match_arg_n = cval_arg_n;
    }
    else {
        return 0;
    }

    const _PyFbCall *cfb = (fh != NULL && fh->kind == FB_CALL)
        ? (const _PyFbCall *)fh : NULL;
    MJIntrinsicCtx ctx = {
        .site = site,
        .next_slot = next_slot,
        .be = be,
        .call_op = call_op,
        .args = args,
        .fh = fh,
        .succ = succ,
        .pslot = pslot,
        .expected_meth = NULL,
        .arg_n = cval_arg_n,
        .self_slot = -1,
        .arg_base = 0,
        .fn_slot = -1,
        .is_bound_cfunc = 0,
    };

    if (kind == _PyJIT_INTRIN_DESCR_FAST || kind == _PyJIT_INTRIN_BUILTIN_FAST ||
        kind == _PyJIT_INTRIN_TYPE_CALL) {
        const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
        if (fmt->operands != _PyIR_OPERANDS_CALL) {
            return 0;
        }
        const _PyIRWord *wp = &site->words[site->word_idx];
        if (kind == _PyJIT_INTRIN_DESCR_FAST) {
            if (cval_arg_n > 2 || (int)IR_C(wp[0]) != cval_arg_n + 1) {
                return 0;
            }
            ctx.self_slot = _PyIR_CallOperand(wp, 0);
            ctx.arg_base = 1;
        }
        else if (kind == _PyJIT_INTRIN_BUILTIN_FAST) {
            int base = (int)IR_C(wp[0]) - cval_arg_n;
            if (base != 0 && !(base == 1 && _PyIR_CallHasSelf(wp[0]))) {
                return 0;
            }
            ctx.arg_base = base;
        }
        else {
            int has_self = _PyIR_CallHasSelf(wp[0]);
            if ((int)IR_C(wp[0]) != has_self + 1) {
                return 0;
            }
        }
        if (cfb == NULL && fmt->roles[3] == _PyIR_ROLE_FB &&
            IR_D(wp[0]) != IR_FB_SHARED) {
            const _PyFbHeader *dfh = _PyIR_FbEntry(site->words, (uint32_t)IR_D(wp[0]));
            if (dfh != NULL && dfh->kind == FB_CALL) {
                cfb = (const _PyFbCall *)dfh;
            }
        }
        ctx.fn_slot = (int)IR_B(wp[0]);
    }

    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyJitIntrinsicMatch match;
    if (!mj_match_intrinsic(interp, kind, match_arg_n, ctx.arg_base == 0,
                            _PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)), match_ref, cfb,
                            &match, &ctx.is_bound_cfunc)) {
        return 0;
    }
    MJIntrinsicEmitFn emit_fn = mj_builtin_emitter(match.desc->id);
    if (emit_fn == NULL) {
        return 0;
    }
    ctx.expected_meth = match.meth;
    ctx.deque_append = match.deque_append;
    return emit_fn(&ctx);
}



/* Return 0 if callee word w cannot be expanded as a non-materializing builtin
 * intrinsic, 1 for read-only builtins (len/isinstance/dict.get/str.startswith/
 * str.endswith), or 2 for receiver-mutating builtins (list.append/list.pop). */
int
_PyMethodSpecial_CanInlineBuiltinWord(const MJMethod *m,
                                      const _PyCodeExec *exec,
                                      uint32_t w, int handler)
{
    (void)m;
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->operands != _PyIR_OPERANDS_CALL ||
        fmt->roles[3] != _PyIR_ROLE_FB) {
        return 0;
    }
    const _PyIRWord *wp = &exec->words[w];
    if (IR_IS_KW_WORD(wp[0]) || IR_IS_EX_WORD(wp[0])) {
        return 0;
    }
    uint32_t fb_idx = IR_D(wp[0]);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(exec->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    int arm = _PyIR_DeclaredArm(handler);
    int has_self = _PyIR_CallHasSelf(wp[0]);
    int total = (int)IR_C(wp[0]);

    uint8_t kind;
    int arg_n;
    if (arm == ROP_HANDLER_Call_Bound1) {
        if (total != has_self + 1 || cfb->bound.def == NULL) return 0;
        kind = _PyJIT_INTRIN_BOUND1;
        arg_n = 1;
    }
    else if (arm == ROP_HANDLER_Call_Bound2) {
        if (total != has_self + 2 || cfb->bound.def == NULL) return 0;
        kind = _PyJIT_INTRIN_BOUND2;
        arg_n = 2;
    }
    else if (arm == ROP_HANDLER_Call_BoundMethod2) {
        if (!has_self || total != 2 || cfb->bound.def == NULL) return 0;
        kind = _PyJIT_INTRIN_BOUND_METHOD2;
        arg_n = 1;
    }
    else if (arm == ROP_HANDLER_Call_DescriptorFast ||
             arm == ROP_HANDLER_Call_DescriptorFastKeywords) {
        arg_n = total - 1;
        if (arg_n < 0 || arg_n > 2) return 0;
        kind = _PyJIT_INTRIN_DESCR_FAST;
    }
    else if (arm == ROP_HANDLER_Call_BuiltinFast ||
             arm == ROP_HANDLER_Call_BuiltinFastKeywords) {
        arg_n = total - has_self;
        if (arg_n < 0 || arg_n > 3) return 0;
        kind = _PyJIT_INTRIN_BUILTIN_FAST;
    }
    else if (arm == ROP_HANDLER_Call_BuiltinClass) {
        if (total != has_self + 1) return 0;
        kind = _PyJIT_INTRIN_TYPE_CALL;
        arg_n = 1;
    }
    else {
        return 0;
    }

    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyJitIntrinsicMatch match;
    if (!mj_match_intrinsic(interp, kind, arg_n, !has_self,
                            NULL, _PyJIT_NO_REF, cfb, &match, NULL)) {
        return 0;
    }
    if (mj_builtin_emitter(match.desc->id) == NULL) {
        return 0;
    }
    if (match.desc->owner_type == &PyUnicode_Type &&
        !mj_has_compact_ascii_layout()) {
        return 0;
    }
    return (match.desc->effects == _PyJIT_INTRIN_MUTATES_RECV) ? 2 : 1;
}

#endif  /* _PY_JIT_SUPPORTED */
