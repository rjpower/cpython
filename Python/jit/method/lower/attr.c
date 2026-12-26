/*
 * Feedback-driven L1 type-cache probes, polymorphic attribute/method/setattr
 * inline caches, hinted dict attribute stores, and super() cache lookups for
 * the Method JIT.
 *
 * Guards verify exact receiver type, tp_version_tag, InlineValues/dict shape,
 * and unwatched dict state before emitting direct slot reads or writes,
 * chaining partial PIC misses cleanly into the L1 probe or slow fallback.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_descrobject.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_function.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "jit_ir.h"
#include "jit_intrinsic_emit.h"
#include "pycore_gc.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_typecache.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

static _PyJitRef
be_emit_l1_set_addr(MJBlockEmit *be, _PyJitRef l1, _PyJitRef ver,
                    _PyJitRef name_hash)
{
    _PyJitRef v_shl = be_arith_i64(
        be, _PyJIT_OP_arith_Shl, ver,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_TYPECACHE_L1_HASH_VER_SHIFT));
    _PyJitRef v_xor = be_arith_i64(be, _PyJIT_OP_arith_Xor, v_shl, ver);
    _PyJitRef hx = be_arith_i64(be, _PyJIT_OP_arith_Xor, v_xor, name_hash);
    _PyJitRef prod = be_arith_i64(
        be, _PyJIT_OP_arith_Mul, hx,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_L1_HASH_MUL));
    _PyJitRef raw_idx = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, prod,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_TYPECACHE_L1_HASH_RSHIFT));
    _PyJitRef set_idx = be_arith_i64(
        be, _PyJIT_OP_arith_And, raw_idx,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_L1_SET_MASK));
    return be_ptr_at_indexed_off(be, l1, set_idx, _Py_TYPECACHE_L1_SET_SHIFT, 0);
}

static _PyJitRef
be_emit_l1_reload_ver(MJBlockEmit *be, const MJInlineSite *site,
                      int obj_slot, int tp_reload_kind)
{
    _PyJitRef tp;
    if (tp_reload_kind == 2) {
        tp = mj_load_tpl(be, JIT_TPL_SLOT(obj_slot), _PyJIT_REP_PTR);
    }
    else {
        _PyJitRef v = site_load_slot(site, be, obj_slot);
        _PyJitRef o = mj_emit_node(be, _PyJitB_val_AsObject(v), _PyJIT_REP_PTR);
        tp = (tp_reload_kind == 1)
            ? o
            : _PyMethodJit_BeLoadFieldCached(be, o, JIT_FIELD(Object_type),
                                             _PyJIT_REP_PTR, -1);
    }
    return _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
}


static void
be_emit_l1_store_way_outputs(MJBlockEmit *be, _PyJitRef set_ptr, uint32_t way,
                             const MJL1ProbeResult *out)
{
    if (jit_tpl_slot_valid(out->meta_slot)) {
        _PyJitRef meta = _PyMethodJit_BeLoadU8At(
            be, set_ptr, (int64_t)_Py_TYPECACHE_L1_OFF_META(way));
        mj_store_tpl(be, out->meta_slot, meta);
    }
    if (jit_tpl_slot_valid(out->val_slot)) {
        _PyJitRef val = _PyMethodJit_BeLoadAtOff(
            be, set_ptr, (int64_t)_Py_TYPECACHE_L1_OFF_VALUE(way),
            _PyJIT_REP_WORD);
        mj_store_tpl(be, out->val_slot, val);
    }
    if (jit_tpl_slot_valid(out->val_ptr_slot)) {
        _PyJitRef vptr = mj_emit_node(
            be,
            _PyJitB_obj_AddressAt(
                set_ptr,
                _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                     (int64_t)_Py_TYPECACHE_L1_OFF_VALUE(way))),
            _PyJIT_REP_PTR);
        mj_store_tpl(be, out->val_ptr_slot, vptr);
    }
}

/* Unified N-way single-line SoA L1 type-cache probe helper shared by all
 * Method-JIT attribute/method/class/isinstance fast paths. Consumes all
 * layout and hash geometry symbolically from pycore_typecache.h. */
int
_PyMethodSpecial_EmitTypeCacheL1Probe(MJMethod *m, uint32_t py_word, MJFramePhase phase,
                           const MJInlineSite *site, uint16_t *next_slot,
                           MJBlockEmit *be, _PyJitRef tp, PyObject *name,
                           const MJL1ProbeSpec *spec, MJL1ProbeResult *out)
{
    static_assert(_Py_TYPECACHE_L1_WAYS >= 1,
                  "L1 inline probe requires at least 1 way");
    *out = (MJL1ProbeResult){
        .hit_bid = -1,
        .meta_slot = JIT_TPL_SLOT_NONE,
        .val_slot = JIT_TPL_SLOT_NONE,
        .val_ptr_slot = JIT_TPL_SLOT_NONE,
    };

    if (spec->use_generic_getattro_flag) {
        _PyJitRef aflags = _PyMethodJit_BeLoadFieldCached(
            be, tp, JIT_FIELD(Type_attr_flags), _PyJIT_REP_I64, -1);
        _PyJitRef gen_bit = be_arith_i64(
            be, _PyJIT_OP_arith_And, aflags,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 (int64_t)_Py_TPATTR_GENERIC_GETATTRO));
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, gen_bit,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                         spec->non_generic_bid) < 0) {
            return -1;
        }
    }
    else if (spec->slot_guard_off > 0) {
        _PyJitRef slot_fn = _PyMethodJit_BeLoadAtOff(
            be, tp, spec->slot_guard_off, _PyJIT_REP_PTR);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, slot_fn,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)spec->slot_guard_fn),
                         spec->non_generic_bid) < 0) {
            return -1;
        }
    }

    uint16_t tpl_need = (uint16_t)(
        (_Py_TYPECACHE_L1_WAYS > 1 ? 1u : 0u) +
        (_Py_TYPECACHE_L1_WAYS > 2 ? 1u : 0u) +
        (spec->want_meta ? 1u : 0u) +
        (spec->want_val ? 1u : 0u) +
        (spec->want_val_ptr ? 1u : 0u));
    JitTplSlot tpl_base = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, tpl_need, &tpl_base)) {
        m->failed = 1;
        return -1;
    }
    uint16_t tpl_cur = tpl_base.idx;

    uint8_t base_cold = _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid));
    int32_t way_bid[_Py_TYPECACHE_L1_WAYS];
    way_bid[0] = -1;
    for (uint32_t w = 1; w < _Py_TYPECACHE_L1_WAYS; w++) {
        uint8_t w_cold = (w < _Py_TYPECACHE_L1_HOT_WAYS) ? base_cold : 1;
        way_bid[w] = _PyMethodCfg_AddBlock(m, -1, w_cold).v;
        if (way_bid[w] < 0) {
            return -1;
        }
    }
    int32_t hit_bid = _PyMethodCfg_AddBlock(m, -1, base_cold).v;
    if (hit_bid < 0) {
        return -1;
    }
    out->hit_bid = hit_bid;
    int16_t set_slot = (_Py_TYPECACHE_L1_WAYS > 1) ? (int16_t)(tpl_cur++) : -1;
    int16_t ver_slot = (_Py_TYPECACHE_L1_WAYS > 2) ? (int16_t)(tpl_cur++) : -1;
    if (spec->want_meta) {
        out->meta_slot = JIT_TPL_SLOT(tpl_cur++);
    }
    if (spec->want_val) {
        out->val_slot = JIT_TPL_SLOT(tpl_cur++);
    }
    if (spec->want_val_ptr) {
        out->val_ptr_slot = JIT_TPL_SLOT(tpl_cur++);
    }

    _PyJitRef ver = _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     spec->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, _PyMethodJit_BeThread(be), JIT_FIELD(Thread_interp),
        _PyJIT_REP_PTR, -1);
    _PyJitRef l1 = _PyMethodJit_BeLoadFieldCached(
        be, interp, JIT_FIELD(Interp_type_cache_l1), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, l1,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     spec->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef name_ptr0;
    _PyJitRef name_hash0;
    if (name != NULL) {
        name_ptr0 = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name);
        name_hash0 = _PyMethodJit_BeConst(
            be, _PyJIT_REP_I64, (int64_t)_PyTypeCache_L1NameHash(name));
    }
    else {
        name_ptr0 = spec->dyn_name_ptr;
        name_hash0 = mj_emit_node(
                         be,
                         _PyJitB_arith_Shr(name_ptr0, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_TYPECACHE_L1_HASH_NAME_SHIFT)),
                         _PyJIT_REP_PTR);
    }
    _PyJitRef set0 = be_emit_l1_set_addr(be, l1, ver, name_hash0);
    if (set_slot >= 0) {
        mj_store_tpl(be, JIT_TPL_SLOT(set_slot), set0);
    }

    /* Way 0 probe: on miss jump to Way 1 (or fallback_bid if direct-mapped). */
    int32_t way0_miss = (_Py_TYPECACHE_L1_WAYS > 1) ? way_bid[1] : spec->fallback_bid;
    _PyJitRef e0_ver = _PyMethodJit_BeLoadU32At(
        be, set0, (int64_t)_Py_TYPECACHE_L1_OFF_VERSION(0));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, e0_ver, ver, way0_miss) < 0) {
        return -1;
    }
    _PyJitRef e0_name = _PyMethodJit_BeLoadAtOff(
        be, set0, (int64_t)_Py_TYPECACHE_L1_OFF_NAME(0), _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, e0_name, name_ptr0, way0_miss) < 0) {
        return -1;
    }
    be_emit_l1_store_way_outputs(be, set0, 0, out);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(hit_bid));

    /* Remaining ways 1 .. WAYS-1 inside the same 64B cache line. */
    for (uint32_t w = 1; w < _Py_TYPECACHE_L1_WAYS; w++) {
        int32_t miss_tgt = (w + 1 < _Py_TYPECACHE_L1_WAYS)
            ? way_bid[w + 1] : spec->fallback_bid;
        MJBlockEmit wbe;
        _PyMethodJit_BeInit(&wbe, m, way_bid[w], py_word, phase, NULL);
        _PyJitRef set_w = mj_load_tpl(&wbe, JIT_TPL_SLOT(set_slot), _PyJIT_REP_PTR);
        _PyJitRef w_ver;
        if (ver_slot >= 0 && w > 1u) {
            w_ver = mj_load_tpl(&wbe, JIT_TPL_SLOT(ver_slot), _PyJIT_REP_I64);
        }
        else {
            w_ver = be_emit_l1_reload_ver(&wbe, site, spec->obj_slot, spec->tp_reload_kind);
            if (ver_slot >= 0 && w == 1u) {
                mj_store_tpl(&wbe, JIT_TPL_SLOT(ver_slot), w_ver);
            }
        }
        _PyJitRef ew_ver = _PyMethodJit_BeLoadU32At(
            &wbe, set_w, (int64_t)_Py_TYPECACHE_L1_OFF_VERSION(w));
        if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, ew_ver, w_ver, miss_tgt) < 0) {
            return -1;
        }
        _PyJitRef ew_name = _PyMethodJit_BeLoadAtOff(
            &wbe, set_w, (int64_t)_Py_TYPECACHE_L1_OFF_NAME(w), _PyJIT_REP_PTR);
        _PyJitRef w_name_ptr = (name != NULL)
            ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name)
            : mj_emit_node(&wbe, _PyJitB_val_AsObject(site_load_slot(site, &wbe, spec->name_slot)),
                  _PyJIT_REP_PTR);
        if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, ew_name, w_name_ptr, miss_tgt) < 0) {
            return -1;
        }
        be_emit_l1_store_way_outputs(&wbe, set_w, w, out);
        _PyMethodCfg_SetJump(wbe.m, jit_block_id(wbe.bid), jit_block_id(hit_bid));
    }

    return m->failed ? -1 : 0;
}


int
_PyMethodSpecial_MetatypeNameHasNoDataDescr(PyTypeObject *mtp, PyObject *name)
{
    PyValue meta_val = PyValue_NULL;
    unsigned int meta_ver = 0;
    if (_PyType_TryLookupValueNoAlloc(mtp, name, &meta_val, &meta_ver) != 1) {
        return 0;
    }
    if (PyValue_IsNull(meta_val) || !PyValue_IsObject(meta_val)) {
        PyValue_XCLOSE(meta_val);
        return 1;
    }
    PyTypeObject *atp = Py_TYPE(PyValue_AsKnownObjectBorrow(meta_val));
    int ok = _PyJit_TypeHasImmutableBehavior(atp) &&
             (atp->tp_descr_get == NULL || atp->tp_descr_set == NULL);
    PyValue_CLOSE(meta_val);
    return ok;
}

/* Return 1 if `tp` at live version `tv` uses default object.__getattribute__
 * semantics for present attributes (either direct _PyObject_GenericGetAttrValue
 * or _Py_slot_tp_getattr_hook / _Py_slot_tp_getattro with default
 * object.__getattribute__, where __getattr__ only fires on absence). */
static int
tp_uses_generic_getattro(PyTypeObject *tp, uint32_t tv)
{
    if (_PyType_VALUE_SLOT(tp, getattro) == _PyObject_GenericGetAttrValue) {
        return 1;
    }
    if (tp->tp_getattro == _Py_slot_tp_getattr_hook ||
        tp->tp_getattro == _Py_slot_tp_getattro)
    {
        _PyTypeCacheResult ga =
            _PyTypeCache_LookupResult(tp, &_Py_ID(__getattribute__));
        if (ga.version == tv &&
            (PyValue_IsNull(ga.value) ||
             (PyValue_IsObject(ga.value) &&
              PyValue_AsKnownObjectBorrow(ga.value) ==
                  _PyInterpreterState_GET()->callable_cache.object__getattribute__)))
        {
            return 1;
        }
    }
    return 0;
}

typedef enum {
    MJ_PIC_NONE = 0,
    MJ_PIC_INLINE_SLOT,
    MJ_PIC_NO_DICT_VAL,
    MJ_PIC_NOT_IN_KEYS_VAL,
    MJ_PIC_MANAGED_DICT_PROBE,
    MJ_PIC_MEMBER_VAL,
    MJ_PIC_MEMBER_OBJ,
    MJ_PIC_MEMBER_DOUBLE,
    MJ_PIC_MEMBER_I64,
    MJ_PIC_MEMBER_I32,
    MJ_PIC_MEMBER_BOOL,
    MJ_PIC_METHOD_NODICT,
    MJ_PIC_METHOD_VALUES,
    MJ_PIC_METHOD_INLINE_SLOT,
    MJ_PIC_PROPERTY,
} MJAttrPicKind;

typedef struct {
    MJAttrPicKind kind;
    uint32_t tp_ver;
    uint16_t basicsize;
    uint8_t ix;
    uint8_t allow_none;
    uint8_t after_items;
    int64_t member_offset;
    int64_t class_val;
    PyFunctionObject *prop_fget;
    const _PyCodeExec *prop_exec;
    uint32_t prop_fver;
    uint16_t prop_nslots;
} MJAttrPicRow;

typedef struct {
    int op_mode;           /* 0 = GetAttr, 1 = GetMethod, 2 = StoreAttr */
    int is_type_receiver;  /* 1 = obj is a PyTypeObject (Class-Attr PIC) */
    int obj_slot;
    int val_slot;
    int val_is_const;
    int64_t val_const_word;
    PyObject *name;        /* Cached interned/exact str attr name (for managed dict probe) */
} MJAttrPicOpts;

typedef struct {
    MJAttrPicKind kind;
    int64_t offset;
    uint8_t allow_none;
    uint8_t after_items;
} MJMemberDesc;

typedef struct {
    PyTypeObject *base_tp;
    uint32_t base_ver;
    uint8_t base_depth_idx;   /* base_tp->tp_primary_depth - 1 */
    MJMemberDesc member;
} MJBaseSlotSpec;

/* Unified PyMemberDescr_Type classifier shared by mono, PIC, and BaseSlot
 * (op_mode: 0 = GetAttr, 2 = StoreAttr). */
static int
mj_classify_member_def(PyTypeObject *tp, PyObject *descr, int op_mode,
                       int allow_after_items, MJMemberDesc *out)
{
    if (!Py_IS_TYPE(descr, &PyMemberDescr_Type)) {
        return 0;
    }
    PyMemberDef *member = ((PyMemberDescrObject *)descr)->d_member;
    int after_items = (member->flags & _Py_AFTER_ITEMS) != 0;
    if (after_items) {
        if (!allow_after_items ||
            tp->tp_itemsize != (Py_ssize_t)sizeof(PyValue) ||
            !PyType_FastSubclass(tp, Py_TPFLAGS_TUPLE_SUBCLASS))
        {
            return 0;
        }
    }
    if ((member->flags & Py_RELATIVE_OFFSET) != 0 ||
        !_PyType_IsSubtypeFast(tp, PyDescr_TYPE(descr)))
    {
        return 0;
    }
    MJMemberDesc d = {
        .kind = MJ_PIC_NONE,
        .offset = (int64_t)member->offset,
        .allow_none = 0,
        .after_items = (uint8_t)after_items,
    };
    if (op_mode == 2) {
        if ((member->flags & Py_READONLY) != 0) {
            return 0;
        }
        if (member->type == _Py_T_VALUE_EX || member->type == _Py_T_VALUE) {
            d.kind = MJ_PIC_MEMBER_VAL;
        }
        else {
            return 0;
        }
    }
    else {
        if ((member->flags & Py_AUDIT_READ) != 0) {
            return 0;
        }
        if (member->type == _Py_T_VALUE_EX || member->type == _Py_T_VALUE) {
            d.kind = MJ_PIC_MEMBER_VAL;
            d.allow_none = (member->type == _Py_T_VALUE) ? 1 : 0;
        }
        else if (member->type == Py_T_OBJECT_EX || member->type == _Py_T_OBJECT) {
            d.kind = MJ_PIC_MEMBER_OBJ;
            d.allow_none = (member->type == _Py_T_OBJECT) ? 1 : 0;
        }
        else if (member->type == Py_T_DOUBLE) {
            d.kind = MJ_PIC_MEMBER_DOUBLE;
        }
        else if (member->type == Py_T_PYSSIZET ||
                 member->type == Py_T_LONGLONG ||
                 (SIZEOF_LONG == 8 && member->type == Py_T_LONG))
        {
            d.kind = MJ_PIC_MEMBER_I64;
        }
        else if (member->type == Py_T_INT ||
                 (SIZEOF_LONG == 4 && member->type == Py_T_LONG))
        {
            d.kind = MJ_PIC_MEMBER_I32;
        }
        else if (member->type == Py_T_BOOL) {
            d.kind = MJ_PIC_MEMBER_BOOL;
        }
        else {
            return 0;
        }
    }
    *out = d;
    return 1;
}

/* Detect whether >= 2 observed polymorphic receiver types in fh->poly share
 * the exact same non-after-items PyMemberDescrObject owned by a common heap
 * base class `base_tp` with no subclass slot shadows (CHA invariant).
 * Works for both FB_POLY and FB_MEGA sites because fh->poly preserves the
 * first FB_POLY_SIZE observations on transition to FB_MEGA.
 * op_mode: 0 = GetAttr, 2 = StoreAttr. */
static int
mj_detect_base_slot(const MJInlineSite *site, const _PyFbHeader *fh,
                    PyObject *name, int op_mode,
                    MJBaseSlotSpec *out, int *out_all_match)
{
    if (out_all_match != NULL) {
        *out_all_match = 0;
    }
    if (fh == NULL || (fh->state != FB_POLY && fh->state != FB_MEGA) ||
        fh->poly < sizeof(_PyFbPoly) || site->words == NULL)
    {
        return 0;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock(site->words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, fh);

    PyObject *cand_descr[FB_POLY_SIZE];
    int cand_count[FB_POLY_SIZE];
    int ncands = 0;
    uint32_t seen_tv[FB_POLY_SIZE];
    int nseen = 0;
    int total_poly = 0;

    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        total_poly++;
        if (op_mode == 0 && h == ROP_HANDLER_GetAttr_Class) {
            continue;
        }
        uint32_t tv = poly->type_version[i];
        if (tv == 0) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nseen; j++) {
            if (seen_tv[j] == tv) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        seen_tv[nseen++] = tv;

        PyTypeObject *tp = _PyType_LookupByVersion(tv);
        if (tp == NULL || tp->tp_version_tag != tv || tp->tp_mro_in_primary == 0) {
            continue;
        }
        if (op_mode == 2) {
            if (_PyType_VALUE_SLOT(tp, setattro) != _PyObject_GenericSetAttrValue) {
                continue;
            }
        }
        else {
            if (!tp_uses_generic_getattro(tp, tv)) {
                continue;
            }
        }
        PyValue dval = PyValue_NULL;
        unsigned int dver = 0;
        if (_PyType_TryLookupValueNoAlloc(tp, name, &dval, &dver) != 1 ||
            dver != tv || PyValue_IsNull(dval) || !PyValue_IsObject(dval))
        {
            PyValue_XCLOSE(dval);
            continue;
        }
        PyObject *descr = PyValue_AsKnownObjectBorrow(dval);
        MJMemberDesc mdesc;
        int member_ok = mj_classify_member_def(tp, descr, op_mode, 0, &mdesc);
        PyTypeObject *base_tp = member_ok ? PyDescr_TYPE(descr) : NULL;
        if (!member_ok || base_tp == NULL ||
            !PyType_HasFeature(base_tp, Py_TPFLAGS_HEAPTYPE) ||
            (base_tp->tp_flags & _Py_TPFLAGS_STATIC_BUILTIN) ||
            _PyJitType_HasImmutableClass(base_tp))
        {
            PyValue_CLOSE(dval);
            continue;
        }
        uint8_t b_depth = base_tp->tp_primary_depth;
        uint8_t sflags = FT_ATOMIC_LOAD_UINT8_RELAXED(base_tp->_tp_slot_flags);
        if (b_depth < 1 || b_depth > _Py_PRIMARY_SUPERS_DEPTH ||
            tp->tp_primary_supers[b_depth - 1u] != base_tp ||
            (sflags & _Py_TPSLOT_HAS_MEMBERS) == 0 ||
            (sflags & _Py_TPSLOT_SUBCLASS_SHADOW) != 0)
        {
            PyValue_CLOSE(dval);
            continue;
        }
        /* Keep borrowed pointer: descr is kept alive by base_tp->tp_dict
         * (re-verified under _PyType_TryLookupValueNoAlloc below). */
        PyValue_CLOSE(dval);
        int found = -1;
        for (int c = 0; c < ncands; c++) {
            if (cand_descr[c] == descr) {
                found = c;
                break;
            }
        }
        if (found >= 0) {
            cand_count[found]++;
        }
        else {
            cand_descr[ncands] = descr;
            cand_count[ncands] = 1;
            ncands++;
        }
    }

    int best = -1;
    for (int c = 0; c < ncands; c++) {
        if (cand_count[c] >= 2 && (best < 0 || cand_count[c] > cand_count[best])) {
            best = c;
        }
    }
    if (best < 0) {
        return 0;
    }

    PyObject *descr = cand_descr[best];
    PyTypeObject *base_tp = PyDescr_TYPE(descr);
    PyValue bval = PyValue_NULL;
    unsigned int bver = 0;
    if (_PyType_TryLookupValueNoAlloc(base_tp, name, &bval, &bver) != 1 ||
        bver == 0 || PyValue_IsNull(bval) || !PyValue_IsObject(bval) ||
        PyValue_AsKnownObjectBorrow(bval) != descr)
    {
        PyValue_XCLOSE(bval);
        return 0;
    }
    int guarded = _PyType_MarkBaseSlotGuarded(base_tp, bver);
    MJMemberDesc mdesc;
    int m_ok = guarded && mj_classify_member_def(base_tp, descr, op_mode, 0, &mdesc);
    PyValue_CLOSE(bval);
    if (!m_ok) {
        return 0;
    }

    *out = (MJBaseSlotSpec){
        .base_tp = base_tp,
        .base_ver = (uint32_t)bver,
        .base_depth_idx = (uint8_t)(base_tp->tp_primary_depth - 1u),
        .member = mdesc,
    };
    if (out_all_match != NULL) {
        *out_all_match = (cand_count[best] == total_poly);
    }
    return 1;
}

static int
mj_classify_getattr_pic_row(PyTypeObject *tp, uint32_t tv, PyObject *name,
                            int allow_property, MJAttrPicRow *out_row)
{
    if (!tp_uses_generic_getattro(tp, tv)) {
        return 0;
    }
    _PyTypeCacheResult r = _PyTypeCache_LookupResult(tp, name);
    if (r.version != tv) {
        return 0;
    }
    uint8_t ik = _Py_TYPECACHE_INST_KIND(r.inst_kind);
    uint8_t dk = _Py_TYPECACHE_DESCR_KIND(r.inst_kind);
    MJAttrPicRow row = { .kind = MJ_PIC_NONE, .tp_ver = tv };

    if (dk == _Py_TYPECACHE_DESCR_NONE) {
        if (ik == _Py_TYPECACHE_INST_INLINE_SLOT && r.inst_basicsize > 0) {
            row.kind = MJ_PIC_INLINE_SLOT;
            row.basicsize = r.inst_basicsize;
            row.ix = r.inst_ix;
            row.class_val = (int64_t)_PyValue_Word(r.value);
        }
        else if (ik == _Py_TYPECACHE_INST_NO_DICT && !PyValue_IsNull(r.value)) {
            row.kind = MJ_PIC_NO_DICT_VAL;
            row.class_val = (int64_t)_PyValue_Word(r.value);
        }
        else if (ik == _Py_TYPECACHE_INST_NOT_IN_KEYS && r.inst_basicsize > 0) {
            if (!PyValue_IsNull(r.value)) {
                row.kind = MJ_PIC_NOT_IN_KEYS_VAL;
                row.basicsize = r.inst_basicsize;
                row.class_val = (int64_t)_PyValue_Word(r.value);
            }
            else if ((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) &&
                     PyUnicode_CheckExact(name) &&
                     PyUnstable_Unicode_GET_CACHED_HASH(name) != -1) {
                row.kind = MJ_PIC_MANAGED_DICT_PROBE;
                row.basicsize = r.inst_basicsize;
            }
        }
    }
    else if ((dk == _Py_TYPECACHE_DESCR_FUNC ||
              dk == _Py_TYPECACHE_DESCR_METHOD) &&
             ik == _Py_TYPECACHE_INST_INLINE_SLOT &&
             r.inst_basicsize > 0)
    {
        /* Instance attribute overrides non-data descriptor when
         * present; NULL/OOB falls back to bind the descriptor. */
        row.kind = MJ_PIC_INLINE_SLOT;
        row.basicsize = r.inst_basicsize;
        row.ix = r.inst_ix;
        row.class_val = 0;
    }
    else if (dk == _Py_TYPECACHE_DESCR_DATA &&
             !PyValue_IsNull(r.value) && PyValue_IsObject(r.value)) {
        PyObject *descr = PyValue_AsKnownObjectBorrow(r.value);
        MJMemberDesc mdesc;
        if (mj_classify_member_def(tp, descr, 0, 1, &mdesc)) {
            row.kind = mdesc.kind;
            row.member_offset = mdesc.offset;
            row.allow_none = mdesc.allow_none;
            row.after_items = mdesc.after_items;
        }
        else if (allow_property &&
                 _PyType_VALUE_SLOT(tp, getattro) == _PyObject_GenericGetAttrValue &&
                 Py_IS_TYPE(descr, &PyProperty_Type))
        {
            PyValue fget_v = ((_PyPropertyObject *)descr)->prop_get;
            if (PyValue_IsObject(fget_v)) {
                PyObject *fget_o = PyValue_AsKnownObjectBorrow(fget_v);
                if (Py_IS_TYPE(fget_o, &PyFunction_Type)) {
                    PyFunctionObject *fn = (PyFunctionObject *)fget_o;
                    uint32_t want_meta = _Py_FUNC_META_EXACT_FAST |
                                         _Py_FUNC_META_OPTIMIZED | 1u;
                    uint32_t mask_meta = _Py_FUNC_META_EXACT_FAST |
                                         _Py_FUNC_META_OPTIMIZED |
                                         _Py_FUNC_META_ARGCOUNT_MASK;
                    uint32_t fver = fn->func_version;
                    PyCodeObject *fco = (PyCodeObject *)fn->func_code;
                    const _PyCodeExec *fexec = (fco != NULL && PyCode_Check(fco))
                        ? fco->_co_exec : NULL;
                    if (fn->func_value_vectorcall != NULL &&
                        (fn->func_call_meta & mask_meta) == want_meta &&
                        _PyFunction_IsVersionValid(fver) &&
                        fco->co_ncellvars == 0 &&
                        mj_callee_exec_is_stable(fexec) &&
                        (fexec->jit_lower_flags & _PyEXEC_F_OPT_UPGRADE) == 0 &&
                        _PyMethodPlan_CodeCanFastEntry(fexec))
                    {
                        int nslots = _PyFrame_NumSlotsForCodeObject(fco);
                        if (nslots >= 1 && nslots <= 64) {
                            row.kind = MJ_PIC_PROPERTY;
                            row.prop_fget = fn;
                            row.prop_exec = fexec;
                            row.prop_fver = fver;
                            row.prop_nslots = (uint16_t)nslots;
                        }
                    }
                }
            }
        }
    }
    if (row.kind == MJ_PIC_NONE) {
        return 0;
    }
    *out_row = row;
    return 1;
}

/* Snapshot up to max_rows live polymorphic receiver types from fh->poly
 * (supports both FB_POLY and FB_MEGA because fh->poly preserves the first
 * FB_POLY_SIZE observations on transition to FB_MEGA) and classify their
 * current L1/L2 attribute lookup for a tight PIC ladder.
 * Sets *out_total_poly (if non-NULL) to the number of populated poly slots so
 * callers can tell whether all observed types are covered by the PIC.
 * op_mode: 0 = GetAttr, 1 = GetMethod, 2 = StoreAttr. */
static int
mj_collect_attr_pic(const MJInlineSite *site, const _PyFbHeader *fh,
                    PyObject *name, int op_mode, int max_rows,
                    MJAttrPicRow out[FB_POLY_SIZE], int *out_total_poly)
{
    if (out_total_poly != NULL) {
        *out_total_poly = 0;
    }
    if (fh == NULL || (fh->state != FB_POLY && fh->state != FB_MEGA) ||
        fh->poly < sizeof(_PyFbPoly) || site->words == NULL || max_rows <= 0) {
        return 0;
    }
    if (max_rows > FB_POLY_SIZE) {
        max_rows = FB_POLY_SIZE;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock(site->words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, fh);
    int nrows = 0;
    int total_poly = 0;
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        total_poly++;
        if (nrows >= max_rows) {
            continue;
        }
        if (op_mode == 0 && h == ROP_HANDLER_GetAttr_Class) {
            continue;
        }
        uint32_t tv = poly->type_version[i];
        if (tv == 0) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nrows; j++) {
            if (out[j].tp_ver == tv) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        PyTypeObject *tp = _PyType_LookupByVersion(tv);
        if (tp == NULL || tp->tp_version_tag != tv) {
            continue;
        }
        if (op_mode == 0) {
            int allow_prop = 0;
            if (site->ic == NULL && site->m->tier == MJ_TIER_OPT &&
                site->words != NULL &&
                IR_HANDLER(site->words[site->word_idx]) == ROP_HANDLER_GetAttr_Generic)
            {
                uint32_t pw = site->py_word;
                uint32_t wlen = (uint32_t)_PyIR_WordLength(site->m->words[pw]);
                uint32_t ret_w = pw + wlen;
                if (ret_w < site->m->nwords && site->m->winfo[ret_w].is_head &&
                    site->m->winfo[ret_w].lowered &&
                    site->m->winfo[ret_w].entry_block >= 0)
                {
                    allow_prop = 1;
                }
            }
            MJAttrPicRow row;
            if (mj_classify_getattr_pic_row(tp, tv, name, allow_prop, &row)) {
                out[nrows++] = row;
            }
            continue;
        }
        if (op_mode == 2) {
            if (_PyType_VALUE_SLOT(tp, setattro) != _PyObject_GenericSetAttrValue) {
                continue;
            }
        }
        else {
            if (!tp_uses_generic_getattro(tp, tv)) {
                continue;
            }
        }
        _PyTypeCacheResult r = _PyTypeCache_LookupResult(tp, name);
        if (r.version != tv) {
            continue;
        }
        uint8_t ik = _Py_TYPECACHE_INST_KIND(r.inst_kind);
        uint8_t dk = _Py_TYPECACHE_DESCR_KIND(r.inst_kind);
        MJAttrPicRow row = { .kind = MJ_PIC_NONE, .tp_ver = tv };

        if (op_mode == 1) {
            if ((dk == _Py_TYPECACHE_DESCR_FUNC || dk == _Py_TYPECACHE_DESCR_METHOD) &&
                !PyValue_IsNull(r.value)) {
                if (ik == _Py_TYPECACHE_INST_NO_DICT) {
                    row.kind = MJ_PIC_METHOD_NODICT;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
                else if (ik == _Py_TYPECACHE_INST_NOT_IN_KEYS &&
                         r.inst_basicsize > 0) {
                    row.kind = MJ_PIC_METHOD_VALUES;
                    row.basicsize = r.inst_basicsize;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
                else if (ik == _Py_TYPECACHE_INST_INLINE_SLOT &&
                         r.inst_basicsize > 0) {
                    row.kind = MJ_PIC_METHOD_INLINE_SLOT;
                    row.basicsize = r.inst_basicsize;
                    row.ix = r.inst_ix;
                    row.class_val = (int64_t)_PyValue_Word(r.value);
                }
            }
        }
        else {
            if (r.inst_kind == (_Py_TYPECACHE_INST_INLINE_SLOT |
                                _Py_TYPECACHE_DESCR_NONE) &&
                (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) &&
                r.inst_basicsize > 0) {
                row.kind = MJ_PIC_INLINE_SLOT;
                row.basicsize = r.inst_basicsize;
                row.ix = r.inst_ix;
            }
            else if ((dk == _Py_TYPECACHE_DESCR_FUNC ||
                      dk == _Py_TYPECACHE_DESCR_METHOD) &&
                     ik == _Py_TYPECACHE_INST_INLINE_SLOT &&
                     r.inst_basicsize > 0)
            {
                /* Instance attribute overrides non-data descriptor when
                 * present; NULL/OOB falls back to bind the descriptor. */
                row.kind = MJ_PIC_INLINE_SLOT;
                row.basicsize = r.inst_basicsize;
                row.ix = r.inst_ix;
                row.class_val = 0;
            }
            else if (dk == _Py_TYPECACHE_DESCR_DATA &&
                     !PyValue_IsNull(r.value) && PyValue_IsObject(r.value)) {
                MJMemberDesc mdesc;
                if (mj_classify_member_def(tp, PyValue_AsKnownObjectBorrow(r.value),
                                           2, 1, &mdesc))
                {
                    row.kind = mdesc.kind;
                    row.member_offset = mdesc.offset;
                    row.after_items = mdesc.after_items;
                }
            }
        }

        if (row.kind != MJ_PIC_NONE) {
            out[nrows++] = row;
        }
    }
    if (out_total_poly != NULL) {
        *out_total_poly = total_poly;
    }
    return nrows;
}

/* Snapshot up to FB_POLY_SIZE polymorphic class receivers (GetAttr.Class) from
 * fh->poly (supporting both PyType_Type and a common custom metaclass such as
 * sympy's ManagedProperties / sqlalchemy's DeclarativeMeta / abc.ABCMeta whose
 * getattro is type_getattro and has no data descriptor shadowing `name`).
 * Sets *out_meta_ver to 0 for exact PyType_Type or the custom metaclass's
 * live tp_version_tag. */
static int
mj_collect_type_attr_pic(const MJInlineSite *site, const _PyFbHeader *fh,
                         PyObject *name, int max_rows,
                         MJAttrPicRow out[FB_POLY_SIZE],
                         int *out_total_poly, uint32_t *out_meta_ver)
{
    if (out_total_poly != NULL) {
        *out_total_poly = 0;
    }
    if (out_meta_ver != NULL) {
        *out_meta_ver = 0;
    }
    if (fh == NULL || (fh->state != FB_POLY && fh->state != FB_MEGA) ||
        fh->poly < sizeof(_PyFbPoly) || site->words == NULL || max_rows <= 0) {
        return 0;
    }
    if (max_rows > FB_POLY_SIZE) {
        max_rows = FB_POLY_SIZE;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock(site->words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, fh);
    int nrows = 0;
    int total_poly = 0;
    int have_meta = 0;
    uint32_t common_meta_ver = 0;
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        total_poly++;
        if (nrows >= max_rows || h != ROP_HANDLER_GetAttr_Class) {
            continue;
        }
        /* For GetAttr.Class, fb->class_version aliases dict_version -> poly->aux[i]. */
        uint32_t tv = poly->aux[i];
        if (tv == 0) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nrows; j++) {
            if (out[j].tp_ver == tv) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        PyTypeObject *cls = _PyType_LookupByVersion(tv);
        if (cls == NULL || cls->tp_version_tag != tv) {
            continue;
        }
        PyTypeObject *mtp = Py_TYPE(cls);
        if ((mtp->tp_flags & Py_TPFLAGS_TYPE_SUBCLASS) == 0 ||
            _PyType_VALUE_SLOT(mtp, getattro) !=
                _PyType_VALUE_SLOT(&PyType_Type, getattro)) {
            continue;
        }
        uint32_t mver = 0;
        if (mtp != &PyType_Type) {
            mver = mtp->tp_version_tag;
            if (mver == 0) {
                continue;
            }
        }
        if (have_meta) {
            if (mver != common_meta_ver) {
                continue;
            }
        }
        else {
            if (!_PyMethodSpecial_MetatypeNameHasNoDataDescr(mtp, name)) {
                continue;
            }
            have_meta = 1;
            common_meta_ver = mver;
        }
        _PyTypeCacheResult r = _PyTypeCache_LookupResult(cls, name);
        if (r.version != tv || PyValue_IsNull(r.value)) {
            continue;
        }
        uint8_t dk = _Py_TYPECACHE_DESCR_KIND(r.inst_kind);
        int direct = (dk == _Py_TYPECACHE_DESCR_NONE ||
                      dk == _Py_TYPECACHE_DESCR_FUNC ||
                      dk == _Py_TYPECACHE_DESCR_METHOD);
        if (!direct && PyValue_IsObject(r.value)) {
            PyTypeObject *atp = Py_TYPE(PyValue_AsKnownObjectBorrow(r.value));
            direct = (atp == &PyWrapperDescr_Type ||
                      atp == &PyMethodDescr_Type ||
                      atp == &PyFunction_Type ||
                      atp == &PyMemberDescr_Type ||
                      atp == &PyGetSetDescr_Type);
        }
        if (!direct) {
            continue;
        }
        out[nrows++] = (MJAttrPicRow){
            .kind = MJ_PIC_NO_DICT_VAL,
            .tp_ver = tv,
            .class_val = (int64_t)_PyValue_Word(r.value),
        };
    }
    if (out_total_poly != NULL) {
        *out_total_poly = total_poly;
    }
    if (out_meta_ver != NULL && nrows > 0) {
        *out_meta_ver = common_meta_ver;
    }
    return nrows;
}

static uint32_t
mj_find_poly_custom_metaver(const MJInlineSite *site, const _PyFbHeader *fh,
                            PyObject *name)
{
    if (fh == NULL || (fh->state != FB_POLY && fh->state != FB_MEGA) ||
        fh->poly < sizeof(_PyFbPoly) || site->words == NULL) {
        return 0;
    }
    _PyFbBlock *fb_block = _PyIR_FbBlock(site->words);
    if (fb_block == NULL || fb_block->poly == NULL) {
        return 0;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(fb_block, fh);
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        uint16_t h = FT_ATOMIC_LOAD_UINT16_RELAXED(poly->handler[i]);
        if (h == 0) {
            break;
        }
        if (h != ROP_HANDLER_GetAttr_Class) {
            continue;
        }
        uint32_t cls_ver = poly->aux[i];
        if (cls_ver == 0) {
            continue;
        }
        PyTypeObject *cls = _PyType_LookupByVersion(cls_ver);
        if (cls == NULL || cls->tp_version_tag != cls_ver) {
            continue;
        }
        PyTypeObject *mtp = Py_TYPE(cls);
        if (mtp == &PyType_Type ||
            (mtp->tp_flags & Py_TPFLAGS_TYPE_SUBCLASS) == 0 ||
            _PyType_VALUE_SLOT(mtp, getattro) !=
                _PyType_VALUE_SLOT(&PyType_Type, getattro)) {
            continue;
        }
        uint32_t mver = mtp->tp_version_tag;
        if (mver != 0 && _PyMethodSpecial_MetatypeNameHasNoDataDescr(mtp, name)) {
            return mver;
        }
    }
    return 0;
}

int32_t
_PyMethodSpecial_EmitTypeGetattrL1Block(const MJInlineSite *site, MJFramePhase phase,
                           uint16_t *next_slot, int obj_slot, PyObject *name,
                           uint32_t alt_meta_ver,
                           int32_t ok_bid, int16_t ok_pslot,
                           int32_t fallback_bid, int is_cold)
{
    MJMethod *m = site->m;
    static_assert(_Py_TYPECACHE_DESCR_NONE == 4 &&
                  _Py_TYPECACHE_DESCR_FUNC == 8 &&
                  _Py_TYPECACHE_DESCR_METHOD == 12 &&
                  _Py_TYPECACHE_DESCR_DATA == 16 &&
                  _Py_TYPECACHE_DESCR_MASK == 0x1Cu,
                  "Type L1 descr_kind range check assumes contiguous DESCR_* bits");
    int allow_pytype = _PyMethodSpecial_MetatypeNameHasNoDataDescr(&PyType_Type, name);
    if (!allow_pytype && alt_meta_ver == 0) {
        return fallback_bid;
    }
    int32_t type_bid = _PyMethodCfg_AddBlock(m, -1, is_cold).v;
    int32_t wrap_bid = _PyMethodCfg_AddBlock(m, -1, is_cold).v;
    if (type_bid < 0 || wrap_bid < 0) {
        return -1;
    }
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, type_bid, site->py_word, phase, NULL);
    _PyJitRef tv = site_load_slot(site, &tbe, obj_slot);
    _PyJitRef to = mj_emit_node(&tbe, _PyJitB_val_AsObject(tv), _PyJIT_REP_PTR);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &tbe, to, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    MJBlockEmit probe_be;
    MJBlockEmit *pbe = &tbe;
    _PyJitRef p_to = to;
    if (allow_pytype && alt_meta_ver == 0) {
        if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp,
                         _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyType_Type),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    else if (!allow_pytype) {
        _PyJitRef ttp_ver = _PyMethodJit_BeLoadFieldCached(
            &tbe, ttp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp_ver,
                         _PyMethodJit_BeConst(&tbe, _PyJIT_REP_I64,
                                              (int64_t)alt_meta_ver),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    else {
        int32_t alt_bid = _PyMethodCfg_AddBlock(m, -1, is_cold).v;
        int32_t l1_bid = _PyMethodCfg_AddBlock(m, -1, is_cold).v;
        if (alt_bid < 0 || l1_bid < 0) {
            return -1;
        }
        _PyJitRef is_pytype = be_cmp_bool(
            &tbe, _PyJIT_OP_arith_Eq, ttp,
            _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyType_Type));
        _PyMethodCfg_SetBranch(tbe.m, jit_block_id(tbe.bid), is_pytype,
                               jit_block_id(l1_bid), jit_block_id(alt_bid));

        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, alt_bid, site->py_word, phase, NULL);
        _PyJitRef a_to = mj_emit_node(
                             &abe,
                             _PyJitB_val_AsObject(site_load_slot(site, &abe, obj_slot)),
                             _PyJIT_REP_PTR);
        _PyJitRef a_ttp = _PyMethodJit_BeLoadFieldCached(
            &abe, a_to, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        _PyJitRef a_ver = _PyMethodJit_BeLoadFieldCached(
            &abe, a_ttp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&abe, _PyJIT_OP_arith_Eq, a_ver,
                         _PyMethodJit_BeConst(&abe, _PyJIT_REP_I64,
                                              (int64_t)alt_meta_ver),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(abe.m, jit_block_id(abe.bid), jit_block_id(l1_bid));

        _PyMethodJit_BeInit(&probe_be, m, l1_bid, site->py_word, phase, NULL);
        p_to = mj_emit_node(
                   &probe_be,
                   _PyJitB_val_AsObject(site_load_slot(site, &probe_be, obj_slot)),
                   _PyJIT_REP_PTR);
        pbe = &probe_be;
    }

    MJL1ProbeSpec pspec = {
        .obj_slot = obj_slot,
        .tp_reload_kind = 1,
        .fallback_bid = fallback_bid,
        .want_meta = 1,
        .want_val = 1,
    };
    MJL1ProbeResult probe;
    if (_PyMethodSpecial_EmitTypeCacheL1Probe(m, site->py_word, phase, site, next_slot,
                                   pbe, p_to, name, &pspec, &probe) < 0) {
        return -1;
    }

    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, probe.hit_bid, site->py_word, phase, NULL);
    _PyJitRef val = mj_load_tpl(&hbe, probe.val_slot, _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    /* Stage borrowed val in ok_pslot for wrap_bid (fallback_bid overwrites it). */
    mj_store_tpl(&hbe, JIT_TPL_SLOT(ok_pslot), val);
    _PyJitRef meta = mj_load_tpl(&hbe, probe.meta_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, meta,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_CLASS_DIRECT_END),
                     wrap_bid) < 0) {
        return -1;
    }
    _PyJitRef res = _PyMethodJit_BeDup(&hbe, val);
    mj_store_tpl(&hbe, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(hbe.m, jit_block_id(hbe.bid), jit_block_id(ok_bid));

    /* Secondary check for built-in descriptor types that return self on a class
     * (PyWrapperDescr_Type, PyMemberDescr_Type, PyGetSetDescr_Type). */
    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, wrap_bid, site->py_word, phase, NULL);
    _PyJitRef wval = mj_load_tpl(&wbe, JIT_TPL_SLOT(ok_pslot), _PyJIT_REP_WORD);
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
    _PyJitRef wres = _PyMethodJit_BeDup(&wbe, wval);
    mj_store_tpl(&wbe, JIT_TPL_SLOT(ok_pslot), wres);
    _PyMethodCfg_SetJump(wbe.m, jit_block_id(wbe.bid), jit_block_id(ok_bid));
    return type_bid;
}

/* Inline combined-unicode probe-0 lookup in obj's materialized managed dict
 * (MANAGED_DICT_OFFSET) for a constant cached-hash str `name` (e.g. pydantic
 * BaseModel instances where inline values are invalidated and fields live in
 * a combined dict). Any collision, split/wide dict, or miss jumps to
 * fallback_bid. */
static int
emit_mdict_str_probe0(const MJInlineSite *site, MJBlockEmit *be,
                      _PyJitRef obj, PyObject *name,
                      int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid)
{
    Py_hash_t h = PyUnstable_Unicode_GET_CACHED_HASH(name);
    if (h == -1) {
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(fallback_bid));
        return 0;
    }
    _PyJitRef mdict = _PyMethodJit_BeLoadAtOff(
        be, obj, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, mdict,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dtp = _PyMethodJit_BeLoadFieldCached(
        be, mdict, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dtp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyDict_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        be, mdict, JIT_FIELD(Dict_values), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        be, mdict, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        be, keys, JIT_FIELD(DictKeys_kind), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)DICT_KEYS_UNICODE),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        be, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, log2,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 8),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(
        be, log2, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)h), &size);
    _PyJitRef ix_ptr = be_ptr_at_indexed_off(be, keys, slot, 0, 0);
    _PyJitRef ix = _PyMethodJit_BeLoadU8At(
        be, ix_ptr, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, ix,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 128),
                     fallback_bid) < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx dsctx = { .be = be, .fallback_bid = fallback_bid };
    _PyJitEmitSink dsink = mj_make_intrinsic_sink(&dsctx);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &dsink, keys, size, ix, 0, &key_disp, &val_disp);
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(
        be, ep_base, key_disp, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, me_key,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)name),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef me_val = _PyMethodJit_BeLoadAtOff(
        be, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, me_val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef res = _PyMethodJit_BeDup(be, me_val);
    mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
    return site->m->failed ? -1 : 0;
}

/* Inline conversion of a non-NULL borrowed PyObject* into an owned canonical
 * PyValue stored in ok_pslot, jumping to ok_bid:
 *   - Compact 1-digit PyLongObject -> inline int51 (0 C calls, 0 RC)
 *   - Non-NaN PyFloatObject -> inline float (0 C calls, 0 RC)
 *   - Non-number object -> immortal bit tag + own.Dup (0 C calls)
 *   - Cold slow path (big int / NaN float) -> val.FromObject + own.Dup. */
int
_PyMethodSpecial_EmitPointerObjToOwnedValue(
    MJMethod *m, uint32_t py_word, MJFramePhase phase,
    uint16_t *next_slot, MJBlockEmit *be, _PyJitRef ptr,
    int32_t ok_bid, int16_t ok_pslot)
{
#if defined(Py_GIL_DISABLED) || SIZEOF_VOID_P <= 4
    (void)py_word; (void)phase; (void)next_slot;
    _PyJitRef val = mj_emit_node(be, _PyJitB_val_FromObject(ptr), _PyJIT_REP_WORD);
    _PyJitRef res = _PyMethodJit_BeDup(be, val);
    mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 0;
#else
    static_assert(sizeof(digit) == 4,
                  "inline compact PyLong unbox assumes 32-bit digit");
    static_assert(_Py_IMMORTAL_MINIMUM_REFCNT == (1ULL << 31),
                  "inline pointer tag assumes bit 31 in ob_refcnt");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "inline pointer tag assumes 32-bit ob_refcnt");

    JitTplSlot ptr_slot_h = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, 1, &ptr_slot_h)) {
        _PyJitRef val = mj_emit_node(be, _PyJitB_val_FromObject(ptr), _PyJIT_REP_WORD);
        _PyJitRef res = _PyMethodJit_BeDup(be, val);
        mj_store_tpl(be, JIT_TPL_SLOT(ok_pslot), res);
        _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(ok_bid));
        return m->failed ? -1 : 0;
    }
    uint16_t ptr_slot = ptr_slot_h.idx;
    uint8_t base_cold = _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid));
    int32_t long_bid = _PyMethodCfg_AddBlock(m, -1, base_cold).v;
    int32_t not_long_bid = _PyMethodCfg_AddBlock(m, -1, base_cold).v;
    int32_t flt_bid = _PyMethodCfg_AddBlock(m, -1, base_cold).v;
    int32_t obj_bid = _PyMethodCfg_AddBlock(m, -1, base_cold).v;
    int32_t slow_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (long_bid < 0 || not_long_bid < 0 || flt_bid < 0 ||
        obj_bid < 0 || slow_bid < 0) {
        return -1;
    }
    mj_store_tpl(be, JIT_TPL_SLOT(ptr_slot), ptr);
    _PyJitRef ptp = _PyMethodJit_BeLoadFieldCached(
        be, ptr, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_long = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, ptp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyLong_Type));
    _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), is_long,
                           jit_block_id(long_bid), jit_block_id(not_long_bid));

    /* Compact 1-digit PyLongObject -> inline int51 */
    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, m, long_bid, py_word, phase, NULL);
    _PyJitRef lptr = mj_load_tpl(&lbe, JIT_TPL_SLOT(ptr_slot), _PyJIT_REP_PTR);
    _PyJitRef lv_tag = _PyMethodJit_BeLoadFieldCached(
        &lbe, lptr, JIT_FIELD(Long_lv_tag), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_LtU, lv_tag,
                     _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64,
                                          (int64_t)(2 << _PyLong_NON_SIZE_BITS)),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef sign_bits = be_arith_i64(
        &lbe, _PyJIT_OP_arith_And, lv_tag,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, (int64_t)_PyLong_SIGN_MASK));
    _PyJitRef sign = be_arith_i64(
        &lbe, _PyJIT_OP_arith_Sub,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 1), sign_bits);
    _PyJitRef d0 = _PyMethodJit_BeLoadFieldCached(
        &lbe, lptr, JIT_FIELD(Long_ob_digit), _PyJIT_REP_I64, 0);
    _PyJitRef iv = be_arith_i64(&lbe, _PyJIT_OP_arith_Mul, sign, d0);
    _PyJitRef lres = mj_emit_node(&lbe, _PyJitB_val_FromInlineInt(iv), _PyJIT_REP_WORD);
    mj_store_tpl(&lbe, JIT_TPL_SLOT(ok_pslot), lres);
    _PyMethodCfg_SetJump(lbe.m, jit_block_id(lbe.bid), jit_block_id(ok_bid));

    /* Not PyLong_Type: check PyFloat_Type vs general non-number object */
    MJBlockEmit nlbe;
    _PyMethodJit_BeInit(&nlbe, m, not_long_bid, py_word, phase, NULL);
    _PyJitRef nlptr = mj_load_tpl(&nlbe, JIT_TPL_SLOT(ptr_slot), _PyJIT_REP_PTR);
    _PyJitRef nltp = _PyMethodJit_BeLoadFieldCached(
        &nlbe, nlptr, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef is_flt = be_cmp_bool(
        &nlbe, _PyJIT_OP_arith_Eq, nltp,
        _PyMethodJit_BeConst(&nlbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyFloat_Type));
    _PyMethodCfg_SetBranch(nlbe.m, jit_block_id(nlbe.bid), is_flt,
                           jit_block_id(flt_bid), jit_block_id(obj_bid));

    /* Non-NaN PyFloatObject -> inline float */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, flt_bid, py_word, phase, NULL);
    _PyJitRef fptr = mj_load_tpl(&fbe, JIT_TPL_SLOT(ptr_slot), _PyJIT_REP_PTR);
    _PyJitRef d = _PyMethodJit_BeLoadFieldCached(
        &fbe, fptr, JIT_FIELD(Float_fval), _PyJIT_REP_F64, -1);
    _PyJitRef fres = mj_emit_checked_node(
        &fbe, _PyJitB_val_FloatWord(d, 0), _PyJIT_REP_WORD, slow_bid);
    if (fres == _PyJIT_NO_REF) {
        return -1;
    }
    mj_store_tpl(&fbe, JIT_TPL_SLOT(ok_pslot), fres);
    _PyMethodCfg_SetJump(fbe.m, jit_block_id(fbe.bid), jit_block_id(ok_bid));

    /* Non-number object: tag immortal bit from ob_refcnt bit 31, then own.Dup */
    MJBlockEmit obe;
    _PyMethodJit_BeInit(&obe, m, obj_bid, py_word, phase, NULL);
    _PyJitRef optr = mj_load_tpl(&obe, JIT_TPL_SLOT(ptr_slot), _PyJIT_REP_PTR);
    _PyJitRef optr_w = mj_load_tpl(&obe, JIT_TPL_SLOT(ptr_slot), _PyJIT_REP_WORD);
    _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
        &obe, optr, (int64_t)offsetof(PyObject, ob_refcnt));
    _PyJitRef imm = be_arith_i64(
        &obe, _PyJIT_OP_arith_Shr, rc32,
        _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, 31));
    _PyJitRef oword = mj_emit_node(&obe, _PyJitB_arith_Or(optr_w, imm), _PyJIT_REP_WORD);
    _PyJitRef ores = _PyMethodJit_BeDup(&obe, oword);
    mj_store_tpl(&obe, JIT_TPL_SLOT(ok_pslot), ores);
    _PyMethodCfg_SetJump(obe.m, jit_block_id(obe.bid), jit_block_id(ok_bid));

    /* Cold fallback for multi-digit PyLongObject / NaN PyFloatObject */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, py_word, phase, NULL);
    _PyJitRef sptr = mj_load_tpl(&sbe, JIT_TPL_SLOT(ptr_slot), _PyJIT_REP_PTR);
    _PyJitRef sval = mj_emit_node(&sbe, _PyJitB_val_FromObject(sptr), _PyJIT_REP_WORD);
    _PyJitRef sres = _PyMethodJit_BeDup(&sbe, sval);
    mj_store_tpl(&sbe, JIT_TPL_SLOT(ok_pslot), sres);
    _PyMethodCfg_SetJump(sbe.m, jit_block_id(sbe.bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 0;
#endif
}

/* Shared inline-values slot guard + load: guards values->valid != 0 (-> invalid_bid),
 * index < values->capacity (-> missing_bid), and values->values[index] != 0 (-> missing_bid).
 * When `ix_ref == _PyJIT_NO_REF`, uses constant `ix_const`; otherwise uses `ix_ref`. */
static int
emit_inline_values_slot_guard_load(MJBlockEmit *be, _PyJitRef values,
                                   uint32_t ix_const, _PyJitRef ix_ref,
                                   int32_t invalid_bid, int32_t missing_bid,
                                   _PyJitRef *out_val)
{
    _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
        be, values, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     invalid_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadFieldCached(
        be, values, JIT_FIELD(InlineValues_capacity), _PyJIT_REP_I64, -1);
    _PyJitRef idx = (ix_ref != _PyJIT_NO_REF)
        ? ix_ref
        : _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)ix_const);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, idx, cap, missing_bid) < 0) {
        return -1;
    }
    _PyJitRef val = (ix_ref != _PyJIT_NO_REF)
        ? _PyMethodJit_BeLoadFieldIndexed(
              be, values, ix_ref, JIT_FIELD(InlineValues_values), _PyJIT_REP_WORD)
        : _PyMethodJit_BeLoadFieldCached(
              be, values, JIT_FIELD(InlineValues_values), _PyJIT_REP_WORD,
              (int64_t)ix_const);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0),
                     missing_bid) < 0) {
        return -1;
    }
    *out_val = val;
    return 0;
}

/* Shared PyMemberDef load emitter across mono, PIC, BaseSlot, and L1.
 * When `offset_ref != _PyJIT_NO_REF` (L1 dynamic PyMemberDef), computes
 * `base = AddressAt(obj, offset_ref)` and uses displacement 0. */
static int
emit_member_load(const MJInlineSite *site, MJFramePhase phase,
                 uint16_t *next_slot, MJBlockEmit *rbe, _PyJitRef obj,
                 MJAttrPicKind kind, int64_t offset_const, _PyJitRef offset_ref,
                 uint8_t allow_none, uint8_t after_items,
                 int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    _PyJitRef base = obj;
    int64_t off = offset_const;
    if (offset_ref != _PyJIT_NO_REF) {
        base = mj_emit_node(rbe, _PyJitB_obj_AddressAt(obj, offset_ref), _PyJIT_REP_PTR);
        off = 0;
    }
    else if (after_items) {
        _PyJitRef n = _PyMethodJit_BeLoadFieldCached(
            rbe, obj, JIT_FIELD(VarObject_size), _PyJIT_REP_I64, -1);
        base = be_ptr_at_indexed_off(rbe, obj, n, 3, off);
        off = 0;
    }

    if (kind == MJ_PIC_MEMBER_VAL || kind == MJ_PIC_MEMBER_OBJ) {
        int32_t absent_bid = fallback_bid;
        if (allow_none) {
            absent_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
            if (absent_bid < 0) {
                return -1;
            }
            MJBlockEmit abe;
            _PyMethodJit_BeInit(&abe, m, absent_bid, site->py_word, phase, NULL);
            mj_store_tpl(&abe, JIT_TPL_SLOT(ok_pslot),
                _PyMethodJit_BeConst(&abe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
            _PyMethodCfg_SetJump(abe.m, jit_block_id(abe.bid), jit_block_id(ok_bid));
        }
        if (kind == MJ_PIC_MEMBER_VAL) {
            _PyJitRef val = _PyMethodJit_BeLoadAtOff(
                rbe, base, off, _PyJIT_REP_WORD);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, val,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, 0),
                             absent_bid) < 0) {
                return -1;
            }
            _PyJitRef res = _PyMethodJit_BeDup(rbe, val);
            mj_store_tpl(rbe, JIT_TPL_SLOT(ok_pslot), res);
            _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ok_bid));
            return m->failed ? -1 : 0;
        }
        _PyJitRef ptr = _PyMethodJit_BeLoadAtOff(
            rbe, base, off, _PyJIT_REP_PTR);
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, ptr,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_PTR, 0),
                         absent_bid) < 0) {
            return -1;
        }
        return _PyMethodSpecial_EmitPointerObjToOwnedValue(
            m, site->py_word, phase, next_slot, rbe, ptr, ok_bid, ok_pslot);
    }

    _PyJitRef res;
    if (kind == MJ_PIC_MEMBER_DOUBLE) {
        _PyJitRef d = _PyMethodJit_BeLoadAtOff(rbe, base, off, _PyJIT_REP_F64);
        res = mj_emit_checked_node(
            rbe, _PyJitB_val_FloatWord(d, 0), _PyJIT_REP_WORD, fallback_bid);
        if (res == _PyJIT_NO_REF) {
            return -1;
        }
    }
    else if (kind == MJ_PIC_MEMBER_I64) {
        _PyJitRef iv = _PyMethodJit_BeLoadAtOff(rbe, base, off, _PyJIT_REP_I64);
        if (be_guard_box_inline_i64(rbe, iv, fallback_bid, &res) < 0) {
            return -1;
        }
    }
    else if (kind == MJ_PIC_MEMBER_I32) {
        _PyJitRef u32 = _PyMethodJit_BeLoadU32At(rbe, base, off);
        _PyJitRef iv = be_sign_extend_u32_to_i64(rbe, u32);
        res = mj_emit_node(rbe, _PyJitB_val_FromInlineInt(iv), _PyJIT_REP_WORD);
    }
    else {
        _PyJitRef b = _PyMethodJit_BeLoadU8At(rbe, base, off);
        _PyJitRef nz = be_cmp_bool(
            rbe, _PyJIT_OP_arith_Ne, b,
            _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0));
        res = mj_emit_node(
                  rbe,
                  _PyJitB_val_TruthObject(nz, _PyMethodJit_BeConst(rbe, _PyJIT_REP_BOOL, 0)),
                  _PyJIT_REP_WORD);
    }
    mj_store_tpl(rbe, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 0;
}

/* Emit the body of a single matched GetAttr PIC row in `rbe`. */
static int
emit_getattr_pic_row(const MJInlineSite *site, MJFramePhase phase,
                     uint16_t *next_slot,
                     MJBlockEmit *rbe, const MJAttrPicRow *row, int obj_slot,
                     PyObject *name,
                     int32_t ok_bid, int16_t ok_pslot, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    if (row->kind == MJ_PIC_NO_DICT_VAL) {
        _PyJitRef cv = _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, row->class_val);
        _PyJitRef res = _PyMethodJit_BeDup(rbe, cv);
        mj_store_tpl(rbe, JIT_TPL_SLOT(ok_pslot), res);
        _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ok_bid));
        return m->failed ? -1 : 0;
    }
    _PyJitRef obj = mj_emit_node(rbe, _PyJitB_val_AsObject(site_load_slot(site, rbe, obj_slot)),
                        _PyJIT_REP_PTR);

    switch (row->kind) {
        case MJ_PIC_INLINE_SLOT: {
            int32_t null_bid = fallback_bid;
            if (row->class_val != 0) {
                null_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
                if (null_bid < 0) {
                    return -1;
                }
                MJBlockEmit nbe;
                _PyMethodJit_BeInit(&nbe, m, null_bid, site->py_word, phase, NULL);
                _PyJitRef cv = _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD, row->class_val);
                _PyJitRef res = _PyMethodJit_BeDup(&nbe, cv);
                mj_store_tpl(&nbe, JIT_TPL_SLOT(ok_pslot), res);
                _PyMethodCfg_SetJump(nbe.m, jit_block_id(nbe.bid), jit_block_id(ok_bid));
            }
            _PyJitRef values = mj_emit_node(
                                   rbe,
                                   _PyJitB_obj_AddressAt(obj, _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize)),
                                   _PyJIT_REP_PTR);
            _PyJitRef val = _PyJIT_NO_REF;
            if (emit_inline_values_slot_guard_load(rbe, values, row->ix, _PyJIT_NO_REF,
                                                   fallback_bid, null_bid, &val) < 0) {
                return -1;
            }
            _PyJitRef res = _PyMethodJit_BeDup(rbe, val);
            mj_store_tpl(rbe, JIT_TPL_SLOT(ok_pslot), res);
            _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ok_bid));
            return m->failed ? -1 : 0;
        }
        case MJ_PIC_NOT_IN_KEYS_VAL: {
            _PyJitRef values = mj_emit_node(
                                   rbe,
                                   _PyJitB_obj_AddressAt(obj, _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize)),
                                   _PyJIT_REP_PTR);
            _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
                rbe, values, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                             fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef cv = _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, row->class_val);
            _PyJitRef res = _PyMethodJit_BeDup(rbe, cv);
            mj_store_tpl(rbe, JIT_TPL_SLOT(ok_pslot), res);
            _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ok_bid));
            return m->failed ? -1 : 0;
        }
        case MJ_PIC_MANAGED_DICT_PROBE: {
            return emit_mdict_str_probe0(site, rbe, obj, name,
                                         ok_bid, ok_pslot, fallback_bid);
        }
        case MJ_PIC_MEMBER_VAL:
        case MJ_PIC_MEMBER_OBJ:
        case MJ_PIC_MEMBER_DOUBLE:
        case MJ_PIC_MEMBER_I64:
        case MJ_PIC_MEMBER_I32:
        case MJ_PIC_MEMBER_BOOL:
            return emit_member_load(site, phase, next_slot, rbe, obj,
                                    row->kind, row->member_offset, _PyJIT_NO_REF,
                                    row->allow_none, row->after_items,
                                    ok_bid, ok_pslot, fallback_bid);
        case MJ_PIC_PROPERTY: {
            if (_PyMethodJit_KeepalivePin(m, (PyObject *)row->prop_fget) < 0) {
                return -1;
            }
            _PyJitRef tstate = _PyMethodJit_BeThread(rbe);
            _PyJitRef frame = _PyMethodJit_BeFrame(rbe);
            _PyJitRef zptr = _PyMethodJit_BeConst(rbe, _PyJIT_REP_PTR, 0);
            _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
                rbe, tstate, JIT_FIELD(Thread_interp), _PyJIT_REP_PTR, -1);
            _PyJitRef evf = _PyMethodJit_BeLoadAtOff(
                rbe, interp, (int64_t)offsetof(PyInterpreterState, eval_frame),
                _PyJIT_REP_PTR);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Eq, evf, zptr, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef rc_ok = mj_emit_node(
                rbe, _PyJitB_frame_RecursionClear(tstate), _PyJIT_REP_BOOL);
            if (_PyMethodJit_BeEmitGuard(rbe, rc_ok, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef fn_ptr = _PyMethodJit_BeConst(
                rbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)row->prop_fget);
            _PyJitRef fver = _PyMethodJit_BeLoadFieldCached(
                rbe, fn_ptr, JIT_FIELD(Function_version), _PyJIT_REP_I64, -1);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Eq, fver,
                             _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64,
                                                  (int64_t)row->prop_fver),
                             fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef vvc = _PyMethodJit_BeLoadAtOff(
                rbe, fn_ptr,
                (int64_t)offsetof(PyFunctionObject, func_value_vectorcall),
                _PyJIT_REP_PTR);
            if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, vvc, zptr, fallback_bid) < 0) {
                return -1;
            }
            int64_t need_bytes = (int64_t)(offsetof(_PyInterpreterFrame, slots) +
                                           (size_t)row->prop_nslots * sizeof(PyValue));
            if (_PyMethodJit_BeEmitFrameSpaceGuard(rbe, tstate, need_bytes,
                                                   fallback_bid) < 0) {
                return -1;
            }

            /* Commit: allocate 1-arg getter frame and enter fast_call. */
            _PyJitRef child = be_emit_frame_allocate(
                rbe, tstate, (int)row->prop_nslots, 1, row->prop_exec);
            _PyJitRef fn_word = _PyMethodJit_BeConst(
                rbe, _PyJIT_REP_WORD,
                (int64_t)_PyValue_Word(PyValue_FromObjectBorrow((PyObject *)row->prop_fget)));
            _PyJitRef fn_owned = _PyMethodJit_BeDup(rbe, fn_word);
            _PyJitRef code_ref = _PyMethodJit_BeConst(
                rbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)row->prop_exec->code);
            _PyJitRef words_ref = _PyMethodJit_BeConst(
                rbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)row->prop_exec->words);
            _PyMethodJit_BeInitChildFrameHeader(
                rbe, child, frame, code_ref, words_ref, fn_owned, 0);
            _PyJitRef recv_owned = _PyMethodJit_BeDup(
                rbe, site_load_slot(site, rbe, obj_slot));
            _PyMethodJit_BeInitField(rbe, child, JIT_FIELD(Frame_slots), 0, recv_owned);

            uint32_t pw = site->py_word;
            _PyIRWord head = m->words[pw];
            uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
            uint16_t discard_slot = (uint16_t)_PyFrame_DiscardSlotForCodeObject(m->code);
            JitBlockId rbid = jit_block_id(rbe->bid);
            int use_fast = (m->tier == MJ_TIER_OPT && !_PyMethodCfg_IsCold(m, rbid));
            _PyMethodJit_BeLinkCalleeFrame(
                rbe, tstate, frame, child,
                use_fast ? -1 : (int)discard_slot, IR_COMPLETE_HEAD);
            _PyMethodJit_BePublishIp(rbe);
            _PyMethodCfg_SetExitDispatch(m, rbid, child, words_ref, 1);
            if (use_fast) {
                MJTermDispatch dp = *_PyMethodCfg_TermDispatch(m, rbid);
                dp.fast_call = 1;
                dp.post_kind = MJ_FC_POST_PROPERTY;
                dp.call_w = pw;
                dp.ret_w = pw + wlen;
                dp.dst_slot = (uint16_t)IR_A(head);
                dp.aux_slot = (head & IR_F_LOCAL_B)
                    ? UINT16_MAX : (uint16_t)IR_B(head);
                dp.bail_return_slot = discard_slot;
                if (row->prop_exec->code != NULL &&
                    _PyMethodPlan_CodeCanFastEntry(row->prop_exec)) {
                    dp.direct_callee = row->prop_exec->code->_co_exec;
                }
                _PyMethodCfg_UpdateDispatch(m, rbid, &dp);
            }
            return m->failed ? -1 : 0;
        }
        default:
            Py_UNREACHABLE();
    }
}

/* Emit the body of a single matched GetMethod PIC row in `rbe`. */
static int
emit_getmethod_pic_row(const MJInlineSite *site, MJBlockEmit *rbe,
                       const MJAttrPicRow *row, int obj_slot,
                       int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                       int32_t fallback_bid)
{
    _PyJitRef rv = site_load_slot(site, rbe, obj_slot);
    if (row->kind == MJ_PIC_METHOD_INLINE_SLOT) {
        _PyJitRef ro = mj_emit_node(rbe, _PyJitB_val_AsObject(rv), _PyJIT_REP_PTR);
        _PyJitRef vals = mj_emit_node(
                             rbe,
                             _PyJitB_obj_AddressAt(ro, _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize)),
                             _PyJIT_REP_PTR);
        _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
            rbe, vals, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        int32_t ret_bid = _PyMethodCfg_AddBlock(site->m, -1, _PyMethodCfg_IsCold(rbe->m, jit_block_id(rbe->bid))).v;
        if (ret_bid < 0) {
            return -1;
        }
        _PyJitRef cap = _PyMethodJit_BeLoadFieldCached(
            rbe, vals, JIT_FIELD(InlineValues_capacity), _PyJIT_REP_I64, -1);
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_LtU,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->ix),
                         cap, ret_bid) < 0) {
            return -1;
        }
        _PyJitRef slot_val = _PyMethodJit_BeLoadFieldCached(
            rbe, vals, JIT_FIELD(InlineValues_values), _PyJIT_REP_WORD,
            (int64_t)row->ix);
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_Eq, slot_val,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ret_bid));

        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, site->m, ret_bid, site->py_word,
                            rbe->frame_phase, NULL);
        _PyJitRef drv = site_load_slot(site, &dbe, obj_slot);
        _PyJitRef m_dup = _PyMethodJit_BeDup(
            &dbe, _PyMethodJit_BeConst(&dbe, _PyJIT_REP_WORD, row->class_val));
        _PyJitRef s_dup = _PyMethodJit_BeDup(&dbe, drv);
        mj_store_tpl(&dbe, JIT_TPL_SLOT(ok_pslot), m_dup);
        mj_store_tpl(&dbe, JIT_TPL_SLOT(ok_sslot), s_dup);
        _PyMethodCfg_SetJump(dbe.m, jit_block_id(dbe.bid), jit_block_id(ok_bid));
        return site->m->failed ? -1 : 0;
    }
    if (row->kind == MJ_PIC_METHOD_VALUES) {
        _PyJitRef ro = mj_emit_node(rbe, _PyJitB_val_AsObject(rv), _PyJIT_REP_PTR);
        _PyJitRef vals = mj_emit_node(
                             rbe,
                             _PyJitB_obj_AddressAt(ro, _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize)),
                             _PyJIT_REP_PTR);
        _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
            rbe, vals, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
        if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                         _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef m_dup = _PyMethodJit_BeDup(
        rbe, _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, row->class_val));
    _PyJitRef s_dup = _PyMethodJit_BeDup(rbe, rv);
    mj_store_tpl(rbe, JIT_TPL_SLOT(ok_pslot), m_dup);
    mj_store_tpl(rbe, JIT_TPL_SLOT(ok_sslot), s_dup);
    _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ok_bid));
    return site->m->failed ? -1 : 0;
}


/* Branchlessly compute the address of the value slot for an already-validated
 * AttrWrite.Hint entry: &dict->ma_values->values[ix] when split, else
 * &entry->me_value when combined. */
static _PyJitRef
be_emit_hinted_slot_addr(MJBlockEmit *be, _PyJitRef dict_ref,
                         _PyJitRef entry_ref, _PyJitRef ix_ref)
{
    _PyJitRef mv = _PyMethodJit_BeLoadFieldCached(
        be, dict_ref, JIT_FIELD(Dict_values), _PyJIT_REP_PTR, -1);
    _PyJitRef is_comb = mj_emit_node(
                            be,
                            _PyJitB_arith_Eq(mv, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0)),
                            _PyJIT_REP_BOOL);
    _PyJitRef mask_comb = mj_emit_node(
                              be,
                              _PyJitB_arith_Sub(_PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), is_comb),
                              _PyJIT_REP_I64);
    int64_t vals_off =
        (int64_t)_PyJit_Fields[_PyJIT_FIELD_InlineValues_values].offset;
    int64_t entry_val_off =
        (int64_t)_PyJit_Fields[_PyJIT_FIELD_UnicodeEntry_value].offset;
    _PyJitRef split_addr = be_ptr_at_indexed_off(be, mv, ix_ref, 3, vals_off);
    _PyJitRef comb_addr = mj_emit_node(
                              be,
                              _PyJitB_obj_AddressAt(entry_ref, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, entry_val_off)),
                              _PyJIT_REP_PTR);
    _PyJitRef diff = mj_emit_node(be, _PyJitB_arith_Xor(split_addr, comb_addr), _PyJIT_REP_PTR);
    _PyJitRef masked = mj_emit_node(be, _PyJitB_arith_And(diff, mask_comb), _PyJIT_REP_PTR);
    return mj_emit_node(be, _PyJitB_arith_Xor(split_addr, masked), _PyJIT_REP_PTR);
}

_PyJitRef
_PyMethodSpecial_EmitHintedValuePresent(MJBlockEmit *be, _PyJitRef dict_ref,
                                        _PyJitRef entry_ref, _PyJitRef ix_ref)
{
    _PyJitRef slot_addr = be_emit_hinted_slot_addr(be, dict_ref, entry_ref, ix_ref);
    _PyJitRef val = _PyMethodJit_BeLoadAtOff(be, slot_addr, 0, _PyJIT_REP_WORD);
    return mj_emit_node(be, _PyJitB_arith_Ne(val, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0)),
               _PyJIT_REP_BOOL);
}

int
_PyMethodSpecial_TryInlineStoreHinted(const MJInlineSite *site,
                                      uint16_t *next_slot,
                                      MJBlockEmit *be, const _PyJitRef *args,
                                      const _PyFbHeader *fh,
                                      int32_t hit_bid, int16_t hit_pslot,
                                      int32_t slow_bid)
{
#ifdef Py_GIL_DISABLED
    (void)site; (void)next_slot; (void)be; (void)args; (void)fh;
    (void)hit_bid; (void)hit_pslot; (void)slow_bid;
    return 0;
#else
    MJMethod *m = site->m;
    if (fh == NULL || fh->kind != FB_ATTR ||
        _PyIR_DeclaredArm(site->handler) != ROP_HANDLER_AttrWrite_Hint ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 8)
    {
        return 0;
    }
    _PyJitRef v_ref = args[0];
    _PyJitRef x_ref = args[3];
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    int x_is_inline_const =
        (x_ref < sp.n && sp.ins[x_ref].op == _PyJIT_OP_core_Const &&
         !PyValue_IsObject((PyValue){(uintptr_t)sp.ins[x_ref].imm}));
#ifdef _Py_NO_GC_HEAD
    JitTplSlot tpl_base_h = JIT_TPL_SLOT_NONE;
    if (!x_is_inline_const && !special_try_alloc_tpl(m, next_slot, 2, &tpl_base_h)) {
        return 0;
    }
    uint16_t tpl_base = tpl_base_h.idx;
#endif

    /* Reconstruct dict and entry using the exact validated recipe offset from
     * args[2] (never re-reading live fb->offset, which can change if an inlined
     * callee's feedback transitions to FB_POLY/FB_MEGA!). */
    _PyJitRef ro = mj_emit_node(be, _PyJitB_val_AsObject(v_ref), _PyJIT_REP_PTR);
    _PyJitRef mdp = mj_emit_node(
                        be,
                        _PyJitB_obj_AddressAt(ro, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)MANAGED_DICT_OFFSET)),
                        _PyJIT_REP_PTR);
    _PyJitRef dict_ref = _PyMethodJit_BeLoadFieldCached(
        be, mdp, JIT_FIELD(ManagedDictPointer_dict), _PyJIT_REP_PTR, -1);
    _PyJitRef ix_ref = _PyMethodJit_BeLoadFieldCached(
        be, args[2], JIT_FIELD(AttrRecipe_offset), _PyJIT_REP_I64, -1);
    _PyJitRef dk_ref = _PyMethodJit_BeLoadFieldCached(
        be, dict_ref, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef idx_bytes = _PyMethodJit_BeLoadFieldCached(
        be, dk_ref, JIT_FIELD(DictKeys_index_bytes), _PyJIT_REP_I64, -1);
    _PyJitRef idx_sz = be_arith_i64(
        be, _PyJIT_OP_arith_Shl,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1), idx_bytes);
    _PyJitRef entries_base = be_ptr_at_indexed_off(
        be, dk_ref, idx_sz, 0, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    _PyJitRef entry_ref = be_ptr_at_indexed_off(be, entries_base, ix_ref, 4, 0);
    _PyJitRef slot_addr = be_emit_hinted_slot_addr(be, dict_ref, entry_ref, ix_ref);

#ifdef _Py_NO_GC_HEAD
    if (!x_is_inline_const) {
        uint16_t addr_tpl = tpl_base;
        uint16_t val_tpl = (uint16_t)(tpl_base + 1u);
        mj_store_tpl(be, JIT_TPL_SLOT(addr_tpl), slot_addr);
        mj_store_tpl(be, JIT_TPL_SLOT(val_tpl), x_ref);
        int32_t store_bid = _PyMethodCfg_AddBlock(m, -1, _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid))).v;
        int32_t untracked_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (store_bid < 0 || untracked_bid < 0) {
            return -1;
        }
        if (_PyMethodSpecial_GuardDictStoreTracked(
                be, dict_ref, x_ref, 0, store_bid, untracked_bid) < 0)
        {
            return -1;
        }

        MJBlockEmit ube;
        _PyMethodJit_BeInit(&ube, m, untracked_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef ux = mj_load_tpl(&ube, JIT_TPL_SLOT(val_tpl), _PyJIT_REP_WORD);
        _PyJitRef ux_obj = mj_emit_node(&ube, _PyJitB_val_AsObject(ux), _PyJIT_REP_PTR);
        if (_PyMethodSpecial_GuardObjFlagBits(
                &ube, ux_obj, _PyJIT_FIELD_Object_ob_flags,
                (int64_t)_Py_OBJ_HAVE_GC, _PyJIT_OP_arith_Eq, slow_bid) < 0)
        {
            return -1;
        }
        _PyMethodCfg_SetJump(ube.m, jit_block_id(ube.bid), jit_block_id(store_bid));

        MJBlockEmit sbe;
        _PyMethodJit_BeInit(&sbe, m, store_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef s_addr = mj_load_tpl(&sbe, JIT_TPL_SLOT(addr_tpl), _PyJIT_REP_PTR);
        _PyJitRef s_val = mj_load_tpl(&sbe, JIT_TPL_SLOT(val_tpl), _PyJIT_REP_WORD);
        _PyMethodSpecial_EmitDictOverwriteAt(
            &sbe, s_addr, 0, s_val, MJ_DICT_OLD_RETURN_OWNED, hit_pslot);
        _PyMethodCfg_SetJump(sbe.m, jit_block_id(sbe.bid), jit_block_id(hit_bid));
        return m->failed ? -1 : 1;
    }
#endif

    _PyMethodSpecial_EmitDictOverwriteAt(
        be, slot_addr, 0, x_ref, MJ_DICT_OLD_RETURN_OWNED, hit_pslot);
    _PyMethodCfg_SetJump(be->m, jit_block_id(be->bid), jit_block_id(hit_bid));
    return m->failed ? -1 : 1;
#endif
}

#ifndef Py_GIL_DISABLED
static int
emit_materialized_split_setattr_block(const MJInlineSite *site, int32_t split_bid,
                                      MJFramePhase frame_phase,
                                      int obj_slot, int val_slot,
                                      int val_is_const, int64_t val_const_word,
                                      int64_t fixed_basicsize, int64_t fixed_ix,
                                      int meta_slot, int is_bsize16,
                                      int32_t ok_bid, int32_t fallback_bid)
{
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, site->m, split_bid, site->py_word, frame_phase, NULL);
    _PyJitRef s_ro = mj_emit_node(&sbe, _PyJitB_val_AsObject(site_load_slot(site, &sbe, obj_slot)),
                         _PyJIT_REP_PTR);
    _PyJitRef s_mdict = _PyMethodJit_BeLoadAtOff(
        &sbe, s_ro, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    _PyJitRef s_mv = _PyMethodJit_BeLoadFieldCached(
        &sbe, s_mdict, JIT_FIELD(Dict_values), _PyJIT_REP_PTR, -1);
    _PyJitRef s_vals = (meta_slot >= 0)
        ? be_emit_obj_inline_values_ptr(&sbe, s_ro, is_bsize16)
        : be_ptr_at_indexed_off(
              &sbe, s_ro, _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, fixed_basicsize),
              0, 0);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_Eq, s_mv, s_vals, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
        &sbe, s_vals, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0)
    {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadFieldCached(
        &sbe, s_vals, JIT_FIELD(InlineValues_capacity), _PyJIT_REP_I64, -1);
    _PyJitRef s_old;
    _PyJitRef s_ix = _PyJIT_NO_REF;
    if (meta_slot >= 0) {
        _PyJitRef meta = mj_load_tpl(&sbe, JIT_TPL_SLOT(meta_slot), _PyJIT_REP_I64);
        s_ix = is_bsize16
            ? meta
            : be_arith_i64(&sbe, _PyJIT_OP_arith_And, meta,
                           _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64,
                                                (int64_t)_Py_TYPECACHE_META_IX_MASK));
        if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, s_ix, cap, fallback_bid) < 0) {
            return -1;
        }
        s_old = _PyMethodJit_BeLoadFieldIndexed(
            &sbe, s_vals, s_ix, JIT_FIELD(InlineValues_values), _PyJIT_REP_WORD);
    }
    else {
        if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU,
                         _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, fixed_ix),
                         cap, fallback_bid) < 0)
        {
            return -1;
        }
        s_old = _PyMethodJit_BeLoadFieldCached(
            &sbe, s_vals, JIT_FIELD(InlineValues_values),
            _PyJIT_REP_WORD, fixed_ix);
    }
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_Ne, s_old,
                     _PyMethodJit_BeConst(&sbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0)
    {
        return -1;
    }
    _PyJitRef s_new = _PyMethodJit_BeDup(
        &sbe,
        val_is_const
            ? _PyMethodJit_BeConst(&sbe, _PyJIT_REP_WORD, val_const_word)
            : site_load_slot(site, &sbe, val_slot));
    if (meta_slot >= 0) {
        _PyMethodJit_BeInitFieldIndexed(
            &sbe, s_vals, s_ix, JIT_FIELD(InlineValues_values), s_new);
    }
    else {
        _PyMethodJit_BeInitField(
            &sbe, s_vals, JIT_FIELD(InlineValues_values), fixed_ix, s_new);
    }
    _PyMethodSpecial_DisposeDictOldValue(
        &sbe, s_old,
        site->ic != NULL ? MJ_DICT_OLD_CLOSE_NODRAIN : MJ_DICT_OLD_CLOSE, -1);
    _PyMethodCfg_SetJump(sbe.m, jit_block_id(sbe.bid), jit_block_id(ok_bid));
    return site->m->failed ? -1 : 0;
}

static int
emit_materialized_comb_setattr_block(const MJInlineSite *site, int32_t comb_bid,
                                     MJFramePhase frame_phase,
                                     int obj_slot, int val_slot,
                                     int val_is_const, int64_t val_const_word,
                                     PyObject *name,
                                     int32_t ok_bid, int32_t fallback_bid)
{
    Py_hash_t h = PyUnstable_Unicode_GET_CACHED_HASH(name);
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, site->m, comb_bid, site->py_word, frame_phase, NULL);
    _PyJitRef c_ro = mj_emit_node(&cbe, _PyJitB_val_AsObject(site_load_slot(site, &cbe, obj_slot)),
                         _PyJIT_REP_PTR);
    _PyJitRef c_mdict = _PyMethodJit_BeLoadAtOff(
        &cbe, c_ro, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &cbe, c_mdict, JIT_FIELD(Dict_keys), _PyJIT_REP_PTR, -1);
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        &cbe, keys, JIT_FIELD(DictKeys_kind), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&cbe, _PyJIT_OP_arith_Eq, dk_kind,
                     _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64,
                                          (int64_t)DICT_KEYS_UNICODE),
                     fallback_bid) < 0)
    {
        return -1;
    }
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &cbe, keys, JIT_FIELD(DictKeys_log2_size), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&cbe, _PyJIT_OP_arith_LtU, log2,
                     _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 8),
                     fallback_bid) < 0)
    {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(
        &cbe, log2, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)h),
        &size);
    _PyJitRef ix_ptr = be_ptr_at_indexed_off(&cbe, keys, slot, 0, 0);
    _PyJitRef ix = _PyMethodJit_BeLoadU8At(
        &cbe, ix_ptr, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    if (be_guard_cmp(&cbe, _PyJIT_OP_arith_LtU, ix,
                     _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 128),
                     fallback_bid) < 0)
    {
        return -1;
    }
    MJIntrinsicSinkCtx dsctx = { .be = &cbe, .fallback_bid = fallback_bid };
    _PyJitEmitSink dsink = mj_make_intrinsic_sink(&dsctx);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &dsink, keys, size, ix, 0, &key_disp, &val_disp);
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(
        &cbe, ep_base, key_disp, _PyJIT_REP_PTR);
    if (be_guard_cmp(&cbe, _PyJIT_OP_arith_Eq, me_key,
                     _PyMethodJit_BeConst(&cbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)name),
                     fallback_bid) < 0)
    {
        return -1;
    }
    _PyJitRef c_old = _PyMethodJit_BeLoadAtOff(
        &cbe, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&cbe, _PyJIT_OP_arith_Ne, c_old,
                     _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0)
    {
        return -1;
    }
    _PyJitRef c_new = _PyMethodJit_BeDup(
        &cbe,
        val_is_const
            ? _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, val_const_word)
            : site_load_slot(site, &cbe, val_slot));
    _PyMethodJit_BeStoreOwnedAtOff(&cbe, ep_base, val_disp, c_new);
    _PyMethodSpecial_DisposeDictOldValue(
        &cbe, c_old,
        site->ic != NULL ? MJ_DICT_OLD_CLOSE_NODRAIN : MJ_DICT_OLD_CLOSE, -1);
    _PyMethodCfg_SetJump(cbe.m, jit_block_id(cbe.bid), jit_block_id(ok_bid));
    return site->m->failed ? -1 : 0;
}
#endif

/* Guarded fast path for AttrWrite on instances with a materialized
 * MANAGED_DICT (split-table alias of inline values, or probe-0 combined
 * Unicode dict overwrite for an existing key). Preserves exact refcounts,
 * dict-watcher checks, and _Py_NO_GC_HEAD tracking. */
static int32_t
emit_materialized_dict_setattr_block(const MJInlineSite *site,
                                     MJFramePhase frame_phase,
                                     int obj_slot, int val_slot,
                                     int val_is_const, int64_t val_const_word,
                                     PyObject *name,
                                     int64_t fixed_basicsize, int64_t fixed_ix,
                                     int meta_slot, int is_bsize16,
                                     int32_t ok_bid, int32_t fallback_bid)
{
#ifdef Py_GIL_DISABLED
    (void)site; (void)frame_phase; (void)obj_slot; (void)val_slot;
    (void)val_is_const; (void)val_const_word; (void)name;
    (void)fixed_basicsize; (void)fixed_ix; (void)meta_slot; (void)is_bsize16;
    (void)ok_bid;
    return fallback_bid;
#else
    MJMethod *m = site->m;
    int32_t mdict_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t dispatch_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t split_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (mdict_bid < 0 || dispatch_bid < 0 || split_bid < 0) {
        return -1;
    }

    int can_comb = (name != NULL && PyUnicode_CheckExact(name) &&
                    PyUnstable_Unicode_GET_CACHED_HASH(name) != -1);
    int32_t comb_bid = can_comb ? _PyMethodCfg_AddBlock(m, -1, 1).v : fallback_bid;
    if (comb_bid < 0) {
        return -1;
    }

    /* Block 1: guard exact PyDict_Type, unwatched dict, and GC tracking. */
    MJBlockEmit mbe;
    _PyMethodJit_BeInit(&mbe, m, mdict_bid, site->py_word, frame_phase, NULL);
    _PyJitRef ro = mj_emit_node(&mbe, _PyJitB_val_AsObject(site_load_slot(site, &mbe, obj_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef mdict = _PyMethodJit_BeLoadAtOff(
        &mbe, ro, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    if (_PyMethodSpecial_GuardDictExactUnwatched(&mbe, mdict, fallback_bid) < 0) {
        return -1;
    }

#ifdef _Py_NO_GC_HEAD
    int val_is_inline_const =
        (val_is_const && !PyValue_IsObject((PyValue){(uintptr_t)val_const_word}));
    if (!val_is_inline_const) {
        int32_t untracked_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (untracked_bid < 0) {
            return -1;
        }
        _PyJitRef mv_val = val_is_const
            ? _PyJIT_NO_REF : site_load_slot(site, &mbe, val_slot);
        if (_PyMethodSpecial_GuardDictStoreTracked(
                &mbe, mdict, mv_val, val_is_const,
                dispatch_bid, untracked_bid) < 0)
        {
            return -1;
        }

        MJBlockEmit ube;
        _PyMethodJit_BeInit(&ube, m, untracked_bid, site->py_word,
                            frame_phase, NULL);
        _PyJitRef uv = val_is_const
            ? _PyMethodJit_BeConst(&ube, _PyJIT_REP_WORD, val_const_word)
            : site_load_slot(site, &ube, val_slot);
        _PyJitRef uv_obj = mj_emit_node(&ube, _PyJitB_val_AsObject(uv), _PyJIT_REP_PTR);
        if (_PyMethodSpecial_GuardObjFlagBits(
                &ube, uv_obj, _PyJIT_FIELD_Object_ob_flags,
                (int64_t)_Py_OBJ_HAVE_GC, _PyJIT_OP_arith_Eq, fallback_bid) < 0)
        {
            return -1;
        }
        _PyMethodCfg_SetJump(ube.m, jit_block_id(ube.bid), jit_block_id(dispatch_bid));
    }
    else
#endif
    {
        _PyMethodCfg_SetJump(mbe.m, jit_block_id(mbe.bid), jit_block_id(dispatch_bid));
    }

    /* Block 2: dispatch split-table (ma_values != NULL) vs combined dict. */
    MJBlockEmit dbe;
    _PyMethodJit_BeInit(&dbe, m, dispatch_bid, site->py_word, frame_phase, NULL);
    _PyJitRef d_ro = mj_emit_node(&dbe, _PyJitB_val_AsObject(site_load_slot(site, &dbe, obj_slot)),
                         _PyJIT_REP_PTR);
    _PyJitRef d_mdict = _PyMethodJit_BeLoadAtOff(
        &dbe, d_ro, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        &dbe, d_mdict, JIT_FIELD(Dict_values), _PyJIT_REP_PTR, -1);
    _PyJitRef is_split = mj_emit_node(
                             &dbe,
                             _PyJitB_arith_Ne(ma_values, _PyMethodJit_BeConst(&dbe, _PyJIT_REP_PTR, 0)),
                             _PyJIT_REP_BOOL);
    _PyMethodCfg_SetBranch(dbe.m, jit_block_id(dbe.bid), is_split,
                           jit_block_id(split_bid), jit_block_id(comb_bid));

    if (emit_materialized_split_setattr_block(
            site, split_bid, frame_phase, obj_slot, val_slot,
            val_is_const, val_const_word, fixed_basicsize, fixed_ix,
            meta_slot, is_bsize16, ok_bid, fallback_bid) < 0)
    {
        return -1;
    }
    if (can_comb &&
        emit_materialized_comb_setattr_block(
            site, comb_bid, frame_phase, obj_slot, val_slot,
            val_is_const, val_const_word, name, ok_bid, fallback_bid) < 0)
    {
        return -1;
    }
    return m->failed ? -1 : mdict_bid;
#endif
}

/* Emit the body of a single matched StoreAttr PIC row in `rbe`. */
static int
emit_setattr_pic_row(const MJInlineSite *site, MJBlockEmit *rbe,
                     const MJAttrPicRow *row, const MJAttrPicOpts *opts,
                     int32_t ok_bid, int32_t fallback_bid)
{
    _PyJitRef ro = mj_emit_node(
                       rbe,
                       _PyJitB_val_AsObject(site_load_slot(site, rbe, opts->obj_slot)),
                       _PyJIT_REP_PTR);
    if (row->kind == MJ_PIC_MEMBER_VAL) {
        _PyJitRef base = ro;
        int64_t off = row->member_offset;
        if (row->after_items) {
            _PyJitRef n = _PyMethodJit_BeLoadFieldCached(
                rbe, ro, JIT_FIELD(VarObject_size), _PyJIT_REP_I64, -1);
            base = be_ptr_at_indexed_off(rbe, ro, n, 3, off);
            off = 0;
        }
        _PyJitRef old = _PyMethodJit_BeLoadAtOff(
            rbe, base, off, _PyJIT_REP_WORD);
        _PyJitRef new_v = _PyMethodJit_BeDup(
            rbe,
            opts->val_is_const
                ? _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, opts->val_const_word)
                : site_load_slot(site, rbe, opts->val_slot));
        _PyMethodJit_BeStoreOwnedAtOff(rbe, base, off, new_v);
        _PyMethodJit_BeCloseEx(rbe, old, site->ic != NULL);
        _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ok_bid));
        return site->m->failed ? -1 : 0;
    }
    /* Fast path for untouched inline values (mdict == NULL); materialized
     * __dict__ instances branch to mdict_bid for guarded split/combined write. */
    _PyJitRef mdict = _PyMethodJit_BeLoadAtOff(
        rbe, ro, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    int32_t mdict_bid = emit_materialized_dict_setattr_block(
        site, rbe->frame_phase, opts->obj_slot, opts->val_slot,
        opts->val_is_const, opts->val_const_word, opts->name,
        (int64_t)row->basicsize, (int64_t)row->ix, -1, 0,
        ok_bid, fallback_bid);
    if (mdict_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(rbe, _PyJIT_OP_arith_Eq, mdict,
                     _PyMethodJit_BeConst(rbe, _PyJIT_REP_PTR, 0),
                     mdict_bid) < 0) {
        return -1;
    }
    _PyJitRef vals = mj_emit_node(
                         rbe,
                         _PyJitB_obj_AddressAt(ro, _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->basicsize)),
                         _PyJIT_REP_PTR);
    _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
        rbe, vals, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadFieldCached(
        rbe, vals, JIT_FIELD(InlineValues_capacity), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(rbe, _PyJIT_OP_arith_LtU,
                     _PyMethodJit_BeConst(rbe, _PyJIT_REP_I64, (int64_t)row->ix),
                     cap, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef old = _PyMethodJit_BeLoadFieldCached(
        rbe, vals, JIT_FIELD(InlineValues_values), _PyJIT_REP_WORD,
        (int64_t)row->ix);
    if (be_guard_cmp(rbe, _PyJIT_OP_arith_Ne, old,
                     _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef new_v = _PyMethodJit_BeDup(
        rbe,
        opts->val_is_const
            ? _PyMethodJit_BeConst(rbe, _PyJIT_REP_WORD, opts->val_const_word)
            : site_load_slot(site, rbe, opts->val_slot));
    _PyMethodJit_BeInitField(
        rbe, vals, JIT_FIELD(InlineValues_values), (int64_t)row->ix, new_v);
    _PyMethodJit_BeCloseEx(rbe, old, site->ic != NULL);
    _PyMethodCfg_SetJump(rbe->m, jit_block_id(rbe->bid), jit_block_id(ok_bid));
    return site->m->failed ? -1 : 0;
}

static int
mj_pic_rows_same_payload(const MJAttrPicRow *a, const MJAttrPicRow *b)
{
    return a->kind == b->kind &&
           a->basicsize == b->basicsize &&
           a->ix == b->ix &&
           a->allow_none == b->allow_none &&
           a->after_items == b->after_items &&
           a->member_offset == b->member_offset &&
           a->class_val == b->class_val &&
           a->prop_fget == b->prop_fget &&
           a->prop_exec == b->prop_exec &&
           a->prop_fver == b->prop_fver &&
           a->prop_nslots == b->prop_nslots;
}

static int
emit_attr_pic_row_dispatch(const MJInlineSite *site, MJFramePhase phase,
                           uint16_t *next_slot,
                           MJBlockEmit *rbe, const MJAttrPicRow *row,
                           const MJAttrPicOpts *opts,
                           int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                           int32_t fallback_bid)
{
    if (opts->op_mode == 0) {
        return emit_getattr_pic_row(site, phase, next_slot, rbe, row,
                                    opts->obj_slot, opts->name,
                                    ok_bid, ok_pslot, fallback_bid);
    }
    if (opts->op_mode == 1) {
        return emit_getmethod_pic_row(site, rbe, row, opts->obj_slot,
                                      ok_bid, ok_pslot, ok_sslot, fallback_bid);
    }
    return emit_setattr_pic_row(site, rbe, row, opts, ok_bid, fallback_bid);
}

/* Emit O(1) subclass-shared __slots__ / PyMemberDescr fast path (GetAttr.BaseSlot
 * or StoreAttr.BaseSlot):
 *   1. sup = tp->tp_primary_supers[base_depth_idx] (from 64B-aligned CL7)
 *   2. guard sup == base_tp (pointer identity only; never dereferences dead base_tp)
 *   3. guard sup->tp_version_tag == expected_base_ver (CHA shadow + mutation guard)
 *   4. guard tp->tp_mro_in_primary != 0 (excludes MI mixins between tp and base_tp)
 *   5. guard tp->tp_value.{getattro,setattro} == Generic (excludes __getattr__/__getattribute__/__setattr__)
 *   6. direct member load/store via emit_getattr_pic_row / emit_setattr_pic_row. */
static int
emit_base_slot_fastpath(const MJInlineSite *site, MJBlockEmit *be,
                        uint16_t *next_slot,
                        _PyJitRef tp, const MJBaseSlotSpec *spec,
                        const MJAttrPicOpts *opts,
                        int32_t ok_bid, int16_t ok_pslot,
                        int32_t miss_bid, int32_t fallback_bid)
{
    int64_t sup_off = (int64_t)offsetof(PyTypeObject, tp_primary_supers) +
                      (int64_t)spec->base_depth_idx * (int64_t)sizeof(PyTypeObject *);
    _PyJitRef sup = _PyMethodJit_BeLoadAtOff(be, tp, sup_off, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, sup,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)spec->base_tp),
                     miss_bid) < 0) {
        return -1;
    }
    /* `sup` is proven live (loaded from live `tp->tp_primary_supers[]` and equal
     * to `spec->base_tp`), so loading `sup->tp_version_tag` is memory-safe. */
    _PyJitRef bver = _PyMethodJit_BeLoadFieldCached(
        be, sup, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, bver,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)spec->base_ver),
                     miss_bid) < 0) {
        return -1;
    }
    _PyJitRef mro_prim = _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_mro_in_primary), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, mro_prim,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     miss_bid) < 0) {
        return -1;
    }
    if (opts->op_mode == 2) {
        _PyJitRef cur_slot = _PyMethodJit_BeLoadFieldCached(
            be, tp, JIT_FIELD(Type_value_setattro), _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cur_slot,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)_PyObject_GenericSetAttrValue),
                         miss_bid) < 0) {
            return -1;
        }
    }
    else {
        _PyJitRef aflags = _PyMethodJit_BeLoadFieldCached(
            be, tp, JIT_FIELD(Type_attr_flags), _PyJIT_REP_I64, -1);
        _PyJitRef gen_bit = be_arith_i64(
            be, _PyJIT_OP_arith_And, aflags,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 (int64_t)_Py_TPATTR_GENERIC_GETATTRO));
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, gen_bit,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                         miss_bid) < 0) {
            return -1;
        }
    }

    MJAttrPicRow row = {
        .kind = spec->member.kind,
        .allow_none = spec->member.allow_none,
        .after_items = spec->member.after_items,
        .member_offset = spec->member.offset,
    };
    if (opts->op_mode == 2) {
        return emit_setattr_pic_row(site, be, &row, opts, ok_bid, fallback_bid);
    }
    return emit_getattr_pic_row(site, be->frame_phase, next_slot, be, &row,
                                opts->obj_slot, opts->name,
                                ok_bid, ok_pslot, fallback_bid);
}

typedef struct {
    const MJInlineSite *site;
    MJBlockEmit *be;
    const MJAttrPicOpts *opts;
} MJAttrPicReloadCtx;

static _PyJitRef
mj_attr_pic_reload_ver(void *cb_ctx)
{
    MJAttrPicReloadCtx *rc = (MJAttrPicReloadCtx *)cb_ctx;
    _PyJitRef mo = mj_emit_node(
                       rc->be,
                       _PyJitB_val_AsObject(site_load_slot(rc->site, rc->be, rc->opts->obj_slot)),
                       _PyJIT_REP_PTR);
    _PyJitRef mtp = rc->opts->is_type_receiver
        ? mo
        : _PyMethodJit_BeLoadFieldCached(
              rc->be, mo, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    return _PyMethodJit_BeLoadFieldCached(
        rc->be, mtp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
}

/* Unified N-way polymorphic tp_version_tag PIC ladder for GetAttr (instance or
 * TypeAttr), GetMethod, and StoreAttr. Deduplicates identical row payloads
 * across subclasses so matching ways share one body, then delegates the N-way
 * version branch chain to _PyJitIntrinsic_EmitPicLadder over _PyJitCfgSink. */
static int
emit_poly_pic_ladder(const MJInlineSite *site, MJBlockEmit *be,
                     uint16_t *next_slot, _PyJitRef ver_owner,
                     const MJAttrPicRow *pic_rows, int npic,
                     const MJAttrPicOpts *opts,
                     int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                     int32_t miss_bid, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    _PyJitRef ver0 = _PyMethodJit_BeLoadFieldCached(
        be, ver_owner, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    if (npic == 1) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ver0,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                              (int64_t)pic_rows[0].tp_ver),
                         miss_bid) < 0) {
            return -1;
        }
        if (emit_attr_pic_row_dispatch(site, be->frame_phase, next_slot, be,
                                       &pic_rows[0], opts, ok_bid, ok_pslot,
                                       ok_sslot, fallback_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }

    int group_of[FB_POLY_SIZE];
    int32_t group_bid[FB_POLY_SIZE];
    int ngroups = 0;
    for (int i = 0; i < npic; i++) {
        int found = -1;
        for (int g = 0; g < ngroups; g++) {
            if (mj_pic_rows_same_payload(&pic_rows[group_bid[g]], &pic_rows[i])) {
                found = g;
                break;
            }
        }
        if (found >= 0) {
            group_of[i] = found;
        }
        else {
            group_of[i] = ngroups;
            group_bid[ngroups] = i;
            ngroups++;
        }
    }

    /* Emit one shared body per unique row payload (groups 0-1 hot, 2-3 cold). */
    for (int g = 0; g < ngroups; g++) {
        int row_idx = group_bid[g];
        int32_t bid = _PyMethodCfg_AddBlock(m, -1, g >= 2).v;
        if (bid < 0) {
            return -1;
        }
        group_bid[g] = bid;
        MJBlockEmit rbe;
        _PyMethodJit_BeInit(&rbe, m, bid, site->py_word, be->frame_phase, NULL);
        if (emit_attr_pic_row_dispatch(site, be->frame_phase, next_slot, &rbe,
                                       &pic_rows[row_idx], opts, ok_bid,
                                       ok_pslot, ok_sslot, fallback_bid) < 0) {
            return -1;
        }
    }

    int64_t keys[FB_POLY_SIZE];
    int32_t hit_bids[FB_POLY_SIZE];
    for (int i = 0; i < npic; i++) {
        keys[i] = (int64_t)pic_rows[i].tp_ver;
        hit_bids[i] = group_bid[group_of[i]];
    }
    MJBlockEmit cur_be = *be;
    MJIntrinsicSinkCtx sctx = {
        .be = &cur_be,
        .fallback_bid = fallback_bid,
        .next_slot = next_slot,
    };
    _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
    MJAttrPicReloadCtx rctx = {
        .site = site,
        .be = &cur_be,
        .opts = opts,
    };
    if (_PyJitIntrinsic_EmitPicLadder(&sink, ver0, keys, hit_bids, npic, 2,
                                      miss_bid, mj_attr_pic_reload_ver,
                                      &rctx) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static void
mj_init_l1_reload_block(const MJInlineSite *site, MJBlockEmit *l1be,
                        int32_t l1_probe_bid, MJFramePhase phase,
                        int obj_slot, _PyJitRef *out_tp)
{
    _PyMethodJit_BeInit(l1be, site->m, l1_probe_bid, site->py_word, phase, NULL);
    _PyJitRef l1_obj = mj_emit_node(
                           l1be,
                           _PyJitB_val_AsObject(site_load_slot(site, l1be, obj_slot)),
                           _PyJIT_REP_PTR);
    *out_tp = _PyMethodJit_BeLoadFieldCached(
        l1be, l1_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
}

/* Shared helper for TryInline{Getattr,Getmethod,Setattr}L1: chains a BaseSlot
 * or partial PIC prefix into a freshly-initialized L1 probe block `l1be`,
 * updating `*io_cur` and `*io_tp` for the caller's L1 probe. */
static int
emit_attr_pic_or_baseslot_prefix(const MJInlineSite *site, MJBlockEmit *be,
                                 uint16_t *next_slot,
                                 const MJBaseSlotSpec *base_slot,
                                 int base_all_match,
                                 const MJAttrPicRow *pic_rows, int npic,
                                 const MJAttrPicOpts *opts,
                                 _PyJitRef tp, int32_t ok_bid,
                                 int16_t ok_pslot, int16_t ok_sslot,
                                 int32_t fallback_bid,
                                 MJBlockEmit *l1be, MJBlockEmit **io_cur,
                                 _PyJitRef *io_tp)
{
    if (base_slot == NULL && npic < 1) {
        return 0;
    }
    uint8_t l1_cold = (base_slot != NULL && base_all_match) ? 1 : 0;
    int32_t l1_probe_bid = _PyMethodCfg_AddBlock(site->m, -1, l1_cold).v;
    if (l1_probe_bid < 0) {
        return -1;
    }
    int rc = (base_slot != NULL)
        ? emit_base_slot_fastpath(site, be, next_slot, tp, base_slot, opts,
                                  ok_bid, ok_pslot, l1_probe_bid, fallback_bid)
        : emit_poly_pic_ladder(site, be, next_slot, tp, pic_rows, npic, opts,
                               ok_bid, ok_pslot, ok_sslot,
                               l1_probe_bid, fallback_bid);
    if (rc < 0) {
        return -1;
    }
    mj_init_l1_reload_block(site, l1be, l1_probe_bid, be->frame_phase,
                            opts->obj_slot, io_tp);
    *io_cur = l1be;
    return 0;
}

/* Emit L1 DESCR_DATA PyMemberDescr_Type fast path in `mbe` (after checking
 * DESCR_DATA) for non-NULL _Py_T_VALUE_EX / _Py_T_VALUE (__slots__) and
 * Py_T_OBJECT_EX fields. Absent fields fall back to C. */
static int
emit_l1_member_descr_body(const MJInlineSite *site, MJFramePhase phase,
                          uint16_t *next_slot, MJBlockEmit *mbe,
                          _PyJitRef val_ptr, int obj_slot,
                          int32_t ok_bid, int16_t ok_pslot,
                          int32_t fallback_bid)
{
    MJMethod *m = site->m;
    JitTplSlot member_slot_h = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, 1, &member_slot_h)) {
        _PyMethodCfg_SetJump(mbe->m, jit_block_id(mbe->bid), jit_block_id(fallback_bid));
        return m->failed ? -1 : 0;
    }
    uint16_t member_slot = member_slot_h.idx;
    int32_t m_val_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t m_obj_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (m_val_bid < 0 || m_obj_bid < 0) {
        return -1;
    }

    _PyJitRef dval = _PyMethodJit_BeLoadAtOff(mbe, val_ptr, 0, _PyJIT_REP_WORD);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Ne, dval,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef d_is_obj = mj_emit_node(mbe, _PyJitB_val_IsObject(dval), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(mbe, d_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef descr = mj_emit_node(mbe, _PyJitB_val_AsObject(dval), _PyJIT_REP_PTR);
    _PyJitRef dtp = _PyMethodJit_BeLoadFieldCached(
        mbe, descr, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Eq, dtp,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyMemberDescr_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    /* Subtype guard matching _PyType_IsSubtypeFast(tp, PyDescr_TYPE(descr)). */
    _PyJitRef obj = mj_emit_node(mbe, _PyJitB_val_AsObject(site_load_slot(site, mbe, obj_slot)),
                        _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        mbe, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
    _PyJitRef d_type = _PyMethodJit_BeLoadAtOff(
        mbe, descr, (int64_t)offsetof(PyDescrObject, d_type), _PyJIT_REP_PTR);
    _PyJitRef b_depth = _PyMethodJit_BeLoadFieldCached(
        mbe, d_type, JIT_FIELD(Type_primary_depth), _PyJIT_REP_I64, -1);
    _PyJitRef d_idx = be_arith_i64(
        mbe, _PyJIT_OP_arith_Sub, b_depth,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 1));
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_LtU, d_idx,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_PRIMARY_SUPERS_DEPTH),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef sup_addr = be_ptr_at_indexed_off(
        mbe, tp, d_idx, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup = _PyMethodJit_BeLoadAtOff(mbe, sup_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Eq, sup, d_type, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef member = _PyMethodJit_BeLoadAtOff(
        mbe, descr, (int64_t)offsetof(PyMemberDescrObject, d_member),
        _PyJIT_REP_PTR);
    _PyJitRef mflags = _PyMethodJit_BeLoadFieldCached(
        mbe, member, JIT_FIELD(MemberDef_flags), _PyJIT_REP_I64, -1);
    _PyJitRef bad_flags = be_arith_i64(
        mbe, _PyJIT_OP_arith_And, mflags,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64,
                             (int64_t)(Py_AUDIT_READ | Py_RELATIVE_OFFSET |
                                       _Py_AFTER_ITEMS)));
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Eq, bad_flags,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    mj_store_tpl(mbe, JIT_TPL_SLOT(member_slot), member);
    _PyJitRef mtype = _PyMethodJit_BeLoadFieldCached(
        mbe, member, JIT_FIELD(MemberDef_type), _PyJIT_REP_I64, -1);
    /* _Py_T_VALUE (21) or _Py_T_VALUE_EX (22): (mtype - _Py_T_VALUE) <_u 2 */
    static_assert(_Py_T_VALUE_EX == _Py_T_VALUE + 1,
                  "L1 member descriptor range check assumes _Py_T_VALUE_EX == _Py_T_VALUE + 1");
    _PyJitRef is_val_diff = be_arith_i64(
        mbe, _PyJIT_OP_arith_Sub, mtype,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, (int64_t)_Py_T_VALUE));
    _PyJitRef is_val = be_cmp_bool(
        mbe, _PyJIT_OP_arith_LtU, is_val_diff,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 2));
    _PyMethodCfg_SetBranch(mbe->m, jit_block_id(mbe->bid), is_val,
                           jit_block_id(m_val_bid), jit_block_id(m_obj_bid));

    /* _Py_T_VALUE / _Py_T_VALUE_EX (including Python __slots__) */
    {
        MJBlockEmit vbe;
        _PyMethodJit_BeInit(&vbe, m, m_val_bid, site->py_word, phase, NULL);
        _PyJitRef vm = mj_load_tpl(&vbe, JIT_TPL_SLOT(member_slot), _PyJIT_REP_PTR);
        _PyJitRef vo = mj_emit_node(
                           &vbe,
                           _PyJitB_val_AsObject(site_load_slot(site, &vbe, obj_slot)),
                           _PyJIT_REP_PTR);
        _PyJitRef voff = _PyMethodJit_BeLoadFieldCached(
            &vbe, vm, JIT_FIELD(MemberDef_offset), _PyJIT_REP_I64, -1);
        if (emit_member_load(site, phase, next_slot, &vbe, vo,
                             MJ_PIC_MEMBER_VAL, 0, voff, 0, 0,
                             ok_bid, ok_pslot, fallback_bid) < 0) {
            return -1;
        }
    }

    /* Non-VALUE PyMemberDef dispatch: OBJECT[_EX], DOUBLE, I64, I32, BOOL. */
    int32_t m_dbl_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t m_i64_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t m_i32_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t m_bool_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (m_dbl_bid < 0 || m_i64_bid < 0 || m_i32_bid < 0 || m_bool_bid < 0) {
        return -1;
    }

    /* Py_T_OBJECT_EX / _Py_T_OBJECT */
    {
        MJBlockEmit obe;
        _PyMethodJit_BeInit(&obe, m, m_obj_bid, site->py_word, phase, NULL);
        _PyJitRef om = mj_load_tpl(&obe, JIT_TPL_SLOT(member_slot), _PyJIT_REP_PTR);
        _PyJitRef otype = _PyMethodJit_BeLoadFieldCached(
            &obe, om, JIT_FIELD(MemberDef_type), _PyJIT_REP_I64, -1);
        _PyJitRef is_oex = be_cmp_bool(
            &obe, _PyJIT_OP_arith_Eq, otype,
            _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, (int64_t)Py_T_OBJECT_EX));
        _PyJitRef is_o = be_cmp_bool(
            &obe, _PyJIT_OP_arith_Eq, otype,
            _PyMethodJit_BeConst(&obe, _PyJIT_REP_I64, (int64_t)_Py_T_OBJECT));
        _PyJitRef is_obj_mem = mj_emit_node(&obe, _PyJitB_arith_Or(is_oex, is_o), _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(&obe, is_obj_mem, m_dbl_bid) < 0) {
            return -1;
        }
        _PyJitRef oo = mj_emit_node(
                           &obe,
                           _PyJitB_val_AsObject(site_load_slot(site, &obe, obj_slot)),
                           _PyJIT_REP_PTR);
        _PyJitRef ooff = _PyMethodJit_BeLoadFieldCached(
            &obe, om, JIT_FIELD(MemberDef_offset), _PyJIT_REP_I64, -1);
        if (emit_member_load(site, phase, next_slot, &obe, oo,
                             MJ_PIC_MEMBER_OBJ, 0, ooff, 0, 0,
                             ok_bid, ok_pslot, fallback_bid) < 0) {
            return -1;
        }
    }

    /* Scalar PyMemberDef arms in L1: DOUBLE, I64, I32, BOOL */
    static const struct {
        MJAttrPicKind kind;
        int mtype0;
        int mtype1;
        int mtype2;
    } l1_scalars[] = {
        { MJ_PIC_MEMBER_DOUBLE, Py_T_DOUBLE, -1, -1 },
#if SIZEOF_LONG == 8
        { MJ_PIC_MEMBER_I64, Py_T_PYSSIZET, Py_T_LONGLONG, Py_T_LONG },
        { MJ_PIC_MEMBER_I32, Py_T_INT, -1, -1 },
#else
        { MJ_PIC_MEMBER_I64, Py_T_PYSSIZET, Py_T_LONGLONG, -1 },
        { MJ_PIC_MEMBER_I32, Py_T_INT, Py_T_LONG, -1 },
#endif
        { MJ_PIC_MEMBER_BOOL, Py_T_BOOL, -1, -1 },
    };
    int32_t scalar_bids[4] = { m_dbl_bid, m_i64_bid, m_i32_bid, m_bool_bid };
    for (int si = 0; si < 4; si++) {
        int32_t next_s = (si + 1 < 4) ? scalar_bids[si + 1] : fallback_bid;
        MJBlockEmit sbe;
        _PyMethodJit_BeInit(&sbe, m, scalar_bids[si], site->py_word, phase, NULL);
        _PyJitRef sm = mj_load_tpl(&sbe, JIT_TPL_SLOT(member_slot), _PyJIT_REP_PTR);
        _PyJitRef stype = _PyMethodJit_BeLoadFieldCached(
            &sbe, sm, JIT_FIELD(MemberDef_type), _PyJIT_REP_I64, -1);
        _PyJitRef matched = be_cmp_bool(
            &sbe, _PyJIT_OP_arith_Eq, stype,
            _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, (int64_t)l1_scalars[si].mtype0));
        if (l1_scalars[si].mtype1 >= 0) {
            _PyJitRef eq1 = be_cmp_bool(
                &sbe, _PyJIT_OP_arith_Eq, stype,
                _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, (int64_t)l1_scalars[si].mtype1));
            matched = mj_emit_node(&sbe, _PyJitB_arith_Or(matched, eq1), _PyJIT_REP_BOOL);
        }
        if (l1_scalars[si].mtype2 >= 0) {
            _PyJitRef eq2 = be_cmp_bool(
                &sbe, _PyJIT_OP_arith_Eq, stype,
                _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, (int64_t)l1_scalars[si].mtype2));
            matched = mj_emit_node(&sbe, _PyJitB_arith_Or(matched, eq2), _PyJIT_REP_BOOL);
        }
        if (_PyMethodJit_BeEmitGuard(&sbe, matched, next_s) < 0) {
            return -1;
        }
        _PyJitRef so = mj_emit_node(
                           &sbe,
                           _PyJitB_val_AsObject(site_load_slot(site, &sbe, obj_slot)),
                           _PyJIT_REP_PTR);
        _PyJitRef soff = _PyMethodJit_BeLoadFieldCached(
            &sbe, sm, JIT_FIELD(MemberDef_offset), _PyJIT_REP_I64, -1);
        if (emit_member_load(site, phase, next_slot, &sbe, so,
                             l1_scalars[si].kind, 0, soff, 0, 0,
                             ok_bid, ok_pslot, fallback_bid) < 0) {
            return -1;
        }
    }
    return m->failed ? -1 : 0;
}

static int
emit_l1_gen_inline_getattr_block(const MJInlineSite *site, MJFramePhase phase,
                                 int32_t bid, JitTplSlot meta_slot, int obj_slot,
                                 int32_t ok_bid, int16_t ok_pslot,
                                 int32_t null_bid, int32_t invalid_bid,
                                 int32_t fallback_bid)
{
    (void)fallback_bid;
    MJMethod *m = site->m;
    MJBlockEmit gbe;
    _PyMethodJit_BeInit(&gbe, m, bid, site->py_word, phase, NULL);
    _PyJitRef g_meta = mj_load_tpl(&gbe, meta_slot, _PyJIT_REP_I64);
    _PyJitRef ix = be_arith_i64(
        &gbe, _PyJIT_OP_arith_And, g_meta,
        _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_META_IX_MASK));
    _PyJitRef obj = mj_emit_node(&gbe, _PyJitB_val_AsObject(site_load_slot(site, &gbe, obj_slot)),
                        _PyJIT_REP_PTR);
    _PyJitRef values = be_emit_obj_inline_values_ptr(&gbe, obj, 0);
    _PyJitRef val = _PyJIT_NO_REF;
    if (emit_inline_values_slot_guard_load(&gbe, values, 0, ix,
                                           invalid_bid, null_bid, &val) < 0) {
        return -1;
    }
    _PyJitRef res = _PyMethodJit_BeDup(&gbe, val);
    mj_store_tpl(&gbe, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(gbe.m, jit_block_id(gbe.bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 0;
}

/* Emit L1 hit dispatch blocks for try_inline_getattr_l1:
 *   - Hot straight-line: INST_INLINE_SLOT | DESCR_NONE (basicsize == 16)
 *   - Secondary (other_kind_bid): general-basicsize INLINE_SLOT | DESCR_NONE
 *     (0x20..0x3F), non-data-descriptor INLINE_SLOT | (METHOD|FUNC) (0x40..0x7F),
 *     INST_NO_DICT | DESCR_NONE -> class_val_bid, INST_NOT_IN_KEYS | DESCR_NONE
 *     -> not_in_keys_bid, and DESCR_DATA PyMemberDescr_Type inline.
 *   - Materialized managed-dict probe-0 when values->valid == 0. */
int
_PyMethodSpecial_EmitGetattrL1HitBlocks(const MJInlineSite *site, MJFramePhase phase,
                           uint16_t *next_slot,
                           const MJL1ProbeResult *probe,
                           int obj_slot, PyObject *name,
                           int32_t ok_bid, int16_t ok_pslot,
                           int32_t absent_bid, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    uint8_t base_cold = (uint8_t)_PyMethodCfg_IsCold(m, jit_block_id(probe->hit_bid));
    uint8_t abs_cold = (absent_bid != fallback_bid) ? base_cold : 1;
    int32_t class_val_bid = _PyMethodCfg_AddBlock(m, -1, abs_cold).v;
    int32_t other_kind_bid = _PyMethodCfg_AddBlock(m, -1, abs_cold).v;
    int32_t not_in_keys_bid = _PyMethodCfg_AddBlock(m, -1, abs_cold).v;
    int32_t gen_inline_none_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t gen_inline_nondata_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (class_val_bid < 0 || other_kind_bid < 0 || not_in_keys_bid < 0 ||
        gen_inline_none_bid < 0 || gen_inline_nondata_bid < 0) {
        return -1;
    }
    int32_t invalid_values_bid = fallback_bid;
    if (name != NULL && PyUnicode_CheckExact(name) &&
        PyUnstable_Unicode_GET_CACHED_HASH(name) != -1) {
        invalid_values_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (invalid_values_bid < 0) {
            return -1;
        }
        MJBlockEmit mdbe;
        _PyMethodJit_BeInit(&mdbe, m, invalid_values_bid, site->py_word, phase, NULL);
        _PyJitRef md_obj = mj_emit_node(
                               &mdbe,
                               _PyJitB_val_AsObject(site_load_slot(site, &mdbe, obj_slot)),
                               _PyJIT_REP_PTR);
        if (emit_mdict_str_probe0(site, &mdbe, md_obj, name,
                                  ok_bid, ok_pslot, fallback_bid) < 0) {
            return -1;
        }
    }

    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, probe->hit_bid, site->py_word, phase, NULL);
    _PyJitRef meta = mj_load_tpl(&hbe, probe->meta_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, meta,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_INLINE_NONE_16_END),
                     other_kind_bid) < 0) {
        return -1;
    }
    _PyJitRef h_obj = mj_emit_node(&hbe, _PyJitB_val_AsObject(site_load_slot(site, &hbe, obj_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef values = be_emit_obj_inline_values_ptr(&hbe, h_obj, 1);
    _PyJitRef val = _PyJIT_NO_REF;
    if (emit_inline_values_slot_guard_load(&hbe, values, 0, meta,
                                           invalid_values_bid, class_val_bid,
                                           &val) < 0) {
        return -1;
    }
    _PyJitRef res = _PyMethodJit_BeDup(&hbe, val);
    mj_store_tpl(&hbe, JIT_TPL_SLOT(ok_pslot), res);
    _PyMethodCfg_SetJump(hbe.m, jit_block_id(hbe.bid), jit_block_id(ok_bid));

    if (emit_l1_gen_inline_getattr_block(site, phase, gen_inline_none_bid,
                                         probe->meta_slot, obj_slot, ok_bid,
                                         ok_pslot, class_val_bid,
                                         invalid_values_bid, fallback_bid) < 0) {
        return -1;
    }
    if (emit_l1_gen_inline_getattr_block(site, phase, gen_inline_nondata_bid,
                                         probe->meta_slot, obj_slot, ok_bid,
                                         ok_pslot, fallback_bid,
                                         invalid_values_bid, fallback_bid) < 0) {
        return -1;
    }

    /* Shared class-value return block (NULL slot fallback, INST_NO_DICT,
     * and validated INST_NOT_IN_KEYS with DESCR_NONE). */
    MJBlockEmit cvbe;
    _PyMethodJit_BeInit(&cvbe, m, class_val_bid, site->py_word, phase, NULL);
    _PyJitRef cv_vptr = mj_load_tpl(&cvbe, probe->val_ptr_slot, _PyJIT_REP_PTR);
    _PyJitRef cval = _PyMethodJit_BeLoadAtOff(&cvbe, cv_vptr, 0, _PyJIT_REP_WORD);
    if (be_guard_cmp(&cvbe, _PyJIT_OP_arith_Ne, cval,
                     _PyMethodJit_BeConst(&cvbe, _PyJIT_REP_WORD, 0),
                     absent_bid) < 0) {
        return -1;
    }
    _PyJitRef cv_res = _PyMethodJit_BeDup(&cvbe, cval);
    mj_store_tpl(&cvbe, JIT_TPL_SLOT(ok_pslot), cv_res);
    _PyMethodCfg_SetJump(cvbe.m, jit_block_id(cvbe.bid), jit_block_id(ok_bid));

    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, not_in_keys_bid, site->py_word, phase, NULL);
    _PyJitRef n_obj = mj_emit_node(&nbe, _PyJitB_val_AsObject(site_load_slot(site, &nbe, obj_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef n_vals = be_emit_obj_inline_values_ptr(&nbe, n_obj, 0);
    _PyJitRef n_valid = _PyMethodJit_BeLoadFieldCached(
        &nbe, n_vals, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, n_valid,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     invalid_values_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(nbe.m, jit_block_id(nbe.bid), jit_block_id(class_val_bid));

    /* Secondary dispatch block: 0x20..0x3F general inline, 0x40..0x7F non-data
     * descr inline, INST_NO_DICT, INST_NOT_IN_KEYS, or DESCR_DATA member. */
    MJBlockEmit okbe;
    _PyMethodJit_BeInit(&okbe, m, other_kind_bid, site->py_word, phase, NULL);
    _PyJitRef ok_meta = mj_load_tpl(&okbe, probe->meta_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Le,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_INLINE_NONE_END),
                     ok_meta, gen_inline_none_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Le,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_NONINLINE_FUNC_BASE),
                     ok_meta, gen_inline_nondata_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Ne, ok_meta,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_NO_DICT_NONE),
                     class_val_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Ne, ok_meta,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_NOT_IN_KEYS_NONE),
                     not_in_keys_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&okbe, _PyJIT_OP_arith_Eq, ok_meta,
                     _PyMethodJit_BeConst(&okbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_DESCR_DATA),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ok_vptr = mj_load_tpl(&okbe, probe->val_ptr_slot, _PyJIT_REP_PTR);
    return emit_l1_member_descr_body(site, phase, next_slot, &okbe, ok_vptr,
                                     obj_slot, ok_bid, ok_pslot, fallback_bid);
}

static int
mj_try_classify_mono_member_row(const _PyFbHeader *fh, PyObject *name,
                                MJAttrPicRow *out_row)
{
    uint32_t mono_tv = ((const _PyFbAttr *)fh)->type_version;
    PyTypeObject *mono_tp = mono_tv != 0 ? _PyType_LookupByVersion(mono_tv) : NULL;
    if (mono_tp == NULL || mono_tp->tp_version_tag != mono_tv ||
        !mj_classify_getattr_pic_row(mono_tp, mono_tv, name, 0, out_row))
    {
        return 0;
    }
    return out_row->kind == MJ_PIC_MEMBER_DOUBLE ||
           out_row->kind == MJ_PIC_MEMBER_I64 ||
           out_row->kind == MJ_PIC_MEMBER_I32 ||
           out_row->kind == MJ_PIC_MEMBER_BOOL ||
           (out_row->after_items &&
            (out_row->kind == MJ_PIC_MEMBER_VAL ||
             out_row->kind == MJ_PIC_MEMBER_OBJ));
}

static int32_t
mj_emit_getattr_fallback_block(const MJInlineSite *site, MJFramePhase phase,
                               int obj_slot, PyObject *name,
                               int32_t ok_bid, int16_t ok_pslot,
                               int32_t err_bid, int16_t err_pslot,
                               int16_t err_sslot)
{
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, phase, NULL);
    _PyJitRef fb_args[2] = {
        site_load_slot(site, &fbe, obj_slot),
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name),
    };
    int32_t fb_succs[2] = { ok_bid, err_bid };
    int16_t fb_pslots[2] = { ok_pslot, err_pslot };
    int16_t fb_sslots[2] = { -1, err_sslot };
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), _PyJIT_OP_obj_ValueGetattr,
                          fb_args, 2, _PyJIT_NO_REF, 2,
                          site_needs_drain(site, _PyJIT_OP_obj_ValueGetattr),
                          fb_succs, fb_pslots, fb_sslots);
    return fallback_bid;
}

static int
mj_emit_metatype_guard(MJBlockEmit *be, _PyJitRef tp, uint32_t meta_ver,
                       int32_t miss_bid)
{
    if (meta_ver == 0) {
        return be_guard_cmp(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyType_Type),
            miss_bid);
    }
    _PyJitRef tp_ver = _PyMethodJit_BeLoadFieldCached(
        be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    return be_guard_cmp(
        be, _PyJIT_OP_arith_Eq, tp_ver,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)meta_ver),
        miss_bid);
}

static int32_t
mj_getattr_try_absent_bid(const MJInlineSite *site, MJFramePhase phase,
                          const MJTryHandlerInfo *try_th, int32_t fallback_bid)
{
    if (try_th == NULL) {
        return fallback_bid;
    }
    return _PyMethodJit_EmitTryElideBlock(
        site->m, site->py_word, phase, try_th, fallback_bid);
}

int
_PyMethodSpecial_TryInlineGetattrL1(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      const _PyFbHeader *fh,
                      int32_t ok_bid, int16_t ok_pslot,
                      int32_t err_bid, int16_t err_pslot,
                      int16_t err_sslot)
{
    MJMethod *m = site->m;
    if (!mj_can_inline_typecache_l1() || ok_pslot < 0 ||
        fh == NULL || fh->kind != FB_ATTR ||
        *next_slot + 10u > MJ_EBB_MAX_TPL ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int is_poly = (fh->state == FB_POLY &&
                   _PyIR_DeclaredArm(site->handler) == ROP_HANDLER_GetAttr_Generic);
    int is_mono_generic = (fh->state != FB_MEGA && !is_poly &&
                           _PyIR_DeclaredArm(site->handler) == ROP_HANDLER_GetAttr_Generic);
    if (fh->state != FB_MEGA && !is_poly && !is_mono_generic) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    _PyJitRef v = args[0];
    _PyJitRef name_ref = args[1];
    if (name_ref >= sp.n || sp.ins[name_ref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)sp.ins[name_ref].imm;
    if (name == NULL || !_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    if (obj_slot < 0) {
        return 0;
    }

    const MJTryHandlerInfo *try_th = (site->ic == NULL)
        ? _PyMethodJit_FindTryHandler(m, site->py_word, PyExc_AttributeError)
        : NULL;

    MJAttrPicRow mono_row = { .kind = MJ_PIC_NONE };
    if (is_mono_generic && !mj_try_classify_mono_member_row(fh, name, &mono_row)) {
        if (try_th == NULL) {
            return 0;
        }
        is_mono_generic = 0;
    }

    int32_t fallback_bid = mj_emit_getattr_fallback_block(
        site, be->frame_phase, obj_slot, name,
        ok_bid, ok_pslot, err_bid, err_pslot, err_sslot);
    if (fallback_bid < 0) {
        return -1;
    }
    int32_t absent_bid = mj_getattr_try_absent_bid(
        site, be->frame_phase, try_th, fallback_bid);
    if (absent_bid < 0) {
        return -1;
    }

    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(v), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, obj,
                                                  JIT_FIELD(Object_type),
                                                  _PyJIT_REP_PTR, -1);

    MJAttrPicOpts opts = {
        .op_mode = 0, .obj_slot = obj_slot, .val_slot = -1, .name = name,
    };
    if (is_mono_generic) {
        return emit_poly_pic_ladder(site, be, next_slot, tp, &mono_row, 1, &opts,
                                    ok_bid, ok_pslot, -1, fallback_bid, fallback_bid);
    }

    /* Subclass-shared __slots__ / PyMemberDescr fast path (GetAttr.BaseSlot):
     * handles any number of single-inheritance subclasses of a common base
     * in O(1) via tp_primary_supers + CHA base version guard, chaining misses
     * into the inline L1 type-cache probe below. */
    MJBaseSlotSpec base_slot;
    int base_all_match = 0;
    int has_base_slot = mj_detect_base_slot(site, fh, name, 0,
                                            &base_slot, &base_all_match);

    /* Fast 1-4 way tp_version_tag PIC ladder for FB_POLY sites and 2-way hot
     * PIC prefix for FB_MEGA sites (both instance receivers and TypeAttr /
     * Class-Attr receivers, including custom metaclasses and __getattr__-hooked
     * types with default object.__getattribute__). Partial FB_POLY and FB_MEGA
     * PIC misses chain cleanly into the inline L1 probe. */
    MJAttrPicRow pic_rows[FB_POLY_SIZE];
    int total_poly = 0;
    int max_pic = is_poly ? FB_POLY_SIZE : 2;
    int npic = (!has_base_slot)
        ? mj_collect_attr_pic(site, fh, name, 0, max_pic, pic_rows, &total_poly) : 0;
    if (is_poly && absent_bid == fallback_bid && npic >= 2 && npic == total_poly) {
        return emit_poly_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                    ok_bid, ok_pslot, -1, fallback_bid, fallback_bid);
    }

    int ntpic = 0;
    int t_total_poly = 0;
    uint32_t t_meta_ver = 0;
    MJAttrPicOpts topts = {
        .op_mode = 0, .is_type_receiver = 1,
        .obj_slot = obj_slot, .val_slot = -1,
    };
    if (!has_base_slot && npic == 0) {
        ntpic = mj_collect_type_attr_pic(site, fh, name, max_pic, pic_rows,
                                         &t_total_poly, &t_meta_ver);
        if (is_poly && ntpic >= 2 && ntpic == t_total_poly) {
            if (mj_emit_metatype_guard(be, tp, t_meta_ver, fallback_bid) < 0) {
                return -1;
            }
            return emit_poly_pic_ladder(site, be, next_slot, obj, pic_rows, ntpic,
                                        &topts, ok_bid, ok_pslot, -1,
                                        fallback_bid, fallback_bid);
        }
    }

    uint32_t alt_meta_ver = (t_meta_ver != 0)
        ? t_meta_ver
        : mj_find_poly_custom_metaver(site, fh, name);
    int32_t non_generic_bid = fallback_bid;
    if (_PyMethodSpecial_MetatypeNameHasNoDataDescr(&PyType_Type, name) || alt_meta_ver != 0) {
        non_generic_bid = _PyMethodSpecial_EmitTypeGetattrL1Block(
            site, be->frame_phase, next_slot, obj_slot, name, alt_meta_ver,
            ok_bid, ok_pslot, fallback_bid, ntpic > 0 ? 0 : 1);
        if (non_generic_bid < 0) {
            return -1;
        }
    }

    MJBlockEmit l1be;
    MJBlockEmit *l1_cur = be;
    _PyJitRef l1_tp = tp;
    if (has_base_slot || npic >= 1) {
        if (emit_attr_pic_or_baseslot_prefix(
                site, be, next_slot,
                has_base_slot ? &base_slot : NULL, base_all_match,
                pic_rows, npic, &opts, tp, ok_bid, ok_pslot, -1,
                fallback_bid, &l1be, &l1_cur, &l1_tp) < 0) {
            return -1;
        }
    }
    else if (ntpic >= 1) {
        int32_t l1_probe_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
        if (l1_probe_bid < 0 ||
            mj_emit_metatype_guard(be, tp, t_meta_ver, l1_probe_bid) < 0 ||
            emit_poly_pic_ladder(site, be, next_slot, obj, pic_rows, ntpic,
                                 &topts, ok_bid, ok_pslot, -1,
                                 non_generic_bid, fallback_bid) < 0) {
            return -1;
        }
        mj_init_l1_reload_block(site, &l1be, l1_probe_bid, be->frame_phase,
                                obj_slot, &l1_tp);
        l1_cur = &l1be;
    }

    /* When eliding AttributeError (absent_bid != fallback_bid), require strict
     * _PyObject_GenericGetAttrValue so types with __getattr__ still invoke it. */
    MJL1ProbeSpec pspec = {
        .obj_slot = obj_slot,
        .tp_reload_kind = 0,
        .slot_guard_off = (absent_bid != fallback_bid)
            ? (int64_t)offsetof(PyTypeObject, tp_value.getattro) : 0,
        .slot_guard_fn = (absent_bid != fallback_bid)
            ? (uintptr_t)_PyObject_GenericGetAttrValue : 0,
        .use_generic_getattro_flag = (absent_bid == fallback_bid) ? 1 : 0,
        .non_generic_bid = non_generic_bid,
        .fallback_bid = fallback_bid,
        .want_meta = 1,
        .want_val_ptr = 1,
    };
    MJL1ProbeResult probe;
    if (_PyMethodSpecial_EmitTypeCacheL1Probe(m, site->py_word, be->frame_phase, site,
                                   next_slot, l1_cur, l1_tp, name, &pspec, &probe) < 0) {
        return -1;
    }

    if (_PyMethodSpecial_EmitGetattrL1HitBlocks(site, be->frame_phase, next_slot, &probe,
                                   obj_slot, name, ok_bid, ok_pslot,
                                   absent_bid, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline 2-4 way FB_POLY PIC + 2-way L1 probe for GetMethod.Generic
 * (obj.ValueGetmethod): handles DESCR_FUNC / DESCR_METHOD with INST_NO_DICT
 * or valid INST_NOT_IN_KEYS. */
int
_PyMethodSpecial_TryInlineGetmethodL1(const MJInlineSite *site, uint16_t *next_slot,
                        MJBlockEmit *be, const _PyJitRef *args,
                        const _PyFbHeader *fh,
                        int32_t ok_bid, int16_t ok_pslot,
                        int16_t ok_sslot, int32_t err_bid,
                        int16_t err_pslot, int16_t err_sslot)
{
    MJMethod *m = site->m;
    static_assert(((_Py_TYPECACHE_META_NONINLINE_FUNC_BASE | _Py_TYPECACHE_INST_NOT_IN_KEYS) &
                   _Py_TYPECACHE_META_GETMETHOD_MASK) == _Py_TYPECACHE_META_GETMETHOD_VAL &&
                  ((_Py_TYPECACHE_META_NONINLINE_METH_BASE | _Py_TYPECACHE_INST_NO_DICT) &
                   _Py_TYPECACHE_META_GETMETHOD_MASK) == _Py_TYPECACHE_META_GETMETHOD_VAL,
                  "GetMethod L1 assumes _Py_TYPECACHE_META_GETMETHOD_MASK/VAL");
    static_assert((_Py_TYPECACHE_INST_NO_DICT & _Py_TYPECACHE_META_GETMETHOD_NODICT_BIT) != 0 &&
                  (_Py_TYPECACHE_INST_NOT_IN_KEYS & _Py_TYPECACHE_META_GETMETHOD_NODICT_BIT) == 0,
                  "GetMethod L1 assumes _Py_TYPECACHE_META_GETMETHOD_NODICT_BIT");
    if (!mj_can_inline_typecache_l1() || ok_pslot < 0 || ok_sslot < 0 ||
        fh == NULL || fh->kind != FB_ATTR ||
        *next_slot + 6u > MJ_EBB_MAX_TPL ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int is_poly = (fh->state == FB_POLY &&
                   _PyIR_DeclaredArm(site->handler) == ROP_HANDLER_GetMethod_Generic);
    if (fh->state != FB_MEGA && !is_poly) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    _PyJitRef v = args[0];
    _PyJitRef name_ref = args[1];
    if (name_ref >= sp.n || sp.ins[name_ref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)sp.ins[name_ref].imm;
    if (name == NULL || !_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    if (obj_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fb_out = mj_emit_node(
        &fbe, _PyJitB_core_Slot(_PyJit_Ops[_PyJIT_OP_obj_ValueGetmethod].out_size),
        _PyJIT_REP_PTR);
    _PyJitRef fb_args[3] = {
        site_load_slot(site, &fbe, obj_slot),
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name),
        fb_out,
    };
    int32_t fb_succs[2] = { ok_bid, err_bid };
    int16_t fb_pslots[2] = { ok_pslot, err_pslot };
    int16_t fb_sslots[2] = { ok_sslot, err_sslot };
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), _PyJIT_OP_obj_ValueGetmethod,
                          fb_args, 3, fb_out, 2,
                          site_needs_drain(site, _PyJIT_OP_obj_ValueGetmethod),
                          fb_succs, fb_pslots, fb_sslots);

    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(v), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    MJAttrPicRow pic_rows[FB_POLY_SIZE];
    int total_poly = 0;
    int npic = mj_collect_attr_pic(site, fh, name, 1, is_poly ? FB_POLY_SIZE : 2,
                                   pic_rows, &total_poly);
    MJAttrPicOpts opts = { .op_mode = 1, .obj_slot = obj_slot, .val_slot = -1 };
    if (is_poly && npic >= 2 && npic == total_poly) {
        return emit_poly_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                    ok_bid, ok_pslot, ok_sslot,
                                    fallback_bid, fallback_bid);
    }

    MJBlockEmit l1be;
    MJBlockEmit *l1_cur = be;
    _PyJitRef l1_tp = tp;
    if (emit_attr_pic_or_baseslot_prefix(
            site, be, next_slot, NULL, 0, pic_rows, npic, &opts, tp,
            ok_bid, ok_pslot, ok_sslot, fallback_bid,
            &l1be, &l1_cur, &l1_tp) < 0) {
        return -1;
    }

    int32_t valid_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t inline_slot_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t hit_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (valid_bid < 0 || inline_slot_bid < 0 || hit_bid < 0) {
        return -1;
    }
    MJL1ProbeSpec pspec = {
        .obj_slot = obj_slot,
        .tp_reload_kind = 0,
        .use_generic_getattro_flag = 1,
        .non_generic_bid = fallback_bid,
        .fallback_bid = fallback_bid,
        .want_meta = 1,
        .want_val = 1,
    };
    MJL1ProbeResult probe;
    if (_PyMethodSpecial_EmitTypeCacheL1Probe(m, site->py_word, be->frame_phase, site,
                                   next_slot, l1_cur, l1_tp, name, &pspec, &probe) < 0) {
        return -1;
    }

    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, m, probe.hit_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef meta = mj_load_tpl(&lbe, probe.meta_slot, _PyJIT_REP_I64);
    /* Single mask check matches non-inline FUNC|METHOD with NOT_IN_KEYS|NO_DICT;
     * inline-slot FUNC|METHOD (0x40..0x7F) chains into inline_slot_bid. */
    _PyJitRef gm_bits = be_arith_i64(
        &lbe, _PyJIT_OP_arith_And, meta,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64,
                             (int64_t)_Py_TYPECACHE_META_GETMETHOD_MASK));
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_Eq, gm_bits,
                     _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_GETMETHOD_VAL),
                     inline_slot_bid) < 0) {
        return -1;
    }
    _PyJitRef is_nodict_bit = be_arith_i64(
        &lbe, _PyJIT_OP_arith_And, meta,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64,
                             (int64_t)_Py_TYPECACHE_META_GETMETHOD_NODICT_BIT));
    _PyJitRef is_nodict = be_cmp_bool(
        &lbe, _PyJIT_OP_arith_Ne, is_nodict_bit,
        _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 0));
    _PyMethodCfg_SetBranch(lbe.m, jit_block_id(lbe.bid), is_nodict,
                           jit_block_id(hit_bid), jit_block_id(valid_bid));

    /* INST_INLINE_SLOT | (DESCR_METHOD | DESCR_FUNC) (0x40..0x7F): verify
     * values->valid != 0 and slot is absent (ix >= cap || values[ix] == 0). */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, inline_slot_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef imeta = mj_load_tpl(&ibe, probe.meta_slot, _PyJIT_REP_I64);
    _PyJitRef isub = be_arith_i64(
        &ibe, _PyJIT_OP_arith_Sub, imeta,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64,
                             (int64_t)_Py_TYPECACHE_META_INLINE_METHOD_BASE));
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_LtU, isub,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0x40),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef i_ix = be_arith_i64(
        &ibe, _PyJIT_OP_arith_And, imeta,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)_Py_TYPECACHE_META_IX_MASK));
    _PyJitRef i_obj = mj_emit_node(&ibe, _PyJitB_val_AsObject(site_load_slot(site, &ibe, obj_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef i_vals = be_emit_obj_inline_values_ptr(&ibe, i_obj, 0);
    _PyJitRef i_valid = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_vals, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Ne, i_valid,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef i_cap = _PyMethodJit_BeLoadFieldCached(
        &ibe, i_vals, JIT_FIELD(InlineValues_capacity), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_LtU, i_ix, i_cap, hit_bid) < 0) {
        return -1;
    }
    _PyJitRef i_sval = _PyMethodJit_BeLoadFieldIndexed(
        &ibe, i_vals, i_ix, JIT_FIELD(InlineValues_values), _PyJIT_REP_WORD);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Eq, i_sval,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(ibe.m, jit_block_id(ibe.bid), jit_block_id(hit_bid));

    /* INST_NOT_IN_KEYS: verify inline values->valid != 0 before returning method. */
    MJBlockEmit vbe;
    _PyMethodJit_BeInit(&vbe, m, valid_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef v_obj = mj_emit_node(&vbe, _PyJitB_val_AsObject(site_load_slot(site, &vbe, obj_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef values = be_emit_obj_inline_values_ptr(&vbe, v_obj, 0);
    _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
        &vbe, values, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&vbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&vbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(vbe.m, jit_block_id(vbe.bid), jit_block_id(hit_bid));

    /* Shared hit epilogue: duplicate cached descriptor and receiver. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hit_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef descr_val = mj_load_tpl(&hbe, probe.val_slot, _PyJIT_REP_WORD);
    _PyJitRef m_dup = _PyMethodJit_BeDup(&hbe, descr_val);
    _PyJitRef s_dup = _PyMethodJit_BeDup(&hbe, site_load_slot(site, &hbe, obj_slot));
    mj_store_tpl(&hbe, JIT_TPL_SLOT(ok_pslot), m_dup);
    mj_store_tpl(&hbe, JIT_TPL_SLOT(ok_sslot), s_dup);
    _PyMethodCfg_SetJump(hbe.m, jit_block_id(hbe.bid), jit_block_id(ok_bid));
    return m->failed ? -1 : 1;
}

/* Inline 2-4 way FB_POLY PIC + 2-way L1 probe for AttrWrite.Generic
 * (obj.ValueSetattr): overwrites an existing inline-values slot when no
 * managed dict exists (no shape/size/watcher change). */
static int
emit_l1_inline_setattr_block(const MJInlineSite *site, int32_t bid,
                             MJFramePhase frame_phase, JitTplSlot meta_slot,
                             int is_bsize16, int obj_slot, int val_slot,
                             int val_is_const, int64_t val_const_word,
                             PyObject *name,
                             int32_t ok_bid, int32_t meta_fail_bid,
                             int32_t fallback_bid)
{
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, site->m, bid, site->py_word, frame_phase, NULL);
    _PyJitRef meta = mj_load_tpl(&hbe, meta_slot, _PyJIT_REP_I64);
    int64_t meta_end = is_bsize16
        ? (int64_t)_Py_TYPECACHE_META_INLINE_NONE_16_END
        : (int64_t)_Py_TYPECACHE_META_INLINE_NONE_END;
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, meta,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, meta_end),
                     meta_fail_bid) < 0) {
        return -1;
    }
    _PyJitRef ix = is_bsize16
        ? meta
        : be_arith_i64(&hbe, _PyJIT_OP_arith_And, meta,
                       _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                            (int64_t)_Py_TYPECACHE_META_IX_MASK));
    _PyJitRef h_obj = mj_emit_node(&hbe, _PyJitB_val_AsObject(site_load_slot(site, &hbe, obj_slot)),
                          _PyJIT_REP_PTR);
    _PyJitRef mdict = _PyMethodJit_BeLoadAtOff(
        &hbe, h_obj, (int64_t)MANAGED_DICT_OFFSET, _PyJIT_REP_PTR);
    int32_t mdict_bid = emit_materialized_dict_setattr_block(
        site, frame_phase, obj_slot, val_slot, val_is_const, val_const_word,
        name, 0, 0, (int)meta_slot.idx, is_bsize16, ok_bid, fallback_bid);
    if (mdict_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Eq, mdict,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_PTR, 0),
                     mdict_bid) < 0) {
        return -1;
    }
    _PyJitRef values = be_emit_obj_inline_values_ptr(&hbe, h_obj, is_bsize16);
    _PyJitRef valid = _PyMethodJit_BeLoadFieldCached(
        &hbe, values, JIT_FIELD(InlineValues_valid), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadFieldCached(
        &hbe, values, JIT_FIELD(InlineValues_capacity), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, ix, cap, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef old = _PyMethodJit_BeLoadFieldIndexed(
        &hbe, values, ix, JIT_FIELD(InlineValues_values), _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, old,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef new_v = _PyMethodJit_BeDup(
        &hbe,
        val_is_const
            ? _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, val_const_word)
            : site_load_slot(site, &hbe, val_slot));
    _PyMethodJit_BeInitFieldIndexed(
        &hbe, values, ix, JIT_FIELD(InlineValues_values), new_v);
    _PyMethodJit_BeCloseEx(&hbe, old, site->ic != NULL);
    _PyMethodCfg_SetJump(hbe.m, jit_block_id(hbe.bid), jit_block_id(ok_bid));
    return 0;
}

int
_PyMethodSpecial_TryInlineSetattrL1(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      const _PyFbHeader *fh,
                      int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                      int32_t err_bid, int16_t err_pslot, int16_t err_sslot)
{
    MJMethod *m = site->m;
    if (_PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) &&
        !mj_should_expand_rich_fallback(m, site->py_word, 0))
    {
        return 0;
    }
    if (!mj_can_inline_typecache_l1() || fh == NULL || fh->kind != FB_ATTR ||
        (fh->state != FB_MEGA && fh->state != FB_POLY) ||
        _PyIR_DeclaredArm(site->handler) != ROP_HANDLER_AttrWrite_Generic ||
        *next_slot + 6u > MJ_EBB_MAX_TPL ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    _PyJitRef v = args[0];
    _PyJitRef name_ref = args[1];
    _PyJitRef val_ref = args[2];
    if (name_ref >= sp.n || sp.ins[name_ref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)sp.ins[name_ref].imm;
    if (name == NULL || !_Py_TYPECACHE_CACHEABLE_NAME(name)) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    int val_slot = site_find_src_slot(site, 1);
    if (obj_slot < 0 || val_slot < 0) {
        return 0;
    }
    int val_is_const = (val_ref < sp.n &&
                        sp.ins[val_ref].op == _PyJIT_OP_core_Const);
    int64_t val_const_word = val_is_const ? sp.ins[val_ref].imm : 0;

    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fb_args[3] = {
        site_load_slot(site, &fbe, obj_slot),
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name),
        val_is_const
            ? _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, val_const_word)
            : site_load_slot(site, &fbe, val_slot),
    };
    int32_t fb_succs[2] = { ok_bid, err_bid };
    int16_t fb_pslots[2] = { ok_pslot, err_pslot };
    int16_t fb_sslots[2] = { ok_sslot, err_sslot };
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), _PyJIT_OP_obj_ValueSetattr,
                          fb_args, 3, _PyJIT_NO_REF, 2,
                          site_needs_drain(site, _PyJIT_OP_obj_ValueSetattr),
                          fb_succs, fb_pslots, fb_sslots);

    _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(v), _PyJIT_REP_PTR);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    MJBaseSlotSpec base_slot;
    int base_all_match = 0;
    int has_base_slot = mj_detect_base_slot(site, fh, name, 2,
                                            &base_slot, &base_all_match);

    MJAttrPicRow pic_rows[FB_POLY_SIZE];
    int total_poly = 0;
    int is_poly = (fh->state == FB_POLY);
    int npic = (!has_base_slot)
        ? mj_collect_attr_pic(site, fh, name, 2, is_poly ? FB_POLY_SIZE : 2,
                              pic_rows, &total_poly) : 0;
    MJAttrPicOpts opts = {
        .op_mode = 2,
        .obj_slot = obj_slot,
        .val_slot = val_slot,
        .val_is_const = val_is_const,
        .val_const_word = val_const_word,
        .name = name,
    };
    if (is_poly && npic >= 2 && npic == total_poly) {
        return emit_poly_pic_ladder(site, be, next_slot, tp, pic_rows, npic, &opts,
                                    ok_bid, -1, -1, fallback_bid, fallback_bid);
    }

    MJBlockEmit l1be;
    MJBlockEmit *l1_cur = be;
    _PyJitRef l1_tp = tp;
    if (emit_attr_pic_or_baseslot_prefix(
            site, be, next_slot,
            has_base_slot ? &base_slot : NULL, base_all_match,
            pic_rows, npic, &opts, tp, ok_bid, -1, -1, fallback_bid,
            &l1be, &l1_cur, &l1_tp) < 0) {
        return -1;
    }

    MJL1ProbeSpec pspec = {
        .obj_slot = obj_slot,
        .tp_reload_kind = 0,
        .slot_guard_off = (int64_t)offsetof(PyTypeObject, tp_value.setattro),
        .slot_guard_fn = (uintptr_t)_PyObject_GenericSetAttrValue,
        .non_generic_bid = fallback_bid,
        .fallback_bid = fallback_bid,
        .want_meta = 1,
    };
    MJL1ProbeResult probe;
    if (_PyMethodSpecial_EmitTypeCacheL1Probe(m, site->py_word, be->frame_phase, site,
                                   next_slot, l1_cur, l1_tp, name, &pspec, &probe) < 0) {
        return -1;
    }

    int32_t gen_inline_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (gen_inline_bid < 0) {
        return -1;
    }
    if (emit_l1_inline_setattr_block(site, probe.hit_bid, be->frame_phase,
                                     probe.meta_slot, 1,
                                     obj_slot, val_slot, val_is_const,
                                     val_const_word, name, ok_bid,
                                     gen_inline_bid, fallback_bid) < 0) {
        return -1;
    }
    if (emit_l1_inline_setattr_block(site, gen_inline_bid, be->frame_phase,
                                     probe.meta_slot, 0,
                                     obj_slot, val_slot, val_is_const,
                                     val_const_word, name, ok_bid,
                                     fallback_bid, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

#ifndef Py_GIL_DISABLED
/* Emit the super_cache probe block for (cls_tp, obj_tp, name) and dispatch
 * the hit to ok_bid (or jump to fallback_bid on miss/dynamic descriptor).
 * Soundness: super_cache entries are keyed by (su_type_ver, obj_type_ver, name)
 * where both tags are nonzero and only populated after supercheck verified
 * PyType_IsSubtype(obj_type, su_type). */
static int
emit_super_cache_probe(const MJInlineSite *site,
                       int32_t probe_bid, MJFramePhase phase,
                       PyObject *name, int is_method, int r_slot,
                       int16_t cls_tp_tpl, int16_t obj_tp_tpl,
                       int16_t is_cls_tpl, int16_t ent_tpl,
                       int32_t ok_bid, int16_t ok_pslot, int16_t ok_sslot,
                       int32_t fallback_bid)
{
    MJMethod *m = site->m;
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, probe_bid, site->py_word, phase, NULL);
    _PyJitRef p_cls_tp = mj_load_tpl(&pbe, JIT_TPL_SLOT(cls_tp_tpl), _PyJIT_REP_PTR);
    _PyJitRef p_obj_tp = mj_load_tpl(&pbe, JIT_TPL_SLOT(obj_tp_tpl), _PyJIT_REP_PTR);

    _PyJitRef su_ver = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_cls_tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Ne, su_ver,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj_ver = _PyMethodJit_BeLoadFieldCached(
        &pbe, p_obj_tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Ne, obj_ver,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }

    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        &pbe, _PyMethodJit_BeThread(&pbe), JIT_FIELD(Thread_interp),
        _PyJIT_REP_PTR, -1);
    _PyJitRef mut_depth = _PyMethodJit_BeLoadFieldCached(
        &pbe, interp, JIT_FIELD(Interp_mutation_depth), _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, mut_depth,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cache = _PyMethodJit_BeLoadFieldCached(
        &pbe, interp, JIT_FIELD(Interp_super_cache), _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Ne, cache,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_PTR, 0),
                     fallback_bid) < 0) {
        return -1;
    }

    _PyJitRef h0 = be_arith_i64(
        &pbe, _PyJIT_OP_arith_Shl, obj_ver,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, _Py_SUPER_CACHE_HASH_SHIFT));
    _PyJitRef h1 = be_arith_i64(&pbe, _PyJIT_OP_arith_Xor, h0, su_ver);
    _PyJitRef h2 = be_arith_i64(
        &pbe, _PyJIT_OP_arith_Xor, h1,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64,
                             (int64_t)((uint64_t)(uintptr_t)name >> 3)));
    _PyJitRef h3 = be_arith_i64(
        &pbe, _PyJIT_OP_arith_Mul, h2,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, (int64_t)_Py_SUPER_CACHE_HASH_MUL));
    _PyJitRef h4 = be_arith_i64(
        &pbe, _PyJIT_OP_arith_Shr, h3,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, _Py_SUPER_CACHE_HASH_RSHIFT));
    _PyJitRef idx = be_arith_i64(
        &pbe, _PyJIT_OP_arith_And, h4,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, (int64_t)_Py_SUPER_CACHE_MASK));
    _PyJitRef ent = be_ptr_at_indexed_off(
        &pbe, cache, idx, _Py_SUPER_CACHE_ENTRY_SHIFT, 0);

    _PyJitRef e_su_ver = _PyMethodJit_BeLoadU32At(
        &pbe, ent, (int64_t)offsetof(struct _super_lookup_entry, su_type_ver));
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, e_su_ver, su_ver, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef e_obj_ver = _PyMethodJit_BeLoadU32At(
        &pbe, ent, (int64_t)offsetof(struct _super_lookup_entry, obj_type_ver));
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, e_obj_ver, obj_ver, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef e_name = _PyMethodJit_BeLoadAtOff(
        &pbe, ent, (int64_t)offsetof(struct _super_lookup_entry, name),
        _PyJIT_REP_PTR);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, e_name,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)name),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef e_flags = _PyMethodJit_BeLoadU32At(
        &pbe, ent, (int64_t)offsetof(struct _super_lookup_entry, flags));
    if (!is_method) {
        _PyJitRef flag_ok = be_arith_i64(
            &pbe, _PyJIT_OP_arith_And, e_flags,
            _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64,
                                 (int64_t)_Py_SUPER_CACHE_FLAG_IMMUTABLE_NO_DESCR));
        if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Ne, flag_ok,
                         _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef descr = _PyMethodJit_BeLoadAtOff(
            &pbe, ent, (int64_t)offsetof(struct _super_lookup_entry, descr),
            _PyJIT_REP_WORD);
        mj_store_tpl(&pbe, JIT_TPL_SLOT(ok_pslot), _PyMethodJit_BeDup(&pbe, descr));
        _PyMethodCfg_SetJump(pbe.m, jit_block_id(pbe.bid), jit_block_id(ok_bid));
        return m->failed ? -1 : 1;
    }

    /* Method-mode super lookup: handle both IMMUTABLE_METHOD_DESCR (instance
     * receiver with generic getattro -> return (descr, self)) and
     * IMMUTABLE_NO_DESCR (e.g. super().__new__ -> return (descr, NULL)). */
    int32_t nod_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t mdesc_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (nod_bid < 0 || mdesc_bid < 0) {
        return -1;
    }
    mj_store_tpl(&pbe, JIT_TPL_SLOT(ent_tpl), ent);

    _PyJitRef is_nod_bit = be_arith_i64(
        &pbe, _PyJIT_OP_arith_And, e_flags,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64,
                             (int64_t)_Py_SUPER_CACHE_FLAG_IMMUTABLE_NO_DESCR));
    _PyJitRef is_nod = be_cmp_bool(
        &pbe, _PyJIT_OP_arith_Ne, is_nod_bit,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 0));
    _PyMethodCfg_SetBranch(pbe.m, jit_block_id(pbe.bid), is_nod,
                           jit_block_id(nod_bid), jit_block_id(mdesc_bid));

    {
        MJBlockEmit nbe;
        _PyMethodJit_BeInit(&nbe, m, nod_bid, site->py_word, phase, NULL);
        _PyJitRef n_ent = mj_load_tpl(&nbe, JIT_TPL_SLOT(ent_tpl), _PyJIT_REP_PTR);
        _PyJitRef descr = _PyMethodJit_BeLoadAtOff(
            &nbe, n_ent, (int64_t)offsetof(struct _super_lookup_entry, descr),
            _PyJIT_REP_WORD);
        mj_store_tpl(&nbe, JIT_TPL_SLOT(ok_pslot), _PyMethodJit_BeDup(&nbe, descr));
        mj_store_tpl(&nbe, JIT_TPL_SLOT(ok_sslot), _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD, 0));
        _PyMethodCfg_SetJump(nbe.m, jit_block_id(nbe.bid), jit_block_id(ok_bid));
    }

    {
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, mdesc_bid, site->py_word, phase, NULL);
        _PyJitRef m_is_cls = mj_load_tpl(&mbe, JIT_TPL_SLOT(is_cls_tpl), _PyJIT_REP_I64);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Eq, m_is_cls,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef m_tp = mj_load_tpl(&mbe, JIT_TPL_SLOT(obj_tp_tpl), _PyJIT_REP_PTR);
        _PyJitRef getattro = _PyMethodJit_BeLoadAtOff(
            &mbe, m_tp, (int64_t)offsetof(PyTypeObject, tp_getattro),
            _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Eq, getattro,
                         _PyMethodJit_BeConst(
                             &mbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)PyObject_GenericGetAttr),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef m_ent = mj_load_tpl(&mbe, JIT_TPL_SLOT(ent_tpl), _PyJIT_REP_PTR);
        _PyJitRef mf = _PyMethodJit_BeLoadU32At(
            &mbe, m_ent, (int64_t)offsetof(struct _super_lookup_entry, flags));
        _PyJitRef mf_ok = be_arith_i64(
            &mbe, _PyJIT_OP_arith_And, mf,
            _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64,
                                 (int64_t)_Py_SUPER_CACHE_FLAG_IMMUTABLE_METHOD_DESCR));
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Ne, mf_ok,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef descr = _PyMethodJit_BeLoadAtOff(
            &mbe, m_ent, (int64_t)offsetof(struct _super_lookup_entry, descr),
            _PyJIT_REP_WORD);
        _PyJitRef m_self = site_load_slot(site, &mbe, r_slot);
        mj_store_tpl(&mbe, JIT_TPL_SLOT(ok_pslot), _PyMethodJit_BeDup(&mbe, descr));
        mj_store_tpl(&mbe, JIT_TPL_SLOT(ok_sslot), _PyMethodJit_BeDup(&mbe, m_self));
        _PyMethodCfg_SetJump(mbe.m, jit_block_id(mbe.bid), jit_block_id(ok_bid));
    }
    return m->failed ? -1 : 1;
}
#endif

/* Inline super_cache lookup for obj.SuperLookupBuiltin[Method].
 * Handles both instance receivers (obj_tp = Py_TYPE(self)) and class receivers
 * (e.g. super().__new__(cls, ...) where obj_tp = self); misses and dynamic
 * descriptors fall back cleanly to the C helper. */
int
_PyMethodSpecial_TryInlineSuperLookup(const MJInlineSite *site,
                                      uint16_t *next_slot,
                                      MJBlockEmit *be,
                                      uint16_t call_op,
                                      const _PyJitRef *args,
                                      int is_method,
                                      int32_t ok_bid, int16_t ok_pslot,
                                      int16_t ok_sslot, int32_t err_bid,
                                      int16_t err_pslot, int16_t err_sslot)
{
#ifdef Py_GIL_DISABLED
    (void)site; (void)next_slot; (void)be; (void)call_op; (void)args; (void)is_method;
    (void)ok_bid; (void)ok_pslot; (void)ok_sslot;
    (void)err_bid; (void)err_pslot; (void)err_sslot;
    return 0;
#else
    MJMethod *m = site->m;
    if (ok_pslot < 0 || (is_method && ok_sslot < 0) || _PyMethodCfg_IsCold(be->m, jit_block_id(be->bid)) ||
        _PyMethodCfg_NumGuards(be->m, jit_block_id(be->bid)) >= MJ_MAX_BLOCK_GUARDS - 13) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    _PyJitRef name_ref = args[3];
    if (name_ref >= sp.n || sp.ins[name_ref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)sp.ins[name_ref].imm;
    if (name == NULL || !PyUnicode_CheckExact(name)) {
        return 0;
    }
    uint16_t tpl_need = is_method ? 4u : 3u;
    JitTplSlot tpl_base_h = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, tpl_need, &tpl_base_h)) {
        return 0;
    }
    uint16_t tpl_base = tpl_base_h.idx;
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    int fixed = fmt->fixed_words;
    const _PyIRWord *wp = &site->words[site->word_idx];
    int g_slot = (int)_PyIR_SpanElementAt(wp, 0, fixed, 0);
    int c_slot = (int)_PyIR_SpanElementAt(wp, 0, fixed, 1);
    int r_slot = (int)_PyIR_SpanElementAt(wp, 0, fixed, 2);

    int32_t fallback_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fb_g = site_load_slot(site, &fbe, g_slot);
    _PyJitRef fb_c = site_load_slot(site, &fbe, c_slot);
    _PyJitRef fb_r = site_load_slot(site, &fbe, r_slot);
    _PyJitRef fb_n = _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)name);
    _PyJitRef fb_args[5] = { fb_g, fb_c, fb_r, fb_n, _PyJIT_NO_REF };
    uint8_t fb_nargs = 4;
    _PyJitRef fb_out_slot = _PyJIT_NO_REF;
    if (is_method) {
        _PyJitRef fb_slot = mj_emit_node(
            &fbe, _PyJitB_core_Slot(_PyJit_Ops[call_op].out_size),
            _PyJIT_REP_PTR);
        fb_nargs = 5;
        fb_args[4] = fb_slot;
        fb_out_slot = fb_slot;
    }
    int32_t fb_succs[2] = { ok_bid, err_bid };
    int16_t fb_pslots[2] = { ok_pslot, err_pslot };
    int16_t fb_sslots[2] = { ok_sslot, err_sslot };
    _PyMethodCfg_SetCases(m, jit_block_id(fbe.bid), call_op,
                          fb_args, fb_nargs, fb_out_slot, 2,
                          site_needs_drain(site, call_op),
                          fb_succs, fb_pslots, fb_sslots);

    _PyJitRef cls_v = args[1];
    _PyJitRef self_v = args[2];
    _PyJitRef self_is_obj = mj_emit_node(be, _PyJitB_val_IsObject(self_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, self_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cls_tp = mj_emit_node(be, _PyJitB_val_AsObject(cls_v), _PyJIT_REP_PTR);
    _PyJitRef self_obj = mj_emit_node(be, _PyJitB_val_AsObject(self_v), _PyJIT_REP_PTR);
    _PyJitRef self_tp = _PyMethodJit_BeLoadFieldCached(
        be, self_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);

    /* Handle both instance receivers (obj_tp = Py_TYPE(self)) and class
     * receivers (e.g. super().__new__(cls, ...) where obj_tp = self). */
    int32_t inst_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t cls_recv_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    int32_t probe_bid = _PyMethodCfg_AddBlock(m, -1, 0).v;
    if (inst_bid < 0 || cls_recv_bid < 0 || probe_bid < 0) {
        return -1;
    }
    MJFramePhase phase = be->frame_phase;
    int16_t obj_tp_tpl = (int16_t)tpl_base;
    int16_t is_cls_tpl = (int16_t)(tpl_base + 1u);
    int16_t cls_tp_tpl = (int16_t)(tpl_base + 2u);
    int16_t ent_tpl = is_method ? (int16_t)(tpl_base + 3u) : -1;
    mj_store_tpl(be, JIT_TPL_SLOT(cls_tp_tpl), cls_tp);

    _PyJitRef tp_flags = _PyMethodJit_BeLoadFieldCached(
        be, self_tp, JIT_FIELD(Type_flags), _PyJIT_REP_I64, -1);
    _PyJitRef is_type_sub = be_arith_i64(
        be, _PyJIT_OP_arith_And, tp_flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)Py_TPFLAGS_TYPE_SUBCLASS));
    _PyJitRef is_cls_cond = be_cmp_bool(
        be, _PyJIT_OP_arith_Ne, is_type_sub,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    _PyMethodCfg_SetBranch(be->m, jit_block_id(be->bid), is_cls_cond,
                           jit_block_id(cls_recv_bid), jit_block_id(inst_bid));

    {
        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, inst_bid, site->py_word, phase, NULL);
        _PyJitRef iv = site_load_slot(site, &ibe, r_slot);
        _PyJitRef io = mj_emit_node(&ibe, _PyJitB_val_AsObject(iv), _PyJIT_REP_PTR);
        _PyJitRef itp = _PyMethodJit_BeLoadFieldCached(
            &ibe, io, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
        mj_store_tpl(&ibe, JIT_TPL_SLOT(obj_tp_tpl), itp);
        mj_store_tpl(&ibe, JIT_TPL_SLOT(is_cls_tpl), _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0));
        _PyMethodCfg_SetJump(ibe.m, jit_block_id(ibe.bid), jit_block_id(probe_bid));
    }

    {
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, cls_recv_bid, site->py_word, phase, NULL);
        _PyJitRef cv = site_load_slot(site, &cbe, r_slot);
        _PyJitRef co = mj_emit_node(&cbe, _PyJitB_val_AsObject(cv), _PyJIT_REP_PTR);
        mj_store_tpl(&cbe, JIT_TPL_SLOT(obj_tp_tpl), co);
        mj_store_tpl(&cbe, JIT_TPL_SLOT(is_cls_tpl), _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 1));
        _PyMethodCfg_SetJump(cbe.m, jit_block_id(cbe.bid), jit_block_id(probe_bid));
    }

    return emit_super_cache_probe(
        site, probe_bid, phase, name, is_method, r_slot,
        cls_tp_tpl, obj_tp_tpl, is_cls_tpl, ent_tpl,
        ok_bid, ok_pslot, ok_sslot, fallback_bid);
#endif
}

#endif  /* _PY_JIT_SUPPORTED */
