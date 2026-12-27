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
#include "cfg_iter.h"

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
    return _PyJitIR_InsWritesNonFrame(ins);
}

static int
mj_slot_unwritten(const _PyJitIR *ir, int slot, uint32_t after_k, uint32_t end_k)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t j = after_k + 1; j < end_k; j++) {
        const _PyJitIns *ins = &sp.ins[j];
        int s = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &s)) {
            if (s == slot) {
                return 0;
            }
            continue;
        }
        if (mj_is_frame_slot_addr_for(ins, slot)) {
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
        if (mj_ins_may_write_frame_slots(ir, ins)) {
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
    JitInsSpan sp = _PyJitIR_Span(ir);
    int is_zero = 1;
    for (uint32_t k = 0; k < st_k; k++) {
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, &sp.ins[k], &sl) && sl == temp_slot) {
            _PyJitRef val = _PyJitSpan_Operands(sp, &sp.ins[k])[1];
            is_zero = (val < sp.n &&
                       sp.ins[val].op == _PyJIT_OP_core_Const &&
                       sp.ins[val].imm == 0);
        }
    }
    return is_zero;
}

static int
mj_tpl_unwritten(const _PyJitIR *ir, int tpl_slot, uint32_t after_k, uint32_t end_k)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t j = after_k + 1; j < end_k; j++) {
        const _PyJitIns *ins = &sp.ins[j];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->imm == tpl_slot) {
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
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t j = (uint32_t)r + 1; j < dup_k; j++) {
        const _PyJitIns *ins = &sp.ins[j];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            _PyJitSpan_Operands(sp, ins)[0] == r &&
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
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (s >= sp.n) {
        return 0;
    }
    const _PyJitIns *si = &sp.ins[s];
    if (si->op == _PyJIT_OP_core_Const && si->rep == _PyJIT_REP_WORD) {
        for (uint32_t j = dup_k + 1; j < end_k; j++) {
            const _PyJitIns *ji = &sp.ins[j];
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
    if (si->op == _PyJIT_OP_tpl_Load && si->rep == _PyJIT_REP_WORD &&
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
         _PyJit_Fields[si->field].owned) ||
        si->op == _PyJIT_OP_mem_Load64) {
        uint32_t min_base = (uint32_t)s;
        if (si->op == _PyJIT_OP_obj_LoadField && si->nargs >= 1) {
            _PyJitRef base = _PyJitSpan_Operands(sp, si)[0];
            for (int depth = 0; depth < 8 && base < sp.n; depth++) {
                const _PyJitIns *bi = &sp.ins[base];
                if (bi->op == _PyJIT_OP_obj_AddressAt && bi->nargs >= 1) {
                    base = _PyJitSpan_Operands(sp, bi)[0];
                }
                else if ((bi->op == _PyJIT_OP_val_AsObject ||
                          bi->op == _PyJIT_OP_own_Dup) && bi->nargs == 1) {
                    base = _PyJitSpan_Operands(sp, bi)[0];
                }
                else if (bi->op == _PyJIT_OP_obj_LoadField && bi->nargs >= 1 &&
                         bi->field < _PyJIT_FIELD_COUNT &&
                         _PyJit_Fields[bi->field].owned)
                {
                    if ((uint32_t)base < min_base) {
                        min_base = (uint32_t)base;
                    }
                    base = _PyJitSpan_Operands(sp, bi)[0];
                }
                else {
                    break;
                }
            }
            if (base >= sp.n) {
                return 0;
            }
            int obj_slot = -1;
            const _PyJitIns *ri = &sp.ins[base];
            if (mj_is_cur_frame_slot_load(ir, ri, &obj_slot)) {
                int slot_ok = (obj_slot != temp_slot &&
                               mj_slot_unwritten(ir, obj_slot, (uint32_t)base, end_k));
                if (!slot_ok &&
                    !mj_ref_pinned_in_tpl(ir, base, dup_k, end_k, temp_tpl))
                {
                    return 0;
                }
            }
            else if (ri->op == _PyJIT_OP_tpl_Load &&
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
            if (_PyMethodOpt_OpWritesNonFrameMem(&sp.ins[j])) {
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
mj_elide_block_uncounted(MJMethod *m, JitBlockId bid, const _PyJitFacts *facts)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    JitRewriter *rw = NULL;
    int changed = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
            if (_PyJitFacts_Uncounted(facts, v, k)) {
                if (rw == NULL) {
                    rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                    if (rw == NULL) {
                        m->failed = 1;
                        return changed;
                    }
                }
                _PyJitRw_Replace(rw, (_PyJitRef)k, v);
                _PyJitRw_Erase(rw, k);
                changed = 1;
            }
        }
        else if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
            if (_PyJitFacts_Uncounted(facts, v, k)) {
                if (rw == NULL) {
                    rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                    if (rw == NULL) {
                        m->failed = 1;
                        return changed;
                    }
                }
                _PyJitRw_Erase(rw, k);
                changed = 1;
            }
        }
    }
    if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
        m->failed = 1;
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
    JitInsSpan sp = _PyJitIR_Span(ir);
    int ng = 0;
    for (uint32_t k = lo_excl + 1; k <= hi_incl && k < sp.n; k++) {
        if (sp.ins[k].snap != _PyJIT_NO_SNAP) {
            if (ng >= max_g) {
                return -1;
            }
            out_g[ng++] = sp.ins[k].snap;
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
    JitBlockId bid = jit_block_id((int32_t)bi);
    uint8_t handled[MJ_MAX_BLOCK_GUARDS] = {0};
    for (int i = 0; i < fl->n; i++) {
        uint16_t g = fl->items[i].guard_idx;
        if (g >= MJ_MAX_BLOCK_GUARDS || handled[g]) {
            continue;
        }
        MJTarget orig_tgt = _PyMethodCfg_GuardTargetEx(m, bid, g);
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
         * block bi with the exact same orig_tgt, origin word, and fixup sequence. */
        JitBlockId fix_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, bid);
        if (!jit_block_is_valid(fix_bid)) {
            return -1;
        }
        uint32_t fix_pw = mj_guard_origin_word(m, bid, g);
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, fix_bid.v, fix_pw, MJ_FRAME_LIVE, NULL);
        for (int fi = 0; fi < ngfix; fi++) {
            const MJGuardFixup *fx = &gfix[fi];
            if (fx->kind == MJ_FIXUP_INPLACE_TPL_DUP) {
                _PyJitRef v = _PyMethodJit_BeLoadTpl(
                    &fbe, jit_tpl_slot((uint16_t)fx->temp_slot), _PyJIT_REP_WORD);
                _PyJitRef d = _PyMethodJit_BeDup(&fbe, v);
                _PyMethodJit_BeStoreTpl(&fbe, jit_tpl_slot((uint16_t)fx->temp_slot), d);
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
        _PyMethodCfg_SetJumpTarget(m, fix_bid, orig_tgt);
        if (m->failed) {
            return -1;
        }
        _PyMethodCfg_SetGuardTarget(m, bid, g, fix_bid);
        handled[g] = 1;

        /* Share fix_bid with other guards in bi having identical
         * (orig_tgt, origin word, gfix). */
        for (int oi = i + 1; oi < fl->n; oi++) {
            uint16_t og = fl->items[oi].guard_idx;
            if (og >= MJ_MAX_BLOCK_GUARDS || handled[og] ||
                !mj_target_eq(_PyMethodCfg_GuardTargetEx(m, bid, og), orig_tgt) ||
                mj_guard_origin_word(m, bid, og) != fix_pw) {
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
                _PyMethodCfg_SetGuardTarget(m, bid, og, fix_bid);
                handled[og] = 1;
            }
        }
    }
    return 0;
}

static int
mj_cases_term_borrows_ref(const MJMethod *m, JitBlockId bid, _PyJitRef ref)
{
    if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_CASES) {
        return 0;
    }
    const MJTermCases *cases = _PyMethodCfg_TermCases(m, bid);
    if (cases->call_out_slot == ref) {
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[cases->call_op];
    for (int i = 0; i < cases->call_nargs; i++) {
        if (cases->call_args[i] == ref && (info->spends & (1u << i))) {
            return 0;
        }
    }
    return 1;
}

static int
mj_dup_uses_borrowing(const MJMethod *m, JitBlockId bid, _PyJitRef ref,
                      uint32_t limit_k, int32_t allow_store_k,
                      int32_t allow_close_k, int allow_cases_term)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (mj_ref_used_by_term(m, bid, ref) &&
        !(allow_cases_term && mj_cases_term_borrows_ref(m, bid, ref))) {
        return 0;
    }
    for (uint32_t k = (uint32_t)ref + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->keeper == ref && k >= limit_k) {
            return 0;
        }
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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

static JitRewriter *
mj_rc_ensure_rewriter(MJMethod *m, JitBlockId bid, JitRewriter **rw_p)
{
    if (*rw_p == NULL) {
        *rw_p = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
        if (*rw_p == NULL) {
            m->failed = 1;
        }
    }
    return *rw_p;
}

/* Case 2: uncounted-guarded temp dup (e.g. GetAttr -> Dup -> Store #t ->
 * Guard ExactBool/BothInlineInt). Defer own.Dup to cold guard fixups in
 * (st_k .. u_from - 1]; hot path stores s directly. */
static int
mj_try_cancel_uncounted_temp_dup(MJMethod *m, JitBlockId bid,
                                 const _PyJitIR *ir, JitInsSpan sp,
                                 uint32_t dup_k, _PyJitRef s, uint32_t st_k,
                                 int temp_slot, uint32_t u_from,
                                 MJGuardFixupList *fl)
{
    uint32_t u_guard = u_from - 1;
    uint8_t rkind = 0;
    int16_t rslot = -1;
    int64_t rconst = 0;
    int ok = mj_source_holds(ir, s, dup_k, u_guard, temp_slot, &rkind, &rslot, &rconst);
    for (uint32_t k = st_k + 1; ok && k < u_from; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl == temp_slot || _PyJitSpan_Operands(sp, ins)[1] == (_PyJitRef)dup_k) {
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
            const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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
    int ng = ok ? mj_collect_guards_in_range(ir, st_k, u_guard, guards, MJ_MAX_GUARD_FIXUPS) : -1;
    if (!ok || ng < 0 || fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        m->failed = 1;
        return 0;
    }
    for (int gi = 0; gi < ng; gi++) {
        mj_fixup_add(fl, guards[gi], (int16_t)temp_slot,
                     MJ_FIXUP_INPLACE_DUP, -1, 0);
    }
    _PyJitRw_Replace(rw, (_PyJitRef)dup_k, s);
    _PyJitRw_Erase(rw, dup_k);
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        m->failed = 1;
        return 0;
    }
    return 1;
}

/* Check whether temp slot t is stored from dup_k at st_k, then retired
 * (cleared to 0 at clr_k + closed at close_k) later in the same block. */
static int
mj_try_cancel_intra_dup(MJMethod *m, JitBlockId bid, uint32_t dup_k, int nfixed,
                        const _PyJitFacts *facts, MJGuardFixupList *fl)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int is_cold = _PyMethodCfg_IsCold(m, bid);
    _PyJitRef s = _PyJitSpan_Operands(sp, &sp.ins[dup_k])[0];
    if (s >= dup_k || sp.ins[s].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    /* Unwrap own.Dup chains so replacing dup_k never reuses an owned SSA
     * temporary (which would violate single-consume SSA ownership). */
    while (sp.ins[s].op == _PyJIT_OP_own_Dup && sp.ins[s].nargs == 1) {
        _PyJitRef inner = _PyJitSpan_Operands(sp, &sp.ins[s])[0];
        if (inner >= s) {
            return 0;
        }
        s = inner;
    }
    if (sp.ins[s].own == _PyJIT_OWN_OWNED || sp.ins[s].rep != _PyJIT_REP_WORD) {
        return 0;
    }

    /* Case 1: direct own.Dup(s) ... own.Close(dup_k) with no store/guard */
    int32_t st_k = -1;
    int temp_slot = -1;
    int32_t direct_close_k = -1;
    for (uint32_t k = dup_k + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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
            mj_dup_uses_borrowing(m, bid, (_PyJitRef)dup_k, (uint32_t)direct_close_k,
                                  -1, direct_close_k, 0) &&
            mj_source_holds(ir, s, dup_k, (uint32_t)direct_close_k, -1,
                            &rkind, &rslot, &rconst)) {
            JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
            if (rw == NULL) {
                m->failed = 1;
                return 0;
            }
            _PyJitRw_Replace(rw, (_PyJitRef)dup_k, s);
            _PyJitRw_Erase(rw, dup_k);
            _PyJitRw_Erase(rw, (uint32_t)direct_close_k);
            if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
                m->failed = 1;
                return 0;
            }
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

    /* Case 2: uncounted-guarded temp dup. */
    uint32_t u_from = (facts != NULL && !is_cold)
        ? _PyJitFacts_UncountedFrom(facts, (_PyJitRef)dup_k) : UINT32_MAX;
    if (u_from > (uint32_t)st_k + 1 && u_from <= sp.n &&
        mj_try_cancel_uncounted_temp_dup(m, bid, ir, sp, dup_k, s,
                                         (uint32_t)st_k, temp_slot, u_from, fl))
    {
        return 1;
    }

    /* Case 3: temp-slot intra-block dup -> store #t -> ... -> load #t +
     * clear/overwrite #t + close (supports both zero-clear and non-zero
     * overwrites such as chained subscript/attribute accesses). */
    int32_t clr_k = -1, ld_k = -1, close_k = -1, first_other_close = -1;
    int is_zero_clear = 0;
    for (uint32_t k = (uint32_t)st_k + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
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
                _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
                if (clr_k < 0 && val < sp.n &&
                    val != (_PyJitRef)dup_k &&
                    (ld_k < 0 || val != (_PyJitRef)ld_k))
                {
                    clr_k = (int32_t)k;
                    is_zero_clear = (sp.ins[val].op == _PyJIT_OP_core_Const &&
                                     sp.ins[val].imm == 0);
                }
                else {
                    return 0;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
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
    if (!mj_dup_uses_borrowing(m, bid, (_PyJitRef)dup_k, hold_end, st_k, close_k, 0)) {
        return 0;
    }
    if (ld_k >= 0 &&
        !mj_dup_uses_borrowing(m, bid, (_PyJitRef)ld_k, hold_end, -1, close_k, 0)) {
        return 0;
    }
    uint16_t guards[MJ_MAX_GUARD_FIXUPS];
    int ng = mj_collect_guards_in_range(ir, (uint32_t)st_k, (uint32_t)clr_k, guards, MJ_MAX_GUARD_FIXUPS);
    if (ng < 0 || (ng > 0 && is_cold) || fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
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
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        m->failed = 1;
        return 0;
    }
    for (int gi = 0; gi < ng; gi++) {
        uint8_t fk = can_drop_store ? rkind : MJ_FIXUP_INPLACE_DUP;
        mj_fixup_add(fl, guards[gi], (int16_t)temp_slot, fk, rslot, rconst);
    }
    if (ld_k >= 0) {
        _PyJitRw_Replace(rw, (_PyJitRef)ld_k, s);
        _PyJitRw_Erase(rw, (uint32_t)ld_k);
    }
    _PyJitRw_Replace(rw, (_PyJitRef)dup_k, s);
    _PyJitRw_Erase(rw, dup_k);
    _PyJitRw_Erase(rw, (uint32_t)close_k);
    if (can_drop_store) {
        _PyJitRw_Erase(rw, (uint32_t)st_k);
        if (is_zero_clear) {
            _PyJitRw_Erase(rw, (uint32_t)clr_k);
        }
    }
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        m->failed = 1;
        return 0;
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
mj_try_cancel_tpl_transfer(MJMethod *m, JitBlockId bid, uint32_t dup_k,
                           MJGuardFixupList *fl)
{
    if (_PyMethodCfg_IsCold(m, bid)) {
        return 0;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    _PyJitRef ld_k = _PyJitSpan_Operands(sp, &sp.ins[dup_k])[0];
    if (ld_k >= dup_k ||
        sp.ins[ld_k].op != _PyJIT_OP_tpl_Load ||
        sp.ins[ld_k].rep != _PyJIT_REP_WORD ||
        sp.ins[ld_k].own != _PyJIT_OWN_NONE ||
        sp.ins[ld_k].imm < 0 || sp.ins[ld_k].imm >= 64)
    {
        return 0;
    }
    int src_tpl = (int)sp.ins[ld_k].imm;

    /* No guard, overwrite of src_tpl, or close of ld_k between ld_k and dup_k. */
    for (uint32_t k = (uint32_t)ld_k + 1; k < dup_k; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_tpl_Store && ins->imm == src_tpl) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1 &&
            _PyJitSpan_Operands(sp, ins)[0] == ld_k)
        {
            return 0;
        }
    }

    /* Find unique consuming trace.TplStore(dup_k, #dst_tpl) with no prior guard
     * or release. */
    int32_t dst_st_k = -1;
    int dst_tpl = -1;
    for (uint32_t k = dup_k + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            _PyJitSpan_Operands(sp, ins)[0] == (_PyJitRef)dup_k)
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
            (ins->op == _PyJIT_OP_tpl_Store && ins->imm == src_tpl))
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
    for (uint32_t k = (uint32_t)dst_st_k + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1) {
            if (ins->imm == dst_tpl) {
                return 0;
            }
            if (ins->imm == src_tpl) {
                _PyJitRef nv = _PyJitSpan_Operands(sp, ins)[0];
                if (ovw_k >= 0 || nv == ld_k || nv == (_PyJitRef)dup_k ||
                    (old_k >= 0 && nv == (_PyJitRef)old_k))
                {
                    return 0;
                }
                ovw_k = (int32_t)k;
                continue;
            }
        }
        if (ins->op == _PyJIT_OP_tpl_Load && ins->imm == src_tpl) {
            if (ovw_k >= 0 || old_k >= 0) {
                return 0;
            }
            old_k = (int32_t)k;
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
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
    if (!mj_dup_uses_borrowing(m, bid, (_PyJitRef)dup_k, (uint32_t)ovw_k,
                               dst_st_k, -1, 0))
    {
        return 0;
    }
    /* ld_k must not be used after ovw_k (except close_k) or in terminator,
     * and old_k (if present) must only be used by close_k. */
    if (mj_ref_used_by_term(m, bid, ld_k) ||
        (old_k >= 0 && mj_ref_used_by_term(m, bid, (_PyJitRef)old_k)))
    {
        return 0;
    }
    for (uint32_t k = (uint32_t)ld_k + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->keeper == ld_k && k >= (uint32_t)ovw_k) {
            return 0;
        }
        if (old_k >= 0 && ins->keeper == (_PyJitRef)old_k) {
            return 0;
        }
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        m->failed = 1;
        return 0;
    }
    for (int gi = 0; gi < ng; gi++) {
        mj_fixup_add(fl, guards[gi], (int16_t)src_tpl,
                     MJ_FIXUP_INPLACE_TPL_DUP, -1, 0);
    }
    _PyJitRw_Replace(rw, (_PyJitRef)dup_k, ld_k);
    _PyJitRw_Erase(rw, dup_k);
    _PyJitRw_Erase(rw, (uint32_t)close_k);
    if (old_k >= 0) {
        _PyJitRw_Erase(rw, (uint32_t)old_k);
    }
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        m->failed = 1;
        return 0;
    }
    return 1;
}

/* Cancel an intra-block borrowed own.Dup stored into a private template slot
 * `Tpl[tl]` and overwritten later in the same block, either with a matching
 * own.Close or after an intervening guard proves the value uncounted.  Any
 * guard between st_k and clr_k where the value is not yet proven uncounted
 * receives an MJ_FIXUP_INPLACE_TPL_DUP cold trampoline. */
static int
mj_try_cancel_tpl_temp_dup(MJMethod *m, JitBlockId bid, uint32_t dup_k,
                           const _PyJitFacts *facts, MJGuardFixupList *fl)
{
    if (_PyMethodCfg_IsCold(m, bid)) {
        return 0;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    _PyJitRef s = _PyJitSpan_Operands(sp, &sp.ins[dup_k])[0];
    while (s < dup_k && sp.ins[s].op == _PyJIT_OP_own_Dup &&
           sp.ins[s].nargs == 1)
    {
        s = _PyJitSpan_Operands(sp, &sp.ins[s])[0];
    }
    if (s >= dup_k || sp.ins[s].rep != _PyJIT_REP_WORD ||
        sp.ins[s].own != _PyJIT_OWN_NONE)
    {
        return 0;
    }

    int32_t st_k = -1;
    int tl = -1;
    for (uint32_t k = dup_k + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            _PyJitSpan_Operands(sp, ins)[0] == (_PyJitRef)dup_k &&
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
    for (uint32_t k = (uint32_t)st_k + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (clr_k < 0) {
            if (ins->op == _PyJIT_OP_tpl_Load && ins->imm == tl) {
                if (ld_k >= 0) {
                    return 0;
                }
                ld_k = (int32_t)k;
                continue;
            }
            if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
                ins->imm == tl)
            {
                if (_PyJitSpan_Operands(sp, ins)[0] == (_PyJitRef)dup_k) {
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
                _PyJitRef cv = _PyJitSpan_Operands(sp, ins)[0];
                if (cv == (_PyJitRef)dup_k ||
                    (ld_k >= 0 && cv == (_PyJitRef)ld_k))
                {
                    close_k = (int32_t)k;
                    break;
                }
            }
            if (ins->snap != _PyJIT_NO_SNAP ||
                (ins->op == _PyJIT_OP_tpl_Store && ins->imm == tl))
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
    if (!mj_dup_uses_borrowing(m, bid, (_PyJitRef)dup_k, hold_end, st_k, close_k, 0)) {
        return 0;
    }
    if (ld_k >= 0 &&
        !mj_dup_uses_borrowing(m, bid, (_PyJitRef)ld_k, hold_end, -1, close_k, 0))
    {
        return 0;
    }

    uint16_t need_g[MJ_MAX_GUARD_FIXUPS];
    int ng = 0;
    for (uint32_t k = (uint32_t)st_k + 1; k <= (uint32_t)clr_k; k++) {
        if (sp.ins[k].snap == _PyJIT_NO_SNAP) {
            continue;
        }
        if (facts != NULL && _PyJitFacts_Uncounted(facts, (_PyJitRef)dup_k, k)) {
            continue;
        }
        if (ng >= MJ_MAX_GUARD_FIXUPS) {
            return 0;
        }
        need_g[ng++] = sp.ins[k].snap;
    }
    if (fl->n + ng > MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (rw == NULL) {
        m->failed = 1;
        return 0;
    }
    for (int gi = 0; gi < ng; gi++) {
        mj_fixup_add(fl, need_g[gi], (int16_t)tl,
                     MJ_FIXUP_INPLACE_TPL_DUP, -1, 0);
    }
    if (ld_k >= 0) {
        _PyJitRw_Replace(rw, (_PyJitRef)ld_k, s);
        _PyJitRw_Erase(rw, (uint32_t)ld_k);
    }
    _PyJitRw_Replace(rw, (_PyJitRef)dup_k, s);
    _PyJitRw_Erase(rw, dup_k);
    if (close_k >= 0) {
        _PyJitRw_Erase(rw, (uint32_t)close_k);
    }
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        m->failed = 1;
        return 0;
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
mj_find_succ_prefix_retire(const MJMethod *m, JitBlockId sbid, int temp_slot,
                           MJSuccRetire *out)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, sbid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int32_t ld_k = -1, clr_k = -1, close_k = -1;
    uint8_t skipped_other = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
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
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
            int is_zero = (val < sp.n && sp.ins[val].op == _PyJIT_OP_core_Const &&
                           sp.ins[val].imm == 0);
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
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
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
    if (!mj_dup_uses_borrowing(m, sbid, (_PyJitRef)ld_k, (uint32_t)close_k,
                               -1, close_k, 0)) {
        return 0;
    }
    /* Ensure ld_k has zero other uses (only close_k) */
    for (uint32_t k = (uint32_t)ld_k + 1; k < sp.n; k++) {
        if ((int32_t)k == close_k) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->keeper == (_PyJitRef)ld_k) {
            return 0;
        }
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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
    JitBlockId pid = jit_block_id((int32_t)bi);
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pid);
    JitInsSpan psp = _PyJitIR_Span(pir);
    if (_PyMethodCfg_IsCold(m, pid) || psp.n == 0) {
        return 0;
    }
    int32_t succs[MJ_MAX_CASES];
    int nsucc = 0;
    int is_cases = 0;
    int cases_may_release = 0;
    MJTermKind pterm = _PyMethodCfg_TermKind(m, pid);
    if (pterm == MJ_TERM_JUMP) {
        int32_t s0 = _PyMethodCfg_Succ(m, pid, 0).v;
        if (s0 < 0) {
            return 0;
        }
        succs[nsucc++] = s0;
    }
    else if (pterm == MJ_TERM_BRANCH) {
        int32_t s0 = _PyMethodCfg_Succ(m, pid, 0).v;
        int32_t s1 = _PyMethodCfg_Succ(m, pid, 1).v;
        if (s0 < 0 || s1 < 0 || s0 == s1) {
            return 0;
        }
        succs[nsucc++] = s0;
        succs[nsucc++] = s1;
    }
    else if (pterm == MJ_TERM_CASES) {
        const MJTermCases *cases = _PyMethodCfg_TermCases(m, pid);
        if (cases->ncases < 1 || cases->ncases > MJ_MAX_CASES) {
            return 0;
        }
        is_cases = 1;
        const _PyJitOpInfo *ci = &_PyJit_Ops[cases->call_op];
        if (ci->frame_args || ci->binds_args || ci->dead_frame) {
            return 0;
        }
        cases_may_release = (_PyJitOp_MayRelease(cases->call_op) ||
                             _PyJitOp_WritesField(cases->call_op,
                                                  _PyJIT_FIELD_Frame_slots));
        for (int i = 0; i < cases->ncases; i++) {
            int32_t si = _PyMethodCfg_Succ(m, pid, i).v;
            if (si < 0) {
                return 0;
            }
            for (int j = 0; j < nsucc; j++) {
                if (succs[j] == si) {
                    return 0;
                }
            }
            succs[nsucc++] = si;
        }
    }
    else {
        return 0;
    }
    for (int i = 0; i < nsucc; i++) {
        JitBlockId sbid = jit_block_id(succs[i]);
        if ((uint32_t)succs[i] == bi || pred_count[succs[i]] != 1 ||
            _PyMethodCfg_HasBodyGate(m, sbid) ||
            _PyMethodCfg_PyWord(m, sbid) >= 0 ||
            _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, sbid)) == 0) {
            return 0;
        }
    }

    int changed = 0;
    for (int pass = 0; pass < 4; pass++) {
        int pass_changed = 0;
        for (int32_t dup_k = (int32_t)psp.n - 1; dup_k >= 0; dup_k--) {
            if (psp.ins[dup_k].op != _PyJIT_OP_own_Dup || psp.ins[dup_k].nargs != 1) {
                continue;
            }
            _PyJitRef s = _PyJitSpan_Operands(psp, &psp.ins[dup_k])[0];
            if (s >= (uint32_t)dup_k || psp.ins[s].rep != _PyJIT_REP_WORD) {
                continue;
            }
            if (is_cases && cases_may_release) {
                /* Across a releasing/Python-running CASES call, only constants
                 * pinned alive by m->code->co_consts remain valid without an
                 * extra refcount held in the temp slot. */
                if (psp.ins[s].op != _PyJIT_OP_core_Const ||
                    !mj_const_pinned_by_code(m->code, psp.ins[s].imm)) {
                    continue;
                }
            }
            int32_t st_k = -1;
            int temp_slot = -1;
            for (uint32_t k = (uint32_t)dup_k + 1; k < psp.n; k++) {
                int sl = -1;
                if (mj_is_cur_frame_slot_store(pir, &psp.ins[k], &sl) &&
                    _PyJitSpan_Operands(psp, &psp.ins[k])[1] == (_PyJitRef)dup_k &&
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
            if (!mj_dup_uses_borrowing(m, pid, (_PyJitRef)dup_k, psp.n,
                                       st_k, -1, is_cases)) {
                continue;
            }
            /* Verify temp_slot is untouched after st_k in P and no frame-observing op runs */
            int p_ok = 1;
            for (uint32_t k = (uint32_t)st_k + 1; k < psp.n; k++) {
                const _PyJitIns *ins = &psp.ins[k];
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
            if (!mj_source_holds(pir, s, (uint32_t)dup_k, psp.n, temp_slot,
                                 &rkind, &rslot, &rconst)) {
                continue;
            }
            MJSuccRetire sret[MJ_MAX_CASES];
            int all_retire = 1;
            for (int i = 0; i < nsucc; i++) {
                if (!mj_find_succ_prefix_retire(m, jit_block_id(succs[i]),
                                                temp_slot, &sret[i])) {
                    all_retire = 0;
                    break;
                }
            }
            if (!all_retire) {
                continue;
            }
            uint16_t guards[MJ_MAX_GUARD_FIXUPS];
            int ng = mj_collect_guards_in_range(pir, (uint32_t)st_k, psp.n - 1,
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
            JitRewriter *prw = _PyMethodCfg_BeginRewrite(m, pid, JIT_RW_EDIT);
            if (prw == NULL) {
                m->failed = 1;
                return changed;
            }
            for (int gi = 0; gi < ng; gi++) {
                uint8_t fk = can_drop_store ? rkind : MJ_FIXUP_INPLACE_DUP;
                mj_fixup_add(fl, guards[gi], (int16_t)temp_slot, fk, rslot, rconst);
            }
            _PyJitRw_Replace(prw, (_PyJitRef)dup_k, s);
            _PyJitRw_Erase(prw, (uint32_t)dup_k);
            if (can_drop_store) {
                _PyJitRw_Erase(prw, (uint32_t)st_k);
            }
            if (_PyJitRw_Commit(prw) & JIT_CHANGE_ERROR) {
                m->failed = 1;
                return changed;
            }
            for (int i = 0; i < nsucc; i++) {
                JitBlockId sbid = jit_block_id(succs[i]);
                JitRewriter *srw = _PyMethodCfg_BeginRewrite(m, sbid, JIT_RW_EDIT);
                if (srw == NULL) {
                    m->failed = 1;
                    return changed;
                }
                _PyJitRw_Erase(srw, (uint32_t)sret[i].ld_k);
                _PyJitRw_Erase(srw, (uint32_t)sret[i].close_k);
                if (can_drop_store) {
                    _PyJitRw_Erase(srw, (uint32_t)sret[i].clr_k);
                }
                if (_PyJitRw_Commit(srw) & JIT_CHANGE_ERROR) {
                    m->failed = 1;
                    return changed;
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
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
    if (orig_nb == 0 || m->code == NULL) {
        return 0;
    }
    int any_rc_ins = 0;
    for (uint32_t bi = 0; bi < orig_nb && !any_rc_ins; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            uint16_t op = sp.ins[k].op;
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
    mj_compute_reachable(m, MJ_REACH_ALL, reach, bfs_q);
    memset(pred_count, 0, (size_t)orig_nb * sizeof(uint32_t));
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (mj_word_is_ext_entry(m, w)) {
            pred_count[m->winfo[w].entry_block]++;
        }
    }
    MJRcPredCtx pctx = { .pred_count = pred_count, .nb = orig_nb };
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        _PyMethodCfg_ForEachEdge(m, jit_block_id((int32_t)bi),
                                 mj_rc_count_pred_cb, &pctx);
    }

    int nfixed = _PyCode_IRFixed(m->code);
    int any_changed = 0;
    int any_fixup = 0;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!reach[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        int has_dup = 0, has_close = 0;
        for (uint32_t k = 0; k < sp.n; k++) {
            uint16_t op = sp.ins[k].op;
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
        _PyJitFacts *facts = (_PyMethodCfg_NumGuards(m, bid) > 0)
            ? mj_facts_acquire(m, ir) : NULL;
        if (facts != NULL && mj_elide_block_uncounted(m, bid, facts)) {
            any_changed = 1;
        }
        MJGuardFixupList fl = {.n = 0};
        if (has_dup) {
            for (int pass = 0; pass < 4; pass++) {
                int p_chg = 0;
                const _PyJitFacts *pf = (pass == 0) ? facts : NULL;
                for (uint32_t k = 0; k < sp.n; k++) {
                    if (sp.ins[k].op != _PyJIT_OP_own_Dup || sp.ins[k].nargs != 1) {
                        continue;
                    }
                    if (mj_try_cancel_intra_dup(m, bid, k, nfixed, pf, &fl) ||
                        mj_try_cancel_tpl_transfer(m, bid, k, &fl) ||
                        mj_try_cancel_tpl_temp_dup(m, bid, k, pf, &fl))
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
        mj_facts_release(m, facts);
        if (fl.n > 0) {
            if (mj_apply_guard_fixups(m, bi, &fl) < 0) {
                return -1;
            }
            any_changed = 1;
            any_fixup = 1;
        }
    }
    if (any_changed) {
        _PyMethodJit_VerifyIR(m, MJ_VERIFY_RC, NULL);
    }
    return any_changed
        ? ((_PyMethodCfg_NumBlocks(m) != orig_nb || any_fixup)
               ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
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
    JitBlockId id = jit_block_id((int32_t)bid);
    if (_PyMethodCfg_IsCold(m, id) || _PyMethodCfg_HasBodyGate(m, id) ||
        _PyMethodCfg_FastDrainAfter(m, id) ||
        _PyMethodCfg_FastRet(m, id).kind != 0 ||
        _PyMethodCfg_HasAuxEdges(m, id) ||
        _PyMethodCfg_NumSunkCopies(m, id) != 0 || dt->is_must_ext[bid] ||
        (dt->loop_id_of_hdr != NULL && dt->loop_id_of_hdr[bid] >= 0))
    {
        return 0;
    }
    MJTermKind term = _PyMethodCfg_TermKind(m, id);
    if (term == MJ_TERM_JUMP) {
        return jit_block_is_valid(_PyMethodCfg_Succ(m, id, 0));
    }
    if (term == MJ_TERM_BRANCH) {
        return jit_block_is_valid(_PyMethodCfg_Succ(m, id, 0)) &&
               jit_block_is_valid(_PyMethodCfg_Succ(m, id, 1));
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
    JitBlockId id = jit_block_id(bid);
    if (_PyMethodCfg_IsCold(rc->m, id)) {
        return 0;
    }
    if (_PyJitIR_NIns(_PyMethodCfg_BlockIR(rc->m, id)) == 0) {
        return 0;
    }
    int32_t pw = _PyMethodCfg_PyWord(rc->m, id);
    if (_PyMethodCfg_HasBodyGate(rc->m, id)) {
        if (!rc->dom_can_host_gate || pw < 0) {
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
    if (pw >= 0) {
        int no_ext = _PyMethodCfg_NoExtEntry(rc->m, id);
        if (!no_ext && rc->dt->is_must_ext[bid]) {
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
            int loop_borrow_ok = rc->can_drop_store && no_ext &&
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
    if (_PyMethodCfg_HasBodyGate(rc->m, jit_block_id((int32_t)bid))) {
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
    if (_PyMethodCfg_IsCold(rc->m, jit_block_id(tgt))) {
        return mj_reg_add_succ_exit(rc, from_bid, tgt);
    }
    return mj_reg_can_enter_block(rc, tgt) &&
           mj_reg_add_block(rc, (uint32_t)tgt);
}

static int
mj_reg_handle_guard(MJDomRegCtx *rc, uint32_t bid, uint16_t g)
{
    int32_t gt = _PyMethodCfg_GuardTarget(rc->m, jit_block_id((int32_t)bid), g).v;
    if (mj_reg_can_enter_block(rc, gt)) {
        MJTermKind gterm = _PyMethodCfg_TermKind(rc->m, jit_block_id(gt));
        if (gterm == MJ_TERM_JUMP || gterm == MJ_TERM_BRANCH) {
            return mj_reg_add_block(rc, (uint32_t)gt);
        }
    }
    return mj_reg_add_exit(rc, bid, g);
}

static int
mj_reg_scan_block(MJDomRegCtx *rc, int idx)
{
    MJRegBlock *rb = &rc->blks[idx];
    JitBlockId rbid = jit_block_id((int32_t)rb->bid);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(rc->m, rbid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    /* C07: Only code-pinned immutable constants may cross own.Close (including
     * _PyJIT_CLOSE_NODRAIN) or release ops; MJ_FIXUP_REMAT_SLOT depends on a
     * writable frame slot that another thread can mutate if a C tp_dealloc
     * releases the GIL. */
    int allow_release = (rc->rkind == MJ_FIXUP_REMAT_CONST &&
                         rc->const_pinned && rc->can_drop_store);
    int32_t first_other_close = -1;

    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (rb->clr_k >= 0) {
            if (ins->snap != _PyJIT_NO_SNAP) {
                break;
            }
            if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
                _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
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
                _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
                int is_zero = (val < sp.n &&
                               sp.ins[val].op == _PyJIT_OP_core_Const &&
                               sp.ins[val].imm == 0);
                rb->clr_k = (int32_t)k;
                rb->clr_is_zero = (uint8_t)is_zero;
                continue;
            }
            if (rc->rkind == MJ_FIXUP_REMAT_SLOT && sl == rc->rslot) {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr) {
            return 0;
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
        if (_PyJitOp_MayRelease(ins->op) || mj_ins_may_write_frame_slots(NULL, ins)) {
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
            if (!mj_dup_uses_borrowing(rc->m, rbid, (_PyJitRef)rb->ld_k[li],
                                       limit, -1, ck, 0)) {
                return 0;
            }
        }
        if (rb->close_k < 0) {
            /* No explicit own.Close: valid iff facts prove temp_slot is
             * uncounted at clr_k (e.g. BothInlineInt guard passed in b). */
            if (rb->nld == 0 || _PyMethodCfg_NumGuards(rc->m, rbid) == 0) {
                return 0;
            }
            _PyJitFacts *xfacts = mj_facts_acquire(rc->m, ir);
            if (xfacts == NULL) {
                return 0;
            }
            int proven = 0;
            for (int li = 0; li < rb->nld; li++) {
                if (_PyJitFacts_Uncounted(xfacts, (_PyJitRef)rb->ld_k[li],
                                          (uint32_t)rb->clr_k)) {
                    proven = 1;
                    break;
                }
            }
            mj_facts_release(rc->m, xfacts);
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
    MJTermKind rterm = _PyMethodCfg_TermKind(rc->m, rbid);
    int allow_cases = (rterm == MJ_TERM_CASES);
    for (int li = 0; li < rb->nld; li++) {
        if (!mj_dup_uses_borrowing(rc->m, rbid, (_PyJitRef)rb->ld_k[li],
                                   sp.n, -1, -1, allow_cases)) {
            return 0;
        }
    }
    if (rterm == MJ_TERM_JUMP) {
        int32_t s0 = _PyMethodCfg_Succ(rc->m, rbid, 0).v;
        return mj_reg_can_enter_block(rc, s0) &&
               mj_reg_add_block(rc, (uint32_t)s0);
    }
    if (rterm == MJ_TERM_BRANCH) {
        return mj_reg_follow_succ(rc, rb->bid, _PyMethodCfg_Succ(rc->m, rbid, 0).v) &&
               mj_reg_follow_succ(rc, rb->bid, _PyMethodCfg_Succ(rc->m, rbid, 1).v);
    }
    if (rterm == MJ_TERM_CASES) {
        const MJTermCases *cases = _PyMethodCfg_TermCases(rc->m, rbid);
        if (cases->ncases < 1 || cases->ncases > MJ_MAX_CASES) {
            return 0;
        }
        const _PyJitOpInfo *ci = &_PyJit_Ops[cases->call_op];
        if (ci->frame_args || ci->binds_args || ci->dead_frame) {
            return 0;
        }
        int cmr = (_PyJitOp_MayRelease(cases->call_op) ||
                   _PyJitOp_WritesField(cases->call_op, _PyJIT_FIELD_Frame_slots));
        if (cmr && !allow_release) {
            return 0;
        }
        if (rc->rkind == MJ_FIXUP_INPLACE_DUP &&
            _PyMethodOpt_CallMayMutateHeap(cases->call_op)) {
            return 0;
        }
        for (int i = 0; i < cases->ncases; i++) {
            if (!mj_reg_follow_succ(rc, rb->bid, _PyMethodCfg_Succ(rc->m, rbid, i).v)) {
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
                _PyMethodCfg_IsCold(rc->m, jit_block_id((int32_t)p)))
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
    JitBlockId src_id = jit_block_id((int32_t)src_bid);
    JitBlockId cold_id = _PyMethodCfg_AddBlockFrom(m, -1, 1, src_id);
    if (!jit_block_is_valid(cold_id)) {
        return -1;
    }
    const _PyJitIR *sir = _PyMethodCfg_BlockIR(m, src_id);
    JitInsSpan ssp = _PyJitIR_Span(sir);
    _PyJitIR *cir = _PyMethodCfg_BlockIRMut(m, cold_id);
    uint16_t sng = _PyMethodCfg_NumGuards(m, src_id);
    for (uint16_t g = 0; g < sng; g++) {
        int ng = _PyMethodCfg_AddGuardTarget(
            m, cold_id, _PyMethodCfg_GuardTargetEx(m, src_id, g));
        if (ng != (int)g) {
            return -1;
        }
    }
    for (uint32_t k = 0; k < ssp.n; k++) {
        const _PyJitIns *ins = &ssp.ins[k];
        const _PyJitRef *a = _PyJitSpan_Operands(ssp, ins);
        _PyJitIns copy = *ins;
        if (_PyJitIR_EmitLike(cir, sir, k, &copy, ins->nargs ? a : NULL) == _PyJIT_NO_REF ||
            _PyJitIR_Error(cir))
        {
            return -1;
        }
    }
    if (_PyJitIR_CopySnaps(cir, sir, 1) < 0) {
        m->failed = 1;
        return -1;
    }
    if (_PyMethodCfg_TermKind(m, src_id) == MJ_TERM_JUMP) {
        _PyMethodCfg_SetJumpTarget(m, cold_id, _PyMethodCfg_SuccTarget(m, src_id, 0));
    }
    else {
        _PyMethodCfg_SetBranchTarget(m, cold_id, _PyMethodCfg_TermBranch(m, src_id)->cond,
                                     _PyMethodCfg_SuccTarget(m, src_id, 0),
                                     _PyMethodCfg_SuccTarget(m, src_id, 1));
    }
    return m->failed ? -1 : cold_id.v;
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
            _PyMethodOpt_RedirectColdEdgesTo(m, _PyMethodCfg_NumBlocks(m),
                                             (int32_t)rb->bid, cold_tgt);
            if (_PyMethodCfg_RedirectEntries(m, jit_block_id((int32_t)rb->bid),
                                             jit_block_id(cold_tgt))) {
                (void)_PyMethodCfg_MarkNoExtEntry(m, jit_block_id((int32_t)rb->bid));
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
        JitBlockId sbid_id = jit_block_id((int32_t)sbid);
        JitBlockId cold_id = jit_block_id(cold_tgt);
        JitBlockId fix_id = _PyMethodCfg_AddBlockFrom(m, -1, 1, sbid_id);
        if (!jit_block_is_valid(fix_id)) {
            return -1;
        }
        uint32_t fix_pw = mj_block_origin_word(m, sbid_id);
        MJBlockEmit fbe;
        _PyMethodJit_BeInit(&fbe, m, fix_id.v, fix_pw, MJ_FRAME_LIVE, NULL);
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
        _PyMethodCfg_SetJump(m, fix_id, cold_id);
        if (m->failed) {
            return -1;
        }
        (void)_PyMethodCfg_RedirectEdge(m, sbid_id, cold_id, fix_id);
    }

    JitBlockId dom_id = jit_block_id((int32_t)rc->dom_bid);
    JitRewriter *dom_rw = _PyMethodCfg_BeginRewrite(m, dom_id, JIT_RW_EDIT);
    if (dom_rw == NULL) {
        return -1;
    }
    _PyJitRw_Replace(dom_rw, (_PyJitRef)dup_k, src_ref);
    _PyJitRw_Erase(dom_rw, dup_k);
    if (rc->can_drop_store) {
        _PyJitRw_Erase(dom_rw, st_k);
    }
    if (_PyJitRw_Commit(dom_rw) & JIT_CHANGE_ERROR) {
        return -1;
    }
    mod_blocks[rc->dom_bid] = 1;

    for (int gi = 0; gi < rc->ngates; gi++) {
        _PyMethodJit_HoistBodyGate(m, rc->gate_bids[gi], (int32_t)rc->dom_bid);
    }

    for (int i = 0; i < rc->nblks; i++) {
        const MJRegBlock *rb = &rc->blks[i];
        JitBlockId rbid = jit_block_id((int32_t)rb->bid);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, rbid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        JitRewriter *rw = NULL;
        if (_PyMethodCfg_PyWord(m, rbid) >= 0) {
            (void)_PyMethodCfg_MarkNoExtEntry(m, rbid);
        }
        if (rb->close_k >= 0) {
            rw = _PyMethodCfg_BeginRewrite(m, rbid, JIT_RW_EDIT);
            if (rw == NULL) {
                return -1;
            }
            _PyJitRw_Erase(rw, (uint32_t)rb->close_k);
        }
        if (rc->can_drop_store) {
            if (rb->clr_k >= 0 && rb->clr_is_zero) {
                if (rw == NULL) {
                    rw = _PyMethodCfg_BeginRewrite(m, rbid, JIT_RW_EDIT);
                    if (rw == NULL) {
                        return -1;
                    }
                }
                _PyJitRw_Erase(rw, (uint32_t)rb->clr_k);
            }
            for (int li = 0; li < rb->nld; li++) {
                int32_t lk = rb->ld_k[li];
                if (lk == rb->close_ld_k && rb->close_k >= 0 &&
                    _PyMethodCfg_RefOnlyUsedBy(m, rbid, (_PyJitRef)lk,
                                               (uint32_t)rb->close_k)) {
                    if (rw == NULL) {
                        rw = _PyMethodCfg_BeginRewrite(m, rbid, JIT_RW_EDIT);
                        if (rw == NULL) {
                            return -1;
                        }
                    }
                    _PyJitRw_Erase(rw, (uint32_t)lk);
                }
                else if (rc->rkind == MJ_FIXUP_REMAT_CONST) {
                    if (rw == NULL) {
                        rw = _PyMethodCfg_BeginRewrite(m, rbid, JIT_RW_EDIT);
                        if (rw == NULL) {
                            return -1;
                        }
                    }
                    _PyJitIns repl = {
                        .op = _PyJIT_OP_core_Const,
                        .rep = _PyJIT_REP_WORD,
                        .nargs = 0,
                        .own = _PyJIT_OWN_NONE,
                        .keeper = _PyJIT_NO_REF,
                        .snap = _PyJIT_NO_SNAP,
                        .imm = rc->rconst,
                    };
                    _PyJitRw_ReplaceIns(rw, (uint32_t)lk, &repl, NULL);
                }
                else if (rc->rkind == MJ_FIXUP_REMAT_SLOT) {
                    if (rw == NULL) {
                        rw = _PyMethodCfg_BeginRewrite(m, rbid, JIT_RW_EDIT);
                        if (rw == NULL) {
                            return -1;
                        }
                    }
                    _PyJitIns repl = sp.ins[lk];
                    repl.imm = (int64_t)rc->rslot;
                    JitArgBuf lk_args;
                    _PyJitSpan_CopyArgs(sp, &sp.ins[lk], &lk_args);
                    _PyJitRw_ReplaceIns(rw, (uint32_t)lk, &repl,
                                        repl.nargs ? lk_args.v : NULL);
                }
            }
        }
        if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
            return -1;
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
    JitBlockId pid = jit_block_id((int32_t)bi);
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pid);
    JitInsSpan psp = _PyJitIR_Span(pir);
    _PyJitRef s = _PyJitSpan_Operands(psp, &psp.ins[dup_k])[0];
    while (s < dup_k && psp.ins[s].op == _PyJIT_OP_own_Dup &&
           psp.ins[s].nargs == 1)
    {
        s = _PyJitSpan_Operands(psp, &psp.ins[s])[0];
    }
    if (s >= dup_k || psp.ins[s].rep != _PyJIT_REP_WORD ||
        psp.ins[s].own != _PyJIT_OWN_NONE)
    {
        return 0;
    }
    int32_t st_k = -1;
    int temp_slot = -1;
    for (uint32_t k = dup_k + 1; k < psp.n; k++) {
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, &psp.ins[k], &sl) &&
            _PyJitSpan_Operands(psp, &psp.ins[k])[1] == (_PyJitRef)dup_k &&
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
    MJTermKind pterm = _PyMethodCfg_TermKind(m, pid);
    int is_cases = (pterm == MJ_TERM_CASES);
    if (!mj_dup_uses_borrowing(m, pid, (_PyJitRef)dup_k, psp.n,
                               st_k, -1, is_cases)) {
        return 0;
    }
    int tail_has_release = 0;
    for (uint32_t k = (uint32_t)st_k + 1; k < psp.n; k++) {
        const _PyJitIns *ins = &psp.ins[k];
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
    if (!mj_source_holds(pir, s, dup_k, psp.n, temp_slot,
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
        const MJTermCases *cases = _PyMethodCfg_TermCases(m, pid);
        const _PyJitOpInfo *ci = &_PyJit_Ops[cases->call_op];
        if (ci->frame_args || ci->binds_args || ci->dead_frame) {
            return 0;
        }
        int cmr = (_PyJitOp_MayRelease(cases->call_op) ||
                   _PyJitOp_WritesField(cases->call_op, _PyJIT_FIELD_Frame_slots));
        if (cmr && !allow_rel) {
            return 0;
        }
    }
    else if (pterm != MJ_TERM_JUMP && pterm != MJ_TERM_BRANCH) {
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
    int host_ok = (!allow_rel && _PyMethodCfg_PyWord(m, pid) >= 0 &&
                   !_PyMethodCfg_IsCold(m, pid));
    if (host_ok && is_cases) {
        const MJTermCases *cases = _PyMethodCfg_TermCases(m, pid);
        if (_PyJitOp_MayRelease(cases->call_op) || cases->drain_after) {
            host_ok = 0;
        }
    }
    for (uint32_t k = 0; host_ok && k <= (uint32_t)st_k; k++) {
        if (_PyJitOp_MayRelease(psp.ins[k].op)) {
            host_ok = 0;
        }
    }
    rc.dom_can_host_gate = host_ok;

    for (uint32_t k = 0; k <= (uint32_t)st_k; k++) {
        if (psp.ins[k].snap != _PyJIT_NO_SNAP &&
            rc.npre_guards < MJ_MAX_BLOCK_GUARDS) {
            rc.pre_guard_tgts[rc.npre_guards++] =
                _PyMethodCfg_GuardTargetEx(m, pid, psp.ins[k].snap).raw;
        }
    }

    int nterm_succ = _PyMethodCfg_TermNSucc(m, pid);
    int32_t succs[MJ_MAX_CASES];
    int ns = 0;
    _PyMethodCfg_BlockSuccs(m, pid, succs, &ns);
    if (ns == 0 || ns != nterm_succ) {
        return 0;
    }
    for (int i = 0; i < ns; i++) {
        if (!mj_reg_can_enter_block(&rc, succs[i]) ||
            !mj_reg_add_block(&rc, (uint32_t)succs[i])) {
            return 0;
        }
    }
    for (uint32_t k = (uint32_t)st_k + 1; k < psp.n; k++) {
        if (psp.ins[k].snap != _PyJIT_NO_SNAP) {
            if (!mj_reg_handle_guard(&rc, bi, psp.ins[k].snap)) {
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
    if (m->plan.epoch_tpl_slot_plus1 != 0) {
        uint16_t es = (uint16_t)(m->plan.epoch_tpl_slot_plus1 - 1u);
        if (es < 64u) {
            pinned_mask |= (1ULL << es);
        }
    }
    int pruned = 0;
    for (uint32_t bi = 0; bi < reach_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!reach[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        JitRewriter *rw = NULL;
        uint16_t bng = _PyMethodCfg_NumGuards(m, bid);
        uint64_t live = live_out[bi] | pinned_mask;
        for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->snap != _PyJIT_NO_SNAP && ins->snap < bng) {
                int32_t gt = _PyMethodCfg_GuardTarget(m, bid, ins->snap).v;
                if (gt >= 0 && (uint32_t)gt < reach_nb) {
                    live |= live_in[gt];
                }
            }
            if (ins->op == _PyJIT_OP_tpl_Load &&
                ins->imm >= 0 && ins->imm < 64)
            {
                live |= (1ULL << ins->imm);
            }
            else if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
                     ins->imm >= 0 && ins->imm < 64)
            {
                uint64_t tbit = 1ULL << ins->imm;
                if (live & tbit) {
                    live &= ~tbit;
                    continue;
                }
                _PyJitRef val = _PyJitSpan_Operands(sp, ins)[0];
                if (val < (uint32_t)k && sp.ins[val].own == _PyJIT_OWN_NONE) {
                    if (mj_rc_ensure_rewriter(m, bid, &rw) == NULL) {
                        return pruned;
                    }
                    _PyJitRw_Erase(rw, (uint32_t)k);
                    pruned = 1;
                }
            }
        }
        if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
            m->failed = 1;
            return pruned;
        }
    }
    return pruned;
}

static int
mj_elide_dom_region_temps(MJMethod *m, MJPassCtx *ctx, int nfixed)
{
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
    const MJDomTree *dt = _PyMethodAn_Dom(ctx, MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM);
    if (dt == NULL) {
        if (m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
        return m->failed ? -1 : 0;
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
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!dt->reach[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
            if (sp.ins[k].op != _PyJIT_OP_own_Dup || sp.ins[k].nargs != 1) {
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
                if (dt->cfg_epoch != _PyMethodCfg_Epoch(m)) {
                    dt = _PyMethodAn_Dom(ctx, MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM);
                    if (dt == NULL) {
                        if (m->budget.exhausted) {
                            return MJ_PASS_BUDGET;
                        }
                        if (m->failed) {
                            return -1;
                        }
                        goto post_cleanup;
                    }
                }
            }
        }
    }
post_cleanup:
    if (changed) {
        /* Re-run block-local fact/uncounted RC cleanup on modified blocks
         * (e.g. virtualizing temp #6 -> local #2 unlocks uncounted own.Close(#2)). */
        MJDomFacts empty_f = {0};
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            if (!mod_blocks[bi]) {
                continue;
            }
            JitBlockId bid = jit_block_id((int32_t)bi);
            MJDomFacts tmp_out;
            if (_PyMethodOpt_DomTransferBlock(m, bid, &empty_f, &tmp_out, 1, NULL)) {
                _PyMethodOpt_CompactBlockGuards(m, bid);
            }
            _PyMethodOpt_DceBlock(m, bid);
        }
    }
    return changed;
}

static int
mj_is_close_only_slot_load(const MJMethod *m, JitBlockId bid, uint32_t ld_k,
                           int32_t *out_close_k)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (mj_ref_used_by_term(m, bid, (_PyJitRef)ld_k)) {
        return 0;
    }
    int32_t ck = -1;
    for (uint32_t k = ld_k + 1; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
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
    uint8_t *reach = _PyJitZone_Alloc(&m->zone, (size_t)_PyMethodCfg_NumBlocks(m));
    uint32_t *bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)_PyMethodCfg_NumBlocks(m) * sizeof(uint32_t));
    if (reach == NULL || bfs_q == NULL) {
        return NULL;
    }
    mj_compute_reachable(m, MJ_REACH_ALL, reach, bfs_q);
    return reach;
}

/* Precompute per-block (gen, kill) bitvectors once, then iterate only over
 * 64-bit masks so whole-method liveness is O(N_ins + iters * N_blocks). */
typedef struct {
    const MJMethod *m;
    const uint8_t *reach;
    uint32_t nb;
    uint64_t local_mask;
    const uint64_t *blk_gen;
    const uint64_t *blk_kill;
    uint64_t *live_val_in;
    uint64_t *live_val_out;
} MJFrameLiveSolveCtx;

static JitDataflowStep
mj_frame_liveness_sweep(void *ctx_p, uint32_t iter)
{
    (void)iter;
    MJFrameLiveSolveCtx *c = (MJFrameLiveSolveCtx *)ctx_p;
    int changed = 0;
    for (int32_t bi = (int32_t)c->nb - 1; bi >= 0; bi--) {
        if (!c->reach[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id(bi);
        MJTermKind bterm = _PyMethodCfg_TermKind(c->m, bid);
        uint64_t out = 0;
        if (bterm == MJ_TERM_JUMP || bterm == MJ_TERM_BRANCH) {
            int nsucc = _PyMethodCfg_TermNSucc(c->m, bid);
            for (int i = 0; i < nsucc; i++) {
                MJTarget st = _PyMethodCfg_SuccTarget(c->m, bid, i);
                if (mj_target_is_exit(st)) {
                    out = ~0ULL;
                    break;
                }
                if (mj_target_is_block(st)) {
                    int32_t sb = mj_target_block(st).v;
                    assert(sb >= 0 && (uint32_t)sb < c->nb);
                    out |= c->live_val_in[sb];
                }
            }
        }
        else if (bterm == MJ_TERM_CASES) {
            const MJTermCases *cases = _PyMethodCfg_TermCases(c->m, bid);
            for (int i = 0; i < cases->ncases; i++) {
                MJTarget st = _PyMethodCfg_SuccTarget(c->m, bid, i);
                if (mj_target_is_exit(st)) {
                    out = ~0ULL;
                    break;
                }
                if (mj_target_is_block(st)) {
                    int32_t sb = mj_target_block(st).v;
                    assert(sb >= 0 && (uint32_t)sb < c->nb);
                    out |= c->live_val_in[sb];
                }
            }
            const _PyJitOpInfo *ci = &_PyJit_Ops[cases->call_op];
            if (ci->frame_args || ci->binds_args || ci->dead_frame) {
                out = ~0ULL;
            }
            else if (cases->drain_after ||
                     mj_call_may_write_slots(cases->call_op)) {
                out |= c->local_mask;
            }
        }
        else {
            out = ~0ULL;
        }
        c->live_val_out[bi] = out;
        uint64_t in = c->blk_gen[bi] | (out & ~c->blk_kill[bi]);
        if (in != c->live_val_in[bi]) {
            c->live_val_in[bi] = in;
            changed = 1;
        }
    }
    return changed ? JIT_DF_CHANGED : JIT_DF_CONVERGED;
}

/* Compute backward frame-local value liveness.  Returns converged=true if the
 * fixed point converged, converged=false if unconverged or OOM (callers must
 * check `.converged` and fail closed rather than treating zero bits as dead). */
static JIT_MUST_USE JitConvergence mj_compute_frame_liveness(
    MJMethod *m, const uint8_t *reach, uint32_t reach_nb, int nfixed,
    uint64_t *live_val_in, uint64_t *live_val_out, uint32_t live_nb)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    assert(reach_nb >= nb);
    assert(live_nb >= nb);
    if (reach_nb < nb || live_nb < nb) {
        uint32_t fill = live_nb < nb ? live_nb : nb;
        for (uint32_t bi = 0; bi < fill; bi++) {
            live_val_in[bi] = ~0ULL;
            live_val_out[bi] = ~0ULL;
        }
        return jit_convergence(false);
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
        return jit_convergence(false);
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        live_val_in[bi] = 0;
        live_val_out[bi] = 0;
        if (!reach[bi]) {
            blk_gen[bi] = 0;
            blk_kill[bi] = 0;
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_HasBodyGate(m, bid)) {
            blk_gen[bi] = ~0ULL;
            blk_kill[bi] = 0;
            live_val_in[bi] = ~0ULL;
            continue;
        }
        uint64_t gen = 0, kill = 0;
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
            const _PyJitIns *ins = &sp.ins[k];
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
                    if (!mj_is_close_only_slot_load(m, bid, (uint32_t)k, &dummy_ck)) {
                        gen |= (1ULL << sl);
                    }
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_frame_SlotAddr) {
                gen = ~0ULL;
                kill = 0;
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

    MJFrameLiveSolveCtx sctx = {
        .m = m,
        .reach = reach,
        .nb = nb,
        .local_mask = local_mask,
        .blk_gen = blk_gen,
        .blk_kill = blk_kill,
        .live_val_in = live_val_in,
        .live_val_out = live_val_out,
    };
    JitDataflowSpec spec = {
        .sweep = mj_frame_liveness_sweep,
        .ctx = &sctx,
        .max_iters = (nb + 2u > 64u) ? (nb + 2u) : 64u,
    };
    return _PyJitDataflow_Solve(&spec, NULL);
}

/* Convert own.Dup(Load(loc)) on a dead local into an ownership move:
 * Case A: intra-block overwrite (dup(Load(loc)) ... old=Load(loc); Store(loc,v); Close(old))
 * Case B: dead-value local across block exit (Store(loc, 0) + ownership transfer). */
static int
mj_elide_dead_local_moves(MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
                          int nfixed)
{
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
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
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!reach[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        _PyJitIR *ir = _PyMethodCfg_BlockIRMut(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        MJTermKind bterm = _PyMethodCfg_TermKind(m, bid);
        uint32_t orig_nins = sp.n;
        MJGuardFixupList fl = {.n = 0};
        uint64_t moved_locs = 0;
        for (uint32_t dup_k = 0; dup_k < orig_nins; dup_k++) {
            if (sp.ins[dup_k].op != _PyJIT_OP_own_Dup || sp.ins[dup_k].nargs != 1) {
                continue;
            }
            _PyJitRef ld_k = _PyJitSpan_Operands(sp, &sp.ins[dup_k])[0];
            int loc = -1;
            if (ld_k >= dup_k || !mj_is_cur_frame_slot_load(ir, &sp.ins[ld_k], &loc) ||
                loc < 0 || loc >= max_loc || (moved_locs & (1ULL << loc))) {
                continue;
            }
            int pre_ok = 1;
            for (uint32_t j = (uint32_t)ld_k + 1; j < dup_k; j++) {
                const _PyJitIns *ins = &sp.ins[j];
                int sl = -1;
                if (ins->snap != _PyJIT_NO_SNAP || _PyJitOp_MayRelease(ins->op) ||
                    (mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == loc) ||
                    (ins->op == _PyJIT_OP_frame_SlotAddr) ||
                    (ins->op == _PyJIT_OP_obj_AddressAt &&
                     ins->field == _PyJIT_FIELD_Frame_slots &&
                     (ins->imm < 0 || ins->imm == loc)) ||
                    mj_ins_may_write_frame_slots(NULL, ins)) {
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
            for (uint32_t k = dup_k + 1; k < sp.n; k++) {
                const _PyJitIns *ins = &sp.ins[k];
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
                            mj_is_close_only_slot_load(m, bid, k, &ck)) {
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
                            _PyJitSpan_Operands(sp, ins)[1] != (_PyJitRef)old_k) {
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
                if (mj_is_frame_slot_addr_for(ins, loc)) {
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
                JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                if (rw == NULL) {
                    return -1;
                }
                for (int gi = 0; gi < ntail_guards; gi++) {
                    mj_fixup_add(&fl, tail_guards[gi], (int16_t)loc,
                                 MJ_FIXUP_INPLACE_DUP, -1, 0);
                }
                _PyJitRw_Replace(rw, (_PyJitRef)dup_k, ld_k);
                _PyJitRw_Erase(rw, dup_k);
                _PyJitRw_Erase(rw, (uint32_t)old_k);
                _PyJitRw_Erase(rw, (uint32_t)close_k);
                if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
                    return -1;
                }
                moved_locs |= (1ULL << loc);
                changed = 1;
                continue;
            }

            /* Case B: loc's value is completely dead after block exit (guards
             * in tail are handled via cold MJ_FIXUP_INPLACE_DUP on loc). */
            if (tail_clean && old_k < 0 && ovw_k < 0 &&
                fl.n + ntail_guards <= MJ_MAX_GUARD_FIXUPS &&
                (bterm == MJ_TERM_JUMP || bterm == MJ_TERM_BRANCH)) {
                if (!liveness_ready) {
                    liveness_ready = 1;
                    /* Earlier Case A guard fixups may have appended cold blocks
                     * to m, growing _PyMethodCfg_NumBlocks(m) past orig_nb. Size liveness and
                     * reachability arrays to the current _PyMethodCfg_NumBlocks(m). */
                    uint32_t cur_nb = _PyMethodCfg_NumBlocks(m);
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
                                                       nfixed, live_in, live_out,
                                                       cur_nb).converged)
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
                _PyJitRef frame_ref = _PyJitSpan_Operands(sp, &sp.ins[ld_k])[0];
                _PyJitIns zins = {
                    .op = _PyJIT_OP_core_Const,
                    .rep = _PyJIT_REP_WORD,
                    .nargs = 0,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .imm = 0,
                };
                uint32_t saved_loc = _PyJitIR_CurLoc(ir);
                uint32_t dloc = _PyJitIR_InsLoc(ir, dup_k);
                _PyJitIR_SetCurLoc(ir, dloc != JIT_LOC_NONE
                                       ? dloc : mj_block_default_loc(m, bid));
                _PyJitRef dummy = 0;
                _PyJitRef zref = _PyJitIR_Emit(ir, &zins, &dummy);
                if (zref == _PyJIT_NO_REF || _PyJitIR_Error(ir)) {
                    _PyJitIR_SetCurLoc(ir, saved_loc);
                    return -1;
                }
                _PyJitRef sargs[2] = {frame_ref, zref};
                _PyJitIns sins = {
                    .op = _PyJIT_OP_frame_WriteSlot,
                    .rep = _PyJIT_REP_NONE,
                    .nargs = 2,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_Frame_slots,
                    .imm = (int64_t)loc,
                };
                if (_PyJitIR_Emit(ir, &sins, sargs) == _PyJIT_NO_REF ||
                    _PyJitIR_Error(ir)) {
                    _PyJitIR_SetCurLoc(ir, saved_loc);
                    return -1;
                }
                _PyJitIR_SetCurLoc(ir, saved_loc);
                JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                if (rw == NULL) {
                    return -1;
                }
                for (int gi = 0; gi < ntail_guards; gi++) {
                    mj_fixup_add(&fl, tail_guards[gi], (int16_t)loc,
                                 MJ_FIXUP_INPLACE_DUP, -1, 0);
                }
                _PyJitRw_Replace(rw, (_PyJitRef)dup_k, ld_k);
                _PyJitRw_Erase(rw, dup_k);
                if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
                    return -1;
                }
                sp = _PyJitIR_Span(ir);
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
    assert(reach_nb == _PyMethodCfg_NumBlocks(m));
    uint32_t nb = reach_nb < _PyMethodCfg_NumBlocks(m) ? reach_nb : _PyMethodCfg_NumBlocks(m);
    int any = 0;
    int has_temp = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (!reach[bi] || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            if (sp.ins[k].op == _PyJIT_OP_own_Dup) {
                any = 1;
                if (!has_temp) {
                    for (uint32_t j = k + 1; j < sp.n; j++) {
                        int sl = -1;
                        if (mj_is_cur_frame_slot_store(ir, &sp.ins[j], &sl) &&
                            _PyJitSpan_Operands(sp, &sp.ins[j])[1] == (_PyJitRef)k &&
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
    if (m->code == NULL || _PyMethodCfg_NumBlocks(m) < 2) {
        return 0;
    }
    const MJDomTree *shared_dt = _PyMethodAn_DomIfValid(ctx, MJ_AN_DOM_STRUCT);
    if (shared_dt != NULL) {
        assert(shared_dt->nb == _PyMethodCfg_NumBlocks(m));
    }
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
    uint32_t orig_epoch = _PyMethodCfg_Epoch(m);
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
        reg_changed = mj_elide_dom_region_temps(m, ctx, nfixed);
        if (reg_changed == MJ_PASS_BUDGET || m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
        if (reg_changed < 0) {
            return -1;
        }
        if (reg_changed || reach_nb != _PyMethodCfg_NumBlocks(m)) {
            reach = mj_alloc_reach(m);
            reach_nb = _PyMethodCfg_NumBlocks(m);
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
    return (_PyMethodCfg_NumBlocks(m) != orig_nb || reg_changed || _PyMethodCfg_Epoch(m) != orig_epoch)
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
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ci = &sp.ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    if (info->ntests == 0) {
        return;
    }
    const _PyJitRef *ca = _PyJitSpan_Operands(sp, ci);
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
mj_rc_unc_apply_term_effects(MJRcUncState *cur, const MJMethod *m,
                             JitBlockId bid, uint64_t local_mask)
{
    MJTermEffects te;
    mj_term_effects(m, bid, &te);
    if (te.tpl_defs_all != 0) {
        cur->tpl_unc &= ~te.tpl_defs_all;
    }
    if (te.leaves_frame) {
        return;
    }
    if (te.writes_all_slots) {
        cur->slot_unc = 0;
    }
    else if (te.writes_local_slots) {
        cur->slot_unc &= ~local_mask;
    }
}

/* Forward transfer of proven-uncounted Frame.slots[0..63] and Tpl[0..63] over
 * one hot block.  When `rewrite` is nonzero, eliminates own.Dup / own.Close on
 * proven-uncounted values (including return-epilogue closes after
 * frame.MarkDeparture and PEA-sunk TplLoad closes) and sets *out_used_in if
 * any rewrite depended on incoming cross-block state. */
static int
mj_rc_transfer_unc_block(MJMethod *m, JitBlockId bid, const MJRcUncState *in_st,
                         MJRcUncState *out_st, MJRcUncBranchOut *br_out,
                         uint64_t local_mask, int rewrite,
                         const _PyJitFacts *facts, int *out_used_in)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    JitRewriter *rw = NULL;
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
        const _PyJitIns *ins = &sp.ins[k];

        if (_PyMethodOpt_InsResultIsUncounted(ins)) {
            w.runc[k] = 1;
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
            w.frame_departed = 1;
            continue;
        }
        if (ins->op == _PyJIT_OP_tpl_Load && ins->rep == _PyJIT_REP_WORD &&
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
        if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            ins->imm >= 0 && ins->imm < 64)
        {
            int t = (int)ins->imm;
            uint64_t tbit = 1ULL << t;
            w.tpl_gen[t]++;
            w.tpl_src[t] = _PyJIT_NO_REF;
            w.in_tpl_active &= ~tbit;
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[0];
            if (val < k && sp.ins[val].rep == _PyJIT_REP_WORD) {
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
                _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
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
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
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
                    if (mj_rc_ensure_rewriter(m, bid, &rw) == NULL) {
                        break;
                    }
                    _PyJitRw_Replace(rw, (_PyJitRef)k, v);
                    _PyJitRw_Erase(rw, k);
                    _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_RC_ELIDED);
                    m->stats.rc_ops_elided++;
                    w.changed = 1;
                    if (w.runc[v] && w.rfrom[v]) {
                        w.used_in = 1;
                    }
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
            int is_unc = (v < k) &&
                (w.runc[v] || (facts != NULL && _PyJitFacts_Uncounted(facts, v, k)));
            if (is_unc) {
                if (rewrite) {
                    if (mj_rc_ensure_rewriter(m, bid, &rw) == NULL) {
                        break;
                    }
                    _PyJitRw_Erase(rw, k);
                    _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_RC_ELIDED);
                    m->stats.rc_ops_elided++;
                    w.changed = 1;
                    if (w.runc[v] && w.rfrom[v]) {
                        w.used_in = 1;
                    }
                }
                continue;
            }
            if (_PyJitClose_MayInvokeDealloc(ins) &&
                !(w.frame_departed && mj_ins_close_is_nodrain(ins)))
            {
                mj_rc_unc_kill_slots(&w, local_mask);
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_core_Guard && ins->nargs == 1) {
            mj_rc_unc_step_guard(&w, ir, ins, k);
            continue;
        }
        if (ins->op == _PyJIT_OP_val_UntagIndex && ins->nargs == 1) {
            _PyJitRef a = _PyJitSpan_Operands(sp, ins)[0];
            if (a < k) {
                mj_rc_unc_mark_ref(&w, a, 0);
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr) {
            mj_rc_unc_kill_slots(&w, ~0ULL);
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots)
        {
            mj_rc_unc_kill_slots(&w, (ins->imm >= 0 && ins->imm < 64)
                                     ? (1ULL << ins->imm) : ~0ULL);
            continue;
        }
        if (mj_ins_may_write_frame_slots(ir, ins)) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            int is_direct = info->binds_args || info->dead_frame ||
                            _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                            _PyJitOp_IsRawMem(ins->op);
            mj_rc_unc_kill_slots(&w, is_direct ? ~0ULL : local_mask);
        }
    }

    if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
        m->failed = 1;
    }

    mj_rc_unc_apply_term_effects(&w.cur, m, bid, local_mask);

    *out_st = w.cur;
    if (br_out != NULL) {
        br_out->has_true = 0;
        br_out->has_false = 0;
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_BRANCH) {
            _PyJitRef br_cond = _PyMethodCfg_TermBranch(m, bid)->cond;
            JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
            JitBlockId s1 = _PyMethodCfg_Succ(m, bid, 1);
            if (br_cond < nins && jit_block_is_valid(s0) &&
                jit_block_is_valid(s1) && !jit_block_eq(s0, s1))
            {
                MJRcUncState base = w.cur;
                mj_rc_unc_step_cond(&w, ir, br_cond, nins, 0, 1);
                if (w.cur.slot_unc != base.slot_unc || w.cur.tpl_unc != base.tpl_unc) {
                    br_out->has_false = 1;
                    br_out->st_false = w.cur;
                }
                w.cur = base;
                mj_rc_unc_step_cond(&w, ir, br_cond, nins, 1, 1);
                if (w.cur.slot_unc != base.slot_unc || w.cur.tpl_unc != base.tpl_unc) {
                    br_out->has_true = 1;
                    br_out->st_true = w.cur;
                }
            }
        }
    }
    if (out_used_in != NULL) {
        *out_used_in = w.used_in;
    }
    return w.changed;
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
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_NoExtEntry(m, bid)) {
            MJBlockSlotMasks masks = _PyMethodCfg_SlotMasks(m, bid);
            cur_in.slot_unc = masks.uncounted | masks.ints | masks.floats;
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
        JitBlockId p_id = jit_block_id((int32_t)p);
        if (_PyMethodCfg_IsCold(m, p_id)) {
            continue;
        }
        if (!computed[p]) {
            *any_skipped = 1;
            continue;
        }
        MJRcUncState ps = out_st[p];
        if (br_out != NULL) {
            if (br_out[p].has_true && _PyMethodOpt_PredIsPureBranchArm(m, p_id, bi, 0)) {
                ps = br_out[p].st_true;
            }
            else if (br_out[p].has_false && _PyMethodOpt_PredIsPureBranchArm(m, p_id, bi, 1)) {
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

typedef struct {
    MJMethod *m;
    const MJDomTree *dt;
    uint64_t local_mask;
    MJRcUncState *in_st;
    MJRcUncState *out_st;
    uint8_t *computed;
    MJRcUncBranchOut *br_out;
} MJRcUncSolveCtx;

static JitDataflowStep
mj_rc_unc_df_sweep(void *ctx_p, uint32_t iter)
{
    MJRcUncSolveCtx *c = (MJRcUncSolveCtx *)ctx_p;
    int widen = (iter >= 3u);
    int df_changed = 0;
    int any_skipped = 0;
    MJRpoIter rit = mj_rpo_iter_init(c->dt);
    uint32_t bi;
    while (mj_rpo_next(&rit, &bi)) {
        MJRcUncState cur_in = mj_rc_compute_block_in(
            c->m, c->dt, bi, c->computed, c->in_st, c->out_st, c->br_out,
            widen, &any_skipped);
        int was_comp = c->computed[bi];
        if (was_comp && c->in_st[bi].slot_unc == cur_in.slot_unc &&
            c->in_st[bi].tpl_unc == cur_in.tpl_unc)
        {
            continue;
        }
        c->in_st[bi] = cur_in;
        df_changed = 1;
        MJRcUncState next_out;
        MJRcUncBranchOut next_br = {0};
        (void)mj_rc_transfer_unc_block(c->m, jit_block_id((int32_t)bi),
                                       &c->in_st[bi], &next_out, &next_br,
                                       c->local_mask, 0, NULL, NULL);
        if (!was_comp || c->out_st[bi].slot_unc != next_out.slot_unc ||
            c->out_st[bi].tpl_unc != next_out.tpl_unc ||
            c->br_out[bi].has_true != next_br.has_true ||
            c->br_out[bi].has_false != next_br.has_false ||
            (next_br.has_true &&
             (c->br_out[bi].st_true.slot_unc != next_br.st_true.slot_unc ||
              c->br_out[bi].st_true.tpl_unc != next_br.st_true.tpl_unc)) ||
            (next_br.has_false &&
             (c->br_out[bi].st_false.slot_unc != next_br.st_false.slot_unc ||
              c->br_out[bi].st_false.tpl_unc != next_br.st_false.tpl_unc)))
        {
            c->out_st[bi] = next_out;
            c->br_out[bi] = next_br;
            c->computed[bi] = 1;
        }
    }
    return (!df_changed && !any_skipped) ? JIT_DF_CONVERGED : JIT_DF_CHANGED;
}

static JIT_MUST_USE JitConvergence
mj_rc_compute_unc_df(MJMethod *m, const MJDomTree *dt, uint64_t local_mask,
                     MJRcUncState *in_st, MJRcUncState *out_st)
{
    uint32_t nb = dt->nb;
    uint8_t *computed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    MJRcUncBranchOut *br_out = _PyJitZone_Alloc(
        &m->zone, (size_t)nb * sizeof(MJRcUncBranchOut));
    if (computed == NULL || br_out == NULL) {
        return jit_convergence(false);
    }
    memset(computed, 0, (size_t)nb);
    MJRcUncSolveCtx sctx = {
        .m = m,
        .dt = dt,
        .local_mask = local_mask,
        .in_st = in_st,
        .out_st = out_st,
        .computed = computed,
        .br_out = br_out,
    };
    JitDataflowSpec spec = {
        .sweep = mj_rc_unc_df_sweep,
        .ctx = &sctx,
        .max_iters = 6u,
    };
    return _PyJitDataflow_Solve(&spec, NULL);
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
        JitBlockId u_id = jit_block_id((int32_t)u);
        if ((_PyMethodCfg_PyWord(m, u_id) >= 0 || mj_block_is_ext_entry(m, u_id)) &&
            _PyMethodCfg_MarkNoExtEntry(m, u_id))
        {
            cfg_changed = 1;
        }
        for (uint32_t pi = dt->pred_off[u]; pi < dt->pred_off[u + 1]; pi++) {
            uint32_t p = dt->pred_edges[pi];
            int p_ok = (p < nb && !_PyMethodCfg_IsCold(m, jit_block_id((int32_t)p))) &&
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
mj_rc_post_ref_uncounted(MJBlockSlotMasks masks, const _PyJitIR *ir,
                         const _PyJitFacts *facts, _PyJitRef v, uint32_t at)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (v >= sp.n) {
        return 0;
    }
    if (facts != NULL && _PyJitFacts_Uncounted(facts, v, at)) {
        return 1;
    }
    const _PyJitIns *vi = &sp.ins[v];
    if (_PyMethodOpt_InsResultIsUncounted(vi)) {
        return 1;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, vi, &sl) && sl >= 0 && sl < 64 &&
        ((masks.uncounted | masks.ints | masks.floats) & (1ULL << sl)) != 0)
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
 * intra-block Dup/Close cancellation exposed by PEA / fwd_slots.
 *
 * Requires MJ_AN_DOM_FULL in mj_passes[] so the pass driver supplies cached
 * structural and summary dominator data via _PyMethodAn_Dom (gracefully
 * falling back to intra-block elision when the manager declines on small or
 * non-convergent CFGs) instead of running a hidden local DomBuild. */
int
_PyMethodPass_ElideRcPost(MJMethod *m, MJPassCtx *ctx)
{
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
    if (orig_nb == 0 || m->code == NULL) {
        return MJ_PASS_UNCHANGED;
    }
    const MJDomTree *dt = _PyMethodAn_Dom(ctx, MJ_AN_DOM_FULL);
    if (m->budget.exhausted) {
        return MJ_PASS_BUDGET;
    }
    if (m->failed) {
        return -1;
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
            have_df = mj_rc_compute_unc_df(m, dt, local_mask, in_st, out_st).converged
                ? 1 : 0;
        }
    }

    int any_changed = 0;
    int any_cross = 0;
    int cfg_changed = 0;

    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if ((reach != NULL && !reach[bi]) || _PyMethodCfg_IsCold(m, bid)) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        int has_dup = 0, has_close = 0;
        for (uint32_t k = 0; k < sp.n; k++) {
            uint16_t op = sp.ins[k].op;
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
        MJBlockSlotMasks masks = _PyMethodCfg_SlotMasks(m, bid);
        _PyJitFacts *facts = mj_facts_acquire(m, ir);
        if (facts != NULL && (masks.ints | masks.floats) != 0) {
            for (uint32_t k = 0; k < sp.n; k++) {
                int sl = -1;
                if (mj_is_cur_frame_slot_load(ir, &sp.ins[k], &sl) &&
                    sl >= 0 && sl < 64)
                {
                    if (masks.ints & (1ULL << sl)) {
                        _PyJitFacts_SeedFact(facts, (_PyJitRef)k, _PyJIT_FACT_INLINE_INT);
                    }
                    else if (masks.floats & (1ULL << sl)) {
                        _PyJitFacts_SeedFact(facts, (_PyJitRef)k, _PyJIT_FACT_INLINE_FLOAT);
                    }
                }
            }
        }
        int bchg = 0;
        if (have_df) {
            MJRcUncState tmp_out;
            int used_in = 0;
            if (mj_rc_transfer_unc_block(m, bid, &in_st[bi], &tmp_out, NULL,
                                         local_mask, 1,
                                         facts,
                                         &used_in))
            {
                bchg = 1;
                if (used_in) {
                    used_cross[bi] = 1;
                    any_cross = 1;
                }
            }
        }
        JitRewriter *rw = NULL;
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
                _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
                if (mj_rc_post_ref_uncounted(masks, ir, facts, v, k)) {
                    if (rw == NULL) {
                        rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                        if (rw == NULL) {
                            mj_facts_release(m, facts);
                            return -1;
                        }
                    }
                    _PyJitRw_Replace(rw, (_PyJitRef)k, v);
                    _PyJitRw_Erase(rw, k);
                    _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_RC_ELIDED);
                    m->stats.rc_ops_elided++;
                    bchg = 1;
                }
            }
            else if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
                _PyJitRef v = _PyJitSpan_Operands(sp, ins)[0];
                if (mj_rc_post_ref_uncounted(masks, ir, facts, v, k)) {
                    if (rw == NULL) {
                        rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                        if (rw == NULL) {
                            mj_facts_release(m, facts);
                            return -1;
                        }
                    }
                    _PyJitRw_Erase(rw, k);
                    _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_RC_ELIDED);
                    m->stats.rc_ops_elided++;
                    bchg = 1;
                }
            }
        }
        if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
            mj_facts_release(m, facts);
            return -1;
        }
        MJGuardFixupList fl = {.n = 0};
        if (has_dup) {
            for (int pass = 0; pass < 4; pass++) {
                int p_chg = 0;
                const _PyJitFacts *pf = (pass == 0) ? facts : NULL;
                for (uint32_t k = 0; k < sp.n; k++) {
                    if (sp.ins[k].op != _PyJIT_OP_own_Dup || sp.ins[k].nargs != 1) {
                        continue;
                    }
                    if (mj_try_cancel_intra_dup(m, bid, k, nfixed, pf, &fl)) {
                        _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_RC_ELIDED);
                        m->stats.rc_ops_elided++;
                        bchg = 1;
                        p_chg = 1;
                    }
                    else if (mj_try_cancel_tpl_transfer(m, bid, k, &fl)) {
                        _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_RC_ELIDED);
                        m->stats.rc_ops_elided += 2;
                        bchg = 1;
                        p_chg = 1;
                    }
                    else if (mj_try_cancel_tpl_temp_dup(m, bid, k, pf, &fl)) {
                        _PyMethodCfg_OrAnnotFlags(m, bid, MJ_ANNOT_F_RC_ELIDED);
                        m->stats.rc_ops_elided++;
                        bchg = 1;
                        p_chg = 1;
                    }
                }
                if (!p_chg) {
                    break;
                }
            }
        }
        mj_facts_release(m, facts);
        if (fl.n > 0) {
            if (mj_apply_guard_fixups(m, bi, &fl) < 0) {
                return -1;
            }
            cfg_changed = 1;
            bchg = 1;
        }
        if (bchg) {
            _PyMethodOpt_DceBlock(m, bid);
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
    return (_PyMethodCfg_NumBlocks(m) != orig_nb || cfg_changed)
        ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
        : MJ_PASS_CHANGED_IR;
}


#endif  /* _PY_JIT_SUPPORTED */
