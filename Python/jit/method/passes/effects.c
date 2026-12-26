/*
 * Terminator specification table (_PyMethodTermSpec), terminator effect
 * summaries backed by shared _PyJitIR_InsEffects, dead frame-store marking,
 * and constant provenance helpers for the Method JIT.
 *
 * Optimization passes query _PyMethodTermSpec / _PyMethodEffects_SummarizeTerm
 * for terminator semantics and delegate per-instruction frame-read, frame-write,
 * and pointer-alias queries directly to Python/jit/ir/analysis.c via effects.h.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_object.h"          // _Py_IsImmortal()
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

/* ---- X-macro terminator specification table and effect queries ---- */

#define MJ_TERM_SPEC_ROW(kind, tname, skind, smin, smax, eff, ew, lowered)    \
    [(unsigned)(kind)] = {                                                     \
        .name = (tname),                                                       \
        .succ_kind = (uint8_t)(skind),                                         \
        .nsucc_min = (uint8_t)(smin),                                          \
        .nsucc_max = (uint8_t)(smax),                                          \
        .effects = (uint16_t)(eff),                                            \
        .edge_write = (uint8_t)(ew),                                           \
        .lowered_before_emit = (uint8_t)(lowered),                             \
    },

const MJTermSpec _PyMethodTermSpec[MJ_TERM_COUNT] = {
    MJ_TERM_LIST(MJ_TERM_SPEC_ROW)
};

#undef MJ_TERM_SPEC_ROW

/* Exhaustive compile-time guard: adding an MJTermKind enumerator without an
 * entry in MJ_TERM_LIST(X) triggers a -Wswitch diagnostic here. */
static inline int
mj_term_kind_exhaustive_check(MJTermKind k)
{
    switch (k) {
#define MJ_TERM_CASE(kind, tname, skind, smin, smax, eff, ew, lowered)        \
        case (kind): return 1;
        MJ_TERM_LIST(MJ_TERM_CASE)
#undef MJ_TERM_CASE
    }
    return 0;
}

int
_PyMethodEffects_TermEdgeTplDefSlots(const MJMethod *m, JitBlockId bid,
                                     int succ_idx, int16_t out[2])
{
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    const MJTermSpec *spec = mj_term_spec(term);
    int n = 0;
    if (spec->edge_write == MJ_TERM_EW_CASES) {
        const MJTermCases *cases = _PyMethodCfg_TermCases(m, bid);
        if (succ_idx >= 0 && succ_idx < cases->ncases) {
            if (cases->payload_slot[succ_idx] >= 0) {
                out[n++] = cases->payload_slot[succ_idx];
            }
            if (cases->second_slot[succ_idx] >= 0) {
                out[n++] = cases->second_slot[succ_idx];
            }
        }
    }
    else if (spec->edge_write == MJ_TERM_EW_ALLOC_RESULT) {
        const MJTermAllocInit *ai = _PyMethodCfg_TermAllocInit(m, bid);
        if (succ_idx == 0 && ai->result_slot >= 0) {
            out[n++] = ai->result_slot;
        }
    }
    return n;
}

uint64_t
_PyMethodEffects_TermEdgeTplDefs(const MJMethod *m, JitBlockId bid,
                                 int succ_idx)
{
    int16_t slots[2];
    int n = _PyMethodEffects_TermEdgeTplDefSlots(m, bid, succ_idx, slots);
    uint64_t mask = 0;
    for (int i = 0; i < n; i++) {
        if ((uint16_t)slots[i] < 64u) {
            mask |= 1ULL << (uint16_t)slots[i];
        }
    }
    return mask;
}

void
_PyMethodEffects_SummarizeTerm(const MJMethod *m, JitBlockId bid,
                               MJTermEffects *out)
{
    MJTermKind term = _PyMethodCfg_TermKind(m, bid);
    (void)mj_term_kind_exhaustive_check;
    assert(mj_term_kind_exhaustive_check(term));
    memset(out, 0, sizeof(*out));

    const MJTermSpec *spec = mj_term_spec(term);
    uint16_t eff = spec->effects;

    int nsucc = _PyMethodCfg_TermNSucc(m, bid);
    for (int si = 0; si < nsucc; si++) {
        out->tpl_defs_all |= _PyMethodEffects_TermEdgeTplDefs(m, bid, si);
    }

    if (eff & MJ_TE_DYNAMIC_CALL) {
        /* MJ_TERM_CASES: derive exact effects from call_op + drain_after
         * through the single canonical _PyJitIR_InsEffects query. */
        const MJTermCases *cases = _PyMethodCfg_TermCases(m, bid);
        uint16_t cop = cases->call_op;
        _PyJitIns call_ins = { .op = cop, .snap = _PyJIT_NO_SNAP };
        uint8_t cheff = cases->drain_after
            ? MJ_HEAP_ALL
            : _PyMethodOpt_CallHeapEffects(cop);
        out->heap_effects = cheff;
        out->frame = _PyJitIR_InsEffects(NULL, &call_ins);
        if (cases->drain_after) {
            out->frame.may_drain = 1;
            out->frame.may_dealloc = 1;
            out->frame.observes_frame = 1;
            out->frame.flags |= _PyJIT_IEFF_RUNS_PYTHON |
                                _PyJIT_IEFF_READS_FRAME |
                                _PyJIT_IEFF_WRITES_FRAME;
        }
        if (cases->drain_after || cases->writes_slots_direct ||
            mj_call_may_write_slots(cop))
        {
            out->frame.flags |= _PyJIT_IEFF_WRITES_FRAME;
            if (cases->writes_slots_direct || mj_call_writes_slots_directly(cop)) {
                out->writes_all_slots = 1;
            }
            else {
                out->writes_local_slots = 1;
            }
        }
        return;
    }

    if (eff & MJ_TE_READS_ALL) {
        out->frame.observes_frame = 1;
        out->frame.flags |= _PyJIT_IEFF_READS_FRAME;
    }
    if (eff & (MJ_TE_WRITES_ALL | MJ_TE_WRITES_CALLER)) {
        out->frame.flags |= _PyJIT_IEFF_WRITES_FRAME;
        out->writes_all_slots = 1;
    }
    if (eff & MJ_TE_RUNS_PYTHON) {
        out->frame.flags |= _PyJIT_IEFF_RUNS_PYTHON;
    }
    if (eff & MJ_TE_MAY_DEALLOC) {
        out->frame.may_dealloc = 1;
    }
    if (eff & MJ_TE_MAY_DEOPT) {
        out->frame.may_exit = 1;
        out->frame.observes_frame = 1;
    }
    if (eff & MJ_TE_LEAVES_FRAME) {
        out->leaves_frame = 1;
    }
    if (eff & MJ_TE_PURE_EXIT) {
        out->is_pure_exit = 1;
    }
    if ((eff & (MJ_TE_RUNS_PYTHON | MJ_TE_MAY_DEALLOC | MJ_TE_ALLOCATES)) != 0) {
        out->heap_effects = MJ_HEAP_ALL;
    }
    if (eff & MJ_TE_READS_TPL) {
        if (term == MJ_TERM_MATERIALIZE) {
            const MJTermMaterialize *tmat = _PyMethodCfg_TermMaterialize(m, bid);
            const MJMatDesc *mat = tmat->desc;
            for (uint16_t k = 0; k < mat->tpl_count; k++) {
                uint16_t sl = (uint16_t)(mat->tpl_base + k);
                if (sl < 64u) {
                    out->tpl_reads |= 1ULL << sl;
                }
            }
            int extra_sl[MJ_MAT_MAX_POST_CLOSES + 1];
            int nextra = mj_mat_desc_extra_tpl_slots(
                mat, extra_sl, MJ_MAT_MAX_POST_CLOSES + 1);
            for (int ei = 0; ei < nextra; ei++) {
                if (extra_sl[ei] >= 0 && extra_sl[ei] < 64) {
                    out->tpl_reads |= 1ULL << extra_sl[ei];
                }
            }
        }
        else if (term == MJ_TERM_EXIT_DISPATCH) {
            const MJTermDispatch *disp = _PyMethodCfg_TermDispatch(m, bid);
            if (disp->fast_call && disp->post_kind == MJ_FC_POST_TAIL_T2) {
                if ((uint16_t)disp->ret_tpl0 < 64u) {
                    out->tpl_reads |= 1ULL << (uint16_t)disp->ret_tpl0;
                }
                if ((uint16_t)disp->ret_tpl1 < 64u) {
                    out->tpl_reads |= 1ULL << (uint16_t)disp->ret_tpl1;
                }
            }
        }
    }
}

/* ---- Constant provenance and keepalive registry ---- */

int
_PyMethodJit_KeepalivePin(MJMethod *m, PyObject *obj)
{
    if (m == NULL || obj == NULL) {
        return 0;
    }
    MJKeepalive *ka = &m->keepalive;
    for (uint32_t i = 0; i < ka->count; i++) {
        if (ka->objs[i] == obj) {
            return 0;
        }
    }
    if (ka->count == ka->cap) {
        uint32_t new_cap = ka->cap ? ka->cap * 2u : 8u;
        PyObject **new_objs = _PyJitZone_Alloc(
            &m->zone, (size_t)new_cap * sizeof(PyObject *));
        if (new_objs == NULL) {
            m->failed = 1;
            return -1;
        }
        if (ka->count > 0) {
            memcpy(new_objs, ka->objs, (size_t)ka->count * sizeof(PyObject *));
        }
        ka->objs = new_objs;
        ka->cap = new_cap;
    }
    ka->objs[ka->count++] = obj;
    return 0;
}

int
_PyMethodJit_KeepaliveContains(const MJMethod *m, PyObject *obj)
{
    if (m == NULL || obj == NULL) {
        return 0;
    }
    const MJKeepalive *ka = &m->keepalive;
    for (uint32_t i = 0; i < ka->count; i++) {
        if (ka->objs[i] == obj) {
            return 1;
        }
    }
    return 0;
}

_PyJitRef
_PyMethodJit_BeConstOrigin(MJBlockEmit *be, uint8_t rep, int64_t val,
                           MJConstOrigin origin)
{
    if (rep == _PyJIT_REP_NONE || rep == _PyJIT_REP_ANY) {
        rep = _PyJIT_REP_I64;
    }
    _PyJitIns ins = {
        .op = _PyJIT_OP_core_Const,
        .rep = rep,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = (uint16_t)origin,
        .imm = val,
    };
    return _PyMethodJit_BeEmit(be, &ins, NULL);
}

/* ---- Frame-slot helpers & dead/redundant store elimination ---- */

static uint8_t *
mj_ensure_skip_buf(_PyJitZone *zone, uint8_t **skip_ptr, uint32_t nins)
{
    if (*skip_ptr == NULL && nins > 0) {
        *skip_ptr = _PyJitZone_Alloc(zone, (size_t)nins);
        if (*skip_ptr != NULL) {
            memset(*skip_ptr, 0, (size_t)nins);
        }
    }
    return *skip_ptr;
}

/* Return 1 if SSA ref `r` (or a val.AsObject / val.FromObject alias of it)
 * is an owned SSA temporary whose ownership is consumed by its transfer. */
int
_PyMethodEffects_RefCarriesOwned(const _PyJitIR *ir, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    while (r < sp.n) {
        const _PyJitIns *ins = &sp.ins[r];
        if (ins->own == _PyJIT_OWN_OWNED) {
            return 1;
        }
        if ((ins->op == _PyJIT_OP_val_AsObject ||
             ins->op == _PyJIT_OP_val_FromObject) &&
            ins->nargs == 1)
        {
            _PyJitRef next = _PyJitSpan_Operands(sp, ins)[0];
            if (next >= r) {
                return 1;
            }
            r = next;
            continue;
        }
        return 0;
    }
    return 0;
}

/* Return 1 if non-Frame.slots instruction `k` may consume an owned SSA temp
 * (mirroring V66/B3 ownership consumers in verify.c).  Such instructions act as
 * ownership barriers for Frame.slots clearing stores: eliding a preceding
 * Frame.slots[s] = 0 across them would leave slot s still owning the temp
 * when `k` consumes it. */
static int
mj_ins_is_owned_ssa_barrier(const _PyJitIR *ir, JitInsSpan sp, uint32_t k)
{
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op == _PyJIT_OP_own_Close) {
        return 1;
    }
    if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs >= 1) {
        _PyJitRef val = _PyJitSpan_Operands(sp, ins)[0];
        if (val < k && _PyMethodEffects_RefCarriesOwned(ir, val)) {
            return 1;
        }
    }
    if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
        ins->field < _PyJIT_FIELD_COUNT &&
        (_PyJit_Fields[ins->field].owned ||
         ins->field == _PyJIT_FIELD_Object_type) &&
        ins->nargs >= 2)
    {
        _PyJitRef val = _PyJitSpan_Operands(sp, ins)[ins->nargs - 1];
        if (val < k && _PyMethodEffects_RefCarriesOwned(ir, val)) {
            return 1;
        }
    }
    if (ins->op == _PyJIT_OP_mem_Store64 && ins->nargs >= 2 &&
        _PyJitIR_Spends(ir, k, 1))
    {
        _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
        if (val < k && _PyMethodEffects_RefCarriesOwned(ir, val)) {
            return 1;
        }
    }
    uint8_t spends = _PyJit_Ops[ins->op].spends;
    if (spends != 0) {
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if ((spends & (1u << i)) != 0 && args[i] < k &&
                _PyMethodEffects_RefCarriesOwned(ir, args[i]))
            {
                return 1;
            }
        }
    }
    return 0;
}

void
_PyMethodJit_MarkDeadFrameStores(_PyJitZone *zone, const _PyJitIR *ir,
                                 uint8_t **skip_ptr)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    if (nins < 2) {
        return;
    }
    /* 1. Backward dead-store elimination: skip a Frame.slots[s] store if a
     * later store overwrites slot s before any guard, read, ownership-transfer
     * barrier, or observable op, and the elided store does not consume an
     * owned SSA temp. */
    uint64_t overwritten[2] = {0, 0};
    int nstores = 0;
    int nloads = 0;
    for (int32_t k = (int32_t)nins - 1; k >= 0; k--) {
        if (*skip_ptr != NULL && (*skip_ptr)[k]) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            nstores++;
            if (ins->snap != _PyJIT_NO_SNAP) {
                overwritten[0] = 0;
                overwritten[1] = 0;
            }
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
            int val_owned = (val < (uint32_t)k &&
                             _PyMethodEffects_RefCarriesOwned(ir, val));
            uint64_t bit = UINT64_C(1) << (slot & 63);
            if ((overwritten[slot >> 6] & bit) && !val_owned) {
                uint8_t *sk = mj_ensure_skip_buf(zone, skip_ptr, nins);
                if (sk != NULL) {
                    sk[k] = 1;
                }
            }
            else {
                if (val_owned) {
                    /* Moving an owned SSA temp into `slot` requires any
                     * preceding release store (Frame.slots[s'] = 0) on another
                     * slot to stay intact so single-owner SSA balance holds. */
                    overwritten[0] = 0;
                    overwritten[1] = 0;
                }
                overwritten[slot >> 6] |= bit;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &slot)) {
            nloads++;
            if (overwritten[0] | overwritten[1]) {
                if (ins->snap != _PyJIT_NO_SNAP) {
                    overwritten[0] = 0;
                    overwritten[1] = 0;
                }
                else {
                    overwritten[slot >> 6] &= ~(UINT64_C(1) << (slot & 63));
                }
            }
            continue;
        }
        if (overwritten[0] | overwritten[1]) {
            /* own.Close and owned SSA consumers are always ownership barriers
             * for Frame.slots even when SAFE_DEALLOC/NODRAIN prevents observing
             * frame contents: eliding a preceding slot-clearing store
             * (Frame.slots[s] = 0) across them leaves slot s still owning the
             * transferred/closed ref. */
            if (mj_ins_is_owned_ssa_barrier(ir, sp, (uint32_t)k) ||
                mj_ins_may_observe_frame(ir, ins))
            {
                overwritten[0] = 0;
                overwritten[1] = 0;
            }
        }
    }

    /* Fast-skip Pass 2 when the block has zero Frame.slots stores (or a single
     * store with zero loads, which can never match a prior value). */
    if (nstores == 0 || (nstores == 1 && nloads == 0)) {
        return;
    }

    /* 2. Forward redundant-store elimination: skip a Frame.slots[s] store when
     * slot s already holds the exact same ref or 64-bit constant (even across
     * guards or loads). */
    uint64_t known[2] = {0, 0};
    _PyJitRef slot_val[MJ_DEAD_STORE_SLOTS];
    for (uint32_t k = 0; k < nins; k++) {
        if (*skip_ptr != NULL && (*skip_ptr)[k]) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
            uint64_t bit = UINT64_C(1) << (slot & 63);
            if (known[slot >> 6] & bit) {
                _PyJitRef prev = slot_val[slot];
                if (prev == val ||
                    (prev < nins && val < nins &&
                     _PyJitOp_IsConst(sp.ins[prev].op) &&
                     _PyJitOp_IsConst(sp.ins[val].op) &&
                     sp.ins[prev].imm == sp.ins[val].imm)) {
                    uint8_t *sk = mj_ensure_skip_buf(zone, skip_ptr, nins);
                    if (sk != NULL) {
                        sk[k] = 1;
                    }
                    continue;
                }
            }
            slot_val[slot] = val;
            known[slot >> 6] |= bit;
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &slot)) {
            slot_val[slot] = (_PyJitRef)k;
            known[slot >> 6] |= UINT64_C(1) << (slot & 63);
            continue;
        }
        if ((known[0] | known[1]) && mj_ins_may_write_frame_slots(ir, ins)) {
            known[0] = 0;
            known[1] = 0;
        }
    }
}



int
_PyMethodOpt_SlotConsumedBeforeGuard(const MJMethod *m, JitBlockId bid,
                                     int slot, uint32_t start_k,
                                     int32_t allow_guard_k,
                                     int32_t *out_load_k,
                                     int32_t *out_clear_k)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int32_t load_k = -1;
    int32_t clear_k = -1;

    for (uint32_t k = start_k; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == slot) {
            clear_k = (int32_t)k;
            break;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl == slot) {
            if (load_k < 0) {
                load_k = (int32_t)k;
            }
            continue;
        }
        if (ins->snap != _PyJIT_NO_SNAP && (int32_t)k != allow_guard_k) {
            return 0;
        }
        _PyJitInsnEffects ie = _PyJitIR_InsEffects(NULL, ins);
        if ((ie.flags & (_PyJIT_IEFF_RAISES | _PyJIT_IEFF_RUNS_PYTHON |
                         _PyJIT_IEFF_READS_FRAME)) != 0 ||
            ie.may_drain || ie.may_dealloc)
        {
            return 0;
        }
    }
    if (clear_k < 0) {
        return 0;
    }
    if (out_load_k != NULL) {
        *out_load_k = load_k;
    }
    if (out_clear_k != NULL) {
        *out_clear_k = clear_k;
    }
    return 1;
}


static int
mj_ins_is_immortal_field_load(const _PyJitIns *ins)
{
    /* All entries in interp->common_consts[] are immortalized at init. */
    return ins->op == _PyJIT_OP_thread_Load &&
           ins->field == _PyJIT_FIELD_Interp_common_consts;
}

int
_PyMethodOpt_InsResultIsUncounted(const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_WORD) {
        MJConstOrigin origin = mj_const_origin(ins);
        if (origin == MJ_CONST_PINNED) {
            return 0;
        }
        if (origin == MJ_CONST_IMMORTAL) {
            return 1;
        }
        PyValueBorrow v = { (uintptr_t)ins->imm };
        if (PyValue_IsNull(v) || PyValue_IsInlineInt(v) ||
            PyValue_IsInlineFloat(v) || PyValue_IsTaggedIndex(v))
        {
            return 1;
        }
        /* Legacy untagged code-rooted constants (from ebb.c/special_calls.c):
         * verify well-formedness before consulting immortality. */
        return !PyValue_IsMalformed(v) && !PyValue_RefcountOnObject(v);
    }
    if (ins->op == _PyJIT_OP_val_None || mj_ins_is_immortal_field_load(ins)) {
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    int64_t ncase = _PyJitIR_Case(ins);
    for (int i = 0; i < info->nensures; i++) {
        if (info->ensures[i].ncase != ncase ||
            info->ensures[i].subject != _PyJIT_FACT_RESULT)
        {
            continue;
        }
        uint8_t f = info->ensures[i].fact;
        if ((_PyJit_Facts[f].implies & _PyJIT_FACTS_UNCOUNTED) != 0) {
            return 1;
        }
        if (f == _PyJIT_FACT_EXACT && info->ensures[i].type != NULL) {
            for (int e = 0; e < _PyJIT_EXACT_TYPES; e++) {
                if (_PyJit_ExactTypes[e].type == info->ensures[i].type) {
                    if ((_PyJit_ExactTypes[e].implies & _PyJIT_FACTS_UNCOUNTED) != 0) {
                        return 1;
                    }
                    break;
                }
            }
        }
    }
    return 0;
}

int
_PyMethodOpt_PredIsPureBranchArm(const MJMethod *m, JitBlockId p,
                                 uint32_t bi, int arm)
{
    if (_PyMethodCfg_TermKind(m, p) != MJ_TERM_BRANCH) {
        return 0;
    }
    JitBlockId s0 = _PyMethodCfg_Succ(m, p, 0);
    JitBlockId s1 = _PyMethodCfg_Succ(m, p, 1);
    if (jit_block_eq(s0, s1) ||
        _PyMethodCfg_Succ(m, p, arm).v != (int32_t)bi)
    {
        return 0;
    }
    uint16_t ng = _PyMethodCfg_NumGuards(m, p);
    for (uint16_t g = 0; g < ng; g++) {
        if (_PyMethodCfg_GuardTarget(m, p, g).v == (int32_t)bi) {
            return 0;
        }
    }
    int32_t aux[MJ_AUX_COUNT];
    (void)_PyMethodCfg_AuxEdges(m, p, aux);
    for (int ai = 0; ai < MJ_AUX_COUNT; ai++) {
        if (aux[ai] == (int32_t)bi) {
            return 0;
        }
    }
    return 1;
}

#endif  /* _PY_JIT_SUPPORTED */
