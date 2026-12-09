/* Partial Escape Analysis (PEA) temp-tuple sinking and post-PEA inline
 * 2/3-tuple allocation/tracking lowering (Python/method_pea.c). */

#include "Python.h"
#include "pycore_code.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit_ir.h"
#include "pycore_object.h"
#include "pycore_runtime.h"
#include "pycore_trace.h"
#include "pycore_value.h"

#include <stdint.h>
#include <string.h>

#ifdef _PY_JIT_SUPPORTED

#include "method_expand_internal.h"

/* ---- Stage 1b: Partial Escape Analysis (PEA) — Temp-Tuple Sinking ------ */

#define MJ_PEA_MAX_ELEMS   4
#define MJ_PEA_MAX_BLOCKS  16

enum {
    MJ_PEA_LOC_NONE = 0,
    MJ_PEA_LOC_FRAME = 1,
    MJ_PEA_LOC_TPL = 2,
};

enum {
    MJ_PEA_TAG_NONE = 0,
    MJ_PEA_TAG_TWORD = 1,
    MJ_PEA_TAG_TOBJ = 2,
    MJ_PEA_TAG_ITEMS = 3,
    MJ_PEA_TAG_ELEM0 = 4,
    MJ_PEA_TAG_ELEM1 = 5,
    MJ_PEA_TAG_ELEM2 = 6,
    MJ_PEA_TAG_ELEM3 = 7,
    MJ_PEA_TAG_TYPE = 8,
    MJ_PEA_TAG_SIZE = 9,
    MJ_PEA_TAG_TRUE = 10,
};

typedef struct {
    uint32_t bid;
    uint16_t guard_idx;
    uint8_t loc_kind;
    int16_t loc_idx;
} MJPeaGuardExit;

typedef struct {
    uint32_t bid;
    uint32_t start_k;
    uint8_t in_loc_kind;
    int16_t in_loc_idx;
    uint8_t in_cleared;
    uint64_t in_cslot_mask;
    int64_t in_cslot_val[MJ_DOM_MAX_SLOTS];

    uint8_t out_loc_kind;
    int16_t out_loc_idx;
    uint8_t out_cleared;
    uint8_t retired;
    int32_t close_k;
    int32_t close_tword_k;
    int32_t clr_store_k;
    int32_t move_store_k;
    int32_t const_branch_succ;

    uint16_t elem_reads[MJ_PEA_MAX_ELEMS];
    int32_t elem_k[MJ_PEA_MAX_ELEMS];
    int32_t elem_dup_k[MJ_PEA_MAX_ELEMS];
    uint8_t elem_guard_after;
} MJPeaBlk;

typedef struct {
    MJMethod *m;
    const MJDomTree *dt;
    int nfixed;
    const uint32_t *pred_count;
    const uint8_t *is_entry_blk;

    uint32_t prod_bid;
    uint32_t init_bid;
    int32_t err_bid;
    int16_t t_slot;
    int n;

    int32_t tw_k;
    int32_t to_k;
    int32_t init_k[MJ_PEA_MAX_ELEMS];
    int32_t track_k;
    int32_t dead_tpl_store_k;
    int32_t pub_k;
    uint32_t raise_word;
    int32_t gate_host_bid;
    int32_t clone_src_bid;
    int clone_blk_idx;
    uint8_t init_loc_kind;
    int16_t init_loc_idx;
    uint64_t init_cslot_mask;
    int64_t init_cslot_val[MJ_DOM_MAX_SLOTS];

    int16_t moved_from_tpl;
    uint8_t moved_from_tpl_used;

    MJPeaBlk blks[MJ_PEA_MAX_BLOCKS];
    int nblks;
    MJPeaGuardExit exits[MJ_MAX_GUARD_FIXUPS];
    int nexits;
} MJPeaCtx;

static int
mj_pea_parse_init(MJPeaCtx *ctx, uint32_t prod_bid)
{
    MJMethod *m = ctx->m;
    const MJBlock *P = &m->blocks[prod_bid];
    if (P->is_cold || P->term != MJ_TERM_CASES ||
        P->u.cases.call_op != _PyJIT_OP_obj_AllocTuple ||
        P->u.cases.ncases != 2 || P->u.cases.call_nargs != 1 ||
        P->u.cases.drain_after) {
        return 0;
    }
    _PyJitRef nref = P->u.cases.call_args[0];
    if (nref >= P->ir->nins || P->ir->ins[nref].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = P->ir->ins[nref].imm;
    if (n < 2 || n > MJ_PEA_MAX_ELEMS) {
        return 0;
    }
    int32_t init_bid = P->succ[0];
    int32_t err_bid = P->succ[1];
    int16_t t_slot = P->u.cases.payload_slot[0];
    if (init_bid < 0 || (uint32_t)init_bid == prod_bid ||
        m->blocks[init_bid].is_cold || t_slot < 0 || t_slot >= 64 ||
        ctx->pred_count[init_bid] != 1 || ctx->is_entry_blk[init_bid]) {
        return 0;
    }
    if (m->max_tpl_slots + (uint32_t)n > MJ_EBB_MAX_TPL) {
        return 0;
    }

    const MJBlock *I = &m->blocks[init_bid];
    const _PyJitIR *ir = I->ir;
    int32_t tw_k = -1, to_k = -1, track_k = -1, pub_k = -1, dead_tpl_k = -1;
    int16_t dead_tpl_slot = -1;
    int dead_tpl_cleared = 0;
    int32_t init_k[MJ_PEA_MAX_ELEMS];
    for (int i = 0; i < MJ_PEA_MAX_ELEMS; i++) {
        init_k[i] = -1;
    }
    uint8_t init_loc_kind = MJ_PEA_LOC_NONE;
    int16_t init_loc_idx = -1;
    uint64_t cslot_mask = 0;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
    memset(cslot_val, 0, sizeof(cslot_val));

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (pub_k >= 0) {
            break;
        }
        if (tw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == t_slot) {
            if (tw_k >= 0) {
                return 0;
            }
            tw_k = (int32_t)k;
            continue;
        }
        if (tw_k >= 0 && ins->op == _PyJIT_OP_val_AsObject &&
            ins->nargs == 1 && a[0] == (_PyJitRef)tw_k) {
            if (to_k >= 0) {
                return 0;
            }
            to_k = (int32_t)k;
            continue;
        }
        if (to_k >= 0 && ins->op == _PyJIT_OP_obj_InitField &&
            ins->field == _PyJIT_FIELD_Tuple_items && ins->nargs == 2 &&
            a[0] == (_PyJitRef)to_k) {
            if (ins->imm < 0 || ins->imm >= n || init_k[ins->imm] >= 0) {
                return 0;
            }
            if (a[1] == (_PyJitRef)tw_k || a[1] == (_PyJitRef)to_k) {
                return 0;
            }
            init_k[ins->imm] = (int32_t)k;
            continue;
        }
        if (to_k >= 0 && ins->op == _PyJIT_OP_obj_LoadField &&
            ins->field == _PyJIT_FIELD_Tuple_size && ins->nargs == 1 &&
            a[0] == (_PyJitRef)to_k) {
            continue;
        }
        if (to_k >= 0 && ins->op == _PyJIT_OP_obj_TupleTrack &&
            ins->nargs == 1 && a[0] == (_PyJitRef)to_k) {
            if (track_k >= 0) {
                return 0;
            }
            track_k = (int32_t)k;
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (tw_k >= 0 && a[1] == (_PyJitRef)tw_k) {
                if (sl >= MJ_DOM_MAX_SLOTS) {
                    return 0;
                }
                if (dead_tpl_k >= 0 && !dead_tpl_cleared) {
                    return 0;
                }
                pub_k = (int32_t)k;
                init_loc_kind = MJ_PEA_LOC_FRAME;
                init_loc_idx = (int16_t)sl;
                continue;
            }
            if (sl < MJ_DOM_MAX_SLOTS) {
                if (a[1] < k && ir->ins[a[1]].op == _PyJIT_OP_trace_Const) {
                    cslot_mask |= (1ULL << sl);
                    cslot_val[sl] = ir->ins[a[1]].imm;
                }
                else {
                    cslot_mask &= ~(1ULL << sl);
                }
            }
        }
        else if (tw_k >= 0 && ins->op == _PyJIT_OP_trace_TplStore &&
                 ins->nargs == 1 && ins->imm >= 0 && ins->imm < 64) {
            if (a[0] == (_PyJitRef)tw_k) {
                /* Check if tw_k is also published to a Frame.slots store later
                 * in I (inlined callee return: TplStore(vslot, tw) ->
                 * TplStore(vslot, 0) -> Store(Frame.slots[ret], tw)). */
                int later_frame_pub = 0;
                for (uint32_t j = k + 1; j < ir->nins; j++) {
                    int fsl = -1;
                    if (mj_is_cur_frame_slot_store(ir, &ir->ins[j], &fsl) &&
                        _PyJitIR_Operands(ir, &ir->ins[j])[1] == (_PyJitRef)tw_k) {
                        later_frame_pub = 1;
                        break;
                    }
                }
                if (later_frame_pub && dead_tpl_k < 0) {
                    dead_tpl_k = (int32_t)k;
                    dead_tpl_slot = (int16_t)ins->imm;
                    continue;
                }
                pub_k = (int32_t)k;
                init_loc_kind = MJ_PEA_LOC_TPL;
                init_loc_idx = (int16_t)ins->imm;
                continue;
            }
            if (dead_tpl_k >= 0 && ins->imm == dead_tpl_slot &&
                a[0] < k && ir->ins[a[0]].op == _PyJIT_OP_trace_Const &&
                ir->ins[a[0]].imm == 0) {
                dead_tpl_cleared = 1;
            }
        }
        else if (dead_tpl_k >= 0 && ins->op == _PyJIT_OP_trace_TplLoad &&
                 ins->imm == dead_tpl_slot && !dead_tpl_cleared) {
            return 0;
        }
        for (int i = 0; i < ins->nargs; i++) {
            if ((tw_k >= 0 && a[i] == (_PyJitRef)tw_k) ||
                (to_k >= 0 && a[i] == (_PyJitRef)to_k)) {
                return 0;
            }
        }
        if (_PyMethodJit_OpCanWriteFrameSlots(ins)) {
            cslot_mask = 0;
        }
    }
    if (tw_k < 0 || to_k < 0 || pub_k < 0) {
        return 0;
    }
    for (int i = 0; i < n; i++) {
        if (init_k[i] < 0) {
            return 0;
        }
    }
    /* Ensure tw_k and to_k are not referenced after pub_k in I or by term. */
    for (uint32_t k = (uint32_t)pub_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] == (_PyJitRef)tw_k || a[i] == (_PyJitRef)to_k) {
                return 0;
            }
        }
    }
    if (mj_ref_used_by_term(I, (_PyJitRef)tw_k) ||
        mj_ref_used_by_term(I, (_PyJitRef)to_k)) {
        return 0;
    }

    /* Find a dominating gate host block (same loop) in case any consumer block
     * in the region has has_body_gate == 1. */
    int32_t gate_host = -1;
    uint32_t raise_word = 0;
    int have_rw = 0;
    if (err_bid >= 0 && m->blocks[err_bid].term == MJ_TERM_EXIT_RAISE) {
        raise_word = m->blocks[err_bid].u.exit_raise.word;
        have_rw = 1;
    }
    int32_t cur = (int32_t)prod_bid;
    int32_t plh = (ctx->dt->loop_hdr != NULL) ? ctx->dt->loop_hdr[prod_bid] : -1;
    while (cur >= 0) {
        const MJBlock *cb = &m->blocks[cur];
        if (!have_rw && cb->py_word >= 0) {
            raise_word = (uint32_t)cb->py_word;
            have_rw = 1;
        }
        int32_t clh = (ctx->dt->loop_hdr != NULL) ? ctx->dt->loop_hdr[cur] : -1;
        if (gate_host < 0 && clh == plh &&
            cb->py_word >= 0 && !cb->is_cold &&
            (cb->has_body_gate || (uint32_t)cur == prod_bid)) {
            gate_host = cur;
        }
        if (gate_host >= 0 && have_rw) {
            break;
        }
        int32_t next = ctx->dt->idom[cur];
        if (next == cur) {
            break;
        }
        cur = next;
    }

    ctx->prod_bid = prod_bid;
    ctx->init_bid = (uint32_t)init_bid;
    ctx->err_bid = err_bid;
    ctx->t_slot = t_slot;
    ctx->n = (int)n;
    ctx->tw_k = tw_k;
    ctx->to_k = to_k;
    for (int i = 0; i < n; i++) {
        ctx->init_k[i] = init_k[i];
    }
    ctx->track_k = track_k;
    ctx->dead_tpl_store_k = dead_tpl_k;
    ctx->pub_k = pub_k;
    ctx->raise_word = raise_word;
    ctx->gate_host_bid = gate_host;
    ctx->clone_src_bid = -1;
    ctx->clone_blk_idx = -1;
    ctx->init_loc_kind = init_loc_kind;
    ctx->init_loc_idx = init_loc_idx;
    ctx->init_cslot_mask = cslot_mask;
    memcpy(ctx->init_cslot_val, cslot_val, sizeof(cslot_val));
    return 1;
}

static int
mj_pea_can_enter_block(MJPeaCtx *ctx, int32_t bid, int *out_need_clone)
{
    *out_need_clone = 0;
    if (bid < 0 || (uint32_t)bid == ctx->init_bid ||
        (uint32_t)bid == ctx->prod_bid) {
        return 0;
    }
    const MJBlock *b = &ctx->m->blocks[bid];
    if (b->is_cold) {
        return 0;
    }
    if (b->has_body_gate && (b->py_word < 0 || ctx->gate_host_bid < 0)) {
        return 0;
    }
    if (ctx->dt->loop_id_of_hdr != NULL && ctx->dt->loop_id_of_hdr[bid] >= 0) {
        return 0;
    }
    if (mj_dom_dominates(ctx->dt, ctx->init_bid, (uint32_t)bid) &&
        !ctx->dt->is_cold_rejoin[bid] &&
        !(b->py_word >= 0 && !b->no_ext_entry && ctx->dt->is_must_ext[bid])) {
        return 1;
    }
    /* Post-call resume / external-entry consumer (e.g. Unpack.Tuple after
     * inlined callee returning a tuple): allow cloning ONE retiring consumer
     * block so external entries keep the original block untouched. */
    if (ctx->clone_src_bid < 0 && b->ir->nins <= 96 && b->py_word >= 0 &&
        (!b->has_body_gate || ctx->gate_host_bid >= 0)) {
        *out_need_clone = 1;
        return 1;
    }
    return 0;
}

static int
mj_pea_find_or_add_blk(MJPeaCtx *ctx, uint32_t bid, uint32_t start_k,
                       uint8_t loc_kind, int16_t loc_idx, uint8_t cleared,
                       uint64_t cslot_mask, const int64_t *cslot_val)
{
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].bid == bid) {
            if (ctx->blks[i].in_loc_kind != loc_kind ||
                ctx->blks[i].in_loc_idx != loc_idx ||
                ctx->blks[i].in_cleared != cleared) {
                return 0;
            }
            /* Meet constant slots conservatively at joins. */
            uint64_t common = ctx->blks[i].in_cslot_mask & cslot_mask;
            for (uint64_t m = common; m; m &= m - 1) {
                int s = __builtin_ctzll(m);
                if (ctx->blks[i].in_cslot_val[s] != cslot_val[s]) {
                    common &= ~(1ULL << s);
                }
            }
            ctx->blks[i].in_cslot_mask = common;
            return 1;
        }
    }
    if (ctx->nblks >= MJ_PEA_MAX_BLOCKS) {
        return 0;
    }
    MJPeaBlk *rb = &ctx->blks[ctx->nblks++];
    memset(rb, 0, sizeof(*rb));
    rb->bid = bid;
    rb->start_k = start_k;
    rb->in_loc_kind = loc_kind;
    rb->in_loc_idx = loc_idx;
    rb->in_cleared = cleared;
    rb->in_cslot_mask = cslot_mask;
    if (cslot_val != NULL) {
        memcpy(rb->in_cslot_val, cslot_val, sizeof(rb->in_cslot_val));
    }
    rb->close_k = -1;
    rb->close_tword_k = -1;
    rb->clr_store_k = -1;
    rb->move_store_k = -1;
    rb->const_branch_succ = -1;
    for (int i = 0; i < MJ_PEA_MAX_ELEMS; i++) {
        rb->elem_k[i] = -1;
        rb->elem_dup_k[i] = -1;
    }
    return 1;
}

static inline int
mj_pea_tag_is_obj_ref(uint8_t tg)
{
    return tg == MJ_PEA_TAG_TWORD || tg == MJ_PEA_TAG_TOBJ ||
           tg == MJ_PEA_TAG_ITEMS;
}

static int
mj_pea_add_exit(MJPeaCtx *ctx, uint32_t bid, uint16_t g,
                uint8_t loc_kind, int16_t loc_idx)
{
    for (int i = 0; i < ctx->nexits; i++) {
        if (ctx->exits[i].bid == bid && ctx->exits[i].guard_idx == g) {
            return 1;
        }
    }
    if (ctx->nexits >= MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    ctx->exits[ctx->nexits++] = (MJPeaGuardExit){
        .bid = bid,
        .guard_idx = g,
        .loc_kind = loc_kind,
        .loc_idx = loc_idx,
    };
    return 1;
}

static int
mj_pea_is_const_mem_store(const _PyJitIR *ir, const _PyJitIns *ins,
                          const uint8_t *is_const)
{
    if (!_PyJitOp_IsRawMem(ins->op) || !_PyJitOp_IsStore(ins->op) ||
        ins->nargs < 1) {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
    return base < ir->nins && is_const[base];
}

typedef struct {
    MJPeaCtx *ctx;
    MJPeaBlk *rb;
    const _PyJitIR *ir;
    uint8_t *tag;
    uint8_t *is_const;
    int64_t *cval;
    int record_exits;
    uint8_t loc_kind;
    int16_t loc_idx;
    uint8_t cleared;
    uint8_t retired;
    uint8_t elem_seen_mask;
    uint64_t cslot_mask;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
} MJPeaScanState;

static int
mj_pea_check_other_ins(MJPeaScanState *s, uint32_t k)
{
    const _PyJitIR *ir = s->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    for (int i = 0; i < ins->nargs; i++) {
        if (a[i] < k && mj_pea_tag_is_obj_ref(s->tag[a[i]])) {
            return 0;
        }
    }
    if (!s->retired) {
        if (ins->snap != _PyJIT_NO_SNAP) {
            if (s->cleared ||
                (s->record_exits &&
                 !mj_pea_add_exit(s->ctx, s->rb->bid, ins->snap,
                                  s->loc_kind, s->loc_idx))) {
                return 0;
            }
            s->rb->elem_guard_after |= s->elem_seen_mask;
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (info->reentry >= _PyJIT_REENTRY_FRAME ||
            (info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame |
                              _PyJIT_EFFECT_allocates |
                              _PyJIT_EFFECT_raises)) != 0 ||
            _PyMethodJit_InsCanObserveFrameSlots(ir, ins)) {
            return 0;
        }
        if (_PyMethodJit_OpCanWriteFrameSlots(ins) &&
            !mj_pea_is_const_mem_store(ir, ins, s->is_const)) {
            return 0;
        }
    }
    if (_PyMethodJit_OpCanWriteFrameSlots(ins) &&
        !mj_pea_is_const_mem_store(ir, ins, s->is_const)) {
        s->cslot_mask = 0;
    }
    return 1;
}

static int
mj_pea_step_ins(MJPeaScanState *s, uint32_t k)
{
    const _PyJitIR *ir = s->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    MJPeaCtx *ctx = s->ctx;
    MJPeaBlk *rb = s->rb;
    int sl = -1;

    if (ins->op == _PyJIT_OP_trace_Const) {
        s->is_const[k] = 1;
        s->cval[k] = ins->imm;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_IntIndex && ins->nargs == 1 &&
        a[0] < k && s->is_const[a[0]]) {
        PyValue w = {(uintptr_t)s->cval[a[0]]};
        if (PyValue_IsInlineInt(w)) {
            s->is_const[k] = 1;
            s->cval[k] = PyValue_InlineInt64(w);
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_InlineIntKey && ins->nargs == 1 &&
        a[0] < k && s->is_const[a[0]]) {
        PyValue w = {(uintptr_t)s->cval[a[0]]};
        if (PyValue_IsInlineInt(w)) {
            s->tag[k] = MJ_PEA_TAG_TRUE;
            s->is_const[k] = 1;
            s->cval[k] = 1;
        }
        return 1;
    }
    if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
        if (!s->retired && !s->cleared && s->loc_kind == MJ_PEA_LOC_FRAME &&
            sl == s->loc_idx) {
            s->tag[k] = MJ_PEA_TAG_TWORD;
        }
        else if (sl < MJ_DOM_MAX_SLOTS && (s->cslot_mask & (1ULL << sl))) {
            s->is_const[k] = 1;
            s->cval[k] = s->cslot_val[sl];
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_TplLoad) {
        if (ins->imm == ctx->t_slot) {
            return 0;
        }
        if (ctx->moved_from_tpl_used && ins->imm == ctx->moved_from_tpl) {
            return 0;
        }
        if (!s->retired && !s->cleared && s->loc_kind == MJ_PEA_LOC_TPL &&
            ins->imm == s->loc_idx) {
            s->tag[k] = MJ_PEA_TAG_TWORD;
        }
        return 1;
    }
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        _PyJitRef vr = a[1];
        uint8_t vtg = (vr < k) ? s->tag[vr] : MJ_PEA_TAG_NONE;
        if (mj_pea_tag_is_obj_ref(vtg)) {
            if (vtg == MJ_PEA_TAG_TWORD && !s->retired && !s->cleared &&
                s->loc_kind == MJ_PEA_LOC_TPL &&
                (!ctx->moved_from_tpl_used || !s->record_exits) &&
                sl < MJ_DOM_MAX_SLOTS) {
                if (s->record_exits) {
                    ctx->moved_from_tpl = s->loc_idx;
                    ctx->moved_from_tpl_used = 1;
                }
                rb->move_store_k = (int32_t)k;
                s->loc_kind = MJ_PEA_LOC_FRAME;
                s->loc_idx = (int16_t)sl;
                s->cleared = 0;
                s->cslot_mask &= ~(1ULL << sl);
                return 1;
            }
            return 0;
        }
        if (!s->retired && !s->cleared && s->loc_kind == MJ_PEA_LOC_FRAME &&
            sl == s->loc_idx) {
            if (vr < k && ir->ins[vr].op == _PyJIT_OP_trace_Const &&
                ir->ins[vr].imm == 0) {
                rb->clr_store_k = (int32_t)k;
            }
            s->cleared = 1;
        }
        if (sl < MJ_DOM_MAX_SLOTS) {
            if (vr < k && s->is_const[vr]) {
                s->cslot_mask |= (1ULL << sl);
                s->cslot_val[sl] = s->cval[vr];
            }
            else {
                s->cslot_mask &= ~(1ULL << sl);
            }
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1) {
        uint8_t vtg = (a[0] < k) ? s->tag[a[0]] : MJ_PEA_TAG_NONE;
        if (mj_pea_tag_is_obj_ref(vtg)) {
            return 0;
        }
        if (!s->retired && s->loc_kind == MJ_PEA_LOC_TPL && ins->imm == s->loc_idx) {
            s->cleared = 1;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_IsObject && ins->nargs == 1 &&
        a[0] < k && s->tag[a[0]] == MJ_PEA_TAG_TWORD) {
        s->tag[k] = MJ_PEA_TAG_TRUE;
        s->is_const[k] = 1;
        s->cval[k] = 1;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_AsObject && ins->nargs == 1 &&
        a[0] < k && s->tag[a[0]] == MJ_PEA_TAG_TWORD) {
        s->tag[k] = MJ_PEA_TAG_TOBJ;
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs >= 1 &&
        a[0] < k && s->tag[a[0]] == MJ_PEA_TAG_TOBJ) {
        if (ins->field == _PyJIT_FIELD_Object_type) {
            s->tag[k] = MJ_PEA_TAG_TYPE;
            s->is_const[k] = 1;
            s->cval[k] = (int64_t)(uintptr_t)&PyTuple_Type;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_Tuple_size) {
            s->tag[k] = MJ_PEA_TAG_SIZE;
            s->is_const[k] = 1;
            s->cval[k] = (int64_t)ctx->n;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_Tuple_items) {
            int64_t idx = (ins->nargs == 1) ? ins->imm
                : ((ins->nargs == 2 && a[1] < k && s->is_const[a[1]]) ? s->cval[a[1]] : -1);
            if (idx >= 0 && idx < ctx->n) {
                s->tag[k] = (uint8_t)(MJ_PEA_TAG_ELEM0 + idx);
                rb->elem_reads[idx]++;
                rb->elem_k[idx] = (int32_t)k;
                s->elem_seen_mask |= (uint8_t)(1u << idx);
                return 1;
            }
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt) {
        if (ins->nargs >= 1 && a[0] < k && s->tag[a[0]] == MJ_PEA_TAG_TOBJ) {
            int64_t off = (ins->nargs == 2 && a[1] < k && s->is_const[a[1]])
                ? s->cval[a[1]] : (ins->nargs == 1 ? ins->imm : -1);
            if (off == (int64_t)offsetof(PyTupleObject, ob_item)) {
                s->tag[k] = MJ_PEA_TAG_ITEMS;
                return 1;
            }
            return 0;
        }
        if (ins->field == _PyJIT_FIELD_Frame_slots && !s->retired &&
            s->loc_kind == MJ_PEA_LOC_FRAME &&
            (ins->imm < 0 || ins->imm == s->loc_idx)) {
            return 0;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 &&
        a[0] < k && s->tag[a[0]] == MJ_PEA_TAG_ITEMS) {
        if (ins->imm >= 0 && (ins->imm & 7) == 0 && (ins->imm >> 3) < ctx->n) {
            int idx = (int)(ins->imm >> 3);
            s->tag[k] = (uint8_t)(MJ_PEA_TAG_ELEM0 + idx);
            rb->elem_reads[idx]++;
            rb->elem_k[idx] = (int32_t)k;
            s->elem_seen_mask |= (uint8_t)(1u << idx);
            return 1;
        }
        return 0;
    }
    if ((ins->op == _PyJIT_OP_arith_Eq || ins->op == _PyJIT_OP_arith_Lt) &&
        ins->nargs == 2 && a[0] < k && a[1] < k &&
        s->is_const[a[0]] && s->is_const[a[1]]) {
        int res = (ins->op == _PyJIT_OP_arith_Eq)
            ? (s->cval[a[0]] == s->cval[a[1]])
            : (s->cval[a[0]] < s->cval[a[1]]);
        s->is_const[k] = 1;
        s->cval[k] = res;
        if (res) {
            s->tag[k] = MJ_PEA_TAG_TRUE;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
        if (a[0] < k && (s->tag[a[0]] == MJ_PEA_TAG_TRUE ||
                         (s->is_const[a[0]] && s->cval[a[0]] != 0))) {
            return 1;
        }
        if (!s->retired) {
            if (s->cleared) {
                return 0;
            }
            if (s->record_exits &&
                !mj_pea_add_exit(ctx, rb->bid, ins->snap, s->loc_kind, s->loc_idx)) {
                return 0;
            }
            rb->elem_guard_after |= s->elem_seen_mask;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1 && a[0] < k) {
        uint8_t vtg = s->tag[a[0]];
        if (mj_pea_tag_is_obj_ref(vtg)) {
            return 0;
        }
        if (vtg >= MJ_PEA_TAG_ELEM0 && vtg < MJ_PEA_TAG_ELEM0 + ctx->n) {
            rb->elem_dup_k[vtg - MJ_PEA_TAG_ELEM0] = (int32_t)k;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1 && a[0] < k) {
        if (s->tag[a[0]] == MJ_PEA_TAG_TWORD) {
            if (s->retired || (s->loc_kind == MJ_PEA_LOC_FRAME && !s->cleared)) {
                return 0;
            }
            s->retired = 1;
            rb->close_k = (int32_t)k;
            rb->close_tword_k = (int32_t)a[0];
            return 1;
        }
        if (mj_pea_tag_is_obj_ref(s->tag[a[0]])) {
            return 0;
        }
        if (!s->retired && s->loc_kind != MJ_PEA_LOC_TPL &&
            s->loc_idx < ctx->nfixed && !s->cleared &&
            ins->imm != _PyJIT_CLOSE_NODRAIN) {
            return 0;
        }
        if (ins->imm != _PyJIT_CLOSE_NODRAIN) {
            uint64_t lmask = (ctx->nfixed >= MJ_DOM_MAX_SLOTS)
                ? ~0ULL : ((1ULL << ctx->nfixed) - 1ULL);
            s->cslot_mask &= ~lmask;
        }
        return 1;
    }

    return mj_pea_check_other_ins(s, k);
}

static int
mj_pea_classify_block(MJPeaCtx *ctx, MJPeaBlk *rb, uint8_t *tag,
                      uint8_t *is_const, int64_t *cval, int record_exits)
{
    const MJBlock *b = &ctx->m->blocks[rb->bid];
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    memset(tag, 0, (size_t)nins);
    memset(is_const, 0, (size_t)nins);
    memset(cval, 0, (size_t)nins * sizeof(int64_t));

    MJPeaScanState st = {
        .ctx = ctx,
        .rb = rb,
        .ir = ir,
        .tag = tag,
        .is_const = is_const,
        .cval = cval,
        .record_exits = record_exits,
        .loc_kind = rb->in_loc_kind,
        .loc_idx = rb->in_loc_idx,
        .cleared = rb->in_cleared,
        .retired = 0,
        .elem_seen_mask = 0,
        .cslot_mask = rb->in_cslot_mask,
    };
    memcpy(st.cslot_val, rb->in_cslot_val, sizeof(st.cslot_val));

    for (uint32_t k = 0; k < rb->start_k && k < nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_trace_Const) {
            is_const[k] = 1;
            cval[k] = ir->ins[k].imm;
        }
    }
    for (uint32_t k = rb->start_k; k < nins; k++) {
        if (!mj_pea_step_ins(&st, k)) {
            return 0;
        }
    }
    for (uint32_t k = 0; k < nins; k++) {
        if (mj_pea_tag_is_obj_ref(tag[k]) && mj_ref_used_by_term(b, (_PyJitRef)k)) {
            return 0;
        }
    }
    rb->out_loc_kind = st.loc_kind;
    rb->out_loc_idx = st.loc_idx;
    rb->out_cleared = st.cleared;
    rb->retired = st.retired;

    if (!st.retired && record_exits) {
        if (b->term == MJ_TERM_JUMP) {
            int32_t s = b->succ[0];
            int need_clone = 0;
            if (!mj_pea_can_enter_block(ctx, s, &need_clone) ||
                !mj_pea_find_or_add_blk(ctx, (uint32_t)s, 0, st.loc_kind,
                                        st.loc_idx, st.cleared, st.cslot_mask,
                                        st.cslot_val)) {
                return 0;
            }
            if (need_clone) {
                ctx->clone_src_bid = s;
                ctx->clone_blk_idx = ctx->nblks - 1;
            }
        }
        else if (b->term == MJ_TERM_BRANCH) {
            _PyJitRef cond = b->u.branch.cond;
            if (cond < nins && is_const[cond]) {
                int32_t s = cval[cond] ? b->succ[0] : b->succ[1];
                int need_clone = 0;
                rb->const_branch_succ = s;
                if (!mj_pea_can_enter_block(ctx, s, &need_clone) ||
                    !mj_pea_find_or_add_blk(ctx, (uint32_t)s, 0, st.loc_kind,
                                            st.loc_idx, st.cleared, st.cslot_mask,
                                            st.cslot_val)) {
                    return 0;
                }
                if (need_clone) {
                    ctx->clone_src_bid = s;
                    ctx->clone_blk_idx = ctx->nblks - 1;
                }
            }
            else {
                for (int si = 0; si < 2; si++) {
                    int32_t s = b->succ[si];
                    int need_clone = 0;
                    if (!mj_pea_can_enter_block(ctx, s, &need_clone) ||
                        need_clone ||
                        !mj_pea_find_or_add_blk(ctx, (uint32_t)s, 0, st.loc_kind,
                                                st.loc_idx, st.cleared, st.cslot_mask,
                                                st.cslot_val)) {
                        return 0;
                    }
                }
            }
        }
        else {
            return 0;
        }
    }
    return 1;
}

static int
mj_pea_verify_region(MJPeaCtx *ctx)
{
    uint32_t nb = ctx->m->nblocks;
    /* Every block in region except init_bid (and the cloned tail block, if any)
     * must have ALL predecessors inside the region. */
    if (ctx->clone_blk_idx >= 0 && !ctx->blks[ctx->clone_blk_idx].retired) {
        return 0;
    }
    for (int i = 1; i < ctx->nblks; i++) {
        if (i == ctx->clone_blk_idx) {
            continue;
        }
        uint32_t bid = ctx->blks[i].bid;
        for (uint32_t pi = ctx->dt->pred_off[bid];
             pi < ctx->dt->pred_off[bid + 1]; pi++) {
            uint32_t p = ctx->dt->pred_edges[pi];
            int found = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                if (ctx->blks[j].bid == p) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                return 0;
            }
        }
    }
    /* If any exit needs cold materialization, verify we have room for
     * mat_t_slot (and a valid caller raise target on OOM). */
    if (ctx->nexits > 0) {
        if (ctx->m->max_tpl_slots + (uint32_t)ctx->n + 1 > MJ_EBB_MAX_TPL) {
            return 0;
        }
        /* For TPL_SLOT cold exits inside an inlined vframe, require err_bid to
         * be an empty EXIT_RAISE (so we don't raise without materializing). */
        for (int ei = 0; ei < ctx->nexits; ei++) {
            if (ctx->exits[ei].loc_kind == MJ_PEA_LOC_TPL &&
                (ctx->err_bid < 0 ||
                 ctx->m->blocks[ctx->err_bid].term != MJ_TERM_EXIT_RAISE ||
                 ctx->m->blocks[ctx->err_bid].ir->nins != 0)) {
                return 0;
            }
        }
    }
    /* If tuple lived in a tpl slot (vframe return), verify no block outside
     * our region loads that tpl slot or materializes it except via our cold
     * exits (which materialize it first). */
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL) {
        int16_t vt = ctx->init_loc_idx;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!ctx->dt->reach[bi]) {
                continue;
            }
            int in_reg = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                if (ctx->blks[j].bid == bi) {
                    in_reg = 1;
                    break;
                }
            }
            if (in_reg || bi == ctx->prod_bid) {
                continue;
            }
            const MJBlock *b = &ctx->m->blocks[bi];
            if (b->is_cold) {
                continue;
            }
            for (uint32_t k = 0; k < b->ir->nins; k++) {
                if (b->ir->ins[k].op == _PyJIT_OP_trace_TplLoad &&
                    b->ir->ins[k].imm == vt) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

static int
mj_pea_emit_cold_mat(MJPeaCtx *ctx, const uint16_t *elem_tpl,
                     uint16_t mat_t_slot)
{
    MJMethod *m = ctx->m;
    if (ctx->nexits == 0) {
        return 0;
    }
    /* Shared cold OOM cleanup block: close elem_tpl[0..n-1] -> raise_tgt. */
    int32_t raise_tgt = ctx->err_bid;
    if (raise_tgt < 0 || m->blocks[raise_tgt].term != MJ_TERM_EXIT_RAISE ||
        m->blocks[raise_tgt].ir->nins != 0) {
        raise_tgt = _PyMethodJit_NewBlock(m, -1, 1);
        if (raise_tgt < 0) {
            return -1;
        }
        m->blocks[raise_tgt].term = MJ_TERM_EXIT_RAISE;
        m->blocks[raise_tgt].u.exit_raise.word = ctx->raise_word;
        m->blocks[raise_tgt].u.exit_raise.entry = 0;
        m->blocks[raise_tgt].u.exit_raise.use_frame_ip = 0;
    }
    int32_t oom_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (oom_bid < 0) {
        return -1;
    }
    MJBlockEmit obe;
    _PyMethodJit_BeInit(&obe, m, oom_bid, 0, MJ_FRAME_LIVE, NULL);
    for (int i = 0; i < ctx->n; i++) {
        _PyJitRef ei = _PyMethodJit_BeLoadTpl(&obe, elem_tpl[i], _PyJIT_REP_WORD);
        _PyMethodJit_BeClose(&obe, ei);
    }
    m->blocks[oom_bid].term = MJ_TERM_JUMP;
    m->blocks[oom_bid].succ[0] = raise_tgt;
    if (m->failed) {
        return -1;
    }

    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaGuardExit *ge = &ctx->exits[ei];
        int32_t orig_tgt = m->blocks[ge->bid].guard_targets[ge->guard_idx];
        int32_t alloc_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (alloc_bid < 0 || init_bid < 0) {
            return -1;
        }
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, alloc_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef n_c = _PyMethodJit_BeConst(&abe, _PyJIT_REP_SIZE, (int64_t)ctx->n);
        MJBlock *ab = &m->blocks[alloc_bid];
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
        ab->u.cases.call_args[0] = n_c;
        ab->u.cases.call_nargs = 1;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.ncases = 2;
        ab->u.cases.payload_slot[0] = (int16_t)mat_t_slot;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;
        ab->succ[0] = init_bid;
        ab->succ[1] = oom_bid;

        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, init_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef tw = _PyMethodJit_BeLoadTpl(&ibe, mat_t_slot, _PyJIT_REP_WORD);
        _PyJitRef to = _PyMethodJit_BeEmitUnary(
            &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, tw);
        for (int i = 0; i < ctx->n; i++) {
            _PyJitRef ev = _PyMethodJit_BeLoadTpl(&ibe, elem_tpl[i], _PyJIT_REP_WORD);
            _PyJitRef ia[2] = {to, ev};
            _PyJitIns ii = {
                .op = _PyJIT_OP_obj_InitField,
                .rep = _PyJIT_REP_NONE,
                .nargs = 2,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_Tuple_items,
                .imm = (int64_t)i,
            };
            _PyMethodJit_BeEmit(&ibe, &ii, ia);
        }
        _PyJitIns ti = {
            .op = _PyJIT_OP_obj_TupleTrack,
            .rep = _PyJIT_REP_NONE,
            .nargs = 1,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_COUNT,
        };
        _PyMethodJit_BeEmit(&ibe, &ti, &to);
        if (ge->loc_kind == MJ_PEA_LOC_FRAME) {
            _PyMethodJit_BeStoreHome(&ibe, ge->loc_idx, tw);
        }
        else {
            _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)ge->loc_idx, tw);
        }
        m->blocks[init_bid].term = MJ_TERM_JUMP;
        m->blocks[init_bid].succ[0] = orig_tgt;
        if (m->failed) {
            return -1;
        }
        m->blocks[ge->bid].guard_targets[ge->guard_idx] = alloc_bid;
    }
    return 0;
}

static void
mj_pea_remap_term_refs(MJBlock *b, const _PyJitRef *map, uint32_t old_nins)
{
    _PyJitRef *refs[MJ_MAX_TERM_REFS];
    int n = mj_block_term_refs(b, refs);
    for (int i = 0; i < n; i++) {
        if (*refs[i] < old_nins) {
            *refs[i] = map[*refs[i]];
        }
    }
}

/* Hoist a body gate from src_bid to host_bid so diversion remains sound when
 * src_bid loses external entry or gets cloned. Clears stale winfo on old_gw. */
void
_PyMethodJit_HoistBodyGate(MJMethod *m, uint32_t src_bid, int32_t host_bid)
{
    if (host_bid < 0 || src_bid >= m->nblocks ||
        (uint32_t)host_bid >= m->nblocks || src_bid == (uint32_t)host_bid) {
        return;
    }
    MJBlock *sb = &m->blocks[src_bid];
    MJBlock *gh = &m->blocks[host_bid];
    if (!sb->has_body_gate || sb->py_word < 0 || gh->py_word < 0) {
        return;
    }
    uint32_t old_gw = (uint32_t)sb->py_word;
    uint32_t new_gw = (uint32_t)gh->py_word;
    sb->has_body_gate = 0;
    m->winfo[old_gw].has_body_gate = 0;
    gh->has_body_gate = 1;
    m->winfo[new_gw].has_body_gate = 1;
    m->winfo[new_gw].needs_gate = 1;
    m->winfo[new_gw].gate_word = new_gw;
    for (uint32_t u = 0; u < m->nwords; u++) {
        if (m->winfo[u].gate_word == old_gw) {
            m->winfo[u].gate_word = new_gw;
        }
    }
}

static int
mj_pea_replace_close_with_elem_closes(MJMethod *m, MJBlock *b, int32_t close_k,
                                      int n, const uint16_t *elem_tpl,
                                      uint8_t transferred_mask)
{
    uint8_t need_close = (uint8_t)(((1u << n) - 1u) & ~transferred_mask);
    if (need_close == 0) {
        mj_erase_ins(b->ir, (uint32_t)close_k);
        return 0;
    }
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return -1;
    }
    for (uint32_t k = 0; k < old_n; k++) {
        if ((int32_t)k == close_k) {
            for (int i = 0; i < n; i++) {
                if (!(need_close & (1u << i))) {
                    continue;
                }
                _PyJitIns ld = {
                    .op = _PyJIT_OP_trace_TplLoad,
                    .rep = _PyJIT_REP_WORD,
                    .nargs = 0,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_COUNT,
                    .imm = (int64_t)elem_tpl[i],
                };
                _PyJitRef er = _PyJitIR_Emit(nir, &ld, NULL);
                _PyJitIns cl = {
                    .op = _PyJIT_OP_own_Close,
                    .rep = _PyJIT_REP_NONE,
                    .nargs = 1,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .field = _PyJIT_FIELD_COUNT,
                    .imm = 0,
                };
                _PyJitIR_Emit(nir, &cl, &er);
            }
            map[k] = _PyJIT_NO_REF;
            continue;
        }
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns cp = *ins;
        if (cp.keeper < old_n) {
            cp.keeper = map[cp.keeper];
        }
        map[k] = _PyJitIR_Emit(nir, &cp, ins->nargs ? na : NULL);
    }
    if (nir->error) {
        return -1;
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps;
    nir->snaps_cap = old_ir->snaps_cap;
    nir->frames = old_ir->frames;
    nir->nframes = old_ir->nframes;
    nir->frames_cap = old_ir->frames_cap;
    b->ir = nir;
    mj_pea_remap_term_refs(b, map, old_n);
    return 0;
}

static int
mj_pea_commit_block(MJPeaCtx *ctx, MJPeaBlk *rb, const uint16_t *elem_tpl,
                    uint8_t transferred_mask)
{
    MJMethod *m = ctx->m;
    MJBlock *b = &m->blocks[rb->bid];
    _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    if (nins == 0) {
        return 0;
    }
    uint8_t *tag = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    uint8_t *is_const = _PyJitZone_Alloc(&m->zone, (size_t)nins);
    int64_t *cval = _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int64_t));
    if (tag == NULL || is_const == NULL || cval == NULL) {
        return -1;
    }
    if (!mj_pea_classify_block(ctx, rb, tag, is_const, cval, 0)) {
        return -1;
    }
    if (rb->bid != ctx->init_bid && b->py_word >= 0) {
        b->no_ext_entry = 1;
        _PyMethodJit_HoistBodyGate(m, rb->bid, ctx->gate_host_bid);
    }

    for (uint32_t k = rb->start_k; k < nins; k++) {
        _PyJitIns *ins = &ir->ins[k];
        if ((int32_t)k == rb->close_k) {
            continue;
        }
        if (tag[k] == MJ_PEA_TAG_TWORD) {
            /* Keep Const(0) if used by move_store_k (TPL->FRAME transition),
             * otherwise erase. */
            ins->op = _PyJIT_OP_trace_Const;
            ins->rep = _PyJIT_REP_WORD;
            ins->nargs = 0;
            ins->snap = _PyJIT_NO_SNAP;
            ins->field = _PyJIT_FIELD_COUNT;
            ins->imm = 0;
            continue;
        }
        if (tag[k] == MJ_PEA_TAG_TOBJ || tag[k] == MJ_PEA_TAG_ITEMS) {
            mj_erase_ins(ir, k);
            continue;
        }
        if (tag[k] >= MJ_PEA_TAG_ELEM0 &&
            tag[k] < MJ_PEA_TAG_ELEM0 + ctx->n) {
            int idx = (int)(tag[k] - MJ_PEA_TAG_ELEM0);
            *ins = (_PyJitIns){
                .op = _PyJIT_OP_trace_TplLoad,
                .rep = _PyJIT_REP_WORD,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)elem_tpl[idx],
            };
            continue;
        }
        if (tag[k] == MJ_PEA_TAG_TYPE) {
            *ins = (_PyJitIns){
                .op = _PyJIT_OP_trace_Const,
                .rep = _PyJIT_REP_PTR,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)(uintptr_t)&PyTuple_Type,
            };
            continue;
        }
        if (tag[k] == MJ_PEA_TAG_SIZE) {
            *ins = (_PyJitIns){
                .op = _PyJIT_OP_trace_Const,
                .rep = _PyJIT_REP_SIZE,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)ctx->n,
            };
            continue;
        }
        if (tag[k] == MJ_PEA_TAG_TRUE) {
            *ins = (_PyJitIns){
                .op = _PyJIT_OP_trace_Const,
                .rep = _PyJIT_REP_BOOL,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = 1,
            };
            continue;
        }
        if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
            _PyJitRef cond = _PyJitIR_Operands(ir, ins)[0];
            if (cond < k && (tag[cond] == MJ_PEA_TAG_TRUE ||
                             (is_const[cond] && cval[cond] != 0))) {
                mj_erase_ins(ir, k);
            }
            continue;
        }
        if ((int32_t)k == rb->clr_store_k) {
            mj_erase_ins(ir, k);
        }
    }

    if (rb->const_branch_succ >= 0 && b->term == MJ_TERM_BRANCH) {
        b->term = MJ_TERM_JUMP;
        b->succ[0] = rb->const_branch_succ;
        b->succ[1] = -1;
    }

    if (rb->retired) {
        for (int i = 0; i < ctx->n; i++) {
            if ((transferred_mask & (1u << i)) && rb->elem_dup_k[i] >= 0 &&
                rb->elem_k[i] >= 0) {
                mj_replace_ref(b, (_PyJitRef)rb->elem_dup_k[i],
                               (_PyJitRef)rb->elem_k[i]);
                mj_erase_ins(ir, (uint32_t)rb->elem_dup_k[i]);
            }
        }
        if (mj_pea_replace_close_with_elem_closes(
                m, b, rb->close_k, ctx->n, elem_tpl, transferred_mask) < 0) {
            return -1;
        }
    }
    return 0;
}

static int32_t
mj_pea_clone_block(MJMethod *m, uint32_t src_bid)
{
    int32_t dst_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (dst_bid < 0) {
        return -1;
    }
    const MJBlock *src = &m->blocks[src_bid];
    MJBlock *dst = &m->blocks[dst_bid];
    dst->no_ext_entry = 1;
    dst->term = src->term;
    dst->u = src->u;
    for (int i = 0; i < MJ_MAX_CASES; i++) {
        dst->succ[i] = src->succ[i];
    }
    for (uint16_t g = 0; g < src->nguards; g++) {
        if (_PyMethodJit_AddGuard(m, dst, src->guard_targets[g]) < 0) {
            return -1;
        }
    }
    const _PyJitIR *sir = src->ir;
    _PyJitIR *dir = dst->ir;
    for (uint32_t k = 0; k < sir->nins; k++) {
        const _PyJitIns *ins = &sir->ins[k];
        const _PyJitRef *sa = _PyJitIR_Operands(sir, ins);
        _PyJitIR_Emit(dir, ins, ins->nargs ? sa : NULL);
    }
    if (dir->error || m->failed) {
        return -1;
    }
    dir->snaps = sir->snaps;
    dir->nsnaps = sir->nsnaps;
    dir->snaps_cap = sir->snaps_cap;
    dir->frames = sir->frames;
    dir->nframes = sir->nframes;
    dir->frames_cap = sir->frames_cap;
    return dst_bid;
}

static int
mj_pea_commit(MJPeaCtx *ctx)
{
    MJMethod *m = ctx->m;
    uint16_t elem_tpl[MJ_PEA_MAX_ELEMS];
    for (int i = 0; i < ctx->n; i++) {
        elem_tpl[i] = (uint16_t)(m->max_tpl_slots++);
    }
    uint16_t mat_t_slot = 0;
    if (ctx->nexits > 0) {
        mat_t_slot = (uint16_t)(m->max_tpl_slots++);
    }

    /* Determine which elements can safely cancel own.Dup against tuple close:
     * single retiring block, read once across entire region, only used by
     * own.Dup with no intervening guard before own.Close(t). */
    uint8_t transferred_mask = 0;
    int nret = 0, ret_idx = -1;
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].retired) {
            nret++;
            ret_idx = i;
        }
    }
    if (nret == 1) {
        const MJPeaBlk *rb = &ctx->blks[ret_idx];
        const MJBlock *ret_b = &m->blocks[rb->bid];
        for (int ei = 0; ei < ctx->n; ei++) {
            uint32_t total_reads = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                total_reads += ctx->blks[j].elem_reads[ei];
            }
            if (total_reads == 1 && rb->elem_reads[ei] == 1 &&
                rb->elem_k[ei] >= 0 && rb->elem_dup_k[ei] >= 0 &&
                !(rb->elem_guard_after & (1u << ei)) &&
                _PyMethodJit_RefOnlyUsedBy(ret_b, (_PyJitRef)rb->elem_k[ei],
                                           (uint32_t)rb->elem_dup_k[ei])) {
                transferred_mask |= (uint8_t)(1u << ei);
            }
        }
    }

    /* 1. Rewrite producer P: drop obj.AllocTuple CASES -> JUMP(I). */
    MJBlock *P = &m->blocks[ctx->prod_bid];
    P->term = MJ_TERM_JUMP;
    P->succ[0] = (int32_t)ctx->init_bid;
    P->succ[1] = -1;

    /* 2. Rewrite init block I up to pub_k. */
    MJBlock *I = &m->blocks[ctx->init_bid];
    _PyJitIR *iir = I->ir;
    /* Replace tw_k with Const(0) so Store(dest_slot, tw_k) clears dest_slot. */
    iir->ins[ctx->tw_k] = (_PyJitIns){
        .op = _PyJIT_OP_trace_Const,
        .rep = _PyJIT_REP_WORD,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = 0,
    };
    mj_erase_ins(iir, (uint32_t)ctx->to_k);
    if (ctx->track_k >= 0) {
        mj_erase_ins(iir, (uint32_t)ctx->track_k);
    }
    if (ctx->dead_tpl_store_k >= 0) {
        mj_erase_ins(iir, (uint32_t)ctx->dead_tpl_store_k);
    }
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL) {
        mj_erase_ins(iir, (uint32_t)ctx->pub_k);
    }
    for (uint32_t k = 0; k < (uint32_t)ctx->pub_k; k++) {
        _PyJitIns *ins = &iir->ins[k];
        if (ins->op == _PyJIT_OP_obj_LoadField &&
            ins->field == _PyJIT_FIELD_Tuple_size && ins->nargs == 1 &&
            _PyJitIR_Operands(iir, ins)[0] == (_PyJitRef)ctx->to_k) {
            *ins = (_PyJitIns){
                .op = _PyJIT_OP_trace_Const,
                .rep = _PyJIT_REP_SIZE,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)ctx->n,
            };
        }
    }
    for (int i = 0; i < ctx->n; i++) {
        _PyJitIns *ins = &iir->ins[ctx->init_k[i]];
        _PyJitRef *a = &iir->operands[ins->args];
        _PyJitRef elem_r = a[1];
        a[0] = elem_r;
        ins->op = _PyJIT_OP_trace_TplStore;
        ins->rep = _PyJIT_REP_NONE;
        ins->nargs = 1;
        ins->own = _PyJIT_OWN_NONE;
        ins->keeper = _PyJIT_NO_REF;
        ins->snap = _PyJIT_NO_SNAP;
        ins->field = _PyJIT_FIELD_COUNT;
        ins->imm = (int64_t)elem_tpl[i];
    }

    /* 2b. If a post-call/external-entry retiring consumer block is cloned,
     * create the private hot clone, redirect region edges into it, and hoist
     * its body gate to gate_host_bid so diversion stays sound. */
    if (ctx->clone_blk_idx >= 0) {
        uint32_t src_bid = (uint32_t)ctx->clone_src_bid;
        int32_t clone_bid = mj_pea_clone_block(m, src_bid);
        if (clone_bid < 0) {
            return -1;
        }
        _PyMethodJit_HoistBodyGate(m, src_bid, ctx->gate_host_bid);
        for (int i = 0; i < ctx->nblks; i++) {
            if (i == ctx->clone_blk_idx) {
                continue;
            }
            MJBlock *pb = &m->blocks[ctx->blks[i].bid];
            for (int si = 0; si < MJ_MAX_CASES; si++) {
                if (pb->succ[si] == (int32_t)src_bid) {
                    pb->succ[si] = clone_bid;
                }
            }
            if (ctx->blks[i].const_branch_succ == (int32_t)src_bid) {
                ctx->blks[i].const_branch_succ = clone_bid;
            }
        }
        for (int ei = 0; ei < ctx->nexits; ei++) {
            if (ctx->exits[ei].bid == src_bid) {
                ctx->exits[ei].bid = (uint32_t)clone_bid;
            }
        }
        ctx->blks[ctx->clone_blk_idx].bid = (uint32_t)clone_bid;
    }

    /* 3. Rewrite all blocks in the dominated region. */
    for (int i = 0; i < ctx->nblks; i++) {
        if (mj_pea_commit_block(ctx, &ctx->blks[i], elem_tpl,
                                transferred_mask) < 0) {
            return -1;
        }
    }

    /* 4. Emit cold guard-miss materialization stubs. */
    if (mj_pea_emit_cold_mat(ctx, elem_tpl, mat_t_slot) < 0) {
        return -1;
    }
    m->pea_tuples_sunk++;
    return 1;
}

int
_PyMethodJit_SinkNonEscapingTuples(MJMethod *m, const MJDomTree *in_dt)
{
    if (m->code == NULL || m->nblocks < 2) {
        return 0;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    int any_sunk = 0;

    for (int round = 0; round < 16; round++) {
        int has_cand = 0;
        for (uint32_t bi = 0; bi < m->nblocks; bi++) {
            const MJBlock *b = &m->blocks[bi];
            if (!b->is_cold && b->term == MJ_TERM_CASES &&
                b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple) {
                has_cand = 1;
                break;
            }
        }
        if (!has_cand) {
            break;
        }

        MJDomTree local_dt;
        const MJDomTree *dt = (round == 0 && in_dt != NULL &&
                               in_dt->idom[in_dt->root] >= 0) ? in_dt : NULL;
        if (dt == NULL) {
            if (_PyMethodJit_DomBuild(m, &local_dt, 1) <= 0) {
                break;
            }
            dt = &local_dt;
        }

        uint32_t nb = m->nblocks;
        uint32_t *pred_count = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
        uint8_t *is_entry_blk = _PyJitZone_Alloc(&m->zone, (size_t)nb);
        if (pred_count == NULL || is_entry_blk == NULL) {
            return -1;
        }
        memset(pred_count, 0, (size_t)nb * sizeof(uint32_t));
        memset(is_entry_blk, 0, (size_t)nb);
        for (uint32_t w = 0; w < m->nwords; w++) {
            if (m->winfo[w].is_head && m->winfo[w].lowered &&
                m->winfo[w].entry_block >= 0 &&
                (uint32_t)m->winfo[w].entry_block < nb) {
                is_entry_blk[m->winfo[w].entry_block] = 1;
            }
        }
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (dt->reach[bi]) {
                pred_count[bi] = dt->pred_off[bi + 1] - dt->pred_off[bi];
            }
        }

        int sunk_this_round = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!dt->reach[bi]) {
                continue;
            }
            MJPeaCtx ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.m = m;
            ctx.dt = dt;
            ctx.nfixed = nfixed;
            ctx.pred_count = pred_count;
            ctx.is_entry_blk = is_entry_blk;
            ctx.moved_from_tpl = -1;

            if (!mj_pea_parse_init(&ctx, bi)) {
                continue;
            }
            if (!mj_pea_find_or_add_blk(&ctx, ctx.init_bid, (uint32_t)ctx.pub_k + 1,
                                        ctx.init_loc_kind, ctx.init_loc_idx, 0,
                                        ctx.init_cslot_mask, ctx.init_cslot_val)) {
                continue;
            }
            int ok = 1;
            for (int idx = 0; idx < ctx.nblks && ok; idx++) {
                const MJBlock *rb_blk = &m->blocks[ctx.blks[idx].bid];
                uint32_t nins = rb_blk->ir->nins;
                uint8_t tag_stack[256];
                uint8_t ic_stack[256];
                int64_t cv_stack[256];
                uint8_t *tag = nins <= 256 ? tag_stack : _PyJitZone_Alloc(&m->zone, nins);
                uint8_t *ic = nins <= 256 ? ic_stack : _PyJitZone_Alloc(&m->zone, nins);
                int64_t *cv = nins <= 256 ? cv_stack : _PyJitZone_Alloc(&m->zone, nins * sizeof(int64_t));
                if (tag == NULL || ic == NULL || cv == NULL) {
                    return -1;
                }
                if (!mj_pea_classify_block(&ctx, &ctx.blks[idx], tag, ic, cv, 1)) {
                    ok = 0;
                }
            }
            if (!ok || !mj_pea_verify_region(&ctx)) {
                continue;
            }
            int r = mj_pea_commit(&ctx);
            if (r < 0) {
                return -1;
            }
            if (r > 0) {
                any_sunk = 1;
                sunk_this_round = 1;
                /* Rebuild dominator tree and pred counts after CFG rewrite. */
                break;
            }
        }
        if (!sunk_this_round) {
            break;
        }
    }
    return any_sunk;
}

/* ---- Post-PEA inline lowering for escaping 2/3-tuple alloc & track ----- */

static void
mark_term_live_refs(const MJBlock *b, uint32_t limit, uint8_t *live)
{
    _PyJitRef *refs[MJ_MAX_TERM_REFS];
    int n = mj_block_term_refs((MJBlock *)b, refs);
    for (int i = 0; i < n; i++) {
        if (*refs[i] < limit) {
            live[*refs[i]] = 1;
        }
    }
}

static int
lower_post_pea_alloc_tuple(MJMethod *m, uint32_t bi)
{
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "post-PEA tuple alloc expects ob_refcnt at offset 0");
    static_assert(offsetof(PyObject, ob_flags) == 6,
                  "post-PEA tuple alloc expects ob_flags at offset 6");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt_full) == 8,
                  "post-PEA tuple alloc expects 8-byte ob_refcnt_full");
    MJBlock *b = &m->blocks[bi];
    if (b->is_cold || b->term != MJ_TERM_CASES ||
        b->u.cases.call_op != _PyJIT_OP_obj_AllocTuple ||
        b->u.cases.ncases != 2 || b->u.cases.call_nargs != 1 ||
        b->u.cases.drain_after || b->u.cases.payload_slot[0] < 0 ||
        b->nguards >= MJ_MAX_BLOCK_GUARDS - 8 ||
        b->ir->nins >= _PyJIT_MAX_INS - 32) {
        return 0;
    }
    _PyJitRef nref = b->u.cases.call_args[0];
    if (nref >= b->ir->nins || b->ir->ins[nref].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = b->ir->ins[nref].imm;
    if (n != 2 && n != 3) {
        return 0;
    }
    int32_t ok_bid = b->succ[0];
    int32_t err_bid = b->succ[1];
    int16_t ok_pslot = b->u.cases.payload_slot[0];
    int32_t py_word = b->py_word;

    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (slow_bid < 0) {
        return -1;
    }
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
    sb->u.cases.call_nargs = 1;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 0;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, n);
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, (int32_t)bi, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    const _PyJitIR *bir = m->blocks[bi].ir;
    for (uint32_t k = 0; k < bir->nins; k++) {
        if (bir->ins[k].op == _PyJIT_OP_trace_Thread) {
            be.thread = (_PyJitRef)k;
            break;
        }
    }
    size_t fl_off = offsetof(struct _Py_freelists, tuples) +
                    (size_t)(n - 1) * sizeof(struct _Py_freelist);
    _PyJitRef tup = be_emit_freelist_pop(&be, fl_off, slow_bid);
    if (tup == _PyJIT_NO_REF) {
        return -1;
    }
    int64_t rc_full = (int64_t)1 | ((int64_t)_Py_OBJ_HAVE_GC << 48);
    _PyMethodJit_BeStoreAtOff(
        &be, tup, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeStoreAtOff(
        &be, tup, (int64_t)offsetof(PyTupleObject, ob_hash),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, -1));
    _PyMethodJit_BeStoreTpl(&be, (uint16_t)ok_pslot, tup);
    MJBlock *nb = &m->blocks[bi];
    nb->term = MJ_TERM_JUMP;
    nb->succ[0] = ok_bid;
    nb->succ[1] = -1;
    return m->failed ? -1 : 1;
}

static int
mj_pea_split_close_ips(MJMethod *m, MJBlock *b, MJBlock *cont,
                       uint32_t k_track, uint32_t old_nins,
                       const _PyJitRef *map)
{
    if (b->nclose_ips == 0) {
        return 0;
    }
    uint16_t ncont_close = 0;
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        uint16_t idx = b->close_ips[ci].ins_idx;
        if (idx > (uint16_t)k_track && idx < old_nins &&
            map[idx] != _PyJIT_NO_REF) {
            ncont_close++;
        }
    }
    if (ncont_close > 0) {
        MJCloseIp *cc = _PyJitZone_Alloc(&m->zone,
                                         (size_t)ncont_close * sizeof(MJCloseIp));
        if (cc == NULL) {
            m->failed = 1;
            return -1;
        }
        cont->close_ips = cc;
        cont->close_ips_cap = ncont_close;
        cont->nclose_ips = 0;
    }
    uint16_t kept = 0;
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        uint16_t idx = b->close_ips[ci].ins_idx;
        if (idx < (uint16_t)k_track) {
            b->close_ips[kept++] = b->close_ips[ci];
        }
        else if (idx > (uint16_t)k_track && idx < old_nins &&
                 map[idx] != _PyJIT_NO_REF) {
            cont->close_ips[cont->nclose_ips++] = (MJCloseIp){
                .ins_idx = (uint16_t)map[idx],
                .py_word = b->close_ips[ci].py_word,
            };
        }
    }
    b->nclose_ips = kept;
    return 0;
}

static int
lower_post_pea_tuple_track(MJMethod *m, uint32_t bi)
{
    MJBlock *b = &m->blocks[bi];
    if (b->is_cold || b->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    _PyJitIR *ir = b->ir;
    uint32_t old_nins = ir->nins;
    int32_t k_track = -1;
    for (uint32_t k = 0; k < old_nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_obj_TupleTrack && ir->ins[k].nargs == 1 &&
            ir->ins[k].snap == _PyJIT_NO_SNAP) {
            k_track = (int32_t)k;
            break;
        }
    }
    if (k_track < 0) {
        return 0;
    }
    _PyJitRef tv = _PyJitIR_Operands(ir, &ir->ins[k_track])[0];
    if (tv >= (uint32_t)k_track) {
        return 0;
    }
    /* Match 2- and 3-tuples whose items were initialized in this block. */
    _PyJitRef item_ref[3] = {_PyJIT_NO_REF, _PyJIT_NO_REF, _PyJIT_NO_REF};
    uint32_t seen_mask = 0;
    for (uint32_t k = 0; k < (uint32_t)k_track; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_obj_InitField &&
            ins->field == _PyJIT_FIELD_Tuple_items && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] == tv) {
                if (ins->imm < 0 || ins->imm >= 3 ||
                    a[1] >= (uint32_t)k_track ||
                    ir->ins[a[1]].rep != _PyJIT_REP_WORD) {
                    return 0;
                }
                seen_mask |= (1u << (uint32_t)ins->imm);
                item_ref[ins->imm] = a[1];
            }
        }
    }
    int n = (seen_mask == 0x3u) ? 2 : (seen_mask == 0x7u) ? 3 : 0;
    if (n == 0) {
        return 0;
    }
    if ((uint32_t)k_track + 32 >= _PyJIT_MAX_INS) {
        return 0;
    }

    uint8_t live_stack[256];
    _PyJitRef map_stack[256];
    int16_t spill_stack[256];
    uint8_t *live = old_nins <= 256 ? live_stack
        : _PyJitZone_Alloc(&m->zone, old_nins);
    _PyJitRef *map = old_nins <= 256 ? map_stack
        : _PyJitZone_Alloc(&m->zone, old_nins * sizeof(_PyJitRef));
    int16_t *spill_slot = old_nins <= 256 ? spill_stack
        : _PyJitZone_Alloc(&m->zone, old_nins * sizeof(int16_t));
    if (live == NULL || map == NULL || spill_slot == NULL) {
        return -1;
    }
    memset(live, 0, old_nins);
    for (uint32_t k = (uint32_t)k_track + 1; k < old_nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < (uint32_t)k_track) {
                live[a[i]] = 1;
            }
        }
        if (ins->keeper != _PyJIT_NO_REF && ins->keeper < (uint32_t)k_track) {
            live[ins->keeper] = 1;
        }
    }
    mark_term_live_refs(b, (uint32_t)k_track, live);

    uint32_t nspills = 0;
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        spill_slot[r] = -1;
        if (!live[r] || _PyJitOp_IsBlockPrelude(ir->ins[r].op)) {
            continue;
        }
        uint8_t rep = ir->ins[r].rep;
        if (rep == _PyJIT_REP_F64 || rep == _PyJIT_REP_NONE ||
            rep == _PyJIT_REP_ANY) {
            return 0;
        }
        nspills++;
    }
    if (m->max_tpl_slots + nspills + 1 > MJ_EBB_MAX_TPL ||
        (uint32_t)k_track + nspills + 24 >= _PyJIT_MAX_INS) {
        return 0;
    }

    int32_t py_word = b->py_word;
    int32_t cont_bid = _PyMethodJit_NewBlock(m, py_word, 0);
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (cont_bid < 0 || slow_bid < 0) {
        return -1;
    }
    /* Re-fetch after _PyMethodJit_NewBlock (may realloc m->blocks). */
    b = &m->blocks[bi];
    ir = b->ir;
    MJBlock *cont = &m->blocks[cont_bid];
    cont->no_ext_entry = 1;

    uint16_t tv_slot = (uint16_t)(m->max_tpl_slots++);
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (!live[r] || _PyJitOp_IsBlockPrelude(ir->ins[r].op)) {
            continue;
        }
        spill_slot[r] = (int16_t)(m->max_tpl_slots++);
    }

    /* Populate cont_bid with rematerialized/reloaded live refs + suffix IR. */
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    for (uint32_t k = 0; k < old_nins; k++) {
        map[k] = _PyJIT_NO_REF;
    }
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (!live[r]) {
            continue;
        }
        const _PyJitIns *ri = &ir->ins[r];
        if (_PyJitOp_IsBlockPrelude(ri->op)) {
            map[r] = _PyJitIR_Emit(cont->ir, ri, NULL);
            if (map[r] == _PyJIT_NO_REF) {
                m->failed = 1;
                return -1;
            }
        }
        else {
            map[r] = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)spill_slot[r], ri->rep);
        }
    }
    for (uint32_t k = (uint32_t)k_track + 1; k < old_nins; k++) {
        _PyJitIns ci = ir->ins[k];
        const _PyJitRef *sa = _PyJitIR_Operands(ir, &ir->ins[k]);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ci.nargs; i++) {
            na[i] = sa[i] < old_nins ? map[sa[i]] : sa[i];
        }
        if (ci.keeper != _PyJIT_NO_REF && ci.keeper < old_nins) {
            ci.keeper = map[ci.keeper];
        }
        if (ci.snap != _PyJIT_NO_SNAP) {
            int ng = _PyMethodJit_AddGuard(m, cont, b->guard_targets[ci.snap]);
            if (ng < 0) {
                return -1;
            }
            ci.snap = (uint16_t)ng;
        }
        _PyJitRef nr = _PyJitIR_Emit(cont->ir, &ci, ci.nargs ? na : NULL);
        if (nr == _PyJIT_NO_REF) {
            m->failed = 1;
            return -1;
        }
        map[k] = nr;
    }
    cont->term = b->term;
    cont->u = b->u;
    for (int i = 0; i < MJ_MAX_CASES; i++) {
        cont->succ[i] = b->succ[i];
    }
    mj_pea_remap_term_refs(cont, map, old_nins);

    /* Build cold slow_bid: call obj.TupleTrack and jump to cont_bid. */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    _PyJitRef stv = _PyMethodJit_BeLoadTpl(&sbe, tv_slot, _PyJIT_REP_PTR);
    _PyJitRef sargs[1] = {stv};
    (void)_PyMethodJit_BeEmitOp(&sbe, _PyJIT_OP_obj_TupleTrack,
                                _PyJIT_REP_NONE, 0, 0, sargs, 1);
    m->blocks[slow_bid].term = MJ_TERM_JUMP;
    m->blocks[slow_bid].succ[0] = cont_bid;

    /* Compact prefix guards on b, truncate b->ir at k_track (leaving
     * ir->noperands untouched so prefix operand slices stay valid). */
    int32_t old_guards[MJ_MAX_BLOCK_GUARDS];
    uint16_t old_nguards = b->nguards;
    if (old_nguards > 0) {
        memcpy(old_guards, b->guard_targets, (size_t)old_nguards * sizeof(int32_t));
    }
    uint16_t new_nguards = 0;
    for (uint32_t k = 0; k < (uint32_t)k_track; k++) {
        if (ir->ins[k].snap != _PyJIT_NO_SNAP) {
            int32_t tgt = old_guards[ir->ins[k].snap];
            b->guard_targets[new_nguards] = tgt;
            ir->ins[k].snap = new_nguards++;
        }
    }
    b->nguards = new_nguards;
    ir->nsnaps = new_nguards;
    ir->nins = (uint32_t)k_track;
    if (mj_pea_split_close_ips(m, b, cont, (uint32_t)k_track, old_nins, map) < 0) {
        return -1;
    }

    /* Emit live spills, tv_slot spill, inline all-non-object checks, and
     * _Py_OBJ_NO_COUNTED_REFS store on the fast path of b. */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, (int32_t)bi, py_word >= 0 ? (uint32_t)py_word : 0,
                        MJ_FRAME_LIVE, NULL);
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (spill_slot[r] >= 0) {
            _PyMethodJit_BeStoreTpl(&be, (uint16_t)spill_slot[r], (_PyJitRef)r);
        }
    }
    _PyMethodJit_BeStoreTpl(&be, tv_slot, tv);
    _PyJitRef bfalse = _PyMethodJit_BeConst(&be, _PyJIT_REP_BOOL, 0);
    for (int k = 0; k < n; k++) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, item_ref[k]);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, is_obj, bfalse, slow_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef flags_val = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_I64, (int64_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_NO_COUNTED_REFS));
    _PyJitRef sa[2] = {tv, flags_val};
    (void)_PyMethodJit_BeEmitOp(
        &be, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
        (int64_t)offsetof(PyObject, ob_flags), sa, 2);
    MJBlock *nb = &m->blocks[bi];
    nb->term = MJ_TERM_JUMP;
    nb->succ[0] = cont_bid;
    nb->succ[1] = -1;
    return m->failed ? -1 : 1;
}

int
_PyMethodJit_LowerInlineTupleOps(MJMethod *m)
{
    if (!mj_can_inline_freelist_alloc() || m->nblocks == 0) {
        return 0;
    }
    int changed = 0;
    uint32_t limit = m->nblocks * 4 + 64;
    for (uint32_t bi = 0; bi < m->nblocks && bi < limit; bi++) {
        int r1 = lower_post_pea_alloc_tuple(m, bi);
        if (r1 < 0) {
            return -1;
        }
        if (r1 > 0) {
            changed = 1;
        }
        int r2 = lower_post_pea_tuple_track(m, bi);
        if (r2 < 0) {
            return -1;
        }
        if (r2 > 0) {
            changed = 1;
        }
    }
    return changed;
}

#endif  /* _PY_JIT_SUPPORTED */
