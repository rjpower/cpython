/* Target-agnostic CFG code generator, register allocator driver, unwind
 * assembly, and placement for the method JIT (Python/method_codegen.c).
 *
 * Reuses _PyTraceAlloc_Intervals, _PyTraceAlloc_Allocate, _PyJitCodegen_Lower,
 * _PyTraceTarget_*, _PyMethodTarget_* (Python/method_x64.c), _PyJitMemory_*,
 * and _PyJitUnwind_*. */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"
#include "pycore_method_jit.h"
#include "pycore_trace.h"
#include "pycore_jit_target.h"
#include "pycore_jit_views.h"

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"             // _PyEval_JitBadEntry
#include "method_jit_internal.h"

#define MJ_MAX_FRAME 65536

/* Per-block allocation results computed in Pass 1 and consumed in Pass 2 */
typedef struct {
    _PyJitLoc *loc;
    _PyJitLoc *cur;
    _PyTraceHold *holds;
    uint32_t nholds;
    uint32_t *end;
    uint16_t *uses;
    uint32_t nspills;
} BlockAlloc;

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
extend_term_uses(_PyJitCodegen *c, const MJBlock *b)
{
    uint32_t nins = b->ir->nins;
    switch (b->term) {
        case MJ_TERM_BRANCH:
            extend_use(c, nins, b->cond);
            break;
        case MJ_TERM_CASES:
            for (int i = 0; i < b->call_nargs; i++) {
                extend_use(c, nins, b->call_args[i]);
            }
            extend_use(c, nins, b->call_out_slot);
            break;
        case MJ_TERM_TAKE_ARGS:
            extend_use(c, nins, b->helper_child);
            extend_use(c, nins, b->helper_dst_off);
            extend_use(c, nins, b->helper_first);
            extend_use(c, nins, b->helper_count);
            break;
        case MJ_TERM_EXIT_DISPATCH:
            extend_use(c, nins, b->disp_frame);
            extend_use(c, nins, b->disp_pc);
            break;
        default:
            break;
    }
}

static uint32_t
sig_out_bytes(const _PyTraceCSig *sig)
{
    _PyTraceCallLayout layout;
    if (_PyTraceAbi_Classify(&_PyTraceTarget_CAbi, sig, &layout) < 0) {
        return UINT32_MAX;
    }
    return _PyJitCodegen_CallArea(sig, &layout);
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

/* Generic multi-way C call terminator (1..3 cases), sharing the same
 * _PyJitCodegen_Call / _PyTraceTarget_Test contract as trace_backend.c. */
static void
emit_cases_terminator(_PyJitCodegen *c, const MJMethod *m, const MJBlock *b,
                      MJTrampolines *tramps, int32_t next_bid)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[b->call_op];
    const _PyTraceCSig *sig = &info->csig;
    int to_area = info->out == _PyTRACE_OUT_AREA;
    assert(sig->nargs == b->call_nargs + to_area && info->outcomes != NULL);

    _PyTraceCallArg args[_PyTRACE_MAX_C_ARGS];
    for (int i = 0; i < b->call_nargs; i++) {
        args[i] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, c->loc[b->call_args[i]], 0};
    }
    if (to_area) {
        args[b->call_nargs] = (_PyTraceCallArg){
            _PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off
        };
    }

    _PyJitLoc slot = {_PyJIT_LOC_NONE, 0, 0};
    if (info->out == _PyTRACE_OUT_SLOT) {
        slot = c->loc[b->call_args[b->call_nargs - 1]];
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
    _PyTraceCallArg result = {_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off};
    if (_PyJitCodegen_Call(c, info->call, sig, args, &result, &layout) < 0) {
        return;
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
    int drain_once = b->drain_after && !has_fpr_ret;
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
    for (int ci = 0; ci < b->ncases; ci++) {
        const _PyTraceCOutcome *o = &info->outcomes[ci];
        int has_payload = (b->payload_slot[ci] >= 0 && o->payload != _PyTRACE_PART_NONE);
        int has_second = (b->second_slot[ci] >= 0);
        int has_drain = (b->drain_after && !drain_once);
        need_body[ci] = has_payload || has_second || has_drain;
        case_lbl[ci] = need_body[ci]
            ? _PyJitAsm_Label(&c->a)
            : m->blocks[b->succ[ci]].label;
    }

    /* Fast path for 2-case CASES when case 1 needs no slot-store body (the 95%
     * common case: case 0 is hot, case 1 is cold err/miss/due): invert case 0's
     * test to jump directly to succ[1], and fall straight through into case 0's
     * body and next_bid with zero extra jumps. */
    if (b->ncases == 2 && !need_body[1] && info->outcomes[0].ntests > 0) {
        const _PyTraceCOutcome *o0 = &info->outcomes[0];
        for (int t = 0; t < o0->ntests; t++) {
            _PyTraceTarget_Test(c, &o0->tests[t], parts[o0->tests[t].part],
                                0, 0, case_lbl[1]);
        }
        if (need_body[0]) {
            if (b->payload_slot[0] >= 0 && o0->payload != _PyTRACE_PART_NONE) {
                assert(o0->payload < _PyTRACE_NPARTS);
                int cls = info->cases[0] == _PyJIT_REP_F64 ? _PyTRACE_FPR : _PyTRACE_GPR;
                _PyMethodTarget_StoreTplSlot(c, b->payload_slot[0], parts[o0->payload],
                                             cls, o0->width, o0->is_signed, 0);
            }
            if (b->second_slot[0] >= 0) {
                _PyMethodTarget_StoreTplSlot(c, b->second_slot[0],
                                             parts[_PyTRACE_PART_SLOT],
                                             _PyTRACE_GPR, 8, 0, 1);
            }
            if (b->drain_after && !drain_once) {
                _PyMethodTarget_EmitDrainCheck(c, tramps, 0);
            }
        }
        if (b->succ[0] != next_bid) {
            _PyTraceTarget_Jump(c, m->blocks[b->succ[0]].label);
        }
        return;
    }

    if (b->ncases > 1) {
        for (int ci = 0; ci < b->ncases; ci++) {
            const _PyTraceCOutcome *o = &info->outcomes[ci];
            if (ci == b->ncases - 1 || o->ntests == 0) {
                if (!need_body[ci] && b->succ[ci] == next_bid) {
                    /* Will fall straight through if no body stubs follow. */
                    int any_body = 0;
                    for (int k = 0; k < b->ncases; k++) {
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
    for (int ci = 0; ci < b->ncases; ci++) {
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
        if (b->ncases > 1) {
            _PyJitAsm_Bind(&c->a, case_lbl[ci]);
        }
        const _PyTraceCOutcome *o = &info->outcomes[ci];
        if (b->payload_slot[ci] >= 0 && o->payload != _PyTRACE_PART_NONE) {
            assert(o->payload < _PyTRACE_NPARTS);
            int cls = info->cases[ci] == _PyJIT_REP_F64 ? _PyTRACE_FPR : _PyTRACE_GPR;
            _PyMethodTarget_StoreTplSlot(c, b->payload_slot[ci], parts[o->payload],
                                         cls, o->width, o->is_signed, 0);
        }
        if (b->second_slot[ci] >= 0) {
            _PyMethodTarget_StoreTplSlot(c, b->second_slot[ci],
                                         parts[_PyTRACE_PART_SLOT],
                                         _PyTRACE_GPR, 8, 0, 1);
        }
        if (b->drain_after && !drain_once) {
            _PyMethodTarget_EmitDrainCheck(c, tramps, 0);
        }
        int32_t tgt = b->succ[ci];
        if (!(bi == nbodies - 1 && tgt == next_bid)) {
            _PyTraceTarget_Jump(c, m->blocks[tgt].label);
        }
    }
    if (b->ncases == 1 && nbodies == 0 && b->succ[0] != next_bid) {
        _PyTraceTarget_Jump(c, m->blocks[b->succ[0]].label);
    }
}

static void
emit_block(_PyJitCodegen *c, MJMethod *m, const MJBlock *b,
           const BlockAlloc *ba, MJTrampolines *tramps,
           int32_t next_bid, int inline_hot_dispatch,
           uint32_t *body_gate_off, MJSiteEmit *site_emits,
           ExitAliases *exit_aliases)
{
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
            if (b->term == MJ_TERM_BRANCH && k == ir->nins - 1 &&
                b->cond == k && c->uses[k] == 1 &&
                _PyJit_Ops[ir->ins[k].op].lowering == _PyJIT_LOWER_MACHINE &&
                (_PyJit_Machine[ir->ins[k].op].flags & _PyJIT_CON_FUSES)) {
                c->fuse_want = k;
            }
            if (!_PyMethodTarget_LowerOp(c, (_PyJitRef)k, tramps)) {
                _PyJitCodegen_Lower(c, (_PyJitRef)k);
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
                _PyTraceTarget_BranchCond(c, b->cond, m->blocks[t_bid].label, 1);
            }
            else if (t_bid == next_bid) {
                _PyTraceTarget_BranchCond(c, b->cond, m->blocks[f_bid].label, 0);
            }
            else {
                _PyTraceTarget_BranchCond(c, b->cond, m->blocks[t_bid].label, 1);
                _PyTraceTarget_Jump(c, m->blocks[f_bid].label);
            }
            break;
        }
        case MJ_TERM_CASES:
            emit_cases_terminator(c, m, b, tramps, next_bid);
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
            if (b->succ[0] >= 0) {
                out[n++] = b->succ[0];
            }
            if (b->succ[1] >= 0) {
                out[n++] = b->succ[1];
            }
            break;
        case MJ_TERM_CASES:
            for (int ci = 0; ci < b->ncases; ci++) {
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
mj_is_empty_jump(const MJMethod *m, int32_t bid)
{
    if (bid < 0) {
        return 0;
    }
    const MJBlock *b = &m->blocks[bid];
    return b->ir->nins == 0 && !b->has_body_gate &&
           b->term == MJ_TERM_JUMP && b->succ[0] >= 0 && b->succ[0] != bid;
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
                b->succ[0] = mj_resolve_empty(m, b->succ[0]);
                b->succ[1] = mj_resolve_empty(m, b->succ[1]);
                break;
            case MJ_TERM_CASES:
                for (int ci = 0; ci < b->ncases; ci++) {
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

typedef struct {
    const MJMethod *m;
    const uint32_t *entry_off;
    const MJSiteEmit *site_emits;
    const void *const *table;
} MJFillTablesCtx;

static int
mj_fill_unit_tables(uint8_t *base, size_t entries_off, void *ctx)
{
    MJFillTablesCtx *fc = (MJFillTablesCtx *)ctx;
    const MJMethod *m = fc->m;
    _PyJitUnit *unit = m->unit;

    const void **table = (const void **)(base + entries_off);
    for (uint32_t w = 0; w < m->nwords; w++) {
        table[w] = (const void *)_PyEval_JitBadEntry;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        unit->arms[w] = m->winfo[w].lowered ? m->winfo[w].handler : 0;
        table[w] = (const void *)(base + fc->entry_off[w]);
    }

    for (uint32_t k = 0; k < m->nsites; k++) {
        const MJSiteEmit *se = &fc->site_emits[k];
        unit->sites[k].jump = base + se->jump_off;
        unit->sites[k].gate = base + se->gate_off;
        unit->sites[k].trampoline = base + se->tramp_off;
    }

    fc->table = (const void *const *)table;
    return 0;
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
                if (p->exit_word == b->exit_word &&
                    (b->term != MJ_TERM_EXIT_RAISE ||
                     (p->raise_entry == b->raise_entry &&
                      p->raise_use_frame_ip == b->raise_use_frame_ip))) {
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
                if (b->succ[0] >= 0) b->succ[0] = remap[b->succ[0]];
                if (b->succ[1] >= 0) b->succ[1] = remap[b->succ[1]];
                break;
            case MJ_TERM_CASES:
                for (int ci = 0; ci < b->ncases; ci++) {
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

/* ---- Whole-method emission driver -------------------------------------- */

size_t
_PyMethodJit_EmitMethod(MJMethod *m)
{
    /* Bypass empty fallthrough blocks and merge identical empty cold exits */
    mj_thread_empty_jumps(m);
    mj_dedup_empty_exits(m);

    uint32_t nb = m->nblocks;
    uint8_t *reachable = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *hot_reach = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (reachable == NULL || hot_reach == NULL || bfs_q == NULL) {
        return 0;
    }
    memset(reachable, 0, (size_t)nb);
    memset(hot_reach, 0, (size_t)nb);

    /* Reachability BFS from every lowered word's entry block */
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

    /* Hot-only BFS: any block only reachable via cold blocks becomes cold */
    qh = qt = 0;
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

    BlockAlloc *ballocs = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(BlockAlloc));
    if (ballocs == NULL) {
        return 0;
    }
    memset(ballocs, 0, (size_t)nb * sizeof(BlockAlloc));

    ConstPool cpool = {0};
    uint32_t max_out = _PyMethodTarget_MinHelperOutBytes();
    if (max_out == UINT32_MAX) {
        return 0;
    }
    uint32_t max_spills = 0, max_area = 0, max_slots = 0, max_live = 0;
    int total_exits = 0;

    int pin_tstate = _PyJitTarget_PinnedThreadReg();
    int pin_frame = _PyJitTarget_PinnedFrameReg();

    char msg[128] = "";
    _PyJitCodegen c;
    memset(&c, 0, sizeof(c));
    c.a.zone = &m->zone;
    c.a.msg = msg;
    c.a.msg_size = sizeof(msg);
    c.method_jit = 1;
    c.has_facts = 0;
    c.linear_fuse = 1;
    c.fuse_want = _PyJIT_NO_REF;
    c.fused_value = _PyJIT_NO_REF;
    c.reserved_gprs = (1u << pin_tstate) | (1u << pin_frame);
    c.pinned_thread = (uint8_t)(pin_tstate + 1);
    c.pinned_frame = (uint8_t)(pin_frame + 1);

    int has_any_call = 0;
    /* ---- Pass 1: per-block register allocation & frame sizing ----------- */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reachable[bi]) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        BlockAlloc *ba = &ballocs[bi];
        const _PyJitIR *ir = b->ir;
        uint32_t nins = ir->nins;
        total_exits += (int)b->nguards;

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
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (info->lowering == _PyJIT_LOWER_CALL) {
                has_any_call = 1;
                uint32_t need = sig_out_bytes(&info->csig);
                if (need == UINT32_MAX) {
                    return 0;
                }
                if (need > max_out) {
                    max_out = need;
                }
                if (info->area > max_area) {
                    max_area = info->area;
                }
                uint32_t honesty_area = _PyJitCodegen_HonestyAreaBytes(info);
                if (honesty_area > max_area) {
                    max_area = honesty_area;
                }
            }
        }
        if (b->term == MJ_TERM_TAKE_ARGS || b->term == MJ_TERM_SPEND_ARGS) {
            has_any_call = 1;
        }
        if (b->term == MJ_TERM_CASES) {
            has_any_call = 1;
            const _PyJitOpInfo *info = &_PyJit_Ops[b->call_op];
            uint32_t need = sig_out_bytes(&info->csig);
            if (need == UINT32_MAX) {
                return 0;
            }
            if (need > max_out) {
                max_out = need;
            }
            uint32_t a = info->area;
            if (info->out == _PyTRACE_OUT_SLOT && a < 8) {
                a = 8;
            }
            uint32_t honesty_area = _PyJitCodegen_HonestyAreaBytes(info);
            if (honesty_area > a) {
                a = honesty_area;
            }
            if (a > max_area) {
                max_area = a;
            }
        }
        if (blk_slots > max_slots) {
            max_slots = blk_slots;
        }

        if (nins == 0) {
            continue;
        }

        ba->end = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint32_t));
        ba->uses = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        ba->loc = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyJitLoc));
        if (ba->end == NULL || ba->uses == NULL || ba->loc == NULL) {
            return 0;
        }
        memset(ba->uses, 0, (size_t)nins * sizeof(uint16_t));

        bind_block_alloc(&c, ir, ba);

        _PyTraceAlloc_Intervals(&c);
        extend_term_uses(&c, b);
        _PyTraceAlloc_Allocate(&c);
        if (c.a.failed) {
            return 0;
        }
        ba->cur = c.cur;
        ba->holds = c.holds;
        ba->nholds = c.nholds;
        ba->nspills = c.nspills;
        if (c.nspills > max_spills) {
            max_spills = c.nspills;
        }
        if (c.nholds > max_live) {
            max_live = c.nholds;
        }

        /* Remap block-local constant indices into method-wide ConstPool */
        for (uint32_t k = 0; k < nins; k++) {
            if (ba->loc[k].where == _PyJIT_LOC_CONST) {
                uint16_t gi = const_pool_add(&m->zone, &cpool, c.consts[ba->loc[k].spill]);
                if (gi == UINT16_MAX) {
                    return 0;
                }
                ba->loc[k].spill = gi;
            }
        }
    }

    /* ---- Compute method-wide stack frame layout ------------------------- */
    int npushes = _Py_popcount32(_PyJitTarget_SavedRegs(&_PyTraceTarget_TailAbi));
    uint32_t spills_off = max_out + _PyTRACE_FRAME_SPILLS;
    uint32_t area_off = spills_off + 8 * max_spills;
    uint32_t slots_off = (max_spills == 0 && max_area == 0)
        ? max_out
        : (uint32_t)_Py_SIZE_ROUND_UP(area_off + max_area, 16);
    uint32_t tpl_off = (uint32_t)_Py_SIZE_ROUND_UP(slots_off + max_slots, 16);
    uint32_t raw_frame = (uint32_t)_Py_SIZE_ROUND_UP(tpl_off + 8 * m->max_tpl_slots, 16);
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
    uint32_t frame_size = (!has_any_call && raw_frame == 0)
        ? 0
        : (uint32_t)_Py_SIZE_ROUND_UP(above + raw_frame, 16) - above;
    if (above + frame_size > MJ_MAX_FRAME) {
        return 0;
    }
    m->frame_size = frame_size;

    /* Setup codegen context for Pass 2 */
    bind_block_emit(&c, NULL, NULL);
    c.npushes = npushes;
    c.out_bytes = max_out;
    c.frame_size = frame_size;
    c.area_off = area_off;
    c.area_size = max_area;
    c.slots_off = slots_off;
    c.slots_size = max_slots;
    c.tpl_off = tpl_off;
    c.consts = cpool.vals;
    c.const_label = cpool.labels;
    c.nconsts = cpool.n;
    c.max_exits = total_exits + 64;
    if (max_live > 0) {
        c.live = _PyJitZone_Alloc(&m->zone, (size_t)max_live * sizeof(uint32_t));
        if (c.live == NULL) {
            return 0;
        }
    }

    ExitAliases exit_aliases = {
        .items = _PyJitZone_Alloc(&m->zone, (size_t)c.max_exits * sizeof(int)),
        .cap = c.max_exits,
    };
    uint32_t *body_gate_off = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    uint32_t *divert_stub_off = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    uint32_t *gate_word = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    uint32_t *entry_off = _PyJitZone_Alloc(&m->zone, (size_t)m->nwords * sizeof(uint32_t));
    MJSiteEmit *site_emits = m->nsites
        ? _PyJitZone_Alloc(&m->zone, (size_t)m->nsites * sizeof(MJSiteEmit))
        : NULL;
    if (exit_aliases.items == NULL || body_gate_off == NULL || divert_stub_off == NULL ||
        gate_word == NULL || entry_off == NULL || (m->nsites && site_emits == NULL)) {
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        PyMem_RawFree(gate_word);
        return 0;
    }
    for (int i = 0; i < exit_aliases.cap; i++) {
        exit_aliases.items[i] = -1;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        body_gate_off[w] = UINT32_MAX;
        divert_stub_off[w] = UINT32_MAX;
        gate_word[w] = UINT32_MAX;
        entry_off[w] = UINT32_MAX;
    }

    /* Order reachable blocks: greedy fallthrough hot chains in word order, then cold */
    uint32_t *order = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint8_t *placed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (order == NULL || placed == NULL) {
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        PyMem_RawFree(gate_word);
        return 0;
    }
    memset(placed, 0, (size_t)nb);
    for (uint32_t bi = 0; bi < nb; bi++) {
        m->blocks[bi].label = reachable[bi] ? _PyJitAsm_Label(&c.a) : -1;
    }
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
                if (cb->term == MJ_TERM_EXIT_DISPATCH) {
                    hot_dispatch_count++;
                }
                int32_t nxt = -1;
                if (cb->term == MJ_TERM_JUMP || cb->term == MJ_TERM_TAKE_ARGS ||
                    cb->term == MJ_TERM_SPEND_ARGS) {
                    nxt = cb->succ[0];
                }
                else if (cb->term == MJ_TERM_BRANCH) {
                    /* Prefer unplaced hot non-entry internal block, else succ[0] or succ[1] */
                    if (cb->succ[0] >= 0 && !m->blocks[cb->succ[0]].is_cold && !placed[cb->succ[0]]) {
                        nxt = cb->succ[0];
                    }
                    else if (cb->succ[1] >= 0 && !m->blocks[cb->succ[1]].is_cold && !placed[cb->succ[1]]) {
                        nxt = cb->succ[1];
                    }
                }
                else if (cb->term == MJ_TERM_CASES && cb->ncases > 0 &&
                         cb->succ[0] >= 0 && !m->blocks[cb->succ[0]].is_cold && !placed[cb->succ[0]]) {
                    nxt = cb->succ[0];
                }
                cur = nxt;
            }
        }
    }
    int inline_hot_dispatch = (hot_dispatch_count == 1);
    uint32_t norder = nhot;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reachable[bi] && m->blocks[bi].is_cold) {
            order[norder++] = bi;
        }
    }

    MJTrampolines tramps = {
        .shared_prologue      = _PyJitAsm_Label(&c.a),
        .tramp_interpret      = _PyJitAsm_Label(&c.a),
        .tramp_diverted       = _PyJitAsm_Label(&c.a),
        .tramp_miss           = _PyJitAsm_Label(&c.a),
        .tramp_dispatch       = _PyJitAsm_Label(&c.a),
        .tramp_trace_hot      = _PyJitAsm_Label(&c.a),
        .tramp_redirect       = _PyJitAsm_Label(&c.a),
        .tramp_raise          = _PyJitAsm_Label(&c.a),
        .tramp_raise_word     = _PyJitAsm_Label(&c.a),
        .tramp_drain          = _PyJitAsm_Label(&c.a),
        .tramp_drain_preserve = _PyJitAsm_Label(&c.a),
        .owned_mask_lbl       = _PyJitAsm_Label(&c.a),
    };

    /* ---- Pass 2: emit code ---------------------------------------------- */
    int needs_prologue = _PyMethodTarget_NeedsSharedPrologue(&c);
    int w0_inline = (w0_entry_block >= 0 && nhot > 0 &&
                     order[0] == (uint32_t)w0_entry_block);
    int inline_rest_prologues = _PyMethodTarget_CanInlineRestPrologues(&c, above);

    /* 1. Entry 0 direct fallthrough (or shared prologue fallback when w0 is
     * not lowered/hot). */
    if (w0_inline) {
        entry_off[0] = _PyMethodTarget_EmitW0InlineEntry(&c, needs_prologue);
    }
    else if (needs_prologue) {
        _PyMethodTarget_EmitSharedPrologue(&c, tramps.shared_prologue);
    }

    /* 2. Hot blocks */
    for (uint32_t oi = 0; oi < nhot && !c.a.failed; oi++) {
        uint32_t bi = order[oi];
        int32_t next_bid = (oi + 1 < nhot) ? (int32_t)order[oi + 1] : -1;
        emit_block(&c, m, &m->blocks[bi], &ballocs[bi], &tramps, next_bid,
                   inline_hot_dispatch, body_gate_off, site_emits,
                   &exit_aliases);
    }
    uint32_t hot_bytes = c.a.len;

    /* 3. Cold blocks */
    for (uint32_t oi = nhot; oi < norder && !c.a.failed; oi++) {
        uint32_t bi = order[oi];
        int32_t next_bid = (oi + 1 < norder) ? (int32_t)order[oi + 1] : -1;
        emit_block(&c, m, &m->blocks[bi], &ballocs[bi], &tramps, next_bid,
                   0, body_gate_off, site_emits, &exit_aliases);
    }

    /* 4. Deferred cold closes */
    bind_block_emit(&c, NULL, NULL);
    if (!c.a.failed) {
        _PyMethodTarget_EmitColdCloses(&c);
    }

    /* 5. Per-word cold divert stubs (for words owning an internal body_gate) */
    for (uint32_t w = 0; w < m->nwords && !c.a.failed; w++) {
        if (body_gate_off[w] == UINT32_MAX) {
            continue;
        }
        divert_stub_off[w] = _PyMethodTarget_EmitDivertStub(&c, w, &tramps);
        gate_word[w] = w;
    }
    /* Propagate EBB head body_gate and divert_stub to merged words that need a
     * gate so _PyMethodJit_DivertWord(unit, next_w) diverts the EBB head cleanly
     * to _PyEval_JitDiverted(w_head). */
    for (uint32_t w = 0; w < m->nwords && !c.a.failed; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].needs_gate && m->winfo[w].gate_word != w) {
            uint32_t gw = m->winfo[w].gate_word;
            assert(gw < m->nwords && body_gate_off[gw] != UINT32_MAX &&
                   divert_stub_off[gw] != UINT32_MAX);
            body_gate_off[w] = body_gate_off[gw];
            divert_stub_off[w] = divert_stub_off[gw];
            gate_word[w] = gw;
        }
    }

    /* 6. Per-site Jump.Warm cold stubs (poll, trace_hot, OSR trampoline) */
    for (uint32_t k = 0; k < m->nsites && !c.a.failed; k++) {
        _PyMethodTarget_EmitOsrSiteStubs(&c, m, k, &site_emits[k], &tramps);
    }

    /* 7. Shared exit trampolines (emit only those referenced by this unit) */
    if (!c.a.failed) {
        _PyMethodTarget_EmitTrampolines(&c, &tramps, above);
    }

    /* 8. External entry stubs */
    if (!c.a.failed) {
        _PyMethodTarget_EmitExternalEntries(&c, m, &tramps, needs_prologue,
                                            w0_inline, inline_rest_prologues,
                                            above, entry_off);
    }

    /* 9. Constant pool */
    if (!c.a.failed) {
        _PyTraceTarget_Constants(&c);
        _PyMethodTarget_EmitConstants(&c, &tramps);
    }

    if (c.a.failed) {
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        PyMem_RawFree(gate_word);
        return 0;
    }

    mj_verify_body_gates(m, body_gate_off, divert_stub_off);

    /* Resolve exit label aliases */
    for (int e = 0; e < c.nexits; e++) {
        assert(e < exit_aliases.cap);
        if (e < exit_aliases.cap && exit_aliases.items[e] >= 0) {
            c.a.labels[c.exits[e].label] = c.a.labels[exit_aliases.items[e]];
        }
    }

    uint32_t cold_bytes = c.a.len - hot_bytes;

    /* ---- Place code, entry table, and .eh_frame into W^X memory -------- */
    _PyJitUnit *unit = m->unit;
    MJFillTablesCtx fill_ctx = {
        .m = m,
        .entry_off = entry_off,
        .site_emits = site_emits,
        .table = NULL,
    };
    _PyJitPlaceOpts place_opts = {
        .extra_bytes = (size_t)m->nwords * sizeof(void *),
        .with_unwind = 1,
        .before_seal = mj_fill_unit_tables,
        .ctx = &fill_ctx,
    };
    size_t frame_offset = 0;
    if (_PyJitAsm_Place(&c.a, &place_opts, &unit->code, &frame_offset) < 0) {
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        PyMem_RawFree(gate_word);
        return 0;
    }

    /* Attach method-JIT metadata for diversion and rejoin bitset */
    MJUnitMeta *meta = PyMem_RawMalloc(sizeof(MJUnitMeta));
    uint64_t *rejoin_bits = (m->nwords <= 64)
        ? &unit->rejoin_inline
        : PyMem_RawCalloc(((size_t)m->nwords + 63u) / 64u, sizeof(uint64_t));
    if (meta == NULL || rejoin_bits == NULL) {
        _PyJitMemory_Free(&unit->code);
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        PyMem_RawFree(gate_word);
        PyMem_RawFree(meta);
        if (rejoin_bits != NULL && rejoin_bits != &unit->rejoin_inline) {
            PyMem_RawFree(rejoin_bits);
        }
        return 0;
    }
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
    meta->body_gate_off = body_gate_off;
    meta->divert_stub_off = divert_stub_off;
    meta->gate_word = gate_word;
    unit->method_meta = meta;
    unit->entries = fill_ctx.table;
    unit->rejoin_bits = rejoin_bits;
    unit->hot_bytes = hot_bytes;
    unit->cold_bytes = cold_bytes;
    return frame_offset;
}

#endif  /* _PY_JIT_SUPPORTED */
