/*
 * Borrowed reference-count elision and virtual-temp / dominator-tree RC
 * optimization for the Method JIT, invoked by pass.c.
 *
 * _PyMethodPass_ElideRc cancels intra- and cross-block borrowed own.Dup /
 * own.Close pairs and defers uncounted-guarded dups to cold guard fixups.
 * _PyMethodPass_Stage2Temps promotes temporary Frame.slots traffic into
 * dominator-region virtual temps and eliminates dead local moves.
 * _PyMethodPass_ElideRcPost removes remaining RC ops exposed by dom_opt
 * slot-type proofs and PEA/fwd_slots.
 *
 * Borrowed keepers, cold guard rematerializations, and observation barriers
 * are preserved across non-frame memory writes, and dominator-region passes
 * fail closed if liveness or dominance does not converge. IR ownership
 * balance checks live in verify.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_interpframe.h"
#include "jit_facts.h"              // _PyJIT_FACT_*
#include "jit_method.h"
#include "pycore_object.h"          // _Py_IsImmortal()
#include "jit_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

/* ---- Borrowed-RC elision & own.Dup/own.Close cancellation ---- */

typedef enum {
    MJ_FIXUP_INPLACE_DUP     = 0,   // Frame.slots[slot] already holds s; dup in place
    MJ_FIXUP_REMAT_SLOT      = 1,   // load Frame.slots[src_slot], dup, store slot
    MJ_FIXUP_REMAT_CONST     = 2,   // const(src_const), dup, store slot
    MJ_FIXUP_INPLACE_TPL_DUP = 3,   // Tpl[slot] already holds s; dup in place
} MJFixupKind;

typedef struct {
    uint16_t guard_idx;
    int16_t temp_slot;
    uint8_t kind;
    int16_t src_slot;
    int64_t src_const;
} MJGuardFixup;

typedef struct {
    MJGuardFixup items[MJ_MAX_GUARD_FIXUPS];
    int n;
} MJGuardFixupList;

int
_PyMethodOpt_OpWritesNonFrameMem(const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (_PyJitOp_MayRelease(ins->op)) {
        return 1;
    }
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return 0;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        return _PyJitOp_IsStore(ins->op);
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        return _PyJitOp_IsStore(ins->op) && ins->field != _PyJIT_FIELD_Frame_slots;
    }
    return (_PyJit_Ops[ins->op].effects & _PyJIT_EFFECT_writes) != 0;
}

static int
mj_slot_unwritten(const _PyJitIR *ir, int slot, uint32_t after_k, uint32_t end_k)
{
    for (uint32_t j = after_k + 1; j < end_k; j++) {
        const _PyJitIns *ins = &ir->ins[j];
        int s = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &s)) {
            if (s == slot) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots &&
            (ins->imm < 0 || ins->imm == slot))
        {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            /* C07: own.Close (including plain _PyJIT_CLOSE_NODRAIN) may
             * invoke a GIL-releasing C tp_dealloc, allowing another thread
             * holding a frame-locals proxy to mutate slot; only a proven
             * _PyJIT_CLOSE_SAFE_DEALLOC close (leaf builtin or refcnt >= 2)
             * is guaranteed not to release or run Python. */
            if (_PyJitClose_MayInvokeDealloc(ins)) {
                return 0;
            }
            continue;
        }
        if (_PyMethodEffects_InsMayWriteFrameSlots(ir, ins)) {
            return 0;
        }
        if (_PyJitOp_MayRelease(ins->op)) {
            return 0;
        }
    }
    return 1;
}

/* Verify that no store in [0, st_k) leaves temp_slot holding a non-zero value
 * (so dropping the store to temp_slot and its paired zero-clear is safe). */
static int
mj_slot_zero_before(const _PyJitIR *ir, int temp_slot, uint32_t st_k)
{
    int is_zero = 1;
    for (uint32_t k = 0; k < st_k; k++) {
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, &ir->ins[k], &sl) && sl == temp_slot) {
            _PyJitRef val = _PyJitIR_Operands(ir, &ir->ins[k])[1];
            is_zero = (val < ir->nins &&
                       ir->ins[val].op == _PyJIT_OP_trace_Const &&
                       ir->ins[val].imm == 0);
        }
    }
    return is_zero;
}

static int
mj_tpl_unwritten(const _PyJitIR *ir, int tpl_slot, uint32_t after_k, uint32_t end_k)
{
    for (uint32_t j = after_k + 1; j < end_k; j++) {
        const _PyJitIns *ins = &ir->ins[j];
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->imm == tpl_slot) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if (_PyJitClose_MayInvokeDealloc(ins)) {
                return 0;
            }
            continue;
        }
        if (_PyJitOp_MayRelease(ins->op)) {
            return 0;
        }
    }
    return 1;
}

/* Return 1 if SSA ref `r` was stored into a private template slot `ptl != temp_tpl`
 * before `dup_k` with no release between `r` and that store, and `ptl` remains
 * unwritten through `end_k` (keeping `r` alive after its original frame slot
 * was cleared by an inlined call's move into virtual-frame Tpl slots). */
static int
mj_ref_pinned_in_tpl(const _PyJitIR *ir, _PyJitRef r, uint32_t dup_k,
                     uint32_t end_k, int temp_tpl)
{
    for (uint32_t j = (uint32_t)r + 1; j < dup_k; j++) {
        const _PyJitIns *ins = &ir->ins[j];
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
            _PyJitIR_Operands(ir, ins)[0] == r &&
            ins->imm >= 0 && ins->imm < 64 && (int)ins->imm != temp_tpl)
        {
            if (mj_tpl_unwritten(ir, (int)ins->imm, j, end_k)) {
                return 1;
            }
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if (_PyJitClose_MayInvokeDealloc(ins)) {
                return 0;
            }
            continue;
        }
        if (_PyJitOp_MayRelease(ins->op)) {
            return 0;
        }
    }
    return 0;
}

static int
mj_source_holds_ex(const _PyJitIR *ir, _PyJitRef s, uint32_t dup_k, uint32_t end_k,
                   int temp_slot, int temp_tpl,
                   uint8_t *out_kind, int16_t *out_slot, int64_t *out_const)
{
    if (s >= ir->nins) {
        return 0;
    }
    const _PyJitIns *si = &ir->ins[s];
    if (si->op == _PyJIT_OP_trace_Const && si->rep == _PyJIT_REP_WORD) {
        for (uint32_t j = dup_k + 1; j < end_k; j++) {
            const _PyJitIns *ji = &ir->ins[j];
            if (ji->op == _PyJIT_OP_own_Close) {
                if (_PyJitClose_MayInvokeDealloc(ji)) {
                    return 0;
                }
                continue;
            }
            if (_PyJitOp_MayRelease(ji->op)) {
                return 0;
            }
        }
        *out_kind = MJ_FIXUP_REMAT_CONST;
        *out_slot = -1;
        *out_const = si->imm;
        return 1;
    }
    int src_slot = -1;
    if (mj_is_cur_frame_slot_load(ir, si, &src_slot)) {
        if (src_slot == temp_slot ||
            !mj_slot_unwritten(ir, src_slot, (uint32_t)s, end_k)) {
            return 0;
        }
        *out_kind = MJ_FIXUP_REMAT_SLOT;
        *out_slot = (int16_t)src_slot;
        *out_const = 0;
        return 1;
    }
    if (si->op == _PyJIT_OP_trace_TplLoad && si->rep == _PyJIT_REP_WORD &&
        si->imm >= 0 && si->imm < 64)
    {
        int tl = (int)si->imm;
        if (tl == temp_tpl || !mj_tpl_unwritten(ir, tl, (uint32_t)s, end_k)) {
            return 0;
        }
        *out_kind = MJ_FIXUP_INPLACE_DUP;
        *out_slot = -1;
        *out_const = 0;
        return 1;
    }
    /* Owned heap field load (or bounded chain of owned field loads rooted in
     * an unmodified frame or template slot) or mem.Load64: safe when no
     * non-frame memory write or release occurs from the earliest loaded link
     * through end_k. */
    if ((si->op == _PyJIT_OP_obj_LoadField &&
         si->field < _PyJIT_FIELD_COUNT &&
         si->field != _PyJIT_FIELD_Frame_slots &&
         _PyJit_Fields[si->field].owned) ||
        si->op == _PyJIT_OP_mem_Load64) {
        uint32_t min_base = (uint32_t)s;
        if (si->op == _PyJIT_OP_obj_LoadField && si->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, si)[0];
            for (int depth = 0; depth < 8 && base < ir->nins; depth++) {
                const _PyJitIns *bi = &ir->ins[base];
                if (bi->op == _PyJIT_OP_obj_AddressAt && bi->nargs >= 1) {
                    base = _PyJitIR_Operands(ir, bi)[0];
                }
                else if ((bi->op == _PyJIT_OP_val_AsObject ||
                          bi->op == _PyJIT_OP_own_Dup) && bi->nargs == 1) {
                    base = _PyJitIR_Operands(ir, bi)[0];
                }
                else if (bi->op == _PyJIT_OP_obj_LoadField && bi->nargs >= 1 &&
                         bi->field < _PyJIT_FIELD_COUNT &&
                         bi->field != _PyJIT_FIELD_Frame_slots &&
                         _PyJit_Fields[bi->field].owned)
                {
                    if ((uint32_t)base < min_base) {
                        min_base = (uint32_t)base;
                    }
                    base = _PyJitIR_Operands(ir, bi)[0];
                }
                else {
                    break;
                }
            }
            if (base >= ir->nins) {
                return 0;
            }
            int obj_slot = -1;
            const _PyJitIns *ri = &ir->ins[base];
            if (mj_is_cur_frame_slot_load(ir, ri, &obj_slot)) {
                int slot_ok = (obj_slot != temp_slot &&
                               mj_slot_unwritten(ir, obj_slot, (uint32_t)base, end_k));
                if (!slot_ok &&
                    !mj_ref_pinned_in_tpl(ir, base, dup_k, end_k, temp_tpl))
                {
                    return 0;
                }
            }
            else if (ri->op == _PyJIT_OP_trace_TplLoad &&
                     ri->rep == _PyJIT_REP_WORD &&
                     ri->imm >= 0 && ri->imm < 64)
            {
                int tl = (int)ri->imm;
                if (tl == temp_tpl ||
                    !mj_tpl_unwritten(ir, tl, (uint32_t)base, end_k)) {
                    return 0;
                }
            }
            else {
                return 0;
            }
        }
        for (uint32_t j = min_base + 1; j < end_k; j++) {
            if (_PyMethodOpt_OpWritesNonFrameMem(&ir->ins[j])) {
                return 0;
            }
        }
        *out_kind = MJ_FIXUP_INPLACE_DUP;
        *out_slot = -1;
        *out_const = 0;
        return 1;
    }
    return 0;
}

static int
mj_source_holds(const _PyJitIR *ir, _PyJitRef s, uint32_t dup_k, uint32_t end_k,
                int temp_slot, uint8_t *out_kind, int16_t *out_slot,
                int64_t *out_const)
{
    return mj_source_holds_ex(ir, s, dup_k, end_k, temp_slot, -1,
                              out_kind, out_slot, out_const);
}

static int
mj_elide_block_uncounted(MJBlock *b, const _PyJitFacts *facts)
{
    _PyJitIR *ir = b->ir;
    int changed = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (_PyJitFacts_Uncounted(facts, v, k)) {
                mj_replace_ref(b, (_PyJitRef)k, v);
                mj_erase_ins(ir, k);
                changed = 1;
            }
        }
        else if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (_PyJitFacts_Uncounted(facts, v, k)) {
                mj_erase_ins(ir, k);
                changed = 1;
            }
        }
    }
    return changed;
}

static int
mj_fixup_add(MJGuardFixupList *fl, uint16_t guard_idx, int16_t temp_slot,
             uint8_t kind, int16_t src_slot, int64_t src_const)
{
    int is_tpl = (kind == MJ_FIXUP_INPLACE_TPL_DUP);
    for (int i = 0; i < fl->n; i++) {
        if (fl->items[i].guard_idx == guard_idx &&
            fl->items[i].temp_slot == temp_slot &&
            (fl->items[i].kind == MJ_FIXUP_INPLACE_TPL_DUP) == is_tpl)
        {
            return 1;
        }
    }
    if (fl->n >= MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    fl->items[fl->n++] = (MJGuardFixup){
        .guard_idx = guard_idx,
        .temp_slot = temp_slot,
        .kind = kind,
        .src_slot = src_slot,
        .src_const = src_const,
    };
    return 1;
}

static int
mj_collect_guards_in_range(const _PyJitIR *ir, uint32_t lo_excl, uint32_t hi_incl,
                           uint16_t *out_g, int max_g)
{
    int ng = 0;
    for (uint32_t k = lo_excl + 1; k <= hi_incl && k < ir->nins; k++) {
        if (ir->ins[k].snap != _PyJIT_NO_SNAP) {
            if (ng >= max_g) {
                return -1;
            }
            out_g[ng++] = ir->ins[k].snap;
        }
    }
    return ng;
}

static int
mj_apply_guard_fixups(MJMethod *m, uint32_t bi, const MJGuardFixupList *fl)
{
    if (fl->n == 0) {
        return 0;
    }
    uint8_t handled[MJ_MAX_BLOCK_GUARDS] = {0};
    for (int i = 0; i < fl->n; i++) {
        uint16_t g = fl->items[i].guard_idx;
        if (g >= MJ_MAX_BLOCK_GUARDS || handled[g]) {
            continue;
        }
        int32_t orig_tgt = m->blocks[bi].guard_targets[g];
        /* Collect all fixups for guard g */
        MJGuardFixup gfix[MJ_MAX_GUARD_FIXUPS];
        static_assert(Py_ARRAY_LENGTH(gfix) == MJ_MAX_GUARD_FIXUPS,
                      "gfix must hold all MJ_MAX_GUARD_FIXUPS fixups");
        int ngfix = 0;
        for (int j = i; j < fl->n; j++) {
            if (fl->items[j].guard_idx == g) {
                assert(ngfix < MJ_MAX_GUARD_FIXUPS);
                gfix[ngfix++] = fl->items[j];
            }
        }
        /* Create one cold fixup block and share it across any other guard in
         * block bi with the exact same orig_tgt and fixup sequence. */
        int32_t fix_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (fix_bid < 0) {
            return -1;
        }
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, fix_bid, 0, MJ_FRAME_LIVE, NULL);
        for (int fi = 0; fi < ngfix; fi++) {
            const MJGuardFixup *fx = &gfix[fi];
            if (fx->kind == MJ_FIXUP_INPLACE_TPL_DUP) {
                _PyJitRef v = _PyMethodJit_BeLoadTpl(
                    &fbe, (uint16_t)fx->temp_slot, _PyJIT_REP_WORD);
                _PyJitRef d = _PyMethodJit_BeDup(&fbe, v);
                _PyMethodJit_BeStoreTpl(&fbe, (uint16_t)fx->temp_slot, d);
                continue;
            }
            _PyJitRef v;
            if (fx->kind == MJ_FIXUP_REMAT_SLOT) {
                v = _PyMethodJit_BeLoadHome(&fbe, fx->src_slot);
            }
            else if (fx->kind == MJ_FIXUP_REMAT_CONST) {
                v = _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, fx->src_const);
            }
            else {
                v = _PyMethodJit_BeLoadHome(&fbe, fx->temp_slot);
            }
            _PyJitRef d = _PyMethodJit_BeDup(&fbe, v);
            _PyMethodJit_BeStoreHome(&fbe, fx->temp_slot, d);
        }
        _PyMethodOpt_BlockSetTermJump(m, fix_bid, orig_tgt);
        if (m->failed) {
            return -1;
        }
        m->blocks[bi].guard_targets[g] = fix_bid;
        handled[g] = 1;

        /* Share fix_bid with other guards in bi having identical (orig_tgt, gfix) */
        for (int oi = i + 1; oi < fl->n; oi++) {
            uint16_t og = fl->items[oi].guard_idx;
            if (og >= MJ_MAX_BLOCK_GUARDS || handled[og] ||
                m->blocks[bi].guard_targets[og] != orig_tgt) {
                continue;
            }
            int cnt = 0;
            int same = 1;
            for (int oj = 0; oj < fl->n; oj++) {
                if (fl->items[oj].guard_idx != og) {
                    continue;
                }
                if (cnt >= ngfix ||
                    fl->items[oj].temp_slot != gfix[cnt].temp_slot ||
                    fl->items[oj].kind != gfix[cnt].kind ||
                    fl->items[oj].src_slot != gfix[cnt].src_slot ||
                    fl->items[oj].src_const != gfix[cnt].src_const) {
                    same = 0;
                    break;
                }
                cnt++;
            }
            if (same && cnt == ngfix) {
                m->blocks[bi].guard_targets[og] = fix_bid;
                handled[og] = 1;
            }
        }
    }
    return 0;
}

static int
mj_cases_term_borrows_ref(const MJBlock *b, _PyJitRef ref)
{
    if (b->term != MJ_TERM_CASES) {
        return 0;
    }
    if (b->u.cases.call_out_slot == ref) {
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[b->u.cases.call_op];
    for (int i = 0; i < b->u.cases.call_nargs; i++) {
        if (b->u.cases.call_args[i] == ref && (info->spends & (1u << i))) {
            return 0;
        }
    }
    return 1;
}

static int
mj_dup_uses_borrowing(const MJBlock *b, _PyJitRef ref, uint32_t limit_k,
                      int32_t allow_store_k, int32_t allow_close_k,
                      int allow_cases_term)
{
    const _PyJitIR *ir = b->ir;
    if (mj_ref_used_by_term(b, ref) &&
        !(allow_cases_term && mj_cases_term_borrows_ref(b, ref))) {
        return 0;
    }
    for (uint32_t k = (uint32_t)ref + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->keeper == ref && k >= limit_k) {
            return 0;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] != ref) {
                continue;
            }
            if ((int32_t)k == allow_store_k || (int32_t)k == allow_close_k) {
                continue;
            }
            if (k >= limit_k) {
                return 0;
            }
            if (_PyJitIR_Spends(ir, k, i) || _PyJitOp_IsStore(ins->op) ||
                _PyJitOp_IsTplSlot(ins->op) || ins->op == _PyJIT_OP_own_Dup ||
                ins->op == _PyJIT_OP_own_Close) {
                return 0;
            }
        }
    }
    return 1;
}

/* Check whether temp slot t is stored from dup_k at st_k, then retired
 * (cleared to 0 at clr_k + closed at close_k) later in the same block. */
static int
mj_try_cancel_intra_dup(MJBlock *b, uint32_t dup_k, int nfixed,
                        const _PyJitFacts *facts, MJGuardFixupList *fl)
{
    _PyJitIR *ir = b->ir;
    _PyJitRef s = _PyJitIR_Operands(ir, &ir->ins[dup_k])[0];
    if (s >= dup_k || ir->ins[s].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    /* Unwrap own.Dup chains so replacing dup_k never reuses an owned SSA
     * temporary (which would violate single-consume SSA ownership). */
    while (ir->ins[s].op == _PyJIT_OP_own_Dup && ir->ins[s].nargs == 1) {
        _PyJitRef inner = _PyJitIR_Operands(ir, &ir->ins[s])[0];
        if (inner >= s) {
            return 0;
        }
        s = inner;
    }
    if (ir->ins[s].own == _PyJIT_OWN_OWNED || ir->ins[s].rep != _PyJIT_REP_WORD) {
        return 0;
    }

    /* Case 1: direct own.Dup(s) ... own.Close(dup_k) with no store/guard */
    int32_t st_k = -1;
    int temp_slot = -1;
    int32_t direct_close_k = -1;
    for (uint32_t k = dup_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] != (_PyJitRef)dup_k) {
                continue;
            }
            int slot = -1;
            if (ins->op == _PyJIT_OP_own_Close && i == 0 && direct_close_k < 0) {
                direct_close_k = (int32_t)k;
            }
            else if (i == 1 && mj_is_cur_frame_slot_store(ir, ins, &slot) &&
                     slot >= nfixed && st_k < 0) {
                st_k = (int32_t)k;
                temp_slot = slot;
            }
        }
    }

    if (st_k < 0 && direct_close_k >= 0) {
        uint8_t rkind = 0;
        int16_t rslot = -1;
        int64_t rconst = 0;
        uint16_t guards[8];
        if (mj_collect_guards_in_range(ir, dup_k, (uint32_t)direct_close_k, guards, 8) == 0 &&
            mj_dup_uses_borrowing(b, (_PyJitRef)dup_k, (uint32_t)direct_close_k,
                                  -1, direct_close_k, 0) &&
            mj_source_holds(ir, s, dup_k, (uint32_t)direct_close_k, -1,
                            &rkind, &rslot, &rconst)) {
            mj_replace_ref(b, (_PyJitRef)dup_k, s);
            mj_erase_ins(ir, dup_k);
            mj_erase_ins(ir, (uint32_t)direct_close_k);
            return 1;
        }
        return 0;
    }

    if (st_k < 0 || temp_slot < nfixed) {
        return 0;
    }
    /* No guard between dup_k and st_k */
    uint16_t pre_g[4];
    if (mj_collect_guards_in_range(ir, dup_k, (uint32_t)st_k, pre_g, 4) != 0) {
        return 0;
    }

    /* Case 2: uncounted-guarded temp dup (e.g. GetAttr -> Dup -> Store #t -> Guard ExactBool/BothInlineInt).
     * Defer own.Dup to cold guard fixups in (st_k .. u_from - 1]; hot path stores s directly! */
    uint32_t u_from = (facts != NULL && !b->is_cold)
        ? _PyJitFacts_UncountedFrom(facts, (_PyJitRef)dup_k) : UINT32_MAX;
    if (u_from > (uint32_t)st_k + 1 && u_from <= ir->nins) {
        uint32_t u_guard = u_from - 1;
        uint8_t rkind = 0;
        int16_t rslot = -1;
        int64_t rconst = 0;
        int ok = mj_source_holds(ir, s, dup_k, u_guard, temp_slot, &rkind, &rslot, &rconst);
        for (uint32_t k = (uint32_t)st_k + 1; ok && k < u_from; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl == temp_slot || _PyJitIR_Operands(ir, ins)[1] == (_PyJitRef)dup_k) {
                    ok = 0;
                }
            }
            else if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                if (sl == temp_slot) {
                    ok = 0;
                }
            }
            else if (mj_ins_may_read_frame_slots(ir, ins) || _PyJitOp_MayRelease(ins->op)) {
                ok = 0;
            }
            else {
                if (ins->keeper == (_PyJitRef)dup_k) {
                    ok = 0;
                }
                const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
                for (int ai = 0; ai < ins->nargs; ai++) {
                    if (args[ai] == (_PyJitRef)dup_k &&
                        (_PyJitIR_Spends(ir, k, ai) || _PyJitOp_IsStore(ins->op) ||
                         _PyJitOp_IsTplSlot(ins->op))) {
                        ok = 0;
                    }
                }
            }
        }
        uint16_t guards[MJ_MAX_GUARD_FIXUPS];
        int ng = ok ? mj_collect_guards_in_range(ir, (uint32_t)st_k, u_guard, guards, MJ_MAX_GUARD_FIXUPS) : -1;
        if (ok && ng >= 0 && fl->n + ng <= MJ_MAX_GUARD_FIXUPS) {
            for (int gi = 0; gi < ng; gi++) {
                mj_fixup_add(fl, guards[gi], (int16_t)temp_slot,
                             MJ_FIXUP_INPLACE_DUP, -1, 0);
            }
            mj_replace_ref(b, (_PyJitRef)dup_k, s);
            mj_erase_ins(ir, dup_k);
            return 1;
        }
    }

    /* Case 3: temp-slot intra-block dup -> store #t -> ... -> load #t +
     * clear/overwrite #t + close (supports both zero-clear and non-zero
     * overwrites such as chained subscript/attribute accesses). */
    int32_t clr_k = -1, ld_k = -1, close_k = -1, first_other_close = -1;
    int is_zero_clear = 0;
    for (uint32_t k = (uint32_t)st_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl == temp_slot) {
                if (ld_k >= 0 || clr_k >= 0) {
                    return 0;
                }
                ld_k = (int32_t)k;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl == temp_slot) {
                _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
                if (clr_k < 0 && val < ir->nins &&
                    val != (_PyJitRef)dup_k &&
                    (ld_k < 0 || val != (_PyJitRef)ld_k))
                {
                    clr_k = (int32_t)k;
                    is_zero_clear = (ir->ins[val].op == _PyJIT_OP_trace_Const &&
                                     ir->ins[val].imm == 0);
                }
                else {
                    return 0;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if ((v == (_PyJitRef)dup_k || (ld_k >= 0 && v == (_PyJitRef)ld_k)) &&
                clr_k >= 0) {
                close_k = (int32_t)k;
                break;
            }
            if (clr_k >= 0) {
                if (first_other_close < 0) {
                    first_other_close = (int32_t)k;
                }
                continue;
            }
            return 0;
        }
        if (mj_ins_may_read_frame_slots(ir, ins) || _PyJitOp_MayRelease(ins->op)) {
            return 0;
        }
    }
    if (clr_k < 0 || close_k < 0) {
        return 0;
    }
    uint32_t hold_end = (first_other_close >= 0)
        ? (uint32_t)first_other_close : (uint32_t)close_k;
    uint8_t rkind = 0;
    int16_t rslot = -1;
    int64_t rconst = 0;
    if (!mj_source_holds(ir, s, dup_k, hold_end, temp_slot, &rkind, &rslot, &rconst)) {
        return 0;
    }
    if (!mj_dup_uses_borrowing(b, (_PyJitRef)dup_k, hold_end, st_k, close_k, 0)) {
        return 0;
    }
    if (ld_k >= 0 &&
        !mj_dup_uses_borrowing(b, (_PyJitRef)ld_k, hold_end, -1, close_k, 0)) {
        return 0;
    }
    uint16_t guards[MJ_MAX_GUARD_FIXUPS];
    int ng = mj_collect_guards_in_range(ir, (uint32_t)st_k, (uint32_t)clr_k, guards, MJ_MAX_GUARD_FIXUPS);
    if (ng < 0 || (ng > 0 && b->is_cold) || fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    if (first_other_close >= 0) {
        /* Reject guards between clr_k and close_k when skipping other closes. */
        uint16_t post_g[4];
        if (mj_collect_guards_in_range(ir, (uint32_t)clr_k, (uint32_t)close_k, post_g, 4) != 0) {
            return 0;
        }
    }
    int can_drop_store = (ng == 0 || rkind != MJ_FIXUP_INPLACE_DUP) &&
                         mj_slot_zero_before(ir, temp_slot, (uint32_t)st_k);
    if (first_other_close >= 0 && !can_drop_store) {
        return 0;
    }
    for (int gi = 0; gi < ng; gi++) {
        uint8_t fk = can_drop_store ? rkind : MJ_FIXUP_INPLACE_DUP;
        mj_fixup_add(fl, guards[gi], (int16_t)temp_slot, fk, rslot, rconst);
    }
    if (ld_k >= 0) {
        mj_replace_ref(b, (_PyJitRef)ld_k, s);
        mj_erase_ins(ir, (uint32_t)ld_k);
    }
    mj_replace_ref(b, (_PyJitRef)dup_k, s);
    mj_erase_ins(ir, dup_k);
    mj_erase_ins(ir, (uint32_t)close_k);
    if (can_drop_store) {
        mj_erase_ins(ir, (uint32_t)st_k);
        if (is_zero_clear) {
            mj_erase_ins(ir, (uint32_t)clr_k);
        }
    }
    return 1;
}

/* Convert an intra-block template-slot copy+overwrite into a direct ownership
 * transfer with cold guard reconstruction:
 *   ld = trace.TplLoad #src_tpl
 *   d  = own.Dup ld
 *   trace.TplStore d #dst_tpl        (dst_tpl != src_tpl, untouched until close)
 *   ... (guards -> cold fixups dup #src_tpl in place; other closes allowed
 *        because private Tpl slots are unobservable and dst_tpl keeps the
 *        transferred owner alive) ...
 *   trace.TplStore new_val #src_tpl
 *   own.Close ld (or close-only old_ld = TplLoad #src_tpl)
 * Because dst_tpl holds a live owner across the original close of src_tpl,
 * finalizer ordering is preserved identically. */
static int
mj_try_cancel_tpl_transfer(MJBlock *b, uint32_t dup_k, MJGuardFixupList *fl)
{
    if (b->is_cold) {
        return 0;
    }
    _PyJitIR *ir = b->ir;
    _PyJitRef ld_k = _PyJitIR_Operands(ir, &ir->ins[dup_k])[0];
    if (ld_k >= dup_k ||
        ir->ins[ld_k].op != _PyJIT_OP_trace_TplLoad ||
        ir->ins[ld_k].rep != _PyJIT_REP_WORD ||
        ir->ins[ld_k].own != _PyJIT_OWN_NONE ||
        ir->ins[ld_k].imm < 0 || ir->ins[ld_k].imm >= 64)
    {
        return 0;
    }
    int src_tpl = (int)ir->ins[ld_k].imm;

    /* No guard, overwrite of src_tpl, or close of ld_k between ld_k and dup_k. */
    for (uint32_t k = (uint32_t)ld_k + 1; k < dup_k; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->imm == src_tpl) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1 &&
            _PyJitIR_Operands(ir, ins)[0] == ld_k)
        {
            return 0;
        }
    }

    /* Find unique consuming trace.TplStore(dup_k, #dst_tpl) with no prior guard
     * or release. */
    int32_t dst_st_k = -1;
    int dst_tpl = -1;
    for (uint32_t k = dup_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
            _PyJitIR_Operands(ir, ins)[0] == (_PyJitRef)dup_k)
        {
            if (ins->imm < 0 || ins->imm >= 64 || (int)ins->imm == src_tpl) {
                return 0;
            }
            dst_st_k = (int32_t)k;
            dst_tpl = (int)ins->imm;
            break;
        }
        if (ins->snap != _PyJIT_NO_SNAP || ins->op == _PyJIT_OP_own_Close ||
            _PyJitOp_MayRelease(ins->op) ||
            (ins->op == _PyJIT_OP_trace_TplStore && ins->imm == src_tpl))
        {
            return 0;
        }
    }
    if (dst_st_k < 0) {
        return 0;
    }

    /* Scan (dst_st_k .. nins) for overwrite of src_tpl and matching close. */
    int32_t ovw_k = -1;
    int32_t old_k = -1;
    int32_t close_k = -1;
    for (uint32_t k = (uint32_t)dst_st_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1) {
            if (ins->imm == dst_tpl) {
                return 0;
            }
            if (ins->imm == src_tpl) {
                _PyJitRef nv = _PyJitIR_Operands(ir, ins)[0];
                if (ovw_k >= 0 || nv == ld_k || nv == (_PyJitRef)dup_k ||
                    (old_k >= 0 && nv == (_PyJitRef)old_k))
                {
                    return 0;
                }
                ovw_k = (int32_t)k;
                continue;
            }
        }
        if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == src_tpl) {
            if (ovw_k >= 0 || old_k >= 0) {
                return 0;
            }
            old_k = (int32_t)k;
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (v == ld_k || (old_k >= 0 && v == (_PyJitRef)old_k)) {
                if (ovw_k < 0) {
                    return 0;
                }
                close_k = (int32_t)k;
                break;
            }
            continue;
        }
        if (ovw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
    }
    if (ovw_k < 0 || close_k < 0) {
        return 0;
    }

    /* All uses of dup_k other than dst_st_k must be borrowing before ovw_k. */
    if (!mj_dup_uses_borrowing(b, (_PyJitRef)dup_k, (uint32_t)ovw_k,
                               dst_st_k, -1, 0))
    {
        return 0;
    }
    /* ld_k must not be used after ovw_k (except close_k) or in terminator,
     * and old_k (if present) must only be used by close_k. */
    if (mj_ref_used_by_term(b, ld_k) ||
        (old_k >= 0 && mj_ref_used_by_term(b, (_PyJitRef)old_k)))
    {
        return 0;
    }
    for (uint32_t k = (uint32_t)ld_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->keeper == ld_k && k >= (uint32_t)ovw_k) {
            return 0;
        }
        if (old_k >= 0 && ins->keeper == (_PyJitRef)old_k) {
            return 0;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int ai = 0; ai < ins->nargs; ai++) {
            if (args[ai] == ld_k) {
                if (k == dup_k || (int32_t)k == close_k) {
                    continue;
                }
                if (k >= (uint32_t)ovw_k || _PyJitIR_Spends(ir, k, ai) ||
                    _PyJitOp_IsStore(ins->op) || _PyJitOp_IsTplSlot(ins->op) ||
                    ins->op == _PyJIT_OP_own_Dup || ins->op == _PyJIT_OP_own_Close)
                {
                    return 0;
                }
            }
            if (old_k >= 0 && args[ai] == (_PyJitRef)old_k &&
                (int32_t)k != close_k)
            {
                return 0;
            }
        }
    }

    uint16_t guards[MJ_MAX_GUARD_FIXUPS];
    int ng = mj_collect_guards_in_range(ir, (uint32_t)dst_st_k, (uint32_t)ovw_k,
                                        guards, MJ_MAX_GUARD_FIXUPS);
    if (ng < 0 || fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    for (int gi = 0; gi < ng; gi++) {
        mj_fixup_add(fl, guards[gi], (int16_t)src_tpl,
                     MJ_FIXUP_INPLACE_TPL_DUP, -1, 0);
    }
    mj_replace_ref(b, (_PyJitRef)dup_k, ld_k);
    mj_erase_ins(ir, dup_k);
    mj_erase_ins(ir, (uint32_t)close_k);
    if (old_k >= 0) {
        mj_erase_ins(ir, (uint32_t)old_k);
    }
    return 1;
}

/* Cancel an intra-block borrowed own.Dup stored into a private template slot
 * `Tpl[tl]` and overwritten later in the same block, either with a matching
 * own.Close or after an intervening guard proves the value uncounted.  Any
 * guard between st_k and clr_k where the value is not yet proven uncounted
 * receives an MJ_FIXUP_INPLACE_TPL_DUP cold trampoline. */
static int
mj_try_cancel_tpl_temp_dup(MJBlock *b, uint32_t dup_k,
                           const _PyJitFacts *facts, MJGuardFixupList *fl)
{
    if (b->is_cold) {
        return 0;
    }
    _PyJitIR *ir = b->ir;
    _PyJitRef s = _PyJitIR_Operands(ir, &ir->ins[dup_k])[0];
    while (s < dup_k && ir->ins[s].op == _PyJIT_OP_own_Dup &&
           ir->ins[s].nargs == 1)
    {
        s = _PyJitIR_Operands(ir, &ir->ins[s])[0];
    }
    if (s >= dup_k || ir->ins[s].rep != _PyJIT_REP_WORD ||
        ir->ins[s].own != _PyJIT_OWN_NONE)
    {
        return 0;
    }

    int32_t st_k = -1;
    int tl = -1;
    for (uint32_t k = dup_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
            _PyJitIR_Operands(ir, ins)[0] == (_PyJitRef)dup_k &&
            ins->imm >= 0 && ins->imm < 64)
        {
            st_k = (int32_t)k;
            tl = (int)ins->imm;
            break;
        }
        if (ins->snap != _PyJIT_NO_SNAP || ins->op == _PyJIT_OP_own_Close ||
            _PyJitOp_MayRelease(ins->op))
        {
            return 0;
        }
    }
    if (st_k < 0) {
        return 0;
    }

    int32_t clr_k = -1;
    int32_t close_k = -1;
    int32_t ld_k = -1;
    for (uint32_t k = (uint32_t)st_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (clr_k < 0) {
            if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == tl) {
                if (ld_k >= 0) {
                    return 0;
                }
                ld_k = (int32_t)k;
                continue;
            }
            if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
                ins->imm == tl)
            {
                if (_PyJitIR_Operands(ir, ins)[0] == (_PyJitRef)dup_k) {
                    return 0;
                }
                clr_k = (int32_t)k;
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close || _PyJitOp_MayRelease(ins->op)) {
                return 0;
            }
        }
        else {
            if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
                _PyJitRef cv = _PyJitIR_Operands(ir, ins)[0];
                if (cv == (_PyJitRef)dup_k ||
                    (ld_k >= 0 && cv == (_PyJitRef)ld_k))
                {
                    close_k = (int32_t)k;
                    break;
                }
            }
            if (ins->snap != _PyJIT_NO_SNAP ||
                (ins->op == _PyJIT_OP_trace_TplStore && ins->imm == tl))
            {
                break;
            }
        }
    }
    if (clr_k < 0) {
        return 0;
    }
    if (close_k < 0) {
        if (facts == NULL ||
            !_PyJitFacts_Uncounted(facts, (_PyJitRef)dup_k, (uint32_t)clr_k))
        {
            return 0;
        }
    }

    uint32_t hold_end = (close_k >= 0) ? (uint32_t)close_k : (uint32_t)clr_k;
    uint8_t rkind = 0;
    int16_t rslot = -1;
    int64_t rconst = 0;
    if (!mj_source_holds_ex(ir, s, dup_k, hold_end, -1, tl,
                            &rkind, &rslot, &rconst))
    {
        return 0;
    }
    if (!mj_dup_uses_borrowing(b, (_PyJitRef)dup_k, hold_end, st_k, close_k, 0)) {
        return 0;
    }
    if (ld_k >= 0 &&
        !mj_dup_uses_borrowing(b, (_PyJitRef)ld_k, hold_end, -1, close_k, 0))
    {
        return 0;
    }

    uint16_t need_g[MJ_MAX_GUARD_FIXUPS];
    int ng = 0;
    for (uint32_t k = (uint32_t)st_k + 1; k <= (uint32_t)clr_k; k++) {
        if (ir->ins[k].snap == _PyJIT_NO_SNAP) {
            continue;
        }
        if (facts != NULL && _PyJitFacts_Uncounted(facts, (_PyJitRef)dup_k, k)) {
            continue;
        }
        if (ng >= MJ_MAX_GUARD_FIXUPS) {
            return 0;
        }
        need_g[ng++] = ir->ins[k].snap;
    }
    if (fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    for (int gi = 0; gi < ng; gi++) {
        mj_fixup_add(fl, need_g[gi], (int16_t)tl,
                     MJ_FIXUP_INPLACE_TPL_DUP, -1, 0);
    }
    if (ld_k >= 0) {
        mj_replace_ref(b, (_PyJitRef)ld_k, s);
        mj_erase_ins(ir, (uint32_t)ld_k);
    }
    mj_replace_ref(b, (_PyJitRef)dup_k, s);
    mj_erase_ins(ir, dup_k);
    if (close_k >= 0) {
        mj_erase_ins(ir, (uint32_t)close_k);
    }
    return 1;
}

typedef struct {
    int32_t ld_k;
    int32_t clr_k;
    int32_t close_k;
    uint8_t skipped_other_close;
} MJSuccRetire;

/* Find an immediate prefix retire of temp_slot in successor block sb:
 * ld = LoadField(Frame.slots, temp_slot); InitField(Frame.slots, temp_slot, 0);
 * own.Close(ld) with no prior guard or release (unrelated own.Close ops after
 * temp_slot is already loaded and cleared to 0 are skipped when caller drops
 * the store to temp_slot). */
static int
mj_find_succ_prefix_retire(const MJBlock *sb, int temp_slot, MJSuccRetire *out)
{
    const _PyJitIR *ir = sb->ir;
    int32_t ld_k = -1, clr_k = -1, close_k = -1;
    uint8_t skipped_other = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (_PyJitOp_IsBlockPrelude(ins->op)) {
            continue;
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl == temp_slot) {
                if (ld_k >= 0 || clr_k >= 0) {
                    return 0;
                }
                ld_k = (int32_t)k;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            int is_zero = (val < ir->nins && ir->ins[val].op == _PyJIT_OP_trace_Const &&
                           ir->ins[val].imm == 0);
            if (!is_zero) {
                return 0;
            }
            if (sl == temp_slot) {
                if (clr_k >= 0) {
                    return 0;
                }
                clr_k = (int32_t)k;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (ld_k >= 0 && clr_k >= 0 && v == (_PyJitRef)ld_k) {
                close_k = (int32_t)k;
                break;
            }
            if (ld_k >= 0 && clr_k >= 0) {
                skipped_other = 1;
                continue;
            }
            return 0;
        }
        return 0;
    }
    if (ld_k < 0 || clr_k < 0 || close_k < 0) {
        return 0;
    }
    if (!mj_dup_uses_borrowing(sb, (_PyJitRef)ld_k, (uint32_t)close_k, -1, close_k, 0)) {
        return 0;
    }
    /* Ensure ld_k has zero other uses (only close_k) */
    for (uint32_t k = (uint32_t)ld_k + 1; k < ir->nins; k++) {
        if ((int32_t)k == close_k) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->keeper == (_PyJitRef)ld_k) {
            return 0;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] == (_PyJitRef)ld_k) {
                return 0;
            }
        }
    }
    *out = (MJSuccRetire){ld_k, clr_k, close_k, skipped_other};
    return 1;
}

static int
mj_const_pinned_by_code(PyCodeObject *code, int64_t imm)
{
    PyValueBorrow v = {(uintptr_t)imm};
    if (!PyValue_IsObject(v) || !_PyValue_PointerOwnsCount(v)) {
        return 1;
    }
    if (code == NULL || code->co_consts == NULL || !PyTuple_CheckExact(code->co_consts)) {
        return 0;
    }
    Py_ssize_t n = PyTuple_GET_SIZE(code->co_consts);
    for (Py_ssize_t i = 0; i < n; i++) {
        if ((int64_t)_PyValue_Word(PyTuple_GET_VALUE(code->co_consts, i)) == imm) {
            return 1;
        }
    }
    return 0;
}

static int
mj_elide_cross_block_retires(MJMethod *m, uint32_t bi, int nfixed,
                             const uint32_t *pred_count, MJGuardFixupList *fl)
{
    MJBlock *p = &m->blocks[bi];
    if (p->is_cold || p->ir->nins == 0) {
        return 0;
    }
    int32_t succs[MJ_MAX_CASES];
    int nsucc = 0;
    int is_cases = 0;
    int cases_may_release = 0;
    if (p->term == MJ_TERM_JUMP && p->succ[0] >= 0) {
        succs[nsucc++] = p->succ[0];
    }
    else if (p->term == MJ_TERM_BRANCH && p->succ[0] >= 0 && p->succ[1] >= 0 &&
             p->succ[0] != p->succ[1]) {
        succs[nsucc++] = p->succ[0];
        succs[nsucc++] = p->succ[1];
    }
    else if (p->term == MJ_TERM_CASES && p->u.cases.ncases >= 1 &&
             p->u.cases.ncases <= MJ_MAX_CASES) {
        is_cases = 1;
        const _PyJitOpInfo *ci = &_PyJit_Ops[p->u.cases.call_op];
        if (ci->frame_args || ci->binds_args || ci->dead_frame) {
            return 0;
        }
        cases_may_release = (_PyJitOp_MayRelease(p->u.cases.call_op) ||
                             _PyJitOp_WritesField(p->u.cases.call_op,
                                                  _PyJIT_FIELD_Frame_slots));
        for (int i = 0; i < p->u.cases.ncases; i++) {
            if (p->succ[i] < 0) {
                return 0;
            }
            for (int j = 0; j < nsucc; j++) {
                if (succs[j] == p->succ[i]) {
                    return 0;
                }
            }
            succs[nsucc++] = p->succ[i];
        }
    }
    else {
        return 0;
    }
    for (int i = 0; i < nsucc; i++) {
        const MJBlock *sb = &m->blocks[succs[i]];
        if ((uint32_t)succs[i] == bi || pred_count[succs[i]] != 1 ||
            sb->has_body_gate || sb->py_word >= 0 || sb->ir->nins == 0) {
            return 0;
        }
    }

    int changed = 0;
    _PyJitIR *pir = p->ir;
    for (int pass = 0; pass < 4; pass++) {
        int pass_changed = 0;
        for (int32_t dup_k = (int32_t)pir->nins - 1; dup_k >= 0; dup_k--) {
            if (pir->ins[dup_k].op != _PyJIT_OP_own_Dup || pir->ins[dup_k].nargs != 1) {
                continue;
            }
            _PyJitRef s = _PyJitIR_Operands(pir, &pir->ins[dup_k])[0];
            if (s >= (uint32_t)dup_k || pir->ins[s].rep != _PyJIT_REP_WORD) {
                continue;
            }
            if (is_cases && cases_may_release) {
                /* Across a releasing/Python-running CASES call, only constants
                 * pinned alive by m->code->co_consts remain valid without an
                 * extra refcount held in the temp slot. */
                if (pir->ins[s].op != _PyJIT_OP_trace_Const ||
                    !mj_const_pinned_by_code(m->code, pir->ins[s].imm)) {
                    continue;
                }
            }
            int32_t st_k = -1;
            int temp_slot = -1;
            for (uint32_t k = (uint32_t)dup_k + 1; k < pir->nins; k++) {
                int sl = -1;
                if (mj_is_cur_frame_slot_store(pir, &pir->ins[k], &sl) &&
                    _PyJitIR_Operands(pir, &pir->ins[k])[1] == (_PyJitRef)dup_k &&
                    sl >= nfixed) {
                    st_k = (int32_t)k;
                    temp_slot = sl;
                    break;
                }
            }
            if (st_k < 0) {
                continue;
            }
            uint16_t pre_g[4];
            if (mj_collect_guards_in_range(pir, (uint32_t)dup_k, (uint32_t)st_k, pre_g, 4) != 0) {
                continue;
            }
            if (!mj_dup_uses_borrowing(p, (_PyJitRef)dup_k, pir->nins, st_k, -1, is_cases)) {
                continue;
            }
            /* Verify temp_slot is untouched after st_k in P and no frame-observing op runs */
            int p_ok = 1;
            for (uint32_t k = (uint32_t)st_k + 1; k < pir->nins; k++) {
                const _PyJitIns *ins = &pir->ins[k];
                int sl = -1;
                if (mj_is_cur_frame_slot_store(pir, ins, &sl)) {
                    if (sl == temp_slot) {
                        p_ok = 0;
                        break;
                    }
                    continue;
                }
                if (mj_is_cur_frame_slot_load(pir, ins, &sl)) {
                    if (sl == temp_slot) {
                        p_ok = 0;
                        break;
                    }
                    continue;
                }
                if (mj_ins_may_read_frame_slots(pir, ins) || _PyJitOp_MayRelease(ins->op)) {
                    p_ok = 0;
                    break;
                }
            }
            if (!p_ok) {
                continue;
            }
            uint8_t rkind = 0;
            int16_t rslot = -1;
            int64_t rconst = 0;
            if (!mj_source_holds(pir, s, (uint32_t)dup_k, pir->nins, temp_slot,
                                 &rkind, &rslot, &rconst)) {
                continue;
            }
            MJSuccRetire sret[MJ_MAX_CASES];
            int all_retire = 1;
            for (int i = 0; i < nsucc; i++) {
                if (!mj_find_succ_prefix_retire(&m->blocks[succs[i]], temp_slot, &sret[i])) {
                    all_retire = 0;
                    break;
                }
            }
            if (!all_retire) {
                continue;
            }
            uint16_t guards[MJ_MAX_GUARD_FIXUPS];
            int ng = mj_collect_guards_in_range(pir, (uint32_t)st_k, pir->nins - 1,
                                                guards, MJ_MAX_GUARD_FIXUPS);
            if (ng < 0 || fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
                continue;
            }
            int can_drop_store = (ng == 0 || rkind != MJ_FIXUP_INPLACE_DUP) &&
                                 mj_slot_zero_before(pir, temp_slot, (uint32_t)st_k);
            int any_skipped_close = 0;
            for (int i = 0; i < nsucc; i++) {
                if (sret[i].skipped_other_close) {
                    any_skipped_close = 1;
                }
            }
            if ((any_skipped_close || (is_cases && cases_may_release)) &&
                !can_drop_store) {
                /* Must not leave an unowned copy in Frame.slots across a
                 * releasing/Python-running call or sibling own.Close. */
                continue;
            }
            for (int gi = 0; gi < ng; gi++) {
                uint8_t fk = can_drop_store ? rkind : MJ_FIXUP_INPLACE_DUP;
                mj_fixup_add(fl, guards[gi], (int16_t)temp_slot, fk, rslot, rconst);
            }
            mj_replace_ref(p, (_PyJitRef)dup_k, s);
            mj_erase_ins(pir, (uint32_t)dup_k);
            if (can_drop_store) {
                mj_erase_ins(pir, (uint32_t)st_k);
            }
            for (int i = 0; i < nsucc; i++) {
                _PyJitIR *sir = m->blocks[succs[i]].ir;
                mj_erase_ins(sir, (uint32_t)sret[i].ld_k);
                mj_erase_ins(sir, (uint32_t)sret[i].close_k);
                if (can_drop_store) {
                    mj_erase_ins(sir, (uint32_t)sret[i].clr_k);
                }
            }
            pass_changed = 1;
            changed = 1;
        }
        if (!pass_changed) {
            break;
        }
    }
    return changed;
}

/* Whole-method borrowed-RC elision pass: deletes proven-uncounted own.Dup /
 * own.Close, cancels intra-block and cross-block borrowed own.Dup/own.Close
 * pairs, and defers own.Dup on uncounted-guarded temps to cold guard fixups. */
typedef struct {
    uint32_t *pred_count;
    uint32_t nb;
} MJRcPredCtx;

static void
mj_rc_count_pred_cb(const MJBlockEdge *edge, void *vctx)
{
    MJRcPredCtx *pc = (MJRcPredCtx *)vctx;
    if (edge->target >= 0 && (uint32_t)edge->target < pc->nb) {
        pc->pred_count[edge->target]++;
    }
}

int
_PyMethodPass_ElideRc(MJMethod *m, MJPassCtx *ctx)
{
    (void)ctx;
    uint32_t orig_nb = m->nblocks;
    if (orig_nb == 0 || m->code == NULL) {
        return 0;
    }
    int any_rc_ins = 0;
    for (uint32_t bi = 0; bi < orig_nb && !any_rc_ins; bi++) {
        if (m->blocks[bi].is_cold) {
            continue;
        }
        const _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            uint16_t op = ir->ins[k].op;
            if (op == _PyJIT_OP_own_Dup || op == _PyJIT_OP_own_Close) {
                any_rc_ins = 1;
                break;
            }
        }
    }
    if (!any_rc_ins) {
        return 0;
    }
    uint8_t reach_stk[256];
    uint32_t bfs_stk[256];
    uint32_t pred_stk[256];
    uint8_t *reach = orig_nb <= 256 ? reach_stk : _PyJitZone_Alloc(&m->zone, (size_t)orig_nb);
    uint32_t *bfs_q = orig_nb <= 256 ? bfs_stk : _PyJitZone_Alloc(&m->zone, (size_t)orig_nb * sizeof(uint32_t));
    uint32_t *pred_count = orig_nb <= 256 ? pred_stk : _PyJitZone_Alloc(&m->zone, (size_t)orig_nb * sizeof(uint32_t));
    if (reach == NULL || bfs_q == NULL || pred_count == NULL) {
        return 0;
    }
    _PyMethodJit_ComputeReachability(m, reach, bfs_q);
    memset(pred_count, 0, (size_t)orig_nb * sizeof(uint32_t));
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            pred_count[m->winfo[w].entry_block]++;
        }
    }
    MJRcPredCtx pctx = { .pred_count = pred_count, .nb = orig_nb };
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        _PyMethodOpt_BlockForEachEdge(&m->blocks[bi], mj_rc_count_pred_cb, &pctx);
    }

    int nfixed = _PyCode_IRFixed(m->code);
    int any_changed = 0;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        _PyJitIR *ir = m->blocks[bi].ir;
        int has_dup = 0, has_close = 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            uint16_t op = ir->ins[k].op;
            if (op == _PyJIT_OP_own_Dup) {
                has_dup = 1;
            }
            else if (op == _PyJIT_OP_own_Close) {
                has_close = 1;
            }
        }
        if (!has_dup && !has_close) {
            continue;
        }
        _PyJitFacts facts;
        int have_facts = (m->blocks[bi].nguards > 0 &&
                          _PyJitFacts_Build(&facts, ir) == 0);
        if (have_facts && mj_elide_block_uncounted(&m->blocks[bi], &facts)) {
            any_changed = 1;
        }
        MJGuardFixupList fl = {.n = 0};
        if (has_dup) {
            for (int pass = 0; pass < 4; pass++) {
                int p_chg = 0;
                const _PyJitFacts *pf = (pass == 0 && have_facts) ? &facts : NULL;
                for (uint32_t k = 0; k < ir->nins; k++) {
                    if (ir->ins[k].op != _PyJIT_OP_own_Dup || ir->ins[k].nargs != 1) {
                        continue;
                    }
                    if (mj_try_cancel_intra_dup(&m->blocks[bi], k, nfixed, pf, &fl) ||
                        mj_try_cancel_tpl_transfer(&m->blocks[bi], k, &fl) ||
                        mj_try_cancel_tpl_temp_dup(&m->blocks[bi], k, pf, &fl))
                    {
                        any_changed = 1;
                        p_chg = 1;
                    }
                }
                if (!p_chg) {
                    break;
                }
            }
            if (mj_elide_cross_block_retires(m, bi, nfixed, pred_count, &fl)) {
                any_changed = 1;
            }
        }
        if (fl.n > 0) {
            if (mj_apply_guard_fixups(m, bi, &fl) < 0) {
                return -1;
            }
            any_changed = 1;
        }
    }
    if (any_changed) {
        _PyMethodJit_VerifyIR(m, MJ_VERIFY_RC, NULL);
    }
    return any_changed
        ? (m->nblocks != orig_nb ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
                                 : MJ_PASS_CHANGED_IR)
        : MJ_PASS_UNCHANGED;
}


/* ---- Virtual-temp / dominator-tree RC elision & dead-local moves ---- */

typedef struct {
    uint32_t bid;
    int32_t ld_k[MJ_REG_MAX_LOADS];
    int nld;
    int32_t clr_k;
    int32_t close_k;
    int32_t close_ld_k;
    uint8_t clr_is_zero;
    uint8_t is_cold_rejoin_split;
} MJRegBlock;

typedef struct {
    uint32_t bid;
    uint16_t guard_idx;
} MJRegGuardExit;

typedef struct {
    uint32_t bid;
    int32_t cold_tgt;
} MJRegSuccExit;

typedef struct {
    MJMethod *m;
    const MJDomTree *dt;
    uint32_t orig_nb;
    uint32_t dom_bid;
    int temp_slot;
    uint8_t rkind;
    int16_t rslot;
    int64_t rconst;
    int const_pinned;
    int can_drop_store;
    int dom_can_host_gate;
    uint8_t *split_rejoin;
    uint32_t gate_bids[4];
    int ngates;
    MJRegBlock blks[MJ_REG_MAX_BLOCKS];
    int nblks;
    MJRegGuardExit exits[MJ_MAX_GUARD_FIXUPS];
    int nexits;
    MJRegSuccExit succ_exits[8];
    int nsucc_exits;
    int32_t pre_guard_tgts[MJ_MAX_BLOCK_GUARDS];
    int npre_guards;
} MJDomRegCtx;

static int
mj_reg_find_block(const MJDomRegCtx *rc, uint32_t bid)
{
    for (int i = 0; i < rc->nblks; i++) {
        if (rc->blks[i].bid == bid) {
            return i;
        }
    }
    return -1;
}

static int
mj_reg_is_pre_guard_tgt(const MJDomRegCtx *rc, int32_t bid)
{
    for (int i = 0; i < rc->npre_guards; i++) {
        if (rc->pre_guard_tgts[i] == bid) {
            return 1;
        }
    }
    return 0;
}

/* Return 1 if dominated cold-rejoin block `bid` can be cloned intact as a cold
 * copy for its cold predecessors so cold slow paths stay in compiled code with
 * exact architectural state while the hot copy drops the redundant temp slot. */
static int
mj_reg_can_clone_cold_rejoin(const MJDomRegCtx *rc, uint32_t bid)
{
    const MJMethod *m = rc->m;
    const MJDomTree *dt = rc->dt;
    const MJBlock *b = &m->blocks[bid];
    if (b->is_cold || b->has_body_gate || b->fast_drain_after ||
        b->has_fast_ret != 0 || _PyMethodOpt_BlockHasAuxEdges(b) ||
        b->nsunk_copies != 0 || dt->is_must_ext[bid] ||
        (dt->loop_id_of_hdr != NULL && dt->loop_id_of_hdr[bid] >= 0))
    {
        return 0;
    }
    if (b->term == MJ_TERM_JUMP) {
        return b->succ[0] >= 0;
    }
    if (b->term == MJ_TERM_BRANCH) {
        return b->succ[0] >= 0 && b->succ[1] >= 0;
    }
    return 0;
}

static int
mj_reg_can_enter_block(const MJDomRegCtx *rc, int32_t bid)
{
    if (bid < 0 || (uint32_t)bid >= rc->orig_nb || (uint32_t)bid == rc->dom_bid) {
        return 0;
    }
    if (!mj_dom_dominates(rc->dt, rc->dom_bid, (uint32_t)bid)) {
        return 0;
    }
    if (mj_reg_is_pre_guard_tgt(rc, bid)) {
        return 0;
    }
    const MJBlock *b = &rc->m->blocks[bid];
    if (b->ir->nins == 0) {
        return 0;
    }
    if (b->has_body_gate) {
        if (!rc->dom_can_host_gate || b->py_word < 0) {
            return 0;
        }
        int found = 0;
        for (int gi = 0; gi < rc->ngates; gi++) {
            if (rc->gate_bids[gi] == (uint32_t)bid) {
                found = 1;
                break;
            }
        }
        if (!found && rc->ngates >= 4) {
            return 0;
        }
    }
    if (rc->dt->is_cold_rejoin[bid]) {
        if (rc->split_rejoin == NULL ||
            !mj_reg_can_clone_cold_rejoin(rc, (uint32_t)bid))
        {
            return 0;
        }
    }
    if (b->py_word >= 0) {
        if (!b->no_ext_entry && rc->dt->is_must_ext[bid]) {
            return 0;
        }
        if (rc->dt->loop_id_of_hdr != NULL &&
            rc->dt->loop_id_of_hdr[bid] >= 0)
        {
            /* Allow entering an internal (non-external-entry) loop header only
             * for drop-store borrowed sources backed by a dominating frame slot
             * or code-pinned constant; mj_reg_scan_block + pred-closure then
             * prove the owner is invariant across the entire loop and restored
             * on every exit. */
            int loop_borrow_ok = rc->can_drop_store && b->no_ext_entry &&
                ((rc->rkind == MJ_FIXUP_REMAT_SLOT && rc->rslot >= 0) ||
                 (rc->rkind == MJ_FIXUP_REMAT_CONST && rc->const_pinned));
            if (!loop_borrow_ok) {
                return 0;
            }
        }
    }
    return 1;
}

static int
mj_reg_add_block(MJDomRegCtx *rc, uint32_t bid)
{
    if (mj_reg_find_block(rc, bid) >= 0) {
        return 1;
    }
    if (rc->nblks >= MJ_REG_MAX_BLOCKS) {
        return 0;
    }
    if (rc->m->blocks[bid].has_body_gate) {
        int found = 0;
        for (int gi = 0; gi < rc->ngates; gi++) {
            if (rc->gate_bids[gi] == bid) {
                found = 1;
                break;
            }
        }
        if (!found) {
            if (rc->ngates >= 4) {
                return 0;
            }
            rc->gate_bids[rc->ngates++] = bid;
        }
    }
    rc->blks[rc->nblks++] = (MJRegBlock){
        .bid = bid,
        .nld = 0,
        .clr_k = -1,
        .close_k = -1,
        .close_ld_k = -1,
        .clr_is_zero = 0,
        .is_cold_rejoin_split = (uint8_t)(rc->dt->is_cold_rejoin[bid] ? 1 : 0),
    };
    return 1;
}

static int
mj_reg_add_exit(MJDomRegCtx *rc, uint32_t bid, uint16_t g)
{
    for (int i = 0; i < rc->nexits; i++) {
        if (rc->exits[i].bid == bid && rc->exits[i].guard_idx == g) {
            return 1;
        }
    }
    if (rc->nexits >= MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    rc->exits[rc->nexits++] = (MJRegGuardExit){bid, g};
    return 1;
}

static int
mj_reg_add_succ_exit(MJDomRegCtx *rc, uint32_t bid, int32_t cold_tgt)
{
    for (int i = 0; i < rc->nsucc_exits; i++) {
        if (rc->succ_exits[i].bid == bid &&
            rc->succ_exits[i].cold_tgt == cold_tgt)
        {
            return 1;
        }
    }
    if (rc->nsucc_exits >= 8) {
        return 0;
    }
    rc->succ_exits[rc->nsucc_exits++] = (MJRegSuccExit){bid, cold_tgt};
    return 1;
}

static int
mj_reg_follow_succ(MJDomRegCtx *rc, uint32_t from_bid, int32_t tgt)
{
    if (tgt < 0 || (uint32_t)tgt >= rc->orig_nb) {
        return 0;
    }
    if (rc->m->blocks[tgt].is_cold) {
        return mj_reg_add_succ_exit(rc, from_bid, tgt);
    }
    return mj_reg_can_enter_block(rc, tgt) &&
           mj_reg_add_block(rc, (uint32_t)tgt);
}

static int
mj_reg_handle_guard(MJDomRegCtx *rc, uint32_t bid, uint16_t g)
{
    const MJBlock *b = &rc->m->blocks[bid];
    int32_t gt = b->guard_targets[g];
    if (mj_reg_can_enter_block(rc, gt)) {
        const MJBlock *gb = &rc->m->blocks[gt];
        if (gb->term == MJ_TERM_JUMP || gb->term == MJ_TERM_BRANCH) {
            return mj_reg_add_block(rc, (uint32_t)gt);
        }
    }
    return mj_reg_add_exit(rc, bid, g);
}

static int
mj_reg_ref_only_used_by(const MJBlock *b, _PyJitRef ref, uint32_t only_k);

int
_PyMethodJit_RefOnlyUsedBy(const MJBlock *b, _PyJitRef r, uint32_t only_k)
{
    return mj_reg_ref_only_used_by(b, r, only_k);
}

static int
mj_reg_ref_only_used_by(const MJBlock *b, _PyJitRef ref, uint32_t only_k)
{
    if (mj_ref_used_by_term(b, ref)) {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    for (uint32_t k = (uint32_t)ref + 1; k < ir->nins; k++) {
        if (k == only_k) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->keeper == ref) {
            return 0;
        }
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] == ref) {
                return 0;
            }
        }
    }
    return 1;
}

static int
mj_reg_scan_block(MJDomRegCtx *rc, int idx)
{
    MJRegBlock *rb = &rc->blks[idx];
    const MJBlock *b = &rc->m->blocks[rb->bid];
    const _PyJitIR *ir = b->ir;
    /* C07: Only code-pinned immutable constants may cross own.Close (including
     * _PyJIT_CLOSE_NODRAIN) or release ops; MJ_FIXUP_REMAT_SLOT depends on a
     * writable frame slot that another thread can mutate if a C tp_dealloc
     * releases the GIL. */
    int allow_release = (rc->rkind == MJ_FIXUP_REMAT_CONST &&
                         rc->const_pinned && rc->can_drop_store);
    int32_t first_other_close = -1;

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (rb->clr_k >= 0) {
            if (ins->snap != _PyJIT_NO_SNAP) {
                break;
            }
            if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
                _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
                for (int li = 0; li < rb->nld; li++) {
                    if (v == (_PyJitRef)rb->ld_k[li]) {
                        rb->close_k = (int32_t)k;
                        rb->close_ld_k = rb->ld_k[li];
                        break;
                    }
                }
                if (rb->close_k >= 0) {
                    break;
                }
                if (rc->can_drop_store) {
                    if (first_other_close < 0) {
                        first_other_close = (int32_t)k;
                    }
                    continue;
                }
                break;
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                if (sl == rc->temp_slot) {
                    break;
                }
                continue;
            }
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl == rc->temp_slot) {
                    break;
                }
                continue;
            }
            if (_PyJitOp_IsBlockPrelude(ins->op) || _PyJit_Ops[ins->op].pure) {
                continue;
            }
            break;
        }

        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl == rc->temp_slot) {
                if (rb->nld >= MJ_REG_MAX_LOADS) {
                    return 0;
                }
                rb->ld_k[rb->nld++] = (int32_t)k;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl == rc->temp_slot) {
                _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
                int is_zero = (val < ir->nins &&
                               ir->ins[val].op == _PyJIT_OP_trace_Const &&
                               ir->ins[val].imm == 0);
                rb->clr_k = (int32_t)k;
                rb->clr_is_zero = (uint8_t)is_zero;
                continue;
            }
            if (rc->rkind == MJ_FIXUP_REMAT_SLOT && sl == rc->rslot) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots) {
            if (ins->imm < 0 || ins->imm == rc->temp_slot ||
                (rc->rkind == MJ_FIXUP_REMAT_SLOT && ins->imm == rc->rslot)) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if (allow_release) {
                continue;
            }
            return 0;
        }
        if (mj_ins_may_read_frame_slots(ir, ins)) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (!allow_release || info->frame_args || info->binds_args ||
                info->dead_frame) {
                return 0;
            }
        }
        if (_PyJitOp_MayRelease(ins->op) || _PyMethodJit_OpCanWriteFrameSlots(ins)) {
            if (!allow_release) {
                return 0;
            }
        }
        if (rc->rkind == MJ_FIXUP_INPLACE_DUP && _PyMethodOpt_OpWritesNonFrameMem(ins)) {
            return 0;
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            if (!mj_reg_handle_guard(rc, rb->bid, ins->snap)) {
                return 0;
            }
        }
    }

    if (rb->clr_k >= 0) {
        uint32_t limit = (rb->close_k >= 0) ? (uint32_t)rb->close_k : (uint32_t)rb->clr_k;
        if (first_other_close >= 0 && (uint32_t)first_other_close < limit) {
            limit = (uint32_t)first_other_close;
        }
        for (int li = 0; li < rb->nld; li++) {
            int32_t ck = (rb->ld_k[li] == rb->close_ld_k) ? rb->close_k : -1;
            if (!mj_dup_uses_borrowing(b, (_PyJitRef)rb->ld_k[li], limit, -1, ck, 0)) {
                return 0;
            }
        }
        if (rb->close_k < 0) {
            /* No explicit own.Close: valid iff facts prove temp_slot is
             * uncounted at clr_k (e.g. BothInlineInt guard passed in b). */
            if (rb->nld == 0 || b->nguards == 0) {
                return 0;
            }
            _PyJitFacts xfacts;
            if (_PyJitFacts_Build(&xfacts, ir) < 0) {
                return 0;
            }
            int proven = 0;
            for (int li = 0; li < rb->nld; li++) {
                if (_PyJitFacts_Uncounted(&xfacts, (_PyJitRef)rb->ld_k[li],
                                          (uint32_t)rb->clr_k)) {
                    proven = 1;
                    break;
                }
            }
            if (!proven) {
                return 0;
            }
        }
        return 1;
    }

    /* Block does not retire temp_slot: must keep propagating inside region */
    if (rb->is_cold_rejoin_split) {
        return 0;
    }
    int allow_cases = (b->term == MJ_TERM_CASES);
    for (int li = 0; li < rb->nld; li++) {
        if (!mj_dup_uses_borrowing(b, (_PyJitRef)rb->ld_k[li], ir->nins, -1, -1, allow_cases)) {
            return 0;
        }
    }
    if (b->term == MJ_TERM_JUMP) {
        return mj_reg_can_enter_block(rc, b->succ[0]) &&
               mj_reg_add_block(rc, (uint32_t)b->succ[0]);
    }
    if (b->term == MJ_TERM_BRANCH) {
        return mj_reg_follow_succ(rc, rb->bid, b->succ[0]) &&
               mj_reg_follow_succ(rc, rb->bid, b->succ[1]);
    }
    if (b->term == MJ_TERM_CASES && b->u.cases.ncases >= 1 &&
        b->u.cases.ncases <= MJ_MAX_CASES)
    {
        const _PyJitOpInfo *ci = &_PyJit_Ops[b->u.cases.call_op];
        if (ci->frame_args || ci->binds_args || ci->dead_frame) {
            return 0;
        }
        int cmr = (_PyJitOp_MayRelease(b->u.cases.call_op) ||
                   _PyJitOp_WritesField(b->u.cases.call_op, _PyJIT_FIELD_Frame_slots));
        if (cmr && !allow_release) {
            return 0;
        }
        if (rc->rkind == MJ_FIXUP_INPLACE_DUP &&
            _PyMethodOpt_CallMayMutateHeap(b->u.cases.call_op)) {
            return 0;
        }
        for (int i = 0; i < b->u.cases.ncases; i++) {
            if (!mj_reg_follow_succ(rc, rb->bid, b->succ[i])) {
                return 0;
            }
        }
        return 1;
    }
    return 0;
}

static int
mj_reg_verify_pred_closure(const MJDomRegCtx *rc)
{
    const MJDomTree *dt = rc->dt;
    for (int i = 0; i < rc->nblks; i++) {
        uint32_t bid = rc->blks[i].bid;
        int allow_cold = rc->blks[i].is_cold_rejoin_split;
        for (uint32_t pi = dt->pred_off[bid]; pi < dt->pred_off[bid + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            if (p == rc->dom_bid) {
                continue;
            }
            if (allow_cold && p != dt->root && p < rc->orig_nb &&
                rc->m->blocks[p].is_cold)
            {
                continue;
            }
            int pidx = mj_reg_find_block(rc, p);
            if (pidx < 0 || rc->blks[pidx].clr_k >= 0) {
                return 0;
            }
        }
    }
    return 1;
}

static int32_t
mj_reg_clone_cold_block(MJMethod *m, uint32_t src_bid)
{
    int32_t cold_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (cold_bid < 0) {
        return -1;
    }
    const MJBlock *sb = &m->blocks[src_bid];
    MJBlock *cb = &m->blocks[cold_bid];
    const _PyJitIR *sir = sb->ir;
    _PyJitIR *cir = cb->ir;
    for (uint16_t g = 0; g < sb->nguards; g++) {
        int ng = _PyMethodJit_AddGuard(m, cb, sb->guard_targets[g]);
        if (ng != (int)g) {
            return -1;
        }
    }
    for (uint32_t k = 0; k < sir->nins; k++) {
        const _PyJitIns *ins = &sir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(sir, ins);
        _PyJitIns copy = *ins;
        if (_PyJitIR_Emit(cir, &copy, ins->nargs ? a : NULL) == _PyJIT_NO_REF ||
            cir->error)
        {
            return -1;
        }
    }
    if (sir->nsnaps > 0) {
        memcpy(cir->snaps, sir->snaps, (size_t)sir->nsnaps * sizeof(_PyJitSnap));
    }
    if (sir->nframes > 0) {
        _PyJitSnapFrame *nf = _PyJitZone_Alloc(
            &m->zone, (size_t)sir->nframes * sizeof(_PyJitSnapFrame));
        if (nf == NULL) {
            m->failed = 1;
            return -1;
        }
        memcpy(nf, sir->frames, (size_t)sir->nframes * sizeof(_PyJitSnapFrame));
        cir->frames = nf;
        cir->nframes = sir->nframes;
        cir->frames_cap = sir->nframes;
    }
    if (sir->nhomes > 0) {
        _PyJitHome *nh = _PyJitZone_Alloc(
            &m->zone, (size_t)sir->nhomes * sizeof(_PyJitHome));
        if (nh == NULL) {
            m->failed = 1;
            return -1;
        }
        memcpy(nh, sir->homes, (size_t)sir->nhomes * sizeof(_PyJitHome));
        cir->homes = nh;
        cir->nhomes = sir->nhomes;
        cir->homes_cap = sir->nhomes;
    }
    if (sir->nreleases > 0) {
        _PyJitRef *nr = _PyJitZone_Alloc(
            &m->zone, (size_t)sir->nreleases * sizeof(_PyJitRef));
        if (nr == NULL) {
            m->failed = 1;
            return -1;
        }
        memcpy(nr, sir->releases, (size_t)sir->nreleases * sizeof(_PyJitRef));
        cir->releases = nr;
        cir->nreleases = sir->nreleases;
        cir->releases_cap = sir->nreleases;
    }
    if (sb->nclose_ips > 0) {
        MJCloseIp *cc = _PyJitZone_Alloc(
            &m->zone, (size_t)sb->nclose_ips * sizeof(MJCloseIp));
        if (cc == NULL) {
            m->failed = 1;
            return -1;
        }
        memcpy(cc, sb->close_ips, (size_t)sb->nclose_ips * sizeof(MJCloseIp));
        cb->close_ips = cc;
        cb->close_ips_cap = sb->nclose_ips;
        cb->nclose_ips = sb->nclose_ips;
    }
    if (sb->term == MJ_TERM_JUMP) {
        _PyMethodOpt_BlockSetTermJump(m, cold_bid, sb->succ[0]);
    }
    else {
        _PyMethodOpt_BlockSetTermBranch(m, cold_bid, sb->u.branch.cond,
                                        sb->succ[0], sb->succ[1]);
    }
    return m->failed ? -1 : cold_bid;
}

static int
mj_reg_commit(MJDomRegCtx *rc, uint32_t dup_k, uint32_t st_k, _PyJitRef src_ref,
              uint8_t *mod_blocks)
{
    MJMethod *m = rc->m;
    /* Clone any cold-rejoin block BEFORE mutating it so cold paths continue
     * in compiled code with exact architectural state. */
    for (int i = 0; i < rc->nblks; i++) {
        const MJRegBlock *rb = &rc->blks[i];
        if (rb->is_cold_rejoin_split && !rc->split_rejoin[rb->bid]) {
            int32_t cold_tgt = mj_reg_clone_cold_block(m, rb->bid);
            if (cold_tgt < 0) {
                return -1;
            }
            _PyMethodOpt_RedirectColdEdgesTo(m, m->nblocks,
                                             (int32_t)rb->bid, cold_tgt);
            MJBlock *b = &m->blocks[rb->bid];
            if (b->py_word >= 0 &&
                m->winfo[b->py_word].entry_block == (int32_t)rb->bid)
            {
                b->no_ext_entry = 1;
                m->winfo[b->py_word].entry_block = cold_tgt;
            }
            rc->split_rejoin[rb->bid] = 1;
        }
    }
    /* Apply cold guard fixups per exiting block */
    for (int ei = 0; ei < rc->nexits; ei++) {
        uint32_t ebid = rc->exits[ei].bid;
        int already = 0;
        for (int prev = 0; prev < ei; prev++) {
            if (rc->exits[prev].bid == ebid) {
                already = 1;
                break;
            }
        }
        if (already) {
            continue;
        }
        MJGuardFixupList fl = {.n = 0};
        uint8_t fk = rc->can_drop_store ? rc->rkind : MJ_FIXUP_INPLACE_DUP;
        for (int ej = ei; ej < rc->nexits; ej++) {
            if (rc->exits[ej].bid == ebid) {
                if (!mj_fixup_add(&fl, rc->exits[ej].guard_idx,
                                  (int16_t)rc->temp_slot, fk,
                                  rc->rslot, rc->rconst)) {
                    return -1;
                }
            }
        }
        if (mj_apply_guard_fixups(m, ebid, &fl) < 0) {
            return -1;
        }
    }
    /* Apply cold fixup trampolines for cold branch/cases successor exits. */
    for (int si = 0; si < rc->nsucc_exits; si++) {
        uint32_t sbid = rc->succ_exits[si].bid;
        int32_t cold_tgt = rc->succ_exits[si].cold_tgt;
        int32_t fix_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (fix_bid < 0) {
            return -1;
        }
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, fix_bid, 0, MJ_FRAME_LIVE, NULL);
        uint8_t fk = rc->can_drop_store ? rc->rkind : MJ_FIXUP_INPLACE_DUP;
        _PyJitRef v;
        if (fk == MJ_FIXUP_REMAT_SLOT) {
            v = _PyMethodJit_BeLoadHome(&fbe, rc->rslot);
        }
        else if (fk == MJ_FIXUP_REMAT_CONST) {
            v = _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, rc->rconst);
        }
        else {
            v = _PyMethodJit_BeLoadHome(&fbe, rc->temp_slot);
        }
        _PyJitRef d = _PyMethodJit_BeDup(&fbe, v);
        _PyMethodJit_BeStoreHome(&fbe, rc->temp_slot, d);
        _PyMethodOpt_BlockSetTermJump(m, fix_bid, cold_tgt);
        if (m->failed) {
            return -1;
        }
        (void)_PyMethodOpt_BlockRedirectTarget(m, (int32_t)sbid, cold_tgt, fix_bid);
    }

    MJBlock *dom = &m->blocks[rc->dom_bid];
    mj_replace_ref(dom, (_PyJitRef)dup_k, src_ref);
    mj_erase_ins(dom->ir, dup_k);
    if (rc->can_drop_store) {
        mj_erase_ins(dom->ir, st_k);
    }
    mod_blocks[rc->dom_bid] = 1;

    for (int gi = 0; gi < rc->ngates; gi++) {
        _PyMethodJit_HoistBodyGate(m, rc->gate_bids[gi], (int32_t)rc->dom_bid);
    }

    for (int i = 0; i < rc->nblks; i++) {
        const MJRegBlock *rb = &rc->blks[i];
        MJBlock *b = &m->blocks[rb->bid];
        _PyJitIR *ir = b->ir;
        if (b->py_word >= 0) {
            b->no_ext_entry = 1;
        }
        if (rb->close_k >= 0) {
            mj_erase_ins(ir, (uint32_t)rb->close_k);
        }
        if (rc->can_drop_store) {
            if (rb->clr_k >= 0 && rb->clr_is_zero) {
                mj_erase_ins(ir, (uint32_t)rb->clr_k);
            }
            for (int li = 0; li < rb->nld; li++) {
                int32_t lk = rb->ld_k[li];
                if (lk == rb->close_ld_k && rb->close_k >= 0 &&
                    mj_reg_ref_only_used_by(b, (_PyJitRef)lk, (uint32_t)rb->close_k)) {
                    mj_erase_ins(ir, (uint32_t)lk);
                }
                else if (rc->rkind == MJ_FIXUP_REMAT_CONST) {
                    ir->ins[lk] = (_PyJitIns){
                        .op = _PyJIT_OP_trace_Const,
                        .rep = _PyJIT_REP_WORD,
                        .nargs = 0,
                        .own = _PyJIT_OWN_NONE,
                        .keeper = _PyJIT_NO_REF,
                        .snap = _PyJIT_NO_SNAP,
                        .imm = rc->rconst,
                    };
                }
                else if (rc->rkind == MJ_FIXUP_REMAT_SLOT) {
                    ir->ins[lk].imm = (int64_t)rc->rslot;
                }
            }
        }
        mod_blocks[rb->bid] = 1;
    }
    return 1;
}

static int
mj_try_elide_dom_region_dup(MJMethod *m, const MJDomTree *dt, uint32_t orig_nb,
                            uint32_t bi, uint32_t dup_k, int nfixed,
                            uint8_t *mod_blocks, uint8_t *split_rejoin)
{
    MJBlock *p = &m->blocks[bi];
    _PyJitIR *pir = p->ir;
    _PyJitRef s = _PyJitIR_Operands(pir, &pir->ins[dup_k])[0];
    while (s < dup_k && pir->ins[s].op == _PyJIT_OP_own_Dup &&
           pir->ins[s].nargs == 1)
    {
        s = _PyJitIR_Operands(pir, &pir->ins[s])[0];
    }
    if (s >= dup_k || pir->ins[s].rep != _PyJIT_REP_WORD ||
        pir->ins[s].own != _PyJIT_OWN_NONE)
    {
        return 0;
    }
    int32_t st_k = -1;
    int temp_slot = -1;
    for (uint32_t k = dup_k + 1; k < pir->nins; k++) {
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, &pir->ins[k], &sl) &&
            _PyJitIR_Operands(pir, &pir->ins[k])[1] == (_PyJitRef)dup_k &&
            sl >= nfixed && sl < MJ_DOM_MAX_SLOTS) {
            st_k = (int32_t)k;
            temp_slot = sl;
            break;
        }
    }
    if (st_k < 0) {
        return 0;
    }
    uint16_t pre_g[4];
    if (mj_collect_guards_in_range(pir, dup_k, (uint32_t)st_k, pre_g, 4) != 0) {
        return 0;
    }
    int is_cases = (p->term == MJ_TERM_CASES);
    if (!mj_dup_uses_borrowing(p, (_PyJitRef)dup_k, pir->nins, st_k, -1, is_cases)) {
        return 0;
    }
    int tail_has_release = 0;
    for (uint32_t k = (uint32_t)st_k + 1; k < pir->nins; k++) {
        const _PyJitIns *ins = &pir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, ins, &sl) ||
            mj_is_cur_frame_slot_load(pir, ins, &sl)) {
            if (sl == temp_slot) {
                return 0;
            }
            continue;
        }
        if (mj_ins_may_read_frame_slots(pir, ins)) {
            return 0;
        }
        if (_PyJitOp_MayRelease(ins->op)) {
            tail_has_release = 1;
        }
    }

    uint8_t rkind = 0;
    int16_t rslot = -1;
    int64_t rconst = 0;
    if (!mj_source_holds(pir, s, dup_k, pir->nins, temp_slot,
                         &rkind, &rslot, &rconst)) {
        return 0;
    }
    int const_pinned = (rkind == MJ_FIXUP_REMAT_CONST &&
                        mj_const_pinned_by_code(m->code, rconst));
    int can_drop_store = (rkind != MJ_FIXUP_INPLACE_DUP) &&
                         mj_slot_zero_before(pir, temp_slot, (uint32_t)st_k);
    int allow_rel = (rkind == MJ_FIXUP_REMAT_CONST && const_pinned && can_drop_store);
    if (tail_has_release && !allow_rel) {
        return 0;
    }

    if (is_cases) {
        const _PyJitOpInfo *ci = &_PyJit_Ops[p->u.cases.call_op];
        if (ci->frame_args || ci->binds_args || ci->dead_frame) {
            return 0;
        }
        int cmr = (_PyJitOp_MayRelease(p->u.cases.call_op) ||
                   _PyJitOp_WritesField(p->u.cases.call_op, _PyJIT_FIELD_Frame_slots));
        if (cmr && !allow_rel) {
            return 0;
        }
    }
    else if (p->term != MJ_TERM_JUMP && p->term != MJ_TERM_BRANCH) {
        return 0;
    }

    MJDomRegCtx rc;
    memset(&rc, 0, sizeof(rc));
    rc.m = m;
    rc.dt = dt;
    rc.orig_nb = orig_nb;
    rc.dom_bid = bi;
    rc.temp_slot = temp_slot;
    rc.rkind = rkind;
    rc.rslot = rslot;
    rc.rconst = rconst;
    rc.const_pinned = const_pinned;
    rc.can_drop_store = can_drop_store;
    rc.split_rejoin = split_rejoin;
    int host_ok = (!allow_rel && p->py_word >= 0 && !p->is_cold);
    if (host_ok && is_cases &&
        (_PyJitOp_MayRelease(p->u.cases.call_op) || p->u.cases.drain_after)) {
        host_ok = 0;
    }
    for (uint32_t k = 0; host_ok && k <= (uint32_t)st_k; k++) {
        if (_PyJitOp_MayRelease(pir->ins[k].op)) {
            host_ok = 0;
        }
    }
    rc.dom_can_host_gate = host_ok;

    for (uint32_t k = 0; k <= (uint32_t)st_k; k++) {
        if (pir->ins[k].snap != _PyJIT_NO_SNAP &&
            rc.npre_guards < MJ_MAX_BLOCK_GUARDS) {
            rc.pre_guard_tgts[rc.npre_guards++] = p->guard_targets[pir->ins[k].snap];
        }
    }

    int32_t succs[MJ_MAX_CASES];
    int ns = 0;
    _PyMethodJit_BlockSuccs(p, succs, &ns);
    if (ns == 0) {
        return 0;
    }
    for (int i = 0; i < ns; i++) {
        if (!mj_reg_can_enter_block(&rc, succs[i]) ||
            !mj_reg_add_block(&rc, (uint32_t)succs[i])) {
            return 0;
        }
    }
    for (uint32_t k = (uint32_t)st_k + 1; k < pir->nins; k++) {
        if (pir->ins[k].snap != _PyJIT_NO_SNAP) {
            if (!mj_reg_handle_guard(&rc, bi, pir->ins[k].snap)) {
                return 0;
            }
        }
    }

    for (int idx = 0; idx < rc.nblks; idx++) {
        if (!mj_reg_scan_block(&rc, idx)) {
            return 0;
        }
    }
    if (!mj_reg_verify_pred_closure(&rc)) {
        return 0;
    }
    if (rc.rkind == MJ_FIXUP_REMAT_SLOT && rc.can_drop_store) {
        uint32_t v_bids[MJ_REG_MAX_BLOCKS];
        int32_t v_clrs[MJ_REG_MAX_BLOCKS];
        for (int i = 0; i < rc.nblks; i++) {
            v_bids[i] = rc.blks[i].bid;
            v_clrs[i] = rc.blks[i].clr_k;
        }
        _PyMethodJit_VerifyRematSlotV54(m, bi, (uint32_t)st_k, rc.rslot,
                                        v_bids, v_clrs, rc.nblks);
    }
    return mj_reg_commit(&rc, dup_k, (uint32_t)st_k, s, mod_blocks);
}

/* Erase dead trace.TplStore instructions in hot blocks using exact backward
 * template-slot liveness so dead temporary saves do not block borrowing or
 * cross-block RC elision. */
static int
mj_rc_prune_dead_tpl_stores(MJMethod *m, const uint8_t *reach, uint32_t reach_nb)
{
    uint64_t *live_in = _PyJitZone_Alloc(&m->zone, (size_t)reach_nb * sizeof(uint64_t));
    uint64_t *live_out = _PyJitZone_Alloc(&m->zone, (size_t)reach_nb * sizeof(uint64_t));
    if (live_in == NULL || live_out == NULL) {
        return 0;
    }
    _PyMethodJit_ComputeTplLiveness(m, reach, live_in, live_out);
    uint64_t pinned_mask = 0;
    if (m->epoch_tpl_slot_plus1 != 0) {
        uint16_t es = (uint16_t)(m->epoch_tpl_slot_plus1 - 1u);
        if (es < 64u) {
            pinned_mask |= (1ULL << es);
        }
    }
    int pruned = 0;
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        if (!reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        _PyJitIR *ir = b->ir;
        uint64_t live = live_out[bi] | pinned_mask;
        for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->snap != _PyJIT_NO_SNAP && ins->snap < b->nguards) {
                int32_t gt = b->guard_targets[ins->snap];
                if (gt >= 0 && (uint32_t)gt < reach_nb) {
                    live |= live_in[gt];
                }
            }
            if (ins->op == _PyJIT_OP_trace_TplLoad &&
                ins->imm >= 0 && ins->imm < 64)
            {
                live |= (1ULL << ins->imm);
            }
            else if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
                     ins->imm >= 0 && ins->imm < 64)
            {
                uint64_t tbit = 1ULL << ins->imm;
                if (!(live & tbit)) {
                    _PyJitRef val = _PyJitIR_Operands(ir, ins)[0];
                    if (val < (uint32_t)k && ir->ins[val].own == _PyJIT_OWN_NONE) {
                        mj_erase_ins(ir, (uint32_t)k);
                        pruned = 1;
                    }
                }
                else {
                    live &= ~tbit;
                }
            }
        }
    }
    return pruned;
}

static int
mj_elide_dom_region_temps(MJMethod *m, int nfixed, const MJDomTree *reuse_dt)
{
    uint32_t orig_nb = m->nblocks;
    MJDomTree local_dt;
    const MJDomTree *dt = (reuse_dt != NULL && reuse_dt->idom[reuse_dt->root] >= 0)
        ? reuse_dt : NULL;
    if (dt == NULL) {
        if (_PyMethodOpt_DomBuild(m, &local_dt, MJ_DOM_F_IDOM) <= 0) {
            return 0;
        }
        dt = &local_dt;
    }
    uint8_t *mod_blocks = _PyJitZone_Alloc(&m->zone, (size_t)orig_nb);
    uint8_t *split_rejoin = _PyJitZone_Alloc(&m->zone, (size_t)orig_nb);
    if (mod_blocks == NULL || split_rejoin == NULL) {
        return 0;
    }
    memset(mod_blocks, 0, (size_t)orig_nb);
    memset(split_rejoin, 0, (size_t)orig_nb);

    int changed = mj_rc_prune_dead_tpl_stores(m, dt->reach, orig_nb);
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!dt->reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        _PyJitIR *ir = m->blocks[bi].ir;
        for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
            if (ir->ins[k].op != _PyJIT_OP_own_Dup || ir->ins[k].nargs != 1) {
                continue;
            }
            int res = mj_try_elide_dom_region_dup(m, dt, orig_nb, bi,
                                                  (uint32_t)k, nfixed,
                                                  mod_blocks, split_rejoin);
            if (res < 0) {
                return -1;
            }
            if (res > 0) {
                changed = 1;
            }
        }
    }
    if (changed) {
        /* Re-run block-local fact/uncounted RC cleanup on modified blocks
         * (e.g. virtualizing temp #6 -> local #2 unlocks uncounted own.Close(#2)). */
        MJDomFacts empty_f = {0};
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            if (!mod_blocks[bi]) {
                continue;
            }
            MJBlock *b = &m->blocks[bi];
            MJDomFacts tmp_out;
            if (_PyMethodOpt_DomTransferBlock(m, b, &empty_f, &tmp_out, 1, NULL)) {
                _PyMethodOpt_CompactBlockGuards(b);
            }
            _PyMethodOpt_DceBlock(&m->zone, b);
        }
    }
    return changed;
}

static int
mj_is_close_only_slot_load(const MJBlock *b, uint32_t ld_k, int32_t *out_close_k)
{
    const _PyJitIR *ir = b->ir;
    if (mj_ref_used_by_term(b, (_PyJitRef)ld_k)) {
        return 0;
    }
    int32_t ck = -1;
    for (uint32_t k = ld_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] != (_PyJitRef)ld_k) {
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close && i == 0 && ck < 0) {
                ck = (int32_t)k;
            }
            else {
                return 0;
            }
        }
    }
    if (ck < 0) {
        return 0;
    }
    *out_close_k = ck;
    return 1;
}

static uint8_t *
mj_alloc_reach(MJMethod *m)
{
    uint8_t *reach = _PyJitZone_Alloc(&m->zone, (size_t)m->nblocks);
    uint32_t *bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)m->nblocks * sizeof(uint32_t));
    if (reach == NULL || bfs_q == NULL) {
        return NULL;
    }
    _PyMethodJit_ComputeReachability(m, reach, bfs_q);
    return reach;
}

/* Precompute per-block (gen, kill) bitvectors once, then iterate only over
 * 64-bit masks so whole-method liveness is O(N_ins + iters * N_blocks). */
/* Compute backward frame-local value liveness.  Returns 1 if the fixed point
 * converged, 0 if unconverged or OOM (callers must fail closed on 0 and
 * never treat unconverged zero bits as dead). */
static int
mj_compute_frame_liveness(MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
                          int nfixed,
                          uint64_t *live_val_in, uint64_t *live_val_out,
                          uint32_t live_nb)
{
    uint32_t nb = m->nblocks;
    assert(reach_nb >= nb);
    assert(live_nb >= nb);
    if (reach_nb < nb || live_nb < nb) {
        uint32_t fill = live_nb < nb ? live_nb : nb;
        for (uint32_t bi = 0; bi < fill; bi++) {
            live_val_in[bi] = ~0ULL;
            live_val_out[bi] = ~0ULL;
        }
        return 0;
    }
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    uint64_t *blk_gen = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint64_t *blk_kill = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    if (blk_gen == NULL || blk_kill == NULL) {
        for (uint32_t bi = 0; bi < nb; bi++) {
            live_val_in[bi] = ~0ULL;
            live_val_out[bi] = ~0ULL;
        }
        return 0;
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        live_val_in[bi] = 0;
        live_val_out[bi] = 0;
        if (!reach[bi]) {
            blk_gen[bi] = 0;
            blk_kill[bi] = 0;
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        if (b->has_body_gate) {
            blk_gen[bi] = ~0ULL;
            blk_kill[bi] = 0;
            live_val_in[bi] = ~0ULL;
            continue;
        }
        uint64_t gen = 0, kill = 0;
        const _PyJitIR *ir = b->ir;
        for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->snap != _PyJIT_NO_SNAP) {
                /* Conservative at guard points: guard targets are cold exits
                 * that materialize/deopt all slots. */
                gen = ~0ULL;
                kill = 0;
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl < MJ_DOM_MAX_SLOTS) {
                    uint64_t bit = 1ULL << sl;
                    gen &= ~bit;
                    kill |= bit;
                }
                continue;
            }
            if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                if (sl < MJ_DOM_MAX_SLOTS) {
                    int32_t dummy_ck = -1;
                    if (!mj_is_close_only_slot_load(b, (uint32_t)k, &dummy_ck)) {
                        gen |= (1ULL << sl);
                    }
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_obj_AddressAt &&
                ins->field == _PyJIT_FIELD_Frame_slots) {
                if (ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
                    gen |= (1ULL << ins->imm);
                }
                else {
                    gen = ~0ULL;
                    kill = 0;
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close) {
                /* C07: even _PyJIT_CLOSE_NODRAIN can invoke a GIL-releasing
                 * tp_dealloc (e.g. mmap), so another thread may observe locals. */
                gen |= local_mask;
                continue;
            }
            if (mj_ins_may_read_frame_slots(ir, ins)) {
                const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                if (info->frame_args || info->binds_args || info->dead_frame) {
                    gen = ~0ULL;
                    kill = 0;
                }
                else {
                    gen |= local_mask;
                }
            }
        }
        blk_gen[bi] = gen;
        blk_kill[bi] = kill;
        live_val_in[bi] = gen;
    }

    int max_iters = (nb + 2u > 64u) ? (int)(nb + 2u) : 64;
    int converged = 0;
    for (int iter = 0; iter < max_iters; iter++) {
        int changed = 0;
        for (int32_t bi = (int32_t)nb - 1; bi >= 0; bi--) {
            if (!reach[bi]) {
                continue;
            }
            const MJBlock *b = &m->blocks[bi];
            uint64_t out = 0;
            if (b->term == MJ_TERM_JUMP || b->term == MJ_TERM_BRANCH) {
                int32_t succs[MJ_MAX_CASES];
                int ns = 0;
                _PyMethodJit_BlockSuccs(b, succs, &ns);
                for (int i = 0; i < ns; i++) {
                    assert(succs[i] >= 0 && (uint32_t)succs[i] < nb);
                    out |= live_val_in[succs[i]];
                }
            }
            else if (b->term == MJ_TERM_CASES) {
                int32_t succs[MJ_MAX_CASES];
                int ns = 0;
                _PyMethodJit_BlockSuccs(b, succs, &ns);
                for (int i = 0; i < ns; i++) {
                    assert(succs[i] >= 0 && (uint32_t)succs[i] < nb);
                    out |= live_val_in[succs[i]];
                }
                const _PyJitOpInfo *ci = &_PyJit_Ops[b->u.cases.call_op];
                if (ci->frame_args || ci->binds_args || ci->dead_frame) {
                    out = ~0ULL;
                }
                else if (b->u.cases.drain_after ||
                         mj_call_may_write_slots(b->u.cases.call_op)) {
                    out |= local_mask;
                }
            }
            else {
                out = ~0ULL;
            }
            live_val_out[bi] = out;
            uint64_t in = blk_gen[bi] | (out & ~blk_kill[bi]);
            if (in != live_val_in[bi]) {
                live_val_in[bi] = in;
                changed = 1;
            }
        }
        if (!changed) {
            converged = 1;
            break;
        }
    }
    return converged;
}

/* Convert own.Dup(Load(loc)) on a dead local into an ownership move:
 * Case A: intra-block overwrite (dup(Load(loc)) ... old=Load(loc); Store(loc,v); Close(old))
 * Case B: dead-value local across block exit (Store(loc, 0) + ownership transfer). */
static int
mj_elide_dead_local_moves(MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
                          int nfixed)
{
    uint32_t orig_nb = m->nblocks;
    assert(reach_nb == orig_nb);
    if (nfixed <= 0 || reach_nb < orig_nb) {
        return 0;
    }
    int max_loc = nfixed < MJ_DOM_MAX_SLOTS ? nfixed : MJ_DOM_MAX_SLOTS;
    uint64_t *live_in = NULL;
    uint64_t *live_out = NULL;
    int liveness_ready = 0;

    int changed = 0;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        _PyJitIR *ir = b->ir;
        uint32_t orig_nins = ir->nins;
        MJGuardFixupList fl = {.n = 0};
        uint64_t moved_locs = 0;
        for (uint32_t dup_k = 0; dup_k < orig_nins; dup_k++) {
            if (ir->ins[dup_k].op != _PyJIT_OP_own_Dup || ir->ins[dup_k].nargs != 1) {
                continue;
            }
            _PyJitRef ld_k = _PyJitIR_Operands(ir, &ir->ins[dup_k])[0];
            int loc = -1;
            if (ld_k >= dup_k || !mj_is_cur_frame_slot_load(ir, &ir->ins[ld_k], &loc) ||
                loc < 0 || loc >= max_loc || (moved_locs & (1ULL << loc))) {
                continue;
            }
            int pre_ok = 1;
            for (uint32_t j = (uint32_t)ld_k + 1; j < dup_k; j++) {
                const _PyJitIns *ins = &ir->ins[j];
                int sl = -1;
                if (ins->snap != _PyJIT_NO_SNAP || _PyJitOp_MayRelease(ins->op) ||
                    (mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == loc) ||
                    (ins->op == _PyJIT_OP_obj_AddressAt &&
                     ins->field == _PyJIT_FIELD_Frame_slots &&
                     (ins->imm < 0 || ins->imm == loc)) ||
                    _PyMethodJit_OpCanWriteFrameSlots(ins)) {
                    pre_ok = 0;
                    break;
                }
            }
            if (!pre_ok) {
                continue;
            }

            /* Case A: intra-block overwrite+close of loc (guards before ovw_k
             * are handled via cold MJ_FIXUP_INPLACE_DUP on loc). */
            int32_t old_k = -1, ovw_k = -1, close_k = -1;
            int tail_clean = 1;
            uint16_t tail_guards[MJ_MAX_GUARD_FIXUPS];
            int ntail_guards = 0;
            for (uint32_t k = dup_k + 1; k < ir->nins; k++) {
                const _PyJitIns *ins = &ir->ins[k];
                if (ins->snap != _PyJIT_NO_SNAP) {
                    if (ovw_k >= 0 || ntail_guards >= MJ_MAX_GUARD_FIXUPS) {
                        tail_clean = 0;
                        break;
                    }
                    tail_guards[ntail_guards++] = ins->snap;
                }
                int sl = -1;
                if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
                    if (sl == loc) {
                        int32_t ck = -1;
                        if (old_k < 0 && ovw_k < 0 &&
                            mj_is_close_only_slot_load(b, k, &ck)) {
                            old_k = (int32_t)k;
                            close_k = ck;
                        }
                        else {
                            tail_clean = 0;
                            break;
                        }
                    }
                    continue;
                }
                if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                    if (sl == loc) {
                        if (ovw_k < 0 && old_k >= 0 &&
                            _PyJitIR_Operands(ir, ins)[1] != (_PyJitRef)old_k) {
                            ovw_k = (int32_t)k;
                        }
                        else {
                            tail_clean = 0;
                            break;
                        }
                    }
                    continue;
                }
                if (ins->op == _PyJIT_OP_own_Close && (int32_t)k == close_k &&
                    ovw_k >= 0) {
                    break;
                }
                if (ins->op == _PyJIT_OP_obj_AddressAt &&
                    ins->field == _PyJIT_FIELD_Frame_slots &&
                    (ins->imm < 0 || ins->imm == loc)) {
                    tail_clean = 0;
                    break;
                }
                if (_PyJitOp_MayRelease(ins->op) ||
                    mj_ins_may_read_frame_slots(ir, ins)) {
                    tail_clean = 0;
                    break;
                }
            }
            if (tail_clean && old_k >= 0 && ovw_k >= 0 && close_k > ovw_k &&
                fl.n + ntail_guards <= MJ_MAX_GUARD_FIXUPS) {
                for (int gi = 0; gi < ntail_guards; gi++) {
                    mj_fixup_add(&fl, tail_guards[gi], (int16_t)loc,
                                 MJ_FIXUP_INPLACE_DUP, -1, 0);
                }
                mj_replace_ref(b, (_PyJitRef)dup_k, ld_k);
                mj_erase_ins(ir, dup_k);
                mj_erase_ins(ir, (uint32_t)old_k);
                mj_erase_ins(ir, (uint32_t)close_k);
                moved_locs |= (1ULL << loc);
                changed = 1;
                continue;
            }

            /* Case B: loc's value is completely dead after block exit (guards
             * in tail are handled via cold MJ_FIXUP_INPLACE_DUP on loc). */
            if (tail_clean && old_k < 0 && ovw_k < 0 &&
                fl.n + ntail_guards <= MJ_MAX_GUARD_FIXUPS &&
                (b->term == MJ_TERM_JUMP || b->term == MJ_TERM_BRANCH)) {
                if (!liveness_ready) {
                    liveness_ready = 1;
                    /* Earlier Case A guard fixups may have appended cold blocks
                     * to m, growing m->nblocks past orig_nb. Size liveness and
                     * reachability arrays to the current m->nblocks. */
                    uint32_t cur_nb = m->nblocks;
                    const uint8_t *live_reach = reach;
                    uint32_t live_reach_nb = reach_nb;
                    if (cur_nb != reach_nb) {
                        live_reach = mj_alloc_reach(m);
                        live_reach_nb = (live_reach != NULL) ? cur_nb : 0;
                    }
                    live_in = _PyJitZone_Alloc(&m->zone, (size_t)cur_nb * sizeof(uint64_t));
                    live_out = _PyJitZone_Alloc(&m->zone, (size_t)cur_nb * sizeof(uint64_t));
                    if (live_reach != NULL && live_in != NULL && live_out != NULL) {
                        if (!mj_compute_frame_liveness(m, live_reach, live_reach_nb,
                                                       nfixed, live_in, live_out, cur_nb))
                        {
                            /* Fail closed when backward liveness does not converge. */
                            live_in = NULL;
                            live_out = NULL;
                        }
                    }
                    else {
                        live_in = NULL;
                        live_out = NULL;
                    }
                }
                if (live_out == NULL || (live_out[bi] & (1ULL << loc))) {
                    continue;
                }
                _PyJitRef frame_ref = _PyJitIR_Operands(ir, &ir->ins[ld_k])[0];
                _PyJitIns zins = {
                    .op = _PyJIT_OP_trace_Const,
                    .rep = _PyJIT_REP_WORD,
                    .nargs = 0,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .imm = 0,
                };
                _PyJitRef dummy = 0;
                _PyJitRef zref = _PyJitIR_Emit(ir, &zins, &dummy);
                if (zref == _PyJIT_NO_REF || ir->error) {
                    return -1;
                }
                _PyJitRef sargs[2] = {frame_ref, zref};
                _PyJitIns sins = {
                    .op = _PyJIT_OP_obj_InitField,
                    .rep = _PyJIT_REP_NONE,
                    .nargs = 2,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_Frame_slots,
                    .imm = (int64_t)loc,
                };
                if (_PyJitIR_Emit(ir, &sins, sargs) == _PyJIT_NO_REF || ir->error) {
                    return -1;
                }
                for (int gi = 0; gi < ntail_guards; gi++) {
                    mj_fixup_add(&fl, tail_guards[gi], (int16_t)loc,
                                 MJ_FIXUP_INPLACE_DUP, -1, 0);
                }
                mj_replace_ref(b, (_PyJitRef)dup_k, ld_k);
                mj_erase_ins(ir, dup_k);
                moved_locs |= (1ULL << loc);
                changed = 1;
            }
        }
        if (fl.n > 0) {
            if (mj_apply_guard_fixups(m, bi, &fl) < 0) {
                return -1;
            }
        }
    }
    return changed;
}

/* ---- Whole-method CFG/IR optimization entry point ---- */

static int
mj_has_any_hot_dup(const MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
                   int nfixed, int *out_has_temp_dup)
{
    assert(reach_nb == m->nblocks);
    uint32_t nb = reach_nb < m->nblocks ? reach_nb : m->nblocks;
    int any = 0;
    int has_temp = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi] || m->blocks[bi].is_cold) {
            continue;
        }
        const _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_own_Dup) {
                any = 1;
                if (!has_temp) {
                    for (uint32_t j = k + 1; j < ir->nins; j++) {
                        int sl = -1;
                        if (mj_is_cur_frame_slot_store(ir, &ir->ins[j], &sl) &&
                            _PyJitIR_Operands(ir, &ir->ins[j])[1] == (_PyJitRef)k &&
                            sl >= nfixed && sl < MJ_DOM_MAX_SLOTS) {
                            has_temp = 1;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (out_has_temp_dup != NULL) {
        *out_has_temp_dup = has_temp;
    }
    return any;
}

int
_PyMethodPass_Stage2Temps(MJMethod *m, MJPassCtx *ctx)
{
    if (m->code == NULL || m->nblocks < 2) {
        return 0;
    }
    const MJDomTree *shared_dt = (ctx->valid_an & MJ_AN_DOM) ? &ctx->dt : NULL;
    if (shared_dt != NULL) {
        assert(shared_dt->nb == m->nblocks);
    }
    uint32_t orig_nb = m->nblocks;
    uint32_t reach_nb = orig_nb;
    uint8_t *reach = (shared_dt != NULL) ? shared_dt->reach : mj_alloc_reach(m);
    if (reach == NULL) {
        return 0;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    int has_temp_dup = 0;
    if (!mj_has_any_hot_dup(m, reach, reach_nb, nfixed, &has_temp_dup)) {
        return 0;
    }
    int reg_changed = 0;
    int move_changed = 0;
    if (has_temp_dup) {
        reg_changed = mj_elide_dom_region_temps(m, nfixed, shared_dt);
        if (reg_changed < 0) {
            return -1;
        }
        if (reg_changed || reach_nb != m->nblocks) {
            reach = mj_alloc_reach(m);
            reach_nb = m->nblocks;
        }
    }
    if (reach != NULL && mj_has_any_hot_dup(m, reach, reach_nb, nfixed, NULL)) {
        move_changed = mj_elide_dead_local_moves(m, reach, reach_nb, nfixed);
        if (move_changed < 0) {
            return -1;
        }
    }
    if (!reg_changed && !move_changed) {
        return MJ_PASS_UNCHANGED;
    }
    return (m->nblocks != orig_nb || reg_changed)
        ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
        : MJ_PASS_CHANGED_IR;
}

typedef struct {
    uint64_t slot_unc;   /* Frame.slots[0..63] proven NULL / inline / immortal */
    uint64_t tpl_unc;    /* Tpl[0..63] proven NULL / inline / immortal */
} MJRcUncState;

static void
mj_rc_seed_entry_uncounted(const MJMethod *m, const MJDomTree *dt,
                           uint32_t bi, MJRcUncState *st)
{
    PyCodeObject *co = m->code;
    if (co == NULL || !(co->co_flags & CO_OPTIMIZED) ||
        (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0 ||
        m->nwords == 0 || m->winfo[0].handler != ROP_HANDLER_Start_Frame)
    {
        return;
    }
    int32_t b0 = m->winfo[0].entry_block;
    int32_t b1 = -1;
    int is_entry = ((int32_t)bi == b0);
    int is_poll = 0;
    int is_body_entry = 0;
    if (m->nwords > 1 && m->winfo[1].handler == ROP_HANDLER_Resume_Poll) {
        b1 = m->winfo[1].entry_block;
        is_poll = (b1 == (int32_t)bi);
        uint32_t w2 = 1u + (uint32_t)_PyIR_WordLength(m->words[1]);
        if (w2 < m->nwords && m->winfo[w2].is_head &&
            !m->winfo[w2].is_exc_handler &&
            m->winfo[w2].entry_block == (int32_t)bi &&
            !dt->is_cold_rejoin[bi])
        {
            is_body_entry = 1;
        }
    }
    if (!is_entry && !is_poll && !is_body_entry) {
        return;
    }
    for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root) {
            continue;
        }
        if ((is_poll || is_body_entry) && (int32_t)p == b0) {
            continue;
        }
        if (is_body_entry && b1 >= 0 && (int32_t)p == b1) {
            continue;
        }
        return;
    }
    int nparams = co->co_argcount + co->co_kwonlyargcount +
                  ((co->co_flags & CO_VARARGS) ? 1 : 0) +
                  ((co->co_flags & CO_VARKEYWORDS) ? 1 : 0);
    int nfixed = _PyCode_IRFixed(co);
    int llimit = co->co_nlocalsplus;
    if (llimit > nfixed) {
        llimit = nfixed;
    }
    if (llimit > MJ_DOM_MAX_SLOTS) {
        llimit = MJ_DOM_MAX_SLOTS;
    }
    for (int s = nparams; s < llimit; s++) {
        if (_PyLocals_GetKind(co->co_localspluskinds, s) == CO_FAST_LOCAL) {
            st->slot_unc |= (1ULL << s);
        }
    }
    const _PyCodeIR *cir = _PyCode_IR(co);
    int nslots = (int)cir->nslots;
    if (nslots > MJ_DOM_MAX_SLOTS) {
        nslots = MJ_DOM_MAX_SLOTS;
    }
    int disc_slot = nfixed - 1;
    if (disc_slot >= co->co_nlocalsplus + (int)cir->nconst &&
        disc_slot < nslots)
    {
        st->slot_unc |= (1ULL << disc_slot);
    }
    for (int s = nfixed; s < nslots; s++) {
        st->slot_unc |= (1ULL << s);
    }
}

static int
mj_rc_fact_is_uncounted(uint8_t fact, const void *type)
{
    if ((_PyJit_Facts[fact].implies & _PyJIT_FACTS_UNCOUNTED) != 0) {
        return 1;
    }
    if (fact == _PyJIT_FACT_EXACT && type != NULL) {
        for (int e = 0; e < _PyJIT_EXACT_TYPES; e++) {
            if (_PyJit_ExactTypes[e].type == type) {
                return (_PyJit_ExactTypes[e].implies & _PyJIT_FACTS_UNCOUNTED) != 0;
            }
        }
    }
    return 0;
}

typedef struct {
    MJRcUncState cur;
    uint64_t in_slot_active;
    uint64_t in_tpl_active;
    uint16_t slot_gen[64];
    uint16_t tpl_gen[64];
    _PyJitRef slot_src[64];
    _PyJitRef tpl_src[64];
    uint8_t *runc;
    uint8_t *rfrom;
    int16_t *rslot;
    uint16_t *rgen;
    int16_t *rtpl;
    uint16_t *rtgen;
    int frame_departed;
    int changed;
    int used_in;
} MJRcUncWalk;

typedef struct {
    MJRcUncState st_true;
    MJRcUncState st_false;
    uint8_t has_true;
    uint8_t has_false;
} MJRcUncBranchOut;

static void
mj_rc_unc_mark_ref(MJRcUncWalk *w, _PyJitRef a, int is_branch_edge)
{
    if (!is_branch_edge) {
        w->runc[a] = 1;
        w->rfrom[a] = 0;
    }
    int asl = w->rslot[a];
    if (asl >= 0 && asl < 64 && w->rgen[a] == w->slot_gen[asl]) {
        w->cur.slot_unc |= (1ULL << asl);
        w->in_slot_active &= ~(1ULL << asl);
    }
    int atl = w->rtpl[a];
    if (atl >= 0 && atl < 64 && w->rtgen[a] == w->tpl_gen[atl]) {
        w->cur.tpl_unc |= (1ULL << atl);
        w->in_tpl_active &= ~(1ULL << atl);
    }
    for (int s = 0; s < 64; s++) {
        if (w->slot_src[s] == a && s != asl) {
            w->cur.slot_unc |= (1ULL << s);
            w->in_slot_active &= ~(1ULL << s);
        }
    }
    for (int t = 0; t < 64; t++) {
        if (w->tpl_src[t] == a && t != atl) {
            w->cur.tpl_unc |= (1ULL << t);
            w->in_tpl_active &= ~(1ULL << t);
        }
    }
}

static void
mj_rc_unc_kill_slots(MJRcUncWalk *w, uint64_t mask)
{
    w->cur.slot_unc &= ~mask;
    w->in_slot_active &= ~mask;
    uint64_t bm = mask;
    while (bm != 0) {
        int s = __builtin_ctzll(bm);
        w->slot_gen[s]++;
        w->slot_src[s] = _PyJIT_NO_REF;
        bm &= bm - 1ULL;
    }
}

static void
mj_rc_unc_step_cond(MJRcUncWalk *w, const _PyJitIR *ir,
                    _PyJitRef cond, uint32_t limit, int truth,
                    int is_branch_edge)
{
    if (!truth || cond >= limit) {
        return;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    if (info->ntests == 0) {
        return;
    }
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    for (int ti = 0; ti < info->ntests; ti++) {
        uint8_t opnd = info->tests[ti].arg;
        if (opnd >= ci->nargs) {
            continue;
        }
        if (!mj_rc_fact_is_uncounted(info->tests[ti].fact, info->tests[ti].type)) {
            continue;
        }
        _PyJitRef a = ca[opnd];
        if (a < cond) {
            mj_rc_unc_mark_ref(w, a, is_branch_edge);
        }
    }
}

static void
mj_rc_unc_step_guard(MJRcUncWalk *w, const _PyJitIR *ir,
                     const _PyJitIns *ins, uint32_t k)
{
    _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
    mj_rc_unc_step_cond(w, ir, cond, k, 1, 0);
}

static void
mj_rc_unc_apply_term_effects(MJRcUncState *cur, const MJBlock *b,
                             uint64_t local_mask)
{
    if (b->term == MJ_TERM_CASES) {
        for (int ci = 0; ci < b->u.cases.ncases; ci++) {
            int16_t ps = b->u.cases.payload_slot[ci];
            if (ps >= 0 && ps < 64) {
                cur->tpl_unc &= ~(1ULL << ps);
            }
            int16_t ss = b->u.cases.second_slot[ci];
            if (ss >= 0 && ss < 64) {
                cur->tpl_unc &= ~(1ULL << ss);
            }
        }
        if (b->u.cases.drain_after ||
            mj_call_may_write_slots(b->u.cases.call_op))
        {
            const _PyJitOpInfo *cinfo = &_PyJit_Ops[b->u.cases.call_op];
            int is_direct = cinfo->binds_args || cinfo->dead_frame ||
                            _PyJitOp_WritesField(b->u.cases.call_op,
                                                 _PyJIT_FIELD_Frame_slots);
            cur->slot_unc &= is_direct ? 0ULL : ~local_mask;
        }
    }
    else if (b->term == MJ_TERM_SPEND_ARGS || b->term == MJ_TERM_ALLOC_INIT) {
        if (b->term == MJ_TERM_ALLOC_INIT) {
            int16_t rs = b->u.alloc_init.result_slot;
            if (rs >= 0 && rs < 64) {
                cur->tpl_unc &= ~(1ULL << rs);
            }
        }
        cur->slot_unc = 0;
    }
    else if (b->term == MJ_TERM_TAKE_ARGS) {
        cur->slot_unc = 0;
    }
}

/* Forward transfer of proven-uncounted Frame.slots[0..63] and Tpl[0..63] over
 * one hot block.  When `rewrite` is nonzero, eliminates own.Dup / own.Close on
 * proven-uncounted values (including return-epilogue closes after
 * frame.MarkDeparture and PEA-sunk TplLoad closes) and sets *out_used_in if
 * any rewrite depended on incoming cross-block state. */
static int
mj_rc_transfer_unc_block(MJMethod *m, MJBlock *b, const MJRcUncState *in_st,
                         MJRcUncState *out_st, MJRcUncBranchOut *br_out,
                         uint64_t local_mask, int rewrite,
                         const _PyJitFacts *facts, int *out_used_in)
{
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    uint8_t runc_stk[256];
    uint8_t rfrom_stk[256];
    int16_t rslot_stk[256];
    uint16_t rgen_stk[256];
    int16_t rtpl_stk[256];
    uint16_t rtgen_stk[256];
    MJRcUncWalk w = {
        .cur = *in_st,
        .in_slot_active = in_st->slot_unc,
        .in_tpl_active = in_st->tpl_unc,
        .runc = nins <= 256 ? runc_stk : _PyJitZone_Alloc(&m->zone, nins),
        .rfrom = nins <= 256 ? rfrom_stk : _PyJitZone_Alloc(&m->zone, nins),
        .rslot = nins <= 256 ? rslot_stk : _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int16_t)),
        .rgen = nins <= 256 ? rgen_stk : _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t)),
        .rtpl = nins <= 256 ? rtpl_stk : _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int16_t)),
        .rtgen = nins <= 256 ? rtgen_stk : _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t)),
    };
    if (w.runc == NULL || w.rfrom == NULL || w.rslot == NULL ||
        w.rgen == NULL || w.rtpl == NULL || w.rtgen == NULL)
    {
        *out_st = (MJRcUncState){0, 0};
        if (br_out != NULL) {
            br_out->has_true = 0;
            br_out->has_false = 0;
        }
        return 0;
    }
    for (int i = 0; i < 64; i++) {
        w.slot_src[i] = _PyJIT_NO_REF;
        w.tpl_src[i] = _PyJIT_NO_REF;
    }

    for (uint32_t k = 0; k < nins; k++) {
        w.runc[k] = 0;
        w.rfrom[k] = 0;
        w.rslot[k] = -1;
        w.rgen[k] = 0;
        w.rtpl[k] = -1;
        w.rtgen[k] = 0;
        const _PyJitIns *ins = &ir->ins[k];

        if (_PyMethodOpt_InsResultIsUncounted(ins)) {
            w.runc[k] = 1;
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
            w.frame_departed = 1;
            continue;
        }
        if (ins->op == _PyJIT_OP_trace_TplLoad && ins->rep == _PyJIT_REP_WORD &&
            ins->imm >= 0 && ins->imm < 64)
        {
            int t = (int)ins->imm;
            w.rtpl[k] = (int16_t)t;
            w.rtgen[k] = w.tpl_gen[t];
            if (w.cur.tpl_unc & (1ULL << t)) {
                w.runc[k] = 1;
                w.rfrom[k] = (w.in_tpl_active & (1ULL << t)) != 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
            ins->imm >= 0 && ins->imm < 64)
        {
            int t = (int)ins->imm;
            uint64_t tbit = 1ULL << t;
            w.tpl_gen[t]++;
            w.tpl_src[t] = _PyJIT_NO_REF;
            w.in_tpl_active &= ~tbit;
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[0];
            if (val < k && ir->ins[val].rep == _PyJIT_REP_WORD) {
                w.tpl_src[t] = val;
                if (w.runc[val]) {
                    w.cur.tpl_unc |= tbit;
                    if (w.rfrom[val]) {
                        w.in_tpl_active |= tbit;
                    }
                }
                else {
                    w.cur.tpl_unc &= ~tbit;
                }
            }
            else {
                w.cur.tpl_unc &= ~tbit;
            }
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl < 64) {
            w.rslot[k] = (int16_t)sl;
            w.rgen[k] = w.slot_gen[sl];
            if (w.cur.slot_unc & (1ULL << sl)) {
                w.runc[k] = 1;
                w.rfrom[k] = (w.in_slot_active & (1ULL << sl)) != 0;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl < 64) {
                uint64_t bit = 1ULL << sl;
                w.slot_gen[sl]++;
                w.slot_src[sl] = _PyJIT_NO_REF;
                w.in_slot_active &= ~bit;
                _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
                if (val < k) {
                    w.slot_src[sl] = val;
                    if (w.runc[val]) {
                        w.cur.slot_unc |= bit;
                        if (w.rfrom[val]) {
                            w.in_slot_active |= bit;
                        }
                    }
                    else {
                        w.cur.slot_unc &= ~bit;
                    }
                }
                else {
                    w.cur.slot_unc &= ~bit;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (v < k) {
                int is_unc = w.runc[v] ||
                    (facts != NULL && _PyJitFacts_Uncounted(facts, v, k));
                w.runc[k] = (uint8_t)is_unc;
                w.rfrom[k] = w.runc[v] ? w.rfrom[v] : 0;
                w.rslot[k] = w.rslot[v];
                w.rgen[k] = w.rgen[v];
                w.rtpl[k] = w.rtpl[v];
                w.rtgen[k] = w.rtgen[v];
                if (rewrite && is_unc) {
                    mj_replace_ref(b, (_PyJitRef)k, v);
                    mj_erase_ins(ir, k);
                    b->annot_flags |= MJ_ANNOT_F_RC_ELIDED;
                    m->rc_ops_elided++;
                    w.changed = 1;
                    if (w.runc[v] && w.rfrom[v]) {
                        w.used_in = 1;
                    }
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            int is_unc = (v < k) &&
                (w.runc[v] || (facts != NULL && _PyJitFacts_Uncounted(facts, v, k)));
            if (is_unc) {
                if (rewrite) {
                    mj_erase_ins(ir, k);
                    b->annot_flags |= MJ_ANNOT_F_RC_ELIDED;
                    m->rc_ops_elided++;
                    w.changed = 1;
                    if (w.runc[v] && w.rfrom[v]) {
                        w.used_in = 1;
                    }
                }
                continue;
            }
            if (_PyJitClose_MayInvokeDealloc(ins) &&
                !(w.frame_departed && (ins->imm & _PyJIT_CLOSE_NODRAIN)))
            {
                mj_rc_unc_kill_slots(&w, local_mask);
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
            mj_rc_unc_step_guard(&w, ir, ins, k);
            continue;
        }
        if (ins->op == _PyJIT_OP_val_UntagIndex && ins->nargs == 1) {
            _PyJitRef a = _PyJitIR_Operands(ir, ins)[0];
            if (a < k) {
                mj_rc_unc_mark_ref(&w, a, 0);
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots)
        {
            mj_rc_unc_kill_slots(&w, (ins->imm >= 0 && ins->imm < 64)
                                     ? (1ULL << ins->imm) : ~0ULL);
            continue;
        }
        if (_PyMethodEffects_InsMayWriteFrameSlots(ir, ins)) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            int is_direct = info->binds_args || info->dead_frame ||
                            _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                            _PyJitOp_IsRawMem(ins->op);
            mj_rc_unc_kill_slots(&w, is_direct ? ~0ULL : local_mask);
        }
    }

    mj_rc_unc_apply_term_effects(&w.cur, b, local_mask);

    *out_st = w.cur;
    if (br_out != NULL) {
        br_out->has_true = 0;
        br_out->has_false = 0;
        if (b->term == MJ_TERM_BRANCH && b->u.branch.cond < nins &&
            b->succ[0] >= 0 && b->succ[1] >= 0 && b->succ[0] != b->succ[1])
        {
            MJRcUncState base = w.cur;
            mj_rc_unc_step_cond(&w, ir, b->u.branch.cond, nins, 0, 1);
            if (w.cur.slot_unc != base.slot_unc || w.cur.tpl_unc != base.tpl_unc) {
                br_out->has_false = 1;
                br_out->st_false = w.cur;
            }
            w.cur = base;
            mj_rc_unc_step_cond(&w, ir, b->u.branch.cond, nins, 1, 1);
            if (w.cur.slot_unc != base.slot_unc || w.cur.tpl_unc != base.tpl_unc) {
                br_out->has_true = 1;
                br_out->st_true = w.cur;
            }
        }
    }
    if (out_used_in != NULL) {
        *out_used_in = w.used_in;
    }
    return w.changed;
}

static int
mj_rc_pred_is_pure_branch_arm(const MJBlock *p, uint32_t bi, int arm)
{
    if (p->term != MJ_TERM_BRANCH || p->succ[0] == p->succ[1] ||
        p->succ[arm] != (int32_t)bi)
    {
        return 0;
    }
    for (uint16_t g = 0; g < p->nguards; g++) {
        if (p->guard_targets[g] == (int32_t)bi) {
            return 0;
        }
    }
    int32_t aux[MJ_AUX_COUNT];
    (void)_PyMethodOpt_BlockAuxEdges(p, aux);
    for (int ai = 0; ai < MJ_AUX_COUNT; ai++) {
        if (aux[ai] == (int32_t)bi) {
            return 0;
        }
    }
    return 1;
}

static MJRcUncState
mj_rc_compute_block_in(const MJMethod *m, const MJDomTree *dt, uint32_t bi,
                       const uint8_t *computed, const MJRcUncState *in_st,
                       const MJRcUncState *out_st,
                       const MJRcUncBranchOut *br_out, int widen,
                       int *any_skipped)
{
    MJRcUncState cur_in = {0, 0};
    if (dt->is_must_ext[bi]) {
        mj_rc_seed_entry_uncounted(m, dt, bi, &cur_in);
        return cur_in;
    }
    if (dt->is_jw_hdr[bi]) {
        /* Only reuse facts already guarded by ext_H at Jump.Warm headers. */
        if (m->blocks[bi].no_ext_entry) {
            cur_in.slot_unc = m->blocks[bi].always_uncounted_slots |
                              m->blocks[bi].always_int_slots |
                              m->blocks[bi].always_float_slots;
        }
        return cur_in;
    }
    int have = 0;
    if (dt->is_cold_rejoin[bi]) {
        if (dt->cold_rejoin_safe == NULL || !dt->cold_rejoin_safe[bi]) {
            return cur_in;
        }
        uint32_t d = (uint32_t)((dt->cold_rejoin_dom != NULL)
            ? dt->cold_rejoin_dom[bi] : dt->idom[bi]);
        if (!computed[d]) {
            *any_skipped = 1;
            return cur_in;
        }
        cur_in.slot_unc = dt->cold_rejoin_from_out[bi]
            ? out_st[d].slot_unc : in_st[d].slot_unc;
        cur_in.slot_unc &= ~mj_slotset_lo_mask(&dt->cold_kill_slots[bi]);
        cur_in.tpl_unc = 0;
        have = 1;
    }
    for (uint32_t pi = dt->pred_off[bi]; pi < dt->pred_off[bi + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root) {
            return (MJRcUncState){0, 0};
        }
        if (m->blocks[p].is_cold) {
            continue;
        }
        if (!computed[p]) {
            *any_skipped = 1;
            continue;
        }
        MJRcUncState ps = out_st[p];
        if (br_out != NULL) {
            const MJBlock *pb = &m->blocks[p];
            if (br_out[p].has_true && mj_rc_pred_is_pure_branch_arm(pb, bi, 0)) {
                ps = br_out[p].st_true;
            }
            else if (br_out[p].has_false && mj_rc_pred_is_pure_branch_arm(pb, bi, 1)) {
                ps = br_out[p].st_false;
            }
        }
        if (!have) {
            cur_in = ps;
            have = 1;
        }
        else {
            cur_in.slot_unc &= ps.slot_unc;
            cur_in.tpl_unc &= ps.tpl_unc;
        }
    }
    if (widen && have && dt->loop_id_of_hdr != NULL) {
        int16_t lid = dt->loop_id_of_hdr[bi];
        if (lid >= 0) {
            cur_in.slot_unc &= ~mj_slotset_lo_mask(&dt->loop_writes_slot[lid]);
            cur_in.tpl_unc = 0;
        }
    }
    return cur_in;
}

static int
mj_rc_compute_unc_df(MJMethod *m, const MJDomTree *dt, uint64_t local_mask,
                     MJRcUncState *in_st, MJRcUncState *out_st)
{
    uint32_t nb = dt->nb;
    uint8_t *computed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    MJRcUncBranchOut *br_out = _PyJitZone_Alloc(
        &m->zone, (size_t)nb * sizeof(MJRcUncBranchOut));
    if (computed == NULL || br_out == NULL) {
        return 0;
    }
    memset(computed, 0, (size_t)nb);
    for (int iter = 0; iter < 6; iter++) {
        int widen = (iter >= 3);
        int df_changed = 0;
        int any_skipped = 0;
        for (uint32_t ri = 1; ri < dt->nrpo; ri++) {
            uint32_t bi = dt->rpo_order[ri];
            MJRcUncState cur_in = mj_rc_compute_block_in(
                m, dt, bi, computed, in_st, out_st, br_out, widen, &any_skipped);
            int was_comp = computed[bi];
            if (was_comp && in_st[bi].slot_unc == cur_in.slot_unc &&
                in_st[bi].tpl_unc == cur_in.tpl_unc)
            {
                continue;
            }
            in_st[bi] = cur_in;
            df_changed = 1;
            MJRcUncState next_out;
            MJRcUncBranchOut next_br = {0};
            (void)mj_rc_transfer_unc_block(m, &m->blocks[bi], &in_st[bi],
                                           &next_out, &next_br, local_mask,
                                           0, NULL, NULL);
            if (!was_comp || out_st[bi].slot_unc != next_out.slot_unc ||
                out_st[bi].tpl_unc != next_out.tpl_unc ||
                br_out[bi].has_true != next_br.has_true ||
                br_out[bi].has_false != next_br.has_false ||
                (next_br.has_true &&
                 (br_out[bi].st_true.slot_unc != next_br.st_true.slot_unc ||
                  br_out[bi].st_true.tpl_unc != next_br.st_true.tpl_unc)) ||
                (next_br.has_false &&
                 (br_out[bi].st_false.slot_unc != next_br.st_false.slot_unc ||
                  br_out[bi].st_false.tpl_unc != next_br.st_false.tpl_unc)))
            {
                out_st[bi] = next_out;
                br_out[bi] = next_br;
                computed[bi] = 1;
            }
        }
        if (!df_changed && !any_skipped) {
            return 1;
        }
    }
    return 0;
}

static int
mj_rc_mark_no_ext_entries(MJMethod *m, const MJDomTree *dt,
                          const MJRcUncState *in_st, const uint8_t *used_cross)
{
    uint32_t nb = dt->nb;
    uint8_t *vis = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *q = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (vis == NULL || q == NULL) {
        return 0;
    }
    memset(vis, 0, (size_t)nb);
    uint32_t qh = 0, qt = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        int rejoin_ok = !dt->is_cold_rejoin[bi] ||
            (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[bi]);
        if (used_cross[bi] && !dt->is_must_ext[bi] && !dt->is_jw_hdr[bi] &&
            rejoin_ok && (in_st[bi].slot_unc != 0 || in_st[bi].tpl_unc != 0))
        {
            vis[bi] = 1;
            q[qt++] = bi;
        }
    }
    int cfg_changed = 0;
    while (qh < qt) {
        uint32_t u = q[qh++];
        if (m->blocks[u].py_word >= 0 && !m->blocks[u].no_ext_entry) {
            m->blocks[u].no_ext_entry = 1;
            cfg_changed = 1;
        }
        for (uint32_t pi = dt->pred_off[u]; pi < dt->pred_off[u + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            int p_ok = (p < nb && !m->blocks[p].is_cold) &&
                (!dt->is_cold_rejoin[p] ||
                 (dt->cold_rejoin_safe != NULL && dt->cold_rejoin_safe[p]));
            if (p_ok && !vis[p] && !dt->is_must_ext[p] && !dt->is_jw_hdr[p] &&
                (in_st[p].slot_unc != 0 || in_st[p].tpl_unc != 0))
            {
                vis[p] = 1;
                q[qt++] = p;
            }
        }
        if (dt->is_cold_rejoin[u] && dt->cold_rejoin_safe != NULL &&
            dt->cold_rejoin_safe[u])
        {
            int32_t d = (dt->cold_rejoin_dom != NULL)
                ? dt->cold_rejoin_dom[u] : dt->idom[u];
            if (d >= 0 && (uint32_t)d < nb && !vis[d] &&
                !dt->is_must_ext[d] && !dt->is_jw_hdr[d] &&
                (!dt->is_cold_rejoin[d] || dt->cold_rejoin_safe[d]) &&
                (in_st[d].slot_unc != 0 || in_st[d].tpl_unc != 0))
            {
                vis[d] = 1;
                q[qt++] = (uint32_t)d;
            }
        }
    }
    return cfg_changed;
}

static int
mj_rc_post_ref_uncounted(const MJBlock *b, const _PyJitIR *ir,
                         const _PyJitFacts *facts, _PyJitRef v, uint32_t at)
{
    if (v >= ir->nins) {
        return 0;
    }
    if (facts != NULL && _PyJitFacts_Uncounted(facts, v, at)) {
        return 1;
    }
    const _PyJitIns *vi = &ir->ins[v];
    if (_PyMethodOpt_InsResultIsUncounted(vi)) {
        return 1;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, vi, &sl) && sl >= 0 && sl < 64 &&
        ((b->always_uncounted_slots | b->always_int_slots |
          b->always_float_slots) & (1ULL << sl)) != 0)
    {
        return 1;
    }
    return 0;
}

/* Post-dom_opt / post-PEA / post-fwd_slots type-aware RC elision pass:
 * Runs a cross-block proven-uncounted must-analysis over Frame.slots[0..63]
 * and Tpl[0..63] (preserving slot facts across _PyJIT_CLOSE_NODRAIN closes
 * after frame.MarkDeparture in unobserved return epilogues), combines with
 * per-block _PyJitFacts and always_{uncounted,int,float}_slots to eliminate
 * remaining own.Dup / own.Close on proven-uncounted values, and retries
 * intra-block Dup/Close cancellation exposed by PEA / fwd_slots. */
int
_PyMethodPass_ElideRcPost(MJMethod *m, MJPassCtx *ctx)
{
    uint32_t orig_nb = m->nblocks;
    if (orig_nb == 0 || m->code == NULL) {
        return MJ_PASS_UNCHANGED;
    }
    MJDomTree local_dt;
    const MJDomTree *dt = NULL;
    if (ctx->valid_an & MJ_AN_DOM) {
        dt = &ctx->dt;
    }
    else if (orig_nb >= 3) {
        int built = _PyMethodOpt_DomBuild(m, &local_dt, MJ_DOM_F_FULL);
        if (built < 0) {
            return -1;
        }
        if (built > 0) {
            dt = &local_dt;
        }
    }
    const uint8_t *reach = (dt != NULL) ? dt->reach : NULL;
    int nfixed = _PyCode_IRFixed(m->code);
    uint64_t local_mask = (nfixed >= 64) ? ~0ULL
        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));

    MJRcUncState *in_st = NULL;
    MJRcUncState *out_st = NULL;
    uint8_t *used_cross = NULL;
    int have_df = 0;
    if (dt != NULL && dt->nb == orig_nb) {
        in_st = _PyJitZone_Alloc(&m->zone, (size_t)orig_nb * sizeof(MJRcUncState));
        out_st = _PyJitZone_Alloc(&m->zone, (size_t)orig_nb * sizeof(MJRcUncState));
        used_cross = _PyJitZone_Alloc(&m->zone, (size_t)orig_nb);
        if (in_st != NULL && out_st != NULL && used_cross != NULL) {
            memset(used_cross, 0, (size_t)orig_nb);
            have_df = mj_rc_compute_unc_df(m, dt, local_mask, in_st, out_st);
        }
    }

    int any_changed = 0;
    int any_cross = 0;
    int cfg_changed = 0;

    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if ((reach != NULL && !reach[bi]) || m->blocks[bi].is_cold) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        _PyJitIR *ir = b->ir;
        int has_dup = 0, has_close = 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            uint16_t op = ir->ins[k].op;
            if (op == _PyJIT_OP_own_Dup) {
                has_dup = 1;
            }
            else if (op == _PyJIT_OP_own_Close) {
                has_close = 1;
            }
        }
        if (!has_dup && !has_close) {
            continue;
        }
        _PyJitFacts facts;
        int have_facts = (_PyJitFacts_Build(&facts, ir) == 0);
        if (have_facts && (b->always_int_slots | b->always_float_slots) != 0) {
            for (uint32_t k = 0; k < ir->nins; k++) {
                int sl = -1;
                if (mj_is_cur_frame_slot_load(ir, &ir->ins[k], &sl) &&
                    sl >= 0 && sl < 64)
                {
                    if (b->always_int_slots & (1ULL << sl)) {
                        _PyJitFacts_SeedFact(&facts, (_PyJitRef)k, _PyJIT_FACT_INLINE_INT);
                    }
                    else if (b->always_float_slots & (1ULL << sl)) {
                        _PyJitFacts_SeedFact(&facts, (_PyJitRef)k, _PyJIT_FACT_INLINE_FLOAT);
                    }
                }
            }
        }
        int bchg = 0;
        if (have_df) {
            MJRcUncState tmp_out;
            int used_in = 0;
            if (mj_rc_transfer_unc_block(m, b, &in_st[bi], &tmp_out, NULL,
                                         local_mask, 1,
                                         have_facts ? &facts : NULL,
                                         &used_in))
            {
                bchg = 1;
                if (used_in) {
                    used_cross[bi] = 1;
                    any_cross = 1;
                }
            }
        }
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
                _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
                if (mj_rc_post_ref_uncounted(b, ir, have_facts ? &facts : NULL, v, k)) {
                    mj_replace_ref(b, (_PyJitRef)k, v);
                    mj_erase_ins(ir, k);
                    b->annot_flags |= MJ_ANNOT_F_RC_ELIDED;
                    m->rc_ops_elided++;
                    bchg = 1;
                }
            }
            else if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
                _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
                if (mj_rc_post_ref_uncounted(b, ir, have_facts ? &facts : NULL, v, k)) {
                    mj_erase_ins(ir, k);
                    b->annot_flags |= MJ_ANNOT_F_RC_ELIDED;
                    m->rc_ops_elided++;
                    bchg = 1;
                }
            }
        }
        MJGuardFixupList fl = {.n = 0};
        if (has_dup) {
            for (int pass = 0; pass < 4; pass++) {
                int p_chg = 0;
                const _PyJitFacts *pf = (pass == 0 && have_facts) ? &facts : NULL;
                for (uint32_t k = 0; k < ir->nins; k++) {
                    if (ir->ins[k].op != _PyJIT_OP_own_Dup || ir->ins[k].nargs != 1) {
                        continue;
                    }
                    if (mj_try_cancel_intra_dup(b, k, nfixed, pf, &fl)) {
                        b->annot_flags |= MJ_ANNOT_F_RC_ELIDED;
                        m->rc_ops_elided++;
                        bchg = 1;
                        p_chg = 1;
                    }
                    else if (mj_try_cancel_tpl_transfer(b, k, &fl)) {
                        b->annot_flags |= MJ_ANNOT_F_RC_ELIDED;
                        m->rc_ops_elided += 2;
                        bchg = 1;
                        p_chg = 1;
                    }
                    else if (mj_try_cancel_tpl_temp_dup(b, k, pf, &fl)) {
                        b->annot_flags |= MJ_ANNOT_F_RC_ELIDED;
                        m->rc_ops_elided++;
                        bchg = 1;
                        p_chg = 1;
                    }
                }
                if (!p_chg) {
                    break;
                }
            }
        }
        if (fl.n > 0) {
            if (mj_apply_guard_fixups(m, bi, &fl) < 0) {
                return -1;
            }
            bchg = 1;
        }
        if (bchg) {
            _PyMethodOpt_DceBlock(&m->zone, b);
            any_changed = 1;
        }
    }
    if (have_df && any_cross) {
        if (mj_rc_mark_no_ext_entries(m, dt, in_st, used_cross)) {
            cfg_changed = 1;
        }
    }
    if (!any_changed && !cfg_changed) {
        return MJ_PASS_UNCHANGED;
    }
    return (m->nblocks != orig_nb || cfg_changed)
        ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
        : MJ_PASS_CHANGED_IR;
}


#endif  /* _PY_JIT_SUPPORTED */
