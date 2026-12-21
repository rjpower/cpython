/*
 * Generic C buffer-protocol lowering for the Method JIT: 1D scalar getitem and
 * setitem, 2D tuple-eliminating fused get2d/set2d, and multi-word buffer lease
 * windows with CFG exit release patching.
 *
 * Lease windows guarantee every side exit, exception edge, and return leaving
 * the window executes PyBuffer_Release on the leased Py_buffer exactly once.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_code.h"
#include "pycore_feedback.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_intrinsic_emit.h"
#include "jit_ir.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

/* ---- Generic C Buffer Protocol (1D/2D scalar indexing and lease windows) ---- */

static inline int
be_guard_inline_int(MJBlockEmit *be, _PyJitRef v, int32_t fail_bid)
{
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, v, v);
    return _PyMethodJit_BeEmitGuard(be, ok, fail_bid);
}

static inline int
be_guard_both_inline_int(MJBlockEmit *be, _PyJitRef a, _PyJitRef b,
                         int32_t fail_bid)
{
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, a, b);
    return _PyMethodJit_BeEmitGuard(be, ok, fail_bid);
}

static inline _PyJitRef
be_emit_buf_addr_2d(MJBlockEmit *be, _PyJitRef buf,
                    _PyJitRef idx0, _PyJitRef stride0,
                    _PyJitRef idx1, _PyJitRef stride1)
{
    _PyJitRef o0 = be_arith_i64(be, _PyJIT_OP_arith_Mul, idx0, stride0);
    _PyJitRef o1 = be_arith_i64(be, _PyJIT_OP_arith_Mul, idx1, stride1);
    _PyJitRef off = be_arith_i64(be, _PyJIT_OP_arith_Add, o0, o1);
    return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_obj_AddressAt,
                                    _PyJIT_REP_PTR, buf, off);
}

/* Inline 1D/2D scalar GetItem for exact Python scalar-returning buffer types:
 * bytearray, bytes, memoryview (1D & 2D), and explicitly opted-in 1D exporters
 * (e.g. array.array via _PyType_EnableDirectBufferLoad). */
int
_PyMethodLower_TryInlineBufferGetitem(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
                          const _PyFbHeader *fh,
                          int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || fh == NULL || fh->kind != FB_BINARY ||
        ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 24)
    {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return 0;
    }
    PyTypeObject *lhs_tp = _PyType_LookupByVersion(fb->lhs_version);
    PyTypeObject *rhs_tp = _PyType_LookupByVersion(fb->rhs_version);
    if (lhs_tp == NULL || lhs_tp->tp_version_tag != fb->lhs_version ||
        rhs_tp == NULL || rhs_tp->tp_version_tag != fb->rhs_version)
    {
        return 0;
    }
    int is_bytes = (lhs_tp == &PyBytes_Type && rhs_tp == &PyLong_Type);
#ifndef Py_GIL_DISABLED
    int is_ba = (lhs_tp == &PyByteArray_Type && rhs_tp == &PyLong_Type);
    int is_mv1 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyLong_Type);
    int is_mv2 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyTuple_Type);
#else
    int is_ba = 0, is_mv1 = 0, is_mv2 = 0;
#endif
    int is_ext_load = (!is_bytes && !is_ba && !is_mv1 && !is_mv2 &&
                       rhs_tp == &PyLong_Type &&
                       _PyType_IsNativeBufferLoadEligible(lhs_tp));
    if (!is_bytes && !is_ba && !is_mv1 && !is_mv2 && !is_ext_load) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (obj_slot < 0 || key_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJFramePhase phase = be->frame_phase;
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_Subscript;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_Subscript);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    if (is_bytes || is_ba || is_mv1 || is_mv2) {
        int buf_kind = is_bytes ? _PyJIT_BUF_KIND_BYTES
                     : is_ba    ? _PyJIT_BUF_KIND_BYTEARRAY
                     : is_mv2   ? _PyJIT_BUF_KIND_MEMVIEW_2D
                                : _PyJIT_BUF_KIND_MEMVIEW_1D;
        MJIntrinsicSinkCtx sctx = {
            .be = be,
            .fallback_bid = fallback_bid,
            .next_slot = next_slot,
        };
        _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
        if (_PyJitIntrinsic_EmitBufferScalarGet(
                &sink, buf_kind, _PyJIT_BUF_FMT_ANY, args[0], args[1],
                ok_bid, ok_pslot, fallback_bid, NULL) < 0) {
            return -1;
        }
        if (is_mv2 && site->py_word < m->nwords) {
            m->winfo[site->py_word].buf_2d_opt = 1;
        }
        return m->failed ? -1 : 1;
    }

    /* Opted-in 1D C buffer exporter (e.g. array.array) via .rop extern obj.BufferGet1D. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     fallback_bid) < 0) {
        return -1;
    }
    if (be_guard_inline_int(be, args[1], fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cargs[2] = {args[0], args[1]};
    _PyJitRef rv = _PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_obj_BufferGet1D, _PyJIT_REP_WORD, 0, 0, cargs, 2);
    _PyJitRef ni = _PyMethodJit_BeConst(
        be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_NotImplemented));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, rv, ni, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, rv);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* Inline 1D/2D scalar SetItem for bytearray, memoryview, and explicitly
 * opted-in native C Buffer Protocol exporters (array.array, numpy.ndarray, etc.). */
int
_PyMethodLower_TryInlineBufferSetitem(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
                          const _PyFbHeader *fh,
                          int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || fh == NULL || fh->kind != FB_BINARY ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 24)
    {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return 0;
    }
    PyTypeObject *lhs_tp = _PyType_LookupByVersion(fb->lhs_version);
    PyTypeObject *rhs_tp = _PyType_LookupByVersion(fb->rhs_version);
    if (lhs_tp == NULL || lhs_tp->tp_version_tag != fb->lhs_version ||
        rhs_tp == NULL || rhs_tp->tp_version_tag != fb->rhs_version)
    {
        return 0;
    }
    if (rhs_tp != &PyLong_Type && rhs_tp != &PyTuple_Type) {
        return 0;
    }
#ifndef Py_GIL_DISABLED
    int is_ba = (lhs_tp == &PyByteArray_Type && rhs_tp == &PyLong_Type);
    int is_mv1 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyLong_Type);
    int is_mv2 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyTuple_Type);
#else
    int is_ba = 0, is_mv1 = 0, is_mv2 = 0;
#endif
    int is_ext = (!is_ba && !is_mv1 && !is_mv2 &&
                  lhs_tp != &PyByteArray_Type &&
                  lhs_tp != &PyMemoryView_Type &&
                  _PyType_IsNativeBufferStoreEligible(lhs_tp));
    if (!is_ba && !is_mv1 && !is_mv2 && !is_ext) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    int val_slot = site_find_src_slot(site, 2);
    if (obj_slot < 0 || key_slot < 0 || val_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJFramePhase phase = be->frame_phase;
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_ValueSetItem;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_ValueSetItem);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, val_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = -1;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

#ifndef Py_GIL_DISABLED
    if (is_ba || is_mv1 || is_mv2) {
        int buf_kind = is_ba  ? _PyJIT_BUF_KIND_BYTEARRAY
                     : is_mv2 ? _PyJIT_BUF_KIND_MEMVIEW_2D
                              : _PyJIT_BUF_KIND_MEMVIEW_1D;
        MJIntrinsicSinkCtx sctx = {
            .be = be,
            .fallback_bid = fallback_bid,
            .next_slot = next_slot,
        };
        _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
        if (_PyJitIntrinsic_EmitBufferScalarSet(
                &sink, buf_kind, _PyJIT_BUF_FMT_ANY, args[0], args[1], args[2],
                _PyJIT_NO_REF, _PyJIT_NO_REF, ok_bid, fallback_bid) < 0) {
            return -1;
        }
        if (is_mv2 && site->py_word < m->nwords) {
            m->winfo[site->py_word].buf_2d_opt = 1;
        }
        return m->failed ? -1 : 1;
    }
#endif

    /* Opted-in external C Buffer Protocol exporter via .rop externs obj.BufferSet{1D,2D}. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     fallback_bid) < 0) {
        return -1;
    }

    MJBlock *b = be_block(be);
    if (rhs_tp == &PyLong_Type) {
        if (be_guard_inline_int(be, args[1], fallback_bid) < 0) {
            return -1;
        }
        b->term = MJ_TERM_CASES;
        b->u.cases.call_op = _PyJIT_OP_obj_BufferSet1D;
        b->u.cases.call_nargs = 3;
        b->u.cases.ncases = 2;
        b->u.cases.drain_after = 0;
        b->u.cases.call_out_slot = _PyJIT_NO_REF;
        b->u.cases.call_args[0] = args[0];
        b->u.cases.call_args[1] = args[1];
        b->u.cases.call_args[2] = args[2];
    }
    else {
        _PyJitRef k_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[1]);
        if (_PyMethodJit_BeEmitGuard(be, k_is_obj, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ktup = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[1]);
        _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyTuple_Type),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ksz = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ksz,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef k0 = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
        _PyJitRef k1 = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
        if (be_guard_both_inline_int(be, k0, k1, fallback_bid) < 0) {
            return -1;
        }
        b->term = MJ_TERM_CASES;
        b->u.cases.call_op = _PyJIT_OP_obj_BufferSet2D;
        if (site->py_word < m->nwords) {
            m->winfo[site->py_word].buf_2d_opt = 1;
        }
        b->u.cases.call_nargs = 4;
        b->u.cases.ncases = 2;
        b->u.cases.drain_after = 0;
        b->u.cases.call_out_slot = _PyJIT_NO_REF;
        b->u.cases.call_args[0] = args[0];
        b->u.cases.call_args[1] = k0;
        b->u.cases.call_args[2] = k1;
        b->u.cases.call_args[3] = args[2];
    }
    b->succ[0] = ok_bid;
    b->succ[1] = fallback_bid;
    b->u.cases.payload_slot[0] = -1;
    b->u.cases.payload_slot[1] = -1;
    b->u.cases.second_slot[0] = -1;
    b->u.cases.second_slot[1] = -1;
    return m->failed ? -1 : 1;
}

/* Helper: retire spent non-local operands of a fused Build.Tuple(2) + SetItem.
 * When `close_values == 0`, callers have already guarded every retired slot to
 * hold NULL (0) or a non-object inline scalar, so no own.Close is emitted. */
static void
be_emit_retire_fused_set2d(MJBlockEmit *be, int nfixed,
                           int dst_slot, int src0, int src1,
                           int obj_slot, int obj_is_local,
                           int val_slot, int val_is_local,
                           int close_values)
{
    _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    if (close_values) {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, zword);
        _PyMethodJit_BeClose(be, old_dst);
        if (src0 >= nfixed && src0 != dst_slot) {
            _PyJitRef v0 = _PyMethodJit_BeLoadHome(be, src0);
            _PyMethodJit_BeStoreHome(be, src0, zword);
            _PyMethodJit_BeClose(be, v0);
        }
        if (src1 >= nfixed && src1 != dst_slot) {
            _PyJitRef v1 = _PyMethodJit_BeLoadHome(be, src1);
            _PyMethodJit_BeStoreHome(be, src1, zword);
            _PyMethodJit_BeClose(be, v1);
        }
        if (!obj_is_local) {
            _PyJitRef ov = _PyMethodJit_BeLoadHome(be, obj_slot);
            _PyMethodJit_BeStoreHome(be, obj_slot, zword);
            _PyMethodJit_BeClose(be, ov);
        }
        if (!val_is_local) {
            _PyJitRef vv = _PyMethodJit_BeLoadHome(be, val_slot);
            _PyMethodJit_BeStoreHome(be, val_slot, zword);
            _PyMethodJit_BeClose(be, vv);
        }
    }
    else {
        _PyMethodJit_BeStoreHome(be, dst_slot, zword);
        if (src0 >= nfixed && src0 != dst_slot) {
            _PyMethodJit_BeStoreHome(be, src0, zword);
        }
        if (src1 >= nfixed && src1 != dst_slot) {
            _PyMethodJit_BeStoreHome(be, src1, zword);
        }
        if (!obj_is_local) {
            _PyMethodJit_BeStoreHome(be, obj_slot, zword);
        }
        if (!val_is_local) {
            _PyMethodJit_BeStoreHome(be, val_slot, zword);
        }
    }
}

static PyTypeObject *
resolve_fused_set2d_lhs_type(const MJMethod *m, uint32_t sw)
{
    uint32_t fb_idx = IR_D(m->words[sw]);
    const _PyFbBinary *fb = (const _PyFbBinary *)_PyIR_FbEntry(m->words, fb_idx);
    PyTypeObject *ltp = _PyType_LookupByVersion(fb->lhs_version);
    if (ltp == NULL || ltp->tp_version_tag != fb->lhs_version) {
        return NULL;
    }
    return ltp;
}

#ifndef Py_GIL_DISABLED
/* Resolve a compile-time 2D memoryview format hint for `obj_slot` (either a
 * fixed local directly or a temp loaded from a fixed local by an immediately
 * preceding LocalRead in the same straight-line run).  Always runtime-guarded. */
static int
mv2d_scalar_fmt_hint(const MJMethod *m, uint32_t build_w,
                     int obj_slot, int obj_is_local)
{
    int nfixed = _PyCode_IRFixed(m->code);
    if (obj_is_local) {
        if (obj_slot >= 0 && obj_slot < 64 && m->mv2d_fmt_hint[obj_slot] != 0) {
            return (int)m->mv2d_fmt_hint[obj_slot];
        }
        return _PyJIT_BUF_FMT_ANY;
    }
    /* Walk back up to 6 words in the same straight-line run to find a
     * LocalRead into temp `obj_slot`. */
    uint32_t cur = build_w;
    for (int steps = 0; steps < 6 && cur > 0; steps++) {
        if (m->winfo[cur].is_leader || m->winfo[cur].is_exc_handler) {
            break;
        }
        uint32_t prev = cur - 1;
        while (prev > 0 && !m->winfo[prev].is_head) {
            prev--;
        }
        if (!m->winfo[prev].is_head) {
            break;
        }
        uint16_t ph = m->winfo[prev].handler;
        if (ph == ROP_HANDLER_LocalRead_Bound_TL)
        {
            _PyIRWord pw = m->words[prev];
            if ((int)IR_A(pw) == obj_slot) {
                int lslot = (int)IR_B(pw);
                if (lslot >= 0 && lslot < nfixed && lslot < 64 &&
                    m->mv2d_fmt_hint[lslot] != 0)
                {
                    return (int)m->mv2d_fmt_hint[lslot];
                }
                return _PyJIT_BUF_FMT_ANY;
            }
        }
        cur = prev;
    }
    return _PyJIT_BUF_FMT_ANY;
}

int
_PyMethodSpecial_ExpandFusedBufferGet2D(MJMethod *m, uint32_t build_w)
{
    uint32_t gw = m->winfo[build_w].buf_get2d_w;
    assert(gw != UINT32_MAX);
    int32_t entry_bid = m->winfo[build_w].entry_block;
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, build_w);
    if (bail_bid < 0) {
        return -1;
    }

    int first = 0, is_src = 0;
    (void)_PyIR_SpanBounds(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                           0, &first, &is_src);
    int src0 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 0);
    int src1 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 1);
    int build_dst = (int)IR_A(m->words[build_w]);
    _PyIRWord gword = m->words[gw];
    int get_dst = (int)IR_A(gword);
    int obj_slot = (int)IR_B(gword);
    int obj_is_local = (gword & IR_F_LOCAL_B) != 0;
    int nfixed = _PyCode_IRFixed(m->code);

    uint32_t next_w = gw + (uint32_t)_PyIR_WordLength(gword);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, next_w);
    if (next_bid < 0) {
        return -1;
    }
    int32_t retire_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (retire_bid < 0) {
        return -1;
    }

    uint16_t mv_slot = 0;
    uint16_t res_slot = 0;
    if (!special_try_alloc_tpl(m, &mv_slot, 1, &res_slot)) {
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = bail_bid;
        return m->failed ? -1 : 0;
    }

    int scalar_fmt = mv2d_scalar_fmt_hint(m, build_w, obj_slot, obj_is_local);

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&be, obj_slot);
    _PyJitRef k0 = _PyMethodJit_BeLoadHome(&be, src0);
    _PyJitRef k1 = _PyMethodJit_BeLoadHome(&be, src1);
    MJIntrinsicSinkCtx sctx = {
        .be = &be,
        .fallback_bid = bail_bid,
        .next_slot = &mv_slot,
    };
    _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
    if (_PyJitIntrinsic_EmitBufferScalarGet2D(
            &sink, scalar_fmt, obj_v, k0, k1,
            retire_bid, (int16_t)res_slot, bail_bid) < 0) {
        return -1;
    }

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, retire_bid, gw, MJ_FRAME_LIVE, NULL);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(&rbe, res_slot, _PyJIT_REP_WORD);
    _PyJitRef zword = _PyMethodJit_BeConst(&rbe, _PyJIT_REP_WORD, 0);

    /* Load old get_dst and any spent temps before publishing res and clearing.
     * src0/src1 are guarded BothInlineInt on entry to retire_bid so they never
     * need own.Close, only clearing to 0 when they are temps. */
    int get_dst_is_guarded_int = (get_dst == src0 || get_dst == src1);
    _PyJitRef old_get_dst = get_dst_is_guarded_int
        ? _PyJIT_NO_REF : _PyMethodJit_BeLoadHome(&rbe, get_dst);

    int need_close_build = (build_dst != get_dst &&
                            build_dst != src0 && build_dst != src1);
    _PyJitRef old_build = need_close_build
        ? _PyMethodJit_BeLoadHome(&rbe, build_dst) : _PyJIT_NO_REF;

    int need_close_obj = (!obj_is_local && obj_slot != get_dst &&
                          obj_slot != build_dst &&
                          obj_slot != src0 && obj_slot != src1);
    _PyJitRef old_obj = need_close_obj
        ? _PyMethodJit_BeLoadHome(&rbe, obj_slot) : _PyJIT_NO_REF;

    _PyMethodJit_BeStoreHome(&rbe, get_dst, res);
    if (build_dst != get_dst) {
        _PyMethodJit_BeStoreHome(&rbe, build_dst, zword);
    }
    if (src0 >= nfixed && src0 != get_dst && src0 != build_dst) {
        _PyMethodJit_BeStoreHome(&rbe, src0, zword);
    }
    if (src1 >= nfixed && src1 != get_dst && src1 != build_dst && src1 != src0) {
        _PyMethodJit_BeStoreHome(&rbe, src1, zword);
    }
    if (!obj_is_local && obj_slot != get_dst && obj_slot != build_dst &&
        obj_slot != src0 && obj_slot != src1) {
        _PyMethodJit_BeStoreHome(&rbe, obj_slot, zword);
    }
    if (old_build != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&rbe, old_build);
    }
    if (old_obj != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&rbe, old_obj);
    }
    if (old_get_dst != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&rbe, old_get_dst);
    }
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}
#endif

int
_PyMethodSpecial_ExpandFusedBufferSet2D(MJMethod *m, uint32_t build_w)
{
    uint32_t sw = m->winfo[build_w].buf_set2d_w;
    assert(sw != UINT32_MAX);
    int32_t entry_bid = m->winfo[build_w].entry_block;
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, build_w);
    if (bail_bid < 0) {
        return -1;
    }
    PyTypeObject *lhs_tp = resolve_fused_set2d_lhs_type(m, sw);
    if (lhs_tp == NULL) {
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = bail_bid;
        return 0;
    }

    int first = 0, is_src = 0;
    (void)_PyIR_SpanBounds(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                           0, &first, &is_src);
    int src0 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 0);
    int src1 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 1);
    int dst_slot = (int)IR_A(m->words[build_w]);
    _PyIRWord sword = m->words[sw];
    int obj_slot = (int)IR_A(sword);
    int val_slot = (int)IR_C(sword);
    int obj_is_local = (sword & IR_F_LOCAL_A) != 0;
    int val_is_local = (sword & IR_F_LOCAL_C) != 0;
    int nfixed = _PyCode_IRFixed(m->code);

    uint32_t next_w = sw + (uint32_t)_PyIR_WordLength(sword);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, next_w);
    if (next_bid < 0) {
        return -1;
    }

    int32_t retire_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (retire_bid < 0) {
        return -1;
    }

#ifndef Py_GIL_DISABLED
    if (lhs_tp == &PyMemoryView_Type) {
        int scalar_fmt = mv2d_scalar_fmt_hint(m, build_w, obj_slot, obj_is_local);
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&be, obj_slot);
        _PyJitRef k0 = _PyMethodJit_BeLoadHome(&be, src0);
        _PyJitRef k1 = _PyMethodJit_BeLoadHome(&be, src1);
        _PyJitRef val_v = _PyMethodJit_BeLoadHome(&be, val_slot);
        uint16_t mv_slot = 0;
        MJIntrinsicSinkCtx sctx = {
            .be = &be,
            .fallback_bid = bail_bid,
            .next_slot = &mv_slot,
        };
        _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
        if (_PyJitIntrinsic_EmitBufferScalarSet(
                &sink, _PyJIT_BUF_KIND_MEMVIEW_2D, scalar_fmt,
                obj_v, _PyJIT_NO_REF, val_v, k0, k1, retire_bid, bail_bid) < 0) {
            return -1;
        }
        MJBlockEmit rbe;
        _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
        be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                                   obj_slot, obj_is_local, val_slot, val_is_local, 1);
        be_block(&rbe)->term = MJ_TERM_JUMP;
        be_block(&rbe)->succ[0] = next_bid;
        return m->failed ? -1 : 0;
    }
#endif

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&be, obj_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     bail_bid) < 0) {
        return -1;
    }
    _PyJitRef k0 = _PyMethodJit_BeLoadHome(&be, src0);
    _PyJitRef k1 = _PyMethodJit_BeLoadHome(&be, src1);
    if (be_guard_both_inline_int(&be, k0, k1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef val_v = _PyMethodJit_BeLoadHome(&be, val_slot);
    MJBlock *b = be_block(&be);
    b->term = MJ_TERM_CASES;
    b->u.cases.call_op = _PyJIT_OP_obj_BufferSet2D;
    b->u.cases.call_nargs = 4;
    b->u.cases.ncases = 2;
    b->u.cases.drain_after = 0;
    b->u.cases.call_out_slot = _PyJIT_NO_REF;
    b->u.cases.call_args[0] = obj_v;
    b->u.cases.call_args[1] = k0;
    b->u.cases.call_args[2] = k1;
    b->u.cases.call_args[3] = val_v;
    b->succ[0] = retire_bid;
    b->succ[1] = bail_bid;
    b->u.cases.payload_slot[0] = -1;
    b->u.cases.payload_slot[1] = -1;
    b->u.cases.second_slot[0] = -1;
    b->u.cases.second_slot[1] = -1;

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
    be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                               obj_slot, obj_is_local, val_slot, val_is_local, 1);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

#ifndef Py_GIL_DISABLED
static inline int
is_lease_exit_term(MJTermKind term)
{
    return term == MJ_TERM_EXIT_INTERPRET ||
           term == MJ_TERM_EXIT_MISS ||
           term == MJ_TERM_EXIT_RAISE ||
           term == MJ_TERM_EXIT_REDIRECT;
}

static inline int
lease_term_nsucc(const MJBlock *b)
{
    switch (b->term) {
        case MJ_TERM_JUMP:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
            return 1;
        case MJ_TERM_BRANCH:
        case MJ_TERM_ALLOC_INIT:
            return 2;
        case MJ_TERM_CASES:
            return (int)b->u.cases.ncases;
        default:
            return 0;
    }
}

static int32_t
emit_lease_release_block(MJMethod *m, int32_t target_bid, uint8_t is_cold)
{
    int32_t rbid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (rbid < 0) {
        return -1;
    }
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, rbid, -1, MJ_FRAME_LIVE, NULL);
    (void)_PyMethodJit_BeEmitOp(
        &rbe, _PyJIT_OP_obj_BufferLeaseRelease, _PyJIT_REP_NONE, 0, 0, NULL, 0);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = target_bid;
    return rbid;
}

typedef struct {
    int32_t orig[64];
    int32_t tramp[64];
    int count;
} MJLeaseTrampCache;

static int32_t
get_lease_release_tramp(MJMethod *m, MJLeaseTrampCache *cache, int32_t orig_tgt)
{
    for (int i = 0; i < cache->count; i++) {
        if (cache->orig[i] == orig_tgt) {
            return cache->tramp[i];
        }
    }
    int32_t tbid = emit_lease_release_block(m, orig_tgt, 1);
    if (tbid < 0) {
        return -1;
    }
    if (cache->count < 64) {
        cache->orig[cache->count] = orig_tgt;
        cache->tramp[cache->count] = tbid;
        cache->count++;
    }
    return tbid;
}

static int
emit_leased_store2d(MJMethod *m, uint32_t u, uint32_t sw, int32_t ubid,
                    int obj_slot, int nfixed, int32_t next_bid)
{
    _PyIRWord sword = m->words[sw];
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, u);
    int32_t retire_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (bail_bid < 0 || retire_bid < 0) {
        return -1;
    }
    int first = 0, is_src = 0;
    (void)_PyIR_SpanBounds(&m->words[u], ROP_HANDLER_Build_Tuple,
                           0, &first, &is_src);
    int src0 = _PyIR_SpanElement(&m->words[u], ROP_HANDLER_Build_Tuple,
                                 first + 0);
    int src1 = _PyIR_SpanElement(&m->words[u], ROP_HANDLER_Build_Tuple,
                                 first + 1);
    int dst_slot = (int)IR_A(m->words[u]);
    int val_slot = (int)IR_C(sword);
    int val_is_local = (sword & IR_F_LOCAL_C) != 0;

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, ubid, u, MJ_FRAME_LIVE, NULL);
    /* Guard retired slots hold NULL or inline scalar BEFORE writing to the
     * buffer so retiring them requires zero own.Close inside the lease. */
    if (_PyMethodJit_BeEmitSlotNoObjectCloseGuard(&sbe, dst_slot, bail_bid) < 0) {
        return -1;
    }
    if (!val_is_local &&
        _PyMethodJit_BeEmitSlotNoObjectCloseGuard(&sbe, val_slot, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef k0 = _PyMethodJit_BeLoadHome(&sbe, src0);
    _PyJitRef k1 = _PyMethodJit_BeLoadHome(&sbe, src1);
    if (be_guard_both_inline_int(&sbe, k0, k1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef i0 = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k0);
    _PyJitRef i1 = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k1);
    _PyJitRef lptr = _PyMethodJit_BeConst(
        &sbe, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&_PyRop_ActiveBufferLease);
    _PyJitRef sh0 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_shape0, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, i0, sh0, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef sh1 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_shape1, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, i1, sh1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef buf = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_buf, _PyJIT_REP_PTR, -1);
    _PyJitRef st0 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_stride0, _PyJIT_REP_I64, -1);
    _PyJitRef st1 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_stride1, _PyJIT_REP_I64, -1);
    _PyJitRef addr = be_emit_buf_addr_2d(&sbe, buf, i0, st0, i1, st1);
    _PyJitRef fmt = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_fmt_code, _PyJIT_REP_I64, -1);
    _PyJitRef val_v = _PyMethodJit_BeLoadHome(&sbe, val_slot);
    uint16_t store_slot = 0;
    MJIntrinsicSinkCtx sctx = {
        .be = &sbe,
        .fallback_bid = bail_bid,
        .next_slot = &store_slot,
    };
    _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
    if (_PyJitIntrinsic_EmitBufScalarAccessByFmt(
            &sink, 1, 1, fmt, _PyJIT_NO_REF, addr, val_v,
            retire_bid, -1, bail_bid) < 0) {
        return -1;
    }

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
    be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                               obj_slot, 1, val_slot, val_is_local, 0);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

static int
patch_lease_window_exits(MJMethod *m, uint32_t win_b0, uint32_t win_b1,
                         int32_t release_bid)
{
    uint32_t nwin = win_b1 - win_b0;
    uint8_t *is_stub = _PyJitZone_Alloc(&m->zone, nwin ? nwin : 1);
    if (is_stub == NULL) {
        m->failed = 1;
        return -1;
    }
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        const MJBlock *b = &m->blocks[bi];
        is_stub[bi - win_b0] = (b->ir->nins == 0 && b->nguards == 0 &&
                                is_lease_exit_term(b->term)) ? 1 : 0;
    }

    MJLeaseTrampCache cache = { .count = 0 };
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        if (is_stub[bi - win_b0]) {
            continue;
        }
        for (uint16_t g = 0; g < m->blocks[bi].nguards; g++) {
            int32_t tgt = m->blocks[bi].guard_targets[g];
            int exits = (tgt != release_bid) &&
                        (tgt < (int32_t)win_b0 || tgt >= (int32_t)win_b1 ||
                         is_stub[(uint32_t)tgt - win_b0]);
            if (exits) {
                int32_t tbid = get_lease_release_tramp(m, &cache, tgt);
                if (tbid < 0) {
                    return -1;
                }
                m->blocks[bi].guard_targets[g] = tbid;
            }
        }
        if (is_lease_exit_term(m->blocks[bi].term)) {
            int32_t ebid = _PyMethodJit_NewBlock(m, -1, 1);
            if (ebid < 0) {
                return -1;
            }
            m->blocks[ebid].term = m->blocks[bi].term;
            m->blocks[ebid].u = m->blocks[bi].u;
            int32_t tbid = get_lease_release_tramp(m, &cache, ebid);
            if (tbid < 0) {
                return -1;
            }
            m->blocks[bi].term = MJ_TERM_JUMP;
            m->blocks[bi].succ[0] = tbid;
            continue;
        }
        int nsucc = lease_term_nsucc(&m->blocks[bi]);
        for (int s = 0; s < nsucc; s++) {
            int32_t tgt = m->blocks[bi].succ[s];
            int exits = (tgt != release_bid) &&
                        (tgt < (int32_t)win_b0 || tgt >= (int32_t)win_b1 ||
                         is_stub[(uint32_t)tgt - win_b0]);
            if (exits) {
                int32_t tbid = get_lease_release_tramp(m, &cache, tgt);
                if (tbid < 0) {
                    return -1;
                }
                m->blocks[bi].succ[s] = tbid;
            }
        }
    }
    return m->failed ? -1 : 0;
}

int
_PyMethodSpecial_ExpandBufferLeaseWindow(MJMethod *m, uint32_t start_w)
{
    uint32_t end_w = m->winfo[start_w].buf_lease_end_w;
    uint32_t sw0 = m->winfo[start_w].buf_set2d_w;
    assert(end_w != UINT32_MAX && sw0 != UINT32_MAX);
    int32_t entry_bid = m->winfo[start_w].entry_block;
    int32_t acq_fail_bid = _PyMethodJit_GetInterpretBlock(m, start_w);
    if (acq_fail_bid < 0) {
        return -1;
    }
    PyTypeObject *lhs_tp = resolve_fused_set2d_lhs_type(m, sw0);
    if (lhs_tp == NULL) {
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, entry_bid, start_w, MJ_FRAME_LIVE, NULL);
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = acq_fail_bid;
        return 0;
    }

    int obj_slot = (int)IR_A(m->words[sw0]);
    uint32_t after_w = end_w + (uint32_t)_PyIR_WordLength(m->words[end_w]);
    int32_t after_bid = _PyMethodJit_TargetWordBlock(m, after_w);
    int32_t release_bid = emit_lease_release_block(m, after_bid, 0);
    if (after_bid < 0 || release_bid < 0) {
        return -1;
    }

    /* Lease-active region starts at win_b0. Pre-allocate interior entry blocks
     * so intervening template words resolve TargetWordBlock cleanly. */
    uint32_t win_b0 = m->nblocks;
    int32_t first_store_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (first_store_bid < 0) {
        return -1;
    }
    for (uint32_t u = sw0 + (uint32_t)_PyIR_WordLength(m->words[sw0]); u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (!m->winfo[u].buf_set2d_consumed) {
            int32_t ubid = _PyMethodJit_NewBlock(m, -1, 0);
            if (ubid < 0) {
                return -1;
            }
            m->winfo[u].entry_block = ubid;
        }
        u += ulen;
    }

    /* Acquire Py_buffer lease BEFORE win_b0 (failures jump straight to
     * acq_fail_bid without calling release). */
    {
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, entry_bid, start_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&abe, obj_slot);
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            &abe, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
        if (_PyMethodJit_BeEmitGuard(&abe, is_obj, acq_fail_bid) < 0) {
            return -1;
        }
        _PyJitRef obj = _PyMethodJit_BeEmitUnary(
            &abe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            &abe, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&abe, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(&abe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)lhs_tp),
                         acq_fail_bid) < 0) {
            return -1;
        }
        MJBlock *ab = be_block(&abe);
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_obj_BufferLeaseAcquire2D;
        ab->u.cases.call_nargs = 1;
        ab->u.cases.ncases = 2;
        ab->u.cases.drain_after = 0;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.call_args[0] = obj_v;
        ab->succ[0] = first_store_bid;
        ab->succ[1] = acq_fail_bid;
        ab->u.cases.payload_slot[0] = -1;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;
    }

    int nfixed = _PyCode_IRFixed(m->code);
    for (uint32_t u = start_w; u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (m->winfo[u].buf_set2d_consumed) {
            u += ulen;
            continue;
        }
        int32_t ubid = (u == start_w) ? first_store_bid : m->winfo[u].entry_block;
        if (m->winfo[u].buf_set2d_w != UINT32_MAX) {
            uint32_t sw = m->winfo[u].buf_set2d_w;
            uint32_t after_sw = sw + (uint32_t)_PyIR_WordLength(m->words[sw]);
            int32_t next_bid = (sw == end_w) ? release_bid
                                             : m->winfo[after_sw].entry_block;
            if (emit_leased_store2d(m, u, sw, ubid, obj_slot, nfixed,
                                    next_bid) < 0) {
                return -1;
            }
            u = after_sw;
            continue;
        }
        /* Pre-guard every slot that intervening word `u` may overwrite or close
         * so no heap object (which could trigger __del__/weakref callbacks while
         * the buffer lease is active) is ever closed inside the window. */
        uint16_t uh = m->winfo[u].handler;
        int32_t bail_u = _PyMethodJit_GetInterpretBlock(m, u);
        int32_t body_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (bail_u < 0 || body_bid < 0) {
            return -1;
        }
        {
            MJBlockEmit gbe;
            _PyMethodJit_BeInit(&gbe, m, ubid, u, MJ_FRAME_LIVE, NULL);
            _PyIRWord uword = m->words[u];
            const _PyIRFormat *ufmt = _PyIR_FormatOf(uh);
            int udecl = _PyIR_DeclaredArm(uh);
            uint16_t ufields[4] = {
                (uint16_t)IR_A(uword), (uint16_t)IR_B(uword),
                (uint16_t)IR_C(uword), (uint16_t)IR_D(uword),
            };
            for (int f = 0; f < 4; f++) {
                uint8_t r = ufmt->roles[f];
                int may_close = (r == _PyIR_ROLE_DST || r == _PyIR_ROLE_LOCAL_OUT);
                if (!may_close && r >= _PyIR_ROLE_SRC && r < _PyIR_ROLE_SRC + 4 &&
                    udecl != ROP_HANDLER_Move_Transfer &&
                    (uword & (IR_F_LOCAL_A << f)) == 0)
                {
                    may_close = 1;
                }
                if (may_close &&
                    _PyMethodJit_BeEmitSlotNoObjectCloseGuard(&gbe, (int)ufields[f], bail_u) < 0)
                {
                    return -1;
                }
            }
            be_block(&gbe)->term = MJ_TERM_JUMP;
            be_block(&gbe)->succ[0] = body_bid;
        }
        if (_PyMethodJit_ExpandTemplateWord(m, u, uh, body_bid,
                                            0, -1, NULL, UINT32_MAX, NULL) < 0)
        {
            return -1;
        }
        u += ulen;
    }

    uint32_t win_b1 = m->nblocks;
    /* Every own.Close inside the lease window operates only on slots guarded
     * above to hold NULL or an inline scalar, so it can never drain/reenter. */
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_own_Close) {
                ir->ins[k].imm |= _PyJIT_CLOSE_NODRAIN;
            }
        }
    }
    for (uint32_t u = sw0 + (uint32_t)_PyIR_WordLength(m->words[sw0]); u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (m->winfo[u].buf_in_lease_win) {
            m->winfo[u].entry_block = -1;
        }
        u += ulen;
    }

    return patch_lease_window_exits(m, win_b0, win_b1, release_bid);
}
#endif  /* !Py_GIL_DISABLED */

#endif  /* _PY_JIT_SUPPORTED */
