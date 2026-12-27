/*
 * Condition, arithmetic, type, shape, and tentative-fact proof queries over
 * MJDomBlockState for the Method-JIT dominator pass.
 *
 * Evaluates whether guards and branch conditions are proven true or false from
 * incoming and intra-block facts, promotes tentative read-only slot facts across
 * type-epoch checks, and extracts normalized boolean and comparison patterns for
 * dom_transfer.c and late_cleanup.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_object.h"          // _Py_IsImmortal()
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "dom_internal.h"

void
mj_dom_bump_slot_gens(MJDomBlockState *st, uint64_t mask)
{
    while (mask != 0) {
        int s = __builtin_ctzll(mask);
        st->slot_gen[s]++;
        st->slot_src[s] = _PyJIT_NO_REF;
        mask &= mask - 1ULL;
    }
}

void
mj_dom_init_home_srcs(MJDomBlockState *st)
{
    memset(st->slot_gen, 0, sizeof(st->slot_gen));
    memset(st->tpl_gen, 0, sizeof(st->tpl_gen));
    for (int i = 0; i < MJ_DOM_MAX_SLOTS; i++) {
        st->slot_src[i] = _PyJIT_NO_REF;
    }
    for (int i = 0; i < 64; i++) {
        st->tpl_src[i] = _PyJIT_NO_REF;
    }
}

void
mj_dom_clear_dup_live(MJDomBlockState *st, uint32_t limit)
{
    if (st->has_dup_live) {
        memset(st->rdup_live, 0, (size_t)limit);
        st->has_dup_live = 0;
    }
}

void
mj_dom_clear_attr_borrowed(MJDomBlockState *st, uint32_t limit)
{
    if (st->has_attr_borrowed) {
        memset(st->rattr_borrowed, 0, (size_t)limit);
        st->has_attr_borrowed = 0;
    }
}

void
mj_dom_set_rtp(MJDomBlockState *st, _PyJitRef r, const void *tp)
{
    st->rtp[r] = tp;
    if (tp != NULL && !_PyJitType_HasImmutableClass((const PyTypeObject *)tp)) {
        st->has_mutable_rtp = 1;
    }
}

void
mj_dom_clear_mutable_rtp(MJDomBlockState *st, uint32_t limit)
{
    if (!st->has_mutable_rtp) {
        return;
    }
    for (uint32_t j = 0; j < limit; j++) {
        if (st->rtp[j] != NULL &&
            !_PyJitType_HasImmutableClass((const PyTypeObject *)st->rtp[j]))
        {
            st->rtp[j] = NULL;
            st->rf[j] &= ~_PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
        }
    }
    st->has_mutable_rtp = 0;
}

int
mj_dom_ref_is_live_slot(const MJDomBlockState *st, _PyJitRef r)
{
    if (r >= _PyJitIR_NIns(st->ir)) {
        return -1;
    }
    int sl = st->rslot[r];
    if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS && st->rgen[r] == st->slot_gen[sl]) {
        return sl;
    }
    return -1;
}

static int
mj_dom_ref_is_live_tpl(const MJDomBlockState *st, _PyJitRef r)
{
    if (r >= _PyJitIR_NIns(st->ir) || st->rtpl == NULL) {
        return -1;
    }
    int tl = st->rtpl[r];
    if (tl >= 0 && tl < 64 && st->rtgen[r] == st->tpl_gen[tl]) {
        return tl;
    }
    return -1;
}

static void
mj_dom_sync_tpl_from_ref(MJDomBlockState *st, int tl, _PyJitFactSet fs,
                         uint8_t uncounted)
{
    if (tl < 0 || tl >= 64) {
        return;
    }
    uint64_t tbit = 1ULL << tl;
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
        st->cur.tpl_is_int |= tbit;
        st->cur.tpl_is_uncounted |= tbit;
    }
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
        st->cur.tpl_is_float |= tbit;
        st->cur.tpl_is_uncounted |= tbit;
    }
    if (uncounted || (fs & _PyJIT_FACTS_UNCOUNTED)) {
        st->cur.tpl_is_uncounted |= tbit;
    }
    st->in_tpl_active &= ~tbit;
}

static void
mj_dom_drop_tentative_slot(MJDomFacts *cur, int slot, uint64_t bit)
{
    if (cur->slot_epoch_tentative & bit) {
        for (uint8_t i = 0; i < cur->nobj; i++) {
            if (cur->obj[i].slot == (int16_t)slot) {
                cur->obj[i] = cur->obj[--cur->nobj];
                break;
            }
        }
        cur->slot_is_obj &= ~bit;
        cur->slot_epoch_tentative &= ~bit;
    }
}

static void
mj_dom_sync_ref_to_homes(MJDomBlockState *st, _PyJitRef a,
                         _PyJitFactSet fs, uint8_t uncounted,
                         const void *exact_tp)
{
    int sl = mj_dom_ref_is_live_slot(st, a);
    if (sl >= 0) {
        uint64_t bit = 1ULL << sl;
        mj_dom_drop_tentative_slot(&st->cur, sl, bit);
        mj_dom_sync_slot_from_ref(&st->cur, sl, fs, uncounted, exact_tp);
        st->in_slot_active &= ~bit;
    }
    int tl = mj_dom_ref_is_live_tpl(st, a);
    if (tl >= 0) {
        mj_dom_sync_tpl_from_ref(st, tl, fs, uncounted);
    }
    for (int s = 0; s < MJ_DOM_MAX_SLOTS; s++) {
        if (st->slot_src[s] == a && s != sl) {
            uint64_t bit = 1ULL << s;
            mj_dom_drop_tentative_slot(&st->cur, s, bit);
            mj_dom_sync_slot_from_ref(&st->cur, s, fs, uncounted, exact_tp);
            st->in_slot_active &= ~bit;
        }
    }
    for (int t = 0; t < 64; t++) {
        if (st->tpl_src[t] == a && t != tl) {
            mj_dom_sync_tpl_from_ref(st, t, fs, uncounted);
        }
    }
}

_PyJitRef
_PyMethodOpt_DomUnwrapAsObj(const _PyJitIR *ir, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (r < sp.n && sp.ins[r].op == _PyJIT_OP_val_AsObject &&
        sp.ins[r].nargs == 1) {
        return _PyJitSpan_Operands(sp, &sp.ins[r])[0];
    }
    return r;
}

int
mj_dom_fact_query(const void *ctx, uint8_t fact, const void *type,
                  _PyJitRef ref, int *out_from_in)
{
    const MJDomBlockState *st = (const MJDomBlockState *)ctx;
    if (ref >= _PyJitIR_NIns(st->ir)) {
        return -1;
    }
    if (fact == _PyJIT_FACT_EXACT) {
        if (type != NULL && st->rtp[ref] != NULL) {
            if (out_from_in != NULL) {
                *out_from_in = st->rfrom_in[ref];
            }
            return st->rtp[ref] == type ? 1 : 0;
        }
        return -1;
    }
    uint32_t rf = st->rf[ref];
    if (rf & _PyJIT_FACT_BIT(fact)) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[ref];
        }
        return 1;
    }
    const uint32_t classes =
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX);
    if ((fact == _PyJIT_FACT_INLINE_INT ||
         fact == _PyJIT_FACT_INLINE_FLOAT ||
         fact == _PyJIT_FACT_OBJECT ||
         fact == _PyJIT_FACT_TAGGED_INDEX) &&
        (rf & (classes & ~_PyJIT_FACT_BIT(fact))) != 0) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[ref];
        }
        return 0;
    }
    if (fact == _PyJIT_FACT_INLINE_NUMBER &&
        (rf & (_PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
               _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX))) != 0) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[ref];
        }
        return 0;
    }
    return -1;
}

int
mj_dom_cond_proven_true(const MJDomBlockState *st, _PyJitRef cond, int *out_from_in)
{
    const _PyJitIR *ir = st->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (cond >= sp.n) {
        return 0;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    if (ci->op == _PyJIT_OP_core_Const && ci->imm != 0) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[cond];
        }
        return 1;
    }
    const _PyJitRef *ca = _PyJitSpan_Operands(sp, ci);
    return _PyJitFold_TestByFacts(&_PyJit_Ops[ci->op], ca, ci->nargs,
                                  mj_dom_fact_query, st, out_from_in, NULL) == 1;
}

int
_PyMethodOpt_DomExtractCmpConst(const _PyJitIR *ir, const _PyJitIns *ci,
                         _PyJitRef *out_lhs, int64_t *out_imm)
{
    if (ci->nargs != 2) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitRef *ca = _PyJitSpan_Operands(sp, ci);
    if (ca[0] >= sp.n || ca[1] >= sp.n) {
        return 0;
    }
    if (sp.ins[ca[1]].op == _PyJIT_OP_core_Const) {
        *out_lhs = ca[0];
        *out_imm = sp.ins[ca[1]].imm;
        return 1;
    }
    if (sp.ins[ca[0]].op == _PyJIT_OP_core_Const) {
        *out_lhs = ca[1];
        *out_imm = sp.ins[ca[0]].imm;
        return 1;
    }
    return 0;
}

int
mj_dom_cond_proven_false(const MJDomBlockState *st, _PyJitRef cond, int *out_from_in)
{
    const _PyJitIR *ir = st->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (cond >= sp.n) {
        return 0;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    if (ci->op == _PyJIT_OP_core_Const && ci->imm == 0) {
        if (out_from_in != NULL) {
            *out_from_in = st->rfrom_in[cond];
        }
        return 1;
    }
    const _PyJitRef *ca = _PyJitSpan_Operands(sp, ci);
    if (ci->op == _PyJIT_OP_arith_Eq && ci->nargs == 2) {
        MJGuardFact gf;
        if (_PyMethodOpt_ParseGuardFact(st->m, ir, cond, &gf) &&
            gf.kind == MJ_GFACT_EXACT_TYPE &&
            gf.val_ref < sp.n && st->rtp[gf.val_ref] != NULL &&
            (uint64_t)(uintptr_t)st->rtp[gf.val_ref] != gf.uval)
        {
            *out_from_in = st->rfrom_in[gf.val_ref];
            return 1;
        }
        return 0;
    }
    return _PyJitFold_TestByFacts(&_PyJit_Ops[ci->op], ca, ci->nargs,
                                  mj_dom_fact_query, st, out_from_in, NULL) == 0;
}

int
mj_dom_arith_guard_check(MJDomBlockState *st, _PyJitRef cond, int record,
                         int is_branch_edge, int *out_from_in)
{
    const _PyJitIR *ir = st->ir;
    MJGuardFact gf;
    if (!_PyMethodOpt_ParseGuardFact(st->m, ir, cond, &gf)) {
        return 0;
    }
    switch (gf.kind) {
        case MJ_GFACT_GLOBALS_VALID:
            if (!record) {
                if (st->cur.globals_valid_ok) {
                    *out_from_in = st->in_gval;
                    return 1;
                }
                return 0;
            }
            st->cur.globals_valid_ok = 1;
            st->in_gval = 0;
            return 0;
        case MJ_GFACT_BUILTINS_VALID:
            if (!record) {
                if (st->cur.builtins_valid_ok) {
                    *out_from_in = st->in_bval;
                    return 1;
                }
                return 0;
            }
            st->cur.builtins_valid_ok = 1;
            st->in_bval = 0;
            return 0;
        case MJ_GFACT_GLOBALS_DICT:
            if (!record) {
                if (st->cur.globals_checked) {
                    *out_from_in = st->in_gchk;
                    return 1;
                }
                return 0;
            }
            st->cur.globals_checked = 1;
            st->in_gchk = 0;
            return 0;
        case MJ_GFACT_BUILTINS_DICT:
            if (!record) {
                if (st->cur.builtins_checked) {
                    *out_from_in = st->in_bchk;
                    return 1;
                }
                return 0;
            }
            st->cur.builtins_checked = 1;
            st->in_bchk = 0;
            return 0;
        case MJ_GFACT_TYPE_VERSION: {
            int sl = mj_dom_ref_is_live_slot(st, gf.val_ref);
            if (sl >= 0) {
                uint64_t bit = 1ULL << sl;
                if (!record) {
                    if (st->cur.slot_epoch_tentative & bit) {
                        return 0;
                    }
                    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
                    if (so != NULL && so->type_ver == (uint32_t)gf.uval) {
                        *out_from_in = (st->in_slot_active & bit) != 0;
                        return 1;
                    }
                    return 0;
                }
                MJSlotObjFact *so = _PyMethodOpt_DomFindObj(&st->cur, sl, 1);
                if (so != NULL) {
                    if (st->cur.slot_epoch_tentative & bit) {
                        so->exact_tp = NULL;
                        so->shape = 0;
                        st->cur.slot_epoch_tentative &= ~bit;
                    }
                    so->type_ver = (uint32_t)gf.uval;
                }
                st->in_slot_active &= ~bit;
            }
            return 0;
        }
        case MJ_GFACT_EXACT_TYPE: {
            const PyTypeObject *tp = (const PyTypeObject *)(uintptr_t)gf.uval;
            _PyJitRef v = gf.val_ref;
            if (!record) {
                if (st->rtp[v] == tp) {
                    *out_from_in = st->rfrom_in[v];
                    return 1;
                }
                return 0;
            }
            if (is_branch_edge && mj_type_is_mortal_safe_leaf(tp)) {
                st->rf[v] |= _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT);
                mj_dom_sync_ref_to_homes(st, v, st->rf[v], st->runc[v], NULL);
                return 0;
            }
            mj_dom_set_rtp(st, v, tp);
            const void *ign = NULL;
            st->rf[v] |= _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
                         _PyMethodOpt_DomFactImplies(_PyJIT_FACT_EXACT, tp, &ign);
            int sl = mj_dom_ref_is_live_slot(st, v);
            if (sl >= 0) {
                uint64_t bit = 1ULL << sl;
                if (st->cur.slot_epoch_tentative & bit) {
                    MJSlotObjFact *so = _PyMethodOpt_DomFindObj(&st->cur, sl, 0);
                    if (so != NULL) {
                        so->type_ver = 0;
                        so->shape = 0;
                    }
                    st->cur.slot_epoch_tentative &= ~bit;
                }
                mj_dom_sync_slot_from_ref(&st->cur, sl, st->rf[v], st->runc[v], tp);
                st->in_slot_active &= ~bit;
            }
            mj_dom_sync_ref_to_homes(st, v, st->rf[v], st->runc[v], tp);
            return 0;
        }
        case MJ_GFACT_SHAPE: {
            int sl = mj_dom_ref_is_live_slot(st, gf.val_ref);
            if (sl >= 0) {
                uint64_t bit = 1ULL << sl;
                if (!record) {
                    if (st->cur.slot_epoch_tentative & bit) {
                        return 0;
                    }
                    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
                    if (so != NULL && so->shape == gf.uval) {
                        *out_from_in = (st->in_slot_active & bit) != 0;
                        return 1;
                    }
                    return 0;
                }
                MJSlotObjFact *so = _PyMethodOpt_DomFindObj(&st->cur, sl, 1);
                if (so != NULL) {
                    so->shape = gf.uval;
                }
                st->in_slot_active &= ~bit;
            }
            return 0;
        }
        case MJ_GFACT_FIELD_CONST: {
            if (!st->use_init || !_PyMethodOpt_DomFieldIsInit(gf.field) ||
                (gf.base_field != _PyJIT_FIELD_COUNT &&
                 !_PyMethodOpt_DomFieldIsInit(gf.base_field)))
            {
                return 0;
            }
            int16_t sl = -2;
            JitInsSpan sp = _PyJitIR_Span(ir);
            if (gf.val_ref < sp.n &&
                (sp.ins[gf.val_ref].op == _PyJIT_OP_core_Frame ||
                 sp.ins[gf.val_ref].op == _PyJIT_OP_core_Thread))
            {
                sl = -1;
            }
            else {
                int lsl = mj_dom_ref_is_live_slot(st, gf.val_ref);
                if (lsl >= 0) {
                    sl = (int16_t)lsl;
                }
            }
            if (sl < -1) {
                return 0;
            }
            if (!record) {
                if (sl >= 0 && (st->cur.slot_epoch_tentative & (1ULL << sl))) {
                    return 0;
                }
                int idx = mj_dom_init_find(&st->cur_init, sl, gf.base_field,
                                           gf.field, gf.cmp_op, gf.mask, gf.uval);
                if (idx >= 0) {
                    *out_from_in = (st->cur_init.from_in_mask & (1u << idx)) != 0;
                    return 1;
                }
                return 0;
            }
            mj_dom_init_add(&st->cur_init, sl, gf.base_field,
                            gf.field, gf.cmp_op, gf.mask, gf.uval);
            return 0;
        }
        default:
            return 0;
    }
}

static int
mj_dom_block_has_later_type_guard(const MJDomBlockState *st, uint32_t start_k,
                                  int want_sl)
{
    const _PyJitIR *ir = st->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, want_sl);
    if (so == NULL || (so->type_ver == 0 && so->exact_tp == NULL)) {
        return 0;
    }
    for (uint32_t j = start_k; j < sp.n; j++) {
        const _PyJitIns *ins = &sp.ins[j];
        if ((_PyMethodOpt_InsHeapEffects(ins) & MJ_HEAP_PYTHON) != 0) {
            break;
        }
        if (ins->op != _PyJIT_OP_core_Guard || ins->nargs != 1) {
            continue;
        }
        _PyJitRef cond = _PyJitSpan_Operands(sp, ins)[0];
        if (cond >= j) {
            continue;
        }
        MJGuardFact gf;
        if (!_PyMethodOpt_ParseGuardFact(st->m, ir, cond, &gf)) {
            continue;
        }
        _PyJitRef v = _PyJIT_NO_REF;
        if (gf.kind == MJ_GFACT_TYPE_VERSION && so->type_ver != 0 &&
            gf.uval == (uint64_t)so->type_ver)
        {
            v = gf.val_ref;
        }
        else if (gf.kind == MJ_GFACT_EXACT_TYPE && so->exact_tp != NULL &&
                 gf.uval == (uint64_t)(uintptr_t)so->exact_tp)
        {
            v = gf.val_ref;
        }
        if (v < start_k && mj_dom_ref_is_live_slot(st, v) == want_sl) {
            return 1;
        }
        if (v >= start_k && v < j) {
            int lsl = -1;
            if (mj_is_cur_frame_slot_load(ir, &sp.ins[v], &lsl) && lsl == want_sl) {
                return 1;
            }
        }
    }
    return 0;
}

int
mj_dom_guard_matches_tentative(const MJDomBlockState *st, uint32_t k,
                               _PyJitRef cond)
{
    const _PyJitIR *ir = st->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (st->cur.slot_epoch_tentative == 0 || cond >= k) {
        return 0;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    if (ci->op == _PyJIT_OP_arith_Eq) {
        MJGuardFact gf;
        if (_PyMethodOpt_ParseGuardFact(st->m, ir, cond, &gf)) {
            if (gf.kind == MJ_GFACT_TYPE_VERSION) {
                int sl = mj_dom_ref_is_live_slot(st, gf.val_ref);
                if (sl >= 0 && (st->cur.slot_epoch_tentative & (1ULL << sl))) {
                    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
                    if (so != NULL && so->type_ver == (uint32_t)gf.uval) {
                        return 1;
                    }
                }
            }
            else if (gf.kind == MJ_GFACT_EXACT_TYPE) {
                int sl = mj_dom_ref_is_live_slot(st, gf.val_ref);
                if (sl >= 0 && (st->cur.slot_epoch_tentative & (1ULL << sl))) {
                    const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
                    if (so != NULL && so->exact_tp == (const void *)(uintptr_t)gf.uval) {
                        return 1;
                    }
                }
            }
        }
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    if (!info->tests_decide || info->ntests != 1 || info->tests[0].arg >= ci->nargs) {
        return 0;
    }
    _PyJitRef a = _PyJitSpan_Operands(sp, ci)[info->tests[0].arg];
    int sl = mj_dom_ref_is_live_slot(st, a);
    if (sl < 0 || !(st->cur.slot_epoch_tentative & (1ULL << sl))) {
        return 0;
    }
    uint8_t fact = info->tests[0].fact;
    if (fact == _PyJIT_FACT_EXACT && info->tests[0].type != NULL) {
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
        return so != NULL && so->exact_tp == info->tests[0].type;
    }
    if (fact == _PyJIT_FACT_OBJECT &&
        (st->cur.slot_is_obj & (1ULL << sl)) != 0 &&
        mj_dom_block_has_later_type_guard(st, k + 1, sl))
    {
        return 1;
    }
    return 0;
}

void
mj_dom_promote_tentative(MJDomBlockState *st, uint32_t k, int *used_in)
{
    uint64_t prom = st->cur.slot_epoch_tentative;
    st->cur.slot_epoch_tentative = 0;
    if ((st->in_slot_active & prom) != 0) {
        *used_in = 1;
    }
    for (uint32_t j = 0; j < k; j++) {
        int sl = mj_dom_ref_is_live_slot(st, (_PyJitRef)j);
        if (sl < 0 || !(prom & (1ULL << sl))) {
            continue;
        }
        uint64_t bit = 1ULL << sl;
        if (st->cur.slot_is_obj & bit) {
            st->rf[j] |= _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        }
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
        if (so != NULL && so->exact_tp != NULL) {
            mj_dom_set_rtp(st, (_PyJitRef)j, so->exact_tp);
            const void *ign = NULL;
            st->rf[j] |= _PyMethodOpt_DomFactImplies(_PyJIT_FACT_EXACT, so->exact_tp, &ign);
        }
    }
}

/* Unwrap boolean negations (arith.Xor(bool, 1) / arith.Eq(bool, 0) /
 * arith.Ne(bool, 0)) so guard and branch-edge fact refinement see the
 * underlying predicate. */
_PyJitRef
_PyMethodOpt_DomUnwrapBoolCond(const _PyJitIR *ir, _PyJitRef cond, int *truth_io)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (int depth = 0; depth < 4 && cond < sp.n; depth++) {
        const _PyJitIns *ci = &sp.ins[cond];
        if ((ci->op == _PyJIT_OP_arith_Eq || ci->op == _PyJIT_OP_arith_Ne ||
             ci->op == _PyJIT_OP_arith_Xor) &&
            ci->nargs == 2)
        {
            _PyJitRef lhs = _PyJIT_NO_REF;
            int64_t imm = 0;
            if (_PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm) &&
                lhs < cond && sp.ins[lhs].rep == _PyJIT_REP_BOOL)
            {
                if (ci->op == _PyJIT_OP_arith_Xor && imm == 1) {
                    cond = lhs;
                    *truth_io = !(*truth_io);
                    continue;
                }
                if ((ci->op == _PyJIT_OP_arith_Eq || ci->op == _PyJIT_OP_arith_Ne) &&
                    imm == 0)
                {
                    cond = lhs;
                    if (ci->op == _PyJIT_OP_arith_Eq) {
                        *truth_io = !(*truth_io);
                    }
                    continue;
                }
            }
        }
        break;
    }
    return cond;
}

/* Return 1 if `v` (or the live frame slot it aliases) holds an owned SSA
 * temporary created earlier in this same block.  Intra-block uncounted proofs
 * not independently derived by _PyJitFacts_Build (such as immortal pointer
 * equality) must not erase a matching own.Close on a locally owned SSA ref
 * without also retiring its producer, preserving V66 block owner balance. */
static int
mj_dom_ref_is_local_owned(const MJDomBlockState *st, _PyJitRef v)
{
    JitInsSpan sp = _PyJitIR_Span(st->ir);
    if (v >= sp.n) {
        return 0;
    }
    if (sp.ins[v].own == _PyJIT_OWN_OWNED) {
        return 1;
    }
    int sl = mj_dom_ref_is_live_slot(st, v);
    if (sl >= 0 && st->slot_src[sl] < sp.n &&
        sp.ins[st->slot_src[sl]].own == _PyJIT_OWN_OWNED)
    {
        return 1;
    }
    return 0;
}

void
mj_dom_record_cond_facts(MJDomBlockState *st, _PyJitRef cond,
                         int truth, int is_branch_edge)
{
    const _PyJitIR *ir = st->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    cond = _PyMethodOpt_DomUnwrapBoolCond(ir, cond, &truth);
    if (cond >= sp.n) {
        return;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    const _PyJitRef *ca = _PyJitSpan_Operands(sp, ci);

    if (!truth) {
        /* Negative branch/guard proofs: !val.IsObject(v) implies (v >> 48) != 0
         * (inline int, inline float, or tagged index), and !val.Present(v) or
         * !(v != 0) implies PyValue_NULL; all are uncounted. */
        _PyJitRef v = _PyJIT_NO_REF;
        _PyJitFactSet extra_fs = 0;
        if (ci->op == _PyJIT_OP_val_IsObject && ci->nargs == 1) {
            v = ca[0];
        }
        else if (ci->op == _PyJIT_OP_val_Present && ci->nargs == 1) {
            v = ca[0];
            extra_fs = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
        }
        else if (ci->op == _PyJIT_OP_val_NotNone && ci->nargs == 1) {
            v = ca[0];
            extra_fs = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL) |
                       _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        }
        else if (ci->op == _PyJIT_OP_arith_Ne && ci->nargs == 2) {
            _PyJitRef lhs = _PyJIT_NO_REF;
            int64_t imm = 0;
            if (_PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm) &&
                imm == 0 && lhs < cond && sp.ins[lhs].rep == _PyJIT_REP_WORD)
            {
                v = lhs;
                extra_fs = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
            }
        }
        if (v < cond && (is_branch_edge || !mj_dom_ref_is_local_owned(st, v))) {
            if (!is_branch_edge) {
                st->rf[v] |= extra_fs;
                st->runc[v] = 1;
                st->rfrom_in[v] = 0;
            }
            mj_dom_sync_ref_to_homes(st, v, extra_fs, 1, NULL);
        }
        return;
    }

    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    for (int ti = 0; ti < info->ntests; ti++) {
        if (info->tests[ti].arg >= ci->nargs) {
            continue;
        }
        _PyJitRef a = ca[info->tests[ti].arg];
        if (a >= sp.n) {
            continue;
        }
        const void *tp = NULL;
        _PyJitFactSet add = _PyMethodOpt_DomFactImplies(
            info->tests[ti].fact, info->tests[ti].type, &tp);
        if (is_branch_edge && tp != NULL && mj_type_is_mortal_safe_leaf(tp)) {
            tp = NULL;
            add &= ~_PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
        }
        st->rf[a] |= add;
        if (tp != NULL && st->rtp[a] == NULL) {
            mj_dom_set_rtp(st, a, tp);
        }
        if (add & _PyJIT_FACTS_UNCOUNTED) {
            st->runc[a] = 1;
        }
        st->rfrom_in[a] = 0;
        mj_dom_sync_ref_to_homes(st, a, st->rf[a], st->runc[a], st->rtp[a]);
    }

    /* Immortal object pointer / uncounted word equality:
     *   arith.Eq(val.AsObject(v), Const #immortal_ptr)
     *   arith.Eq(v, Const #word) / val.Same(a, b) */
    if ((ci->op == _PyJIT_OP_arith_Eq || ci->op == _PyJIT_OP_val_Same) &&
        ci->nargs == 2 && ca[0] < cond && ca[1] < cond)
    {
        for (int side = 0; side < 2; side++) {
            _PyJitRef lhs = ca[side];
            _PyJitRef rhs = ca[1 - side];
            if (sp.ins[rhs].op != _PyJIT_OP_core_Const) {
                continue;
            }
            if (ci->op == _PyJIT_OP_arith_Eq &&
                sp.ins[rhs].rep == _PyJIT_REP_PTR &&
                sp.ins[lhs].op == _PyJIT_OP_val_AsObject &&
                sp.ins[lhs].nargs == 1)
            {
                uintptr_t ptr = (uintptr_t)sp.ins[rhs].imm;
                if (ptr != 0 && (ptr & 7u) == 0 &&
                    _Py_IsImmortal((PyObject *)ptr))
                {
                    _PyJitRef v = _PyJitSpan_Operands(sp, &sp.ins[lhs])[0];
                    if (v < lhs &&
                        (is_branch_edge || !mj_dom_ref_is_local_owned(st, v)))
                    {
                        st->rf[v] |= _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL) |
                                     _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
                        st->runc[v] = 1;
                        st->rfrom_in[v] = 0;
                        mj_dom_sync_ref_to_homes(st, v, st->rf[v], 1, st->rtp[v]);
                    }
                }
            }
            else if (sp.ins[rhs].rep == _PyJIT_REP_WORD &&
                     sp.ins[lhs].rep == _PyJIT_REP_WORD)
            {
                const void *ctp = NULL;
                _PyJitFactSet cfs = _PyMethodOpt_DomConstInsFacts(st->m, &sp.ins[rhs], &ctp);
                if (is_branch_edge && ctp != NULL && mj_type_is_mortal_safe_leaf(ctp)) {
                    ctp = NULL;
                    cfs &= ~_PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
                }
                if (cfs != 0 &&
                    (is_branch_edge || !(cfs & _PyJIT_FACTS_UNCOUNTED) ||
                     !mj_dom_ref_is_local_owned(st, lhs)))
                {
                    st->rf[lhs] |= cfs;
                    if (ctp != NULL && st->rtp[lhs] == NULL) {
                        mj_dom_set_rtp(st, lhs, ctp);
                    }
                    if (cfs & _PyJIT_FACTS_UNCOUNTED) {
                        st->runc[lhs] = 1;
                    }
                    st->rfrom_in[lhs] = 0;
                    mj_dom_sync_ref_to_homes(st, lhs, st->rf[lhs], st->runc[lhs],
                                             st->rtp[lhs]);
                }
            }
        }
        if (ci->op == _PyJIT_OP_val_Same) {
            _PyJitRef a = ca[0], b = ca[1];
            _PyJitFactSet comb_rf = st->rf[a] | st->rf[b];
            uint8_t comb_unc = (uint8_t)(st->runc[a] | st->runc[b]);
            if ((comb_rf != st->rf[a] || comb_unc != st->runc[a]) &&
                (is_branch_edge || !comb_unc || !mj_dom_ref_is_local_owned(st, a)))
            {
                st->rf[a] = comb_rf;
                st->runc[a] = comb_unc;
                st->rfrom_in[a] = 0;
                mj_dom_sync_ref_to_homes(st, a, st->rf[a], st->runc[a], st->rtp[a]);
            }
            if ((comb_rf != st->rf[b] || comb_unc != st->runc[b]) &&
                (is_branch_edge || !comb_unc || !mj_dom_ref_is_local_owned(st, b)))
            {
                st->rf[b] = comb_rf;
                st->runc[b] = comb_unc;
                st->rfrom_in[b] = 0;
                mj_dom_sync_ref_to_homes(st, b, st->rf[b], st->runc[b], st->rtp[b]);
            }
        }
    }

    int dummy = 0;
    (void)mj_dom_arith_guard_check(st, cond, 1, is_branch_edge, &dummy);
}

void
mj_dom_record_guard_facts(MJDomBlockState *st, _PyJitRef cond)
{
    mj_dom_record_cond_facts(st, cond, 1, 0);
}

#endif  /* _PY_JIT_SUPPORTED */
