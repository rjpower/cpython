/* Hand-lowered builtin and method intrinsics (len, isinstance, issubclass,
 * getattr, hasattr, list.append, list.pop, dict.get, str.startswith/endswith,
 * math.floor/ceil, int) for the method JIT (Python/jit/method/special_intrinsics.c). */

#include "Python.h"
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

#include "special.h"

static int
emit_isinstance_check_false_block(const MJInlineSite *site, MJFramePhase phase,
                                  int32_t check_bid, int a0_slot,
                                  int32_t ok_bid, int16_t ok_pslot,
                                  int32_t fallback_bid)
{
    MJMethod *m = site->m;
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, check_bid, site->py_word, phase, NULL);
    _PyJitRef fx = site_load_slot(site, &cbe, a0_slot);
    _PyJitRef fxo = _PyMethodJit_BeEmitUnary(&cbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, fx);
    _PyJitRef ftp = _PyMethodJit_BeLoadFieldCached(&cbe, fxo,
                                                   _PyJIT_FIELD_Object_type,
                                                   _PyJIT_REP_PTR, -1);
    _PyJitRef mro_pri = _PyMethodJit_BeLoadU8At(
        &cbe, ftp, (int64_t)offsetof(PyTypeObject, tp_mro_in_primary));
    _PyJitRef mro_ok = _PyMethodJit_BeEmitBinop(
        &cbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        mro_pri, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&cbe, mro_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef aflags = _PyMethodJit_BeLoadU8At(
        &cbe, ftp, (int64_t)offsetof(PyTypeObject, _tp_attr_flags));
    _PyJitRef has_oc = _PyMethodJit_BeEmitBinop(
        &cbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        aflags, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, _Py_TPATTR_OBJECT_CLASS));
    _PyJitRef oc_ok = _PyMethodJit_BeEmitBinop(
        &cbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        has_oc, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&cbe, oc_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&cbe, (uint16_t)ok_pslot,
                            _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD,
                                                 (int64_t)_PyValue_Word(PyValue_False)));
    be_block(&cbe)->term = MJ_TERM_JUMP;
    be_block(&cbe)->succ[0] = ok_bid;
    return m->failed ? -1 : 0;
}


static int32_t
emit_isinstance_plain_meta_block(MJMethod *m, uint32_t w, MJFramePhase phase,
                                 uint16_t *next_slot, MJBlockEmit *cbe,
                                 _PyJitRef ctp, int32_t sub_bid,
                                 int32_t fallback_bid)
{
    PyObject *ic_name = &_Py_ID(__instancecheck__);
    PyObject *type_ic = _PyType_LookupRef(&PyType_Type, ic_name);
    if (type_ic == NULL) {
        PyErr_Clear();
        return fallback_bid;
    }
    int64_t ic_word = (int64_t)_PyValue_Word(PyValue_FromObjectBorrow(type_ic));
    Py_DECREF(type_ic);
    if (!mj_can_inline_typecache_l1() || !_Py_TYPECACHE_CACHEABLE_NAME(ic_name)) {
        return fallback_bid;
    }
    int32_t meta_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (meta_bid < 0) {
        return -1;
    }
    int16_t ctp_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(cbe, (uint16_t)ctp_slot, ctp);
    MJBlockEmit mbe;
    _PyMethodJit_BeInit(&mbe, m, meta_bid, w, phase, NULL);
    _PyJitRef meta = _PyMethodJit_BeLoadTpl(&mbe, (uint16_t)ctp_slot, _PyJIT_REP_PTR);
    _PyJitRef mflags = _PyMethodJit_BeLoadAtOff(
        &mbe, meta, (int64_t)offsetof(PyTypeObject, tp_flags), _PyJIT_REP_I64);
    _PyJitRef is_tsub = _PyMethodJit_BeEmitBinop(
        &mbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
        mflags, _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64,
                                     (int64_t)Py_TPFLAGS_TYPE_SUBCLASS));
    _PyJitRef tsub_ok = _PyMethodJit_BeEmitBinop(
        &mbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
        is_tsub, _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&mbe, tsub_ok, fallback_bid) < 0) {
        return -1;
    }
    MJL1ProbeSpec pspec = {
        .obj_slot = (int)ctp_slot,
        .tp_reload_kind = 2,
        .fallback_bid = fallback_bid,
        .want_val = 1,
    };
    MJL1ProbeResult probe;
    if (_PyMethodSpecial_EmitTypeCacheL1Probe(m, w, phase, NULL, next_slot, &mbe, meta,
                                   ic_name, &pspec, &probe) < 0) {
        return -1;
    }
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, probe.hit_bid, w, phase, NULL);
    _PyJitRef e_val = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)probe.val_slot, _PyJIT_REP_WORD);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Eq, e_val,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, ic_word),
                     fallback_bid) < 0) {
        return -1;
    }
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = sub_bid;
    return meta_bid;
}


static int
isinstance_extract_const_types(const MJInlineSite *site, const MJBlockEmit *be,
                               _PyJitRef cls_ref, int a1_slot,
                               PyTypeObject *types[4],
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
        PyTypeObject *t = (PyTypeObject *)co;
        if (!from_hint) {
            *out_known_type = 1;
        }
        if ((t->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) &&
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
            PyTypeObject *t = (PyTypeObject *)io;
            if (!(t->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) ||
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

static int
emit_isinstance_nonobj_runtime(const MJInlineSite *site, MJFramePhase phase,
                               uint16_t *next_slot, int32_t nonobj_rt_bid,
                               int a0_slot, int16_t co_slot,
                               int cls_known_type, int32_t true_bid,
                               int32_t false_rt_bid, int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int32_t nonobj_t2_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t nonobj_cls_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t nonobj_int_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t nonobj_flt_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (nonobj_t2_bid < 0 || nonobj_cls_bid < 0 ||
        nonobj_int_bid < 0 || nonobj_flt_bid < 0) {
        return -1;
    }
    int16_t xtp_slot = special_alloc_tpl(m, next_slot);
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, nonobj_rt_bid, site->py_word, phase, NULL);
    _PyJitRef nx = site_load_slot(site, &nbe, a0_slot);
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &nbe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, nx, nx);
    be_block(&nbe)->term = MJ_TERM_BRANCH;
    be_block(&nbe)->u.branch.cond = is_int;
    be_block(&nbe)->succ[0] = nonobj_int_bid;
    be_block(&nbe)->succ[1] = nonobj_flt_bid;

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, nonobj_int_bid, site->py_word, phase, NULL);
    _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)xtp_slot,
                            _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                                                 (int64_t)(uintptr_t)&PyLong_Type));
    be_block(&ibe)->term = MJ_TERM_JUMP;
    be_block(&ibe)->succ[0] = nonobj_cls_bid;

    MJBlockEmit flbe;
    _PyMethodJit_BeInit(&flbe, m, nonobj_flt_bid, site->py_word, phase, NULL);
    _PyMethodJit_BeStoreTpl(&flbe, (uint16_t)xtp_slot,
                            _PyMethodJit_BeConst(&flbe, _PyJIT_REP_PTR,
                                                 (int64_t)(uintptr_t)&PyFloat_Type));
    be_block(&flbe)->term = MJ_TERM_JUMP;
    be_block(&flbe)->succ[0] = nonobj_cls_bid;

    MJBlockEmit ncbe;
    _PyMethodJit_BeInit(&ncbe, m, nonobj_cls_bid, site->py_word, phase, NULL);
    _PyJitRef nco = _PyMethodJit_BeLoadTpl(&ncbe, (uint16_t)co_slot, _PyJIT_REP_PTR);
    _PyJitRef nxtp = _PyMethodJit_BeLoadTpl(&ncbe, (uint16_t)xtp_slot, _PyJIT_REP_PTR);
    if (!cls_known_type) {
        _PyJitRef nctp = _PyMethodJit_BeLoadFieldCached(&ncbe, nco,
                                                        _PyJIT_FIELD_Object_type,
                                                        _PyJIT_REP_PTR, -1);
        _PyJitRef cis_type = _PyMethodJit_BeEmitBinop(
            &ncbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            nctp, _PyMethodJit_BeConst(&ncbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
        if (_PyMethodJit_BeEmitGuard(&ncbe, cis_type, nonobj_t2_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef eq_xtp = _PyMethodJit_BeEmitBinop(
        &ncbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, nco, nxtp);
    _PyJitRef eq_obj = _PyMethodJit_BeEmitBinop(
        &ncbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        nco, _PyMethodJit_BeConst(&ncbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyBaseObject_Type));
    _PyJitRef nhit = _PyMethodJit_BeEmitBinop(
        &ncbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, eq_xtp, eq_obj);
    be_block(&ncbe)->term = MJ_TERM_BRANCH;
    be_block(&ncbe)->u.branch.cond = nhit;
    be_block(&ncbe)->succ[0] = true_bid;
    be_block(&ncbe)->succ[1] = false_rt_bid;

    /* Non-object x against runtime 2-tuple (t0, t1) of plain PyType_Type */
    MJBlockEmit nt2be;
    _PyMethodJit_BeInit(&nt2be, m, nonobj_t2_bid, site->py_word, phase, NULL);
    _PyJitRef tco = _PyMethodJit_BeLoadTpl(&nt2be, (uint16_t)co_slot, _PyJIT_REP_PTR);
    _PyJitRef tctp = _PyMethodJit_BeLoadFieldCached(&nt2be, tco,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef is_tup = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tctp, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
    if (_PyMethodJit_BeEmitGuard(&nt2be, is_tup, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadAtOff(
        &nt2be, tco, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    _PyJitRef is_sz2 = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tsz, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_I64, 2));
    if (_PyMethodJit_BeEmitGuard(&nt2be, is_sz2, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tv0 = _PyMethodJit_BeLoadAtOff(
        &nt2be, tco, (int64_t)offsetof(PyTupleObject, ob_item), _PyJIT_REP_WORD);
    _PyJitRef tv0_obj = _PyMethodJit_BeEmitUnary(&nt2be, _PyJIT_OP_val_IsObject,
                                                 _PyJIT_REP_BOOL, tv0);
    if (_PyMethodJit_BeEmitGuard(&nt2be, tv0_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef t0 = _PyMethodJit_BeEmitUnary(&nt2be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, tv0);
    _PyJitRef t0tp = _PyMethodJit_BeLoadFieldCached(&nt2be, t0,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef t0_is_tp = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        t0tp, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(&nt2be, t0_is_tp, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tx = _PyMethodJit_BeLoadTpl(&nt2be, (uint16_t)xtp_slot, _PyJIT_REP_PTR);
    _PyJitRef obj_tp = _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)&PyBaseObject_Type);
    _PyJitRef m0a = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, t0, tx);
    _PyJitRef m0b = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, t0, obj_tp);
    _PyJitRef m0 = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Or,
                                            _PyJIT_REP_BOOL, m0a, m0b);
    _PyJitRef m0_no = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        m0, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_BOOL, 0));
    if (_PyMethodJit_BeEmitGuard(&nt2be, m0_no, true_bid) < 0) {
        return -1;
    }
    _PyJitRef tv1 = _PyMethodJit_BeLoadAtOff(
        &nt2be, tco, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)),
        _PyJIT_REP_WORD);
    _PyJitRef tv1_obj = _PyMethodJit_BeEmitUnary(&nt2be, _PyJIT_OP_val_IsObject,
                                                 _PyJIT_REP_BOOL, tv1);
    if (_PyMethodJit_BeEmitGuard(&nt2be, tv1_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef t1 = _PyMethodJit_BeEmitUnary(&nt2be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, tv1);
    _PyJitRef t1tp = _PyMethodJit_BeLoadFieldCached(&nt2be, t1,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef t1_is_tp = _PyMethodJit_BeEmitBinop(
        &nt2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        t1tp, _PyMethodJit_BeConst(&nt2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(&nt2be, t1_is_tp, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef m1a = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, t1, tx);
    _PyJitRef m1b = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, t1, obj_tp);
    _PyJitRef m1 = _PyMethodJit_BeEmitBinop(&nt2be, _PyJIT_OP_arith_Or,
                                            _PyJIT_REP_BOOL, m1a, m1b);
    be_block(&nt2be)->term = MJ_TERM_BRANCH;
    be_block(&nt2be)->u.branch.cond = m1;
    be_block(&nt2be)->succ[0] = true_bid;
    be_block(&nt2be)->succ[1] = false_rt_bid;
    return m->failed ? -1 : 0;
}

static int
emit_isinstance_tuple2_object(const MJInlineSite *site, MJFramePhase phase,
                              uint16_t *next_slot, int32_t tup2_bid,
                              int16_t co_slot, int16_t tp_slot,
                              int32_t true_bid, int32_t check_false_bid,
                              int32_t fallback_bid)
{
    MJMethod *m = site->m;
    int32_t tup2_sub_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (tup2_sub_bid < 0) {
        return -1;
    }
    int16_t t0_slot = special_alloc_tpl(m, next_slot);
    int16_t t1_slot = special_alloc_tpl(m, next_slot);
    MJBlockEmit t2be;
    _PyMethodJit_BeInit(&t2be, m, tup2_bid, site->py_word, phase, NULL);
    _PyJitRef tco = _PyMethodJit_BeLoadTpl(&t2be, (uint16_t)co_slot, _PyJIT_REP_PTR);
    _PyJitRef tsz = _PyMethodJit_BeLoadAtOff(
        &t2be, tco, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    _PyJitRef is_sz2 = _PyMethodJit_BeEmitBinop(
        &t2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        tsz, _PyMethodJit_BeConst(&t2be, _PyJIT_REP_I64, 2));
    if (_PyMethodJit_BeEmitGuard(&t2be, is_sz2, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef tv0 = _PyMethodJit_BeLoadAtOff(
        &t2be, tco, (int64_t)offsetof(PyTupleObject, ob_item), _PyJIT_REP_WORD);
    _PyJitRef tv0_obj = _PyMethodJit_BeEmitUnary(&t2be, _PyJIT_OP_val_IsObject,
                                                 _PyJIT_REP_BOOL, tv0);
    if (_PyMethodJit_BeEmitGuard(&t2be, tv0_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef t0 = _PyMethodJit_BeEmitUnary(&t2be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, tv0);
    _PyJitRef t0tp = _PyMethodJit_BeLoadFieldCached(&t2be, t0,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef t0_is_tp = _PyMethodJit_BeEmitBinop(
        &t2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        t0tp, _PyMethodJit_BeConst(&t2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(&t2be, t0_is_tp, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef xtp = _PyMethodJit_BeLoadTpl(&t2be, (uint16_t)tp_slot, _PyJIT_REP_PTR);
    _PyJitRef ne0 = _PyMethodJit_BeEmitBinop(&t2be, _PyJIT_OP_arith_Ne,
                                             _PyJIT_REP_BOOL, xtp, t0);
    if (_PyMethodJit_BeEmitGuard(&t2be, ne0, true_bid) < 0) {
        return -1;
    }
    _PyJitRef tv1 = _PyMethodJit_BeLoadAtOff(
        &t2be, tco, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)),
        _PyJIT_REP_WORD);
    _PyJitRef tv1_obj = _PyMethodJit_BeEmitUnary(&t2be, _PyJIT_OP_val_IsObject,
                                                 _PyJIT_REP_BOOL, tv1);
    if (_PyMethodJit_BeEmitGuard(&t2be, tv1_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef t1 = _PyMethodJit_BeEmitUnary(&t2be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, tv1);
    _PyJitRef t1tp = _PyMethodJit_BeLoadFieldCached(&t2be, t1,
                                                    _PyJIT_FIELD_Object_type,
                                                    _PyJIT_REP_PTR, -1);
    _PyJitRef t1_is_tp = _PyMethodJit_BeEmitBinop(
        &t2be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        t1tp, _PyMethodJit_BeConst(&t2be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
    if (_PyMethodJit_BeEmitGuard(&t2be, t1_is_tp, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&t2be, (uint16_t)t0_slot, t0);
    _PyMethodJit_BeStoreTpl(&t2be, (uint16_t)t1_slot, t1);
    _PyJitRef eq1 = _PyMethodJit_BeEmitBinop(&t2be, _PyJIT_OP_arith_Eq,
                                             _PyJIT_REP_BOOL, xtp, t1);
    be_block(&t2be)->term = MJ_TERM_BRANCH;
    be_block(&t2be)->u.branch.cond = eq1;
    be_block(&t2be)->succ[0] = true_bid;
    be_block(&t2be)->succ[1] = tup2_sub_bid;

    /* Primary-supers check for both t0 and t1. */
    MJBlockEmit tsbe;
    _PyMethodJit_BeInit(&tsbe, m, tup2_sub_bid, site->py_word, phase, NULL);
    _PyJitRef stp = _PyMethodJit_BeLoadTpl(&tsbe, (uint16_t)tp_slot, _PyJIT_REP_PTR);
    _PyJitRef st0 = _PyMethodJit_BeLoadTpl(&tsbe, (uint16_t)t0_slot, _PyJIT_REP_PTR);
    _PyJitRef st1 = _PyMethodJit_BeLoadTpl(&tsbe, (uint16_t)t1_slot, _PyJIT_REP_PTR);
    _PyJitRef d0 = _PyMethodJit_BeLoadU8At(&tsbe, st0,
                                           (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef d0m1 = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_Sub,
                                              _PyJIT_REP_I64, d0,
                                              _PyMethodJit_BeConst(&tsbe, _PyJIT_REP_I64, 1));
    _PyJitRef d0_ok = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_LtU,
                                               _PyJIT_REP_BOOL, d0m1,
                                               _PyMethodJit_BeConst(&tsbe, _PyJIT_REP_I64,
                                                                    _Py_PRIMARY_SUPERS_DEPTH));
    if (_PyMethodJit_BeEmitGuard(&tsbe, d0_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr0 = be_ptr_at_indexed_off(
        &tsbe, stp, d0m1, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup0 = _PyMethodJit_BeLoadAtOff(&tsbe, saddr0, 0, _PyJIT_REP_PTR);
    _PyJitRef ne_sup0 = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_Ne,
                                                 _PyJIT_REP_BOOL, sup0, st0);
    if (_PyMethodJit_BeEmitGuard(&tsbe, ne_sup0, true_bid) < 0) {
        return -1;
    }
    _PyJitRef d1 = _PyMethodJit_BeLoadU8At(&tsbe, st1,
                                           (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef d1m1 = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_Sub,
                                              _PyJIT_REP_I64, d1,
                                              _PyMethodJit_BeConst(&tsbe, _PyJIT_REP_I64, 1));
    _PyJitRef d1_ok = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_LtU,
                                               _PyJIT_REP_BOOL, d1m1,
                                               _PyMethodJit_BeConst(&tsbe, _PyJIT_REP_I64,
                                                                    _Py_PRIMARY_SUPERS_DEPTH));
    if (_PyMethodJit_BeEmitGuard(&tsbe, d1_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr1 = be_ptr_at_indexed_off(
        &tsbe, stp, d1m1, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup1 = _PyMethodJit_BeLoadAtOff(&tsbe, saddr1, 0, _PyJIT_REP_PTR);
    _PyJitRef eq_sup1 = _PyMethodJit_BeEmitBinop(&tsbe, _PyJIT_OP_arith_Eq,
                                                 _PyJIT_REP_BOOL, sup1, st1);
    be_block(&tsbe)->term = MJ_TERM_BRANCH;
    be_block(&tsbe)->u.branch.cond = eq_sup1;
    be_block(&tsbe)->succ[0] = true_bid;
    be_block(&tsbe)->succ[1] = check_false_bid;
    return m->failed ? -1 : 0;
}


static int
emit_isinstance_const_types(const MJInlineSite *site, MJBlockEmit *be,
                            _PyJitRef x, _PyJitRef cls, int a0_slot,
                            PyTypeObject *const types[4], int ntypes,
                            int64_t hint_word, int from_hint,
                            int hint_builtin, int need_cell,
                            int32_t ok_bid, int16_t ok_pslot,
                            int32_t true_bid, int32_t check_false_bid,
                            int32_t fallback_bid)
{
    MJMethod *m = site->m;
    if (from_hint &&
        _PyMethodSpecial_EmitBakedHintGuard(be, cls, hint_word, hint_builtin,
                                            need_cell, fallback_bid) < 0) {
        return -1;
    }
    int has_int = 0, has_float = 0;
    for (int i = 0; i < ntypes; i++) {
        if (types[i] == &PyLong_Type || types[i] == &PyBaseObject_Type) {
            has_int = 1;
        }
        if (types[i] == &PyFloat_Type || types[i] == &PyBaseObject_Type) {
            has_float = 1;
        }
    }
    int32_t nonobj_bid = _PyMethodJit_NewBlock(m, -1, (has_int || has_float) ? 0 : 1);
    if (nonobj_bid < 0) {
        return -1;
    }
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, nonobj_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef nres;
    if (has_int && has_float) {
        nres = _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD,
                                    (int64_t)_PyValue_Word(PyValue_True));
    }
    else if (!has_int && !has_float) {
        nres = _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD,
                                    (int64_t)_PyValue_Word(PyValue_False));
    }
    else {
        _PyJitRef nx = site_load_slot(site, &nbe, a0_slot);
        _PyJitRef match = _PyMethodJit_BeEmitBinop(
            &nbe, has_int ? _PyJIT_OP_val_BothInlineInt : _PyJIT_OP_val_BothInlineFloat,
            _PyJIT_REP_BOOL, nx, nx);
        nres = _PyMethodJit_BeEmitBinop(
            &nbe, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
            match, _PyMethodJit_BeConst(&nbe, _PyJIT_REP_BOOL, 0));
    }
    _PyMethodJit_BeStoreTpl(&nbe, (uint16_t)ok_pslot, nres);
    be_block(&nbe)->term = MJ_TERM_JUMP;
    be_block(&nbe)->succ[0] = ok_bid;

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, x);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, nonobj_bid) < 0) {
        return -1;
    }
    _PyJitRef xo = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, x);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, xo,
                                                  _PyJIT_FIELD_Object_type,
                                                  _PyJIT_REP_PTR, -1);
    _PyJitRef hit = _PyJIT_NO_REF;
    for (int i = 0; i < ntypes; i++) {
        int64_t off = (int64_t)offsetof(PyTypeObject, tp_primary_supers) +
                      (int64_t)(types[i]->tp_primary_depth - 1u) * (int64_t)sizeof(void *);
        _PyJitRef sup = _PyMethodJit_BeLoadAtOff(be, tp, off, _PyJIT_REP_PTR);
        _PyJitRef eq = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            sup, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)types[i]));
        hit = (hit == _PyJIT_NO_REF)
            ? eq
            : _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Or,
                                       _PyJIT_REP_BOOL, hit, eq);
    }
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = hit;
    be_block(be)->succ[0] = true_bid;
    be_block(be)->succ[1] = check_false_bid;
    return m->failed ? -1 : 1;
}


static int
try_inline_isinstance(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      const _PyFbHeader *fh, int32_t ok_bid, int16_t ok_pslot,
                      int32_t miss_bid)
{
    MJMethod *m = site->m;
    if (ok_pslot < 0 || fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    const _PyRopBinding *b = cfb->bound.binding;
    const _PyRopBinding *isinstance_binding = _PyRop_BindingNamed("isinstance");
    if (b == NULL || b != isinstance_binding || b->arity != 2) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 2) {
        return 0;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self + 0);
    int a1_slot = _PyIR_CallOperand(wp, has_self + 1);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t true_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t check_false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || true_bid < 0 || check_false_bid < 0) {
        return -1;
    }

    /* Cold fallback: run call.Bound2(binding, x, cls) -> ok_bid / miss_bid */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_Bound2;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_Bound2);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                                                        (int64_t)(uintptr_t)b);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, a0_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, a1_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = miss_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    /* Shared TRUE epilogue: store PyValue_True -> ok_bid */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(&tbe, (uint16_t)ok_pslot,
                            _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD,
                                                 (int64_t)_PyValue_Word(PyValue_True)));
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = ok_bid;

    /* Shared FALSE check: verify tp_mro_in_primary && _Py_TPATTR_OBJECT_CLASS */
    if (emit_isinstance_check_false_block(site, be->frame_phase, check_false_bid,
                                          a0_slot, ok_bid, ok_pslot,
                                          fallback_bid) < 0) {
        return -1;
    }

    _PyJitRef x = args[1];
    _PyJitRef cls = args[2];
    PyTypeObject *types[4] = {NULL, NULL, NULL, NULL};
    int ntypes = 0;
    int cls_known_type = 0;
    int64_t hint_word = 0;
    int from_hint = 0, hint_builtin = 0, need_cell = 0;
    if (isinstance_extract_const_types(site, be, cls, a1_slot, types,
                                       &ntypes, &cls_known_type,
                                       &hint_word, &from_hint,
                                       &hint_builtin, &need_cell)) {
        return emit_isinstance_const_types(
            site, be, x, cls, a0_slot, types, ntypes,
            hint_word, from_hint, hint_builtin, need_cell,
            ok_bid, ok_pslot, true_bid, check_false_bid, fallback_bid);
    }

    /* Runtime cls (or mutable heap class / custom metaclass / runtime 2-tuple):
     * Handle both object x and inline int/float x, plus runtime 2-tuple of
     * plain PyType_Type classes (e.g. isinstance(v, (dict, list))). */
    int32_t sub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t nonobj_rt_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t false_rt_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (sub_bid < 0 || nonobj_rt_bid < 0 || false_rt_bid < 0) {
        return -1;
    }

    /* Direct FALSE epilogue (for inline int/float, whose MRO is always plain). */
    {
        MJBlockEmit frbe;
        _PyMethodJit_BeInit(&frbe, m, false_rt_bid, site->py_word, be->frame_phase, NULL);
        _PyMethodJit_BeStoreTpl(&frbe, (uint16_t)ok_pslot,
                                _PyMethodJit_BeConst(&frbe, _PyJIT_REP_WORD,
                                                     (int64_t)_PyValue_Word(PyValue_False)));
        be_block(&frbe)->term = MJ_TERM_JUMP;
        be_block(&frbe)->succ[0] = ok_bid;
    }

    if (!cls_known_type) {
        _PyJitRef is_obj_c = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                      _PyJIT_REP_BOOL, cls);
        if (_PyMethodJit_BeEmitGuard(be, is_obj_c, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef co = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, cls);
    int16_t tp_slot = special_alloc_tpl(m, next_slot);
    int16_t co_slot = special_alloc_tpl(m, next_slot);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)co_slot, co);

    _PyJitRef is_obj_x = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                  _PyJIT_REP_BOOL, x);
    if (_PyMethodJit_BeEmitGuard(be, is_obj_x, nonobj_rt_bid) < 0) {
        return -1;
    }

    if (emit_isinstance_nonobj_runtime(site, be->frame_phase, next_slot,
                                       nonobj_rt_bid, a0_slot, co_slot,
                                       cls_known_type, true_bid, false_rt_bid,
                                       fallback_bid) < 0) {
        return -1;
    }

    _PyJitRef xo = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, x);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, xo,
                                                  _PyJIT_FIELD_Object_type,
                                                  _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)tp_slot, tp);
    _PyJitRef exact = _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Eq,
                                               _PyJIT_REP_BOOL, tp, co);
    int32_t non_exact_bid = sub_bid;
    if (!cls_known_type) {
        non_exact_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t tup_chk_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t tup2_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (non_exact_bid < 0 || tup_chk_bid < 0 || tup2_bid < 0) {
            return -1;
        }
        int16_t ctp_slot = special_alloc_tpl(m, next_slot);
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, non_exact_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef nco = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)co_slot, _PyJIT_REP_PTR);
        _PyJitRef ctp = _PyMethodJit_BeLoadFieldCached(&cbe, nco,
                                                       _PyJIT_FIELD_Object_type,
                                                       _PyJIT_REP_PTR, -1);
        _PyMethodJit_BeStoreTpl(&cbe, (uint16_t)ctp_slot, ctp);
        _PyJitRef is_type = _PyMethodJit_BeEmitBinop(
            &cbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            ctp, _PyMethodJit_BeConst(&cbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyType_Type));
        be_block(&cbe)->term = MJ_TERM_BRANCH;
        be_block(&cbe)->u.branch.cond = is_type;
        be_block(&cbe)->succ[0] = sub_bid;
        be_block(&cbe)->succ[1] = tup_chk_bid;

        /* Check if cls is a runtime tuple before falling back to metaclass L1. */
        MJBlockEmit tcbe;
        _PyMethodJit_BeInit(&tcbe, m, tup_chk_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef tctp = _PyMethodJit_BeLoadTpl(&tcbe, (uint16_t)ctp_slot, _PyJIT_REP_PTR);
        _PyJitRef is_tup = _PyMethodJit_BeEmitBinop(
            &tcbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            tctp, _PyMethodJit_BeConst(&tcbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
        int32_t meta_tgt = emit_isinstance_plain_meta_block(
            m, site->py_word, be->frame_phase, next_slot, &tcbe, tctp, sub_bid, fallback_bid);
        if (meta_tgt < 0) {
            return -1;
        }
        be_block(&tcbe)->term = MJ_TERM_BRANCH;
        be_block(&tcbe)->u.branch.cond = is_tup;
        be_block(&tcbe)->succ[0] = tup2_bid;
        be_block(&tcbe)->succ[1] = meta_tgt;

        if (emit_isinstance_tuple2_object(site, be->frame_phase, next_slot,
                                          tup2_bid, co_slot, tp_slot,
                                          true_bid, check_false_bid,
                                          fallback_bid) < 0) {
            return -1;
        }
    }
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = exact;
    be_block(be)->succ[0] = true_bid;
    be_block(be)->succ[1] = non_exact_bid;

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, sub_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef stp = _PyMethodJit_BeLoadTpl(&sbe, (uint16_t)tp_slot, _PyJIT_REP_PTR);
    _PyJitRef sco = _PyMethodJit_BeLoadTpl(&sbe, (uint16_t)co_slot, _PyJIT_REP_PTR);
    _PyJitRef d = _PyMethodJit_BeLoadU8At(&sbe, sco,
                                          (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef dm1 = _PyMethodJit_BeEmitBinop(&sbe, _PyJIT_OP_arith_Sub,
                                             _PyJIT_REP_I64, d,
                                             _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 1));
    _PyJitRef d_ok = _PyMethodJit_BeEmitBinop(&sbe, _PyJIT_OP_arith_LtU,
                                              _PyJIT_REP_BOOL, dm1,
                                              _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64,
                                                                   _Py_PRIMARY_SUPERS_DEPTH));
    if (_PyMethodJit_BeEmitGuard(&sbe, d_ok, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef saddr = be_ptr_at_indexed_off(
        &sbe, stp, dm1, 3, (int64_t)offsetof(PyTypeObject, tp_primary_supers));
    _PyJitRef sup = _PyMethodJit_BeLoadAtOff(&sbe, saddr, 0, _PyJIT_REP_PTR);
    _PyJitRef sub_hit = _PyMethodJit_BeEmitBinop(&sbe, _PyJIT_OP_arith_Eq,
                                                 _PyJIT_REP_BOOL, sup, sco);
    be_block(&sbe)->term = MJ_TERM_BRANCH;
    be_block(&sbe)->u.branch.cond = sub_hit;
    be_block(&sbe)->succ[0] = true_bid;
    be_block(&sbe)->succ[1] = check_false_bid;
    return m->failed ? -1 : 1;
}


static int
try_inline_list_append_method(const MJInlineSite *site, MJBlockEmit *be,
                              const _PyJitRef *args, const _PyFbHeader *fh,
                              int32_t ok_bid, int16_t ok_pslot,
                              int32_t miss_bid)
{
    MJMethod *m = site->m;
    if (ok_pslot < 0 || fh == NULL || fh->kind != FB_CALL ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    const _PyRopBinding *b = cfb->bound.binding;
    const _PyRopBinding *append_binding = _PyRop_BindingNamed("append");
    if (b == NULL || b != append_binding || b->arity != 2) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    const _PyIRWord *wp = &site->words[site->word_idx];
    if (fmt->operands != _PyIR_OPERANDS_CALL ||
        !_PyIR_CallHasSelf(wp[0]) || IR_C(wp[0]) != 2) {
        return 0;
    }
    int self_slot = _PyIR_CallOperand(wp, 0);
    int arg_slot = _PyIR_CallOperand(wp, 1);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_BoundMethod2;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_BoundMethod2);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)b);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, self_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, arg_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = miss_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    _PyJitRef self_v = args[1];
    _PyJitRef item_v = args[2];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, self_v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef lo = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, self_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     miss_bid) < 0) {
        return -1;
    }
    if (_PyMethodSpecial_EmitListAppendStore(be, lo, item_v, 1, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(
        be, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* ---- Table-driven C-builtin & method intrinsics ------------------------ */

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
    _PyJitRef present = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, ctx->args[1]);
    return _PyMethodJit_BeEmitGuard(be, present, fallback_bid);
}

static int
emit_intrinsic_isinstance(const MJIntrinsicCtx *ctx)
{
    if (ctx->call_op == _PyJIT_OP_call_Bound2) {
        return try_inline_isinstance(ctx->site, ctx->next_slot, ctx->be,
                                     ctx->args, ctx->fh,
                                     ctx->succ[0], ctx->pslot[0], ctx->succ[1]);
    }
    MJMethod *m = ctx->site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 2 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    const PyTypeObject *expected_cls = NULL;
    int cls_is_const = 0;
    const _PyJitIR *ir = be_block(be)->ir;
    if (ctx->args[3] < ir->nins &&
        ir->ins[ctx->args[3]].op == _PyJIT_OP_trace_Const &&
        ir->ins[ctx->args[3]].rep == _PyJIT_REP_WORD) {
        PyValueBorrow cv = {(uintptr_t)ir->ins[ctx->args[3]].imm};
        if (PyValue_IsObject(cv)) {
            PyObject *co = PyValue_AsKnownObjectBorrow(cv);
            if (Py_IS_TYPE(co, &PyType_Type)) {
                const PyTypeObject *ctp = (const PyTypeObject *)co;
                if ((ctp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) &&
                    _Py_IsImmortal(co) &&
                    ctp->tp_primary_depth >= 1 &&
                    ctp->tp_primary_depth <= _Py_PRIMARY_SUPERS_DEPTH) {
                    expected_cls = ctp;
                    cls_is_const = 1;
                }
            }
        }
    }
    MJIntrinsicSinkCtx sctx = {be, fallback_bid};
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef res = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitIsInstance(&sink, _PyJIT_ISINSTANCE_X_OBJ,
                                       ctx->args[2], ctx->args[3],
                                       expected_cls, cls_is_const, &res) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
emit_intrinsic_list_append(const MJIntrinsicCtx *ctx)
{
    if (!ctx->is_bound_cfunc) {
        return try_inline_list_append_method(ctx->site, ctx->be,
                                             ctx->args, ctx->fh,
                                             ctx->succ[0], ctx->pslot[0],
                                             ctx->succ[1]);
    }
    MJMethod *m = ctx->site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 1 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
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
    MJIntrinsicSinkCtx sctx = {be, fallback_bid};
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef res = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_EmitListAppend(&sink, ctx->args[1], ctx->args[2],
                                       &res) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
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
    if (m->tier == MJ_TIER_BASELINE || be_block(be)->is_cold ||
        ok_pslot < 0 || ctx->arg_n != 1 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 12) {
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
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
#else
    (void)ctx;
    return 0;
#endif
}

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
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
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

    int32_t set_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (set_bid < 0 || fallback_bid < 0) {
        return -1;
    }

    /* Cold fallback: call.Bound1(b, x) -> ok_bid / miss_bid */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_Bound1;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_Bound1);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)b);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, a0_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = miss_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    /* Cold set/frozenset path: size at offset 24 */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, set_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef sx = site_load_slot(site, &sbe, a0_slot);
    _PyJitRef so = _PyMethodJit_BeEmitUnary(&sbe, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, sx);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &sbe, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_set = be_cmp_bool(
        &sbe, _PyJIT_OP_arith_Eq, stp,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PySet_Type));
    _PyJitRef is_fset = be_cmp_bool(
        &sbe, _PyJIT_OP_arith_Eq, stp,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyFrozenSet_Type));
    _PyJitRef hit24 = _PyMethodJit_BeEmitBinop(
        &sbe, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_set, is_fset);
    if (_PyMethodJit_BeEmitGuard(&sbe, hit24, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef sn = _PyMethodJit_BeLoadAtOff(
        &sbe, so, (int64_t)offsetof(PySetObject, used), _PyJIT_REP_I64);
    _PyJitRef sres = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, sn);
    _PyMethodJit_BeStoreTpl(&sbe, (uint16_t)ok_pslot, sres);
    be_block(&sbe)->term = MJ_TERM_JUMP;
    be_block(&sbe)->succ[0] = ok_bid;

    /* Hot path: exact list | str | dict | tuple -> size at offset 16 */
    _PyJitRef x = ctx->args[1];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, x);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, x);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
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
    _PyJitRef h0 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, m_list, m_str);
    _PyJitRef h1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, m_dict, m_tup);
    _PyJitRef hit16 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, h0, h1);
    if (_PyMethodJit_BeEmitGuard(be, hit16, set_bid) < 0) {
        return -1;
    }
    _PyJitRef n = _PyMethodJit_BeLoadAtOff(
        be, obj, (int64_t)offsetof(PyVarObject, ob_size), _PyJIT_REP_I64);
    _PyJitRef res = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, n);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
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
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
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
    _PyJitRef md = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
    _PyJitRef ml = _PyMethodJit_BeLoadAtOff(
        &fbe, md, (int64_t)offsetof(PyMethodDescrObject, d_method),
        _PyJIT_REP_PTR);
    _PyJitRef meth = _PyMethodJit_BeLoadAtOff(
        &fbe, ml, (int64_t)offsetof(PyMethodDef, ml_meth),
        _PyJIT_REP_PTR);
    const _PyIRWord *wp = &site->words[site->word_idx];
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = ctx->call_op;
    fb_blk->u.cases.call_nargs = (uint8_t)(2 + ctx->arg_n);
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, ctx->call_op);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = meth;
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, ctx->self_slot);
    for (int i = 0; i < ctx->arg_n; i++) {
        int aslot = _PyIR_CallOperand(wp, 1 + i);
        fb_blk->u.cases.call_args[2 + i] = site_load_slot(site, &fbe, aslot);
    }
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->succ[ci] = ctx->succ[ci];
        fb_blk->u.cases.payload_slot[ci] = ctx->pslot[ci];
        fb_blk->u.cases.second_slot[ci] = -1;
    }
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
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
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
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, removed);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
resolve_call_arg_const_word(const MJInlineSite *site, const MJBlockEmit *be,
                            _PyJitRef ref, int slot, int64_t *out_word)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (ref < ir->nins && ir->ins[ref].op == _PyJIT_OP_trace_Const &&
        ir->ins[ref].rep == _PyJIT_REP_WORD) {
        *out_word = ir->ins[ref].imm;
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
            Py_ssize_t cidx = (Py_ssize_t)IR_B(m->words[pw]);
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
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 20) {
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
        if (_PyJitIntrinsic_EmitDictGetHit(&sink, shared_kkind, ctx->args[1],
                                           key_ref, def_val, const_ko,
                                           const_hash, &res) < 0) {
            return -1;
        }
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }

    int32_t fallback_bid = emit_cvalue_fallback(ctx);
    int32_t hit_dup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t empty_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || hit_dup_bid < 0 || empty_bid < 0) {
        return -1;
    }
    int16_t hit_tmp = special_alloc_tpl(m, ctx->next_slot);

    /* Hit block: dup borrowed dict value into ok_pslot. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hit_dup_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef hval = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)hit_tmp, _PyJIT_REP_WORD);
    _PyJitRef hdup = _PyMethodJit_BeDup(&hbe, hval);
    _PyMethodJit_BeStoreTpl(&hbe, (uint16_t)ok_pslot, hdup);
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;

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
    _PyMethodJit_BeStoreTpl(&ebe, (uint16_t)ok_pslot, dval);
    be_block(&ebe)->term = MJ_TERM_JUMP;
    be_block(&ebe)->succ[0] = ok_bid;

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dict_ref = ctx->args[1];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, dict_ref);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = ctx->self_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = hit_dup_bid,
        .hit_pslot = hit_tmp,
        .empty_bid = empty_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, dict_ref, key_ref,
                                        _PyJIT_NO_REF, kkind, const_ko,
                                        const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
emit_intrinsic_str_affix(const MJIntrinsicCtx *ctx, int is_suffix)
{
    static_assert(sizeof(PyASCIIObject) == 32,
                  "inline str affix assumes 32-byte PyASCIIObject");
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || ctx->arg_n != 1 || !mj_has_compact_ascii_layout() ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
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
    _PyJitRef self_v = ctx->args[1];
    _PyJitRef s_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, self_v);
    if (_PyMethodJit_BeEmitGuard(be, s_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, self_v);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    if (const_ascii && pat_len == 0) {
        _PyMethodJit_BeStoreTpl(
            be, (uint16_t)ok_pslot,
            _PyMethodJit_BeConst(be, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_True)));
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }
    if (be_guard_compact_ascii(be, so, fallback_bid) < 0) {
        return -1;
    }

    int32_t false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (false_bid < 0) {
        return -1;
    }
    MJBlockEmit fls;
    _PyMethodJit_BeInit(&fls, m, false_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &fls, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&fls, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_False)));
    be_block(&fls)->term = MJ_TERM_JUMP;
    be_block(&fls)->succ[0] = ok_bid;

    _PyJitRef slen = _PyMethodJit_BeLoadAtOff(
        be, so, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
    _PyJitRef match;
    if (const_ascii) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Le,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)pat_len),
                         slen, false_bid) < 0) {
            return -1;
        }
        const uint8_t *pdata = (const uint8_t *)((const PyASCIIObject *)pat_obj + 1);
        _PyJitRef base = is_suffix
            ? be_ptr_at_indexed_off(be, so, slen, 0,
                                    (int64_t)sizeof(PyASCIIObject) - (int64_t)pat_len)
            : so;
        int64_t disp = is_suffix ? 0 : (int64_t)sizeof(PyASCIIObject);
        MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = fallback_bid };
        _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
        match = _PyJitIntrinsic_EmitAsciiBytesEq(&sink, base, disp, pdata, pat_len);
    }
    else {
        _PyJitRef p_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, pat_ref);
        if (_PyMethodJit_BeEmitGuard(be, p_is_obj, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef po = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, pat_ref);
        _PyJitRef ptp = _PyMethodJit_BeLoadFieldCached(
            be, po, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ptp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyUnicode_Type),
                         fallback_bid) < 0 ||
            be_guard_compact_ascii(be, po, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef plen = _PyMethodJit_BeLoadAtOff(
            be, po, (int64_t)offsetof(PyASCIIObject, length), _PyJIT_REP_I64);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, plen,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1),
                         fallback_bid) < 0) {
            return -1;
        }
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, slen,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                         false_bid) < 0) {
            return -1;
        }
        _PyJitRef sc = is_suffix
            ? _PyMethodJit_BeLoadU8At(
                  be, be_ptr_at_indexed_off(be, so, slen, 0,
                                            (int64_t)sizeof(PyASCIIObject) - 1), 0)
            : _PyMethodJit_BeLoadU8At(be, so, (int64_t)sizeof(PyASCIIObject));
        _PyJitRef pc = _PyMethodJit_BeLoadU8At(
            be, po, (int64_t)sizeof(PyASCIIObject));
        match = be_cmp_bool(be, _PyJIT_OP_arith_Eq, sc, pc);
    }
    _PyJitRef res = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_TruthObject, _PyJIT_REP_WORD,
        match, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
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
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    _PyMethodJit_BePublishIp(&fbe);
    _PyJitRef fn_v = site_load_slot(site, &fbe, ctx->fn_slot);
    _PyJitRef cf = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn_v);
    _PyJitRef ml = _PyMethodJit_BeLoadAtOff(
        &fbe, cf, (int64_t)offsetof(PyCFunctionObject, m_ml), _PyJIT_REP_PTR);
    _PyJitRef meth = _PyMethodJit_BeLoadAtOff(
        &fbe, ml, (int64_t)offsetof(PyMethodDef, ml_meth), _PyJIT_REP_PTR);
    _PyJitRef self_v = _PyMethodJit_BeLoadAtOff(
        &fbe, cf, (int64_t)offsetof(PyCFunctionObject, m_self), _PyJIT_REP_WORD);
    const _PyIRWord *wp = &site->words[site->word_idx];
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = ctx->call_op;
    fb_blk->u.cases.call_nargs = (uint8_t)(2 + ctx->arg_n);
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, ctx->call_op);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = meth;
    fb_blk->u.cases.call_args[1] = self_v;
    for (int i = 0; i < ctx->arg_n; i++) {
        int aslot = _PyIR_CallOperand(wp, ctx->arg_base + i);
        fb_blk->u.cases.call_args[2 + i] = site_load_slot(site, &fbe, aslot);
    }
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->succ[ci] = ctx->succ[ci];
        fb_blk->u.cases.payload_slot[ci] = ctx->pslot[ci];
        fb_blk->u.cases.second_slot[ci] = -1;
    }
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
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    int32_t true_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t sub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t false_bid = _PyMethodJit_NewBlock(m, -1, 0);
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
    _PyJitRef cls_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, cls_v);
    if (_PyMethodJit_BeEmitGuard(be, cls_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cot_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, cot_v);
    if (_PyMethodJit_BeEmitGuard(be, cot_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cls_o = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cls_v);
    _PyJitRef cot_o = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cot_v);
    _PyJitRef cot_tp = _PyMethodJit_BeLoadFieldCached(
        be, cot_o, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, cot_tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyType_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef same = be_cmp_bool(be, _PyJIT_OP_arith_Eq, cls_o, cot_o);
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = same;
    be_block(be)->succ[0] = true_bid;
    be_block(be)->succ[1] = sub_bid;

    /* TRUE epilogue */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &tbe, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_True)));
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = ok_bid;

    /* Subtype check via tp_primary_supers (matching _PyType_IsSubtypeFast) */
    const _PyIRWord *wp = &site->words[site->word_idx];
    int cls_slot = _PyIR_CallOperand(wp, 0);
    int cot_slot = _PyIR_CallOperand(wp, 1);
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, sub_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef s_cls = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &sbe, cls_slot));
    _PyJitRef s_cot = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &sbe, cot_slot));
    _PyJitRef s_clstp = _PyMethodJit_BeLoadFieldCached(
        &sbe, s_cls, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_Eq, s_clstp,
                     _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyType_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef d = _PyMethodJit_BeLoadU8At(
        &sbe, s_cot, (int64_t)offsetof(PyTypeObject, tp_primary_depth));
    _PyJitRef dm1 = _PyMethodJit_BeEmitBinop(
        &sbe, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
        d, _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 1));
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
    be_block(&sbe)->term = MJ_TERM_BRANCH;
    be_block(&sbe)->u.branch.cond = hit;
    be_block(&sbe)->succ[0] = true_bid;
    be_block(&sbe)->succ[1] = false_bid;

    /* FALSE epilogue: confirm tp_mro_in_primary != 0 (no MI fallback needed) */
    MJBlockEmit flbe;
    _PyMethodJit_BeInit(&flbe, m, false_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef f_cls = _PyMethodJit_BeEmitUnary(
        &flbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &flbe, cls_slot));
    _PyJitRef in_prim = _PyMethodJit_BeLoadU8At(
        &flbe, f_cls, (int64_t)offsetof(PyTypeObject, tp_mro_in_primary));
    if (be_guard_cmp(&flbe, _PyJIT_OP_arith_Ne, in_prim,
                     _PyMethodJit_BeConst(&flbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(
        &flbe, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&flbe, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_False)));
    be_block(&flbe)->term = MJ_TERM_JUMP;
    be_block(&flbe)->succ[0] = ok_bid;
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
emit_intrinsic_getattr(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (!mj_can_inline_typecache_l1() || ok_pslot < 0 ||
        ctx->arg_n < 2 || ctx->arg_n > 3 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int obj_slot = _PyIR_CallOperand(wp, 0);
    int name_slot = _PyIR_CallOperand(wp, 1);
    int def_slot = (ctx->arg_n == 3) ? _PyIR_CallOperand(wp, 2) : -1;
    _PyJitRef name_ref = ctx->args[3];
    const _PyJitIR *ir = be_block(be)->ir;
    int name_is_const = (name_ref < ir->nins &&
                         ir->ins[name_ref].op == _PyJIT_OP_trace_Const);
    int64_t name_word = 0;
    PyObject *name = NULL;
    if (!resolve_call_arg_cacheable_name(site, be, name_ref, name_slot,
                                         &name_word, &name)) {
        return 0;
    }

    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    if (fallback_bid < 0) {
        return -1;
    }
    int32_t absent_bid = fallback_bid;
    if (def_slot >= 0) {
        absent_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (absent_bid < 0) {
            return -1;
        }
        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, m, absent_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef dval = _PyMethodJit_BeDup(&dbe, site_load_slot(site, &dbe, def_slot));
        _PyMethodJit_BeStoreTpl(&dbe, (uint16_t)ok_pslot, dval);
        be_block(&dbe)->term = MJ_TERM_JUMP;
        be_block(&dbe)->succ[0] = ok_bid;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    if (!name_is_const &&
        be_guard_cmp(be, _PyJIT_OP_arith_Eq, name_ref,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, name_word),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj_v = ctx->args[2];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);

    int32_t non_generic_bid = fallback_bid;
    if (_PyMethodSpecial_MetatypeNameHasNoDataDescr(&PyType_Type, name)) {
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
                                   obj_slot, ok_bid, ok_pslot,
                                   absent_bid, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline hasattr(obj, "const_name") via the L1 type cache for generic
 * getattro types. Handles DESCR_NONE (inline slot, no-dict, not-in-keys,
 * both present and cached-absent) and DESCR_FUNC (always True without
 * allocating a bound method); descriptors that may raise fall back to C. */
static int
emit_intrinsic_hasattr(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJMethod *m = site->m;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (!mj_can_inline_typecache_l1() || ok_pslot < 0 || ctx->arg_n != 2 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int obj_slot = _PyIR_CallOperand(wp, 0);
    int name_slot = _PyIR_CallOperand(wp, 1);
    _PyJitRef name_ref = ctx->args[3];
    const _PyJitIR *ir = be_block(be)->ir;
    int name_is_const = (name_ref < ir->nins &&
                         ir->ins[name_ref].op == _PyJIT_OP_trace_Const);
    int64_t name_word = 0;
    PyObject *name = NULL;
    if (!resolve_call_arg_cacheable_name(site, be, name_ref, name_slot,
                                         &name_word, &name)) {
        return 0;
    }

    int32_t fallback_bid = emit_builtin_cvalue_fallback(ctx);
    int32_t true_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t check_cval_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t other_kind_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t not_in_keys_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0 || true_bid < 0 || false_bid < 0 ||
        check_cval_bid < 0 || other_kind_bid < 0 || not_in_keys_bid < 0) {
        return -1;
    }

    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, true_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &tbe, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&tbe, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_True)));
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = ok_bid;

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, false_bid, site->py_word, be->frame_phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &fbe, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD,
                             (int64_t)_PyValue_Word(PyValue_False)));
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = ok_bid;

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ctx->args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)ctx->expected_meth),
                     fallback_bid) < 0) {
        return -1;
    }
    if (!name_is_const &&
        be_guard_cmp(be, _PyJIT_OP_arith_Eq, name_ref,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, name_word),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj_v = ctx->args[2];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    MJL1ProbeSpec pspec = {
        .obj_slot = obj_slot,
        .tp_reload_kind = 0,
        .slot_guard_off = (int64_t)offsetof(PyTypeObject, tp_value.getattro),
        .slot_guard_fn = (uintptr_t)_PyObject_GenericGetAttrValue,
        .non_generic_bid = fallback_bid,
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
    _PyJitRef meta = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)probe.meta_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_LtU, meta,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                                          (int64_t)_Py_TYPECACHE_META_INLINE_NONE_16_END),
                     other_kind_bid) < 0) {
        return -1;
    }
    _PyJitRef h_obj = _PyMethodJit_BeEmitUnary(
        &hbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &hbe, obj_slot));
    _PyJitRef values = be_emit_obj_inline_values_ptr(&hbe, h_obj, 1);
    _PyJitRef valid = _PyMethodJit_BeLoadU8At(
        &hbe, values, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(&hbe, _PyJIT_OP_arith_Ne, valid,
                     _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cap = _PyMethodJit_BeLoadU8At(
        &hbe, values, (int64_t)offsetof(PyDictValues, capacity));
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
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = true_bid;

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, check_cval_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef c_vptr = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)probe.val_ptr_slot, _PyJIT_REP_PTR);
    _PyJitRef cval = _PyMethodJit_BeLoadAtOff(&cbe, c_vptr, 0, _PyJIT_REP_WORD);
    _PyJitRef present = be_cmp_bool(
        &cbe, _PyJIT_OP_arith_Ne, cval,
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0));
    be_block(&cbe)->term = MJ_TERM_BRANCH;
    be_block(&cbe)->u.branch.cond = present;
    be_block(&cbe)->succ[0] = true_bid;
    be_block(&cbe)->succ[1] = false_bid;

    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, not_in_keys_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef n_obj = _PyMethodJit_BeEmitUnary(
        &nbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &nbe, obj_slot));
    _PyJitRef n_vals = be_emit_obj_inline_values_ptr(&nbe, n_obj, 0);
    _PyJitRef n_valid = _PyMethodJit_BeLoadU8At(
        &nbe, n_vals, (int64_t)offsetof(PyDictValues, valid));
    if (be_guard_cmp(&nbe, _PyJIT_OP_arith_Ne, n_valid,
                     _PyMethodJit_BeConst(&nbe, _PyJIT_REP_I64, 0),
                     fallback_bid) < 0) {
        return -1;
    }
    be_block(&nbe)->term = MJ_TERM_JUMP;
    be_block(&nbe)->succ[0] = check_cval_bid;

    MJBlockEmit okbe;
    _PyMethodJit_BeInit(&okbe, m, other_kind_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef ok_meta = _PyMethodJit_BeLoadTpl(&okbe, (uint16_t)probe.meta_slot, _PyJIT_REP_I64);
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
    be_block(&okbe)->term = MJ_TERM_JUMP;
    be_block(&okbe)->succ[0] = true_bid;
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
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word,
                        ctx->be->frame_phase, NULL);
    _PyMethodJit_BePublishIp(&fbe);
    const _PyIRWord *wp = &site->words[site->word_idx];
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_ClassValues;
    fb_blk->u.cases.call_nargs = 4;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_ClassValues);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeThread(&fbe);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeFrame(&fbe);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, ctx->fn_slot);
    fb_blk->u.cases.call_args[3] = _PyMethodJit_BeConst(
        &fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)wp);
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->succ[ci] = ctx->succ[ci];
        fb_blk->u.cases.payload_slot[ci] = ctx->pslot[ci];
        fb_blk->u.cases.second_slot[ci] = -1;
    }
    return fallback_bid;
}

/* Shared inline float/int51 -> int51 conversion for math.floor, math.ceil,
 * and int(x).  Hot path handles inline float via round_op (machine op
 * lowered to roundsd+cvttsd2si+int51 check); cold path handles inline int51
 * unchanged; everything else jumps to fail_bid. */
static int
emit_inline_float_or_int_to_int51(const MJInlineSite *site, MJBlockEmit *be,
                                  _PyJitRef x, int a0_slot, uint16_t round_op,
                                  int32_t ok_bid, int16_t ok_pslot,
                                  int32_t fail_bid)
{
    MJMethod *m = site->m;
    const _PyJitIR *ir = be_block(be)->ir;

    /* Fast path when x is already known to be an inline int51. */
    int known_int = (be->ebb != NULL &&
                     (_PyMethodJit_EbbFlags(be->ebb, x) & MJ_FACT_INT) != 0);
    if (!known_int && x < ir->nins && ir->ins[x].op == _PyJIT_OP_trace_Const) {
        PyValueBorrow cv = {(uint64_t)ir->ins[x].imm};
        if (PyValue_IsInlineInt(cv)) {
            known_int = 1;
        }
    }
    if (known_int) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, x);
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }

    int known_float = (be->ebb != NULL &&
                       (_PyMethodJit_EbbFlags(be->ebb, x) & MJ_FACT_FLOAT) != 0);
    int32_t not_float_bid = fail_bid;
    if (!known_float) {
        int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (int_bid < 0) {
            return -1;
        }
        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, int_bid, site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef ix = site_load_slot(site, &ibe, a0_slot);
        _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
            &ibe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, ix, ix);
        if (_PyMethodJit_BeEmitGuard(&ibe, is_int, fail_bid) < 0) {
            return -1;
        }
        _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)ok_pslot, ix);
        be_block(&ibe)->term = MJ_TERM_JUMP;
        be_block(&ibe)->succ[0] = ok_bid;
        not_float_bid = int_bid;
    }

    _PyJitRef is_float = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, x, x);
    if (_PyMethodJit_BeEmitGuard(be, is_float, not_float_bid) < 0) {
        return -1;
    }
    _PyJitRef d = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsDouble,
                                           _PyJIT_REP_F64, x);
    _PyJitRef scaled = _PyMethodJit_BeTryFoldOp(
        be, round_op, _PyJIT_REP_SCALED, 0, 0, &d, 1);
    if (scaled == _PyJIT_NO_REF) {
        int g = _PyMethodJit_AddGuard(m, be_block(be), fail_bid);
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
    _PyJitRef res = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_FromIntScaled, _PyJIT_REP_WORD, scaled);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

static int
emit_intrinsic_math_round(const MJIntrinsicCtx *ctx, uint16_t round_op)
{
    const MJInlineSite *site = ctx->site;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    int32_t miss_bid = ctx->succ[1];
    if (ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (fmt->operands != _PyIR_OPERANDS_CALL) {
        return 0;
    }
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 1) {
        return 0;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self);
    return emit_inline_float_or_int_to_int51(
        site, be, ctx->args[1], a0_slot, round_op, ok_bid, ok_pslot, miss_bid);
}

static int
emit_intrinsic_math_floor(const MJIntrinsicCtx *ctx)
{
    return emit_intrinsic_math_round(ctx, _PyJIT_OP_math_FloorDouble);
}

static int
emit_intrinsic_math_ceil(const MJIntrinsicCtx *ctx)
{
    return emit_intrinsic_math_round(ctx, _PyJIT_OP_math_CeilDouble);
}

static int
emit_intrinsic_int_call(const MJIntrinsicCtx *ctx)
{
    const MJInlineSite *site = ctx->site;
    MJBlockEmit *be = ctx->be;
    int32_t ok_bid = ctx->succ[0];
    int16_t ok_pslot = ctx->pslot[0];
    if (ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 10) {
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
        _PyJitRef sp = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_v);
        _PyJitRef sa = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
            sp, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
        if (_PyMethodJit_BeEmitGuard(be, sa, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef fn = ctx->args[2];
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, fn);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef fn_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, fn);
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
        case _PyJIT_INTRIN_MATH_FLOOR:     return emit_intrinsic_math_floor;
        case _PyJIT_INTRIN_MATH_CEIL:      return emit_intrinsic_math_ceil;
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
                            be_block(be)->ir, match_ref, cfb,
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
