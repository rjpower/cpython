/* Target-agnostic CFG code generator, register allocator driver, unwind
 * assembly, and placement for the method JIT (Python/method_codegen.c).
 *
 * Reuses _PyTraceAlloc_Intervals, _PyTraceAlloc_Allocate, _PyJitCodegen_Lower,
 * _PyTraceTarget_*, _PyMethodTarget_* (Python/method_x64.c), _PyJitMemory_*,
 * and _PyJitUnwind_*. */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_pass.h"        // _PyTraceFold_Builtin
#include "pycore_jit_unwind.h"
#include "pycore_method_jit.h"
#include "pycore_trace.h"
#include "pycore_jit_target.h"
#include "pycore_jit_views.h"

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"             // _PyEval_JitBadEntry
#include "method_jit_internal.h"

#define MJ_MAX_FRAME 65536
#define MJ_MAX_CARRY 2

/* Per-block allocation results computed in Pass 1 and consumed in Pass 2 */
typedef struct {
    _PyJitLoc *loc;
    _PyJitLoc *cur;
    _PyTraceHold *holds;
    uint32_t nholds;
    uint32_t *end;
    uint16_t *uses;
    uint32_t nspills;
    uint8_t *skip;              // optional [nins]: 1 => skip lowering ins k
} BlockAlloc;

/* Cross-block register carry plan for a single-predecessor block B (pred -> B).
 * Covers both CASES payload handoff (pred_case >= 0) and JUMP/BRANCH
 * TplStore -> TplLoad carry (pred_case == -1). */
typedef struct {
    int32_t pred;
    int8_t pred_case;
    uint8_t ncarry;
    uint8_t active;
    uint16_t tpl_slot[MJ_MAX_CARRY];
    uint16_t load_ins[MJ_MAX_CARRY];
    uint16_t store_ins[MJ_MAX_CARRY];
    _PyJitRef src_ref[MJ_MAX_CARRY];
    uint8_t need_mem[MJ_MAX_CARRY];
} MJCarry;

/* Shared method-wide constant pool (deduplicated 64-bit values) */
typedef struct {
    uint64_t *vals;
    int *labels;
    uint32_t n, cap;
} ConstPool;

/* Dynamically grown map from _PyJitCodegen exit index to target block label */
typedef struct {
    int *items;
    int cap;
} ExitAliases;

static int32_t
block_close_ip_word(const MJBlock *b, uint32_t ins_idx)
{
    for (uint16_t i = 0; i < b->nclose_ips; i++) {
        if (b->close_ips[i].ins_idx == ins_idx) {
            return (int32_t)b->close_ips[i].py_word;
        }
    }
    return -1;
}

static uint16_t
const_pool_add(_PyJitZone *zone, ConstPool *cp, uint64_t v)
{
    for (uint32_t i = 0; i < cp->n; i++) {
        if (cp->vals[i] == v) {
            return (uint16_t)i;
        }
    }
    if (cp->n == cp->cap) {
        uint32_t want = cp->cap ? cp->cap * 2 : 32;
        uint64_t *nv = _PyJitZone_Grow(zone, cp->vals,
                                         (size_t)cp->cap * sizeof(uint64_t),
                                         (size_t)want * sizeof(uint64_t));
        int *nl = _PyJitZone_Grow(zone, cp->labels,
                                    (size_t)cp->cap * sizeof(int),
                                    (size_t)want * sizeof(int));
        if (nv == NULL || nl == NULL) {
            return UINT16_MAX;
        }
        cp->vals = nv;
        cp->labels = nl;
        cp->cap = want;
    }
    uint32_t idx = cp->n++;
    cp->vals[idx] = v;
    cp->labels[idx] = -1;
    return (uint16_t)idx;
}

static void
bind_block_alloc(_PyJitCodegen *c, const _PyJitIR *ir, const BlockAlloc *ba)
{
    c->ir = ir;
    c->end = ba->end;
    c->uses = ba->uses;
    c->loc = ba->loc;
    c->cur = NULL;
    c->holds = NULL;
    c->nholds = 0;
    c->consts = NULL;
    c->const_label = NULL;
    c->nconsts = 0;
    c->nspills = 0;
    c->loop = UINT32_MAX;
}

static void
bind_block_emit(_PyJitCodegen *c, const _PyJitIR *ir, const BlockAlloc *ba)
{
    c->ir = ir;
    c->end = ba != NULL ? ba->end : NULL;
    c->uses = ba != NULL ? ba->uses : NULL;
    c->loc = ba != NULL ? ba->loc : NULL;
    c->cur = ba != NULL ? ba->cur : NULL;
    c->holds = ba != NULL ? ba->holds : NULL;
    c->nholds = ba != NULL ? ba->nholds : 0;
    c->next_hold = 0;
    c->nlive = 0;
    c->slot_next = 0;
    c->has_facts = 0;
    c->fused_value = _PyJIT_NO_REF;
    c->fuse_want = _PyJIT_NO_REF;
}

static void
extend_use(_PyJitCodegen *c, uint32_t nins, _PyJitRef v)
{
    if (v == _PyJIT_NO_REF || v >= nins) {
        return;
    }
    if (c->end[v] < nins) {
        c->end[v] = nins;
    }
    if (c->uses[v] != UINT16_MAX) {
        c->uses[v]++;
    }
}

static void
extend_term_uses(_PyJitCodegen *c, const MJBlock *b, const MJCarry *carries,
                 const int32_t *next_in_order)
{
    uint32_t nins = b->ir->nins;
    switch (b->term) {
        case MJ_TERM_JUMP:
            if (b->succ[0] >= 0) {
                const MJCarry *cy = &carries[b->succ[0]];
                if (cy->pred == (int32_t)b->id && cy->pred_case < 0) {
                    for (uint8_t i = 0; i < cy->ncarry; i++) {
                        extend_use(c, nins, cy->src_ref[i]);
                    }
                }
            }
            break;
        case MJ_TERM_BRANCH:
            extend_use(c, nins, b->u.branch.cond);
            if (next_in_order[b->id] >= 0) {
                const MJCarry *cy = &carries[next_in_order[b->id]];
                if (cy->pred == (int32_t)b->id && cy->pred_case < 0) {
                    for (uint8_t i = 0; i < cy->ncarry; i++) {
                        extend_use(c, nins, cy->src_ref[i]);
                    }
                }
            }
            break;
        case MJ_TERM_CASES:
            for (int i = 0; i < b->u.cases.call_nargs; i++) {
                extend_use(c, nins, b->u.cases.call_args[i]);
            }
            extend_use(c, nins, b->u.cases.call_out_slot);
            break;
        case MJ_TERM_TAKE_ARGS:
            extend_use(c, nins, b->u.take_args.child);
            extend_use(c, nins, b->u.take_args.dst_off);
            extend_use(c, nins, b->u.take_args.first);
            extend_use(c, nins, b->u.take_args.count);
            break;
        case MJ_TERM_ALLOC_INIT:
            extend_use(c, nins, b->u.alloc_init.cls);
            break;
        case MJ_TERM_GEN_SUSPEND:
            extend_use(c, nins, b->u.gen_suspend.value);
            break;
        case MJ_TERM_GEN_RETURN:
            extend_use(c, nins, b->u.gen_return.value);
            break;
        case MJ_TERM_EXIT_DISPATCH:
            extend_use(c, nins, b->u.dispatch.frame);
            extend_use(c, nins, b->u.dispatch.pc);
            break;
        default:
            break;
    }
}

static int
sig_has_fpr_ret(const _PyTraceCSig *sig)
{
    _PyTraceCallLayout layout;
    if (_PyTraceAbi_Classify(&_PyTraceTarget_CAbi, sig, &layout) < 0) {
        return 1;
    }
    if (!layout.result_in_memory) {
        for (int r = 0; r < layout.nresult; r++) {
            if (layout.result[r].at.where == _PyJIT_LOC_FPR) {
                return 1;
            }
        }
    }
    return 0;
}

static void
emit_carry_moves(_PyJitCodegen *c, const MJMethod *m, const BlockAlloc *ballocs,
                 int32_t src_bid, int32_t dst_bid, const MJCarry *carries)
{
    if (dst_bid < 0) {
        return;
    }
    const MJCarry *cy = &carries[dst_bid];
    if (!cy->active || cy->pred != src_bid || cy->pred_case >= 0 || cy->ncarry == 0) {
        return;
    }
    const MJBlock *dst = &m->blocks[dst_bid];
    _PyTraceMove moves[MJ_MAX_CARRY];
    int nm = 0;
    for (uint8_t i = 0; i < cy->ncarry; i++) {
        _PyJitLoc src_loc = c->loc[cy->src_ref[i]];
        _PyJitLoc dst_loc = ballocs[dst_bid].loc[cy->load_ins[i]];
        int cls = _PyJitCodegen_Class(dst->ir, cy->load_ins[i]);
        moves[nm++] = (_PyTraceMove){dst_loc, src_loc, cls};
    }
    _PyTraceAlloc_ParallelMove(c, moves, nm);
}

static void
record_exit_alias(_PyJitCodegen *c, _PyJitZone *zone, ExitAliases *ea,
                  int exit_idx, int label)
{
    if (exit_idx >= ea->cap) {
        int want = ea->cap ? ea->cap * 2 : 64;
        while (want <= exit_idx) {
            want *= 2;
        }
        int *more = _PyJitZone_Grow(zone, ea->items,
                                      (size_t)ea->cap * sizeof(int),
                                      (size_t)want * sizeof(int));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return;
        }
        for (int i = ea->cap; i < want; i++) {
            more[i] = -1;
        }
        ea->items = more;
        ea->cap = want;
    }
    ea->items[exit_idx] = label;
}

static inline void
mj_verify_body_gates(const MJMethod *m, const uint32_t *body_gate_off,
                     const uint32_t *divert_stub_off)
{
#ifndef NDEBUG
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].needs_gate) {
            assert(body_gate_off[w] != UINT32_MAX);
            assert(divert_stub_off[w] != UINT32_MAX);
        }
    }
#else
    (void)m;
    (void)body_gate_off;
    (void)divert_stub_off;
#endif
}

/* ---- Block lowering & CFG simplification ------------------------------- */

static void
emit_cases_payload(_PyJitCodegen *c, const MJBlock *b, int ci,
                   const _PyJitOpInfo *info, const _PyJitLoc *parts,
                   const BlockAlloc *ballocs, const MJCarry *carries)
{
    const _PyTraceCOutcome *o = &info->outcomes[ci];
    if (b->u.cases.payload_slot[ci] < 0 || o->payload == _PyTRACE_PART_NONE) {
        return;
    }
    assert(o->payload < _PyTRACE_NPARTS);
    int cls = info->cases[ci] == _PyJIT_REP_F64 ? _PyTRACE_FPR : _PyTRACE_GPR;
    int32_t tgt = b->succ[ci];
    const MJCarry *cy = (tgt >= 0) ? &carries[tgt] : NULL;
    if (cy != NULL && cy->active && cy->pred == (int32_t)b->id &&
        cy->pred_case == ci && cy->ncarry == 1) {
        _PyJitLoc dst_loc = ballocs[tgt].loc[cy->load_ins[0]];
        _PyTraceTarget_MovePart(c, dst_loc, parts[o->payload], cls,
                                o->width, o->is_signed);
        if (cy->need_mem[0]) {
            _PyMethodTarget_StoreTplSlot(c, b->u.cases.payload_slot[ci], dst_loc,
                                         cls, 8, 0, 0);
        }
        return;
    }
    _PyMethodTarget_StoreTplSlot(c, b->u.cases.payload_slot[ci], parts[o->payload],
                                 cls, o->width, o->is_signed, 0);
}

/* Generic multi-way C call terminator (1..3 cases), sharing the same
 * _PyJitCodegen_Call / _PyTraceTarget_Test contract as trace_backend.c. */
static void
emit_cases_terminator(_PyJitCodegen *c, const MJMethod *m, const MJBlock *b,
                      const BlockAlloc *ballocs, const MJCarry *carries,
                      MJTrampolines *tramps, int32_t next_bid)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[b->u.cases.call_op];
    const _PyTraceCSig *sig = &info->csig;
    int to_area = info->out == _PyTRACE_OUT_AREA;
    assert(sig->nargs == b->u.cases.call_nargs + to_area && info->outcomes != NULL);

    _PyTraceCallArg args[_PyTRACE_MAX_C_ARGS];
    for (int i = 0; i < b->u.cases.call_nargs; i++) {
        args[i] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, c->loc[b->u.cases.call_args[i]], 0};
    }
    if (to_area) {
        args[b->u.cases.call_nargs] = (_PyTraceCallArg){
            _PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off
        };
    }

    _PyJitLoc slot = {_PyJIT_LOC_NONE, 0, 0};
    if (info->out == _PyTRACE_OUT_SLOT) {
        slot = c->loc[b->u.cases.call_args[b->u.cases.call_nargs - 1]];
        if (slot.where == _PyJIT_LOC_GPR &&
            !(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & (1u << slot.reg))) {
            assert(info->area == 0);
            _PyJitLoc kept = _PyJitCodegen_AreaLoc(c, 0);
            _PyTraceTarget_Move(c, kept, slot, _PyTRACE_GPR);
            slot = kept;
        }
    }

    _PyJitCodegen_EmitHonestyEnter(c, info);
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_CallCValueArea(b->u.cases.call_op) >= 0) {
        if (_PyJitCodegen_CallCValue(c, b->u.cases.call_op, b->u.cases.call_args, &layout) < 0) {
            return;
        }
    }
    else {
        _PyTraceCallArg result = {_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off};
        if (_PyJitCodegen_Call(c, info->call, sig, args, &result, &layout) < 0) {
            return;
        }
    }
    _PyJitCodegen_EmitHonestyLeave(c, info);

    /* Drain pending finalizers ONCE right after the C call when results live
     * only in integer return registers or stack memory (preserving return
     * registers in the shared trampoline), instead of duplicating the check
     * across every case outcome. */
    int has_fpr_ret = 0;
    if (!layout.result_in_memory) {
        for (int r = 0; r < layout.nresult; r++) {
            if (layout.result[r].at.where == _PyJIT_LOC_FPR) {
                has_fpr_ret = 1;
            }
        }
    }
    int drain_once = b->u.cases.drain_after && !has_fpr_ret;
    if (drain_once) {
        _PyMethodTarget_EmitDrainCheck(c, tramps, 1);
    }

    _PyJitLoc parts[_PyTRACE_NPARTS];
    for (int p = 0; p < _PyTRACE_NPARTS; p++) {
        parts[p] = (_PyJitLoc){_PyJIT_LOC_NONE, 0, 0};
    }
    for (int r = 0; r < 2 && r < layout.nresult && !layout.result_in_memory; r++) {
        parts[_PyTRACE_PART_R0 + r] = layout.result[r].at;
    }
    for (uint32_t w = 0; w < 3 && 8 * w < info->area; w++) {
        parts[_PyTRACE_PART_M0 + w] = _PyJitCodegen_AreaLoc(c, (int)w);
    }
    parts[_PyTRACE_PART_SLOT] = slot;

    int need_body[MJ_MAX_CASES];
    int case_lbl[MJ_MAX_CASES];
    for (int ci = 0; ci < b->u.cases.ncases; ci++) {
        const _PyTraceCOutcome *o = &info->outcomes[ci];
        int has_payload = (b->u.cases.payload_slot[ci] >= 0 && o->payload != _PyTRACE_PART_NONE);
        if (has_payload && b->succ[ci] >= 0) {
            int32_t tgt = b->succ[ci];
            const MJCarry *cy = &carries[tgt];
            if (cy->active && cy->pred == (int32_t)b->id &&
                cy->pred_case == ci && cy->ncarry == 1 && !cy->need_mem[0] &&
                o->width == 8 &&
                _PyJitLoc_Equal(ballocs[tgt].loc[cy->load_ins[0]], parts[o->payload])) {
                has_payload = 0;
            }
        }
        int has_second = (b->u.cases.second_slot[ci] >= 0);
        int has_drain = (b->u.cases.drain_after && !drain_once);
        need_body[ci] = has_payload || has_second || has_drain;
        case_lbl[ci] = need_body[ci]
            ? _PyJitAsm_Label(&c->a)
            : m->blocks[b->succ[ci]].label;
    }

    /* Fast path for 2-case CASES when case 1 needs no slot-store body (the 95%
     * common case: case 0 is hot, case 1 is cold err/miss/due): invert case 0's
     * test to jump directly to succ[1], and fall straight through into case 0's
     * body and next_bid with zero extra jumps. */
    if (b->u.cases.ncases == 2 && !need_body[1] && info->outcomes[0].ntests > 0) {
        const _PyTraceCOutcome *o0 = &info->outcomes[0];
        for (int t = 0; t < o0->ntests; t++) {
            _PyTraceTarget_Test(c, &o0->tests[t], parts[o0->tests[t].part],
                                0, 0, case_lbl[1]);
        }
        if (need_body[0]) {
            emit_cases_payload(c, b, 0, info, parts, ballocs, carries);
            if (b->u.cases.second_slot[0] >= 0) {
                _PyMethodTarget_StoreTplSlot(c, b->u.cases.second_slot[0],
                                             parts[_PyTRACE_PART_SLOT],
                                             _PyTRACE_GPR, 8, 0, 1);
            }
            if (b->u.cases.drain_after && !drain_once) {
                _PyMethodTarget_EmitDrainCheck(c, tramps, 0);
            }
        }
        if (b->succ[0] != next_bid) {
            _PyTraceTarget_Jump(c, m->blocks[b->succ[0]].label);
        }
        return;
    }

    if (b->u.cases.ncases > 1) {
        for (int ci = 0; ci < b->u.cases.ncases; ci++) {
            const _PyTraceCOutcome *o = &info->outcomes[ci];
            if (ci == b->u.cases.ncases - 1 || o->ntests == 0) {
                if (!need_body[ci] && b->succ[ci] == next_bid) {
                    /* Will fall straight through if no body stubs follow. */
                    int any_body = 0;
                    for (int k = 0; k < b->u.cases.ncases; k++) {
                        if (need_body[k]) {
                            any_body = 1;
                            break;
                        }
                    }
                    if (!any_body) {
                        break;
                    }
                }
                _PyTraceTarget_Jump(c, case_lbl[ci]);
                break;
            }
            if (o->ntests == 1) {
                _PyTraceTarget_Test(c, &o->tests[0], parts[o->tests[0].part],
                                    ci, 1, case_lbl[ci]);
            }
            else {
                int miss = _PyJitAsm_Label(&c->a);
                for (int t = 0; t < o->ntests; t++) {
                    _PyTraceTarget_Test(c, &o->tests[t], parts[o->tests[t].part],
                                        ci, 0, miss);
                }
                _PyTraceTarget_Jump(c, case_lbl[ci]);
                _PyJitAsm_Bind(&c->a, miss);
            }
        }
    }

    /* Emit only cases that need a body, placing any case whose succ matches
     * next_bid last so it falls straight through without a jump. */
    int body_order[MJ_MAX_CASES];
    int nbodies = 0;
    int fall_ci = -1;
    for (int ci = 0; ci < b->u.cases.ncases; ci++) {
        if (!need_body[ci]) {
            continue;
        }
        if (fall_ci < 0 && b->succ[ci] == next_bid) {
            fall_ci = ci;
        }
        else {
            body_order[nbodies++] = ci;
        }
    }
    if (fall_ci >= 0) {
        body_order[nbodies++] = fall_ci;
    }
    for (int bi = 0; bi < nbodies; bi++) {
        int ci = body_order[bi];
        if (b->u.cases.ncases > 1) {
            _PyJitAsm_Bind(&c->a, case_lbl[ci]);
        }
        emit_cases_payload(c, b, ci, info, parts, ballocs, carries);
        if (b->u.cases.second_slot[ci] >= 0) {
            _PyMethodTarget_StoreTplSlot(c, b->u.cases.second_slot[ci],
                                         parts[_PyTRACE_PART_SLOT],
                                         _PyTRACE_GPR, 8, 0, 1);
        }
        if (b->u.cases.drain_after && !drain_once) {
            _PyMethodTarget_EmitDrainCheck(c, tramps, 0);
        }
        int32_t tgt = b->succ[ci];
        if (!(bi == nbodies - 1 && tgt == next_bid)) {
            _PyTraceTarget_Jump(c, m->blocks[tgt].label);
        }
    }
    if (b->u.cases.ncases == 1 && nbodies == 0 && b->succ[0] != next_bid) {
        _PyTraceTarget_Jump(c, m->blocks[b->succ[0]].label);
    }
}

static void
emit_block(_PyJitCodegen *c, MJMethod *m, const MJBlock *b,
           const BlockAlloc *ballocs, const MJCarry *carries,
           MJTrampolines *tramps, int32_t next_bid, int inline_hot_dispatch,
           uint32_t *body_gate_off, MJSiteEmit *site_emits,
           ExitAliases *exit_aliases)
{
    const BlockAlloc *ba = &ballocs[b->id];
    _PyJitAsm_Bind(&c->a, b->label);
    if (b->has_body_gate && b->py_word >= 0) {
        body_gate_off[b->py_word] = c->a.len;
        _PyMethodTarget_EmitBodyGate(c);
    }

    const _PyJitIR *ir = b->ir;
    bind_block_emit(c, ir, ba);

    int first_exit = c->nexits;
    if (ir->nins > 0) {
        int need_facts = 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            uint16_t op = ir->ins[k].op;
            if (op == _PyJIT_OP_own_Dup || op == _PyJIT_OP_own_Close ||
                op == _PyJIT_OP_val_AsDouble) {
                need_facts = 1;
                break;
            }
        }
        if (need_facts && _PyJitFacts_Build(&c->facts, ir) == 0) {
            c->has_facts = 1;
        }
        memcpy(c->cur, c->loc, (size_t)ir->nins * sizeof(_PyJitLoc));
        for (uint32_t k = 0; k < ir->nins && !c->a.failed; k++) {
            c->at = k;
            _PyTraceAlloc_Enter(c, k);
            if (ba->skip != NULL && ba->skip[k]) {
                continue;
            }
            if (b->term == MJ_TERM_BRANCH && k == ir->nins - 1 &&
                b->u.branch.cond == k && c->uses[k] == 1 &&
                _PyJit_Ops[ir->ins[k].op].lowering == _PyJIT_LOWER_MACHINE &&
                (_PyJit_Machine[ir->ins[k].op].flags & _PyJIT_CON_FUSES)) {
                c->fuse_want = k;
            }
            int32_t close_ip = (ir->ins[k].op == _PyJIT_OP_own_Close)
                ? block_close_ip_word(b, k) : -1;
            int prev_ncolds = c->ncolds;
            if (!_PyMethodTarget_LowerOp(c, m, (_PyJitRef)k, tramps, close_ip)) {
                _PyJitCodegen_Lower(c, (_PyJitRef)k);
            }
            for (int ci = prev_ncolds; ci < c->ncolds; ci++) {
                c->colds[ci].ip_word = close_ip;
            }
        }
    }
    if (c->a.failed) {
        return;
    }

    /* Record label aliases for any guard/checked-op exits emitted in this block */
    for (int e = first_exit; e < c->nexits && !c->a.failed; e++) {
        uint16_t g = c->exits[e].snap;
        assert(g < b->nguards);
        int32_t tgt_bid = b->guard_targets[g];
        record_exit_alias(c, &m->zone, exit_aliases, e, m->blocks[tgt_bid].label);
    }
    if (c->a.failed) {
        return;
    }

    switch (b->term) {
        case MJ_TERM_JUMP:
            emit_carry_moves(c, m, ballocs, (int32_t)b->id, b->succ[0], carries);
            if (b->succ[0] != next_bid) {
                _PyTraceTarget_Jump(c, m->blocks[b->succ[0]].label);
            }
            break;
        case MJ_TERM_BRANCH: {
            int32_t t_bid = b->succ[0];
            int32_t f_bid = b->succ[1];
            if (t_bid == f_bid) {
                c->fused_value = _PyJIT_NO_REF;
                c->fuse_want = _PyJIT_NO_REF;
                if (t_bid != next_bid) {
                    _PyTraceTarget_Jump(c, m->blocks[t_bid].label);
                }
            }
            else if (f_bid == next_bid) {
                _PyTraceTarget_BranchCond(c, b->u.branch.cond, m->blocks[t_bid].label, 1);
                emit_carry_moves(c, m, ballocs, (int32_t)b->id, f_bid, carries);
            }
            else if (t_bid == next_bid) {
                _PyTraceTarget_BranchCond(c, b->u.branch.cond, m->blocks[f_bid].label, 0);
                emit_carry_moves(c, m, ballocs, (int32_t)b->id, t_bid, carries);
            }
            else {
                _PyTraceTarget_BranchCond(c, b->u.branch.cond, m->blocks[t_bid].label, 1);
                _PyTraceTarget_Jump(c, m->blocks[f_bid].label);
            }
            break;
        }
        case MJ_TERM_CASES:
            emit_cases_terminator(c, m, b, ballocs, carries, tramps, next_bid);
            break;
        default:
            _PyMethodTarget_EmitTerminator(c, m, b, tramps, next_bid,
                                           inline_hot_dispatch, site_emits);
            break;
    }
}

static void
mj_block_succs(const MJBlock *b, int32_t out[MJ_MAX_CASES], int *nout)
{
    int n = 0;
    switch (b->term) {
        case MJ_TERM_JUMP:
        case MJ_TERM_JUMP_WARM:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
            if (b->succ[0] >= 0) {
                out[n++] = b->succ[0];
            }
            break;
        case MJ_TERM_BRANCH:
        case MJ_TERM_ALLOC_INIT:
            if (b->succ[0] >= 0) {
                out[n++] = b->succ[0];
            }
            if (b->succ[1] >= 0) {
                out[n++] = b->succ[1];
            }
            break;
        case MJ_TERM_CASES:
            for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                if (b->succ[ci] >= 0) {
                    out[n++] = b->succ[ci];
                }
            }
            break;
        default:
            break;
    }
    *nout = n;
}

static int
mj_ir_is_const_only(const _PyJitIR *ir)
{
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (ir->ins[k].op != _PyJIT_OP_trace_Const) {
            return 0;
        }
    }
    return 1;
}

static int
mj_is_empty_jump(const MJMethod *m, int32_t bid)
{
    if (bid < 0) {
        return 0;
    }
    const MJBlock *b = &m->blocks[bid];
    return !b->has_body_gate && b->nguards == 0 &&
           b->term == MJ_TERM_JUMP && b->succ[0] >= 0 && b->succ[0] != bid &&
           mj_ir_is_const_only(b->ir);
}

static int32_t
mj_resolve_empty(const MJMethod *m, int32_t bid)
{
    int32_t slow = bid, fast = bid;
    while (mj_is_empty_jump(m, fast)) {
        fast = m->blocks[fast].succ[0];
        if (!mj_is_empty_jump(m, fast)) {
            return fast;
        }
        fast = m->blocks[fast].succ[0];
        slow = m->blocks[slow].succ[0];
        if (fast == slow) {
            return bid;
        }
    }
    return fast;
}

static void
mj_thread_empty_jumps(MJMethod *m)
{
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            m->winfo[w].entry_block = mj_resolve_empty(m, m->winfo[w].entry_block);
        }
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        MJBlock *b = &m->blocks[bi];
        switch (b->term) {
            case MJ_TERM_JUMP:
            case MJ_TERM_JUMP_WARM:
            case MJ_TERM_TAKE_ARGS:
            case MJ_TERM_SPEND_ARGS:
                b->succ[0] = mj_resolve_empty(m, b->succ[0]);
                break;
            case MJ_TERM_BRANCH:
            case MJ_TERM_ALLOC_INIT:
                b->succ[0] = mj_resolve_empty(m, b->succ[0]);
                b->succ[1] = mj_resolve_empty(m, b->succ[1]);
                break;
            case MJ_TERM_CASES:
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    b->succ[ci] = mj_resolve_empty(m, b->succ[ci]);
                }
                break;
            default:
                break;
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            b->guard_targets[g] = mj_resolve_empty(m, b->guard_targets[g]);
        }
    }
}

static void
mj_fill_unit_tables(const MJMethod *m, uint32_t hot_len,
                    uint8_t *hot_base, uint8_t *cold_base,
                    const uint32_t *entry_off, const MJSiteEmit *site_emits,
                    const void **table)
{
    _PyJitUnit *unit = m->unit;

    for (uint32_t w = 0; w < m->nwords; w++) {
        table[w] = (const void *)_PyEval_JitBadEntry;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        unit->arms[w] = m->winfo[w].lowered ? m->winfo[w].handler : 0;
        table[w] = (const void *)_PyJitAsm_ResolveOffset(
            entry_off[w], hot_len, hot_base, cold_base);
    }

    for (uint32_t k = 0; k < m->nsites; k++) {
        const MJSiteEmit *se = &site_emits[k];
        unit->sites[k].jump = _PyJitAsm_ResolveOffset(
            se->jump_off, hot_len, hot_base, cold_base);
        unit->sites[k].gate = _PyJitAsm_ResolveOffset(
            se->gate_off, hot_len, hot_base, cold_base);
        unit->sites[k].trampoline = _PyJitAsm_ResolveOffset(
            se->tramp_off, hot_len, hot_base, cold_base);
    }
}

static void
mj_dedup_empty_exits(MJMethod *m)
{
    uint32_t nb = m->nblocks;
    int32_t *remap = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    if (remap == NULL) {
        return;
    }
    int32_t canon_redirect = -1;
    int changed = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        remap[bi] = (int32_t)bi;
        const MJBlock *b = &m->blocks[bi];
        if (b->ir->nins != 0 || b->has_body_gate) {
            continue;
        }
        if (b->term == MJ_TERM_EXIT_REDIRECT) {
            if (canon_redirect < 0) {
                canon_redirect = (int32_t)bi;
            }
            else {
                remap[bi] = canon_redirect;
                changed = 1;
            }
        }
        else if (b->term == MJ_TERM_EXIT_RAISE ||
                 b->term == MJ_TERM_EXIT_MISS ||
                 b->term == MJ_TERM_EXIT_INTERPRET) {
            for (uint32_t prev = 0; prev < bi; prev++) {
                if (remap[prev] != (int32_t)prev) {
                    continue;
                }
                const MJBlock *p = &m->blocks[prev];
                if (p->ir->nins != 0 || p->has_body_gate || p->term != b->term) {
                    continue;
                }
                int same = (b->term == MJ_TERM_EXIT_RAISE)
                    ? (p->u.exit_raise.word == b->u.exit_raise.word &&
                       p->u.exit_raise.entry == b->u.exit_raise.entry &&
                       p->u.exit_raise.use_frame_ip == b->u.exit_raise.use_frame_ip)
                    : (p->u.exit.word == b->u.exit.word);
                if (same) {
                    remap[bi] = (int32_t)prev;
                    changed = 1;
                    break;
                }
            }
        }
    }
    if (!changed) {
        return;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            m->winfo[w].entry_block = remap[m->winfo[w].entry_block];
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        MJBlock *b = &m->blocks[bi];
        switch (b->term) {
            case MJ_TERM_JUMP:
            case MJ_TERM_JUMP_WARM:
            case MJ_TERM_TAKE_ARGS:
            case MJ_TERM_SPEND_ARGS:
                if (b->succ[0] >= 0) b->succ[0] = remap[b->succ[0]];
                break;
            case MJ_TERM_BRANCH:
            case MJ_TERM_ALLOC_INIT:
                if (b->succ[0] >= 0) b->succ[0] = remap[b->succ[0]];
                if (b->succ[1] >= 0) b->succ[1] = remap[b->succ[1]];
                break;
            case MJ_TERM_CASES:
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    if (b->succ[ci] >= 0) b->succ[ci] = remap[b->succ[ci]];
                }
                break;
            default:
                break;
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (b->guard_targets[g] >= 0) {
                b->guard_targets[g] = remap[b->guard_targets[g]];
            }
        }
    }
}

/* Fold constant-TplStore jump adapters into pure MJ_TERM_BRANCH targets:
 * e.g. B_yes: TplStore(1, #0); jump(B_test) + B_test: Eq(TplLoad #0, 0) ? F : T
 * redirects B_yes directly to T (and B_no directly to F).  Subsequent backward
 * tpl_slot liveness deletes the now-dead TplStore and threads the empty jump. */
static int
mj_fold_const_tpl_jumps(MJMethod *m)
{
    int changed = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        MJBlock *p = &m->blocks[bi];
        if (p->has_body_gate || p->nguards != 0 || p->term != MJ_TERM_JUMP) {
            continue;
        }
        int32_t tbid = p->succ[0];
        if (tbid < 0 || tbid == (int32_t)bi) {
            continue;
        }
        const MJBlock *t = &m->blocks[tbid];
        if (t->has_body_gate || t->ir->nins == 0 || t->ir->nins > 64) {
            continue;
        }
        int is_pure_branch = (t->nguards == 0 && t->term == MJ_TERM_BRANCH &&
                              t->u.branch.cond != _PyJIT_NO_REF &&
                              t->u.branch.cond < t->ir->nins);
        /* P must contain only trace.Const and trace.TplStore(const, slot<64). */
        uint64_t has_slot = 0;
        int64_t slot_val[64];
        const _PyJitIR *pir = p->ir;
        int p_ok = 1;
        for (uint32_t k = 0; k < pir->nins; k++) {
            const _PyJitIns *ins = &pir->ins[k];
            if (ins->op == _PyJIT_OP_trace_Const) {
                continue;
            }
            if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
                ins->imm >= 0 && ins->imm < 64) {
                _PyJitRef v = _PyJitIR_Operands(pir, ins)[0];
                if (v < pir->nins && pir->ins[v].op == _PyJIT_OP_trace_Const) {
                    has_slot |= (1ULL << ins->imm);
                    slot_val[ins->imm] = pir->ins[v].imm;
                    continue;
                }
            }
            p_ok = 0;
            break;
        }
        if (!p_ok || has_slot == 0) {
            continue;
        }
        /* Symbolically evaluate pure prefix of T using P's constant tpl_slots.
         * Handles both guaranteed-failing leading trace.Guard(0) and pure
         * MJ_TERM_BRANCH targets. */
        const _PyJitIR *tir = t->ir;
        uint8_t t_has[64];
        int64_t t_val[64];
        int t_ok = 1;
        int redirected = 0;
        for (uint32_t k = 0; k < tir->nins; k++) {
            const _PyJitIns *ins = &tir->ins[k];
            t_has[k] = 0;
            if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1 &&
                ins->snap != _PyJIT_NO_SNAP) {
                _PyJitRef cond = _PyJitIR_Operands(tir, ins)[0];
                if (cond < k && t_has[cond] && t_val[cond] == 0) {
                    p->succ[0] = t->guard_targets[ins->snap];
                    changed = 1;
                    redirected = 1;
                    break;
                }
                t_ok = 0;
                break;
            }
            if (ins->op == _PyJIT_OP_trace_Const) {
                t_has[k] = 1;
                t_val[k] = ins->imm;
            }
            else if (ins->op == _PyJIT_OP_trace_TplLoad &&
                     ins->imm >= 0 && ins->imm < 64 &&
                     (has_slot & (1ULL << ins->imm))) {
                t_has[k] = 1;
                t_val[k] = slot_val[ins->imm];
            }
            else if (ins->nargs > 0 && ins->nargs <= _PyJIT_MAX_ARGS &&
                     _PyJit_Ops[ins->op].pure && _PyJit_Ops[ins->op].ncases == 1 &&
                     _PyJit_Ops[ins->op].nrequires == 0) {
                const _PyJitRef *a = _PyJitIR_Operands(tir, ins);
                uint64_t cv[_PyJIT_MAX_ARGS] = {0};
                int all_c = 1;
                for (int j = 0; j < ins->nargs; j++) {
                    if (a[j] >= k || !t_has[a[j]]) {
                        all_c = 0;
                        break;
                    }
                    cv[j] = (uint64_t)t_val[a[j]];
                }
                int64_t out = 0;
                if (all_c && _PyJitFold_EvalPureOp(ins->op, cv, ins->nargs, &out)) {
                    t_has[k] = 1;
                    t_val[k] = out;
                }
                else {
                    t_ok = 0;
                    break;
                }
            }
            else {
                t_ok = 0;
                break;
            }
        }
        if (!redirected && is_pure_branch && t_ok && t_has[t->u.branch.cond]) {
            p->succ[0] = (t_val[t->u.branch.cond] != 0) ? t->succ[0] : t->succ[1];
            changed = 1;
        }
    }
    return changed;
}

static void
mj_compute_reachability(const MJMethod *m, uint8_t *reachable, uint32_t *bfs_q)
{
    memset(reachable, 0, (size_t)m->nblocks);
    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            uint32_t eb = (uint32_t)m->winfo[w].entry_block;
            if (!reachable[eb]) {
                reachable[eb] = 1;
                bfs_q[qt++] = eb;
            }
        }
    }
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        mj_block_succs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            uint32_t s = (uint32_t)succs[i];
            if (!reachable[s]) {
                reachable[s] = 1;
                bfs_q[qt++] = s;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            uint32_t s = (uint32_t)b->guard_targets[g];
            if (!reachable[s]) {
                reachable[s] = 1;
                bfs_q[qt++] = s;
            }
        }
    }
}

/* Exact backward liveness of template slots (0..63) across all reachable blocks,
 * accounting for per-case CASES payload kills and mid-block guard targets. */
static void
mj_compute_tpl_liveness(const MJMethod *m, const uint8_t *reachable,
                        uint64_t *tpl_live_in, uint64_t *tpl_live_out)
{
    uint32_t nb = m->nblocks;
    memset(tpl_live_in, 0, (size_t)nb * sizeof(uint64_t));
    memset(tpl_live_out, 0, (size_t)nb * sizeof(uint64_t));
    for (int iter = 0; iter < 32; iter++) {
        int changed = 0;
        for (int32_t bi = (int32_t)nb - 1; bi >= 0; bi--) {
            if (!reachable[bi]) {
                continue;
            }
            const MJBlock *b = &m->blocks[bi];
            uint64_t live = 0;
            if (b->term == MJ_TERM_CASES) {
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    int32_t s = b->succ[ci];
                    if (s < 0) {
                        continue;
                    }
                    uint64_t edge_live = tpl_live_in[s];
                    if (b->u.cases.payload_slot[ci] >= 0 && b->u.cases.payload_slot[ci] < 64) {
                        edge_live &= ~(1ULL << b->u.cases.payload_slot[ci]);
                    }
                    if (b->u.cases.second_slot[ci] >= 0 && b->u.cases.second_slot[ci] < 64) {
                        edge_live &= ~(1ULL << b->u.cases.second_slot[ci]);
                    }
                    live |= edge_live;
                }
            }
            else if (b->term == MJ_TERM_ALLOC_INIT) {
                if (b->succ[0] >= 0) {
                    uint64_t edge_live = tpl_live_in[b->succ[0]];
                    if (b->u.alloc_init.result_slot >= 0 && b->u.alloc_init.result_slot < 64) {
                        edge_live &= ~(1ULL << b->u.alloc_init.result_slot);
                    }
                    live |= edge_live;
                }
                if (b->succ[1] >= 0) {
                    live |= tpl_live_in[b->succ[1]];
                }
            }
            else if (b->term == MJ_TERM_MATERIALIZE) {
                const MJMatDesc *mat = b->u.materialize.desc;
                for (uint16_t k = 0; k < mat->tpl_count; k++) {
                    uint16_t sl = (uint16_t)(mat->tpl_base + k);
                    if (sl < 64) {
                        live |= (1ULL << sl);
                    }
                }
            }
            else {
                int32_t succs[MJ_MAX_CASES];
                int ns = 0;
                mj_block_succs(b, succs, &ns);
                for (int i = 0; i < ns; i++) {
                    live |= tpl_live_in[succs[i]];
                }
            }
            tpl_live_out[bi] = live;
            const _PyJitIR *ir = b->ir;
            for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
                const _PyJitIns *ins = &ir->ins[k];
                if (ins->snap != _PyJIT_NO_SNAP) {
                    assert(ins->snap < b->nguards);
                    int32_t gt = b->guard_targets[ins->snap];
                    if (gt >= 0) {
                        live |= tpl_live_in[gt];
                    }
                }
                if (ins->op == _PyJIT_OP_trace_TplStore) {
                    if (ins->imm >= 0 && ins->imm < 64) {
                        live &= ~(1ULL << ins->imm);
                    }
                }
                else if (ins->op == _PyJIT_OP_trace_TplLoad) {
                    if (ins->imm >= 0 && ins->imm < 64) {
                        live |= (1ULL << ins->imm);
                    }
                }
            }
            if (live != tpl_live_in[bi]) {
                tpl_live_in[bi] = live;
                changed = 1;
            }
        }
        if (!changed) {
            break;
        }
    }
}

/* Strip dead TplStore-only jump blocks (e.g. after mj_fold_const_tpl_jumps) so
 * mj_thread_empty_jumps threads them completely out of the CFG. */
static int
mj_prune_dead_tpl_jump_blocks(MJMethod *m, const uint8_t *reachable,
                              const uint64_t *tpl_live_in)
{
    int pruned = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (!reachable[bi]) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        if (b->has_body_gate || b->nguards != 0 || b->term != MJ_TERM_JUMP ||
            b->succ[0] < 0 || b->ir->nins == 0) {
            continue;
        }
        uint64_t succ_live = tpl_live_in[b->succ[0]];
        int all_dead = 1;
        int has_store = 0;
        for (uint32_t k = 0; k < b->ir->nins; k++) {
            const _PyJitIns *ins = &b->ir->ins[k];
            if (ins->op == _PyJIT_OP_trace_Const) {
                continue;
            }
            if (ins->op == _PyJIT_OP_trace_TplStore &&
                ins->imm >= 0 && ins->imm < 64 &&
                !(succ_live & (1ULL << ins->imm))) {
                has_store = 1;
                continue;
            }
            all_dead = 0;
            break;
        }
        if (all_dead && has_store) {
            b->ir->nins = 0;
            pruned = 1;
        }
    }
    return pruned;
}

/* Detect MJ_TERM_EXIT_DISPATCH sites entering a freshly pushed child frame at
 * word 0 (child->instr_ptr == child->ir_words, jit_departing == 0).  When
 * inline PushHead initialized both fields in this block, forward the words ref
 * directly into b->u.dispatch.pc to avoid a store-to-load reload of child->instr_ptr. */
static void
mj_analyze_dispatch_entry_zero(MJBlock *b)
{
    if (b->term != MJ_TERM_EXIT_DISPATCH || b->u.dispatch.pc != _PyJIT_NO_REF ||
        b->u.dispatch.frame == _PyJIT_NO_REF) {
        return;
    }
    const _PyJitIR *ir = b->ir;
    if (b->u.dispatch.frame >= ir->nins) {
        return;
    }
    /* Case 1: Call.PolyExact / Call.PolyBoundExact freshly pushed child. */
    uint16_t def_op = ir->ins[b->u.dispatch.frame].op;
    if (def_op == _PyJIT_OP_call_PushPolyExact ||
        def_op == _PyJIT_OP_call_PushPolyBoundExact) {
        for (uint32_t k = b->u.dispatch.frame + 1; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (ins->op == _PyJIT_OP_frame_MarkDeparture ||
                (info->effects & (_PyJIT_EFFECT_runs_python |
                                  _PyJIT_EFFECT_switches_frame))) {
                return;
            }
        }
        b->u.dispatch.entry_zero = 1;
        return;
    }
    /* Case 2: Inline frame.PushHead stored identical words ref into both
     * child->instr_ptr and child->ir_words. */
    _PyJitRef ip_val = _PyJIT_NO_REF;
    _PyJitRef iw_val = _PyJIT_NO_REF;
    int64_t iw_off = (int64_t)offsetof(_PyInterpreterFrame, ir_words);
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
            return;
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (info->lowering == _PyJIT_LOWER_CALL ||
            (info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_switches_frame))) {
            ip_val = _PyJIT_NO_REF;
            iw_val = _PyJIT_NO_REF;
            continue;
        }
        if ((ins->op == _PyJIT_OP_obj_InitField || ins->op == _PyJIT_OP_obj_StoreField) &&
            ins->field == _PyJIT_FIELD_Frame_instr_ptr && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] == b->u.dispatch.frame) {
                ip_val = a[1];
            }
        }
        else if (ins->op == _PyJIT_OP_mem_Store64 && ins->imm == iw_off && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] == b->u.dispatch.frame) {
                iw_val = a[1];
            }
        }
    }
    if (ip_val != _PyJIT_NO_REF && ip_val == iw_val) {
        b->u.dispatch.pc = ip_val;
        b->u.dispatch.entry_zero = 1;
    }
}

/* Check whether tpl_slot sl is live strictly after instruction k_after in b. */
static int
mj_tpl_live_after_ins(const MJBlock *b, uint32_t k_after, uint16_t sl,
                      const uint64_t *tpl_live_in, const uint64_t *tpl_live_out)
{
    if (sl >= 64) {
        return 1;
    }
    uint64_t bit = 1ULL << sl;
    uint64_t live = tpl_live_out[b->id];
    const _PyJitIR *ir = b->ir;
    for (int32_t k = (int32_t)ir->nins - 1; k > (int32_t)k_after; k--) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = b->guard_targets[ins->snap];
            if (gt >= 0) {
                live |= tpl_live_in[gt];
            }
        }
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->imm == sl) {
            live &= ~bit;
        }
        else if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == sl) {
            live |= bit;
        }
    }
    return (live & bit) != 0;
}

static uint8_t *
mj_ensure_skip(_PyJitZone *zone, BlockAlloc *ba, uint32_t nins)
{
    if (ba->skip == NULL && nins > 0) {
        ba->skip = _PyJitZone_Alloc(zone, (size_t)nins);
        if (ba->skip != NULL) {
            memset(ba->skip, 0, (size_t)nins);
        }
    }
    return ba->skip;
}

#define MJ_DEAD_STORE_SLOTS 128

static int
mj_is_cur_frame_slot_store(const _PyJitIR *ir, const _PyJitIns *ins, int *out_slot)
{
    if (!_PyJitOp_IsFieldOp(ins->op) || !_PyJitOp_IsStore(ins->op) ||
        ins->rep != _PyJIT_REP_NONE ||
        ins->field != _PyJIT_FIELD_Frame_slots ||
        ins->nargs != 2 || ins->imm < 0 || ins->imm >= MJ_DEAD_STORE_SLOTS) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[0] >= ir->nins || ir->ins[a[0]].op != _PyJIT_OP_trace_Frame) {
        return 0;
    }
    *out_slot = (int)ins->imm;
    return 1;
}

static int
mj_is_cur_frame_slot_load(const _PyJitIR *ir, const _PyJitIns *ins, int *out_slot)
{
    if (ins->op != _PyJIT_OP_obj_LoadField ||
        ins->field != _PyJIT_FIELD_Frame_slots ||
        ins->nargs != 1 || ins->imm < 0 || ins->imm >= MJ_DEAD_STORE_SLOTS) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[0] >= ir->nins || ir->ins[a[0]].op != _PyJIT_OP_trace_Frame) {
        return 0;
    }
    *out_slot = (int)ins->imm;
    return 1;
}

static int
mj_op_can_observe_frame_slots(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        return ins->field == _PyJIT_FIELD_Frame_slots;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        return !_PyJitOp_IsStore(ins->op);
    }
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (info->lowering == _PyJIT_LOWER_MACHINE &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0 &&
        !info->frame_args && !info->binds_args && !info->dead_frame) {
        return 0;
    }
    if (_PyJitOp_IsLinkWriter(ins->op) &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0) {
        return 0;
    }
    return 1;
}

static int
mj_op_can_write_frame_slots(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (_PyJitOp_IsTplSlot(ins->op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        return _PyJitOp_IsStore(ins->op) && ins->field == _PyJIT_FIELD_Frame_slots;
    }
    if (_PyJitOp_IsRawMem(ins->op)) {
        return _PyJitOp_IsStore(ins->op);
    }
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (_PyJitOp_IsLinkWriter(ins->op) &&
        info->reentry == _PyJIT_REENTRY_NONE &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0) {
        return 0;
    }
    if (info->reentry >= _PyJIT_REENTRY_DRAINS ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0 ||
        info->binds_args || info->dead_frame) {
        return 1;
    }
    return (info->effects & _PyJIT_EFFECT_writes) != 0 &&
           _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots);
}

/* Eliminate intra-block dead (immediately overwritten) and redundant
 * (same-value, e.g. duplicate zero) stores to Frame.slots[slot] via ba->skip. */
static void
mj_mark_dead_frame_stores(_PyJitZone *zone, const _PyJitIR *ir, BlockAlloc *ba)
{
    uint32_t nins = ir->nins;
    if (nins < 2) {
        return;
    }
    /* 1. Backward dead-store elimination: skip a Frame.slots[s] store if a
     * later store overwrites slot s before any guard, read, or observable op. */
    uint64_t overwritten[2] = {0, 0};
    for (int32_t k = (int32_t)nins - 1; k >= 0; k--) {
        if (ba->skip != NULL && ba->skip[k]) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            overwritten[0] = 0;
            overwritten[1] = 0;
        }
        int slot = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &slot)) {
            uint64_t bit = UINT64_C(1) << (slot & 63);
            if (overwritten[slot >> 6] & bit) {
                uint8_t *sk = mj_ensure_skip(zone, ba, nins);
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
            overwritten[slot >> 6] &= ~(UINT64_C(1) << (slot & 63));
            continue;
        }
        if (mj_op_can_observe_frame_slots(ins)) {
            overwritten[0] = 0;
            overwritten[1] = 0;
        }
    }

    /* 2. Forward redundant-store elimination: skip a Frame.slots[s] store when
     * slot s already holds the exact same ref or 64-bit constant (even across
     * guards or loads). */
    uint64_t known[2] = {0, 0};
    _PyJitRef slot_val[MJ_DEAD_STORE_SLOTS];
    for (uint32_t k = 0; k < nins; k++) {
        if (ba->skip != NULL && ba->skip[k]) {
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
                    uint8_t *sk = mj_ensure_skip(zone, ba, nins);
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
        if (mj_op_can_write_frame_slots(ins)) {
            known[0] = 0;
            known[1] = 0;
        }
    }
}

/* ---- Whole-method emission phases & driver ----------------------------- */

typedef struct {
    MJMethod *m;
    _PyJitCodegen c;
    char msg[128];

    /* Phase 1: CFG simplify, reachability, liveness, hot/cold ordering */
    uint8_t *reachable;
    uint64_t *tpl_live_in;
    uint64_t *tpl_live_out;
    uint32_t *order;
    int32_t *next_in_order;
    uint32_t nhot;
    uint32_t norder;
    uint32_t hot_dispatch_count;
    int32_t w0_entry_block;

    /* Phase 2: cross-block carry plan & per-block alloc table */
    MJCarry *carries;
    BlockAlloc *ballocs;

    /* Phase 3: Pass 1 regalloc & frame sizing */
    ConstPool cpool;
    uint32_t max_out;
    uint32_t max_spills;
    uint32_t max_area;
    uint32_t max_slots;
    uint32_t max_live;
    uint32_t above;
    int total_exits;

    /* Phase 4 -> Phase 5: emission outputs & metadata */
    uint32_t *body_gate_off;
    uint32_t *divert_stub_off;
    uint32_t *gate_word;
    uint32_t *entry_off;
    MJSiteEmit *site_emits;
    uint32_t hot_bytes;
    uint32_t cold_bytes;
} MJEmitCtx;

/* Phase 1: simplify CFG, compute reachability & tpl liveness, propagate cold
 * blocks, and lay out greedy hot chains followed by cold blocks. */
static int
mj_emit_simplify_and_order(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    mj_thread_empty_jumps(m);
    mj_dedup_empty_exits(m);
    int folded = mj_fold_const_tpl_jumps(m);

    uint32_t nb = m->nblocks;
    uint8_t *reachable = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *hot_reach = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint64_t *tpl_live_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint64_t *tpl_live_out = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint32_t *order = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint8_t *placed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    int32_t *next_in_order = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    if (reachable == NULL || hot_reach == NULL || bfs_q == NULL ||
        tpl_live_in == NULL || tpl_live_out == NULL ||
        order == NULL || placed == NULL || next_in_order == NULL) {
        return -1;
    }

    mj_compute_reachability(m, reachable, bfs_q);
    mj_compute_tpl_liveness(m, reachable, tpl_live_in, tpl_live_out);
    if (mj_prune_dead_tpl_jump_blocks(m, reachable, tpl_live_in) || folded) {
        mj_thread_empty_jumps(m);
        mj_dedup_empty_exits(m);
        mj_compute_reachability(m, reachable, bfs_q);
        mj_compute_tpl_liveness(m, reachable, tpl_live_in, tpl_live_out);
    }

    /* Hot-only BFS: any block only reachable via cold blocks becomes cold */
    memset(hot_reach, 0, (size_t)nb);
    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            uint32_t eb = (uint32_t)m->winfo[w].entry_block;
            if (!m->blocks[eb].is_cold && !hot_reach[eb]) {
                hot_reach[eb] = 1;
                bfs_q[qt++] = eb;
            }
        }
    }
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        mj_block_succs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            uint32_t s = (uint32_t)succs[i];
            if (!m->blocks[s].is_cold && !hot_reach[s]) {
                hot_reach[s] = 1;
                bfs_q[qt++] = s;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            uint32_t s = (uint32_t)b->guard_targets[g];
            if (!m->blocks[s].is_cold && !hot_reach[s]) {
                hot_reach[s] = 1;
                bfs_q[qt++] = s;
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reachable[bi] && !hot_reach[bi]) {
            m->blocks[bi].is_cold = 1;
        }
    }
    m->reachable = reachable;

    memset(placed, 0, (size_t)nb);
    for (uint32_t bi = 0; bi < nb; bi++) {
        next_in_order[bi] = -1;
    }

    /* Order reachable blocks BEFORE Pass 1 so carry analysis knows exact
     * fallthrough successors: greedy hot chains in word order, then cold. */
    uint32_t nhot = 0;
    uint32_t hot_dispatch_count = 0;
    int32_t w0_entry_block =
        (m->nwords > 0 && m->winfo[0].is_head && m->winfo[0].lowered)
        ? m->winfo[0].entry_block : -1;
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t bi_start = (pass == 0 && w0_entry_block >= 0) ? (uint32_t)w0_entry_block : 0;
        uint32_t bi_end = (pass == 0) ? (w0_entry_block >= 0 ? (uint32_t)w0_entry_block + 1 : 0) : nb;
        for (uint32_t bi = bi_start; bi < bi_end; bi++) {
            if (!reachable[bi] || m->blocks[bi].is_cold || placed[bi]) {
                continue;
            }
            int32_t cur = (int32_t)bi;
            while (cur >= 0 && reachable[cur] && !m->blocks[cur].is_cold && !placed[cur]) {
                placed[cur] = 1;
                order[nhot++] = (uint32_t)cur;
                const MJBlock *cb = &m->blocks[cur];
                if (cb->term == MJ_TERM_EXIT_DISPATCH ||
                    cb->term == MJ_TERM_GEN_SUSPEND ||
                    cb->term == MJ_TERM_GEN_RETURN) {
                    hot_dispatch_count++;
                }
                int32_t nxt = -1;
                if (cb->term == MJ_TERM_JUMP || cb->term == MJ_TERM_TAKE_ARGS ||
                    cb->term == MJ_TERM_SPEND_ARGS) {
                    nxt = cb->succ[0];
                }
                else if (cb->term == MJ_TERM_BRANCH) {
                    if (cb->succ[0] >= 0 && !m->blocks[cb->succ[0]].is_cold && !placed[cb->succ[0]]) {
                        nxt = cb->succ[0];
                    }
                    else if (cb->succ[1] >= 0 && !m->blocks[cb->succ[1]].is_cold && !placed[cb->succ[1]]) {
                        nxt = cb->succ[1];
                    }
                }
                else if (((cb->term == MJ_TERM_CASES && cb->u.cases.ncases > 0) ||
                          cb->term == MJ_TERM_ALLOC_INIT) &&
                         cb->succ[0] >= 0 && !m->blocks[cb->succ[0]].is_cold && !placed[cb->succ[0]]) {
                    nxt = cb->succ[0];
                }
                cur = nxt;
            }
        }
    }
    uint32_t norder = nhot;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reachable[bi] && m->blocks[bi].is_cold) {
            order[norder++] = bi;
        }
    }
    for (uint32_t oi = 0; oi + 1 < nhot; oi++) {
        next_in_order[order[oi]] = (int32_t)order[oi + 1];
    }
    for (uint32_t oi = nhot; oi + 1 < norder; oi++) {
        next_in_order[order[oi]] = (int32_t)order[oi + 1];
    }

    ec->reachable = reachable;
    ec->tpl_live_in = tpl_live_in;
    ec->tpl_live_out = tpl_live_out;
    ec->order = order;
    ec->next_in_order = next_in_order;
    ec->nhot = nhot;
    ec->norder = norder;
    ec->hot_dispatch_count = hot_dispatch_count;
    ec->w0_entry_block = w0_entry_block;
    return 0;
}

static int
mj_collect_leading_tpl_loads(const MJBlock *b, uint16_t *lead_slot,
                             uint16_t *lead_ins)
{
    int nlead = 0;
    for (uint32_t k = 0; k < b->ir->nins && nlead < MJ_MAX_CARRY; k++) {
        const _PyJitIns *ins = &b->ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_Const ||
            ins->op == _PyJIT_OP_trace_Frame ||
            ins->op == _PyJIT_OP_trace_Thread ||
            ins->op == _PyJIT_OP_val_AsObject) {
            continue;
        }
        if (ins->op != _PyJIT_OP_trace_TplLoad) {
            break;
        }
        if (ins->imm < 0 || ins->imm >= 64) {
            continue;
        }
        uint16_t sl = (uint16_t)ins->imm;
        int dup = 0;
        for (int j = 0; j < nlead; j++) {
            if (lead_slot[j] == sl) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            lead_slot[nlead] = sl;
            lead_ins[nlead] = (uint16_t)k;
            nlead++;
        }
    }
    return nlead;
}

static void
mj_plan_block_carry(MJEmitCtx *ec, uint32_t bi, int32_t p, int8_t pcase)
{
    const MJMethod *m = ec->m;
    const MJBlock *b = &m->blocks[bi];
    const MJBlock *pb = &m->blocks[p];
    uint16_t lead_slot[MJ_MAX_CARRY];
    uint16_t lead_ins[MJ_MAX_CARRY];
    int nlead = mj_collect_leading_tpl_loads(b, lead_slot, lead_ins);
    if (nlead == 0) {
        return;
    }

    MJCarry *cy = &ec->carries[bi];
    if (pcase >= 0) {
        /* CASES payload handoff into B's leading TplLoad. */
        assert(pb->term == MJ_TERM_CASES);
        if (pb->u.cases.second_slot[pcase] >= 0 || pb->u.cases.payload_slot[pcase] < 0 ||
            pb->u.cases.payload_slot[pcase] >= 64) {
            return;
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[pb->u.cases.call_op];
        const _PyTraceCOutcome *o = &info->outcomes[pcase];
        if (o->payload == _PyTRACE_PART_NONE ||
            (pb->u.cases.drain_after && sig_has_fpr_ret(&info->csig))) {
            return;
        }
        uint16_t psl = (uint16_t)pb->u.cases.payload_slot[pcase];
        int p_is_fpr = (info->cases[pcase] == _PyJIT_REP_F64);
        for (int j = 0; j < nlead; j++) {
            if (lead_slot[j] != psl) {
                continue;
            }
            if (p_is_fpr != (b->ir->ins[lead_ins[j]].rep == _PyJIT_REP_F64)) {
                break;
            }
            cy->pred = p;
            cy->pred_case = pcase;
            cy->ncarry = 1;
            cy->tpl_slot[0] = psl;
            cy->load_ins[0] = lead_ins[j];
            cy->store_ins[0] = UINT16_MAX;
            cy->src_ref[0] = _PyJIT_NO_REF;
            cy->need_mem[0] = (uint8_t)mj_tpl_live_after_ins(
                b, lead_ins[j], psl, ec->tpl_live_in, ec->tpl_live_out);
            break;
        }
        return;
    }

    /* JUMP or fallthrough BRANCH TplStore -> TplLoad register carry. */
    if (pb->term == MJ_TERM_BRANCH) {
        if (ec->next_in_order[p] != (int32_t)bi || pb->succ[0] == pb->succ[1]) {
            return;
        }
    }
    else if (pb->term != MJ_TERM_JUMP) {
        return;
    }
    int32_t other = (pb->term == MJ_TERM_BRANCH)
        ? ((pb->succ[0] == (int32_t)bi) ? pb->succ[1] : pb->succ[0])
        : -1;
    const _PyJitIR *pir = pb->ir;
    for (int j = 0; j < nlead && cy->ncarry < MJ_MAX_CARRY; j++) {
        uint16_t sl = lead_slot[j];
        int b_cls = _PyJitCodegen_Class(b->ir, lead_ins[j]);
        for (int32_t pk = (int32_t)pir->nins - 1; pk >= 0; pk--) {
            const _PyJitIns *pins = &pir->ins[pk];
            if (_PyJit_Ops[pins->op].lowering == _PyJIT_LOWER_CALL ||
                _PyTrace_OpRefDebugCalls(pins->op)) {
                break;
            }
            if (pins->op != _PyJIT_OP_trace_TplStore || pins->imm != sl) {
                continue;
            }
            _PyJitRef v = _PyJitIR_Operands(pir, pins)[0];
            if (_PyJitCodegen_Class(pir, v) != b_cls) {
                break;
            }
            int need_mem = mj_tpl_live_after_ins(
                b, lead_ins[j], sl, ec->tpl_live_in, ec->tpl_live_out);
            if (!need_mem && other >= 0 && (ec->tpl_live_in[other] & (1ULL << sl))) {
                need_mem = 1;
            }
            for (uint32_t gk = (uint32_t)pk + 1; !need_mem && gk < pir->nins; gk++) {
                if (pir->ins[gk].snap != _PyJIT_NO_SNAP) {
                    int32_t gt = pb->guard_targets[pir->ins[gk].snap];
                    if (gt >= 0 && (ec->tpl_live_in[gt] & (1ULL << sl))) {
                        need_mem = 1;
                    }
                }
            }
            uint8_t idx = cy->ncarry++;
            cy->pred = p;
            cy->pred_case = -1;
            cy->tpl_slot[idx] = sl;
            cy->load_ins[idx] = lead_ins[j];
            cy->store_ins[idx] = (uint16_t)pk;
            cy->src_ref[idx] = v;
            cy->need_mem[idx] = (uint8_t)need_mem;
            break;
        }
    }
}

/* Phase 2: count block predecessors, analyze entry-zero dispatches, and plan
 * cross-block register carries for single-predecessor internal blocks. */
static int
mj_emit_plan_carries(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    uint32_t nb = m->nblocks;
    uint32_t *pred_count = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    int32_t *unique_pred = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    int8_t *unique_case = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int8_t));
    MJCarry *carries = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(MJCarry));
    BlockAlloc *ballocs = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(BlockAlloc));
    if (pred_count == NULL || unique_pred == NULL || unique_case == NULL ||
        carries == NULL || ballocs == NULL) {
        return -1;
    }
    memset(pred_count, 0, (size_t)nb * sizeof(uint32_t));
    memset(carries, 0, (size_t)nb * sizeof(MJCarry));
    memset(ballocs, 0, (size_t)nb * sizeof(BlockAlloc));
    for (uint32_t bi = 0; bi < nb; bi++) {
        unique_pred[bi] = -1;
        unique_case[bi] = -2;
        carries[bi].pred = -1;
        carries[bi].pred_case = -1;
    }
    ec->carries = carries;
    ec->ballocs = ballocs;

    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            pred_count[m->winfo[w].entry_block]++;
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        mj_analyze_dispatch_entry_zero(b);
        if (b->term == MJ_TERM_CASES) {
            for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                int32_t s = b->succ[ci];
                if (s >= 0) {
                    pred_count[s]++;
                    unique_pred[s] = (int32_t)bi;
                    unique_case[s] = (int8_t)ci;
                }
            }
        }
        else {
            int32_t succs[MJ_MAX_CASES];
            int ns = 0;
            mj_block_succs(b, succs, &ns);
            for (int i = 0; i < ns; i++) {
                int32_t s = succs[i];
                pred_count[s]++;
                unique_pred[s] = (int32_t)bi;
                unique_case[s] = (b->term == MJ_TERM_JUMP || b->term == MJ_TERM_BRANCH) ? -1 : -2;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t s = b->guard_targets[g];
            if (s >= 0) {
                pred_count[s]++;
                unique_pred[s] = (int32_t)bi;
                unique_case[s] = -2;
            }
        }
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi] || pred_count[bi] != 1) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        int32_t p = unique_pred[bi];
        int8_t pcase = unique_case[bi];
        if (p < 0 || p == (int32_t)bi || pcase == -2 ||
            b->has_body_gate || b->py_word >= 0 || b->ir->nins == 0) {
            continue;
        }
        mj_plan_block_carry(ec, bi, p, pcase);
    }
    return 0;
}

static int
mj_account_call_sizing(MJEmitCtx *ec, uint16_t op, int is_cases)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    uint32_t need = _PyJitCodegen_SigOutBytes(&info->csig);
    if (need == UINT32_MAX) {
        return -1;
    }
    int cv_need = _PyJitCodegen_CallCValueArea(op);
    if (cv_need > 0 && (uint32_t)cv_need > need) {
        need = (uint32_t)cv_need;
    }
    if (need > ec->max_out) {
        ec->max_out = need;
    }
    uint32_t area = info->area;
    if (is_cases && info->out == _PyTRACE_OUT_SLOT && area < 8) {
        area = 8;
    }
    uint32_t honesty_area = _PyJitCodegen_HonestyAreaBytes(info);
    if (honesty_area > area) {
        area = honesty_area;
    }
    if (area > ec->max_area) {
        ec->max_area = area;
    }
    return 0;
}

static void
mj_mark_dead_tpl_stores(MJEmitCtx *ec, uint32_t bi)
{
    const MJBlock *b = &ec->m->blocks[bi];
    const _PyJitIR *ir = b->ir;
    uint64_t live = ec->tpl_live_out[bi];
    for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = b->guard_targets[ins->snap];
            if (gt >= 0) {
                live |= ec->tpl_live_in[gt];
            }
        }
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->imm >= 0 && ins->imm < 64) {
            uint64_t bit = 1ULL << ins->imm;
            if (!(live & bit)) {
                uint8_t *sk = mj_ensure_skip(&ec->m->zone, &ec->ballocs[bi], ir->nins);
                if (sk != NULL) {
                    sk[k] = 1;
                }
            }
            live &= ~bit;
        }
        else if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm >= 0 && ins->imm < 64) {
            live |= (1ULL << ins->imm);
        }
    }
}

static int
mj_carry_dst_ok(const _PyJitIR *ir, const BlockAlloc *ba, uint16_t load_ins,
                int pin_tstate, int pin_frame)
{
    _PyJitLoc dst = ba->loc[load_ins];
    int ok = (dst.where == _PyJIT_LOC_GPR &&
              dst.reg != pin_tstate && dst.reg != pin_frame) ||
             dst.where == _PyJIT_LOC_FPR;
    for (uint16_t m_ins = 0; ok && m_ins < load_ins; m_ins++) {
        if (ir->ins[m_ins].op == _PyJIT_OP_val_AsObject &&
            _PyJitLoc_Equal(ba->loc[m_ins], dst)) {
            return 0;
        }
    }
    return ok;
}

static void
mj_validate_carries_and_skips(MJEmitCtx *ec, int pin_tstate, int pin_frame)
{
    MJMethod *m = ec->m;
    uint32_t nb = m->nblocks;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        const _PyJitIR *ir = b->ir;
        if (ir->nins > 0) {
            mj_mark_dead_frame_stores(&m->zone, ir, &ec->ballocs[bi]);
            mj_mark_dead_tpl_stores(ec, bi);
        }
        MJCarry *cy = &ec->carries[bi];
        if (cy->ncarry == 0 || cy->pred < 0) {
            continue;
        }
        if (cy->pred_case >= 0) {
            if (mj_carry_dst_ok(ir, &ec->ballocs[bi], cy->load_ins[0],
                                pin_tstate, pin_frame)) {
                uint8_t *sk = mj_ensure_skip(&m->zone, &ec->ballocs[bi], ir->nins);
                if (sk != NULL) {
                    sk[cy->load_ins[0]] = 1;
                    cy->active = 1;
                }
            }
            continue;
        }
        uint8_t kept = 0;
        int32_t p = cy->pred;
        for (uint8_t j = 0; j < cy->ncarry; j++) {
            _PyJitLoc dst = ec->ballocs[bi].loc[cy->load_ins[j]];
            _PyJitLoc src = ec->ballocs[p].loc[cy->src_ref[j]];
            int src_ok = (src.where == _PyJIT_LOC_GPR ||
                          src.where == _PyJIT_LOC_FPR ||
                          src.where == _PyJIT_LOC_CONST);
            if (!src_ok || !mj_carry_dst_ok(ir, &ec->ballocs[bi], cy->load_ins[j],
                                            pin_tstate, pin_frame)) {
                continue;
            }
            int dup_dst = 0;
            for (uint8_t q = 0; q < kept; q++) {
                if (_PyJitLoc_Equal(ec->ballocs[bi].loc[cy->load_ins[q]], dst)) {
                    dup_dst = 1;
                    break;
                }
            }
            if (dup_dst) {
                continue;
            }
            if (kept != j) {
                cy->tpl_slot[kept] = cy->tpl_slot[j];
                cy->load_ins[kept] = cy->load_ins[j];
                cy->store_ins[kept] = cy->store_ins[j];
                cy->src_ref[kept] = cy->src_ref[j];
                cy->need_mem[kept] = cy->need_mem[j];
            }
            kept++;
        }
        cy->ncarry = kept;
        if (kept == 0) {
            continue;
        }
        uint8_t *bsk = mj_ensure_skip(&m->zone, &ec->ballocs[bi], ir->nins);
        if (bsk == NULL) {
            continue;
        }
        for (uint8_t j = 0; j < kept; j++) {
            bsk[cy->load_ins[j]] = 1;
            if (!cy->need_mem[j]) {
                uint8_t *psk = mj_ensure_skip(
                    &m->zone, &ec->ballocs[p], m->blocks[p].ir->nins);
                if (psk != NULL) {
                    psk[cy->store_ins[j]] = 1;
                }
            }
        }
        cy->active = 1;
    }
}

/* Phase 3: Pass 1 per-block register allocation, carry validation, dead-store
 * skipping, and method-wide stack frame layout sizing. */
static int
mj_emit_alloc_and_size(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    uint32_t nb = m->nblocks;
    ec->max_out = _PyMethodTarget_MinHelperOutBytes();
    if (ec->max_out == UINT32_MAX) {
        return -1;
    }

    int pin_tstate = _PyJitTarget_PinnedThreadReg();
    int pin_frame = _PyJitTarget_PinnedFrameReg();
    _PyJitCodegen *c = &ec->c;
    c->a.zone = &m->zone;
    c->a.msg = ec->msg;
    c->a.msg_size = sizeof(ec->msg);
    c->has_facts = 0;
    c->linear_fuse = 1;
    c->owned_mask_label = -1;
    c->fuse_want = _PyJIT_NO_REF;
    c->fused_value = _PyJIT_NO_REF;
    c->reserved_gprs = (1u << pin_tstate) | (1u << pin_frame);
    c->pinned_thread = (uint8_t)(pin_tstate + 1);
    c->pinned_frame = (uint8_t)(pin_frame + 1);

    int has_any_call = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!ec->reachable[bi]) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        BlockAlloc *ba = &ec->ballocs[bi];
        const _PyJitIR *ir = b->ir;
        uint32_t nins = ir->nins;
        ec->total_exits += (int)b->nguards;

        uint32_t blk_slots = 0;
        for (uint32_t k = 0; k < nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_trace_Slot) {
                int64_t sz = _PyJitV_trace_Slot_in(ir, ins).size;
                if (sz > 0) {
                    blk_slots += (uint32_t)_Py_SIZE_ROUND_UP(sz, 16);
                }
            }
            if (_PyTrace_OpRefDebugCalls(ins->op)) {
                has_any_call = 1;
            }
            if (_PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL) {
                has_any_call = 1;
                if (mj_account_call_sizing(ec, ins->op, 0) < 0) {
                    return -1;
                }
            }
        }
        if (b->term == MJ_TERM_TAKE_ARGS || b->term == MJ_TERM_SPEND_ARGS ||
            b->term == MJ_TERM_ALLOC_INIT || b->term == MJ_TERM_MATERIALIZE ||
            b->term == MJ_TERM_GEN_SUSPEND || b->term == MJ_TERM_GEN_RETURN) {
            has_any_call = 1;
        }
        if (b->term == MJ_TERM_CASES) {
            has_any_call = 1;
            if (mj_account_call_sizing(ec, b->u.cases.call_op, 1) < 0) {
                return -1;
            }
        }
        if (blk_slots > ec->max_slots) {
            ec->max_slots = blk_slots;
        }
        if (nins == 0) {
            continue;
        }

        ba->end = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint32_t));
        ba->uses = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        ba->loc = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyJitLoc));
        if (ba->end == NULL || ba->uses == NULL || ba->loc == NULL) {
            return -1;
        }
        memset(ba->uses, 0, (size_t)nins * sizeof(uint16_t));

        bind_block_alloc(c, ir, ba);
        _PyTraceAlloc_Intervals(c);
        extend_term_uses(c, b, ec->carries, ec->next_in_order);
        _PyTraceAlloc_Allocate(c);
        if (c->a.failed) {
            return -1;
        }
        ba->cur = c->cur;
        ba->holds = c->holds;
        ba->nholds = c->nholds;
        ba->nspills = c->nspills;
        if (c->nspills > ec->max_spills) {
            ec->max_spills = c->nspills;
        }
        if (c->nholds > ec->max_live) {
            ec->max_live = c->nholds;
        }

        /* Remap block-local constant indices into method-wide ConstPool */
        for (uint32_t k = 0; k < nins; k++) {
            if (ba->loc[k].where == _PyJIT_LOC_CONST) {
                uint16_t gi = const_pool_add(&m->zone, &ec->cpool,
                                             c->consts[ba->loc[k].spill]);
                if (gi == UINT16_MAX) {
                    return -1;
                }
                ba->loc[k].spill = gi;
            }
        }
    }

    mj_validate_carries_and_skips(ec, pin_tstate, pin_frame);

    /* Compute method-wide stack frame layout */
    int npushes = _Py_popcount32(_PyJitTarget_SavedRegs(&_PyTraceTarget_TailAbi));
    uint32_t spills_off = ec->max_out + _PyTRACE_FRAME_SPILLS;
    uint32_t area_off = spills_off + 8 * ec->max_spills;
    uint32_t slots_off = (ec->max_spills == 0 && ec->max_area == 0)
        ? ec->max_out
        : (uint32_t)_Py_SIZE_ROUND_UP(area_off + ec->max_area, 16);
    uint32_t spill_base_off = (uint32_t)_Py_SIZE_ROUND_UP(slots_off + ec->max_slots, 16);
    uint32_t raw_frame = (uint32_t)_Py_SIZE_ROUND_UP(spill_base_off + 8 * m->max_tpl_slots, 16);
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
    uint32_t frame_size = (!has_any_call && raw_frame == 0)
        ? 0
        : (uint32_t)_Py_SIZE_ROUND_UP(above + raw_frame, 16) - above;
    if (above + frame_size > MJ_MAX_FRAME) {
        return -1;
    }
    m->frame_size = frame_size;
    ec->above = above;

    bind_block_emit(c, NULL, NULL);
    c->npushes = npushes;
    c->out_bytes = ec->max_out;
    c->frame_size = frame_size;
    c->area_off = area_off;
    c->area_size = ec->max_area;
    c->slots_off = slots_off;
    c->slots_size = ec->max_slots;
    c->spill_base_off = spill_base_off;
    c->consts = ec->cpool.vals;
    c->const_label = ec->cpool.labels;
    c->nconsts = ec->cpool.n;
    c->max_exits = ec->total_exits + 64;
    if (ec->max_live > 0) {
        c->live = _PyJitZone_Alloc(&m->zone, (size_t)ec->max_live * sizeof(uint32_t));
        if (c->live == NULL) {
            return -1;
        }
    }
    return 0;
}

/* Phase 4: Pass 2 hot and cold code emission, stubs, trampolines, and fixups. */
static int
mj_emit_code_streams(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    _PyJitCodegen *c = &ec->c;
    uint32_t nb = m->nblocks;

    ExitAliases exit_aliases = {
        .items = _PyJitZone_Alloc(&m->zone, (size_t)c->max_exits * sizeof(int)),
        .cap = c->max_exits,
    };
    ec->body_gate_off = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    ec->divert_stub_off = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    ec->gate_word = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    ec->entry_off = _PyJitZone_Alloc(&m->zone, (size_t)m->nwords * sizeof(uint32_t));
    ec->site_emits = m->nsites
        ? _PyJitZone_Alloc(&m->zone, (size_t)m->nsites * sizeof(MJSiteEmit))
        : NULL;
    uint8_t *hot_entry = _PyJitZone_Alloc(&m->zone, (size_t)m->nwords);
    if (exit_aliases.items == NULL || ec->body_gate_off == NULL ||
        ec->divert_stub_off == NULL || ec->gate_word == NULL ||
        ec->entry_off == NULL || hot_entry == NULL ||
        (m->nsites && ec->site_emits == NULL)) {
        return -1;
    }
    for (int i = 0; i < exit_aliases.cap; i++) {
        exit_aliases.items[i] = -1;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        ec->body_gate_off[w] = UINT32_MAX;
        ec->divert_stub_off[w] = UINT32_MAX;
        ec->gate_word[w] = UINT32_MAX;
        ec->entry_off[w] = UINT32_MAX;
    }
    memset(hot_entry, 0, (size_t)m->nwords);

    for (uint32_t bi = 0; bi < nb; bi++) {
        m->blocks[bi].label = ec->reachable[bi] ? _PyJitAsm_Label(&c->a) : -1;
    }
    /* Inline direct dispatch at every hot call/return site when epilogues
     * need no register pops (gives every call & return site its own IBP slot,
     * eliminating shared tramp_dispatch thrashing). */
    int inline_hot_dispatch = (c->npushes == 0 || ec->hot_dispatch_count == 1);

    MJTrampolines tramps = {
        .shared_prologue      = _PyJitAsm_Label(&c->a),
        .tramp_interpret      = _PyJitAsm_Label(&c->a),
        .tramp_diverted       = _PyJitAsm_Label(&c->a),
        .tramp_miss           = _PyJitAsm_Label(&c->a),
        .tramp_dispatch       = _PyJitAsm_Label(&c->a),
        .tramp_trace_hot      = _PyJitAsm_Label(&c->a),
        .tramp_redirect       = _PyJitAsm_Label(&c->a),
        .tramp_raise          = _PyJitAsm_Label(&c->a),
        .tramp_raise_word     = _PyJitAsm_Label(&c->a),
        .tramp_drain          = _PyJitAsm_Label(&c->a),
        .tramp_drain_preserve = _PyJitAsm_Label(&c->a),
    };

    int needs_prologue = _PyMethodTarget_NeedsSharedPrologue(c);
    int w0_inline = (ec->w0_entry_block >= 0 && ec->nhot > 0 &&
                     ec->order[0] == (uint32_t)ec->w0_entry_block);
    int inline_rest_prologues = _PyMethodTarget_CanInlineRestPrologues(c, ec->above);

    /* 1. Entry 0 direct fallthrough (or shared prologue fallback when w0 is
     * not lowered/hot). */
    int shared_prologue_emitted = 0;
    if (w0_inline) {
        ec->entry_off[0] = _PyMethodTarget_EmitW0InlineEntry(c, needs_prologue);
    }
    else if (needs_prologue) {
        _PyMethodTarget_EmitSharedPrologue(c, tramps.shared_prologue);
        shared_prologue_emitted = 1;
    }

    /* 2. Hot blocks */
    for (uint32_t oi = 0; oi < ec->nhot && !c->a.failed; oi++) {
        uint32_t bi = ec->order[oi];
        int32_t next_bid = (oi + 1 < ec->nhot) ? (int32_t)ec->order[oi + 1] : -1;
        emit_block(c, m, &m->blocks[bi], ec->ballocs, ec->carries, &tramps, next_bid,
                   inline_hot_dispatch, ec->body_gate_off, ec->site_emits,
                   &exit_aliases);
    }

    /* 2b. Hot shared dispatch trampoline (when !inline_hot_dispatch and used) */
    bind_block_emit(c, NULL, NULL);
    int hot_dispatched = 0;
    if (!c->a.failed && !inline_hot_dispatch && (tramps.used & MJ_TRAMP_DISPATCH)) {
        _PyMethodTarget_EmitDispatchTrampoline(c, &tramps);
        hot_dispatched = 1;
    }

    /* 2c. Hot external resume entries (post-call, post-yield/send, Resume,
     * post-unlowered, and OSR loop-exit leaders) so returning from Python calls
     * or resuming generators stays on hot pages. */
    int has_hot_entries = 0;
    int prev_resumes_next = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        uint16_t h = m->winfo[w].handler;
        int fam = _PyIR_HandlerFamily[h];
        if (!(w == 0 && w0_inline) && m->winfo[w].lowered &&
            m->winfo[w].entry_block >= 0 &&
            !m->blocks[m->winfo[w].entry_block].is_cold) {
            if (fam == IR_FAMILY_Resume || prev_resumes_next ||
                (m->nsites > 0 && m->winfo[w].is_leader)) {
                hot_entry[w] = 1;
                has_hot_entries = 1;
            }
        }
        prev_resumes_next =
            !m->winfo[w].lowered ||
            ((_PyIR_FormatOf(h)->effects & _PyIR_PUSHES_FRAME) != 0) ||
            fam == IR_FAMILY_Yield || fam == IR_FAMILY_YieldFrom ||
            fam == IR_FAMILY_Send;
    }
    if (!c->a.failed && has_hot_entries) {
        _PyMethodTarget_EmitExternalEntries(c, m, &tramps, needs_prologue,
                                            w0_inline, inline_rest_prologues,
                                            ec->above, hot_entry, 1,
                                            &shared_prologue_emitted,
                                            ec->entry_off);
    }

    ec->hot_bytes = c->a.len;

    /* Switch to cold stream for cold blocks, cold closes, stubs, trampolines,
     * remaining external entries, and constant pool. */
    _PyJitAsm_BeginCold(&c->a);
    _PyMethodTarget_BeginCold(c, needs_prologue);

    /* 3. Cold blocks */
    for (uint32_t oi = ec->nhot; oi < ec->norder && !c->a.failed; oi++) {
        uint32_t bi = ec->order[oi];
        int32_t next_bid = (oi + 1 < ec->norder) ? (int32_t)ec->order[oi + 1] : -1;
        emit_block(c, m, &m->blocks[bi], ec->ballocs, ec->carries, &tramps, next_bid,
                   0, ec->body_gate_off, ec->site_emits, &exit_aliases);
    }

    /* 4. Deferred cold closes */
    bind_block_emit(c, NULL, NULL);
    if (!c->a.failed && c->ncolds > 0) {
        _PyMethodTarget_EmitColdCloses(c);
    }

    /* 5. Per-word cold divert stubs and merged-word gate propagation */
    for (uint32_t w = 0; w < m->nwords && !c->a.failed; w++) {
        if (ec->body_gate_off[w] == UINT32_MAX) {
            continue;
        }
        ec->divert_stub_off[w] = _PyMethodTarget_EmitDivertStub(c, w, &tramps);
        ec->gate_word[w] = w;
    }
    for (uint32_t w = 0; w < m->nwords && !c->a.failed; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].needs_gate && m->winfo[w].gate_word != w) {
            uint32_t gw = m->winfo[w].gate_word;
            assert(gw < m->nwords && ec->body_gate_off[gw] != UINT32_MAX &&
                   ec->divert_stub_off[gw] != UINT32_MAX);
            ec->body_gate_off[w] = ec->body_gate_off[gw];
            ec->divert_stub_off[w] = ec->divert_stub_off[gw];
            ec->gate_word[w] = gw;
        }
    }

    /* 6. Per-site Jump.Warm cold stubs */
    for (uint32_t k = 0; k < m->nsites && !c->a.failed; k++) {
        _PyMethodTarget_EmitOsrSiteStubs(c, m, k, &ec->site_emits[k], &tramps);
    }

    /* 7. Shared exit trampolines */
    if (!c->a.failed) {
        _PyMethodTarget_EmitTrampolines(c, &tramps, ec->above, !hot_dispatched);
    }

    /* 8. Remaining (cold) external entry stubs */
    if (!c->a.failed) {
        _PyMethodTarget_EmitExternalEntries(c, m, &tramps, needs_prologue,
                                            w0_inline, inline_rest_prologues,
                                            ec->above, hot_entry, 0,
                                            &shared_prologue_emitted,
                                            ec->entry_off);
    }

    /* 9. Constant pool */
    if (!c->a.failed) {
        _PyTraceTarget_Constants(c);
    }
    if (c->a.failed) {
        return -1;
    }

    mj_verify_body_gates(m, ec->body_gate_off, ec->divert_stub_off);

    /* Resolve exit label aliases */
    for (int e = 0; e < c->nexits; e++) {
        assert(e < exit_aliases.cap);
        if (e < exit_aliases.cap && exit_aliases.items[e] >= 0) {
            c->a.labels[c->exits[e].label] = c->a.labels[exit_aliases.items[e]];
        }
    }
    ec->cold_bytes = c->a.len - ec->hot_bytes;
    return 0;
}

/* Phase 5: split W^X placement into hot/cold pools and attach dispatch tables
 * and method-JIT metadata to m->unit. */
static int
mj_emit_place_and_attach(MJEmitCtx *ec)
{
    MJMethod *m = ec->m;
    _PyJitUnit *unit = m->unit;
    _PyJitPlaceOpts place_opts = {
        .pool = _PyJIT_MEM_HOT,
        .with_unwind = 1,
    };
    if (_PyJitAsm_PlaceSplit(&ec->c.a, &place_opts, &unit->code, &unit->cold_code,
                             &unit->unwind) < 0) {
        return -1;
    }

    /* Allocate dispatch pointer table and method-JIT metadata in non-RX heap */
    const void **entries = PyMem_RawMalloc((size_t)m->nwords * sizeof(const void *));
    MJUnitMeta *meta = PyMem_RawMalloc(sizeof(MJUnitMeta));
    uint64_t *rejoin_bits = (m->nwords <= 64)
        ? &unit->rejoin_inline
        : PyMem_RawCalloc(((size_t)m->nwords + 63u) / 64u, sizeof(uint64_t));
    if (entries == NULL || meta == NULL || rejoin_bits == NULL) {
        _PyJitUnwind_FreeBuf(&unit->unwind);
        _PyJitMemory_Free(&unit->code);
        _PyJitMemory_Free(&unit->cold_code);
        PyMem_RawFree(entries);
        PyMem_RawFree(meta);
        if (rejoin_bits != NULL && rejoin_bits != &unit->rejoin_inline) {
            PyMem_RawFree(rejoin_bits);
        }
        return -1;
    }

    mj_fill_unit_tables(m, ec->hot_bytes, unit->code.start, unit->cold_code.start,
                        ec->entry_off, ec->site_emits, entries);

    if (rejoin_bits == &unit->rejoin_inline) {
        unit->rejoin_inline = 0;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].entry_block >= 0 &&
            _PyIR_HandlerFamily[m->winfo[w].handler] != IR_FAMILY_Return) {
            rejoin_bits[w >> 6] |= (uint64_t)1 << (w & 63);
        }
    }
    meta->nwords = m->nwords;
    meta->body_gate_off = ec->body_gate_off;
    meta->divert_stub_off = ec->divert_stub_off;
    meta->gate_word = ec->gate_word;
    meta->globals_cell = m->globals_cell;
    meta->builtins_cell = m->builtins_cell;
    ec->body_gate_off = NULL;
    ec->divert_stub_off = NULL;
    ec->gate_word = NULL;
    m->globals_cell = NULL;
    m->builtins_cell = NULL;
    unit->method_meta = meta;
    unit->entries = (const void *const *)entries;
    unit->rejoin_bits = rejoin_bits;
    unit->hot_bytes = ec->hot_bytes;
    unit->cold_bytes = ec->cold_bytes;
    return 0;
}

int
_PyMethodJit_EmitMethod(MJMethod *m)
{
    MJEmitCtx ec = {.m = m};
    if (mj_emit_simplify_and_order(&ec) < 0 ||
        mj_emit_plan_carries(&ec) < 0 ||
        mj_emit_alloc_and_size(&ec) < 0 ||
        mj_emit_code_streams(&ec) < 0 ||
        mj_emit_place_and_attach(&ec) < 0) {
        PyMem_RawFree(ec.body_gate_off);
        PyMem_RawFree(ec.divert_stub_off);
        PyMem_RawFree(ec.gate_word);
        return -1;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
