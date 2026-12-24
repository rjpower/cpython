/*
 * Hot inline specialization of own.RetireFixed for Method-JIT return blocks.
 *
 * Replaces C-call own.RetireFixed terminators with inline frame teardown and
 * type-specialized slot closes when dominator facts prove every live local
 * slot is uncounted or holds a mortal leaf type whose deallocation cannot
 * reenter Python. Invoked by dom_opt.c after dominator dataflow converges.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_pystate.h"         // _PyStackChunk

#ifdef _PY_JIT_SUPPORTED

#include "dom_internal.h"

static int
mj_emit_inline_retire_close(MJBlockEmit *be, _PyJitRef val, const void *exact_tp)
{
    int64_t imm = _PyJIT_CLOSE_NODRAIN;
    if (exact_tp == (const void *)&PyUnicode_Type) {
        imm |= _PyJIT_CLOSE_SAFE_DEALLOC |
               ((int64_t)_PyJIT_CLOSE_TYPE_UNICODE << _PyJIT_CLOSE_TYPE_SHIFT);
    }
    else if (exact_tp == (const void *)&PyTuple_Type) {
        imm |= ((int64_t)_PyJIT_CLOSE_TYPE_TUPLE << _PyJIT_CLOSE_TYPE_SHIFT);
    }
    _PyJitIns ins = {
        .op = _PyJIT_OP_own_Close,
        .rep = _PyJIT_REP_NONE,
        .nargs = 1,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .imm = imm,
    };
    (void)_PyMethodJit_BeEmit(be, &ins, &val);
    return be->m->failed ? -1 : 0;
}

static int

mj_emit_inline_retire_blocks(MJMethod *m, const MJDomFacts *rf_facts,
                             uint32_t py_w,
                             int64_t hwm, int64_t nconst_adj,
                             uint64_t live_mask, uint8_t disc_may_write,
                             int32_t hot_bid, int32_t pop_bid,
                             int32_t cold_bid, int32_t orig_succ,
                             int *out_used_exact_tp)
{
    /* Cold fallback: chunk-head frame calls _PyRop_RetireFixed -> orig_succ */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cold_bid, py_w, MJ_FRAME_RETIRED, NULL);
    _PyJitRef c_args[4] = {
        _PyMethodJit_BeThread(&cbe),
        _PyMethodJit_BeFrame(&cbe),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, hwm),
        _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, nconst_adj),
    };
    _PyJitIns c_ins = {
        .op = _PyJIT_OP_own_RetireFixed, .rep = _PyJIT_REP_NONE,
        .nargs = 4, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
    };
    (void)_PyMethodJit_BeEmit(&cbe, &c_ins, c_args);
    mj_cfg_set_jump(m, cold_bid, orig_succ);

    /* Hot path: guard non-chunk-head, close discard + live counted locals +
     * f_funcobj (skipping when _PyFRAME_F_BORROWED_FUNC), then pop frame. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hot_bid, py_w, MJ_FRAME_RETIRED, NULL);
    _PyJitRef tstate_ref = _PyMethodJit_BeThread(&hbe);
    _PyJitRef dying_ref = _PyMethodJit_BeFrame(&hbe);
    _PyJitRef chunk = _PyMethodJit_BeLoadAtOff(
        &hbe, tstate_ref, (int64_t)offsetof(PyThreadState, datastack_chunk),
        _PyJIT_REP_PTR);
    _PyJitRef data0 = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, chunk,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                             (int64_t)offsetof(_PyStackChunk, data)));
    _PyJitRef not_head = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, dying_ref, data0);
    if (_PyMethodJit_BeEmitGuard(&hbe, not_head, cold_bid) < 0) {
        return -1;
    }

    int c_nlocals = (int)m->exec->const_first;
    int c_nconst = (int)m->exec->nconst;
    int discard = c_nlocals + c_nconst;
    if (disc_may_write) {
        _PyJitRef dv = _PyMethodJit_BeLoadHome(&hbe, discard);
#ifndef NDEBUG
        _PyMethodJit_BeStoreHome(&hbe, discard,
                                 _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0));
#endif
        if (mj_emit_inline_retire_close(&hbe, dv, NULL) < 0) {
            return -1;
        }
    }
#ifndef NDEBUG
    if (c_nconst > 0) {
        _PyJitRef zw = _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0);
        for (int ci = 0; ci < c_nconst; ci++) {
            _PyMethodJit_BeStoreHome(&hbe, c_nlocals + ci, zw);
        }
        if (!disc_may_write) {
            _PyMethodJit_BeStoreHome(&hbe, discard, zw);
        }
    }
#endif
    for (int s = (int)hwm; s-- > 0; ) {
        if ((live_mask & (1ULL << s)) == 0) {
            continue;
        }
        _PyJitRef lv = _PyMethodJit_BeLoadHome(&hbe, s);
#ifndef NDEBUG
        _PyMethodJit_BeStoreHome(&hbe, s,
                                 _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, 0));
#endif
        const void *exact_tp = NULL;
        if (rf_facts != NULL) {
            const MJSlotObjFact *sf = _PyMethodOpt_DomFindObjConst(rf_facts, s);
            if (sf != NULL &&
                (sf->exact_tp == (const void *)&PyUnicode_Type ||
                 sf->exact_tp == (const void *)&PyTuple_Type)) {
                exact_tp = sf->exact_tp;
                if (out_used_exact_tp != NULL) {
                    *out_used_exact_tp = 1;
                }
            }
        }
        if (mj_emit_inline_retire_close(&hbe, lv, exact_tp) < 0) {
            return -1;
        }
    }

    static_assert(_Py_IMMORTAL_MINIMUM_REFCNT == (1ULL << 31),
                  "immortal refcnt check assumes bit 31 in ob_refcnt");
    _PyJitRef fbyte = _PyMethodJit_BeLoadFieldCached(
        &hbe, dying_ref, _PyJIT_FIELD_Frame_flags, _PyJIT_REP_I64, -1);
    _PyJitRef bbit = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, fbyte,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, (int64_t)_PyFRAME_F_BORROWED_FUNC));
    _PyJitRef not_borrowed = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, bbit,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&hbe, not_borrowed, pop_bid) < 0) {
        return -1;
    }
    _PyJitRef funcobj = _PyMethodJit_BeLoadAtOff(
        &hbe, dying_ref, (int64_t)offsetof(_PyInterpreterFrame, f_funcobj),
        _PyJIT_REP_WORD);
    _PyJitRef funcobj_ptr = _PyMethodJit_BeEmitUnary(
        &hbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, funcobj);
    _PyJitRef rc32 = _PyMethodJit_BeEmitOp(
        &hbe, _PyJIT_OP_mem_Load32, _PyJIT_REP_I64, _PyJIT_FIELD_COUNT,
        (int64_t)offsetof(PyObject, ob_refcnt), &funcobj_ptr, 1);
    _PyJitRef imm_bit = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, rc32,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64,
                             (int64_t)_Py_IMMORTAL_MINIMUM_REFCNT));
    _PyJitRef is_mortal = _PyMethodJit_BeEmitBinop(
        &hbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, imm_bit,
        _PyMethodJit_BeConst(&hbe, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(&hbe, is_mortal, pop_bid) < 0) {
        return -1;
    }
    if (mj_emit_inline_retire_close(&hbe, funcobj, NULL) < 0) {
        return -1;
    }
    mj_cfg_set_jump(m, hot_bid, pop_bid);

    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, pop_bid, py_w, MJ_FRAME_RETIRED, NULL);
    _PyMethodJit_BeInitField(&pbe, _PyMethodJit_BeThread(&pbe),
                             _PyJIT_FIELD_Thread_datastack_top, -1,
                             _PyMethodJit_BeFrame(&pbe));
    mj_cfg_set_jump(m, pop_bid, orig_succ);
    return m->failed ? -1 : 1;
}

static int
mj_retire_const_arg(const _PyJitIR *ir, _PyJitRef r, uint32_t limit,
                    int64_t *out)
{
    if (r >= limit || ir->ins[r].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    *out = ir->ins[r].imm;
    return 1;
}

static int
mj_try_inline_retire_block(MJMethod *m, const MJDomTree *dt,
                           const MJDomFacts *in_f, uint32_t bi,
                           uint8_t *used_cross, int *any_cross)
{
    MJBlock *b = &m->blocks[bi];
    if (b->is_cold || b->term != MJ_TERM_JUMP || b->succ[0] < 0 ||
        b->py_word < 0 || (uint32_t)b->py_word >= m->nwords ||
        m->tier == MJ_TIER_BASELINE || m->exec == NULL ||
        m->exec->const_first > 64 || m->exec->nconst > 128 ||
        m->exec->const_first + m->exec->nconst + 1 != _PyCode_IRFixed(m->code))
    {
        return 0;
    }
    _PyJitIR *ir = b->ir;
    int32_t rf_k = -1;
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_own_RetireFixed && ir->ins[k].nargs == 4) {
            rf_k = (int32_t)k;
            break;
        }
    }
    if (rf_k < 0) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, &ir->ins[rf_k]);
    int64_t hwm = 0, nconst_adj = 0;
    if (a[0] >= (uint32_t)rf_k || ir->ins[a[0]].op != _PyJIT_OP_core_Thread ||
        a[1] >= (uint32_t)rf_k || ir->ins[a[1]].op != _PyJIT_OP_core_Frame ||
        !mj_retire_const_arg(ir, a[2], (uint32_t)rf_k, &hwm) ||
        !mj_retire_const_arg(ir, a[3], (uint32_t)rf_k, &nconst_adj))
    {
        return 0;
    }
    if (hwm < 0 || hwm > (int64_t)m->exec->const_first ||
        hwm + nconst_adj != (int64_t)m->exec->const_first + (int64_t)m->exec->nconst)
    {
        return 0;
    }
    for (uint32_t j = (uint32_t)rf_k + 1; j < ir->nins; j++) {
        if (ir->ins[j].op != _PyJIT_OP_tpl_Store || ir->ins[j].nargs != 1) {
            return 0;
        }
        _PyJitRef v = _PyJitIR_Operands(ir, &ir->ins[j])[0];
        if (v >= (uint32_t)rf_k) {
            return 0;
        }
    }

    uint64_t may_write = (hwm == 64) ? ~0ULL
        : (hwm > 0 ? ((1ULL << hwm) - 1ULL) : 0ULL);
    uint8_t disc_may_write = 1;
    if (hwm > 0 && _PyMethodPlan_EnsureLocalMayWrite(m)) {
        may_write &= m->local_may_write[b->py_word];
        disc_may_write = m->discard_may_write[b->py_word];
    }
    int can_use_dom_unc = (b->no_ext_entry || !dt->is_must_ext[bi]);
    MJDomFacts empty_f = {0};
    MJDomFacts rf_facts = {0};
    int have_rf_facts = mj_dom_facts_before_ins(
        m, b, can_use_dom_unc ? &in_f[bi] : &empty_f,
        (uint32_t)rf_k, 0, &rf_facts);
    uint64_t unc_mask = have_rf_facts ? rf_facts.slot_is_uncounted : 0ULL;
    uint64_t live_mask = may_write & ~unc_mask;
    int used_unc = ((may_write & unc_mask) != 0);
    int discard = (int)(m->exec->const_first + m->exec->nconst);
    if (disc_may_write && discard < MJ_DOM_MAX_SLOTS &&
        (unc_mask & (1ULL << discard)) != 0)
    {
        disc_may_write = 0;
        used_unc = 1;
    }
    int nlive = _Py_popcount32((uint32_t)live_mask) +
                _Py_popcount32((uint32_t)(live_mask >> 32));
    if (nlive > 24) {
        return 0;
    }
    /* Inline NODRAIN slot closes must not reorder finalizers across two
     * potentially-finalizing closes (including owned f_funcobj, which is
     * closed last with NODRAIN): only inline when every live slot (and
     * discard) is proven finalizer-free (exact PyUnicode_Type). */
    int nmay_fin = 1 + (disc_may_write ? 1 : 0);
    if (nmay_fin > 1) {
        return 0;
    }
    for (uint64_t rest = live_mask; rest; rest &= rest - 1) {
        int s = __builtin_ctzll(rest);
        const MJSlotObjFact *sf = have_rf_facts
            ? _PyMethodOpt_DomFindObjConst(&rf_facts, s) : NULL;
        if (sf == NULL || sf->exact_tp != (const void *)&PyUnicode_Type) {
            if (++nmay_fin > 1) {
                return 0;
            }
        }
    }

    int32_t orig_succ = b->succ[0];
    uint32_t py_w = (uint32_t)b->py_word;
    /* Place wide (nlive > 16) inline retire sequences out-of-line in the
     * function's cold tail so 200+ bytes of slot closes never split hot
     * branches/loops in L1i while still avoiding _PyRop_RetireFixed. */
    uint8_t out_cold = (nlive > 16) ? 1 : 0;
    int32_t hot_bid = mj_cfg_add_block_from(m, -1, out_cold, (int32_t)bi);
    int32_t pop_bid = mj_cfg_add_block_from(m, -1, out_cold, (int32_t)bi);
    int32_t cold_bid = mj_cfg_add_block_from(m, -1, 1, (int32_t)bi);
    if (hot_bid < 0 || pop_bid < 0 || cold_bid < 0) {
        return -1;
    }
    b = &m->blocks[bi];
    mj_blk_erase_ins(b, (uint32_t)rf_k);
    mj_cfg_set_succ(m, (int32_t)bi, 0, hot_bid);
    int used_exact_tp = 0;
    int r = mj_emit_inline_retire_blocks(
        m, have_rf_facts ? &rf_facts : NULL, py_w, hwm, nconst_adj,
        live_mask, disc_may_write, hot_bid, pop_bid, cold_bid, orig_succ,
        &used_exact_tp);
    if (r > 0 && (used_unc || used_exact_tp) && can_use_dom_unc &&
        !_PyMethodOpt_DomFactsEmpty(&in_f[bi])) {
        used_cross[bi] = 1;
        *any_cross = 1;
    }
    return r;
}

int
mj_inline_hot_retire_fixed(MJMethod *m, const MJDomTree *dt,
                           const MJDomFacts *in_f,
                           uint8_t *used_cross, int *any_cross)
{
    int changed = 0;
    int ninlined = 0;
    for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
        uint32_t bi = dt->rpo_order[ri];
        int r = mj_try_inline_retire_block(m, dt, in_f, bi,
                                           used_cross, any_cross);
        if (r < 0) {
            return -1;
        }
        if (r > 0) {
            changed = 1;
            if (++ninlined >= 4) {
                break;
            }
        }
    }
    return changed;
}

#endif  /* _PY_JIT_SUPPORTED */
