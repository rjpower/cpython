/*
 * Per-block forward transfer, instruction simplification, terminator effect
 * application, and guardable-fact emission for the Method-JIT dominator pass.
 *
 * Steps through every SSA instruction in a block using dom_proofs.c and
 * applies terminator effects through the single canonical mj_term_effects()
 * query. Also exports _PyMethodOpt_DomTransferBlock, DomFilterGuardableFacts,
 * and DomEmitFactGuards for licm.c, rc.c, and entry_adapters.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_object.h"          // _Py_IsImmortal()
#include "jit_intrinsic_emit.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "dom_internal.h"
#include "cfg_iter.h"

static _PyJitRef
mj_dom_strip_dup(JitInsSpan sp, _PyJitRef r)
{
    for (int depth = 0; depth < 8 && r < sp.n; depth++) {
        if (sp.ins[r].op == _PyJIT_OP_own_Dup && sp.ins[r].nargs == 1) {
            r = _PyJitSpan_Operands(sp, &sp.ins[r])[0];
            continue;
        }
        break;
    }
    return r;
}

static int
mj_dom_ptr_base_tpl_ref(JitInsSpan sp, _PyJitRef p, int *out_tpl)
{
    for (int depth = 0; depth < 8 && p < sp.n; depth++) {
        const _PyJitIns *pi = &sp.ins[p];
        if (pi->op == _PyJIT_OP_tpl_Load) {
            *out_tpl = (pi->imm >= 0 && pi->imm < 128) ? (int)pi->imm : -1;
            return 1;
        }
        if (pi->op == _PyJIT_OP_obj_AddressAt && pi->nargs >= 1) {
            p = _PyJitSpan_Operands(sp, pi)[0];
            continue;
        }
        if ((pi->op == _PyJIT_OP_arith_Add || pi->op == _PyJIT_OP_arith_Sub) &&
            pi->nargs == 2)
        {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, pi);
            int p0 = (a[0] < p && sp.ins[a[0]].rep == _PyJIT_REP_PTR);
            int p1 = (a[1] < p && sp.ins[a[1]].rep == _PyJIT_REP_PTR);
            if (p0 && !p1) {
                p = a[0];
                continue;
            }
            if (p1 && !p0) {
                p = a[1];
                continue;
            }
        }
        break;
    }
    return 0;
}

static int
mj_dom_transfer_tpl_ptr_proven(const MJMethod *m, uint32_t bi,
                               int tsl, int fresh_only, int depth)
{
    if (tsl < 0 || depth > 4) {
        return 0;
    }
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    uint32_t q[16];
    uint32_t vis[16];
    int qh = 0, qt = 0, nvis = 0;
    q[qt++] = bi;
    vis[nvis++] = bi;
    int found_def = 0;
    while (qh < qt) {
        uint32_t u = q[qh++];
        int npreds = 0;
        for (uint32_t p = 0; p < nb; p++) {
            JitBlockId p_id = jit_block_id((int32_t)p);
            if (!mj_block_targets(m, p_id, (int32_t)u, MJ_EDGE_ALL)) {
                continue;
            }
            npreds++;
            const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, p_id);
            if (pir == NULL) {
                return 0;
            }
            if (_PyMethodCfg_TermKind(m, p_id) == MJ_TERM_CASES) {
                const MJTermCases *cases = _PyMethodCfg_TermCases(m, p_id);
                int nsucc = mj_term_nsucc(m, p_id);
                for (int si = 0; si < nsucc; si++) {
                    if (_PyMethodCfg_Succ(m, p_id, si).v == (int32_t)u &&
                        cases->payload_slot[si] == tsl)
                    {
                        return 0;
                    }
                }
            }
            JitInsSpan psp = _PyJitIR_Span(pir);
            int def_k = -1;
            for (int32_t k = (int32_t)psp.n - 1; k >= 0; k--) {
                if (psp.ins[k].op == _PyJIT_OP_tpl_Store &&
                    psp.ins[k].imm == (int64_t)tsl)
                {
                    def_k = (int)k;
                    break;
                }
            }
            if (def_k >= 0) {
                const _PyJitIns *ti = &psp.ins[def_k];
                if (ti->nargs < 1) {
                    return 0;
                }
                _PyJitRef v = _PyJitSpan_Operands(psp, ti)[0];
                int ptpl = -1;
                if (v < psp.n && mj_dom_ptr_base_tpl_ref(psp, v, &ptpl)) {
                    if (!mj_dom_transfer_tpl_ptr_proven(
                            m, p, ptpl, fresh_only, depth + 1))
                    {
                        return 0;
                    }
                }
                else if (fresh_only) {
                    if (v >= psp.n ||
                        psp.ins[v].op != _PyJIT_OP_obj_LoadField ||
                        (psp.ins[v].field != _PyJIT_FIELD_FreeList_freelist &&
                         psp.ins[v].field != _PyJIT_FIELD_MiPage_free))
                    {
                        return 0;
                    }
                }
                else if (v >= psp.n ||
                         psp.ins[v].op == _PyJIT_OP_core_Frame ||
                         _PyJitIR_PtrMayAliasFrameSlots(pir, v))
                {
                    return 0;
                }
                found_def = 1;
                continue;
            }
            if (_PyMethodCfg_EntryKind(m, p_id) != MJ_ENTRY_INTERNAL) {
                return 0;
            }
            int seen = 0;
            for (int vi = 0; vi < nvis; vi++) {
                if (vis[vi] == p) {
                    seen = 1;
                    break;
                }
            }
            if (!seen) {
                if (nvis >= 16 || qt >= 16) {
                    return 0;
                }
                vis[nvis++] = p;
                q[qt++] = p;
            }
        }
        if (npreds == 0) {
            return 0;
        }
    }
    return found_def;
}

static int
mj_dom_transfer_raw_store_is_fresh_alloc(const MJMethod *m, JitBlockId bid,
                                         const _PyJitIR *ir,
                                         const _PyJitIns *ins)
{
    if (!_PyJitOp_IsRawMem(ins->op) || !_PyJitOp_IsStore(ins->op) ||
        ins->nargs < 1)
    {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    int src_tpl = -1;
    if (!mj_dom_ptr_base_tpl_ref(sp, _PyJitSpan_Operands(sp, ins)[0], &src_tpl) ||
        src_tpl < 0)
    {
        return 0;
    }
    return mj_dom_transfer_tpl_ptr_proven(
        m, (uint32_t)bid.v, src_tpl, 1, 0);
}

static int
mj_dom_transfer_tpl_never_aliases_frame(const MJMethod *m, int tsl)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (tsl < 0 || tsl >= 128 || nb > 512u) {
        return 0;
    }
    uint64_t alias[2] = {0, 0};
    int changed = 1;
    while (changed) {
        changed = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            const _PyJitIR *mir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
            if (mir == NULL) {
                continue;
            }
            JitInsSpan msp = _PyJitIR_Span(mir);
            for (uint32_t k = 0; k < msp.n; k++) {
                const _PyJitIns *ti = &msp.ins[k];
                if (ti->op != _PyJIT_OP_tpl_Store ||
                    ti->imm < 0 || ti->imm >= 128)
                {
                    continue;
                }
                int dst = (int)ti->imm;
                if ((alias[dst >> 6] & (UINT64_C(1) << (dst & 63))) != 0) {
                    continue;
                }
                int aliases = 0;
                if (ti->nargs < 1) {
                    aliases = 1;
                }
                else {
                    _PyJitRef v = _PyJitSpan_Operands(msp, ti)[0];
                    int src_tpl = -1;
                    if (v < msp.n && mj_dom_ptr_base_tpl_ref(msp, v, &src_tpl)) {
                        if (src_tpl < 0 ||
                            (alias[src_tpl >> 6] &
                             (UINT64_C(1) << (src_tpl & 63))) != 0)
                        {
                            aliases = 1;
                        }
                    }
                    else if (v >= msp.n ||
                             msp.ins[v].op == _PyJIT_OP_core_Frame ||
                             _PyJitIR_PtrMayAliasFrameSlots(mir, v))
                    {
                        aliases = 1;
                    }
                }
                if (aliases) {
                    alias[dst >> 6] |= (UINT64_C(1) << (dst & 63));
                    changed = 1;
                }
            }
        }
    }
    return (alias[tsl >> 6] & (UINT64_C(1) << (tsl & 63))) == 0;
}

/* Refine mj_ins_may_write_frame_slots() for raw mem.Store* through a
 * trace.TplLoad whose producers cannot alias Frame.slots[] (aligned with V63). */
static int
mj_dom_transfer_raw_store_may_write_frame(const MJMethod *m, JitBlockId bid,
                                          const _PyJitIR *ir,
                                          const _PyJitIns *ins)
{
    if (!_PyJitOp_IsRawMem(ins->op) || !_PyJitOp_IsStore(ins->op) ||
        ins->nargs < 1)
    {
        return 1;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    int src_tpl = -1;
    if (!mj_dom_ptr_base_tpl_ref(sp, _PyJitSpan_Operands(sp, ins)[0], &src_tpl) ||
        src_tpl < 0)
    {
        return 1;
    }
    if (!mj_dom_transfer_tpl_never_aliases_frame(m, src_tpl)) {
        return 1;
    }
    return !mj_dom_transfer_tpl_ptr_proven(
        m, (uint32_t)bid.v, src_tpl, 0, 0);
}

/* Process own.Close at `k`. Returns 0 if the close is erased, proven safe leaf,
 * proven non-last owner (refcnt >= 2), or already SAFE_DEALLOC (zero heap/slot
 * effect); returns 1 if it may still invoke an arbitrary deallocator. */
static int
mj_dom_step_own_close(MJDomBlockState *st, JitRewriter *rw, uint32_t k,
                      uint64_t local_mask, int rewrite, int *changed,
                      int *used_in)
{
    JitInsSpan sp = _PyJitIR_Span(st->ir);
    const _PyJitIns *ins = &sp.ins[k];
    _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
    if (v < k && (st->runc[v] || (st->rf[v] & _PyJIT_FACTS_UNCOUNTED))) {
        if (rewrite) {
            _PyJitRw_Erase(rw, k);
            *changed = 1;
            if (st->rfrom_in[v]) {
                *used_in = 1;
            }
        }
        return 0;
    }
    /* Closing a value loaded from slot `csl` consumes that slot's reference;
     * clear slot_src[csl] so surviving-slot-owner checks match verifier V63. */
    int closed_sl = -1;
    if (v < k && mj_is_cur_frame_slot_load(st->ir, &sp.ins[v], &closed_sl) &&
        closed_sl >= 0 && closed_sl < MJ_DOM_MAX_SLOTS)
    {
        st->slot_src[closed_sl] = _PyJIT_NO_REF;
    }
    const void *vtp = (v < k) ? st->rtp[v] : NULL;
    if (mj_type_is_safe_leaf(vtp)) {
        uint8_t thint = (vtp == (const void *)&PyUnicode_Type)
            ? _PyJIT_CLOSE_TYPE_UNICODE : 0;
        if (rewrite && mj_rw_set_close_type_hint(rw, k, thint, 1)) {
            *changed = 1;
            if (st->rfrom_in[v]) {
                *used_in = 1;
            }
        }
        return 0;
    }
    if (vtp == (const void *)&PyTuple_Type) {
        if (rewrite && mj_rw_set_close_type_hint(rw, k,
                                                 _PyJIT_CLOSE_TYPE_TUPLE, 0))
        {
            *changed = 1;
            if (st->rfrom_in[v]) {
                *used_in = 1;
            }
        }
    }
    /* An own.Close on a value with another guaranteed live owner (refcnt >= 2)
     * cannot reach 0, so it never deallocates, drains finalizers, or runs
     * Python.  Four sound cases:
     *   1. Another own.Dup(v) ran in this block with no intervening close or
     *      releasing/python op (e.g. list.append storing dup(arg) into list).
     *   2. v is own.Dup(src) and stripped root is still live in an unmodified
     *      frame slot.
     *   3. v is own.Dup(src) and a distinct alias of the same root was stored
     *      into another unmodified frame slot in this block.
     *   4. v is own.Dup(src) and src is a borrowed AttrEntry.class_value load
     *      with no intervening Python/shape/dict mutation. */
    int non_dealloc = 0;
    int bump_vsl = -1;
    if (v < k) {
        if (st->rdup_live[v]) {
            non_dealloc = 1;
            bump_vsl = mj_dom_ref_is_live_slot(st, v);
        }
        else if (st->rattr_borrowed[v]) {
            non_dealloc = 1;
            if (sp.ins[v].op != _PyJIT_OP_own_Dup) {
                bump_vsl = mj_dom_ref_is_live_slot(st, v);
            }
        }
        else if (sp.ins[v].op == _PyJIT_OP_own_Dup && sp.ins[v].nargs == 1) {
            _PyJitRef orig = _PyJitSpan_Operands(sp, &sp.ins[v])[0];
            _PyJitRef vroot = mj_dom_strip_dup(sp, v);
            if (mj_dom_ref_is_live_slot(st, vroot) >= 0 ||
                (orig < k && st->rattr_borrowed[orig]))
            {
                non_dealloc = 1;
            }
            else if (vroot < k) {
                for (int s = 0; s < MJ_DOM_MAX_SLOTS; s++) {
                    _PyJitRef ssrc = st->slot_src[s];
                    if (ssrc != _PyJIT_NO_REF && ssrc != v && ssrc < k &&
                        mj_dom_strip_dup(sp, ssrc) == vroot)
                    {
                        non_dealloc = 1;
                        break;
                    }
                }
            }
        }
    }
    mj_dom_clear_dup_live(st, k);
    if (non_dealloc) {
        if (bump_vsl >= 0) {
            st->slot_gen[bump_vsl]++;
            st->slot_src[bump_vsl] = _PyJIT_NO_REF;
        }
        if (rewrite && mj_rw_set_close_safe_dealloc(rw, k)) {
            *changed = 1;
        }
        return 0;
    }
    if (!_PyJitClose_MayInvokeDealloc(ins)) {
        return 0;
    }
    /* Once frame.MarkDeparture has run in an unobserved return epilogue,
     * dying->slots[] is detached from tstate->current_frame and has no
     * PyFrameObject; a nodrain close cannot mutate any other slot of
     * dying->slots[].  Heap facts are still invalidated. */
    int retired_nodrain = st->frame_departed && mj_ins_close_is_nodrain(ins);
    if (retired_nodrain) {
        mj_dom_clear_heap(&st->cur, MJ_HEAP_ALL);
        /* Clear mortal exact_tp/object facts and slot_gen so subsequent
         * mortal closes in the retiring block cannot gain SAFE_DEALLOC
         * beyond verify.c V63's independent leaf proof; preserve uncounted
         * inline slot facts so proven-inline slot closes are elided. */
        st->cur.nobj = 0;
        st->cur.slot_is_obj &= ~local_mask;
        mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
        mj_dom_bump_slot_gens(st, local_mask);
    }
    else if (st->ro_slots != 0) {
        uint64_t preserve = st->ro_slots & local_mask;
        mj_dom_mark_call_tentative(&st->cur, st->ro_slots, local_mask, MJ_HEAP_ALL);
        st->in_slot_active &= ~(local_mask & ~preserve);
        mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
        mj_dom_bump_slot_gens(st, local_mask);
        st->always_unc &= ~local_mask;
    }
    else {
        mj_dom_clear_slots_mask(&st->cur, local_mask);
        mj_dom_clear_heap(&st->cur, MJ_HEAP_ALL);
        st->in_slot_active &= ~local_mask;
        mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
        mj_dom_bump_slot_gens(st, local_mask);
        st->always_unc &= ~local_mask;
    }
    mj_dom_clear_mutable_rtp(st, k);
    mj_dom_clear_attr_borrowed(st, k);
    st->in_gval = 0;
    st->in_bval = 0;
    return 1;
}

static void
mj_dom_step_guard(MJMethod *mm, MJDomBlockState *st, JitRewriter *rw, uint32_t k,
                  int rewrite, int *changed, int *used_in)
{
    JitInsSpan sp = _PyJitIR_Span(st->ir);
    const _PyJitIns *ins = &sp.ins[k];
    _PyJitRef cond = _PyJitSpan_Operands(sp, ins)[0];
    int from_in = 0;
    if (mj_dom_cond_proven_true(st, cond, &from_in) ||
        mj_dom_arith_guard_check(st, cond, 0, 0, &from_in)) {
        if (rewrite) {
            _PyJitRw_Erase(rw, k);
            mm->stats.const_guards_folded++;
            _PyMethodCfg_OrAnnotFlags(mm, st->bid, MJ_ANNOT_F_CONST_GUARD_FOLD);
            *changed = 1;
            if (from_in) {
                *used_in = 1;
            }
        }
        return;
    }
    if (mj_dom_cond_proven_false(st, cond, &from_in)) {
        /* A provably-false guard can never fall through; do not record
         * contradictory guard facts (e.g. exact_tp = T2 when T1 is proven),
         * which would diverge from rewrite=1 once constant-folding erases
         * the original guard condition and leave downstream SAFE_DEALLOC
         * closes without a V63 proof. */
        return;
    }
    if (st->ro_slots != 0 && ins->snap != _PyJIT_NO_SNAP &&
        mj_dom_guard_matches_tentative(st, k, cond))
    {
        /* Apply the exact same per-block epoch-check budget during both
         * analysis (rewrite == 0) and rewrite (rewrite == 1) so cyclic
         * fixed-point facts never over-promote past MJ_DOM_MAX_EPOCH_CHECKS. */
        int can_emit = 1;
        if (st->nepoch_checks >= MJ_DOM_MAX_EPOCH_CHECKS ||
            _PyMethodCfg_NumGuards(st->m, st->bid) +
                (uint16_t)(st->nepoch_checks + 1u) * 2u > MJ_MAX_BLOCK_GUARDS ||
            sp.n + (uint32_t)(st->nepoch_checks + 1u) * 14u >= _PyJIT_MAX_INS)
        {
            can_emit = 0;
        }
        else if (rewrite) {
            if (st->epoch_slot_io == NULL) {
                can_emit = 0;
            }
            else if (*st->epoch_slot_io < 0) {
                if (mm->plan.max_tpl_slots >= MJ_EBB_MAX_TPL) {
                    can_emit = 0;
                }
                else {
                    *st->epoch_slot_io = (int16_t)mm->plan.max_tpl_slots++;
                }
            }
        }
        else if (mm->plan.epoch_tpl_slot_plus1 == 0 &&
                 mm->plan.max_tpl_slots >= MJ_EBB_MAX_TPL)
        {
            can_emit = 0;
        }
        if (can_emit) {
            mj_dom_promote_tentative(st, k, used_in);
            if (rewrite) {
                st->epoch_checks[st->nepoch_checks] = (MJEpochCheck){
                    .k = k,
                    .guard_target = _PyMethodCfg_GuardTargetEx(st->m, st->bid,
                                                               ins->snap).raw,
                };
                _PyJitRw_Erase(rw, k);
                *changed = 1;
            }
            st->nepoch_checks++;
            return;
        }
    }
    mj_dom_record_guard_facts(st, cond);
}

typedef struct {
    MJDomBlockState *st;
    JitRewriter *rw;
    uint32_t k;
    int pat_from_in;
} MJDomReplaceCtx;

static int
mj_dom_rw_replace_ref(void *ctx, _PyJitRef ref, _PyJitRef *out_ref)
{
    const MJDomReplaceCtx *rc = (const MJDomReplaceCtx *)ctx;
    MJDomBlockState *st = rc->st;
    uint32_t k = rc->k;
    _PyJitRw_Replace(rc->rw, (_PyJitRef)k, ref);
    _PyJitRw_Erase(rc->rw, k);
    st->rf[k] = st->rf[ref];
    st->rtp[k] = st->rtp[ref];
    st->runc[k] = st->runc[ref];
    st->rfrom_in[k] = st->rfrom_in[ref] | (uint8_t)rc->pat_from_in;
    *out_ref = ref;
    return 1;
}

/* Try applying declarative rules.rop pattern simplification in place during
 * dominator-tree fact propagation.  Returns 1 if instruction k was eliminated
 * or replaced by a constant (caller should return early), else 0. */
static int
mj_dom_try_simplify_ins(MJMethod *mm, MJDomBlockState *st, JitRewriter *rw,
                        uint32_t k, int *changed, int *used_in)
{
    _PyJitIR *ir = st->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitRef *pa = _PyJitSpan_Operands(sp, ins);
    if (ins->nargs > 0 && ins->nargs <= _PyJIT_MAX_ARGS) {
        uint64_t cv[_PyJIT_MAX_ARGS] = {0};
        int all_c = 1;
        int any_from_in = 0;
        for (int j = 0; j < ins->nargs; j++) {
            if (pa[j] >= k || sp.ins[pa[j]].op != _PyJIT_OP_core_Const) {
                all_c = 0;
                break;
            }
            cv[j] = (uint64_t)sp.ins[pa[j]].imm;
            any_from_in |= st->rfrom_in[pa[j]];
        }
        int64_t out = 0;
        if (all_c && _PyJitFold_EvalPureOp(ins->op, cv, ins->nargs, &out)) {
            uint8_t rep = ins->rep;
            _PyJitIns cins = {
                .op = _PyJIT_OP_core_Const,
                .rep = rep,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = out,
            };
            _PyJitRw_ReplaceIns(rw, k, &cins, NULL);
            if (rep == _PyJIT_REP_WORD) {
                const void *tp = NULL;
                st->rf[k] = _PyMethodOpt_DomImmediateWordFacts(out, &tp);
                mj_dom_set_rtp(st, (_PyJitRef)k, tp);
                if (st->rf[k] & _PyJIT_FACTS_UNCOUNTED) {
                    st->runc[k] = 1;
                }
            }
            st->rfrom_in[k] = (uint8_t)any_from_in;
            *changed = 1;
            if (any_from_in) {
                *used_in = 1;
            }
            return 1;
        }
    }
    if (!_PyJitSimplify_OpHasPattern(ins->op)) {
        return 0;
    }
    int pat_from_in = 0;
    _PyJitFactQuery fq = {mj_dom_fact_query, st, &pat_from_in};
    _PyJitRewrite pat_rw;
    if (!_PyJitSimplify_Pattern(ir, ins, pa, &fq, &pat_rw)) {
        return 0;
    }
    MJDomReplaceCtx rctx = {st, rw, k, pat_from_in};
    _PyJitRef out_ref = _PyJIT_NO_REF;
    if (_PyJitSimplify_ApplyInPlace(ir, k, &pat_rw, mj_dom_rw_replace_ref,
                                    &rctx, NULL, &out_ref) != 1)
    {
        return 0;
    }
    _PyMethodCfg_MarkIRDirty(mm, st->bid);
    if (pat_rw.kind == _PyJIT_REWRITE_CONST && pat_rw.rep == _PyJIT_REP_WORD) {
        const void *tp = NULL;
        st->rf[k] = _PyMethodOpt_DomImmediateWordFacts(pat_rw.imm, &tp);
        mj_dom_set_rtp(st, (_PyJitRef)k, tp);
        if (st->rf[k] & _PyJIT_FACTS_UNCOUNTED) {
            st->runc[k] = 1;
        }
    }
    *changed = 1;
    if (pat_from_in) {
        *used_in = 1;
    }
    return pat_rw.kind != _PyJIT_REWRITE_OPS;
}

/* Apply slot/heap/owner effect invalidations for instruction k after its
 * per-op fact transfer and optional simplification. */
static void
mj_dom_step_effects(MJDomBlockState *st, uint32_t k, const _PyJitIns *ins,
                    const _PyJitOpInfo *info, uint64_t local_mask)
{
    const _PyJitIR *ir = st->ir;
    uint8_t heff = (_PyJitOp_IsRawMem(ins->op) && _PyJitOp_IsStore(ins->op) &&
                    mj_dom_transfer_raw_store_is_fresh_alloc(st->m, st->bid, ir, ins))
        ? MJ_HEAP_NONE : _PyMethodOpt_InsHeapEffects(ins);
    int did_tentative_heap = 0;
    if (ins->op == _PyJIT_OP_frame_SlotAddr ||
        (ins->op == _PyJIT_OP_obj_AddressAt &&
         ins->field == _PyJIT_FIELD_Frame_slots)) {
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
            mj_dom_clear_slot(&st->cur, (int)ins->imm);
            mj_dom_init_clear_slot(&st->cur_init, (int)ins->imm);
            st->slot_gen[ins->imm]++;
            st->slot_src[ins->imm] = _PyJIT_NO_REF;
            st->in_slot_active &= ~(1ULL << ins->imm);
            st->always_unc &= ~(1ULL << ins->imm);
            st->always_int &= ~(1ULL << ins->imm);
            st->always_flt &= ~(1ULL << ins->imm);
        }
        else {
            mj_dom_clear_slots_mask(&st->cur, ~0ULL);
            mj_dom_init_clear_slots_mask(&st->cur_init, ~0ULL);
            mj_dom_bump_slot_gens(st, ~0ULL);
            st->in_slot_active = 0;
            st->always_unc = 0;
            st->always_int = 0;
            st->always_flt = 0;
        }
    }
    else if (mj_ins_may_write_frame_slots(ir, ins) &&
             (!_PyJitOp_IsRawMem(ins->op) ||
              mj_dom_transfer_raw_store_may_write_frame(st->m, st->bid, ir, ins)))
    {
        int is_direct = info->binds_args || info->dead_frame ||
                        _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                        _PyJitOp_IsRawMem(ins->op);
        uint64_t cmask = is_direct ? ~0ULL : local_mask;
        if (!is_direct && st->ro_slots != 0 && (heff & MJ_HEAP_PYTHON) != 0) {
            uint64_t preserve = st->ro_slots & cmask;
            mj_dom_mark_call_tentative(&st->cur, st->ro_slots, cmask, heff);
            st->in_slot_active &= ~(cmask & ~preserve);
            did_tentative_heap = 1;
        }
        else {
            mj_dom_clear_slots_mask(&st->cur, cmask);
            st->in_slot_active &= ~cmask;
        }
        mj_dom_init_clear_slots_mask(&st->cur_init, cmask);
        mj_dom_bump_slot_gens(st, cmask);
        st->always_unc &= ~cmask;
        st->always_int &= ~cmask;
        st->always_flt &= ~cmask;
    }
    if (ins->op != _PyJIT_OP_own_DrainFence &&
        (_PyJitOp_MayRunPython(info) ||
         (info->effects & (_PyJIT_EFFECT_releases |
                           _PyJIT_EFFECT_runs_python |
                           _PyJIT_EFFECT_polls |
                           _PyJIT_EFFECT_switches_frame)) != 0))
    {
        mj_dom_clear_dup_live(st, k);
    }
    if (heff != MJ_HEAP_NONE) {
        if (!did_tentative_heap) {
            mj_dom_clear_heap(&st->cur, heff);
        }
        if (heff & (MJ_HEAP_CONTAINERS | MJ_HEAP_PYTHON)) {
            st->in_gval = 0;
            st->in_bval = 0;
        }
        if (heff & (MJ_HEAP_PYTHON | MJ_HEAP_SHAPES)) {
            mj_dom_clear_attr_borrowed(st, k);
        }
        else if ((heff & MJ_HEAP_CONTAINERS) != 0 &&
                 st->has_attr_borrowed &&
                 ins->op != _PyJIT_OP_obj_ListEnsureRoom &&
                 ins->op != _PyJIT_OP_obj_ListPlaceItem &&
                 !(_PyJitOp_IsFieldOp(ins->op) &&
                   ins->field == _PyJIT_FIELD_List_size))
        {
            mj_dom_clear_attr_borrowed(st, k);
        }
        if (heff & MJ_HEAP_PYTHON) {
            mj_dom_clear_mutable_rtp(st, k);
        }
    }
}

static void
mj_dom_apply_result_ensures(MJDomBlockState *st, uint32_t k,
                            const _PyJitIns *ins, const _PyJitOpInfo *info)
{
    int fall_case = (info->ncases == 1) ? 0
        : ((info->lowering == _PyJIT_LOWER_MACHINE &&
            ins->snap != _PyJIT_NO_SNAP &&
            ins->imm >= 0 && ins->imm < info->ncases)
           ? (int)ins->imm : -1);
    if (fall_case < 0) {
        return;
    }
    for (int ei = 0; ei < info->nensures; ei++) {
        if (info->ensures[ei].ncase == fall_case &&
            info->ensures[ei].subject == _PyJIT_FACT_RESULT) {
            const void *tp = NULL;
            st->rf[k] |= _PyMethodOpt_DomFactImplies(
                info->ensures[ei].fact, info->ensures[ei].type, &tp);
            if (tp != NULL && st->rtp[k] == NULL) {
                mj_dom_set_rtp(st, (_PyJitRef)k, tp);
            }
            if (st->rf[k] & _PyJIT_FACTS_UNCOUNTED) {
                st->runc[k] = 1;
            }
        }
    }
}

static int
mj_dom_is_cur_frame_funcobj(JitInsSpan sp, _PyJitRef ref)
{
    const _PyJitIns *ins = &sp.ins[ref];
    if (ins->op != _PyJIT_OP_frame_LoadHdr ||
        ins->field != _PyJIT_FIELD_Frame_funcobj || ins->nargs != 1)
    {
        return 0;
    }
    _PyJitRef fr = _PyJitSpan_Operands(sp, ins)[0];
    return fr < ref && sp.ins[fr].op == _PyJIT_OP_core_Frame;
}

#define MJ_DOM_STATIC_NONE    0
#define MJ_DOM_STATIC_TYPE    1
#define MJ_DOM_STATIC_MAPPING 2

static inline int
mj_dom_is_static_immutable_type(const PyTypeObject *tp)
{
    return tp != NULL &&
           _PyJitType_HasImmutableClass(tp) &&
           (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0;
}

static const PyTypeObject *
mj_dom_lookup_builtin_static_type(uintptr_t addr)
{
    static const PyTypeObject *const builtins[] = {
        &PyDict_Type,
        &PyFrozenDict_Type,
        &PyList_Type,
        &PyTuple_Type,
        &PyUnicode_Type,
        &PyBytes_Type,
        &PyByteArray_Type,
        &PySet_Type,
        &PyFrozenSet_Type,
        &PyLong_Type,
        &PyFloat_Type,
        &PyBool_Type,
        &_PyNone_Type,
        &PyRange_Type,
        &PyMemoryView_Type,
        &PyFunction_Type,
        &PyMethod_Type,
        &PyCFunction_Type,
        &PyType_Type,
        &PySlice_Type,
        &PyCode_Type,
    };
    for (size_t i = 0; i < Py_ARRAY_LENGTH(builtins); i++) {
        if ((uintptr_t)builtins[i] == addr) {
            return builtins[i];
        }
    }
    return NULL;
}

static int
mj_dom_try_fold_init_load(MJDomBlockState *st, JitRewriter *rw, uint32_t k,
                          int *changed, int *used_in)
{
    _PyJitIR *ir = st->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->nargs != 1 ||
        ins->own != _PyJIT_OWN_NONE || ins->snap != _PyJIT_NO_SNAP)
    {
        return 0;
    }
    _PyJitRef base = _PyJitSpan_Operands(sp, ins)[0];
    if (base >= k) {
        return 0;
    }

    /* Fold raw 64-bit loads from a proven static immutable PyMappingMethods*. */
    if (ins->op == _PyJIT_OP_mem_Load64 &&
        sp.ins[base].op == _PyJIT_OP_core_Const &&
        st->rstatic_kind[base] == MJ_DOM_STATIC_MAPPING &&
        sp.ins[base].imm != 0)
    {
        const PyMappingMethods *am =
            (const PyMappingMethods *)(uintptr_t)sp.ins[base].imm;
        uintptr_t fn = 0;
        int ok = 0;
        if (ins->imm == (int64_t)offsetof(PyMappingMethods, mp_subscript)) {
            fn = (uintptr_t)am->mp_subscript;
            ok = 1;
        }
        else if (ins->imm == (int64_t)offsetof(PyMappingMethods, mp_ass_subscript)) {
            fn = (uintptr_t)am->mp_ass_subscript;
            ok = 1;
        }
        else if (ins->imm == (int64_t)offsetof(PyMappingMethods, mp_length)) {
            fn = (uintptr_t)am->mp_length;
            ok = 1;
        }
        if (ok) {
            uint8_t rep = ins->rep;
            _PyJitIns cins = {
                .op = _PyJIT_OP_core_Const,
                .rep = rep,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)fn,
            };
            _PyJitRw_ReplaceIns(rw, k, &cins, NULL);
            st->rfrom_in[k] = st->rfrom_in[base];
            *changed = 1;
            if (st->rfrom_in[k]) {
                *used_in = 1;
            }
            return 1;
        }
        return 0;
    }

    if (!_PyJitOp_IsFieldOp(ins->op) || !_PyJitOp_IsLoad(ins->op)) {
        return 0;
    }
    int64_t cval = 0;
    uint8_t fold_rep = ins->rep;
    uint8_t static_kind = MJ_DOM_STATIC_NONE;
    int fold_const = 0;
    int fold_from_in = 0;

    if (ins->rep == _PyJIT_REP_PTR &&
        ins->field == _PyJIT_FIELD_Frame_executable &&
        sp.ins[base].op == _PyJIT_OP_core_Frame &&
        st->m->code != NULL)
    {
        cval = (int64_t)(uintptr_t)st->m->code;
        fold_const = 1;
    }
    else if (ins->rep == _PyJIT_REP_PTR &&
             ins->field == _PyJIT_FIELD_Code_consts &&
             sp.ins[base].op == _PyJIT_OP_core_Const &&
             st->m->code != NULL &&
             (uintptr_t)sp.ins[base].imm == (uintptr_t)st->m->code &&
             st->m->code->co_consts != NULL &&
             PyTuple_CheckExact(st->m->code->co_consts))
    {
        cval = (int64_t)(uintptr_t)st->m->code->co_consts;
        fold_const = 1;
    }
    else if (ins->rep == _PyJIT_REP_PTR &&
             mj_dom_is_cur_frame_funcobj(sp, base))
    {
        if (ins->field == _PyJIT_FIELD_Function_globals &&
            st->cur.globals_checked && st->m->plan.compile_globals != NULL)
        {
            cval = (int64_t)(uintptr_t)st->m->plan.compile_globals;
            fold_const = 1;
            fold_from_in = st->in_gchk;
        }
        else if (ins->field == _PyJIT_FIELD_Function_builtins &&
                 st->cur.builtins_checked && st->m->plan.compile_builtins != NULL)
        {
            cval = (int64_t)(uintptr_t)st->m->plan.compile_builtins;
            fold_const = 1;
            fold_from_in = st->in_bchk;
        }
    }
    else if (ins->rep == _PyJIT_REP_PTR &&
             ins->field == _PyJIT_FIELD_Object_type)
    {
        _PyJitRef obj_ref = _PyMethodOpt_DomUnwrapAsObj(ir, base);
        const PyTypeObject *tp = NULL;
        int proven_obj = 0;
        if (obj_ref == base) {
            tp = (const PyTypeObject *)st->rtp[base];
            proven_obj = (tp != NULL);
        }
        else if (obj_ref < k) {
            tp = (const PyTypeObject *)st->rtp[obj_ref];
            proven_obj = (tp != NULL &&
                          (st->rf[obj_ref] & _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT)) != 0);
        }
        if (proven_obj && mj_dom_is_static_immutable_type(tp)) {
            cval = (int64_t)(uintptr_t)tp;
            static_kind = MJ_DOM_STATIC_TYPE;
            fold_const = 1;
            fold_from_in = st->rfrom_in[obj_ref];
        }
    }
    else if (sp.ins[base].op == _PyJIT_OP_core_Const &&
             sp.ins[base].rep == _PyJIT_REP_PTR &&
             sp.ins[base].imm != 0)
    {
        const PyTypeObject *tp = (st->rstatic_kind[base] == MJ_DOM_STATIC_TYPE)
            ? (const PyTypeObject *)(uintptr_t)sp.ins[base].imm
            : mj_dom_lookup_builtin_static_type((uintptr_t)sp.ins[base].imm);
        if (tp != NULL && mj_dom_is_static_immutable_type(tp)) {
            switch (ins->field) {
                case _PyJIT_FIELD_Type_as_mapping:
                    cval = (int64_t)(uintptr_t)tp->tp_as_mapping;
                    static_kind = (tp->tp_as_mapping != NULL)
                        ? MJ_DOM_STATIC_MAPPING : MJ_DOM_STATIC_NONE;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_basicsize:
                    cval = (int64_t)tp->tp_basicsize;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_vectorcall:
                    cval = (int64_t)(uintptr_t)tp->tp_vectorcall;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_iteritem:
                    cval = (int64_t)(uintptr_t)tp->_tp_iteritem;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_hash:
                    cval = (int64_t)(uintptr_t)tp->tp_hash;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_value_getattro:
                    cval = (int64_t)(uintptr_t)tp->tp_value.getattro;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_value_setattro:
                    cval = (int64_t)(uintptr_t)tp->tp_value.setattro;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_value_iternext:
                    cval = (int64_t)(uintptr_t)tp->tp_value.iternext;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_primary_depth:
                    cval = (int64_t)tp->tp_primary_depth;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_mro_in_primary:
                    cval = (int64_t)tp->tp_mro_in_primary;
                    fold_const = 1;
                    break;
                case _PyJIT_FIELD_Type_primary_supers:
                    if (ins->imm >= 0 &&
                        (size_t)ins->imm < Py_ARRAY_LENGTH(tp->tp_primary_supers))
                    {
                        cval = (int64_t)(uintptr_t)tp->tp_primary_supers[ins->imm];
                        fold_const = 1;
                    }
                    break;
                default:
                    break;
            }
            if (fold_const) {
                fold_from_in = st->rfrom_in[base];
            }
        }
    }
    if (!fold_const) {
        return 0;
    }
    _PyJitIns cins = {
        .op = _PyJIT_OP_core_Const,
        .rep = fold_rep,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = cval,
    };
    _PyJitRw_ReplaceIns(rw, k, &cins, NULL);
    st->rstatic_kind[k] = static_kind;
    st->rfrom_in[k] = (uint8_t)fold_from_in;
    *changed = 1;
    if (fold_from_in) {
        *used_in = 1;
    }
    return 1;
}

static int
mj_dom_step_tpl_op(MJDomBlockState *st, JitInsSpan sp, uint32_t k,
                   const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_tpl_Load && ins->rep == _PyJIT_REP_WORD &&
        ins->imm >= 0 && ins->imm < 64)
    {
        int tl = (int)ins->imm;
        uint64_t tbit = 1ULL << tl;
        st->rtpl[k] = (int16_t)tl;
        st->rtgen[k] = st->tpl_gen[tl];
        if (st->cur.tpl_is_int & tbit) {
            st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_INLINE_INT].implies;
            st->rtp[k] = &PyLong_Type;
            st->runc[k] = 1;
        }
        if (st->cur.tpl_is_float & tbit) {
            st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_INLINE_FLOAT].implies;
            st->rtp[k] = &PyFloat_Type;
            st->runc[k] = 1;
        }
        if (st->cur.tpl_is_uncounted & tbit) {
            st->runc[k] = 1;
        }
        st->rfrom_in[k] = (st->in_tpl_active & tbit) != 0;
        _PyJitRef tsrc = st->tpl_src[tl];
        if (tsrc != _PyJIT_NO_REF && tsrc < k) {
            st->rf[k] |= st->rf[tsrc];
            if (st->rtp[tsrc] != NULL) {
                mj_dom_set_rtp(st, (_PyJitRef)k, st->rtp[tsrc]);
            }
            if (st->runc[tsrc]) {
                st->runc[k] = 1;
            }
            st->rfrom_in[k] |= st->rfrom_in[tsrc];
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
        ins->imm >= 0 && ins->imm < 64)
    {
        int tl = (int)ins->imm;
        uint64_t tbit = 1ULL << tl;
        st->tpl_gen[tl]++;
        st->tpl_src[tl] = _PyJIT_NO_REF;
        st->cur.tpl_is_int &= ~tbit;
        st->cur.tpl_is_float &= ~tbit;
        st->cur.tpl_is_uncounted &= ~tbit;
        st->in_tpl_active &= ~tbit;
        _PyJitRef val = _PyJitSpan_Operands(sp, ins)[0];
        if (val < k && sp.ins[val].rep == _PyJIT_REP_WORD) {
            st->tpl_src[tl] = val;
            if (st->rf[val] & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
                st->cur.tpl_is_int |= tbit;
                st->cur.tpl_is_uncounted |= tbit;
            }
            if (st->rf[val] & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
                st->cur.tpl_is_float |= tbit;
                st->cur.tpl_is_uncounted |= tbit;
            }
            if (st->runc[val] || (st->rf[val] & _PyJIT_FACTS_UNCOUNTED)) {
                st->cur.tpl_is_uncounted |= tbit;
            }
            if (st->rfrom_in[val]) {
                st->in_tpl_active |= tbit;
            }
        }
        return 1;
    }
    return 0;
}

static void
mj_dom_step_ins(MJMethod *mm, MJDomBlockState *st, JitRewriter *rw, uint32_t k,
                uint64_t local_mask, int rewrite, int *changed, int *used_in)
{
    _PyJitIR *ir = st->ir;
    JitInsSpan sp = _PyJitIR_Span(ir);
    st->rf[k] = 0;
    st->rtp[k] = NULL;
    st->runc[k] = 0;
    st->rfrom_in[k] = 0;
    st->rdup_live[k] = 0;
    st->rattr_borrowed[k] = 0;
    st->rstatic_kind[k] = 0;
    st->rslot[k] = -1;
    st->rgen[k] = 0;
    st->rtpl[k] = -1;
    st->rtgen[k] = 0;

    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_WORD) {
        const void *tp = NULL;
        st->rf[k] = _PyMethodOpt_DomConstInsFacts(st->m, ins, &tp);
        mj_dom_set_rtp(st, (_PyJitRef)k, tp);
        if (st->rf[k] & _PyJIT_FACTS_UNCOUNTED) {
            st->runc[k] = 1;
        }
        return;
    }
    if (ins->op == _PyJIT_OP_val_None) {
        st->rf[k] = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL) |
                    _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        mj_dom_set_rtp(st, (_PyJitRef)k, &_PyNone_Type);
        st->runc[k] = 1;
        return;
    }
    if (mj_dom_step_tpl_op(st, sp, k, ins)) {
        return;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl < MJ_DOM_MAX_SLOTS) {
        st->rslot[k] = (int16_t)sl;
        st->rgen[k] = st->slot_gen[sl];
        uint64_t bit = 1ULL << sl;
        if (!(st->cur.slot_epoch_tentative & bit)) {
            if (st->cur.slot_is_int & bit) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_INLINE_INT].implies;
                st->rtp[k] = &PyLong_Type;
                st->runc[k] = 1;
            }
            if (st->cur.slot_is_float & bit) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_INLINE_FLOAT].implies;
                st->rtp[k] = &PyFloat_Type;
                st->runc[k] = 1;
            }
            if (st->cur.slot_is_obj & bit) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
            }
            if (st->cur.slot_is_tagged_index & bit) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_TAGGED_INDEX].implies;
                st->runc[k] = 1;
            }
            if (st->cur.slot_is_uncounted & bit) {
                st->runc[k] = 1;
            }
            const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(&st->cur, sl);
            if (so != NULL && so->exact_tp != NULL) {
                mj_dom_set_rtp(st, (_PyJitRef)k, so->exact_tp);
                const void *ign = NULL;
                st->rf[k] |= _PyMethodOpt_DomFactImplies(_PyJIT_FACT_EXACT, so->exact_tp, &ign);
            }
        }
        st->rfrom_in[k] = (st->in_slot_active & bit) != 0;
        /* If this slot holds an own.Dup of a still-live borrowed
         * AttrEntry.class_value written earlier in this block with no
         * intervening slot/attr invalidation, closing the reloaded value
         * still has refcnt >= 2. */
        _PyJitRef ssrc = st->slot_src[sl];
        if (ssrc != _PyJIT_NO_REF && ssrc < k &&
            sp.ins[ssrc].op == _PyJIT_OP_own_Dup && sp.ins[ssrc].nargs == 1)
        {
            _PyJitRef orig = _PyJitSpan_Operands(sp, &sp.ins[ssrc])[0];
            if (orig < ssrc && st->rattr_borrowed[orig]) {
                st->rattr_borrowed[k] = 1;
                st->has_attr_borrowed = 1;
            }
        }
        return;
    }
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        if (sl < MJ_DOM_MAX_SLOTS) {
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
            mj_dom_clear_slot(&st->cur, sl);
            mj_dom_init_clear_slot(&st->cur_init, sl);
            st->slot_gen[sl]++;
            st->slot_src[sl] = _PyJIT_NO_REF;
            st->in_slot_active &= ~(1ULL << sl);
            if (val < k) {
                st->slot_src[sl] = val;
                mj_dom_sync_slot_from_ref(&st->cur, sl, st->rf[val],
                                          st->runc[val], st->rtp[val]);
                if (st->rfrom_in[val]) {
                    st->in_slot_active |= (1ULL << sl);
                }
                if (!st->runc[val] && !(st->rf[val] & _PyJIT_FACTS_UNCOUNTED)) {
                    st->always_unc &= ~(1ULL << sl);
                }
                if (!(st->rf[val] & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT))) {
                    st->always_int &= ~(1ULL << sl);
                }
                if (!(st->rf[val] & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT))) {
                    st->always_flt &= ~(1ULL << sl);
                }
            }
            else {
                st->always_unc &= ~(1ULL << sl);
                st->always_int &= ~(1ULL << sl);
                st->always_flt &= ~(1ULL << sl);
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
        _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
        if (v < k) {
            st->rf[k] = st->rf[v];
            st->rtp[k] = st->rtp[v];
            st->runc[k] = st->runc[v];
            st->rfrom_in[k] = st->rfrom_in[v];
            st->rslot[k] = st->rslot[v];
            st->rgen[k] = st->rgen[v];
            st->rtpl[k] = st->rtpl[v];
            st->rtgen[k] = st->rtgen[v];
            if (st->runc[v] || (st->rf[v] & _PyJIT_FACTS_UNCOUNTED)) {
                if (rewrite) {
                    _PyJitRw_Replace(rw, (_PyJitRef)k, v);
                    _PyJitRw_Erase(rw, k);
                    *changed = 1;
                    if (st->rfrom_in[v]) {
                        *used_in = 1;
                    }
                }
            }
            else {
                st->rdup_live[v] = 1;
                st->has_dup_live = 1;
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 && ins->imm == 0) {
        _PyJitRef p = _PyJitSpan_Operands(sp, ins)[0];
        if (p < k && sp.ins[p].op == _PyJIT_OP_cache_Load &&
            sp.ins[p].field == _PyJIT_FIELD_AttrEntry_class_value)
        {
            st->rattr_borrowed[k] = 1;
            st->has_attr_borrowed = 1;
        }
    }
    if (ins->op == _PyJIT_OP_val_FromObject && ins->nargs == 1) {
        _PyJitRef p = _PyJitSpan_Operands(sp, ins)[0];
        if (p < k && st->rtp[p] != NULL) {
            const PyTypeObject *ptp = (const PyTypeObject *)st->rtp[p];
            if (ptp != &PyLong_Type && ptp != &PyFloat_Type) {
                st->rf[k] |= _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
                st->rtp[k] = st->rtp[p];
                const void *ign = NULL;
                st->rf[k] |= _PyMethodOpt_DomFactImplies(_PyJIT_FACT_EXACT, st->rtp[p], &ign);
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_obj_InitField &&
        ins->field == _PyJIT_FIELD_Object_type && ins->nargs == 2) {
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        if (a[0] < k && a[1] < k && sp.ins[a[1]].op == _PyJIT_OP_core_Const &&
            sp.ins[a[1]].imm != 0) {
            mj_dom_set_rtp(st, a[0], (const void *)(uintptr_t)sp.ins[a[1]].imm);
        }
    }
    if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
        st->frame_departed = 1;
        return;
    }
    if (rewrite && mj_dom_try_fold_init_load(st, rw, k, changed, used_in)) {
        return;
    }
    if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
        int may_dealloc = mj_dom_step_own_close(
            st, rw, k, local_mask, rewrite, changed, used_in);
        if (may_dealloc &&
            !(st->frame_departed && mj_ins_close_is_nodrain(ins)))
        {
            /* Any surviving unsafe own.Close in a live frame (even with
             * JIT_CLOSE_NODRAIN) must not be assumed to preserve local slot
             * type facts. */
            st->always_int &= ~local_mask;
            st->always_flt &= ~local_mask;
        }
        return;
    }
    if (ins->op == _PyJIT_OP_core_Guard && ins->nargs == 1) {
        mj_dom_step_guard(mm, st, rw, k, rewrite, changed, used_in);
        return;
    }
    if (ins->op == _PyJIT_OP_val_UntagIndex && ins->nargs == 1) {
        _PyJitRef a = _PyJitSpan_Operands(sp, ins)[0];
        if (a < k) {
            st->rf[a] |= _PyJit_Facts[_PyJIT_FACT_TAGGED_INDEX].implies;
            st->runc[a] = 1;
            int asl = mj_dom_ref_is_live_slot(st, a);
            if (asl >= 0) {
                mj_dom_sync_slot_from_ref(&st->cur, asl, st->rf[a], 1, NULL);
                st->in_slot_active &= ~(1ULL << asl);
            }
        }
        return;
    }

    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (rewrite && ins->op != _PyJIT_OP_core_Const &&
        ins->own == _PyJIT_OWN_NONE && info->pure && info->ncases == 1)
    {
        if (mj_dom_try_simplify_ins(mm, st, rw, k, changed, used_in)) {
            return;
        }
        sp = _PyJitIR_Span(ir);
        info = &_PyJit_Ops[sp.ins[k].op];
    }
    mj_dom_apply_result_ensures(st, k, &sp.ins[k], info);
    mj_dom_step_effects(st, k, &sp.ins[k], info, local_mask);
}

static void
mj_dom_apply_term_effects(MJDomBlockState *st, JitBlockId bid,
                          uint64_t ro_slots, uint64_t local_mask)
{
    MJTermEffects te;
    mj_term_effects(st->m, bid, &te);
    if (te.tpl_defs_all != 0) {
        uint64_t keep = ~te.tpl_defs_all;
        st->cur.tpl_is_int &= keep;
        st->cur.tpl_is_float &= keep;
        st->cur.tpl_is_uncounted &= keep;
    }
    if (te.leaves_frame) {
        return;
    }
    if (te.writes_all_slots) {
        if (te.heap_effects != MJ_HEAP_NONE) {
            if (ro_slots != 0) {
                mj_dom_mark_call_tentative(&st->cur, ro_slots, ~0ULL,
                                           te.heap_effects);
            }
            else {
                mj_dom_clear_slots_mask(&st->cur, ~0ULL);
                mj_dom_clear_heap(&st->cur, te.heap_effects);
            }
        }
        else {
            mj_dom_clear_slots_mask(&st->cur, ~0ULL);
        }
        mj_dom_init_clear_slots_mask(&st->cur_init, ~0ULL);
        st->always_unc = 0;
        st->always_int = 0;
        st->always_flt = 0;
        return;
    }
    if (te.writes_local_slots && ro_slots != 0 &&
        (te.heap_effects & MJ_HEAP_PYTHON) != 0)
    {
        mj_dom_mark_call_tentative(&st->cur, ro_slots, local_mask,
                                   te.heap_effects);
        mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
        st->always_unc &= ~local_mask;
        st->always_int &= ~local_mask;
        st->always_flt &= ~local_mask;
        return;
    }
    if (te.writes_local_slots) {
        mj_dom_clear_slots_mask(&st->cur, local_mask);
        mj_dom_init_clear_slots_mask(&st->cur_init, local_mask);
        st->always_unc &= ~local_mask;
        st->always_int &= ~local_mask;
        st->always_flt &= ~local_mask;
    }
    if (te.heap_effects != MJ_HEAP_NONE) {
        mj_dom_clear_heap(&st->cur, te.heap_effects);
    }
}

int
mj_dom_transfer_block_ex(MJMethod *m, JitBlockId bid, const MJDomFacts *in_f,
                         MJDomFacts *out_f, int rewrite, int *out_used_in,
                         uint64_t ro_slots, int16_t *epoch_slot_io,
                         const MJDomInitSet *in_init, MJDomInitSet *out_init,
                         MJDomBranchOut *br_out)
{
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    uint32_t nins = _PyJitIR_NIns(ir);
    MJDomBlockState st;
    mj_dom_init_home_srcs(&st);
    st.m = m;
    st.bid = bid;
    st.ir = ir;
    st.in_f = in_f;
    st.cur = *in_f;
    st.use_init = (in_init != NULL || out_init != NULL) ? 1 : 0;
    if (in_init != NULL) {
        st.cur_init = *in_init;
        st.cur_init.from_in_mask = (in_init->n > 0)
            ? (uint16_t)((1u << in_init->n) - 1u) : 0;
    }
    else {
        st.cur_init = (MJDomInitSet){0};
    }
    st.frame_departed = 0;
    st.ro_slots = ro_slots;
    st.epoch_slot_io = epoch_slot_io;
    st.nepoch_checks = 0;
    st.in_slot_active = in_f->slot_is_int | in_f->slot_is_float |
                        in_f->slot_is_obj | in_f->slot_is_tagged_index |
                        in_f->slot_is_uncounted;
    for (uint8_t i = 0; i < in_f->nobj; i++) {
        if (in_f->obj[i].slot >= 0 && in_f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            st.in_slot_active |= (1ULL << in_f->obj[i].slot);
        }
    }
    st.in_gchk = in_f->globals_checked;
    st.in_bchk = in_f->builtins_checked;
    st.in_gval = in_f->globals_valid_ok;
    st.in_bval = in_f->builtins_valid_ok;
    st.has_mutable_rtp = 0;
    st.has_dup_live = 0;
    st.has_attr_borrowed = 0;
    st.always_unc = in_f->slot_is_uncounted;
    st.always_int = in_f->slot_is_int;
    st.always_flt = in_f->slot_is_float;
    st.in_tpl_active = in_f->tpl_is_int | in_f->tpl_is_float | in_f->tpl_is_uncounted;

    _PyJitFactSet rf_stack[256];
    const void *rtp_stack[256];
    uint8_t runc_stack[256];
    uint8_t rfrom_stack[256];
    uint8_t rdup_stack[256];
    uint8_t rattr_stack[256];
    uint8_t rsk_stack[256];
    int16_t rslot_stack[256];
    uint16_t rgen_stack[256];
    int16_t rtpl_stack[256];
    uint16_t rtgen_stack[256];
    if (nins <= 256) {
        st.rf = rf_stack;
        st.rtp = rtp_stack;
        st.runc = runc_stack;
        st.rfrom_in = rfrom_stack;
        st.rdup_live = rdup_stack;
        st.rattr_borrowed = rattr_stack;
        st.rstatic_kind = rsk_stack;
        st.rslot = rslot_stack;
        st.rgen = rgen_stack;
        st.rtpl = rtpl_stack;
        st.rtgen = rtgen_stack;
    }
    else {
        st.rf = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyJitFactSet));
        st.rtp = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(const void *));
        st.runc = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rfrom_in = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rdup_live = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rattr_borrowed = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rstatic_kind = _PyJitZone_Alloc(&m->zone, (size_t)nins);
        st.rslot = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int16_t));
        st.rgen = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        st.rtpl = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int16_t));
        st.rtgen = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        if (st.rf == NULL || st.rtp == NULL || st.runc == NULL ||
            st.rfrom_in == NULL || st.rdup_live == NULL ||
            st.rattr_borrowed == NULL || st.rstatic_kind == NULL ||
            st.rslot == NULL || st.rgen == NULL ||
            st.rtpl == NULL || st.rtgen == NULL) {
            m->failed = 1;
            *out_f = (MJDomFacts){0};
            if (out_init != NULL) {
                *out_init = (MJDomInitSet){0};
            }
            if (out_used_in != NULL) {
                *out_used_in = 0;
            }
            if (br_out != NULL) {
                br_out->has_true = 0;
                br_out->has_false = 0;
            }
            return 0;
        }
    }

    int changed = 0;
    int used_in = 0;
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DOM_MAX_SLOTS;
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    JitRewriter *rw = NULL;
    if (rewrite) {
        rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
        if (rw == NULL) {
            m->failed = 1;
            *out_f = (MJDomFacts){0};
            if (out_init != NULL) {
                *out_init = (MJDomInitSet){0};
            }
            if (out_used_in != NULL) {
                *out_used_in = 0;
            }
            if (br_out != NULL) {
                br_out->has_true = 0;
                br_out->has_false = 0;
            }
            return 0;
        }
    }
    for (uint32_t k = 0; k < nins; k++) {
        mj_dom_step_ins(m, &st, rw, k, local_mask, rewrite, &changed, &used_in);
    }
    if (rw != NULL) {
        if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
            m->failed = 1;
            *out_f = (MJDomFacts){0};
            if (out_init != NULL) {
                *out_init = (MJDomInitSet){0};
            }
            if (out_used_in != NULL) {
                *out_used_in = 0;
            }
            if (br_out != NULL) {
                br_out->has_true = 0;
                br_out->has_false = 0;
            }
            return 0;
        }
    }

    int epoch_inserted = 0;
    if (rewrite && st.nepoch_checks > 0 && epoch_slot_io != NULL &&
        *epoch_slot_io >= 0)
    {
        if (mj_dom_insert_epoch_checks(m, bid, (uint16_t)(*epoch_slot_io),
                                       st.epoch_checks, st.nepoch_checks) < 0)
        {
            m->failed = 1;
            *out_f = (MJDomFacts){0};
            if (out_init != NULL) {
                *out_init = (MJDomInitSet){0};
            }
            if (out_used_in != NULL) {
                *out_used_in = 0;
            }
            if (br_out != NULL) {
                br_out->has_true = 0;
                br_out->has_false = 0;
            }
            return 0;
        }
        epoch_inserted = 1;
        ir = _PyMethodCfg_BlockIRMut(m, bid);
        st.ir = ir;
        nins = _PyJitIR_NIns(ir);
    }
    else if (rewrite && _PyMethodCfg_TermKind(m, bid) == MJ_TERM_BRANCH) {
        _PyJitRef br_cond = _PyMethodCfg_TermBranch(m, bid)->cond;
        if (br_cond < nins) {
            int from_in = 0;
            if (mj_dom_cond_proven_true(&st, br_cond, &from_in)) {
                _PyMethodCfg_SetJumpTarget(m, bid, _PyMethodCfg_SuccTarget(m, bid, 0));
                changed = 1;
                if (from_in) {
                    used_in = 1;
                }
            }
            else if (mj_dom_cond_proven_false(&st, br_cond, &from_in)) {
                _PyMethodCfg_SetJumpTarget(m, bid, _PyMethodCfg_SuccTarget(m, bid, 1));
                changed = 1;
                if (from_in) {
                    used_in = 1;
                }
            }
        }
    }

    mj_dom_apply_term_effects(&st, bid, ro_slots, local_mask);

    if (rewrite) {
        _PyMethodCfg_SetSlotMasks(m, bid, (MJBlockSlotMasks){
            .uncounted = st.always_unc & st.cur.slot_is_uncounted,
            .ints = st.always_int & st.cur.slot_is_int,
            .floats = st.always_flt & st.cur.slot_is_float,
        });
    }
    *out_f = st.cur;
    if (out_init != NULL) {
        *out_init = st.cur_init;
        out_init->from_in_mask = 0;
    }
    if (br_out != NULL) {
        br_out->has_true = 0;
        br_out->has_false = 0;
        /* If epoch checks were inserted, instruction indices shifted and nins
         * grew past st.rf/st.rslot/st.rgen capacity; conservatively leave
         * branch-edge facts empty instead of indexing stale per-ins arrays. */
        if (!epoch_inserted && _PyMethodCfg_TermKind(m, bid) == MJ_TERM_BRANCH) {
            _PyJitRef br_cond = _PyMethodCfg_TermBranch(m, bid)->cond;
            JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
            JitBlockId s1 = _PyMethodCfg_Succ(m, bid, 1);
            if (br_cond < nins && jit_block_is_valid(s0) &&
                jit_block_is_valid(s1) && !jit_block_eq(s0, s1))
            {
                MJDomFacts base_cur = st.cur;
                MJDomInitSet base_init = st.cur_init;
                /* Evaluate false edge first so st.rf/st.rtp remain unmutated. */
                mj_dom_record_cond_facts(&st, br_cond, 0, 1);
                if (!mj_dom_facts_equal(&st.cur, &base_cur) ||
                    (st.use_init && !mj_dom_init_equal(&st.cur_init, &base_init)))
                {
                    br_out->has_false = 1;
                    br_out->f_false = st.cur;
                    br_out->init_false = st.cur_init;
                    br_out->init_false.from_in_mask = 0;
                }
                st.cur = base_cur;
                st.cur_init = base_init;
                mj_dom_record_cond_facts(&st, br_cond, 1, 1);
                if (!mj_dom_facts_equal(&st.cur, &base_cur) ||
                    (st.use_init && !mj_dom_init_equal(&st.cur_init, &base_init)))
                {
                    br_out->has_true = 1;
                    br_out->f_true = st.cur;
                    br_out->init_true = st.cur_init;
                    br_out->init_true.from_in_mask = 0;
                }
            }
        }
    }
    if (out_used_in != NULL) {
        *out_used_in = used_in;
    }
    return changed;
}

int
_PyMethodOpt_DomTransferBlock(MJMethod *m, JitBlockId bid,
                              const MJDomFacts *in_f, MJDomFacts *out_f,
                              int rewrite, int *out_used_in)
{
    return mj_dom_transfer_block_ex(m, bid, in_f, out_f, rewrite, out_used_in,
                                    0, NULL, NULL, NULL, NULL);
}

int
_PyMethodOpt_DomFactsEmpty(const MJDomFacts *f)
{
    return f->slot_is_int == 0 && f->slot_is_float == 0 &&
           f->slot_is_obj == 0 && f->slot_is_tagged_index == 0 &&
           f->slot_is_uncounted == 0 &&
           !f->globals_checked && !f->builtins_checked &&
           !f->globals_valid_ok && !f->builtins_valid_ok &&
           f->nobj == 0;
}

/* Keep only facts that an external entry guard adapter (ext_H) can check. */
void
_PyMethodOpt_DomFilterGuardableFacts(MJDomFacts *f)
{
    uint64_t guardable_unc = f->slot_is_int | f->slot_is_float |
                             f->slot_is_tagged_index;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        MJSlotObjFact o = f->obj[i];
        if (o.exact_tp != NULL &&
            !_PyJitType_HasImmutableClass((const PyTypeObject *)o.exact_tp))
        {
            o.exact_tp = NULL;
        }
        /* Inline ints/floats are not pointer-space objects, so exact_tp ==
         * PyLong_Type / PyFloat_Type cannot be guarded via val.IsObject unless
         * slot_is_obj is proven (slot_is_int/slot_is_float are guarded via
         * BothInlineInt/BothInlineFloat directly). */
        if ((o.exact_tp == (const void *)&PyLong_Type ||
             o.exact_tp == (const void *)&PyFloat_Type) &&
            (o.slot < 0 || o.slot >= MJ_DOM_MAX_SLOTS ||
             !(f->slot_is_obj & (1ULL << o.slot)))) {
            o.exact_tp = NULL;
        }
        if (o.exact_tp == (const void *)&_PyNone_Type ||
            o.exact_tp == (const void *)&PyBool_Type) {
            if (o.slot >= 0 && o.slot < MJ_DOM_MAX_SLOTS) {
                guardable_unc |= (1ULL << o.slot);
            }
        }
        if (o.shape != 0 && o.exact_tp == NULL && o.type_ver == 0) {
            o.shape = 0;
        }
        if (o.exact_tp != NULL || o.type_ver != 0 || o.shape != 0) {
            f->obj[out++] = o;
        }
    }
    f->nobj = out;
    f->slot_is_uncounted &= guardable_unc;
    uint64_t live_obj = f->slot_is_obj;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            live_obj |= (1ULL << f->obj[i].slot);
        }
    }
    f->slot_epoch_tentative &= live_obj;
}

typedef struct {
    MJBlockEmit *be;
    int32_t bail_bid;
} MJDomGuardSinkCtx;

static _PyJitRef
mj_dom_sink_emit_op(void *ctx, uint16_t op, uint8_t rep, uint16_t field,
                    int64_t imm, const _PyJitRef *args, int nargs)
{
    MJDomGuardSinkCtx *sc = (MJDomGuardSinkCtx *)ctx;
    return _PyMethodJit_BeEmitOp(sc->be, op, rep, field, imm, args, nargs);
}

static _PyJitRef
mj_dom_sink_emit_const(void *ctx, uint8_t rep, int64_t val)
{
    MJDomGuardSinkCtx *sc = (MJDomGuardSinkCtx *)ctx;
    return _PyMethodJit_BeConst(sc->be, rep, val);
}

static int
mj_dom_sink_emit_guard(void *ctx, _PyJitRef cond)
{
    MJDomGuardSinkCtx *sc = (MJDomGuardSinkCtx *)ctx;
    return _PyMethodJit_BeEmitGuard(sc->be, cond, sc->bail_bid);
}

/* Guard that a potentially-NULL frame slot holds a present heap object. */
static int
mj_dom_guard_present_object(MJBlockEmit *be, _PyJitRef v, int32_t bail_bid)
{
    MJDomGuardSinkCtx sc = { .be = be, .bail_bid = bail_bid };
    _PyJitEmitSink sink = {
        .ctx = &sc,
        .emit_op = mj_dom_sink_emit_op,
        .emit_const = mj_dom_sink_emit_const,
        .emit_guard = mj_dom_sink_emit_guard,
    };
    return _PyJitEmit_GuardObject(&sink, v, NULL);
}

/* Emit guards for all facts in *f into *be, bailing to bail_bid on miss. */
int
_PyMethodOpt_DomEmitFactGuards(MJBlockEmit *be, const MJDomFacts *f, int32_t bail_bid)
{
    MJMethod *m = be->m;
    _PyJitRef frame = _PyMethodJit_BeFrame(be);

    if (f->globals_checked && m->plan.compile_globals != NULL) {
        _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
            be, frame, JIT_FIELD(Frame_funcobj), _PyJIT_REP_PTR, -1);
        _PyJitRef g = _PyMethodJit_BeLoadFieldCached(
            be, fn, JIT_FIELD(Function_globals), _PyJIT_REP_PTR, -1);
        _PyJitRef want = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)m->plan.compile_globals);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, g, want);
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    if (f->builtins_checked && m->plan.compile_builtins != NULL) {
        _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
            be, frame, JIT_FIELD(Frame_funcobj), _PyJIT_REP_PTR, -1);
        _PyJitRef b = _PyMethodJit_BeLoadFieldCached(
            be, fn, JIT_FIELD(Function_builtins), _PyJIT_REP_PTR, -1);
        _PyJitRef want = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)m->plan.compile_builtins);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, b, want);
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    if (f->globals_valid_ok && m->plan.globals_cell != NULL) {
        _PyJitRef p = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->plan.globals_cell->valid);
        _PyJitRef v = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, _PyJIT_FIELD_COUNT, 0, &p, 1);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, v,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }
    if (f->builtins_valid_ok && m->plan.builtins_cell != NULL) {
        _PyJitRef p = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->plan.builtins_cell->valid);
        _PyJitRef v = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, _PyJIT_FIELD_COUNT, 0, &p, 1);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, v,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
            return -1;
        }
    }

    uint64_t all_slots = f->slot_is_int | f->slot_is_float | f->slot_is_obj |
                         f->slot_is_tagged_index;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            all_slots |= (1ULL << f->obj[i].slot);
        }
    }
    while (all_slots != 0) {
        int sl = __builtin_ctzll(all_slots);
        all_slots &= all_slots - 1;
        uint64_t bit = 1ULL << sl;
        _PyJitRef v = _PyMethodJit_BeLoadHome(be, sl);
        if (f->slot_is_int & bit) {
            _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, v, v);
            if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                return -1;
            }
            continue;
        }
        if (f->slot_is_float & bit) {
            _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, v, v);
            if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                return -1;
            }
            continue;
        }
        if (f->slot_is_tagged_index & bit) {
            _PyJitRef ok = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_IsTaggedIndex, _PyJIT_REP_BOOL, v);
            if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                return -1;
            }
            continue;
        }
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(f, sl);
        int need_obj = ((f->slot_is_obj & bit) != 0) ||
                       (so != NULL && (so->exact_tp != NULL ||
                                       so->type_ver != 0 || so->shape != 0));
        if (need_obj) {
            if (mj_dom_guard_present_object(be, v, bail_bid) < 0) {
                return -1;
            }
            if (so != NULL && (so->exact_tp != NULL || so->type_ver != 0 || so->shape != 0)) {
                _PyJitRef obj = _PyMethodJit_BeEmitUnary(
                    be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
                _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
                    be, obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
                if (so->exact_tp != NULL) {
                    _PyJitRef want = _PyMethodJit_BeConst(
                        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)so->exact_tp);
                    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp, want);
                    if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                        return -1;
                    }
                }
                if (so->type_ver != 0) {
                    _PyJitRef tv = _PyMethodJit_BeLoadFieldCached(
                        be, tp, JIT_FIELD(Type_version), _PyJIT_REP_I64, -1);
                    _PyJitRef want = _PyMethodJit_BeConst(
                        be, _PyJIT_REP_I64, (int64_t)so->type_ver);
                    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tv, want);
                    if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                        return -1;
                    }
                }
                if (so->shape != 0) {
                    _PyJitRef bsize = _PyMethodJit_BeLoadFieldCached(
                        be, tp, JIT_FIELD(Type_basicsize), _PyJIT_REP_SIZE, -1);
                    _PyJitRef iv = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj, bsize);
                    _PyJitRef sh = _PyMethodJit_BeLoadFieldCached(
                        be, iv, JIT_FIELD(InlineValues_shape), _PyJIT_REP_I64, -1);
                    _PyJitRef want = _PyMethodJit_BeConst(
                        be, _PyJIT_REP_I64, (int64_t)so->shape);
                    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, sh, want);
                    if (_PyMethodJit_BeEmitGuard(be, ok, bail_bid) < 0) {
                        return -1;
                    }
                }
            }
        }
    }
    return 0;
}

/* Emit a cold external-entry guard adapter for a specialized Jump.Warm loop
 * header H: checks in_f[H] (exiting to interpreter on miss) and jumps to H.
 * Internal preheader/backedge jumps still target H directly with zero cost. */
int32_t
mj_dom_facts_before_ins(MJMethod *m, JitBlockId bid, const MJDomFacts *start_f,
                        uint32_t stop_k, uint64_t ro_slots, MJDomFacts *out_f)
{
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    if (stop_k > nins) {
        stop_k = nins;
    }
    MJDomBlockState st;
    mj_dom_init_home_srcs(&st);
    st.m = m;
    st.bid = bid;
    st.ir = ir;
    st.in_f = start_f;
    st.cur = *start_f;
    st.cur_init = (MJDomInitSet){0};
    st.use_init = 0;
    st.frame_departed = 0;
    st.ro_slots = ro_slots;
    st.epoch_slot_io = NULL;
    st.nepoch_checks = 0;
    st.in_slot_active = start_f->slot_is_int | start_f->slot_is_float |
                        start_f->slot_is_obj | start_f->slot_is_tagged_index |
                        start_f->slot_is_uncounted;
    for (uint8_t i = 0; i < start_f->nobj; i++) {
        if (start_f->obj[i].slot >= 0 && start_f->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            st.in_slot_active |= (1ULL << start_f->obj[i].slot);
        }
    }
    st.in_gchk = start_f->globals_checked;
    st.in_bchk = start_f->builtins_checked;
    st.in_gval = start_f->globals_valid_ok;
    st.in_bval = start_f->builtins_valid_ok;
    st.has_mutable_rtp = 0;
    st.has_dup_live = 0;
    st.has_attr_borrowed = 0;
    st.always_unc = start_f->slot_is_uncounted;
    st.always_int = start_f->slot_is_int;
    st.always_flt = start_f->slot_is_float;
    st.in_tpl_active = start_f->tpl_is_int | start_f->tpl_is_float | start_f->tpl_is_uncounted;

    _PyJitFactSet rf_stack[256];
    const void *rtp_stack[256];
    uint8_t runc_stack[256];
    uint8_t rfrom_stack[256];
    uint8_t rdup_stack[256];
    uint8_t rattr_stack[256];
    uint8_t rsk_stack[256];
    int16_t rslot_stack[256];
    uint16_t rgen_stack[256];
    int16_t rtpl_stack[256];
    uint16_t rtgen_stack[256];
    if (stop_k <= 256) {
        st.rf = rf_stack;
        st.rtp = rtp_stack;
        st.runc = runc_stack;
        st.rfrom_in = rfrom_stack;
        st.rdup_live = rdup_stack;
        st.rattr_borrowed = rattr_stack;
        st.rstatic_kind = rsk_stack;
        st.rslot = rslot_stack;
        st.rgen = rgen_stack;
        st.rtpl = rtpl_stack;
        st.rtgen = rtgen_stack;
    }
    else {
        st.rf = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(_PyJitFactSet));
        st.rtp = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(const void *));
        st.runc = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rfrom_in = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rdup_live = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rattr_borrowed = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rstatic_kind = _PyJitZone_Alloc(&m->zone, (size_t)stop_k);
        st.rslot = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(int16_t));
        st.rgen = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(uint16_t));
        st.rtpl = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(int16_t));
        st.rtgen = _PyJitZone_Alloc(&m->zone, (size_t)stop_k * sizeof(uint16_t));
        if (st.rf == NULL || st.rtp == NULL || st.runc == NULL ||
            st.rfrom_in == NULL || st.rdup_live == NULL ||
            st.rattr_borrowed == NULL || st.rstatic_kind == NULL ||
            st.rslot == NULL || st.rgen == NULL ||
            st.rtpl == NULL || st.rtgen == NULL) {
            *out_f = (MJDomFacts){0};
            return 0;
        }
    }

    int dummy_changed = 0;
    int dummy_used = 0;
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DOM_MAX_SLOTS;
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    for (uint32_t k = 0; k < stop_k; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        mj_dom_step_ins(m, &st, NULL, k, local_mask, 0, &dummy_changed, &dummy_used);
        if (ins->op == _PyJIT_OP_frame_SlotAddr ||
            (ins->op == _PyJIT_OP_obj_AddressAt &&
             ins->field == _PyJIT_FIELD_Frame_slots)) {
            /* Conservatively kill all slot facts if any pointer into
             * Frame.slots is formed before own.RetireFixed. */
            mj_dom_clear_slots_mask(&st.cur, ~0ULL);
            st.in_slot_active = 0;
            st.always_unc = 0;
        }
    }
    *out_f = st.cur;
    return 1;
}

#endif  /* _PY_JIT_SUPPORTED */
