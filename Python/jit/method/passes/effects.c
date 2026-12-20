/*
 * Single-source instruction and terminator effect queries, X-macro terminator
 * specification table (_PyMethodTermSpec), frame-slot alias analysis, dead
 * frame-store marking, and constant provenance helpers for the Method JIT.
 *
 * Every optimization pass queries _PyMethodTermSpec / _PyMethodEffects_SummarizeTerm
 * and _PyMethodEffects_SummarizeIns rather than hand-switching terminators or
 * raw opcodes, keeping TAKE_ARGS, SPEND_ARGS, ALLOC_INIT, and CASES effects
 * uniform across dom.c, licm.c, rc.c, dom_transfer.c, known_zero.c, and verify.c.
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
_PyMethodEffects_TermNSucc(const MJBlock *b)
{
    (void)mj_term_kind_exhaustive_check;
    assert(mj_term_kind_exhaustive_check(b->term));
    const MJTermSpec *spec = mj_term_spec(b->term);
    if (spec->succ_kind == MJ_TERM_SUCC_CASES) {
        return b->u.cases.ncases;
    }
    return (int)spec->nsucc_min;
}

int
_PyMethodEffects_TermEdgeTplDefSlots(const MJBlock *b, int succ_idx,
                                     int16_t out[2])
{
    const MJTermSpec *spec = mj_term_spec(b->term);
    int n = 0;
    if (spec->edge_write == MJ_TERM_EW_CASES) {
        if (succ_idx >= 0 && succ_idx < b->u.cases.ncases) {
            if (b->u.cases.payload_slot[succ_idx] >= 0) {
                out[n++] = b->u.cases.payload_slot[succ_idx];
            }
            if (b->u.cases.second_slot[succ_idx] >= 0) {
                out[n++] = b->u.cases.second_slot[succ_idx];
            }
        }
    }
    else if (spec->edge_write == MJ_TERM_EW_ALLOC_RESULT) {
        if (succ_idx == 0 && b->u.alloc_init.result_slot >= 0) {
            out[n++] = b->u.alloc_init.result_slot;
        }
    }
    return n;
}

uint64_t
_PyMethodEffects_TermEdgeTplDefs(const MJBlock *b, int succ_idx)
{
    int16_t slots[2];
    int n = _PyMethodEffects_TermEdgeTplDefSlots(b, succ_idx, slots);
    uint64_t mask = 0;
    for (int i = 0; i < n; i++) {
        if ((uint16_t)slots[i] < 64u) {
            mask |= 1ULL << (uint16_t)slots[i];
        }
    }
    return mask;
}

void
_PyMethodEffects_SummarizeTerm(const MJBlock *b, MJTermEffects *out)
{
    assert(mj_term_kind_exhaustive_check(b->term));
    memset(out, 0, sizeof(*out));
    out->frame.reads = mj_slotset_empty();
    out->frame.writes = mj_slotset_empty();

    const MJTermSpec *spec = mj_term_spec(b->term);
    uint16_t eff = spec->effects;

    int nsucc = _PyMethodEffects_TermNSucc(b);
    for (int si = 0; si < nsucc; si++) {
        out->tpl_defs_all |= _PyMethodEffects_TermEdgeTplDefs(b, si);
    }

    if (eff & MJ_TE_DYNAMIC_CALL) {
        /* MJ_TERM_CASES: derive exact effects from call_op + drain_after. */
        uint16_t cop = b->u.cases.call_op;
        const _PyJitOpInfo *ci = &_PyJit_Ops[cop];
        uint8_t cheff = b->u.cases.drain_after
            ? MJ_HEAP_ALL
            : _PyMethodOpt_CallHeapEffects(cop);
        out->heap_effects = cheff;
        out->frame.drains_finalizers = b->u.cases.drain_after ? 1 : 0;
        out->frame.may_run_python = (b->u.cases.drain_after ||
                                     (ci->effects & _PyJIT_EFFECT_runs_python) != 0)
            ? 1 : 0;
        out->frame.may_dealloc = (b->u.cases.drain_after ||
                                  (ci->effects & _PyJIT_EFFECT_releases) != 0)
            ? 1 : 0;
        if (b->u.cases.drain_after ||
            (_PyJit_OpEffectAspects[cop] & _PyJIT_EFF_READS_FRAME_SLOTS) != 0) /* noqa: pj-single-frame-observer-api */
        {
            out->frame.observes_frame = 1;
            out->frame.reads = mj_slotset_all();
        }
        if (b->u.cases.drain_after || mj_call_may_write_slots(cop)) {
            out->frame.writes_frame = 1;
            out->frame.writes = mj_slotset_all();
            if (mj_call_writes_slots_directly(cop)) {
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
        out->frame.reads = mj_slotset_all();
    }
    if (eff & (MJ_TE_WRITES_ALL | MJ_TE_WRITES_CALLER)) {
        out->frame.writes_frame = 1;
        out->frame.writes = mj_slotset_all();
        out->writes_all_slots = 1;
    }
    if (eff & MJ_TE_RUNS_PYTHON) {
        out->frame.may_run_python = 1;
    }
    if (eff & MJ_TE_MAY_DEALLOC) {
        out->frame.may_dealloc = 1;
    }
    if (eff & MJ_TE_MAY_DEOPT) {
        out->frame.may_exit = 1;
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
        if (b->term == MJ_TERM_MATERIALIZE) {
            const MJMatDesc *mat = b->u.materialize.desc;
            for (uint16_t k = 0; k < mat->tpl_count; k++) {
                uint16_t sl = (uint16_t)(mat->tpl_base + k);
                if (sl < 64u) {
                    out->tpl_reads |= 1ULL << sl;
                }
            }
        }
        else if (b->term == MJ_TERM_EXIT_DISPATCH &&
                 b->u.dispatch.fast_call && b->u.dispatch.tail_tuple2)
        {
            if ((uint16_t)b->u.dispatch.ret_tpl0 < 64u) {
                out->tpl_reads |= 1ULL << (uint16_t)b->u.dispatch.ret_tpl0;
            }
            if ((uint16_t)b->u.dispatch.ret_tpl1 < 64u) {
                out->tpl_reads |= 1ULL << (uint16_t)b->u.dispatch.ret_tpl1;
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
        .op = _PyJIT_OP_trace_Const,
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

static int
mj_ptr_may_alias_cur_frame_slots(const _PyJitIR *ir, _PyJitRef r, int depth)
{
    if (depth > 8 || ir == NULL || r >= ir->nins) {
        return 1;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_trace_Frame) {
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt) {
        if (ins->field == _PyJIT_FIELD_Frame_slots) {
            return 1;
        }
        return ins->nargs >= 1
            ? mj_ptr_may_alias_cur_frame_slots(
                  ir, _PyJitIR_Operands(ir, ins)[0], depth + 1)
            : 1;
    }
    if (ins->op == _PyJIT_OP_arith_Add ||
        ins->op == _PyJIT_OP_arith_Sub ||
        ins->op == _PyJIT_OP_arith_And)
    {
        if (ins->nargs == 2) {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            return mj_ptr_may_alias_cur_frame_slots(ir, a[0], depth + 1) ||
                   mj_ptr_may_alias_cur_frame_slots(ir, a[1], depth + 1);
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (ins->rep != _PyJIT_REP_PTR ||
        info->new_frame != 0 ||
        info->fresh != 0 ||
        _PyJitOp_IsBlockPrelude(ins->op) ||
        ins->op == _PyJIT_OP_trace_Slot ||
        ins->op == _PyJIT_OP_val_AsObject)
    {
        return 0;
    }
    if (_PyJitOp_IsLoad(ins->op)) {
        if (_PyJitOp_IsFieldOp(ins->op)) {
            if (ins->field == _PyJIT_FIELD_Thread_current_frame) {
                return 1;
            }
            if (ins->field == _PyJIT_FIELD_Frame_slots) {
                /* obj.LoadField(frame, Frame.slots, -1) yields a pointer
                 * directly to Frame.slots[]; only a fresh child frame cannot alias. */
                if (ins->nargs >= 1) {
                    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
                    if (base < ir->nins &&
                        _PyJit_Ops[ir->ins[base].op].new_frame != 0)
                    {
                        return 0;
                    }
                }
                return 1;
            }
            return 0;
        }
        /* Raw mem.Load* returning a pointer has unknown provenance. */
        return 1;
    }
    return 1;
}

int
_PyMethodEffects_PtrMayAliasCurFrameSlots(const _PyJitIR *ir, _PyJitRef r)
{
    return mj_ptr_may_alias_cur_frame_slots(ir, r, 0);
}

int
_PyMethodEffects_RawMemCanWriteFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (ir != NULL && ins->nargs >= 1) {
        _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
        if (base < ir->nins && ir->ins[base].op == _PyJIT_OP_trace_Frame) {
            int64_t width = _PyJit_Ops[ins->op].mem_width
                ? (int64_t)_PyJit_Ops[ins->op].mem_width : 8;
            return ins->imm < 0 ||
                   ins->imm + width > (int64_t)offsetof(_PyInterpreterFrame, slots);
        }
        return mj_ptr_may_alias_cur_frame_slots(ir, base, 0);
    }
    return 1;
}

int
_PyMethodEffects_OpMayObserveFrameSlots(const _PyJitIns *ins)
{
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        return ins->field == _PyJIT_FIELD_Frame_slots;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        return !_PyJitOp_IsStore(ins->op);
    }
    return (_PyJit_OpEffectAspects[ins->op] & _PyJIT_EFF_READS_FRAME_SLOTS) != 0; /* noqa: pj-single-frame-observer-api */
}

int
_PyMethodEffects_InsMayReadFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (_PyJitOp_IsRawMem(op)) {
        if (_PyJitOp_IsStore(op)) {
            return 0;
        }
        /* Raw memory loads (mem.Load*) may read through direct or derived
         * Frame.slots pointers (LoadField Frame.slots + AddressAt); prove
         * non-aliasing via mj_ptr_may_alias_cur_frame_slots(). */
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (ins->nargs == 1 && base < ir->nins &&
                ir->ins[base].op == _PyJIT_OP_trace_Frame)
            {
                int64_t width = _PyJit_Ops[op].mem_width
                    ? (int64_t)_PyJit_Ops[op].mem_width : 8;
                return ins->imm < 0 ||
                       ins->imm + width > (int64_t)offsetof(_PyInterpreterFrame, slots);
            }
            return mj_ptr_may_alias_cur_frame_slots(ir, base, 0);
        }
        return 1;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (ins->field != _PyJIT_FIELD_Frame_slots) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins && _PyJit_Ops[ir->ins[base].op].new_frame != 0) {
                return 0;
            }
        }
        return 1;
    }
    if ((_PyJit_OpEffectAspects[op] & _PyJIT_EFF_READS_FRAME_SLOTS) == 0) { /* noqa: pj-single-frame-observer-api */
        return 0;
    }
    if (ir != NULL) {
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        if (info->reentry == _PyJIT_REENTRY_NONE &&
            (info->effects & ~_PyJIT_EFFECT_reads) == 0 &&
            !info->frame_args && !info->binds_args && !info->dead_frame)
        {
            const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
            for (int i = 0; i < ins->nargs; i++) {
                if (mj_ptr_may_alias_cur_frame_slots(ir, args[i], 0)) {
                    return 1;
                }
            }
            return 0;
        }
    }
    return 1;
}

int
_PyMethodEffects_InsMayWriteFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op)
            ? _PyMethodEffects_RawMemCanWriteFrameSlots(ir, ins)
            : 0;
    }
    if (_PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (!_PyJitOp_IsStore(op) || ins->field != _PyJIT_FIELD_Frame_slots) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins && _PyJit_Ops[ir->ins[base].op].new_frame != 0) {
                return 0;
            }
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (_PyJitOp_IsLinkWriter(op) &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0)
    {
        return 0;
    }
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (info->reentry >= _PyJIT_REENTRY_DRAINS ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0 ||
        info->binds_args || info->dead_frame)
    {
        return 1;
    }
    return (info->effects & _PyJIT_EFFECT_writes) != 0 &&
           _PyJitOp_WritesField(op, _PyJIT_FIELD_Frame_slots);
}

int
_PyMethodEffects_InsMayObserveFrame(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (ins->snap != _PyJIT_NO_SNAP) {
        return 1;
    }
    return _PyMethodEffects_InsMayReadFrameSlots(ir, ins);
}

void
_PyMethodEffects_SummarizeIns(const _PyJitIR *ir, const _PyJitIns *ins,
                              MJEffects *out)
{
    out->reads = mj_slotset_empty();
    out->writes = mj_slotset_empty();
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    int may_read = _PyMethodEffects_InsMayReadFrameSlots(ir, ins);
    int may_write = _PyMethodEffects_InsMayWriteFrameSlots(ir, ins);
    out->may_exit = (uint8_t)(ins->snap != _PyJIT_NO_SNAP);
    out->observes_frame = (uint8_t)(out->may_exit || may_read);
    out->writes_frame = (uint8_t)(may_write != 0);
    out->may_dealloc = (uint8_t)(
        ins->op == _PyJIT_OP_own_Close
            ? _PyJitClose_MayInvokeDealloc(ins)
            : ((info->effects & _PyJIT_EFFECT_releases) != 0));
    out->drains_finalizers = (uint8_t)(
        ins->op == _PyJIT_OP_own_Close
            ? (((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) ? 0 : 1)
            : (info->reentry >= _PyJIT_REENTRY_DRAINS ||
               ins->op == _PyJIT_OP_frame_DrainFinalizers));
    out->may_run_python = (uint8_t)(
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame)) != 0 ||
        out->drains_finalizers || out->may_dealloc);

    int sl = -1;
    if (ir != NULL && mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        mj_slotset_add(&out->writes, sl);
    }
    else if (ins->op == _PyJIT_OP_obj_AddressAt &&
             ins->field == _PyJIT_FIELD_Frame_slots)
    {
        mj_slotset_add_i64(&out->reads, ins->imm);
        mj_slotset_add_i64(&out->writes, ins->imm);
    }
    else {
        if (ir != NULL && mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            mj_slotset_add(&out->reads, sl);
        }
        else if (out->observes_frame) {
            out->reads = mj_slotset_all();
        }
        if (may_write) {
            out->writes = mj_slotset_all();
        }
    }
}

int
_PyMethodJit_OpCanWriteFrameSlots(const _PyJitIns *ins)
{
    return _PyMethodEffects_InsMayWriteFrameSlots(NULL, ins);
}

int
_PyMethodJit_InsCanObserveFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins) /* noqa: pj-single-frame-observer-api */
{
    return _PyMethodEffects_InsMayReadFrameSlots(ir, ins);
}

/* Eliminate intra-block dead (immediately overwritten) and redundant
 * (same-value, e.g. duplicate zero) stores to Frame.slots[slot] via *skip_ptr. */
void
_PyMethodJit_MarkDeadFrameStores(_PyJitZone *zone, const _PyJitIR *ir,
                                 uint8_t **skip_ptr)
{
    uint32_t nins = ir->nins;
    if (nins < 2) {
        return;
    }
    /* 1. Backward dead-store elimination: skip a Frame.slots[s] store if a
     * later store overwrites slot s before any guard, read, or observable op. */
    uint64_t overwritten[2] = {0, 0};
    int nstores = 0;
    int nloads = 0;
    for (int32_t k = (int32_t)nins - 1; k >= 0; k--) {
        if (*skip_ptr != NULL && (*skip_ptr)[k]) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            nstores++;
            if (ins->snap != _PyJIT_NO_SNAP) {
                overwritten[0] = 0;
                overwritten[1] = 0;
            }
            uint64_t bit = UINT64_C(1) << (slot & 63);
            if (overwritten[slot >> 6] & bit) {
                uint8_t *sk = mj_ensure_skip_buf(zone, skip_ptr, nins);
                if (sk != NULL) {
                    sk[k] = 1;
                }
            }
            else {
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
            if (mj_ins_may_observe_frame(ir, ins)) {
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
        const _PyJitIns *ins = &ir->ins[k];
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
            uint64_t bit = UINT64_C(1) << (slot & 63);
            if (known[slot >> 6] & bit) {
                _PyJitRef prev = slot_val[slot];
                if (prev == val ||
                    (prev < nins && val < nins &&
                     _PyJitOp_IsConst(ir->ins[prev].op) &&
                     _PyJitOp_IsConst(ir->ins[val].op) &&
                     ir->ins[prev].imm == ir->ins[val].imm)) {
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
        if ((known[0] | known[1]) && _PyMethodEffects_InsMayWriteFrameSlots(ir, ins)) {
            known[0] = 0;
            known[1] = 0;
        }
    }
}



int
_PyMethodOpt_SlotConsumedBeforeGuard(const MJBlock *b, int slot,
                                     uint32_t start_k,
                                     int32_t allow_guard_k,
                                     int32_t *out_load_k,
                                     int32_t *out_clear_k)
{
    const _PyJitIR *ir = b->ir;
    int32_t load_k = -1;
    int32_t clear_k = -1;

    for (uint32_t k = start_k; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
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
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if ((info->effects & (_PyJIT_EFFECT_raises |
                              _PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame)) != 0 ||
            info->reentry >= _PyJIT_REENTRY_DRAINS)
        {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close &&
            _PyJitClose_MayInvokeDealloc(ins))
        {
            return 0;
        }
        if (_PyMethodEffects_OpMayObserveFrameSlots(ins)) {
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
    return ins->op == _PyJIT_OP_obj_LoadField &&
           ins->field == _PyJIT_FIELD_Interp_common_consts;
}

int
_PyMethodOpt_InsResultIsUncounted(const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_WORD) {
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

#endif  /* _PY_JIT_SUPPORTED */
