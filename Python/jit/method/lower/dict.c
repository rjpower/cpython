/*
 * Profile-directed container specialization planning (MJContainerPlan),
 * shared dict guard/overwrite helpers, and inline dict probe/lookup/contains/
 * store/put lowering for the Method JIT.
 *
 * Plans monomorphic vs. polymorphic key kinds, dominant index widths
 * (u8/u16/u32), and hot vs. cold probe-1 placement before emitting CFG blocks;
 * in-loop hot dict lookups keep probe-1 in .hot across u8, u16, and u32 tables.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_intrinsic_emit.h"
#include "jit_ir.h"
#include "pycore_long_value.h"
#include "pycore_object.h"
#include "pycore_pyhash.h"
#include "pycore_rop_metadata.h"
#include "pycore_typeobject.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

/* Shared dict guard, GC-tracking, and overwrite helpers (unified across
 * lower/attr.c AttrWrite.Hint / materialized __dict__ writes and
 * lower/alloc.c fixed-key dict literals). */
int
_PyMethodSpecial_GuardObjFlagBits(MJBlockEmit *be, _PyJitRef obj_ptr,
                                  uint16_t field, int64_t mask,
                                  uint16_t cmp_op, int32_t fail_bid)
{
    _PyJitRef bits = _PyMethodJit_BeLoadFieldCached(
        be, obj_ptr, field, _PyJIT_REP_I64, -1);
    _PyJitRef masked = be_arith_i64(
        be, _PyJIT_OP_arith_And, bits,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, mask));
    return be_guard_cmp(be, cmp_op, masked,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                        fail_bid);
}

_PyJitRef
_PyMethodSpecial_EmitObjHasGcFlag(MJBlockEmit *be, _PyJitRef obj_ptr)
{
    _PyJitRef obj_rc = _PyMethodJit_BeLoadFieldCached(
        be, obj_ptr, _PyJIT_FIELD_Object_refcnt_full, _PyJIT_REP_I64, -1);
    _PyJitRef gc_flag = be_arith_i64(
        be, _PyJIT_OP_arith_And, obj_rc,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             mj_pack_refcnt_full(0, _Py_OBJ_HAVE_GC)));
    return be_cmp_bool(be, _PyJIT_OP_arith_Ne, gc_flag,
                       _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
}

int
_PyMethodSpecial_GuardDictExactUnwatched(MJBlockEmit *be, _PyJitRef dict_ptr,
                                         int32_t fail_bid)
{
    _PyJitRef dtp = _PyMethodJit_BeLoadFieldCached(
        be, dict_ptr, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dtp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyDict_Type),
                     fail_bid) < 0)
    {
        return -1;
    }
    return _PyMethodSpecial_GuardObjFlagBits(
        be, dict_ptr, _PyJIT_FIELD_Dict_watcher_tag,
        (int64_t)DICT_WATCHER_MASK, _PyJIT_OP_arith_Eq, fail_bid);
}

int
_PyMethodSpecial_GuardDictStoreTracked(MJBlockEmit *be, _PyJitRef dict_ptr,
                                       _PyJitRef val_ref, int val_is_known_obj,
                                       int32_t ok_bid, int32_t untracked_bid)
{
#ifdef _Py_NO_GC_HEAD
    if (!val_is_known_obj) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, val_ref);
        if (_PyMethodJit_BeEmitGuard(be, is_obj, ok_bid) < 0) {
            return -1;
        }
    }
    if (_PyMethodSpecial_GuardObjFlagBits(
            be, dict_ptr, _PyJIT_FIELD_Object_gc_bits,
            (int64_t)_PyGC_BITS_TRACKED, _PyJIT_OP_arith_Ne,
            untracked_bid) < 0)
    {
        return -1;
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return 0;
#else
    (void)dict_ptr; (void)val_ref; (void)val_is_known_obj; (void)untracked_bid;
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return 0;
#endif
}

void
_PyMethodSpecial_DisposeDictOldValue(MJBlockEmit *be, _PyJitRef old_val,
                                     MJDictOldValueAction action,
                                     int16_t out_pslot)
{
    switch (action) {
        case MJ_DICT_OLD_RETURN_OWNED:
            if (out_pslot >= 0) {
                _PyMethodJit_BeStoreTpl(be, (uint16_t)out_pslot, old_val);
            }
            break;
        case MJ_DICT_OLD_CLOSE:
            _PyMethodJit_BeCloseEx(be, old_val, 0);
            break;
        case MJ_DICT_OLD_CLOSE_NODRAIN:
            _PyMethodJit_BeCloseEx(be, old_val, 1);
            break;
    }
}

void
_PyMethodSpecial_EmitDictOverwriteAt(MJBlockEmit *be, _PyJitRef slot_addr,
                                     int64_t disp, _PyJitRef new_val_borrowed,
                                     MJDictOldValueAction old_action,
                                     int16_t old_pslot)
{
    _PyJitRef old_v = _PyMethodJit_BeLoadAtOff(be, slot_addr, disp, _PyJIT_REP_WORD);
    _PyJitRef new_v = _PyMethodJit_BeDup(be, new_val_borrowed);
    _PyMethodJit_BeStoreOwnedAtOff(be, slot_addr, disp, new_v);
    _PyMethodSpecial_DisposeDictOldValue(be, old_v, old_action, old_pslot);
}


/* ---- Profile-directed container specialization planning ---- */

static const _PyFbHeader *
site_lookup_fb(const MJInlineSite *site, const _PyFbHeader *fh)
{
    if (fh != NULL) {
        return fh;
    }
    if (site == NULL || site->words == NULL) {
        return NULL;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (fmt->fb == _PyIR_LOC_NONE) {
        return NULL;
    }
    _PyIRWord word = site->words[site->word_idx];
    uint32_t fb_idx = IR_FB_SHARED;
    switch (fmt->fb) {
        case _PyIR_LOC_A: fb_idx = (uint32_t)IR_A(word); break;
        case _PyIR_LOC_B: fb_idx = (uint32_t)IR_B(word); break;
        case _PyIR_LOC_C: fb_idx = (uint32_t)IR_C(word); break;
        case _PyIR_LOC_D: fb_idx = (uint32_t)IR_D(word); break;
        default: return NULL;
    }
    if (fb_idx == IR_FB_SHARED) {
        return NULL;
    }
    return _PyIR_FbEntry(site->words, fb_idx);
}

MJContainerShape
_PyMethodLower_ReadContainerShape(const MJInlineSite *site, const _PyFbHeader *fh,
                        uint8_t cur_cold, MJContainerOpKind op_kind)
{
    const _PyFbHeader *resolved = site_lookup_fb(site, fh);
    uint32_t raw = _PyFb_ContainerShape(resolved);
    MJMethod *m = site != NULL ? site->m : NULL;
    uint8_t in_loop = (m != NULL && site->py_word < m->nwords &&
                       m->winfo[site->py_word].in_loop) ? 1 : 0;
    MJContainerShape sh = {
        .raw_bits = raw,
        .key_mask = (uint8_t)(raw & _Py_FB_CSHAPE_KEY_MASK),
        .idx_mask = (uint8_t)((raw & _Py_FB_CSHAPE_IDX_MASK) >> 4),
        .dk_mask = (uint8_t)((raw & _Py_FB_CSHAPE_DK_MASK) >> 7),
        .in_loop = in_loop,
        .is_cold = cur_cold ? 1 : 0,
        .op_kind = (uint8_t)op_kind,
    };
    return sh;
}

/* Compute a budgeted, profile-directed specialization plan BEFORE emitting any
 * CFG blocks.  Monomorphic observed key kinds, dict index widths, and dict
 * layouts emit only their dominant fast path in .hot and route unexpected
 * shapes to a single shared helper fallback. */
MJContainerPlan
_PyMethodLower_PlanContainerOp(const MJContainerShape *sh, MJDictKeyKind static_kkind)
{
    MJContainerPlan p = {
        .key_plan = MJ_CKEY_POLY_STR_INT,
        .hot_width = MJ_CDICT_W_U8,
        .dk_layout = MJ_CDICT_DK_ANY,
        .emit_u16_sibling = 1,
        .u16_cold = 1,
        .emit_u32_sibling = 0,
        .u32_cold = 1,
        .emit_probe1 = 0,
        .probe1_cold = 1,
        .emit_ptr_cold = 0,
        .secondary_cold = 1,
    };

    if (sh->op_kind == MJ_COP_DICT_ITER) {
        if (sh->dk_mask == 4u) {
            p.dk_layout = MJ_CDICT_DK_SPLIT;
        }
        else if (sh->dk_mask == 1u) {
            p.dk_layout = MJ_CDICT_DK_UNICODE;
        }
        else if (sh->dk_mask == 2u) {
            p.dk_layout = MJ_CDICT_DK_GENERAL;
        }
        else {
            p.dk_layout = MJ_CDICT_DK_ANY;
            p.secondary_cold = 1;
        }
        return p;
    }

    if (sh->op_kind == MJ_COP_SET_CONTAINS) {
        if (sh->key_mask != 0 &&
            (sh->key_mask & _Py_FB_CSHAPE_KEY_INT51) == 0)
        {
            p.key_plan = MJ_CKEY_NONE;
        }
        else {
            p.key_plan = MJ_CKEY_INT51;
        }
        return p;
    }

    if (sh->op_kind == MJ_COP_SET_ADD) {
        if (static_kkind == MJ_DKEY_CONST_STR) {
            p.key_plan = MJ_CKEY_STR;
        }
        else if (static_kkind == MJ_DKEY_CONST_INT ||
                 static_kkind == MJ_DKEY_KNOWN_INT)
        {
            p.key_plan = MJ_CKEY_INT51;
        }
        else if (static_kkind == MJ_DKEY_UNSUPPORTED ||
                 static_kkind == MJ_DKEY_CONST_PTR)
        {
            p.key_plan = MJ_CKEY_NONE;
        }
        else if (sh->key_mask == _Py_FB_CSHAPE_KEY_STR) {
            p.key_plan = MJ_CKEY_STR;
        }
        else if (sh->key_mask == _Py_FB_CSHAPE_KEY_INT51) {
            p.key_plan = MJ_CKEY_INT51;
        }
        else if (sh->key_mask != 0 &&
                 (sh->key_mask & (_Py_FB_CSHAPE_KEY_STR |
                                  _Py_FB_CSHAPE_KEY_INT51)) == 0)
        {
            p.key_plan = MJ_CKEY_NONE;
        }
        else {
            p.key_plan = MJ_CKEY_POLY_STR_INT;
            p.secondary_cold = 1;
        }
        return p;
    }

    /* Dict GET / CONTAINS / STORE */
    int is_store = (sh->op_kind == MJ_COP_DICT_STORE);
    int is_get = (sh->op_kind == MJ_COP_DICT_GET);

    /* Combined-table probe0 always fails ma_values == NULL on split dicts. */
    if (sh->dk_mask == 4u) {
        p.key_plan = MJ_CKEY_NONE;
        return p;
    }

    if (static_kkind == MJ_DKEY_CONST_STR) {
        p.key_plan = MJ_CKEY_STR;
    }
    else if (static_kkind == MJ_DKEY_CONST_INT ||
             static_kkind == MJ_DKEY_KNOWN_INT)
    {
        p.key_plan = MJ_CKEY_INT51;
    }
    else if (static_kkind == MJ_DKEY_CONST_PTR) {
        p.key_plan = MJ_CKEY_PTR;
    }
    else if (static_kkind == MJ_DKEY_UNSUPPORTED) {
        p.key_plan = MJ_CKEY_NONE;
        return p;
    }
    else {
        uint8_t km = sh->key_mask;
        if (km == _Py_FB_CSHAPE_KEY_OTHER) {
            p.key_plan = MJ_CKEY_NONE;
            return p;
        }
        else if (km == _Py_FB_CSHAPE_KEY_STR) {
            p.key_plan = MJ_CKEY_STR;
        }
        else if (km == _Py_FB_CSHAPE_KEY_INT51) {
            p.key_plan = MJ_CKEY_INT51;
        }
        else if (km == _Py_FB_CSHAPE_KEY_PTR) {
            p.key_plan = is_store ? MJ_CKEY_NONE : MJ_CKEY_PTR;
            if (p.key_plan == MJ_CKEY_NONE) {
                return p;
            }
        }
        else if (km == (_Py_FB_CSHAPE_KEY_STR | _Py_FB_CSHAPE_KEY_INT51)) {
            p.key_plan = MJ_CKEY_POLY_STR_INT;
            p.secondary_cold = 1;
            p.emit_ptr_cold = 0;
        }
        else if (km == 0) {
            p.key_plan = MJ_CKEY_POLY_STR_INT;
            p.secondary_cold = 1;
            p.emit_ptr_cold = (!is_store && sh->in_loop && !sh->is_cold) ? 1 : 0;
        }
        else {
            /* Megamorphic or mixed with OTHER: keep at most one primary fast path. */
            if (km & _Py_FB_CSHAPE_KEY_STR) {
                p.key_plan = MJ_CKEY_STR;
            }
            else if (km & _Py_FB_CSHAPE_KEY_INT51) {
                p.key_plan = MJ_CKEY_INT51;
            }
            else if (!is_store && (km & _Py_FB_CSHAPE_KEY_PTR)) {
                p.key_plan = MJ_CKEY_PTR;
            }
            else {
                p.key_plan = MJ_CKEY_NONE;
                return p;
            }
        }
    }

    if (is_store) {
        p.hot_width = MJ_CDICT_W_U8;
        p.emit_u16_sibling = 1;
        p.u16_cold = ((sh->idx_mask & (2u | 4u)) != 0 ||
                      (sh->idx_mask == 0 && p.key_plan == MJ_CKEY_INT51 &&
                       sh->in_loop))
            ? sh->is_cold : 1;
        p.emit_u32_sibling = (sh->idx_mask & 4u) != 0 ? 1 : 0;
        p.u32_cold = 1;
        p.emit_probe1 = 0;
        p.probe1_cold = 1;
        return p;
    }

    int can_probe1 = (p.key_plan != MJ_CKEY_PTR);
    if (p.key_plan == MJ_CKEY_PTR) {
        /* Pointer-hash fast path assumes log2 < 16 (u8/u16 only). */
        if (sh->idx_mask == 4u) {
            p.key_plan = MJ_CKEY_NONE;
            return p;
        }
        p.hot_width = (sh->idx_mask == 2u) ? MJ_CDICT_W_U16 : MJ_CDICT_W_U8;
        p.emit_u16_sibling = (p.hot_width == MJ_CDICT_W_U8) ? 1 : 0;
        p.u16_cold = 1;
        p.emit_u32_sibling = 0;
        p.emit_probe1 = 0;
        p.probe1_cold = 1;
        return p;
    }
    if (sh->idx_mask == 4u) {
        /* Monomorphic u32 (dk_log2_size >= 16): probe u32 directly in .hot. */
        p.hot_width = MJ_CDICT_W_U32;
        p.emit_u16_sibling = 0;
        p.emit_u32_sibling = 0;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = (sh->in_loop && !sh->is_cold && is_get) ? 0 : 1;
    }
    else if (sh->idx_mask == 2u) {
        /* Monomorphic u16 (8 <= dk_log2_size <= 15): probe u16 directly in .hot. */
        p.hot_width = MJ_CDICT_W_U16;
        p.emit_u16_sibling = 0;
        p.emit_u32_sibling = (sh->in_loop && !sh->is_cold) ? 1 : 0;
        p.u32_cold = 1;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = (sh->in_loop && !sh->is_cold && is_get) ? 0 : 1;
    }
    else if (sh->idx_mask == 1u) {
        /* Monomorphic u8 (dk_log2_size <= 7): probe u8 and in-loop probe1 in .hot. */
        p.hot_width = MJ_CDICT_W_U8;
        p.emit_u16_sibling = 1;
        p.u16_cold = 1;
        p.emit_u32_sibling = (sh->in_loop && !sh->is_cold) ? 1 : 0;
        p.u32_cold = 1;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = (sh->in_loop && !sh->is_cold && is_get) ? 0 : 1;
    }
    else if ((sh->idx_mask & 4u) != 0) {
        /* Polymorphic widths including u32: prioritize u32 hot + fallback. */
        p.hot_width = MJ_CDICT_W_U32;
        p.emit_u16_sibling = 0;
        p.emit_u32_sibling = 0;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = (sh->in_loop && !sh->is_cold && is_get) ? 0 : 1;
    }
    else {
        /* Unobserved (0) or polymorphic u8|u16: u8 hot, keep in-loop probe1 hot. */
        p.hot_width = MJ_CDICT_W_U8;
        p.emit_u16_sibling = 1;
        p.u16_cold = (((sh->idx_mask == (1u | 2u)) ||
                       (sh->idx_mask == 0 && p.key_plan == MJ_CKEY_INT51)) &&
                      sh->in_loop && !sh->is_cold && is_get)
            ? 0 : 1;
        p.emit_u32_sibling = (sh->in_loop && !sh->is_cold) ? 1 : 0;
        p.u32_cold = 1;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = (sh->in_loop && !sh->is_cold && is_get) ? 0 : 1;
    }
    return p;
}


MJDictKeyKind
_PyMethodSpecial_DictClassifyKey(const MJBlockEmit *be, _PyJitRef key_ref,
                         PyObject **out_ko, Py_hash_t *out_hash)
{
    *out_ko = NULL;
    *out_hash = -1;
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (key_ref >= ir->nins) {
        return MJ_DKEY_DYNAMIC;
    }
    uint16_t kop = ir->ins[key_ref].op;
    if (kop == _PyJIT_OP_val_FromInlineInt || kop == _PyJIT_OP_val_FromIntScaled) {
        return MJ_DKEY_KNOWN_INT;
    }
    if (kop != _PyJIT_OP_trace_Const || ir->ins[key_ref].rep != _PyJIT_REP_WORD) {
        return MJ_DKEY_DYNAMIC;
    }
    PyValueBorrow kv = { (uintptr_t)ir->ins[key_ref].imm };
    if (PyValue_IsInlineInt(kv)) {
        *out_hash = _PyLong_WordHash(PyValue_InlineInt64(kv));
        return MJ_DKEY_CONST_INT;
    }
    if (!PyValue_IsObject(kv)) {
        return MJ_DKEY_UNSUPPORTED;
    }
    PyObject *ko = PyValue_AsKnownObjectBorrow(kv);
    if (PyUnicode_CheckExact(ko)) {
        *out_ko = ko;
        *out_hash = PyUnstable_Unicode_GET_CACHED_HASH(ko);
        return MJ_DKEY_CONST_STR;
    }
    if (Py_TYPE(ko)->tp_hash == PyObject_GenericHash) {
        *out_ko = ko;
        *out_hash = _Py_HashPointerInline(ko);
        return MJ_DKEY_CONST_PTR;
    }
    return MJ_DKEY_UNSUPPORTED;
}

static inline _PyJitRef
dict_spec_load(MJBlockEmit *be, const MJDictProbeSpec *spec, int slot)
{
    return spec->use_tpl_slots
        ? _PyMethodJit_BeLoadTpl(be, (uint16_t)slot, _PyJIT_REP_WORD)
        : site_load_slot(spec->site, be, slot);
}

enum {
    MJ_DICT_KMODE_STR = 0,
    MJ_DICT_KMODE_INT = 1,
    MJ_DICT_KMODE_PTR = 2,
};

typedef struct {
    MJBlockEmit *be;
    const MJDictProbeSpec *spec;
} MJDictStoreReloadCtx;

static void
mj_dict_store_reload_dkv(void *cb_ctx, _PyJitRef *out_d,
                         _PyJitRef *out_k, _PyJitRef *out_v)
{
    MJDictStoreReloadCtx *rc = (MJDictStoreReloadCtx *)cb_ctx;
    *out_d = dict_spec_load(rc->be, rc->spec, rc->spec->dict_slot);
    *out_k = dict_spec_load(rc->be, rc->spec, rc->spec->key_slot);
    *out_v = dict_spec_load(rc->be, rc->spec, rc->spec->val_slot);
}

_PyJitRef
_PyMethodJit_BeMixHash(MJBlockEmit *be, _PyJitRef hash)
{
    uint8_t rep = be_block(be)->ir->ins[hash].rep;
    _PyJitRef h1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_ShrU, rep, hash,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 17));
    _PyJitRef ht = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Xor, rep, hash, h1);
    _PyJitRef h2 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_ShrU, rep, ht,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 8));
    return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Xor, rep, ht, h2);
}

static inline _PyJitRef
be_dict_bucket_hash(MJBlockEmit *be, int is_general, _PyJitRef hash,
                    Py_hash_t const_hash)
{
    if (!is_general) {
        return hash;
    }
    if (const_hash != -1) {
        return _PyMethodJit_BeConst(
            be, _PyJIT_REP_I64, (int64_t)_PyHash_MixIndex(const_hash));
    }
    return _PyMethodJit_BeMixHash(be, hash);
}

static int32_t
emit_dict_int_probe1_block(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                           int width_log2, uint8_t is_cold);
static int32_t
emit_dict_int_wide_blocks(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                          uint8_t is_cold, int emit_probe1);
static int32_t
emit_dict_str_probe1_block(const MJDictProbeSpec *spec, PyObject *const_ko,
                           Py_hash_t const_hash, int width_log2,
                           uint8_t is_cold);
#ifdef _Py_COMPACT_ASCII_OBJECT
static int32_t
emit_dict_str_const_eq_block(const MJDictProbeSpec *spec, PyObject *const_ko,
                             Py_hash_t const_hash, int width_log2);
#endif

/* Shared width-specialized (u8, u16, or u32) dict probe-0 tail for GET / CONTAINS:
 * loads 1/2/4-byte index via _PyJitIntrinsic_EmitDictLoadIndexWidth
 * (~12 insns, 1 shift, 0 OOB read), verifies key/value, and commits GET/CONTAINS. */
static int
be_emit_dict_probe0_tail(MJBlockEmit *be, const MJDictProbeSpec *spec,
                         _PyJitRef keys, _PyJitRef size, _PyJitRef slot,
                         _PyJitRef key_cmp, int is_general, int width_log2,
                         int32_t empty_bid, int32_t key_mismatch_bid)
{
    int32_t fb = spec->fallback_bid;
    MJIntrinsicSinkCtx dsctx = { .be = be, .fallback_bid = fb };
    _PyJitEmitSink dsink = mj_make_intrinsic_sink(&dsctx);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &dsink, keys, size, slot, width_log2, &idx_bytes, &empty_val, &limit);
    if (empty_bid >= 0) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ix,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, empty_val),
                         empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, ix,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, limit), fb) < 0) {
        return -1;
    }
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &dsink, keys, idx_bytes, ix, is_general, &key_disp, &val_disp);
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(
        be, ep_base, key_disp, is_general ? _PyJIT_REP_WORD : _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, me_key, key_cmp,
                     key_mismatch_bid >= 0 ? key_mismatch_bid : fb) < 0) {
        return -1;
    }
    _PyJitRef me_val = _PyMethodJit_BeLoadAtOff(be, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, me_val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)spec->hit_pslot, me_val);
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = spec->hit_bid;
    return be->m->failed ? -1 : 0;
}

/* Emit the planned probe-1 (or constant-ASCII equality) mismatch target for a
 * single dict index width (0=u8, 1=u16, 2=u32).  Returns fallback_bid when
 * probe-1 is disabled by plan or key_mode, or -1 on allocation failure. */
static int32_t
emit_dict_probe1_for_width(const MJDictProbeSpec *spec, int key_mode,
                           PyObject *const_ko, Py_hash_t const_hash,
                           int width_log2, int emit_probe1,
                           uint8_t probe1_cold)
{
    if (!emit_probe1 || spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    if (key_mode == MJ_DICT_KMODE_INT) {
        return emit_dict_int_probe1_block(spec, const_hash, width_log2,
                                          probe1_cold);
    }
    if (key_mode == MJ_DICT_KMODE_STR) {
        if (const_ko == NULL) {
            return emit_dict_str_probe1_block(spec, const_ko, const_hash,
                                              width_log2, probe1_cold);
        }
#ifdef _Py_COMPACT_ASCII_OBJECT
        if (mj_has_compact_ascii_layout() &&
            PyUnicode_IS_COMPACT_ASCII(const_ko) &&
            PyUnicode_GET_LENGTH(const_ko) >= 1 &&
            PyUnicode_GET_LENGTH(const_ko) <= 16)
        {
            return emit_dict_str_const_eq_block(spec, const_ko, const_hash,
                                                width_log2);
        }
#endif
    }
    return spec->fallback_bid;
}

/* Profile-directed dict probe-0 core for GET, CONTAINS, and STORE.
 * Emits only the planned primary width (u8, u16, or u32) in `be`, plus an
 * optional cold u16 sibling when `plan->hot_width == MJ_CDICT_W_U8` and
 * `plan->emit_u16_sibling` is set.  STORE delegates to shared
 * _PyJitIntrinsic_EmitDictSetItemCfg with `plan->u16_cold`. */
static int
be_emit_dict_probe0_core(MJBlockEmit *be, const MJDictProbeSpec *spec,
                         const MJContainerPlan *plan,
                         _PyJitRef dict_ref, _PyJitRef hash,
                         _PyJitRef key_cmp, _PyJitRef val_ref,
                         int key_mode, PyObject *const_ko, Py_hash_t const_hash,
                         int32_t log2_fail_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "Dict probe0 assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "Dict probe0 assumes 24-byte PyDictKeyEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Dict probe0 assumes DKIX_EMPTY == -1");
    MJMethod *m = spec->site->m;
    uint8_t cur_cold = be_block(be)->is_cold;
    uint8_t u16_cold = cur_cold ? 1 : plan->u16_cold;

    if (spec->op_kind == MJ_DICT_OP_STORE) {
        MJIntrinsicSinkCtx sctx = {
            .be = be,
            .fallback_bid = spec->fallback_bid,
            .next_slot = spec->next_slot,
            .close_inlined = (spec->site->ic != NULL),
        };
        _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
        MJDictStoreReloadCtx rctx = { .be = be, .spec = spec };
        _PyJitDictSetItemCfg dcfg = {
            .key_mode = key_mode,
            .take_kv = spec->take_kv,
            .allow_empty_insert = spec->allow_empty_insert,
            .allow_dict_subclass = spec->allow_dict_subclass,
            .u16_cold = u16_cold,
            .cur_cold = cur_cold,
            .ok_bid = spec->hit_bid,
            .fallback_bid = spec->fallback_bid,
            .log2_fail_bid = log2_fail_bid,
            .const_ko = const_ko,
            .const_hash = const_hash,
            .reload_dkv = mj_dict_store_reload_dkv,
            .cb_ctx = &rctx,
        };
        if (_PyJitIntrinsic_EmitDictSetItemCfg(
                &sink, &dcfg, dict_ref, hash, key_cmp, val_ref) < 0) {
            return -1;
        }
        return m->failed ? -1 : 0;
    }

    int is_general = (key_mode != MJ_DICT_KMODE_STR);
    int32_t fb = spec->fallback_bid;
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, dict_ref);
    _PyJitRef dtp = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (spec->allow_dict_subclass) {
        _PyJitRef tflags = _PyMethodJit_BeLoadFieldCached(
            be, dtp, _PyJIT_FIELD_Type_flags, _PyJIT_REP_I64, -1);
        _PyJitRef is_dsub = be_arith_i64(
            be, _PyJIT_OP_arith_And, tflags,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 (int64_t)Py_TPFLAGS_DICT_SUBCLASS));
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, is_dsub,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fb) < 0) {
            return -1;
        }
    }
    else {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dtp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyDict_Type),
                         fb) < 0) {
            return -1;
        }
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), fb) < 0) {
        return -1;
    }
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        be, keys, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
    int want_kind = is_general ? DICT_KEYS_GENERAL : DICT_KEYS_UNICODE;
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)want_kind),
                     fb) < 0) {
        return -1;
    }

    int primary_w = (int)plan->hot_width;
    if (key_mode == MJ_DICT_KMODE_PTR && primary_w == MJ_CDICT_W_U32) {
        primary_w = MJ_CDICT_W_U8;
    }
    int emit_u16_sib = (primary_w == MJ_CDICT_W_U8 && plan->emit_u16_sibling);
    int32_t u16_bid = log2_fail_bid;
    if (emit_u16_sib) {
        u16_bid = _PyMethodJit_NewBlock(m, -1, u16_cold);
        if (u16_bid < 0) {
            return -1;
        }
    }

    uint8_t p1_primary_cold = cur_cold ? 1 : plan->probe1_cold;
    int32_t p1_primary = emit_dict_probe1_for_width(
        spec, key_mode, const_ko, const_hash, primary_w,
        plan->emit_probe1, p1_primary_cold);
    if (p1_primary < 0) {
        return -1;
    }

    /* Primary hot width guard:
     *   u8  (0): 3 <= log2 <= 7  -> (log2 - 3) <u 5
     *   u16 (1): 8 <= log2 <= 15 -> (log2 - 8) <u 8
     *   u32 (2): 16 <= log2 <= 31 -> (log2 - 16) <u 16 */
    int64_t lo_base = (primary_w == 0) ? 3 : ((primary_w == 1) ? 8 : 16);
    int64_t lo_span = (primary_w == 0) ? 5 : ((primary_w == 1) ? 8 : 16);
    int32_t primary_fail = emit_u16_sib ? u16_bid : log2_fail_bid;
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        be, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_rel = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, log2,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, lo_base));
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, log2_rel,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, lo_span),
                     primary_fail) < 0) {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef bhash = be_dict_bucket_hash(be, is_general, hash, const_hash);
    _PyJitRef slot = be_pow2_mask_slot(be, log2, bhash, &size);
    if (be_emit_dict_probe0_tail(be, spec, keys, size, slot, key_cmp,
                                 is_general, primary_w, spec->empty_bid,
                                 p1_primary) < 0) {
        return -1;
    }

    if (!emit_u16_sib) {
        return m->failed ? -1 : 0;
    }

    int emit_p1_u16 = plan->emit_probe1 &&
                      (!u16_cold || key_mode == MJ_DICT_KMODE_INT);
    int32_t p1_u16 = emit_dict_probe1_for_width(
        spec, key_mode, const_ko, const_hash, 1, emit_p1_u16, u16_cold);
    if (p1_u16 < 0) {
        return -1;
    }

    /* Sibling u16 path: 8 <= dk_log2_size <= 15 (else log2_fail_bid). */
    MJBlockEmit u16;
    _PyMethodJit_BeInit(&u16, m, u16_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef ud = dict_spec_load(&u16, spec, spec->dict_slot);
    _PyJitRef uk = dict_spec_load(&u16, spec, spec->key_slot);
    _PyJitRef udo = _PyMethodJit_BeEmitUnary(&u16, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, ud);
    _PyJitRef ukeys = _PyMethodJit_BeLoadFieldCached(
        &u16, udo, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef ulog2 = _PyMethodJit_BeLoadFieldCached(
        &u16, ukeys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_u16 = be_arith_i64(
        &u16, _PyJIT_OP_arith_Sub, ulog2,
        _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, 8));
    if (be_guard_cmp(&u16, _PyJIT_OP_arith_LtU, log2_u16,
                     _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, 8),
                     log2_fail_bid) < 0) {
        return -1;
    }
    _PyJitRef ukey_cmp = _PyJIT_NO_REF, uhash;
    if (key_mode == MJ_DICT_KMODE_STR) {
        ukey_cmp = (const_ko != NULL)
            ? _PyMethodJit_BeConst(&u16, _PyJIT_REP_PTR, (int64_t)(uintptr_t)const_ko)
            : _PyMethodJit_BeEmitUnary(&u16, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, uk);
        uhash = (const_hash != -1)
            ? _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, (int64_t)const_hash)
            : _PyMethodJit_BeLoadFieldCached(&u16, ukey_cmp,
                                             _PyJIT_FIELD_Unicode_hash,
                                             _PyJIT_REP_I64, -1);
    }
    else if (key_mode == MJ_DICT_KMODE_INT) {
        ukey_cmp = uk;
        uhash = (const_hash != -1)
            ? _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, (int64_t)const_hash)
            : _PyMethodJit_BeEmitUnary(&u16, _PyJIT_OP_val_IntIndex,
                                       _PyJIT_REP_I64, uk);
    }
    else {
        ukey_cmp = uk;
        if (const_hash != -1) {
            uhash = _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, (int64_t)const_hash);
        }
        else {
            _PyJitRef upko = _PyMethodJit_BeEmitUnary(&u16, _PyJIT_OP_val_AsObject,
                                                      _PyJIT_REP_PTR, uk);
            uhash = _PyMethodJit_BeEmitBinop(
                &u16, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, upko,
                _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, 4));
        }
    }
    _PyJitRef usize = _PyJIT_NO_REF;
    _PyJitRef ubhash = be_dict_bucket_hash(&u16, is_general, uhash, const_hash);
    _PyJitRef uslot = be_pow2_mask_slot(&u16, ulog2, ubhash, &usize);
    if (be_emit_dict_probe0_tail(&u16, spec, ukeys, usize, uslot, ukey_cmp,
                                 is_general, 1, spec->empty_bid, p1_u16) < 0) {
        return -1;
    }
    return m->failed ? -1 : 0;
}

static int
be_emit_dict_str_hash(MJBlockEmit *be, _PyJitRef ko, Py_hash_t const_hash,
                      int32_t fallback_bid, _PyJitRef *out_hash)
{
    if (const_hash != -1) {
        *out_hash = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)const_hash);
        return 0;
    }
    _PyJitRef hash = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, hash,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    *out_hash = hash;
    return 0;
}

/* Width-specialized (u8, u16, or u32) probe-1 fallback for inline int51 keys on
 * combined DICT_KEYS_GENERAL tables. Sole predecessor is be_emit_dict_probe0_core
 * or emit_dict_int_wide_blocks after verifying PyDict_Type, ma_values == NULL,
 * DICT_KEYS_GENERAL, exact width width_log2, inline int51 key != -1, and
 * 0 <= ix0 < limit with me_key0 != key. */
static int32_t
emit_dict_int_probe1_block(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                           int width_log2, uint8_t is_cold)
{
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&p1, spec, spec->dict_slot);
    _PyJitRef k = dict_spec_load(&p1, spec, spec->key_slot);
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &p1, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &p1, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    _PyJitRef bhash = be_dict_bucket_hash(&p1, 1, hash, const_hash);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = be_pow2_mask_slot(&p1, log2, bhash, &size);
    MJIntrinsicSinkCtx p1sctx = { .be = &p1, .fallback_bid = fb };
    _PyJitEmitSink p1sink = mj_make_intrinsic_sink(&p1sctx);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix0 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &p1sink, keys, size, slot0, width_log2, &idx_bytes, &empty_val, &limit);
    /* Soundness guard: if ep0->me_hash == hash (e.g. 1.0/True/custom __eq__),
     * defer to C lookup instead of advancing past slot 0. */
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix0, 1, NULL, NULL);
    int64_t hash_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                        (int64_t)offsetof(PyDictKeyEntry, me_hash);
    _PyJitRef me_hash0 = _PyMethodJit_BeLoadAtOff(&p1, ep0, hash_disp, _PyJIT_REP_I64);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_hash0, hash, fb) < 0) {
        return -1;
    }

    /* Probe-1: slot1 = (slot0 * 5 + (hash >> 5) + 1) & (size - 1). */
    _PyJitRef slot1 = be_dict_probe1_slot(&p1, slot0, hash, size);
    _PyJitRef ix1 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &p1sink, keys, size, slot1, width_log2, NULL, NULL, NULL);
    if (spec->empty_bid >= 0) {
        if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ix1,
                         _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, empty_val),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_LtU, ix1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, limit), fb) < 0) {
        return -1;
    }
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep1 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix1, 1, &key_disp, &val_disp);
    _PyJitRef me_key1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, key_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Eq, me_key1, k, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_val1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)spec->hit_pslot, me_val1);
    }
    be_block(&p1)->term = MJ_TERM_JUMP;
    be_block(&p1)->succ[0] = spec->hit_bid;
    return m->failed ? -1 : bid;
}

/* Width-specialized (u8, u16, or u32) probe-1 fallback for exact str keys on
 * combined DICT_KEYS_UNICODE tables (GET / CONTAINS). Sole predecessor is
 * be_emit_dict_probe0_core after verifying dict/subclass, ma_values == NULL,
 * DICT_KEYS_UNICODE, exact width width_log2, exact str key with hash != -1,
 * and 0 <= ix0 < limit with me_key0 != ko. */
static int32_t
emit_dict_str_probe1_block(const MJDictProbeSpec *spec, PyObject *const_ko,
                           Py_hash_t const_hash, int width_log2,
                           uint8_t is_cold)
{
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&p1, spec, spec->dict_slot);
    _PyJitRef ko;
    if (const_ko != NULL) {
        ko = _PyMethodJit_BeConst(&p1, _PyJIT_REP_PTR, (int64_t)(uintptr_t)const_ko);
    }
    else {
        _PyJitRef k = dict_spec_load(&p1, spec, spec->key_slot);
        ko = _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, k);
    }
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &p1, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &p1, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeLoadFieldCached(&p1, ko, _PyJIT_FIELD_Unicode_hash,
                                         _PyJIT_REP_I64, -1);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = be_pow2_mask_slot(&p1, log2, hash, &size);
    MJIntrinsicSinkCtx p1sctx = { .be = &p1, .fallback_bid = fb };
    _PyJitEmitSink p1sink = mj_make_intrinsic_sink(&p1sctx);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix0 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &p1sink, keys, size, slot0, width_log2, &idx_bytes, &empty_val, &limit);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix0, 0, &key_disp, &val_disp);
    _PyJitRef me_key0 = _PyMethodJit_BeLoadAtOff(&p1, ep0, key_disp, _PyJIT_REP_PTR);
    _PyJitRef me_hash0 = _PyMethodJit_BeLoadFieldCached(
        &p1, me_key0, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    int32_t same_hash_bid = fb;
#ifdef _Py_COMPACT_ASCII_OBJECT
    uint16_t eq_tpl = 0;
    int32_t eq_bid = -1;
    int32_t eq4_bid = -1;
    int32_t p1_eq_bid = -1;
    if (const_ko == NULL && mj_has_compact_ascii_layout() &&
        spec->next_slot != NULL &&
        special_try_alloc_tpl(m, spec->next_slot, 2, &eq_tpl))
    {
        /* Keep non-interned string equality at the same hotness as probe-1 so
         * hot dynamic-str dicts with non-interned keys stay in .hot without
         * hot->cold page bounces. */
        eq_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
        eq4_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
        p1_eq_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
        if (eq_bid < 0 || eq4_bid < 0 || p1_eq_bid < 0) {
            return -1;
        }
        same_hash_bid = eq_bid;
        _PyMethodJit_BeStoreTpl(&p1, eq_tpl, ep0);
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)(eq_tpl + 1), me_key0);
    }
#endif
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_hash0, hash, same_hash_bid) < 0) {
        return -1;
    }

    _PyJitRef slot1 = be_dict_probe1_slot(&p1, slot0, hash, size);
    _PyJitRef ix1 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &p1sink, keys, size, slot1, width_log2, NULL, NULL, NULL);
    if (spec->empty_bid >= 0) {
        if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ix1,
                         _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, empty_val),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_LtU, ix1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, limit), fb) < 0) {
        return -1;
    }
    _PyJitRef ep1 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix1, 0, NULL, NULL);
    _PyJitRef me_key1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, key_disp, _PyJIT_REP_PTR);
    int32_t p1_mismatch_bid = fb;
#ifdef _Py_COMPACT_ASCII_OBJECT
    if (p1_eq_bid >= 0) {
        _PyMethodJit_BeStoreTpl(&p1, eq_tpl, ep1);
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)(eq_tpl + 1), me_key1);
        p1_mismatch_bid = p1_eq_bid;
    }
#endif
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Eq, me_key1, ko, p1_mismatch_bid) < 0) {
        return -1;
    }
    _PyJitRef me_val1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_val1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)spec->hit_pslot, me_val1);
    }
    be_block(&p1)->term = MJ_TERM_JUMP;
    be_block(&p1)->succ[0] = spec->hit_bid;

#ifdef _Py_COMPACT_ASCII_OBJECT
    if (eq_bid >= 0) {
        /* Probe-1 hash check feeding the shared compact-ASCII equality block. */
        MJBlockEmit p1eq;
        _PyMethodJit_BeInit(&p1eq, m, p1_eq_bid, spec->site->py_word,
                            spec->phase, NULL);
        _PyJitRef p1_mk = _PyMethodJit_BeLoadTpl(
            &p1eq, (uint16_t)(eq_tpl + 1), _PyJIT_REP_PTR);
        _PyJitRef p1_k = dict_spec_load(&p1eq, spec, spec->key_slot);
        _PyJitRef p1_ko = _PyMethodJit_BeEmitUnary(
            &p1eq, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, p1_k);
        _PyJitRef p1_mh = _PyMethodJit_BeLoadFieldCached(
            &p1eq, p1_mk, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
        _PyJitRef p1_kh = (const_hash != -1)
            ? _PyMethodJit_BeConst(&p1eq, _PyJIT_REP_I64, (int64_t)const_hash)
            : _PyMethodJit_BeLoadFieldCached(&p1eq, p1_ko,
                                             _PyJIT_FIELD_Unicode_hash,
                                             _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&p1eq, _PyJIT_OP_arith_Eq, p1_mh, p1_kh, fb) < 0) {
            return -1;
        }
        be_block(&p1eq)->term = MJ_TERM_JUMP;
        be_block(&p1eq)->succ[0] = eq_bid;

        /* Same 64-bit hash, distinct exact-str pointers: inline compact-ASCII
         * overlapping word equality for 4..7 bytes (two 32-bit loads) and
         * 8..16 bytes (two 64-bit loads) with zero OOB reads to hit without C
         * lookup/memcmp on non-interned keys (graphs/YAML/JSON/SQL/URLs). */
        MJBlockEmit eq;
        _PyMethodJit_BeInit(&eq, m, eq_bid, spec->site->py_word, spec->phase, NULL);
        _PyJitRef e_ep = _PyMethodJit_BeLoadTpl(&eq, eq_tpl, _PyJIT_REP_PTR);
        _PyJitRef e_mk = _PyMethodJit_BeLoadTpl(&eq, (uint16_t)(eq_tpl + 1), _PyJIT_REP_PTR);
        _PyJitRef ek = dict_spec_load(&eq, spec, spec->key_slot);
        _PyJitRef eko = _PyMethodJit_BeEmitUnary(&eq, _PyJIT_OP_val_AsObject,
                                                 _PyJIT_REP_PTR, ek);
        _PyJitRef f0 = _PyMethodJit_BeLoadFieldCached(
            &eq, e_mk, _PyJIT_FIELD_Unicode_flags, _PyJIT_REP_I64, -1);
        _PyJitRef f1 = _PyMethodJit_BeLoadFieldCached(
            &eq, eko, _PyJIT_FIELD_Unicode_flags, _PyJIT_REP_I64, -1);
        _PyJitRef fboth = be_arith_i64(&eq, _PyJIT_OP_arith_And, f0, f1);
        _PyJitRef mask = _PyMethodJit_BeConst(
            &eq, _PyJIT_REP_I64, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
        _PyJitRef masked = be_arith_i64(&eq, _PyJIT_OP_arith_And, fboth, mask);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, masked, mask, fb) < 0) {
            return -1;
        }
        _PyJitRef len0 = _PyMethodJit_BeLoadFieldCached(
            &eq, e_mk, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
        _PyJitRef len1 = _PyMethodJit_BeLoadFieldCached(
            &eq, eko, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, len0, len1, fb) < 0) {
            return -1;
        }
        _PyJitRef tail = be_arith_i64(
            &eq, _PyJIT_OP_arith_Sub, len0,
            _PyMethodJit_BeConst(&eq, _PyJIT_REP_I64, 8));
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_LtU, tail,
                         _PyMethodJit_BeConst(&eq, _PyJIT_REP_I64, 9),
                         eq4_bid) < 0) {
            return -1;
        }
        int64_t data_off = (int64_t)sizeof(PyASCIIObject);
        _PyJitRef a0 = _PyMethodJit_BeLoadAtOff(&eq, e_mk, data_off, _PyJIT_REP_I64);
        _PyJitRef b0 = _PyMethodJit_BeLoadAtOff(&eq, eko, data_off, _PyJIT_REP_I64);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, a0, b0, fb) < 0) {
            return -1;
        }
        _PyJitRef p0 = _PyMethodJit_BeEmitBinop(
            &eq, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, e_mk, tail);
        _PyJitRef p1p = _PyMethodJit_BeEmitBinop(
            &eq, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, eko, tail);
        _PyJitRef a1 = _PyMethodJit_BeLoadAtOff(&eq, p0, data_off, _PyJIT_REP_I64);
        _PyJitRef b1 = _PyMethodJit_BeLoadAtOff(&eq, p1p, data_off, _PyJIT_REP_I64);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, a1, b1, fb) < 0) {
            return -1;
        }
        _PyJitRef ev = _PyMethodJit_BeLoadAtOff(&eq, e_ep, val_disp, _PyJIT_REP_WORD);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Ne, ev,
                         _PyMethodJit_BeConst(&eq, _PyJIT_REP_WORD, 0), fb) < 0) {
            return -1;
        }
        if (spec->op_kind == MJ_DICT_OP_GET) {
            _PyMethodJit_BeStoreTpl(&eq, (uint16_t)spec->hit_pslot, ev);
        }
        be_block(&eq)->term = MJ_TERM_JUMP;
        be_block(&eq)->succ[0] = spec->hit_bid;

        /* 4..7-byte compact-ASCII equality via two overlapping 32-bit loads.
         * Sole predecessor is eq_bid after verifying both strings are compact
         * ASCII with equal length outside 8..16. */
        MJBlockEmit eq4;
        _PyMethodJit_BeInit(&eq4, m, eq4_bid, spec->site->py_word,
                            spec->phase, NULL);
        _PyJitRef e4_ep = _PyMethodJit_BeLoadTpl(&eq4, eq_tpl, _PyJIT_REP_PTR);
        _PyJitRef e4_mk = _PyMethodJit_BeLoadTpl(
            &eq4, (uint16_t)(eq_tpl + 1), _PyJIT_REP_PTR);
        _PyJitRef e4_k = dict_spec_load(&eq4, spec, spec->key_slot);
        _PyJitRef e4_ko = _PyMethodJit_BeEmitUnary(
            &eq4, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, e4_k);
        _PyJitRef e4_len = _PyMethodJit_BeLoadFieldCached(
            &eq4, e4_mk, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
        _PyJitRef tail4 = be_arith_i64(
            &eq4, _PyJIT_OP_arith_Sub, e4_len,
            _PyMethodJit_BeConst(&eq4, _PyJIT_REP_I64, 4));
        if (be_guard_cmp(&eq4, _PyJIT_OP_arith_LtU, tail4,
                         _PyMethodJit_BeConst(&eq4, _PyJIT_REP_I64, 4), fb) < 0) {
            return -1;
        }
        _PyJitRef w0 = _PyMethodJit_BeLoadU32At(&eq4, e4_mk, data_off);
        _PyJitRef z0 = _PyMethodJit_BeLoadU32At(&eq4, e4_ko, data_off);
        if (be_guard_cmp(&eq4, _PyJIT_OP_arith_Eq, w0, z0, fb) < 0) {
            return -1;
        }
        _PyJitRef q0 = _PyMethodJit_BeEmitBinop(
            &eq4, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, e4_mk, tail4);
        _PyJitRef q1 = _PyMethodJit_BeEmitBinop(
            &eq4, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, e4_ko, tail4);
        _PyJitRef w1 = _PyMethodJit_BeLoadU32At(&eq4, q0, data_off);
        _PyJitRef z1 = _PyMethodJit_BeLoadU32At(&eq4, q1, data_off);
        if (be_guard_cmp(&eq4, _PyJIT_OP_arith_Eq, w1, z1, fb) < 0) {
            return -1;
        }
        _PyJitRef ev4 = _PyMethodJit_BeLoadAtOff(&eq4, e4_ep, val_disp, _PyJIT_REP_WORD);
        if (be_guard_cmp(&eq4, _PyJIT_OP_arith_Ne, ev4,
                         _PyMethodJit_BeConst(&eq4, _PyJIT_REP_WORD, 0), fb) < 0) {
            return -1;
        }
        if (spec->op_kind == MJ_DICT_OP_GET) {
            _PyMethodJit_BeStoreTpl(&eq4, (uint16_t)spec->hit_pslot, ev4);
        }
        be_block(&eq4)->term = MJ_TERM_JUMP;
        be_block(&eq4)->succ[0] = spec->hit_bid;
    }
#endif
    return m->failed ? -1 : bid;
}

#ifdef _Py_COMPACT_ASCII_OBJECT
/* Compact cold block for constant 1..16-byte compact-ASCII dict lookups when
 * probe-0 finds a non-identical string key (e.g., YAML/JSON/msgspec-decoded
 * records): checks compact-ASCII flag, length, and 1-2 immediate word compares
 * to hit directly without a C lookup or memcmp. */
static int32_t
emit_dict_str_const_eq_block(const MJDictProbeSpec *spec, PyObject *const_ko,
                             Py_hash_t const_hash, int width_log2)
{
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit eq;
    _PyMethodJit_BeInit(&eq, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&eq, spec, spec->dict_slot);
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&eq, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &eq, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &eq, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&eq, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeLoadFieldCached(
              &eq,
              _PyMethodJit_BeConst(&eq, _PyJIT_REP_PTR,
                                   (int64_t)(uintptr_t)const_ko),
              _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = be_pow2_mask_slot(&eq, log2, hash, &size);
    MJIntrinsicSinkCtx sctx = { .be = &eq, .fallback_bid = fb };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix0 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &sink, keys, size, slot0, width_log2, &idx_bytes, &empty_val, &limit);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        &sink, keys, idx_bytes, ix0, 0, &key_disp, &val_disp);
    _PyJitRef me_key0 = _PyMethodJit_BeLoadAtOff(&eq, ep0, key_disp, _PyJIT_REP_PTR);
    _PyJitRef f0 = _PyMethodJit_BeLoadFieldCached(
        &eq, me_key0, _PyJIT_FIELD_Unicode_flags, _PyJIT_REP_I64, -1);
    _PyJitRef mask = _PyMethodJit_BeConst(
        &eq, _PyJIT_REP_I64, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    _PyJitRef masked = be_arith_i64(&eq, _PyJIT_OP_arith_And, f0, mask);
    if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, masked, mask, fb) < 0) {
        return -1;
    }
    Py_ssize_t clen = PyUnicode_GET_LENGTH(const_ko);
    _PyJitRef len0 = _PyMethodJit_BeLoadFieldCached(
        &eq, me_key0, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, len0,
                     _PyMethodJit_BeConst(&eq, _PyJIT_REP_I64, (int64_t)clen),
                     fb) < 0) {
        return -1;
    }
    const uint8_t *cdata = (const uint8_t *)PyUnicode_1BYTE_DATA(const_ko);
    _PyJitRef ok = _PyJitIntrinsic_EmitAsciiBytesEq(
        &sink, me_key0, (int64_t)sizeof(PyASCIIObject), cdata, clen);
    if (_PyMethodJit_BeEmitGuard(&eq, ok, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val0 = _PyMethodJit_BeLoadAtOff(&eq, ep0, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&eq, _PyJIT_OP_arith_Ne, me_val0,
                     _PyMethodJit_BeConst(&eq, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&eq, (uint16_t)spec->hit_pslot, me_val0);
    }
    be_block(&eq)->term = MJ_TERM_JUMP;
    be_block(&eq)->succ[0] = spec->hit_bid;
    return m->failed ? -1 : bid;
}
#endif

/* Out-of-line 32-bit index (16 <= log2 <= 31) string-key dict probe block.
 * Sole predecessor is the unified u8/u16 hot block after verifying
 * PyDict_Type, watcher mask (for STORE), ma_values == NULL,
 * DICT_KEYS_UNICODE, exact str key, hash != -1, and failing 3 <= log2 <= 15. */
static int32_t
emit_dict_str_wide_blocks(const MJDictProbeSpec *spec,
                          PyObject *const_ko, Py_hash_t const_hash)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "Wide str dict probe assumes 16-byte PyDictUnicodeEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Wide str dict probe assumes DKIX_EMPTY == -1");
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&wbe, spec, spec->dict_slot);
    _PyJitRef ko;
    if (const_ko != NULL) {
        ko = _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)const_ko);
    }
    else {
        _PyJitRef k = dict_spec_load(&wbe, spec, spec->key_slot);
        ko = _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, k);
    }
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &wbe, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &wbe, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_u32 = be_arith_i64(
        &wbe, _PyJIT_OP_arith_Sub, log2,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 16));
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, log2_u32,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 16), fb) < 0) {
        return -1;
    }
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeLoadFieldCached(&wbe, ko, _PyJIT_FIELD_Unicode_hash,
                                         _PyJIT_REP_I64, -1);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(&wbe, log2, hash, &size);
    _PyJitRef ix_ptr = be_ptr_at_indexed_off(&wbe, keys, slot, 2, 0);
    _PyJitRef ix = _PyMethodJit_BeLoadU32At(
        &wbe, ix_ptr, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    if (spec->empty_bid >= 0) {
        if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Ne, ix,
                         _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 0xFFFFFFFFLL),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, ix, size, fb) < 0) {
        return -1;
    }
    _PyJitRef idx_bytes = be_arith_i64(
        &wbe, _PyJIT_OP_arith_Shl, size,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 2));
    MJIntrinsicSinkCtx wsctx = { .be = &wbe, .fallback_bid = fb };
    _PyJitEmitSink wsink = mj_make_intrinsic_sink(&wsctx);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &wsink, keys, idx_bytes, ix, 0, &key_disp, &val_disp);
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(&wbe, ep_base, key_disp, _PyJIT_REP_PTR);
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, me_key, ko, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val = _PyMethodJit_BeLoadAtOff(&wbe, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Ne, me_val,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&wbe, (uint16_t)spec->hit_pslot, me_val);
    }
    else if (spec->op_kind == MJ_DICT_OP_STORE) {
        _PyJitRef v = site_load_slot(spec->site, &wbe, spec->val_slot);
        _PyJitRef nv = _PyMethodJit_BeDup(&wbe, v);
        _PyMethodJit_BeStoreOwnedAtOff(&wbe, ep_base, val_disp, nv);
        _PyMethodJit_BeCloseEx(&wbe, me_val, spec->site->ic != NULL);
    }
    be_block(&wbe)->term = MJ_TERM_JUMP;
    be_block(&wbe)->succ[0] = spec->hit_bid;
    return m->failed ? -1 : bid;
}

/* Out-of-line 32-bit index (16 <= log2 <= 31) integer-key dict probe block
 * for GET / CONTAINS / dict.get (stores are handled directly inside
 * _PyJitIntrinsic_EmitDictSetItemCfg). Sole predecessor is the u16 block of
 * be_emit_dict_probe0_core after verifying PyDict_Type/subclass, ma_values == NULL,
 * DICT_KEYS_GENERAL, inline int51 key != -1, and failing 3 <= log2 <= 15. */
static int32_t
emit_dict_int_wide_blocks(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                          uint8_t is_cold, int emit_probe1)
{
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "Wide int dict probe assumes 24-byte PyDictKeyEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Wide int dict probe assumes DKIX_EMPTY == -1");
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (bid < 0) {
        return -1;
    }
    int32_t p1_u32 = fb;
    if (emit_probe1) {
        p1_u32 = emit_dict_int_probe1_block(spec, const_hash, 2, 1);
        if (p1_u32 < 0) {
            return -1;
        }
    }
    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&wbe, spec, spec->dict_slot);
    _PyJitRef k = dict_spec_load(&wbe, spec, spec->key_slot);
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &wbe, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &wbe, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_u32 = be_arith_i64(
        &wbe, _PyJIT_OP_arith_Sub, log2,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 16));
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, log2_u32,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 16), fb) < 0) {
        return -1;
    }
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    _PyJitRef bhash = be_dict_bucket_hash(&wbe, 1, hash, const_hash);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(&wbe, log2, bhash, &size);
    if (be_emit_dict_probe0_tail(&wbe, spec, keys, size, slot, k,
                                 1, 2, spec->empty_bid, p1_u32) < 0) {
        return -1;
    }
    return m->failed ? -1 : bid;
}

static inline MJContainerOpKind
dict_op_to_container_op(MJDictOpKind op_kind)
{
    if (op_kind == MJ_DICT_OP_CONTAINS) {
        return MJ_COP_DICT_CONTAINS;
    }
    if (op_kind == MJ_DICT_OP_STORE) {
        return MJ_COP_DICT_STORE;
    }
    return MJ_COP_DICT_GET;
}

int
_PyMethodSpecial_EmitDictProbe0(MJBlockEmit *be, const MJDictProbeSpec *spec,
                          _PyJitRef dict_ref, _PyJitRef key_ref,
                          _PyJitRef val_ref, MJDictKeyKind kkind,
                          PyObject *const_ko, Py_hash_t const_hash)
{
    MJMethod *m = spec->site->m;
    int allow_empty = (spec->op_kind == MJ_DICT_OP_STORE && spec->allow_empty_insert);
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        spec->site, spec->fb, be_block(be)->is_cold,
        dict_op_to_container_op(spec->op_kind));
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, kkind);

    if (plan.key_plan == MJ_CKEY_NONE) {
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = spec->fallback_bid;
        return m->failed ? -1 : 0;
    }

    if (kkind == MJ_DKEY_CONST_STR) {
        int32_t log2_fail = spec->fallback_bid;
        if (!allow_empty && plan.emit_u32_sibling) {
            log2_fail = emit_dict_str_wide_blocks(spec, const_ko, const_hash);
            if (log2_fail < 0) {
                return -1;
            }
        }
        _PyJitRef ko = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)const_ko);
        _PyJitRef hash = _PyJIT_NO_REF;
        if (be_emit_dict_str_hash(be, ko, const_hash, spec->fallback_bid, &hash) < 0) {
            return -1;
        }
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, hash, ko, val_ref,
            MJ_DICT_KMODE_STR, const_ko, const_hash, log2_fail);
    }
    if (kkind == MJ_DKEY_CONST_INT || kkind == MJ_DKEY_CONST_PTR) {
        int kmode = (kkind == MJ_DKEY_CONST_INT)
            ? MJ_DICT_KMODE_INT : MJ_DICT_KMODE_PTR;
        int32_t log2_fail = spec->fallback_bid;
        if (kkind == MJ_DKEY_CONST_INT && spec->op_kind != MJ_DICT_OP_STORE &&
            plan.emit_u32_sibling)
        {
            log2_fail = emit_dict_int_wide_blocks(
                spec, const_hash, plan.u32_cold, plan.emit_probe1);
            if (log2_fail < 0) {
                return -1;
            }
        }
        _PyJitRef hash = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)const_hash);
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, hash, key_ref, val_ref,
            kmode, NULL, const_hash, log2_fail);
    }
    if (kkind == MJ_DKEY_KNOWN_INT) {
        int32_t log2_fail = spec->fallback_bid;
        if (spec->op_kind != MJ_DICT_OP_STORE && plan.emit_u32_sibling) {
            log2_fail = emit_dict_int_wide_blocks(
                spec, -1, plan.u32_cold, plan.emit_probe1);
            if (log2_fail < 0) {
                return -1;
            }
        }
        _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, key_ref);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ihash,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                         spec->fallback_bid) < 0) {
            return -1;
        }
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, ihash, key_ref, val_ref,
            MJ_DICT_KMODE_INT, NULL, -1, log2_fail);
    }

    /* Dynamic key: emit only the planned key variant(s) and index width(s). */
    if (plan.key_plan == MJ_CKEY_INT51) {
        int32_t int_wide = spec->fallback_bid;
        if (spec->op_kind != MJ_DICT_OP_STORE && plan.emit_u32_sibling) {
            int_wide = emit_dict_int_wide_blocks(
                spec, -1, plan.u32_cold, plan.emit_probe1);
            if (int_wide < 0) {
                return -1;
            }
        }
        _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, key_ref, key_ref);
        if (_PyMethodJit_BeEmitGuard(be, is_int, spec->fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, key_ref);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ihash,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                         spec->fallback_bid) < 0) {
            return -1;
        }
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, ihash, key_ref, val_ref,
            MJ_DICT_KMODE_INT, NULL, -1, int_wide);
    }

    if (plan.key_plan == MJ_CKEY_PTR) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, key_ref);
        if (_PyMethodJit_BeEmitGuard(be, is_obj, spec->fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef pko = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                                 _PyJIT_REP_PTR, key_ref);
        _PyJitRef pktp = _PyMethodJit_BeLoadFieldCached(
            be, pko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef phfn = _PyMethodJit_BeLoadFieldCached(
            be, pktp, _PyJIT_FIELD_Type_hash, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, phfn,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)PyObject_GenericHash),
                         spec->fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef phash = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, pko,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 4));
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, phash, key_ref, _PyJIT_NO_REF,
            MJ_DICT_KMODE_PTR, NULL, -1, spec->fallback_bid);
    }

    int emit_int_branch = (plan.key_plan == MJ_CKEY_POLY_STR_INT);
    int emit_ptr_branch = (emit_int_branch && plan.emit_ptr_cold &&
                           spec->op_kind != MJ_DICT_OP_STORE);
    int32_t str_wide = spec->fallback_bid;
    if (!allow_empty && plan.emit_u32_sibling) {
        str_wide = emit_dict_str_wide_blocks(spec, NULL, -1);
        if (str_wide < 0) {
            return -1;
        }
    }
    int32_t int_bid = spec->fallback_bid;
    if (emit_int_branch) {
        int_bid = _PyMethodJit_NewBlock(m, -1, plan.secondary_cold);
        if (int_bid < 0) {
            return -1;
        }
    }
    int32_t ptr_bid = spec->fallback_bid;
    if (emit_ptr_branch) {
        ptr_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (ptr_bid < 0) {
            return -1;
        }
    }

    /* Hot block: exact str -> DICT_KEYS_UNICODE with planned width. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, key_ref);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, int_bid) < 0) {
        return -1;
    }
    _PyJitRef ko = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, key_ref);
    _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     ptr_bid) < 0) {
        return -1;
    }
    _PyJitRef shash = _PyJIT_NO_REF;
    if (be_emit_dict_str_hash(be, ko, -1, spec->fallback_bid, &shash) < 0 ||
        be_emit_dict_probe0_core(be, spec, &plan, dict_ref, shash, ko, val_ref,
                                 MJ_DICT_KMODE_STR, NULL, -1, str_wide) < 0) {
        return -1;
    }

    if (!emit_int_branch) {
        return m->failed ? -1 : 0;
    }

    /* Secondary cold int51 block (polymorphic/unobserved only). */
    MJContainerPlan cold_plan = plan;
    cold_plan.u16_cold = 1;
    cold_plan.u32_cold = 1;
    cold_plan.probe1_cold = 1;
    int32_t int_wide = spec->fallback_bid;
    if (spec->op_kind != MJ_DICT_OP_STORE && cold_plan.emit_u32_sibling) {
        int_wide = emit_dict_int_wide_blocks(spec, -1, 1, 0);
        if (int_wide < 0) {
            return -1;
        }
    }
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, int_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef id = dict_spec_load(&ibe, spec, spec->dict_slot);
    _PyJitRef ik = dict_spec_load(&ibe, spec, spec->key_slot);
    _PyJitRef iv_val = spec->val_slot >= 0
        ? dict_spec_load(&ibe, spec, spec->val_slot) : _PyJIT_NO_REF;
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, ik, ik);
    if (_PyMethodJit_BeEmitGuard(&ibe, is_int, spec->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, ik);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Ne, ihash,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1),
                     spec->fallback_bid) < 0 ||
        be_emit_dict_probe0_core(&ibe, spec, &cold_plan, id, ihash, ik, iv_val,
                                 MJ_DICT_KMODE_INT, NULL, -1, int_wide) < 0) {
        return -1;
    }

    if (!emit_ptr_branch) {
        return m->failed ? -1 : 0;
    }

    /* Cold pointer-hashed object block (unobserved loops only). */
    MJContainerPlan ptr_plan = cold_plan;
    ptr_plan.hot_width = MJ_CDICT_W_U8;
    ptr_plan.emit_u16_sibling = 1;
    ptr_plan.emit_u32_sibling = 0;
    ptr_plan.emit_probe1 = 0;
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ptr_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef pd = dict_spec_load(&pbe, spec, spec->dict_slot);
    _PyJitRef pk = dict_spec_load(&pbe, spec, spec->key_slot);
    _PyJitRef pko = _PyMethodJit_BeEmitUnary(&pbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, pk);
    _PyJitRef pktp = _PyMethodJit_BeLoadFieldCached(
        &pbe, pko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef phfn = _PyMethodJit_BeLoadFieldCached(
        &pbe, pktp, _PyJIT_FIELD_Type_hash, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, phfn,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)PyObject_GenericHash),
                     spec->fallback_bid) < 0) {
        return -1;
    }
    /* For 8-byte aligned pointers, _Py_HashPointerInline(p) & ((1<<log2)-1)
     * equals ((intptr_t)p >> 4) & ((1<<log2)-1) for all log2 < 16. */
    _PyJitRef phash = _PyMethodJit_BeEmitBinop(
        &pbe, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, pko,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 4));
    return be_emit_dict_probe0_core(&pbe, spec, &ptr_plan, pd, phash, pk,
                                    _PyJIT_NO_REF, MJ_DICT_KMODE_PTR,
                                    NULL, -1, spec->fallback_bid);
}

static int
dict_fb_wants_subclass(const _PyFbHeader *fh)
{
    if (fh == NULL || fh->kind != FB_BINARY) {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 ||
        fb->lhs_version == PyDict_Type.tp_version_tag)
    {
        return 0;
    }
    PyTypeObject *tp = _PyType_LookupByVersion(fb->lhs_version);
    return tp != NULL && (tp->tp_flags & Py_TPFLAGS_DICT_SUBCLASS) != 0;
}

int
_PyMethodLower_TryInlineDictFirstProbe(const MJInlineSite *site, uint16_t *next_slot,
                            MJBlockEmit *be,
                            const _PyJitRef *args, const _PyFbHeader *fh,
                            int32_t hit_bid, int16_t hit_pslot,
                            int32_t absent_bid)
{
    MJMethod *m = site->m;
    if (hit_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (dict_slot < 0 || key_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_GET);
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictFirstProbe;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictFirstProbe);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = hit_bid;
    fb_blk->succ[1] = absent_bid;
    fb_blk->u.cases.payload_slot[0] = hit_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    int32_t empty_bid = absent_bid;
    if (site->ic == NULL && !be_block(be)->is_cold) {
        const MJTryHandlerInfo *th = _PyMethodJit_FindTryHandler(
            m, site->py_word, PyExc_KeyError);
        if (th != NULL) {
            empty_bid = _PyMethodJit_EmitTryElideBlock(
                m, site->py_word, be->frame_phase, th, absent_bid);
            if (empty_bid < 0) {
                return -1;
            }
        }
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = hit_bid,
        .hit_pslot = hit_pslot,
        .empty_bid = empty_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .allow_dict_subclass = (empty_bid == absent_bid &&
                                dict_fb_wants_subclass(fh)) ? 1 : 0,
        .fb = fh,
        .next_slot = next_slot,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline exact-dict lookup for GetItem.Generic (obj.Subscript) inside a pure
 * `try: d[k] except KeyError:` region so miss-heavy dict sites that deoptimized
 * from GetItem.Dict still elide KeyError allocation and unwinding. */
int
_PyMethodLower_TryInlineDictSubscriptTry(const MJInlineSite *site, MJBlockEmit *be,
                              const _PyJitRef *args, const _PyFbHeader *fh,
                              int32_t ok_bid, int16_t ok_pslot,
                              int32_t err_bid)
{
    MJMethod *m = site->m;
    if (site->ic != NULL || be_block(be)->is_cold || ok_pslot < 0 ||
        fh == NULL || fh->kind != FB_BINARY ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 20)
    {
        return 0;
    }
    const MJTryHandlerInfo *th = _PyMethodJit_FindTryHandler(
        m, site->py_word, PyExc_KeyError);
    if (th == NULL) {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 ||
        _PyType_LookupByVersion(fb->lhs_version) != &PyDict_Type) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (dict_slot < 0 || key_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(
        be, args[1], &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_GET);
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_Subscript;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_Subscript);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    int32_t elide_bid = _PyMethodJit_EmitTryElideBlock(
        m, site->py_word, be->frame_phase, th, fallback_bid);
    if (elide_bid < 0) {
        return -1;
    }

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dobj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, dobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyDict_Type),
                     fallback_bid) < 0) {
        return -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = ok_bid,
        .hit_pslot = ok_pslot,
        .empty_bid = elide_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .fb = fh,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                        kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

int
_PyMethodLower_TryInlineDictContains(const MJInlineSite *site, MJBlockEmit *be,
                         const _PyJitRef *args, const _PyFbHeader *fh,
                         int32_t yes_bid, int32_t no_bid,
                         int32_t err_bid)
{
    MJMethod *m = site->m;
    if (be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int item_slot = site_find_src_slot(site, 0);
    int dict_slot = site_find_src_slot(site, 1);
    if (item_slot < 0 || dict_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_CONTAINS);
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictContains;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 3;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictContains);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, item_slot);
    fb_blk->succ[0] = yes_bid;
    fb_blk->succ[1] = no_bid;
    fb_blk->succ[2] = err_bid;
    for (int ci = 0; ci < 3; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_CONTAINS,
        .dict_slot = dict_slot,
        .key_slot = item_slot,
        .val_slot = -1,
        .hit_bid = yes_bid,
        .hit_pslot = -1,
        .empty_bid = no_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .fb = fh,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

#ifdef _Py_NO_GC_HEAD
static int
dict_store_val_is_const_non_gc(const MJBlockEmit *be, _PyJitRef val_ref)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (val_ref >= ir->nins || ir->ins[val_ref].op != _PyJIT_OP_trace_Const ||
        ir->ins[val_ref].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    PyValueBorrow v = { (uintptr_t)ir->ins[val_ref].imm };
    if (!PyValue_IsObject(v)) {
        return 1;
    }
    PyObject *vo = PyValue_AsKnownObjectBorrow(v);
    return (vo->ob_flags & _Py_OBJ_HAVE_GC) == 0;
}

static int
be_guard_obj_flag_bits(MJBlockEmit *be, _PyJitRef obj_val, uint16_t field,
                       int64_t mask, uint16_t cmp_op, int32_t fail_bid)
{
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_val);
    return _PyMethodSpecial_GuardObjFlagBits(
        be, obj, field, mask, cmp_op, fail_bid);
}
#endif

static inline _PyJitRef
dict_store_reload_slot(const MJDictProbeSpec *spec, MJBlockEmit *be, int16_t slot)
{
    return spec->use_tpl_slots
        ? _PyMethodJit_BeLoadTpl(be, (uint16_t)slot, _PyJIT_REP_WORD)
        : site_load_slot(spec->site, be, slot);
}

static int
be_emit_dict_store_with_gc_guard(MJBlockEmit *be, const MJDictProbeSpec *spec,
                                 _PyJitRef dict_ref, _PyJitRef key_ref,
                                 _PyJitRef val_ref, MJDictKeyKind kkind,
                                 PyObject *const_ko, Py_hash_t const_hash)
{
    MJMethod *m = spec->site->m;
#ifdef _Py_NO_GC_HEAD
    if (!dict_store_val_is_const_non_gc(be, val_ref)) {
        /* Soundness guard for primitive-only dict GC untracking:
         * if val is a heap object and dict is untracked, check whether val
         * carries _Py_OBJ_HAVE_GC in a cold block and bail to C fallback
         * (which re-tracks dict) before mutating me_value. Primitive values
         * (int51/float/bool/None) skip all memory loads and stay inline. */
        int32_t probe_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t untracked_chk_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (probe_bid < 0 || untracked_chk_bid < 0) {
            return -1;
        }
        _PyJitRef val_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, val_ref);
        if (_PyMethodJit_BeEmitGuard(be, val_is_obj, probe_bid) < 0) {
            return -1;
        }
        if (be_guard_obj_flag_bits(be, dict_ref,
                                   _PyJIT_FIELD_Object_gc_bits,
                                   (int64_t)_PyGC_BITS_TRACKED,
                                   _PyJIT_OP_arith_Ne, untracked_chk_bid) < 0) {
            return -1;
        }
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = probe_bid;

        MJBlockEmit ube;
        _PyMethodJit_BeInit(&ube, m, untracked_chk_bid, spec->site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef uv = dict_store_reload_slot(spec, &ube, spec->val_slot);
        if (be_guard_obj_flag_bits(&ube, uv,
                                   _PyJIT_FIELD_Object_ob_flags,
                                   (int64_t)_Py_OBJ_HAVE_GC,
                                   _PyJIT_OP_arith_Eq, spec->fallback_bid) < 0) {
            return -1;
        }
        be_block(&ube)->term = MJ_TERM_JUMP;
        be_block(&ube)->succ[0] = probe_bid;

        MJBlockEmit pbe;
        _PyMethodJit_BeInit(&pbe, m, probe_bid, spec->site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef pd = dict_store_reload_slot(spec, &pbe, spec->dict_slot);
        _PyJitRef pk = dict_store_reload_slot(spec, &pbe, spec->key_slot);
        _PyJitRef pv = dict_store_reload_slot(spec, &pbe, spec->val_slot);
        if (_PyMethodSpecial_EmitDictProbe0(&pbe, spec, pd, pk, pv,
                                            kkind, const_ko, const_hash) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
#endif
    if (_PyMethodSpecial_EmitDictProbe0(be, spec, dict_ref, key_ref, val_ref,
                                        kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

int
_PyMethodLower_TryInlineDictStore(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      const _PyFbHeader *fh,
                      int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    int val_slot = site_find_src_slot(site, 2);
    if (dict_slot < 0 || key_slot < 0 || val_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_STORE);
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictStore;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictStore);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, val_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_STORE,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = val_slot,
        .hit_bid = ok_bid,
        .hit_pslot = -1,
        .empty_bid = -1,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .use_tpl_slots = 0,
        .take_kv = 0,
        .allow_empty_insert = (kkind != MJ_DKEY_CONST_PTR),
        .allow_dict_subclass = dict_fb_wants_subclass(fh) ? 1 : 0,
        .fb = fh,
        .next_slot = next_slot,
    };
    return be_emit_dict_store_with_gc_guard(
        be, &spec, args[0], args[1], args[2], kkind, const_ko, const_hash);
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
/* Inline obj.DictPut (AddEntry.Put for dict comprehensions `{k: v for ...}`):
 * key and value are already owned (taken by own.Take), so empty-slot insert
 * moves them straight into dk_entries with zero dup/close overhead. */
int
_PyMethodLower_TryInlineDictPut(const MJInlineSite *site, uint16_t *next_slot,
                    MJBlockEmit *be, const _PyJitRef *args,
                    int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || be_block(be)->is_cold ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED || kkind == MJ_DKEY_CONST_PTR) {
        return 0;
    }
    uint16_t tpl_base = 0;
    if (!special_try_alloc_tpl(m, next_slot, 3, &tpl_base)) {
        return 0;
    }
    int16_t dict_tpl = (int16_t)tpl_base;
    int16_t key_tpl = (int16_t)(tpl_base + 1u);
    int16_t val_tpl = (int16_t)(tpl_base + 2u);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)dict_tpl, args[0]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, args[1]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)val_tpl, args[2]);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictPut;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictPut);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)dict_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[2] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)val_tpl, _PyJIT_REP_WORD);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_STORE,
        .dict_slot = dict_tpl,
        .key_slot = key_tpl,
        .val_slot = val_tpl,
        .hit_bid = ok_bid,
        .hit_pslot = -1,
        .empty_bid = -1,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .use_tpl_slots = 1,
        .take_kv = 1,
        .allow_empty_insert = 1,
        .next_slot = next_slot,
    };
    return be_emit_dict_store_with_gc_guard(
        be, &spec, args[0], args[1], args[2], kkind, const_ko, const_hash);
}
#endif

#endif  /* _PY_JIT_SUPPORTED */
