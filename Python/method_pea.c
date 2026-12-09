/* Partial Escape Analysis (PEA) temp-tuple sinking and post-PEA inline
 * 2/3-tuple allocation/tracking lowering (Python/method_pea.c). */

#include "Python.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit_ir.h"
#include "pycore_jit_pass.h"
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

/* When prod_bid is an internal block (py_word < 0) whose hot predecessors
 * include a hot guard target (e.g. dict.get/startswith/endswith miss block),
 * dt->idom[prod_bid] may jump to dt->root. Walk back 1..2 hops through
 * internal hot blocks (succs + hot guard sources) to find a unique dominating
 * py_word >= 0 gate host block. */
static int32_t
mj_pea_find_internal_gate_host(const MJMethod *m, uint32_t prod_bid)
{
    uint32_t nb = m->nblocks;
    uint32_t q[16];
    int qh = 0, qt = 0;
    q[qt++] = prod_bid;
    int32_t cand = -1;
    while (qh < qt) {
        uint32_t u = q[qh++];
        if (m->blocks[u].py_word >= 0) {
            if (cand < 0) {
                cand = (int32_t)u;
            }
            else if (cand != (int32_t)u) {
                return -1;
            }
            continue;
        }
        int found_pred = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            const MJBlock *pb = &m->blocks[bi];
            if (pb->is_cold) {
                continue;
            }
            int hits = 0;
            int nsucc = (pb->term == MJ_TERM_CASES)
                ? pb->u.cases.ncases : MJ_MAX_CASES;
            for (int si = 0; si < nsucc; si++) {
                if (pb->succ[si] == (int32_t)u) {
                    hits = 1;
                    break;
                }
            }
            for (uint16_t g = 0; !hits && g < pb->nguards; g++) {
                if (pb->guard_targets[g] == (int32_t)u) {
                    hits = 1;
                }
            }
            if (!hits) {
                continue;
            }
            found_pred = 1;
            int seen = 0;
            for (int i = 0; i < qt; i++) {
                if (q[i] == bi) {
                    seen = 1;
                    break;
                }
            }
            if (!seen) {
                if (qt >= 16) {
                    return -1;
                }
                q[qt++] = bi;
            }
        }
        if (!found_pred) {
            return -1;
        }
    }
    if (cand >= 0 && m->blocks[cand].py_word >= 0 &&
        !m->blocks[cand].is_cold && m->blocks[cand].has_body_gate) {
        return cand;
    }
    return -1;
}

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
    while (cur >= 0 && (uint32_t)cur < m->nblocks) {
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
    if (gate_host < 0 && m->blocks[prod_bid].py_word < 0) {
        gate_host = mj_pea_find_internal_gate_host(m, prod_bid);
        if (!have_rw && gate_host >= 0 && m->blocks[gate_host].py_word >= 0) {
            raise_word = (uint32_t)m->blocks[gate_host].py_word;
        }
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
    if (ctx->clone_src_bid < 0 && b->ir->nins <= 256 && b->py_word >= 0 &&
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
            if (ctx->m->blocks[p].is_cold && ctx->dt->is_cold_rejoin[bid]) {
                continue;
            }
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
    dir->frames = sir->frames;
    dir->nframes = sir->nframes;
    dir->frames_cap = sir->frames_cap;
    if (src->nclose_ips > 0) {
        MJCloseIp *cc = _PyJitZone_Alloc(
            &m->zone, (size_t)src->nclose_ips * sizeof(MJCloseIp));
        if (cc == NULL) {
            m->failed = 1;
            return -1;
        }
        memcpy(cc, src->close_ips, (size_t)src->nclose_ips * sizeof(MJCloseIp));
        dst->close_ips = cc;
        dst->close_ips_cap = src->nclose_ips;
        dst->nclose_ips = src->nclose_ips;
    }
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

/* ---- Stage 1b Phase 2: Shared helpers + PEA-2B (Fixed Lists) ----------- */

#define MJ_PEA_LIST_MAX_ELEMS  4
#define MJ_PEA_LIST_MAX_BLOCKS 16
#define MJ_PEA_INST_MAX_ATTRS  6
#define MJ_PEA_INST_MAX_BLOCKS 16

static void
mj_pea_remap_close_ips(MJBlock *b, const _PyJitRef *map, uint32_t old_n)
{
    if (b->nclose_ips == 0) {
        return;
    }
    uint16_t out = 0;
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        uint16_t idx = b->close_ips[ci].ins_idx;
        if (idx < old_n && map[idx] != _PyJIT_NO_REF) {
            b->close_ips[out] = b->close_ips[ci];
            b->close_ips[out].ins_idx = (uint16_t)map[idx];
            out++;
        }
    }
    b->nclose_ips = out;
}

static int
mj_pea_is_frame_header_load(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if ((ins->op != _PyJIT_OP_mem_Load8 && ins->op != _PyJIT_OP_mem_Load16 &&
         ins->op != _PyJIT_OP_mem_Load32 && ins->op != _PyJIT_OP_mem_Load64) ||
        ins->nargs != 1 || ins->imm < 0 ||
        ins->imm >= (int64_t)offsetof(_PyInterpreterFrame, slots)) {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
    return base < ir->nins && ir->ins[base].op == _PyJIT_OP_trace_Frame;
}

static int
mj_pea_cold_tgt_exits(const MJMethod *m, int32_t gt)
{
    for (int hop = 0; hop < 4; hop++) {
        if (gt < 0 || (uint32_t)gt >= m->nblocks) {
            return 0;
        }
        const MJBlock *gb = &m->blocks[gt];
        if (!gb->is_cold || gb->nguards != 0) {
            return 0;
        }
        switch (gb->term) {
            case MJ_TERM_EXIT_MISS:
            case MJ_TERM_EXIT_INTERPRET:
            case MJ_TERM_EXIT_RAISE:
            case MJ_TERM_EXIT_DISPATCH:
            case MJ_TERM_EXIT_REDIRECT:
            case MJ_TERM_MATERIALIZE:
                return 1;
            case MJ_TERM_JUMP:
                gt = gb->succ[0];
                break;
            default:
                return 0;
        }
    }
    return 0;
}

static int32_t
mj_pea_resolve_cold_exit_tgt(const MJMethod *m, int32_t gt)
{
    if (mj_pea_cold_tgt_exits(m, gt)) {
        return gt;
    }
    if (gt < 0 || (uint32_t)gt >= m->nblocks) {
        return -1;
    }
    const MJBlock *gb = &m->blocks[gt];
    /* Cold GlobalRead fallback block: pure dict lookup that guards to a single
     * MJ_TERM_EXIT_MISS block and jumps back on hit. Materializing and exiting
     * to that miss block re-executes the GlobalRead cleanly in interpreter. */
    if (!gb->is_cold || gb->term != MJ_TERM_JUMP || gb->nguards == 0) {
        return -1;
    }
    int32_t miss_bid = gb->guard_targets[0];
    if (miss_bid < 0 || (uint32_t)miss_bid >= m->nblocks ||
        !m->blocks[miss_bid].is_cold ||
        m->blocks[miss_bid].term != MJ_TERM_EXIT_MISS) {
        return -1;
    }
    for (uint16_t g = 1; g < gb->nguards; g++) {
        if (gb->guard_targets[g] != miss_bid) {
            return -1;
        }
    }
    return miss_bid;
}

static int
mj_pea_cold_rejoin_is_dead(const MJMethod *m, uint32_t bid,
                           const uint32_t *reg_bids, int nreg,
                           const int32_t *exit_tgts, int nexits)
{
    uint32_t nb = m->nblocks;
    uint32_t set[16];
    int nset = 0;

    for (uint32_t cb = 0; cb < nb; cb++) {
        const MJBlock *cold_b = &m->blocks[cb];
        if (!cold_b->is_cold) {
            continue;
        }
        int hits = 0;
        int nsucc = (cold_b->term == MJ_TERM_CASES)
            ? cold_b->u.cases.ncases : MJ_MAX_CASES;
        for (int si = 0; si < nsucc; si++) {
            if (cold_b->succ[si] == (int32_t)bid) {
                hits = 1;
                break;
            }
        }
        if (hits) {
            if (nset >= 16) {
                return 0;
            }
            set[nset++] = cb;
        }
    }
    for (int idx = 0; idx < nset; idx++) {
        int32_t cur = (int32_t)set[idx];
        for (int ei = 0; ei < nexits; ei++) {
            if (exit_tgts[ei] == cur) {
                return 0;
            }
        }
        for (uint32_t ob = 0; ob < nb; ob++) {
            int in_reg = 0;
            for (int j = 0; j < nreg; j++) {
                if (reg_bids[j] == ob) {
                    in_reg = 1;
                    break;
                }
            }
            if (in_reg) {
                continue;
            }
            int in_set = 0;
            for (int j = 0; j < nset; j++) {
                if (set[j] == ob) {
                    in_set = 1;
                    break;
                }
            }
            if (in_set) {
                continue;
            }
            const MJBlock *obb = &m->blocks[ob];
            int targets = 0;
            for (uint16_t g = 0; g < obb->nguards; g++) {
                if (obb->guard_targets[g] == cur) {
                    targets = 1;
                    break;
                }
            }
            int os = (obb->term == MJ_TERM_CASES)
                ? obb->u.cases.ncases : MJ_MAX_CASES;
            for (int si = 0; !targets && si < os; si++) {
                if (obb->succ[si] == cur) {
                    targets = 1;
                }
            }
            if (targets) {
                if (!obb->is_cold || nset >= 16) {
                    return 0;
                }
                set[nset++] = ob;
            }
        }
    }
    return 1;
}

static int
mj_pea_is_retire_only_block(const MJMethod *m, int32_t gt,
                            uint8_t loc_kind, int16_t loc_idx)
{
    if (gt < 0 || (uint32_t)gt >= m->nblocks) {
        return 0;
    }
    const MJBlock *gb = &m->blocks[gt];
    if (!gb->is_cold || gb->nguards != 0) {
        return 0;
    }
    if (gb->term != MJ_TERM_JUMP && gb->term != MJ_TERM_EXIT_DISPATCH) {
        return 0;
    }
    const _PyJitIR *gir = gb->ir;
    int saw_retire = 0;
    for (uint32_t k = 0; k < gir->nins; k++) {
        const _PyJitIns *ins = &gir->ins[k];
        if (ins->op == _PyJIT_OP_own_RetireFrame ||
            ins->op == _PyJIT_OP_own_RetireFixed) {
            saw_retire = 1;
            continue;
        }
        int sl = -1;
        if (loc_kind == MJ_PEA_LOC_FRAME &&
            mj_is_cur_frame_slot_load(gir, ins, &sl) && sl == loc_idx) {
            return 0;
        }
        if (loc_kind == MJ_PEA_LOC_TPL &&
            ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == loc_idx) {
            return 0;
        }
    }
    return saw_retire;
}

static void
mj_pea_find_gate_and_raise(const MJMethod *m, const MJDomTree *dt,
                           uint32_t prod_bid, int32_t err_bid,
                           int32_t *out_gate_host, uint32_t *out_raise_word)
{
    int32_t gate_host = -1;
    uint32_t raise_word = 0;
    int have_rw = 0;
    if (err_bid >= 0 && m->blocks[err_bid].term == MJ_TERM_EXIT_RAISE) {
        raise_word = m->blocks[err_bid].u.exit_raise.word;
        have_rw = 1;
    }
    int32_t cur = (int32_t)prod_bid;
    int32_t plh = (dt->loop_hdr != NULL) ? dt->loop_hdr[prod_bid] : -1;
    while (cur >= 0 && (uint32_t)cur < m->nblocks) {
        const MJBlock *cb = &m->blocks[cur];
        if (!have_rw && cb->py_word >= 0) {
            raise_word = (uint32_t)cb->py_word;
            have_rw = 1;
        }
        int32_t clh = (dt->loop_hdr != NULL) ? dt->loop_hdr[cur] : -1;
        if (gate_host < 0 && clh == plh &&
            cb->py_word >= 0 && !cb->is_cold &&
            (cb->has_body_gate || (uint32_t)cur == prod_bid)) {
            gate_host = cur;
        }
        if (gate_host >= 0 && have_rw) {
            break;
        }
        int32_t next = dt->idom[cur];
        if (next == cur) {
            break;
        }
        cur = next;
    }
    if (gate_host < 0 && m->blocks[prod_bid].py_word < 0) {
        gate_host = mj_pea_find_internal_gate_host(m, prod_bid);
        if (!have_rw && gate_host >= 0 && m->blocks[gate_host].py_word >= 0) {
            raise_word = (uint32_t)m->blocks[gate_host].py_word;
        }
    }
    *out_gate_host = gate_host;
    *out_raise_word = raise_word;
}

static int32_t
mj_pea_emit_close_only_stub(MJMethod *m, int n, uint8_t live_mask,
                            const uint16_t *tpl_slots, int32_t orig_tgt)
{
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, bid, 0, MJ_FRAME_LIVE, NULL);
    _PyJitRef zero_w = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0);
    for (int i = 0; i < n; i++) {
        if (!(live_mask & (1u << i))) {
            continue;
        }
        _PyJitRef v = _PyMethodJit_BeLoadTpl(&cbe, tpl_slots[i], _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&cbe, tpl_slots[i], zero_w);
        _PyMethodJit_BeCloseEx(&cbe, v, 1);
    }
    m->blocks[bid].term = MJ_TERM_JUMP;
    m->blocks[bid].succ[0] = orig_tgt;
    return m->failed ? -1 : bid;
}

static int
mj_pea_fold_pure_const(const _PyJitIR *ir, uint32_t k,
                       const uint8_t *is_const, const int64_t *cval,
                       int64_t *out)
{
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->nargs == 0 || ins->nargs > _PyJIT_MAX_ARGS ||
        !_PyJit_Ops[ins->op].pure || _PyJit_Ops[ins->op].ncases != 1 ||
        _PyJit_Ops[ins->op].nrequires != 0) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    uint64_t cv[_PyJIT_MAX_ARGS] = {0};
    for (int i = 0; i < ins->nargs; i++) {
        if (a[i] >= k || !is_const[a[i]]) {
            return 0;
        }
        cv[i] = (uint64_t)cval[a[i]];
    }
    return _PyJitFold_EvalPureOp(ins->op, cv, ins->nargs, out);
}

static int
mj_pea_find_close_next_word(const MJMethod *m, const MJBlock *b, uint32_t k,
                            uint32_t *out_next_w)
{
    uint32_t cw = UINT32_MAX;
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        if (b->close_ips[ci].ins_idx == (uint16_t)k) {
            cw = b->close_ips[ci].py_word;
            break;
        }
    }
    if (cw >= m->nwords) {
        return 0;
    }
    if (_PyIR_StaticTarget(m->words, cw) >= 0) {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[cw]);
    uint32_t nw = cw + wlen;
    if (wlen == 0 || nw >= m->nwords || !m->winfo[nw].is_head) {
        return 0;
    }
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        if (b->close_ips[ci].py_word == cw &&
            b->close_ips[ci].ins_idx > (uint16_t)k &&
            b->close_ips[ci].ins_idx < b->ir->nins &&
            b->ir->ins[b->close_ips[ci].ins_idx].op == _PyJIT_OP_own_Close) {
            *out_next_w = UINT32_MAX;
            return 1;
        }
    }
    *out_next_w = nw;
    return 1;
}

static int32_t
mj_pea_make_drain_interpret_block(MJMethod *m, uint32_t next_w)
{
    int32_t interp_bid = _PyMethodJit_GetInterpretBlock(m, next_w);
    int32_t drain_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (interp_bid < 0 || drain_bid < 0) {
        return -1;
    }
    MJBlockEmit dbe;
    _PyMethodJit_BeInit(&dbe, m, drain_bid, next_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef frame = _PyMethodJit_BeFrame(&dbe);
    _PyJitRef ip = _PyMethodJit_BeConst(
        &dbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[next_w]);
    _PyJitRef sa[2] = {frame, ip};
    _PyJitIns ip_st = {
        .op = _PyJIT_OP_obj_StoreField, .rep = _PyJIT_REP_NONE, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Frame_instr_ptr, .imm = -1,
    };
    _PyMethodJit_BeEmit(&dbe, &ip_st, sa);
    _PyJitRef ts = _PyMethodJit_BeThread(&dbe);
    _PyJitIns dr = {
        .op = _PyJIT_OP_frame_DrainFinalizers, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyMethodJit_BeEmit(&dbe, &dr, &ts);
    m->blocks[drain_bid].term = MJ_TERM_JUMP;
    m->blocks[drain_bid].succ[0] = interp_bid;
    return m->failed ? -1 : drain_bid;
}

static int
mj_pea_emit_drain_guard(_PyJitIR *nir, uint16_t snap)
{
    _PyJitIns ti = {
        .op = _PyJIT_OP_trace_Thread, .rep = _PyJIT_REP_PTR, .nargs = 0,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ts = _PyJitIR_Emit(nir, &ti, NULL);
    _PyJitIns ld = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_eval_breaker, .imm = -1,
    };
    _PyJitRef brk = _PyJitIR_Emit(nir, &ld, &ts);
    _PyJitIns mc = {
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64, .nargs = 0,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = (int64_t)_PY_FINALIZERS_PENDING_BIT,
    };
    _PyJitRef mask = _PyJitIR_Emit(nir, &mc, NULL);
    _PyJitRef aa[2] = {brk, mask};
    _PyJitIns ai = {
        .op = _PyJIT_OP_arith_And, .rep = _PyJIT_REP_I64, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef bits = _PyJitIR_Emit(nir, &ai, aa);
    _PyJitIns zc = {
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64, .nargs = 0,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    _PyJitRef z = _PyJitIR_Emit(nir, &zc, NULL);
    _PyJitRef ea[2] = {bits, z};
    _PyJitIns ei = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef eq = _PyJitIR_Emit(nir, &ei, ea);
    _PyJitIns gi = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF, .snap = snap,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitIR_Emit(nir, &gi, &eq);
    return nir->error ? -1 : 0;
}

static int
mj_pea_make_raise_tgt(MJMethod *m, int32_t err_bid, uint32_t raise_word,
                      int32_t *out_tgt)
{
    int32_t raise_tgt = err_bid;
    if (raise_tgt < 0 || m->blocks[raise_tgt].term != MJ_TERM_EXIT_RAISE ||
        m->blocks[raise_tgt].ir->nins != 0) {
        raise_tgt = _PyMethodJit_NewBlock(m, -1, 1);
        if (raise_tgt < 0) {
            return -1;
        }
        m->blocks[raise_tgt].term = MJ_TERM_EXIT_RAISE;
        m->blocks[raise_tgt].u.exit_raise.word = raise_word;
        m->blocks[raise_tgt].u.exit_raise.entry = 0;
        m->blocks[raise_tgt].u.exit_raise.use_frame_ip = 0;
    }
    *out_tgt = raise_tgt;
    return 0;
}

/* ---- PEA-2B: Non-Escaping Fixed Lists ---------------------------------- */

enum {
    MJ_PEAL_TAG_NONE = 0,
    MJ_PEAL_TAG_LWORD = 1,
    MJ_PEAL_TAG_LOBJ = 2,
    MJ_PEAL_TAG_LITEMS = 3,
    MJ_PEAL_TAG_LTYPE = 4,
    MJ_PEAL_TAG_LSIZE = 5,
    MJ_PEAL_TAG_TRUE = 6,
    MJ_PEAL_TAG_LOAD_E0 = 7,   /* + idx 0..3 */
    MJ_PEAL_TAG_STORE_E0 = 11, /* + idx 0..3 */
    MJ_PEAL_TAG_DEAD_SPILL = 15,
    MJ_PEAL_TAG_CLOSE_DEFER = 16,
    MJ_PEAL_TAG_CLOSE_GUARD = 17,
};

typedef struct {
    uint32_t bid;
    uint16_t guard_idx;
    int32_t exit_tgt;
    uint8_t loc_kind;
    int16_t loc_idx;
    uint8_t close_only;
} MJPeaListExit;

typedef struct {
    uint32_t bid;
    uint32_t start_k;
    uint8_t in_loc_kind;
    int16_t in_loc_idx;
    uint8_t in_cleared;
    uint8_t in_departed;
    uint64_t in_cslot_mask;
    int64_t in_cslot_val[MJ_DOM_MAX_SLOTS];

    uint8_t out_loc_kind;
    int16_t out_loc_idx;
    uint8_t out_cleared;
    uint8_t out_departed;
    uint8_t retired;
    uint8_t has_close_guard;
    int32_t close_k;
    int32_t clr_store_k;
    int32_t const_branch_succ;
} MJPeaListBlk;

typedef struct {
    MJMethod *m;
    const MJDomTree *dt;
    const uint32_t *pred_count;
    const uint8_t *is_entry_blk;

    uint32_t prod_bid;
    int32_t list_init_bid;
    uint32_t init_bid;
    int32_t err_bid;
    int32_t slow_bid;
    int32_t gc_bid;
    int16_t ok_pslot;
    int n;
    uint8_t is_inline_shape;

    int32_t slot_k;
    int32_t tpl_k;
    int32_t store_k[MJ_PEA_LIST_MAX_ELEMS];
    int32_t lw_k;
    int32_t pub_k;
    uint32_t raise_word;
    int32_t gate_host_bid;
    int32_t clone_src_bid;
    int clone_blk_idx;
    uint8_t init_loc_kind;
    int16_t init_loc_idx;
    uint64_t init_cslot_mask;
    int64_t init_cslot_val[MJ_DOM_MAX_SLOTS];

    uint64_t dead_spill_tpls;
    MJPeaListBlk blks[MJ_PEA_LIST_MAX_BLOCKS];
    int nblks;
    MJPeaListExit exits[MJ_MAX_GUARD_FIXUPS];
    int nexits;
} MJPeaListCtx;

static int
mj_pea_list_find_slot_stores(const _PyJitIR *ir, int32_t slot_k,
                             uint32_t end_k, int n, int32_t *store_k)
{
    for (int i = 0; i < MJ_PEA_LIST_MAX_ELEMS; i++) {
        store_k[i] = -1;
    }
    if (slot_k < 0 || (uint32_t)slot_k >= end_k ||
        ir->ins[slot_k].op != _PyJIT_OP_trace_Slot ||
        ir->ins[slot_k].imm != (int64_t)n * 8) {
        return 0;
    }
    int first_store = -1;
    for (uint32_t k = (uint32_t)slot_k + 1; k < end_k; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (first_store >= 0 && ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_mem_Store64 && ins->nargs == 2 &&
            a[0] == (_PyJitRef)slot_k) {
            if (ins->imm < 0 || (ins->imm % 8) != 0 ||
                ins->imm / 8 >= n || store_k[ins->imm / 8] >= 0 ||
                a[1] == (_PyJitRef)slot_k) {
                return 0;
            }
            if (first_store < 0) {
                first_store = (int)k;
            }
            store_k[ins->imm / 8] = (int32_t)k;
            continue;
        }
        for (int j = 0; j < ins->nargs; j++) {
            if (a[j] == (_PyJitRef)slot_k) {
                return 0;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        if (store_k[i] < 0) {
            return 0;
        }
    }
    return 1;
}

static int
mj_pea_list_validate_split_init(const MJPeaListCtx *ctx, uint32_t prod_bid,
                                int32_t list_init_bid, int32_t slow_bid,
                                int16_t ok_pslot, int32_t *out_empty_bid)
{
    const MJMethod *m = ctx->m;
    const MJBlock *P = &m->blocks[prod_bid];
    const MJBlock *LI = &m->blocks[list_init_bid];
    if (LI->nguards != 0 || ctx->is_entry_blk[list_init_bid]) {
        return 0;
    }
    int32_t empty_bid = -1;
    for (uint16_t g = 0; g < P->nguards; g++) {
        int32_t gt = P->guard_targets[g];
        if (gt < 0 || gt == slow_bid || !m->blocks[gt].is_cold) {
            continue;
        }
        const MJBlock *eb = &m->blocks[gt];
        if (eb->term == MJ_TERM_JUMP && eb->succ[0] == list_init_bid) {
            int guards_ok = 1;
            for (uint16_t eg = 0; eg < eb->nguards; eg++) {
                if (eb->guard_targets[eg] != slow_bid) {
                    guards_ok = 0;
                    break;
                }
            }
            if (guards_ok) {
                if (empty_bid >= 0 && empty_bid != gt) {
                    return 0;
                }
                empty_bid = gt;
            }
        }
    }
    for (uint32_t pi = ctx->dt->pred_off[list_init_bid];
         pi < ctx->dt->pred_off[list_init_bid + 1]; pi++) {
        uint32_t pr = ctx->dt->pred_edges[pi];
        if (pr != prod_bid && (empty_bid < 0 || (int32_t)pr != empty_bid)) {
            return 0;
        }
    }
    const _PyJitIR *lir = LI->ir;
    for (uint32_t k = 0; k < lir->nins; k++) {
        const _PyJitIns *ins = &lir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(lir, ins, &sl) ||
            ins->op == _PyJIT_OP_own_Close ||
            ins->op == _PyJIT_OP_own_Dup ||
            _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL ||
            (ins->op == _PyJIT_OP_trace_TplStore && ins->imm != ok_pslot)) {
            return 0;
        }
    }
    *out_empty_bid = empty_bid;
    return 1;
}

static int
mj_pea_list_parse_inline_prod(MJPeaListCtx *ctx, uint32_t prod_bid)
{
    MJMethod *m = ctx->m;
    const MJBlock *P = &m->blocks[prod_bid];
    if (P->is_cold) {
        return 0;
    }
    int32_t list_init_bid = (int32_t)prod_bid;
    int32_t ok_bid = -1;
    int32_t gc_bid = -1;
    if (P->term == MJ_TERM_BRANCH) {
        ok_bid = P->succ[0];
        gc_bid = P->succ[1];
    }
    else if (P->term == MJ_TERM_JUMP) {
        list_init_bid = P->succ[0];
        if (list_init_bid < 0 || (uint32_t)list_init_bid == prod_bid ||
            m->blocks[list_init_bid].is_cold ||
            m->blocks[list_init_bid].term != MJ_TERM_BRANCH) {
            return 0;
        }
        ok_bid = m->blocks[list_init_bid].succ[0];
        gc_bid = m->blocks[list_init_bid].succ[1];
    }
    else {
        return 0;
    }
    if (ok_bid < 0 || gc_bid < 0 || (uint32_t)ok_bid == prod_bid ||
        ok_bid == list_init_bid ||
        m->blocks[ok_bid].is_cold || !m->blocks[gc_bid].is_cold ||
        m->blocks[gc_bid].term != MJ_TERM_JUMP ||
        m->blocks[gc_bid].succ[0] != ok_bid ||
        ctx->is_entry_blk[ok_bid]) {
        return 0;
    }
    int32_t slow_bid = -1;
    for (uint16_t g = 0; g < P->nguards; g++) {
        int32_t gt = P->guard_targets[g];
        if (gt < 0 || !m->blocks[gt].is_cold) {
            continue;
        }
        const MJBlock *sb = &m->blocks[gt];
        if (sb->term == MJ_TERM_CASES &&
            sb->u.cases.call_op == _PyJIT_OP_obj_BuildList &&
            sb->u.cases.ncases == 2 && sb->u.cases.call_nargs == 2 &&
            !sb->u.cases.drain_after && sb->succ[0] == ok_bid) {
            slow_bid = gt;
            break;
        }
    }
    if (slow_bid < 0) {
        return 0;
    }
    const MJBlock *SB = &m->blocks[slow_bid];
    _PyJitRef sref = SB->u.cases.call_args[0];
    _PyJitRef nref = SB->u.cases.call_args[1];
    if (sref >= SB->ir->nins || nref >= SB->ir->nins ||
        SB->ir->ins[sref].op != _PyJIT_OP_trace_TplLoad ||
        SB->ir->ins[nref].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = SB->ir->ins[nref].imm;
    int16_t items_tpl = (int16_t)SB->ir->ins[sref].imm;
    int16_t ok_pslot = SB->u.cases.payload_slot[0];
    if (n < 1 || n > MJ_PEA_LIST_MAX_ELEMS || ok_pslot < 0 || ok_pslot >= 64) {
        return 0;
    }
    int32_t empty_bid = -1;
    if (list_init_bid != (int32_t)prod_bid &&
        !mj_pea_list_validate_split_init(ctx, prod_bid, list_init_bid,
                                         slow_bid, ok_pslot, &empty_bid)) {
        return 0;
    }
    /* Verify ok_bid has only preds in {list_init_bid, slow_bid, gc_bid}. */
    for (uint32_t pi = ctx->dt->pred_off[ok_bid];
         pi < ctx->dt->pred_off[ok_bid + 1]; pi++) {
        uint32_t pr = ctx->dt->pred_edges[pi];
        if ((int32_t)pr != list_init_bid && (int32_t)pr != slow_bid &&
            (int32_t)pr != gc_bid) {
            return 0;
        }
    }
    const _PyJitIR *pir = P->ir;
    int32_t tpl_k = -1, slot_k = -1;
    for (uint32_t k = 0; k < pir->nins; k++) {
        const _PyJitIns *ins = &pir->ins[k];
        if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
            ins->imm == items_tpl) {
            _PyJitRef sr = _PyJitIR_Operands(pir, ins)[0];
            if (sr < k && pir->ins[sr].op == _PyJIT_OP_trace_Slot &&
                pir->ins[sr].imm == n * 8) {
                tpl_k = (int32_t)k;
                slot_k = (int32_t)sr;
            }
        }
    }
    if (tpl_k < 0 ||
        !mj_pea_list_find_slot_stores(pir, slot_k, (uint32_t)tpl_k, (int)n,
                                      ctx->store_k)) {
        return 0;
    }
    /* Verify tail after tpl_k only pops embedded_lists and stores to ok_pslot. */
    int saw_ok_store = 0;
    for (uint32_t k = (uint32_t)tpl_k + 1; k < pir->nins; k++) {
        const _PyJitIns *ins = &pir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, ins, &sl) ||
            ins->op == _PyJIT_OP_own_Close ||
            ins->op == _PyJIT_OP_own_Dup ||
            _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL) {
            return 0;
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = P->guard_targets[ins->snap];
            if (gt != slow_bid && (empty_bid < 0 || gt != empty_bid)) {
                return 0;
            }
        }
        if (ins->op == _PyJIT_OP_trace_TplStore) {
            if (ins->imm != ok_pslot) {
                return 0;
            }
            saw_ok_store = 1;
        }
    }
    if (!saw_ok_store) {
        return 0;
    }
    ctx->prod_bid = prod_bid;
    ctx->list_init_bid = (list_init_bid != (int32_t)prod_bid) ? list_init_bid : -1;
    ctx->init_bid = (uint32_t)ok_bid;
    ctx->err_bid = SB->succ[1];
    ctx->slow_bid = slow_bid;
    ctx->gc_bid = gc_bid;
    ctx->ok_pslot = ok_pslot;
    ctx->n = (int)n;
    ctx->is_inline_shape = 1;
    ctx->slot_k = slot_k;
    ctx->tpl_k = tpl_k;
    return 1;
}

static int
mj_pea_list_parse_cases_prod(MJPeaListCtx *ctx, uint32_t prod_bid)
{
    MJMethod *m = ctx->m;
    const MJBlock *P = &m->blocks[prod_bid];
    if (P->is_cold || P->term != MJ_TERM_CASES ||
        P->u.cases.call_op != _PyJIT_OP_obj_BuildList ||
        P->u.cases.ncases != 2 || P->u.cases.call_nargs != 2 ||
        P->u.cases.drain_after) {
        return 0;
    }
    _PyJitRef sref = P->u.cases.call_args[0];
    _PyJitRef nref = P->u.cases.call_args[1];
    if (sref >= P->ir->nins || nref >= P->ir->nins ||
        P->ir->ins[nref].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = P->ir->ins[nref].imm;
    int32_t ok_bid = P->succ[0];
    int16_t ok_pslot = P->u.cases.payload_slot[0];
    if (n < 1 || n > MJ_PEA_LIST_MAX_ELEMS || ok_bid < 0 ||
        (uint32_t)ok_bid == prod_bid || m->blocks[ok_bid].is_cold ||
        ok_pslot < 0 || ok_pslot >= 64 ||
        ctx->pred_count[ok_bid] != 1 || ctx->is_entry_blk[ok_bid]) {
        return 0;
    }
    if (!mj_pea_list_find_slot_stores(P->ir, (int32_t)sref, P->ir->nins,
                                      (int)n, ctx->store_k)) {
        return 0;
    }
    ctx->prod_bid = prod_bid;
    ctx->list_init_bid = -1;
    ctx->init_bid = (uint32_t)ok_bid;
    ctx->err_bid = P->succ[1];
    ctx->slow_bid = -1;
    ctx->gc_bid = -1;
    ctx->ok_pslot = ok_pslot;
    ctx->n = (int)n;
    ctx->is_inline_shape = 0;
    ctx->slot_k = (int32_t)sref;
    ctx->tpl_k = -1;
    return 1;
}

static int
mj_pea_list_parse_init(MJPeaListCtx *ctx, uint32_t prod_bid)
{
    if (!mj_pea_list_parse_inline_prod(ctx, prod_bid) &&
        !mj_pea_list_parse_cases_prod(ctx, prod_bid)) {
        return 0;
    }
    MJMethod *m = ctx->m;
    if (m->max_tpl_slots + (uint32_t)ctx->n + 2 > MJ_EBB_MAX_TPL) {
        return 0;
    }
    const MJBlock *I = &m->blocks[ctx->init_bid];
    const _PyJitIR *ir = I->ir;
    int32_t lw_k = -1, pub_k = -1;
    uint8_t loc_kind = MJ_PEA_LOC_NONE;
    int16_t loc_idx = -1;
    uint64_t cslot_mask = 0;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
    memset(cslot_val, 0, sizeof(cslot_val));

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (pub_k >= 0) {
            break;
        }
        if (lw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == ctx->ok_pslot) {
            if (lw_k >= 0) {
                return 0;
            }
            lw_k = (int32_t)k;
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (lw_k >= 0 && a[1] == (_PyJitRef)lw_k) {
                if (sl >= MJ_DOM_MAX_SLOTS) {
                    return 0;
                }
                pub_k = (int32_t)k;
                loc_kind = MJ_PEA_LOC_FRAME;
                loc_idx = (int16_t)sl;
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
        else if (lw_k >= 0 && ins->op == _PyJIT_OP_trace_TplStore &&
                 ins->nargs == 1 && ins->imm >= 0 && ins->imm < 64 &&
                 a[0] == (_PyJitRef)lw_k) {
            pub_k = (int32_t)k;
            loc_kind = MJ_PEA_LOC_TPL;
            loc_idx = (int16_t)ins->imm;
            continue;
        }
        for (int j = 0; j < ins->nargs; j++) {
            if (lw_k >= 0 && a[j] == (_PyJitRef)lw_k) {
                return 0;
            }
        }
        if (_PyMethodJit_OpCanWriteFrameSlots(ins)) {
            cslot_mask = 0;
        }
    }
    if (lw_k < 0 || pub_k < 0) {
        return 0;
    }
    for (uint32_t k = (uint32_t)pub_k + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int j = 0; j < ins->nargs; j++) {
            if (a[j] == (_PyJitRef)lw_k) {
                return 0;
            }
        }
    }
    if (mj_ref_used_by_term(I, (_PyJitRef)lw_k)) {
        return 0;
    }
    ctx->lw_k = lw_k;
    ctx->pub_k = pub_k;
    ctx->init_loc_kind = loc_kind;
    ctx->init_loc_idx = loc_idx;
    ctx->init_cslot_mask = cslot_mask;
    memcpy(ctx->init_cslot_val, cslot_val, sizeof(cslot_val));
    ctx->clone_src_bid = -1;
    ctx->clone_blk_idx = -1;
    mj_pea_find_gate_and_raise(m, ctx->dt, prod_bid, ctx->err_bid,
                               &ctx->gate_host_bid, &ctx->raise_word);
    return 1;
}

static int
mj_pea_list_can_enter(MJPeaListCtx *ctx, int32_t bid, int *out_need_clone)
{
    *out_need_clone = 0;
    if (bid < 0 || (uint32_t)bid == ctx->init_bid ||
        (uint32_t)bid == ctx->prod_bid ||
        (ctx->list_init_bid >= 0 && bid == ctx->list_init_bid)) {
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
        !(b->py_word >= 0 && !b->no_ext_entry && ctx->dt->is_must_ext[bid])) {
        return 1;
    }
    if (ctx->clone_src_bid < 0 && b->ir->nins <= 256 && b->py_word >= 0 &&
        (!b->has_body_gate || ctx->gate_host_bid >= 0)) {
        *out_need_clone = 1;
        return 1;
    }
    return 0;
}

static int
mj_pea_list_add_blk(MJPeaListCtx *ctx, uint32_t bid, uint32_t start_k,
                    uint8_t loc_kind, int16_t loc_idx, uint8_t cleared,
                    uint8_t departed, uint64_t cslot_mask,
                    const int64_t *cslot_val)
{
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].bid == bid) {
            if (ctx->blks[i].in_loc_kind != loc_kind ||
                ctx->blks[i].in_loc_idx != loc_idx ||
                ctx->blks[i].in_cleared != cleared ||
                ctx->blks[i].in_departed != departed) {
                return 0;
            }
            uint64_t common = ctx->blks[i].in_cslot_mask & cslot_mask;
            for (uint64_t cm = common; cm; cm &= cm - 1) {
                int s = __builtin_ctzll(cm);
                if (ctx->blks[i].in_cslot_val[s] != cslot_val[s]) {
                    common &= ~(1ULL << s);
                }
            }
            ctx->blks[i].in_cslot_mask = common;
            return 1;
        }
    }
    if (ctx->nblks >= MJ_PEA_LIST_MAX_BLOCKS) {
        return 0;
    }
    MJPeaListBlk *rb = &ctx->blks[ctx->nblks++];
    memset(rb, 0, sizeof(*rb));
    rb->bid = bid;
    rb->start_k = start_k;
    rb->in_loc_kind = loc_kind;
    rb->in_loc_idx = loc_idx;
    rb->in_cleared = cleared;
    rb->in_departed = departed;
    rb->in_cslot_mask = cslot_mask;
    if (cslot_val != NULL) {
        memcpy(rb->in_cslot_val, cslot_val, sizeof(rb->in_cslot_val));
    }
    rb->close_k = -1;
    rb->clr_store_k = -1;
    rb->const_branch_succ = -1;
    return 1;
}

static inline int
mj_peal_is_obj_tag(uint8_t tg)
{
    return tg == MJ_PEAL_TAG_LWORD || tg == MJ_PEAL_TAG_LOBJ ||
           tg == MJ_PEAL_TAG_LITEMS;
}

static int
mj_pea_list_add_exit(MJPeaListCtx *ctx, uint32_t bid, uint16_t g,
                     int32_t exit_tgt, uint8_t loc_kind, int16_t loc_idx,
                     uint8_t close_only)
{
    for (int i = 0; i < ctx->nexits; i++) {
        if (ctx->exits[i].bid == bid && ctx->exits[i].guard_idx == g) {
            return 1;
        }
    }
    if (ctx->nexits >= MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    ctx->exits[ctx->nexits++] = (MJPeaListExit){
        .bid = bid,
        .guard_idx = g,
        .exit_tgt = exit_tgt,
        .loc_kind = loc_kind,
        .loc_idx = loc_idx,
        .close_only = close_only,
    };
    return 1;
}

typedef struct {
    MJPeaListCtx *ctx;
    MJPeaListBlk *rb;
    const MJBlock *b;
    const _PyJitIR *ir;
    uint8_t *tag;
    uint8_t *is_const;
    int64_t *cval;
    int record_exits;
    uint8_t loc_kind;
    int16_t loc_idx;
    uint8_t cleared;
    uint8_t departed;
    uint8_t retired;
    uint8_t has_close_guard;
    uint8_t cg_loc_kind;
    int16_t cg_loc_idx;
    uint64_t cslot_mask;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
} MJPeaListStep;

static int
mj_pea_list_step_field_or_mem(MJPeaListStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
    uint8_t *tag = st->tag;
    uint8_t *is_const = st->is_const;
    int64_t *cval = st->cval;

    if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs >= 1 &&
        a[0] < k && tag[a[0]] == MJ_PEAL_TAG_LOBJ) {
        if (ins->field == _PyJIT_FIELD_Object_type && ins->nargs == 1) {
            tag[k] = MJ_PEAL_TAG_LTYPE;
            is_const[k] = 1;
            cval[k] = (int64_t)(uintptr_t)&PyList_Type;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_List_size && ins->nargs == 1) {
            tag[k] = MJ_PEAL_TAG_LSIZE;
            is_const[k] = 1;
            cval[k] = (int64_t)st->ctx->n;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_List_items && ins->nargs == 1 &&
            ins->imm == -1) {
            tag[k] = MJ_PEAL_TAG_LITEMS;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_List_items && ins->nargs == 2 &&
            a[1] < k && is_const[a[1]] &&
            cval[a[1]] >= 0 && cval[a[1]] < st->ctx->n) {
            tag[k] = (uint8_t)(MJ_PEAL_TAG_LOAD_E0 + cval[a[1]]);
            return 1;
        }
        return -1;
    }
    if (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 && a[0] < k) {
        if (tag[a[0]] == MJ_PEAL_TAG_LITEMS &&
            ins->imm >= 0 && (ins->imm % 8) == 0 &&
            ins->imm / 8 < st->ctx->n) {
            tag[k] = (uint8_t)(MJ_PEAL_TAG_LOAD_E0 + (ins->imm / 8));
            return 1;
        }
        if (tag[a[0]] == MJ_PEAL_TAG_LOBJ &&
            ins->imm == (int64_t)offsetof(PyVarObject, ob_size)) {
            tag[k] = MJ_PEAL_TAG_LSIZE;
            is_const[k] = 1;
            cval[k] = (int64_t)st->ctx->n;
            return 1;
        }
        if (mj_peal_is_obj_tag(tag[a[0]])) {
            return -1;
        }
    }
    if (ins->op == _PyJIT_OP_obj_StoreField &&
        ins->field == _PyJIT_FIELD_List_items && ins->nargs == 3 &&
        a[0] < k && tag[a[0]] == MJ_PEAL_TAG_LOBJ &&
        a[1] < k && is_const[a[1]] &&
        cval[a[1]] >= 0 && cval[a[1]] < st->ctx->n) {
        if (a[2] < k && mj_peal_is_obj_tag(tag[a[2]])) {
            return -1;
        }
        tag[k] = (uint8_t)(MJ_PEAL_TAG_STORE_E0 + cval[a[1]]);
        return 1;
    }
    return 0;
}

static int
mj_pea_list_step_ins(MJPeaListStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
    uint8_t *tag = st->tag;
    uint8_t *is_const = st->is_const;
    int64_t *cval = st->cval;

    if (ins->op == _PyJIT_OP_trace_Const) {
        is_const[k] = 1;
        cval[k] = ins->imm;
        return 1;
    }
    if (st->retired) {
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < k && mj_peal_is_obj_tag(tag[a[i]])) {
                return 0;
            }
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
        st->departed = 1;
        return 1;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(st->ir, ins, &sl)) {
        if (st->loc_kind == MJ_PEA_LOC_FRAME && sl == st->loc_idx && !st->cleared) {
            tag[k] = MJ_PEAL_TAG_LWORD;
            return 1;
        }
        if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS && (st->cslot_mask & (1ULL << sl))) {
            is_const[k] = 1;
            cval[k] = st->cslot_val[sl];
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_TplLoad && st->loc_kind == MJ_PEA_LOC_TPL &&
        ins->imm == st->loc_idx && !st->cleared) {
        tag[k] = MJ_PEAL_TAG_LWORD;
        return 1;
    }
    if (mj_is_cur_frame_slot_store(st->ir, ins, &sl)) {
        _PyJitRef vr = a[1];
        if (vr < k && mj_peal_is_obj_tag(tag[vr])) {
            if (tag[vr] != MJ_PEAL_TAG_LWORD || sl >= MJ_DOM_MAX_SLOTS ||
                !st->cleared) {
                return 0;
            }
            st->loc_kind = MJ_PEA_LOC_FRAME;
            st->loc_idx = (int16_t)sl;
            st->cleared = 0;
            return 1;
        }
        if (st->loc_kind == MJ_PEA_LOC_FRAME && sl == st->loc_idx) {
            if (vr < k && is_const[vr] && cval[vr] == 0) {
                st->cleared = 1;
                st->rb->clr_store_k = (int32_t)k;
                return 1;
            }
            return 0;
        }
        if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS) {
            if (vr < k && is_const[vr]) {
                st->cslot_mask |= (1ULL << sl);
                st->cslot_val[sl] = cval[vr];
            }
            else {
                st->cslot_mask &= ~(1ULL << sl);
            }
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
        ins->imm >= 0 && ins->imm < 64) {
        _PyJitRef vr = a[0];
        if (vr < k && tag[vr] == MJ_PEAL_TAG_LOBJ) {
            if (st->loc_kind == MJ_PEA_LOC_TPL && ins->imm == st->loc_idx) {
                return 0;
            }
            /* Only allow dead spill if no guard or TplLoad(imm) follows in b. */
            for (uint32_t j = k + 1; j < st->ir->nins; j++) {
                const _PyJitIns *ji = &st->ir->ins[j];
                if (ji->snap != _PyJIT_NO_SNAP) {
                    return 0;
                }
                if (ji->op == _PyJIT_OP_trace_TplLoad && ji->imm == ins->imm) {
                    return 0;
                }
                if (ji->op == _PyJIT_OP_trace_TplStore && ji->imm == ins->imm) {
                    break;
                }
            }
            tag[k] = MJ_PEAL_TAG_DEAD_SPILL;
            st->ctx->dead_spill_tpls |= (1ULL << ins->imm);
            return 1;
        }
        if (vr < k && mj_peal_is_obj_tag(tag[vr])) {
            return 0;
        }
        if (st->loc_kind == MJ_PEA_LOC_TPL && ins->imm == st->loc_idx) {
            if (vr < k && is_const[vr] && cval[vr] == 0) {
                st->cleared = 1;
                st->rb->clr_store_k = (int32_t)k;
                return 1;
            }
            return 0;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_IsObject && ins->nargs == 1 &&
        a[0] < k && tag[a[0]] == MJ_PEAL_TAG_LWORD) {
        tag[k] = MJ_PEAL_TAG_TRUE;
        is_const[k] = 1;
        cval[k] = 1;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_AsObject && ins->nargs == 1 &&
        a[0] < k && tag[a[0]] == MJ_PEAL_TAG_LWORD) {
        tag[k] = MJ_PEAL_TAG_LOBJ;
        return 1;
    }
    int fmrc = mj_pea_list_step_field_or_mem(st, k);
    if (fmrc != 0) {
        return fmrc > 0 ? 1 : 0;
    }
    if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1 && a[0] < k) {
        if (tag[a[0]] == MJ_PEAL_TAG_LWORD) {
            if (!st->cleared && !st->departed) {
                return 0;
            }
            st->retired = 1;
            st->rb->close_k = (int32_t)k;
            return 1;
        }
        if (mj_peal_is_obj_tag(tag[a[0]])) {
            return 0;
        }
        if (ins->imm == _PyJIT_CLOSE_NODRAIN || st->departed) {
            return 1;
        }
        uint32_t nw = 0;
        if (st->cleared ||
            !mj_pea_find_close_next_word(st->ctx->m, st->b, k, &nw)) {
            return 0;
        }
        tag[k] = (nw == UINT32_MAX) ? MJ_PEAL_TAG_CLOSE_DEFER
                                    : MJ_PEAL_TAG_CLOSE_GUARD;
        if (nw != UINT32_MAX) {
            if (st->has_close_guard &&
                (st->cg_loc_kind != st->loc_kind || st->cg_loc_idx != st->loc_idx)) {
                return 0;
            }
            st->has_close_guard = 1;
            st->cg_loc_kind = st->loc_kind;
            st->cg_loc_idx = st->loc_idx;
            st->rb->has_close_guard = 1;
        }
        cval[k] = (int64_t)nw;
        return 1;
    }
    for (int i = 0; i < ins->nargs; i++) {
        if (a[i] < k && mj_peal_is_obj_tag(tag[a[i]])) {
            return 0;
        }
    }
    if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
        _PyJitRef cond = a[0];
        if (cond < k && (tag[cond] == MJ_PEAL_TAG_TRUE ||
                         (is_const[cond] && cval[cond] != 0))) {
            return 1;
        }
        if (ins->snap == _PyJIT_NO_SNAP || ins->snap >= st->b->nguards) {
            return 0;
        }
        int32_t gt = st->b->guard_targets[ins->snap];
        int retire_only = mj_pea_is_retire_only_block(
            st->ctx->m, gt, st->loc_kind, st->loc_idx);
        int32_t ext_tgt = gt;
        if (!retire_only) {
            ext_tgt = mj_pea_resolve_cold_exit_tgt(st->ctx->m, gt);
            if (st->departed || st->cleared || ext_tgt < 0) {
                return 0;
            }
        }
        if (st->record_exits &&
            !mj_pea_list_add_exit(st->ctx, st->rb->bid, ins->snap, ext_tgt,
                                  st->loc_kind, st->loc_idx,
                                  (uint8_t)retire_only)) {
            return 0;
        }
        return 1;
    }
    if (ins->snap != _PyJIT_NO_SNAP) {
        if (ins->snap >= st->b->nguards) {
            return 0;
        }
        int32_t gt = st->b->guard_targets[ins->snap];
        int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(st->ctx->m, gt);
        if (st->departed || st->cleared || ext_tgt < 0) {
            return 0;
        }
        if (st->record_exits &&
            !mj_pea_list_add_exit(st->ctx, st->rb->bid, ins->snap, ext_tgt,
                                  st->loc_kind, st->loc_idx, 0)) {
            return 0;
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->reentry >= _PyJIT_REENTRY_FRAME ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_allocates |
                          _PyJIT_EFFECT_raises)) != 0 ||
        (!mj_pea_is_frame_header_load(st->ir, ins) &&
         _PyMethodJit_InsCanObserveFrameSlots(st->ir, ins))) {
        return 0;
    }
    int64_t folded = 0;
    if (mj_pea_fold_pure_const(st->ir, k, is_const, cval, &folded)) {
        is_const[k] = 1;
        cval[k] = folded;
    }
    if (_PyMethodJit_OpCanWriteFrameSlots(ins)) {
        st->cslot_mask = 0;
    }
    return 1;
}

static int
mj_pea_list_classify_block(MJPeaListCtx *ctx, MJPeaListBlk *rb,
                           uint8_t *tag, uint8_t *is_const, int64_t *cval,
                           int record_exits)
{
    const MJBlock *b = &ctx->m->blocks[rb->bid];
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    memset(tag, 0, nins);
    memset(is_const, 0, nins);
    memset(cval, 0, nins * sizeof(int64_t));
    for (uint32_t k = 0; k < rb->start_k && k < nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_trace_Const) {
            is_const[k] = 1;
            cval[k] = ir->ins[k].imm;
        }
    }
    MJPeaListStep st = {
        .ctx = ctx, .rb = rb, .b = b, .ir = ir,
        .tag = tag, .is_const = is_const, .cval = cval,
        .record_exits = record_exits,
        .loc_kind = rb->in_loc_kind, .loc_idx = rb->in_loc_idx,
        .cleared = rb->in_cleared, .departed = rb->in_departed,
        .retired = 0, .cslot_mask = rb->in_cslot_mask,
    };
    memcpy(st.cslot_val, rb->in_cslot_val, sizeof(st.cslot_val));

    for (uint32_t k = rb->start_k; k < nins; k++) {
        if (!mj_pea_list_step_ins(&st, k)) {
            return 0;
        }
    }
    for (uint32_t k = 0; k < nins; k++) {
        if (mj_peal_is_obj_tag(tag[k]) && mj_ref_used_by_term(b, (_PyJitRef)k)) {
            return 0;
        }
    }
    rb->out_loc_kind = st.loc_kind;
    rb->out_loc_idx = st.loc_idx;
    rb->out_cleared = st.cleared;
    rb->out_departed = st.departed;
    rb->retired = st.retired;
    if (st.has_close_guard &&
        (st.cg_loc_kind != rb->out_loc_kind ||
         st.cg_loc_idx != rb->out_loc_idx)) {
        return 0;
    }

    if (!st.retired && record_exits) {
        if (b->term == MJ_TERM_JUMP) {
            int32_t s = b->succ[0];
            int need_clone = 0;
            if (!mj_pea_list_can_enter(ctx, s, &need_clone) ||
                !mj_pea_list_add_blk(ctx, (uint32_t)s, 0, st.loc_kind,
                                     st.loc_idx, st.cleared, st.departed,
                                     st.cslot_mask, st.cslot_val)) {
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
                if (!mj_pea_list_can_enter(ctx, s, &need_clone) ||
                    !mj_pea_list_add_blk(ctx, (uint32_t)s, 0, st.loc_kind,
                                         st.loc_idx, st.cleared, st.departed,
                                         st.cslot_mask, st.cslot_val)) {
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
                    if (!mj_pea_list_can_enter(ctx, s, &need_clone) ||
                        need_clone ||
                        !mj_pea_list_add_blk(ctx, (uint32_t)s, 0, st.loc_kind,
                                             st.loc_idx, st.cleared, st.departed,
                                             st.cslot_mask, st.cslot_val)) {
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
mj_pea_list_verify_region(MJPeaListCtx *ctx)
{
    uint32_t nb = ctx->m->nblocks;
    if (ctx->clone_blk_idx >= 0 && !ctx->blks[ctx->clone_blk_idx].retired) {
        return 0;
    }
    uint32_t reg_bids[MJ_PEA_LIST_MAX_BLOCKS];
    for (int i = 0; i < ctx->nblks; i++) {
        reg_bids[i] = ctx->blks[i].bid;
    }
    int32_t exit_tgts[MJ_MAX_GUARD_FIXUPS];
    for (int ei = 0; ei < ctx->nexits; ei++) {
        exit_tgts[ei] = ctx->exits[ei].exit_tgt;
    }
    for (int i = 1; i < ctx->nblks; i++) {
        if (i == ctx->clone_blk_idx) {
            continue;
        }
        uint32_t bid = ctx->blks[i].bid;
        /* If bid is a cold-rejoin (e.g. after inlined len(lst)), verify every
         * cold predecessor is only reachable from elided guards inside our region. */
        if (ctx->dt->is_cold_rejoin[bid] &&
            !mj_pea_cold_rejoin_is_dead(ctx->m, bid, reg_bids, ctx->nblks,
                                        exit_tgts, ctx->nexits)) {
            return 0;
        }
        for (uint32_t pi = ctx->dt->pred_off[bid];
             pi < ctx->dt->pred_off[bid + 1]; pi++) {
            uint32_t p = ctx->dt->pred_edges[pi];
            if (ctx->m->blocks[p].is_cold && ctx->dt->is_cold_rejoin[bid]) {
                continue;
            }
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
    /* Verify dead spilled LOBJ tpl slots are not read at entry of any
     * non-producer hot block in or immediately after the region. */
    if (ctx->dead_spill_tpls != 0) {
        for (int i = 1; i < ctx->nblks; i++) {
            const _PyJitIR *bir = ctx->m->blocks[ctx->blks[i].bid].ir;
            uint64_t killed = 0;
            for (uint32_t k = 0; k < bir->nins; k++) {
                const _PyJitIns *ins = &bir->ins[k];
                if (ins->op == _PyJIT_OP_trace_TplStore &&
                    ins->imm >= 0 && ins->imm < 64) {
                    killed |= (1ULL << ins->imm);
                }
                else if (ins->op == _PyJIT_OP_trace_TplLoad &&
                         ins->imm >= 0 && ins->imm < 64 &&
                         ((ctx->dead_spill_tpls & ~killed) & (1ULL << ins->imm))) {
                    return 0;
                }
            }
        }
    }
    if (ctx->nexits > 0) {
        if (ctx->m->max_tpl_slots + (uint32_t)ctx->n + 2 > MJ_EBB_MAX_TPL) {
            return 0;
        }
        for (int ei = 0; ei < ctx->nexits; ei++) {
            if (!ctx->exits[ei].close_only &&
                ctx->exits[ei].loc_kind == MJ_PEA_LOC_TPL &&
                (ctx->err_bid < 0 ||
                 ctx->m->blocks[ctx->err_bid].term != MJ_TERM_EXIT_RAISE ||
                 ctx->m->blocks[ctx->err_bid].ir->nins != 0)) {
                return 0;
            }
        }
    }
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL) {
        int16_t vt = ctx->init_loc_idx;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!ctx->dt->reach[bi] || bi == ctx->prod_bid ||
                (ctx->list_init_bid >= 0 && (int32_t)bi == ctx->list_init_bid)) {
                continue;
            }
            int in_reg = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                if (ctx->blks[j].bid == bi) {
                    in_reg = 1;
                    break;
                }
            }
            if (in_reg || ctx->m->blocks[bi].is_cold) {
                continue;
            }
            const _PyJitIR *bir = ctx->m->blocks[bi].ir;
            for (uint32_t k = 0; k < bir->nins; k++) {
                if (bir->ins[k].op == _PyJIT_OP_trace_TplLoad &&
                    bir->ins[k].imm == vt) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

static int
mj_pea_list_rebuild_block(MJPeaListCtx *ctx, MJPeaListBlk *rb,
                          const uint16_t *elem_tpl)
{
    MJMethod *m = ctx->m;
    MJBlock *b = &m->blocks[rb->bid];
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (old_n == 0) {
        return 0;
    }
    uint8_t *tag = _PyJitZone_Alloc(&m->zone, (size_t)old_n);
    uint8_t *is_const = _PyJitZone_Alloc(&m->zone, (size_t)old_n);
    int64_t *cval = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int64_t));
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    if (tag == NULL || is_const == NULL || cval == NULL ||
        map == NULL || nir == NULL) {
        return -1;
    }
    if (!mj_pea_list_classify_block(ctx, rb, tag, is_const, cval, 0)) {
        return -1;
    }
    if (rb->bid != ctx->init_bid && b->py_word >= 0) {
        b->no_ext_entry = 1;
        _PyMethodJit_HoistBodyGate(m, rb->bid, ctx->gate_host_bid);
    }

    for (uint32_t k = 0; k < old_n; k++) {
        map[k] = _PyJIT_NO_REF;
        const _PyJitIns *ins = &old_ir->ins[k];
        if (k < rb->start_k) {
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef na[_PyJIT_MAX_ARGS];
            for (int i = 0; i < ins->nargs; i++) {
                na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
            }
            _PyJitIns cp = *ins;
            if (cp.keeper < old_n) cp.keeper = map[cp.keeper];
            map[k] = _PyJitIR_Emit(nir, &cp, ins->nargs ? na : NULL);
            continue;
        }
        if ((int32_t)k == rb->close_k) {
            int64_t cimm = ins->imm;
            _PyJitIns zc = {
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
            };
            _PyJitRef zr = _PyJitIR_Emit(nir, &zc, NULL);
            for (int i = 0; i < ctx->n; i++) {
                _PyJitIns ld = {
                    .op = _PyJIT_OP_trace_TplLoad, .rep = _PyJIT_REP_WORD,
                    .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = (int64_t)elem_tpl[i],
                };
                _PyJitRef er = _PyJitIR_Emit(nir, &ld, NULL);
                _PyJitIns st0 = {
                    .op = _PyJIT_OP_trace_TplStore, .rep = _PyJIT_REP_NONE,
                    .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = (int64_t)elem_tpl[i],
                };
                _PyJitIR_Emit(nir, &st0, &zr);
                _PyJitIns cl = {
                    .op = _PyJIT_OP_own_Close, .rep = _PyJIT_REP_NONE,
                    .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = cimm,
                };
                _PyJitIR_Emit(nir, &cl, &er);
            }
            continue;
        }
        if ((int32_t)k == rb->clr_store_k ||
            tag[k] == MJ_PEAL_TAG_LOBJ || tag[k] == MJ_PEAL_TAG_LITEMS ||
            tag[k] == MJ_PEAL_TAG_DEAD_SPILL) {
            continue;
        }
        if (tag[k] == MJ_PEAL_TAG_LWORD) {
            _PyJitIns zc = {
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
            };
            map[k] = _PyJitIR_Emit(nir, &zc, NULL);
            continue;
        }
        if (tag[k] == MJ_PEAL_TAG_LTYPE || tag[k] == MJ_PEAL_TAG_LSIZE ||
            tag[k] == MJ_PEAL_TAG_TRUE) {
            uint8_t rep = (tag[k] == MJ_PEAL_TAG_LTYPE) ? _PyJIT_REP_PTR :
                          (tag[k] == MJ_PEAL_TAG_LSIZE) ? _PyJIT_REP_SIZE :
                                                          _PyJIT_REP_BOOL;
            _PyJitIns cc = {
                .op = _PyJIT_OP_trace_Const, .rep = rep,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = cval[k],
            };
            map[k] = _PyJitIR_Emit(nir, &cc, NULL);
            continue;
        }
        if (tag[k] >= MJ_PEAL_TAG_LOAD_E0 &&
            tag[k] < MJ_PEAL_TAG_LOAD_E0 + MJ_PEA_LIST_MAX_ELEMS) {
            int ei = (int)(tag[k] - MJ_PEAL_TAG_LOAD_E0);
            _PyJitIns ld = {
                .op = _PyJIT_OP_trace_TplLoad, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)elem_tpl[ei],
            };
            map[k] = _PyJitIR_Emit(nir, &ld, NULL);
            continue;
        }
        if (tag[k] >= MJ_PEAL_TAG_STORE_E0 &&
            tag[k] < MJ_PEAL_TAG_STORE_E0 + MJ_PEA_LIST_MAX_ELEMS) {
            int ei = (int)(tag[k] - MJ_PEAL_TAG_STORE_E0);
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef nv = (oa[2] < old_n) ? map[oa[2]] : oa[2];
            _PyJitIns ld = {
                .op = _PyJIT_OP_trace_TplLoad, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)elem_tpl[ei],
            };
            map[k] = _PyJitIR_Emit(nir, &ld, NULL);
            _PyJitIns st = {
                .op = _PyJIT_OP_trace_TplStore, .rep = _PyJIT_REP_NONE,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)elem_tpl[ei],
            };
            _PyJitIR_Emit(nir, &st, &nv);
            continue;
        }
        if (tag[k] == MJ_PEAL_TAG_CLOSE_DEFER ||
            tag[k] == MJ_PEAL_TAG_CLOSE_GUARD) {
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef nv = (oa[0] < old_n) ? map[oa[0]] : oa[0];
            _PyJitIns cp = *ins;
            cp.imm = _PyJIT_CLOSE_NODRAIN;
            if (cp.keeper < old_n) cp.keeper = map[cp.keeper];
            map[k] = _PyJitIR_Emit(nir, &cp, &nv);
            if (tag[k] == MJ_PEAL_TAG_CLOSE_GUARD) {
                int32_t dbid = mj_pea_make_drain_interpret_block(
                    m, (uint32_t)cval[k]);
                if (dbid < 0) return -1;
                b = &m->blocks[rb->bid];
                int ng = _PyMethodJit_AddGuard(m, b, dbid);
                if (ng < 0) return -1;
                if (!mj_pea_list_add_exit(ctx, rb->bid, (uint16_t)ng, dbid,
                                          rb->out_loc_kind, rb->out_loc_idx, 0) ||
                    mj_pea_emit_drain_guard(nir, (uint16_t)ng) < 0) {
                    return -1;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
            _PyJitRef cond = _PyJitIR_Operands(old_ir, ins)[0];
            if (cond < k && (tag[cond] == MJ_PEAL_TAG_TRUE ||
                             (is_const[cond] && cval[cond] != 0))) {
                continue;
            }
        }
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns cp = *ins;
        if (cp.keeper < old_n) cp.keeper = map[cp.keeper];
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
    mj_pea_remap_close_ips(b, map, old_n);
    if (rb->const_branch_succ >= 0 && b->term == MJ_TERM_BRANCH) {
        b->term = MJ_TERM_JUMP;
        b->succ[0] = rb->const_branch_succ;
        b->succ[1] = -1;
    }
    return 0;
}

static int
mj_pea_list_emit_cold_mat(MJPeaListCtx *ctx, const uint16_t *elem_tpl,
                          uint16_t mat_slot)
{
    MJMethod *m = ctx->m;
    if (ctx->nexits == 0) {
        return 0;
    }
    int32_t raise_tgt = -1;
    uint8_t all_mask = (uint8_t)((1u << ctx->n) - 1u);
    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaListExit *ge = &ctx->exits[ei];
        int32_t orig_tgt = ge->exit_tgt;
        if (ge->close_only) {
            int32_t cbid = mj_pea_emit_close_only_stub(
                m, ctx->n, all_mask, elem_tpl, orig_tgt);
            if (cbid < 0) {
                return -1;
            }
            m->blocks[ge->bid].guard_targets[ge->guard_idx] = cbid;
            continue;
        }
        if (raise_tgt < 0 &&
            mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                  &raise_tgt) < 0) {
            return -1;
        }
        int32_t build_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t store_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (build_bid < 0 || store_bid < 0) {
            return -1;
        }
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, build_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef slot = _PyMethodJit_BeEmitOp(
            &bbe, _PyJIT_OP_trace_Slot, _PyJIT_REP_PTR, 0,
            (int64_t)ctx->n * 8, NULL, 0);
        _PyJitRef z = _PyMethodJit_BeConst(&bbe, _PyJIT_REP_WORD, 0);
        for (int i = 0; i < ctx->n; i++) {
            _PyJitRef ev = _PyMethodJit_BeLoadTpl(&bbe, elem_tpl[i], _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(&bbe, elem_tpl[i], z);
            _PyJitRef sa[2] = {slot, ev};
            (void)_PyMethodJit_BeEmitOp(
                &bbe, _PyJIT_OP_mem_Store64, _PyJIT_REP_NONE, 0,
                (int64_t)i * 8, sa, 2);
        }
        _PyJitRef nc = _PyMethodJit_BeConst(&bbe, _PyJIT_REP_SIZE, (int64_t)ctx->n);
        MJBlock *bb = &m->blocks[build_bid];
        bb->term = MJ_TERM_CASES;
        bb->u.cases.call_op = _PyJIT_OP_obj_BuildList;
        bb->u.cases.call_args[0] = slot;
        bb->u.cases.call_args[1] = nc;
        bb->u.cases.call_nargs = 2;
        bb->u.cases.call_out_slot = _PyJIT_NO_REF;
        bb->u.cases.ncases = 2;
        bb->u.cases.drain_after = 0;
        bb->u.cases.payload_slot[0] = (int16_t)mat_slot;
        bb->u.cases.payload_slot[1] = -1;
        bb->u.cases.second_slot[0] = -1;
        bb->u.cases.second_slot[1] = -1;
        bb->succ[0] = store_bid;
        bb->succ[1] = raise_tgt;

        MJBlockEmit sbe;
        _PyMethodJit_BeInit(&sbe, m, store_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef lw = _PyMethodJit_BeLoadTpl(&sbe, mat_slot, _PyJIT_REP_WORD);
        if (ge->loc_kind == MJ_PEA_LOC_FRAME) {
            _PyMethodJit_BeStoreHome(&sbe, ge->loc_idx, lw);
        }
        else {
            _PyMethodJit_BeStoreTpl(&sbe, (uint16_t)ge->loc_idx, lw);
        }
        m->blocks[store_bid].term = MJ_TERM_JUMP;
        m->blocks[store_bid].succ[0] = orig_tgt;
        if (m->failed) {
            return -1;
        }
        m->blocks[ge->bid].guard_targets[ge->guard_idx] = build_bid;
    }
    return 0;
}

static int
mj_pea_list_commit(MJPeaListCtx *ctx)
{
    MJMethod *m = ctx->m;
    uint16_t elem_tpl[MJ_PEA_LIST_MAX_ELEMS];
    for (int i = 0; i < ctx->n; i++) {
        elem_tpl[i] = (uint16_t)(m->max_tpl_slots++);
    }
    uint16_t mat_slot = (uint16_t)(m->max_tpl_slots++);

    /* 1. Rewrite producer P: redirect mem.Store64(slot, elem[i]) -> TplStore. */
    MJBlock *P = &m->blocks[ctx->prod_bid];
    _PyJitIR *pir = P->ir;
    mj_erase_ins(pir, (uint32_t)ctx->slot_k);
    for (int i = 0; i < ctx->n; i++) {
        _PyJitIns *ins = &pir->ins[ctx->store_k[i]];
        _PyJitRef *a = &pir->operands[ins->args];
        _PyJitRef ev = a[1];
        a[0] = ev;
        ins->op = _PyJIT_OP_trace_TplStore;
        ins->rep = _PyJIT_REP_NONE;
        ins->nargs = 1;
        ins->own = _PyJIT_OWN_NONE;
        ins->keeper = _PyJIT_NO_REF;
        ins->snap = _PyJIT_NO_SNAP;
        ins->field = _PyJIT_FIELD_COUNT;
        ins->imm = (int64_t)elem_tpl[i];
    }
    if (ctx->is_inline_shape) {
        /* Truncate P at tpl_k and compact prefix guards. */
        int32_t old_guards[MJ_MAX_BLOCK_GUARDS];
        if (P->nguards > 0) {
            memcpy(old_guards, P->guard_targets,
                   (size_t)P->nguards * sizeof(int32_t));
        }
        uint16_t new_ng = 0;
        for (uint32_t k = 0; k < (uint32_t)ctx->tpl_k; k++) {
            if (pir->ins[k].snap != _PyJIT_NO_SNAP) {
                P->guard_targets[new_ng] = old_guards[pir->ins[k].snap];
                pir->ins[k].snap = new_ng++;
            }
        }
        P->nguards = new_ng;
        pir->nsnaps = new_ng;
        pir->nins = (uint32_t)ctx->tpl_k;
    }
    P->term = MJ_TERM_JUMP;
    P->succ[0] = (int32_t)ctx->init_bid;
    P->succ[1] = -1;

    /* 2. Rewrite ok_bid lw_k -> Const(0). */
    MJBlock *I = &m->blocks[ctx->init_bid];
    I->ir->ins[ctx->lw_k] = (_PyJitIns){
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
        .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL) {
        mj_erase_ins(I->ir, (uint32_t)ctx->pub_k);
    }

    /* 2b. Clone external-entry retiring consumer block if needed. */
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

    /* 3. Rewrite all blocks in region. */
    for (int i = 0; i < ctx->nblks; i++) {
        if (mj_pea_list_rebuild_block(ctx, &ctx->blks[i], elem_tpl) < 0) {
            return -1;
        }
    }

    /* 4. Emit cold guard-exit stubs. */
    if (mj_pea_list_emit_cold_mat(ctx, elem_tpl, mat_slot) < 0) {
        return -1;
    }
    m->pea_tuples_sunk++;
    return 1;
}

static int
mj_pea_has_list_cand(const MJMethod *m)
{
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->is_cold) {
            continue;
        }
        if (b->term == MJ_TERM_CASES &&
            b->u.cases.call_op == _PyJIT_OP_obj_BuildList) {
            return 1;
        }
        if ((b->term == MJ_TERM_BRANCH || b->term == MJ_TERM_JUMP) &&
            b->nguards >= 2) {
            for (uint16_t g = 0; g < b->nguards; g++) {
                int32_t gt = b->guard_targets[g];
                if (gt >= 0 && m->blocks[gt].is_cold &&
                    m->blocks[gt].term == MJ_TERM_CASES &&
                    m->blocks[gt].u.cases.call_op == _PyJIT_OP_obj_BuildList) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int
mj_pea_sink_lists(MJMethod *m, const MJDomTree *in_dt)
{
    if (m->code == NULL || m->nblocks < 2) {
        return 0;
    }
    int any_sunk = 0;
    for (int round = 0; round < 16; round++) {
        if (!mj_pea_has_list_cand(m)) {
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
            MJPeaListCtx ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.m = m;
            ctx.dt = dt;
            ctx.pred_count = pred_count;
            ctx.is_entry_blk = is_entry_blk;
            if (!mj_pea_list_parse_init(&ctx, bi)) {
                continue;
            }
            if (!mj_pea_list_add_blk(&ctx, ctx.init_bid, (uint32_t)ctx.pub_k + 1,
                                     ctx.init_loc_kind, ctx.init_loc_idx, 0, 0,
                                     ctx.init_cslot_mask, ctx.init_cslot_val)) {
                continue;
            }
            int ok = 1;
            for (int idx = 0; idx < ctx.nblks && ok; idx++) {
                uint32_t nins = m->blocks[ctx.blks[idx].bid].ir->nins;
                uint8_t tag_s[256], ic_s[256];
                int64_t cv_s[256];
                uint8_t *tag = nins <= 256 ? tag_s : _PyJitZone_Alloc(&m->zone, nins);
                uint8_t *ic = nins <= 256 ? ic_s : _PyJitZone_Alloc(&m->zone, nins);
                int64_t *cv = nins <= 256 ? cv_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(int64_t));
                if (tag == NULL || ic == NULL || cv == NULL) {
                    return -1;
                }
                if (!mj_pea_list_classify_block(&ctx, &ctx.blks[idx], tag, ic, cv, 1)) {
                    ok = 0;
                }
            }
            if (!ok || !mj_pea_list_verify_region(&ctx)) {
                continue;
            }
            int r = mj_pea_list_commit(&ctx);
            if (r < 0) {
                return -1;
            }
            if (r > 0) {
                any_sunk = 1;
                sunk_this_round = 1;
                break;
            }
        }
        if (!sunk_this_round) {
            break;
        }
    }
    return any_sunk;
}

/* ---- PEA-2A: Non-Escaping Small Shaped Instances ----------------------- */

static PyValue
mj_pea_alloc_shaped_instance(PyValueBorrow tp_word,
                             const PyValue *args, Py_ssize_t nargs,
                             PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    PyTypeObject *tp = (PyTypeObject *)PyValue_AsKnownObjectBorrow(tp_word);
    uint64_t meta = (uint64_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    PyObject *obj = tp->tp_alloc(tp, 0);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    PyDictValues *values = _PyObject_InlineValues(obj);
    int norder = (int)(meta & 0xFu);
    uint8_t shape = (uint8_t)((meta >> 4) & 0xFFu);
    for (int j = 0; j < norder; j++) {
        Py_ssize_t ix = (Py_ssize_t)((meta >> (12 + j * 3)) & 0x7u);
        _PyDictValues_AddToInsertionOrder(values, ix);
    }
    _PyDictValues_SetShape(values, shape);
    return PyValue_FromNonNumberSteal(obj);
}

static int
mj_pea_type_is_inline_leaf(PyTypeObject *tp, uint32_t expected_tv, int *out_k)
{
    static_assert(sizeof(PyObject) == 16,
                  "PEA-2A assumes 16-byte PyObject header");
    static_assert(offsetof(PyDictValues, values) == 8,
                  "PEA-2A assumes PyDictValues.values at offset 8");
    const unsigned long req_flags =
        Py_TPFLAGS_HEAPTYPE | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_INLINE_VALUES |
        Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_MANAGED_WEAKREF;
    if (tp == NULL || !PyType_Check(tp) || expected_tv == 0 ||
        tp->tp_version_tag != expected_tv ||
        (tp->tp_flags & req_flags) != req_flags ||
        tp->tp_basicsize != (Py_ssize_t)sizeof(PyObject) ||
        tp->tp_itemsize != 0 ||
        Py_SIZE(tp) != 0 ||
        tp->tp_alloc != PyType_GenericAlloc ||
        tp->tp_free != PyObject_GC_Del ||
        tp->tp_finalize != NULL || tp->tp_del != NULL) {
        return 0;
    }
    PyTypeObject *base = tp->tp_base;
    while (base != &PyBaseObject_Type) {
        if (base == NULL ||
            base->tp_basicsize != (Py_ssize_t)sizeof(PyObject) ||
            base->tp_itemsize != 0 ||
            Py_SIZE(base) != 0 ||
            base->tp_finalize != NULL || base->tp_del != NULL) {
            return 0;
        }
        base = base->tp_base;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
    if (ht->ht_cached_keys == NULL) {
        return 0;
    }
    Py_ssize_t k = ht->ht_cached_keys->dk_nentries;
    if (k < 1 || k > MJ_PEA_INST_MAX_ATTRS) {
        return 0;
    }
    *out_k = (int)k;
    return 1;
}

static PyTypeObject *
mj_pea_resolve_const_type(const MJMethod *m, const MJDomTree *dt,
                          uint32_t prod_bid, int fn_slot, uint32_t expected_tv,
                          int *out_k)
{
    int32_t cur = (int32_t)prod_bid;
    for (int hop = 0; hop < 8 && cur >= 0 && (uint32_t)cur < m->nblocks; hop++) {
        const _PyJitIR *ir = m->blocks[cur].ir;
        for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
            const _PyJitIns *ins = &ir->ins[k];
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl != fn_slot) {
                    continue;
                }
                _PyJitRef vr = _PyJitIR_Operands(ir, ins)[1];
                if (vr < (uint32_t)k && ir->ins[vr].op == _PyJIT_OP_own_Dup &&
                    ir->ins[vr].nargs == 1) {
                    vr = _PyJitIR_Operands(ir, &ir->ins[vr])[0];
                }
                if (vr >= (uint32_t)k || ir->ins[vr].op != _PyJIT_OP_trace_Const) {
                    return NULL;
                }
                PyValueBorrow vb = { (uintptr_t)ir->ins[vr].imm };
                if (!PyValue_IsObject(vb)) {
                    return NULL;
                }
                PyTypeObject *tp = (PyTypeObject *)PyValue_AsKnownObjectBorrow(vb);
                return mj_pea_type_is_inline_leaf(tp, expected_tv, out_k) ? tp : NULL;
            }
            if (_PyMethodJit_OpCanWriteFrameSlots(ins)) {
                return NULL;
            }
        }
        int32_t next = dt->idom[cur];
        if (next == cur) {
            break;
        }
        cur = next;
    }
    return NULL;
}

enum {
    MJ_PEAI_TAG_NONE = 0,
    MJ_PEAI_TAG_IWORD = 1,
    MJ_PEAI_TAG_IOBJ = 2,
    MJ_PEAI_TAG_ITYPE = 3,
    MJ_PEAI_TAG_ITVER = 4,
    MJ_PEAI_TAG_IBASIC = 5,
    MJ_PEAI_TAG_IIVPTR = 6,
    MJ_PEAI_TAG_ISHAPE = 7,
    MJ_PEAI_TAG_TRUE = 8,
    MJ_PEAI_TAG_NULL_WORD = 9,
    MJ_PEAI_TAG_DROP_CLOSE = 10,
    MJ_PEAI_TAG_RECIPE_DEAD = 11,
    MJ_PEAI_TAG_ISLOT0 = 12,  /* 12..17 */
    MJ_PEAI_TAG_LOAD_A0 = 18, /* 18..23 */
    MJ_PEAI_TAG_INIT_A0 = 24, /* 24..29 */
    MJ_PEAI_TAG_SWAP_A0 = 30, /* 30..35 */
    MJ_PEAI_TAG_CLOSE_DEFER = 36,
    MJ_PEAI_TAG_CLOSE_GUARD = 37,
};

typedef struct {
    uint32_t bid;
    uint16_t guard_idx;
    int32_t exit_tgt;
    uint8_t vslot_live;
    int16_t vslot_tpl;
    uint8_t loc_kind;
    int16_t loc_idx;
    uint8_t cur_shape;
    uint8_t filled_mask;
    uint8_t norder;
    uint8_t order[MJ_PEA_INST_MAX_ATTRS];
    uint8_t close_only;
} MJPeaInstExit;

typedef struct {
    uint32_t bid;
    uint32_t start_k;
    uint8_t in_vslot_live;
    int16_t in_vslot_tpl;
    uint8_t in_loc_kind;
    int16_t in_loc_idx;
    uint8_t in_cleared;
    uint8_t in_departed;
    uint8_t in_shape;
    uint8_t in_filled;
    uint8_t in_norder;
    uint8_t in_order[MJ_PEA_INST_MAX_ATTRS];

    uint8_t out_vslot_live;
    uint8_t out_loc_kind;
    int16_t out_loc_idx;
    uint8_t out_cleared;
    uint8_t out_departed;
    uint8_t out_shape;
    uint8_t out_filled;
    uint8_t out_norder;
    uint8_t out_order[MJ_PEA_INST_MAX_ATTRS];
    uint8_t retired;
    uint8_t has_close_guard;
    uint8_t ret_filled_mask;
    int32_t close_k;
    int32_t clr_store_k;
    int32_t const_branch_succ;
} MJPeaInstBlk;

typedef struct {
    MJMethod *m;
    const MJDomTree *dt;
    const uint32_t *pred_count;
    const uint8_t *is_entry_blk;

    uint32_t prod_bid;
    uint32_t init_bid;
    int32_t err_bid;
    PyTypeObject *tp;
    uint32_t expected_tv;
    int k;
    int fn_slot;

    int32_t tw_k;
    int32_t dup_k;
    int32_t fn_pub_k;
    int32_t vslot_k;
    int16_t vslot_tpl;
    uint32_t raise_word;
    int32_t gate_host_bid;
    int32_t clone_src_bid;
    int clone_blk_idx;

    MJPeaInstBlk blks[MJ_PEA_INST_MAX_BLOCKS];
    int nblks;
    MJPeaInstExit exits[MJ_MAX_GUARD_FIXUPS];
    int nexits;
} MJPeaInstCtx;

static int
mj_pea_inst_parse_init(MJPeaInstCtx *ctx, uint32_t prod_bid)
{
    MJMethod *m = ctx->m;
    const MJBlock *P = &m->blocks[prod_bid];
    if (P->is_cold || P->term != MJ_TERM_ALLOC_INIT) {
        return 0;
    }
    int32_t init_bid = P->succ[0];
    int32_t err_bid = P->succ[1];
    int16_t res_slot = P->u.alloc_init.result_slot;
    if (init_bid < 0 || (uint32_t)init_bid == prod_bid ||
        m->blocks[init_bid].is_cold || res_slot < 0 || res_slot >= 64 ||
        ctx->pred_count[init_bid] != 1 || ctx->is_entry_blk[init_bid]) {
        return 0;
    }
    const _PyJitIR *pir = P->ir;
    _PyJitRef cls_ref = P->u.alloc_init.cls;
    if (cls_ref >= pir->nins || pir->ins[cls_ref].op != _PyJIT_OP_val_AsObject ||
        pir->ins[cls_ref].nargs != 1) {
        return 0;
    }
    _PyJitRef cls_w = _PyJitIR_Operands(pir, &pir->ins[cls_ref])[0];
    int fn_slot = -1;
    if (cls_w >= cls_ref ||
        !mj_is_cur_frame_slot_load(pir, &pir->ins[cls_w], &fn_slot) ||
        fn_slot < 0 || fn_slot >= MJ_DOM_MAX_SLOTS) {
        return 0;
    }
    uint32_t expected_tv = 0;
    for (uint32_t k = cls_ref + 1; k < pir->nins; k++) {
        const _PyJitIns *ins = &pir->ins[k];
        if (ins->op == _PyJIT_OP_arith_Eq && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitIR_Operands(pir, ins);
            if (a[0] < k && a[1] < k &&
                pir->ins[a[0]].op == _PyJIT_OP_obj_LoadField &&
                pir->ins[a[0]].field == _PyJIT_FIELD_Type_version &&
                _PyJitIR_Operands(pir, &pir->ins[a[0]])[0] == cls_ref &&
                pir->ins[a[1]].op == _PyJIT_OP_trace_Const &&
                pir->ins[a[1]].imm > 0 && pir->ins[a[1]].imm <= UINT32_MAX) {
                expected_tv = (uint32_t)pir->ins[a[1]].imm;
                break;
            }
        }
    }
    int k_slots = 0;
    PyTypeObject *tp = mj_pea_resolve_const_type(
        m, ctx->dt, prod_bid, fn_slot, expected_tv, &k_slots);
    if (tp == NULL || m->max_tpl_slots + (uint32_t)k_slots + 2 > MJ_EBB_MAX_TPL) {
        return 0;
    }
    /* Inspect init_bid prefix: tw_k = TplLoad(res_slot), dup_k = Dup(tw_k),
     * Frame.slots[fn_slot] = dup_k, TplStore(tw_k, vslot0_tpl). */
    const MJBlock *I = &m->blocks[init_bid];
    const _PyJitIR *iir = I->ir;
    int32_t tw_k = -1, dup_k = -1, fn_pub_k = -1, vslot_k = -1;
    int16_t vslot_tpl = -1;
    for (uint32_t k = 0; k < iir->nins; k++) {
        const _PyJitIns *ins = &iir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(iir, ins);
        if (fn_pub_k >= 0 && vslot_k >= 0) {
            break;
        }
        if (tw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == res_slot) {
            if (tw_k >= 0) return 0;
            tw_k = (int32_t)k;
            continue;
        }
        if (tw_k >= 0 && ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1 &&
            a[0] == (_PyJitRef)tw_k) {
            if (dup_k >= 0) return 0;
            dup_k = (int32_t)k;
            continue;
        }
        int sl = -1;
        if (dup_k >= 0 && mj_is_cur_frame_slot_store(iir, ins, &sl) &&
            sl == fn_slot && a[1] == (_PyJitRef)dup_k) {
            if (fn_pub_k >= 0) return 0;
            fn_pub_k = (int32_t)k;
            continue;
        }
        if (tw_k >= 0 && ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
            a[0] == (_PyJitRef)tw_k && ins->imm >= 0 && ins->imm < 64) {
            if (vslot_k >= 0) return 0;
            vslot_k = (int32_t)k;
            vslot_tpl = (int16_t)ins->imm;
            continue;
        }
        for (int j = 0; j < ins->nargs; j++) {
            if ((tw_k >= 0 && a[j] == (_PyJitRef)tw_k) ||
                (dup_k >= 0 && a[j] == (_PyJitRef)dup_k)) {
                return 0;
            }
        }
    }
    if (tw_k < 0 || dup_k < 0 || fn_pub_k < 0 || vslot_k < 0) {
        return 0;
    }
    ctx->prod_bid = prod_bid;
    ctx->init_bid = (uint32_t)init_bid;
    ctx->err_bid = err_bid;
    ctx->tp = tp;
    ctx->expected_tv = expected_tv;
    ctx->k = k_slots;
    ctx->fn_slot = fn_slot;
    ctx->tw_k = tw_k;
    ctx->dup_k = dup_k;
    ctx->fn_pub_k = fn_pub_k;
    ctx->vslot_k = vslot_k;
    ctx->vslot_tpl = vslot_tpl;
    ctx->clone_src_bid = -1;
    ctx->clone_blk_idx = -1;
    mj_pea_find_gate_and_raise(m, ctx->dt, prod_bid, err_bid,
                               &ctx->gate_host_bid, &ctx->raise_word);
    return 1;
}

static inline int
mj_peai_is_obj_tag(uint8_t tg)
{
    return tg == MJ_PEAI_TAG_IWORD || tg == MJ_PEAI_TAG_IOBJ ||
           tg == MJ_PEAI_TAG_IIVPTR ||
           (tg >= MJ_PEAI_TAG_ISLOT0 &&
            tg < MJ_PEAI_TAG_ISLOT0 + MJ_PEA_INST_MAX_ATTRS);
}

static int
mj_pea_inst_can_enter(MJPeaInstCtx *ctx, int32_t bid, int *out_need_clone)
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
        !(b->py_word >= 0 && !b->no_ext_entry && ctx->dt->is_must_ext[bid])) {
        return 1;
    }
    if (ctx->clone_src_bid < 0 && b->ir->nins <= 512 && b->py_word >= 0 &&
        (!b->has_body_gate || ctx->gate_host_bid >= 0)) {
        *out_need_clone = 1;
        return 1;
    }
    return 0;
}

static int
mj_pea_inst_add_blk(MJPeaInstCtx *ctx, uint32_t bid, uint32_t start_k,
                    uint8_t vslot_live, int16_t vslot_tpl,
                    uint8_t loc_kind, int16_t loc_idx, uint8_t cleared,
                    uint8_t departed, uint8_t shape, uint8_t filled,
                    uint8_t norder, const uint8_t *order)
{
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].bid == bid) {
            const MJPeaInstBlk *e = &ctx->blks[i];
            if (e->in_vslot_live != vslot_live || e->in_vslot_tpl != vslot_tpl ||
                e->in_loc_kind != loc_kind || e->in_loc_idx != loc_idx ||
                e->in_cleared != cleared || e->in_departed != departed ||
                e->in_shape != shape || e->in_filled != filled ||
                e->in_norder != norder ||
                (norder > 0 && memcmp(e->in_order, order, norder) != 0)) {
                return 0;
            }
            return 1;
        }
    }
    if (ctx->nblks >= MJ_PEA_INST_MAX_BLOCKS) {
        return 0;
    }
    MJPeaInstBlk *rb = &ctx->blks[ctx->nblks++];
    memset(rb, 0, sizeof(*rb));
    rb->bid = bid;
    rb->start_k = start_k;
    rb->in_vslot_live = vslot_live;
    rb->in_vslot_tpl = vslot_tpl;
    rb->in_loc_kind = loc_kind;
    rb->in_loc_idx = loc_idx;
    rb->in_cleared = cleared;
    rb->in_departed = departed;
    rb->in_shape = shape;
    rb->in_filled = filled;
    rb->in_norder = norder;
    if (norder > 0) {
        memcpy(rb->in_order, order, norder);
    }
    rb->close_k = -1;
    rb->clr_store_k = -1;
    rb->const_branch_succ = -1;
    return 1;
}

typedef struct {
    MJPeaInstCtx *ctx;
    MJPeaInstBlk *rb;
    const MJBlock *b;
    const _PyJitIR *ir;
    uint8_t *tag;
    uint8_t *is_const;
    int64_t *cval;
    int64_t *afb_off;
    uint8_t *has_afb_off;
    _PyJitRef *guard_off_ref;
    int64_t *guard_off_val;
    int32_t *guard_off_tgt;
    int record_exits;

    uint8_t vslot_live;
    int16_t vslot_tpl;
    uint8_t loc_kind;
    int16_t loc_idx;
    uint8_t cleared;
    uint8_t departed;
    uint8_t retired;
    uint8_t cur_shape;
    uint8_t filled_mask;
    uint8_t norder;
    uint8_t order[MJ_PEA_INST_MAX_ATTRS];
    uint8_t has_close_guard;
    uint8_t cg_loc_kind;
    int16_t cg_loc_idx;
    uint8_t cg_shape;
    uint8_t cg_filled;
    uint8_t cg_norder;
    int32_t last_shape_guard_tgt;

    int32_t active_recipe_k;
    int64_t recipe_off;
    int64_t recipe_shape_to;
} MJPeaInstStep;

static int
mj_pea_inst_add_exit(MJPeaInstStep *st, uint16_t g, int32_t exit_tgt,
                     uint8_t close_only)
{
    MJPeaInstCtx *ctx = st->ctx;
    for (int i = 0; i < ctx->nexits; i++) {
        if (ctx->exits[i].bid == st->rb->bid && ctx->exits[i].guard_idx == g) {
            return 1;
        }
    }
    if (ctx->nexits >= MJ_MAX_GUARD_FIXUPS) {
        return 0;
    }
    MJPeaInstExit ex = {
        .bid = st->rb->bid,
        .guard_idx = g,
        .exit_tgt = exit_tgt,
        .vslot_live = st->vslot_live,
        .vslot_tpl = st->vslot_tpl,
        .loc_kind = st->loc_kind,
        .loc_idx = st->loc_idx,
        .cur_shape = st->cur_shape,
        .filled_mask = st->filled_mask,
        .norder = st->norder,
        .close_only = close_only,
    };
    memcpy(ex.order, st->order, sizeof(ex.order));
    ctx->exits[ctx->nexits++] = ex;
    return 1;
}

static int
mj_pea_inst_step_recipe_or_attr(MJPeaInstStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
    uint8_t *tag = st->tag;
    uint8_t *is_const = st->is_const;
    int64_t *cval = st->cval;

    if (ins->op == _PyJIT_OP_obj_LoadField &&
        ins->field == _PyJIT_FIELD_AttrEntry_offset && ins->nargs == 1 &&
        a[0] < k && is_const[a[0]] && cval[a[0]] != 0) {
        const _PyFbAttr *afb = (const _PyFbAttr *)(uintptr_t)cval[a[0]];
        if (((const _PyFbHeader *)afb)->kind == FB_ATTR &&
            afb->type_version == st->ctx->expected_tv &&
            afb->offset >= 24 && ((afb->offset - 24) % 8) == 0 &&
            (afb->offset - 24) / 8 < (uint32_t)st->ctx->k) {
            st->has_afb_off[k] = 1;
            st->afb_off[k] = (int64_t)afb->offset;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_Slot &&
        ins->imm == (int64_t)sizeof(_PyAttrRecipe)) {
        st->active_recipe_k = (int32_t)k;
        st->recipe_off = -1;
        st->recipe_shape_to = -1;
        return 1;
    }
    if (st->active_recipe_k >= 0 && ins->op == _PyJIT_OP_obj_InitField &&
        ins->nargs == 2 && a[0] == (_PyJitRef)st->active_recipe_k) {
        if (ins->field == _PyJIT_FIELD_AttrRecipe_offset &&
            a[1] < k && is_const[a[1]]) {
            st->recipe_off = cval[a[1]];
        }
        else if (ins->field == _PyJIT_FIELD_AttrRecipe_shape_to &&
                 a[1] < k && is_const[a[1]]) {
            st->recipe_shape_to = cval[a[1]];
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_AppendShapeSlot && ins->nargs == 2 &&
        a[0] < k && tag[a[0]] == MJ_PEAI_TAG_IWORD &&
        st->active_recipe_k >= 0 && a[1] == (_PyJitRef)st->active_recipe_k) {
        if (st->recipe_off < 24 || ((st->recipe_off - 24) % 8) != 0 ||
            st->recipe_shape_to < 0 || st->recipe_shape_to > 255 ||
            st->norder >= st->ctx->k) {
            return -1;
        }
        int idx = (int)((st->recipe_off - 24) / 8);
        if (idx >= st->ctx->k || !(st->filled_mask & (1u << idx))) {
            return -1;
        }
        tag[st->active_recipe_k] = MJ_PEAI_TAG_RECIPE_DEAD;
        for (uint32_t j = (uint32_t)st->active_recipe_k + 1; j < k; j++) {
            const _PyJitIns *ji = &st->ir->ins[j];
            if (ji->op == _PyJIT_OP_obj_InitField && ji->nargs == 2 &&
                _PyJitIR_Operands(st->ir, ji)[0] == (_PyJitRef)st->active_recipe_k) {
                tag[j] = MJ_PEAI_TAG_RECIPE_DEAD;
            }
        }
        tag[k] = MJ_PEAI_TAG_RECIPE_DEAD;
        st->order[st->norder++] = (uint8_t)idx;
        st->cur_shape = (uint8_t)st->recipe_shape_to;
        st->active_recipe_k = -1;
        return 1;
    }
    return 0;
}

static int
mj_pea_inst_step_field_or_addr(MJPeaInstStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
    uint8_t *tag = st->tag;
    uint8_t *is_const = st->is_const;
    int64_t *cval = st->cval;

    if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs == 1 && a[0] < k) {
        if (tag[a[0]] == MJ_PEAI_TAG_IOBJ &&
            ins->field == _PyJIT_FIELD_Object_type) {
            tag[k] = MJ_PEAI_TAG_ITYPE;
            is_const[k] = 1;
            cval[k] = (int64_t)(uintptr_t)st->ctx->tp;
            return 1;
        }
        if (tag[a[0]] == MJ_PEAI_TAG_ITYPE &&
            ins->field == _PyJIT_FIELD_Type_version) {
            tag[k] = MJ_PEAI_TAG_ITVER;
            is_const[k] = 1;
            cval[k] = (int64_t)st->ctx->expected_tv;
            return 1;
        }
        if (tag[a[0]] == MJ_PEAI_TAG_ITYPE &&
            ins->field == _PyJIT_FIELD_Type_basicsize) {
            tag[k] = MJ_PEAI_TAG_IBASIC;
            is_const[k] = 1;
            cval[k] = (int64_t)sizeof(PyObject);
            return 1;
        }
        if (tag[a[0]] == MJ_PEAI_TAG_IIVPTR &&
            ins->field == _PyJIT_FIELD_InlineValues_shape) {
            tag[k] = MJ_PEAI_TAG_ISHAPE;
            is_const[k] = 1;
            cval[k] = (int64_t)st->cur_shape;
            return 1;
        }
        if (tag[a[0]] >= MJ_PEAI_TAG_ISLOT0 &&
            tag[a[0]] < MJ_PEAI_TAG_ISLOT0 + MJ_PEA_INST_MAX_ATTRS &&
            ins->field == _PyJIT_FIELD_InlineValues_values) {
            int idx = (int)(tag[a[0]] - MJ_PEAI_TAG_ISLOT0);
            if (!(st->filled_mask & (1u << idx))) {
                tag[k] = MJ_PEAI_TAG_NULL_WORD;
                is_const[k] = 1;
                cval[k] = 0;
            }
            else {
                tag[k] = (uint8_t)(MJ_PEAI_TAG_LOAD_A0 + idx);
            }
            return 1;
        }
        return mj_peai_is_obj_tag(tag[a[0]]) ? -1 : 1;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt && ins->nargs == 2 &&
        a[0] < k && tag[a[0]] == MJ_PEAI_TAG_IOBJ) {
        _PyJitRef disp_r = a[1];
        if (disp_r < k && is_const[disp_r]) {
            if (tag[disp_r] == MJ_PEAI_TAG_IBASIC) {
                tag[k] = MJ_PEAI_TAG_IIVPTR;
                return 1;
            }
            int64_t disp = cval[disp_r];
            if (disp >= 16 && ((disp - 16) % 8) == 0 &&
                (disp - 16) / 8 < st->ctx->k) {
                tag[k] = (uint8_t)(MJ_PEAI_TAG_ISLOT0 + ((disp - 16) / 8));
                return 1;
            }
            return -1;
        }
        if (disp_r < k && st->ir->ins[disp_r].op == _PyJIT_OP_arith_Sub &&
            st->ir->ins[disp_r].nargs == 2 && st->last_shape_guard_tgt >= 0) {
            const _PyJitRef *sa = _PyJitIR_Operands(st->ir, &st->ir->ins[disp_r]);
            if (sa[0] < disp_r && st->has_afb_off[sa[0]] &&
                sa[1] < disp_r && is_const[sa[1]] && cval[sa[1]] == 8) {
                int64_t aoff = st->afb_off[sa[0]];
                int idx = (int)((aoff - 24) / 8);
                tag[k] = (uint8_t)(MJ_PEAI_TAG_ISLOT0 + idx);
                st->guard_off_ref[k] = sa[0];
                st->guard_off_val[k] = aoff;
                st->guard_off_tgt[k] = st->last_shape_guard_tgt;
                return 1;
            }
        }
        return -1;
    }
    if (ins->op == _PyJIT_OP_obj_StoreField &&
        ins->field == _PyJIT_FIELD_InlineValues_values && ins->nargs == 2 &&
        a[0] < k && tag[a[0]] >= MJ_PEAI_TAG_ISLOT0 &&
        tag[a[0]] < MJ_PEAI_TAG_ISLOT0 + MJ_PEA_INST_MAX_ATTRS) {
        if (a[1] < k && mj_peai_is_obj_tag(tag[a[1]])) {
            return -1;
        }
        int idx = (int)(tag[a[0]] - MJ_PEAI_TAG_ISLOT0);
        if (!(st->filled_mask & (1u << idx))) {
            st->filled_mask |= (uint8_t)(1u << idx);
            tag[k] = (uint8_t)(MJ_PEAI_TAG_INIT_A0 + idx);
        }
        else {
            tag[k] = (uint8_t)(MJ_PEAI_TAG_SWAP_A0 + idx);
        }
        return 1;
    }
    return 0;
}

static int
mj_pea_inst_step_ins(MJPeaInstStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
    uint8_t *tag = st->tag;
    uint8_t *is_const = st->is_const;
    int64_t *cval = st->cval;

    if (ins->op == _PyJIT_OP_trace_Const) {
        is_const[k] = 1;
        cval[k] = ins->imm;
        return 1;
    }
    if (st->retired) {
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < k && mj_peai_is_obj_tag(tag[a[i]])) {
                return 0;
            }
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
        st->departed = 1;
        return 1;
    }
    int rrc = mj_pea_inst_step_recipe_or_attr(st, k);
    if (rrc != 0) {
        return rrc > 0 ? 1 : 0;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(st->ir, ins, &sl)) {
        if (st->loc_kind == MJ_PEA_LOC_FRAME && sl == st->loc_idx && !st->cleared) {
            tag[k] = MJ_PEAI_TAG_IWORD;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_TplLoad) {
        if (st->vslot_live && ins->imm == st->vslot_tpl) {
            tag[k] = MJ_PEAI_TAG_IWORD;
            return 1;
        }
        if (st->loc_kind == MJ_PEA_LOC_TPL && ins->imm == st->loc_idx && !st->cleared) {
            tag[k] = MJ_PEAI_TAG_IWORD;
            return 1;
        }
        return 1;
    }
    if (mj_is_cur_frame_slot_store(st->ir, ins, &sl)) {
        _PyJitRef vr = a[1];
        if (vr < k && mj_peai_is_obj_tag(tag[vr])) {
            if (tag[vr] != MJ_PEAI_TAG_IWORD || sl >= MJ_DOM_MAX_SLOTS ||
                !st->cleared) {
                return 0;
            }
            st->loc_kind = MJ_PEA_LOC_FRAME;
            st->loc_idx = (int16_t)sl;
            st->cleared = 0;
            return 1;
        }
        if (st->loc_kind == MJ_PEA_LOC_FRAME && sl == st->loc_idx) {
            if (vr < k && is_const[vr] && cval[vr] == 0) {
                st->cleared = 1;
                st->rb->clr_store_k = (int32_t)k;
                return 1;
            }
            return 0;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
        ins->imm >= 0 && ins->imm < 64) {
        _PyJitRef vr = a[0];
        if (vr < k && mj_peai_is_obj_tag(tag[vr])) {
            return 0;
        }
        if (st->vslot_live && ins->imm == st->vslot_tpl) {
            return (vr < k && is_const[vr] && cval[vr] == 0) ? 1 : 0;
        }
        if (st->loc_kind == MJ_PEA_LOC_TPL && ins->imm == st->loc_idx) {
            if (vr < k && is_const[vr] && cval[vr] == 0) {
                st->cleared = 1;
                st->rb->clr_store_k = (int32_t)k;
                return 1;
            }
            return 0;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_IsObject && ins->nargs == 1 &&
        a[0] < k && tag[a[0]] == MJ_PEAI_TAG_IWORD) {
        tag[k] = MJ_PEAI_TAG_TRUE;
        is_const[k] = 1;
        cval[k] = 1;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_AsObject && ins->nargs == 1 &&
        a[0] < k && tag[a[0]] == MJ_PEAI_TAG_IWORD) {
        tag[k] = MJ_PEAI_TAG_IOBJ;
        return 1;
    }
    int frc = mj_pea_inst_step_field_or_addr(st, k);
    if (frc != 0) {
        return frc > 0 ? 1 : 0;
    }
    if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1 && a[0] < k) {
        if (tag[a[0]] == MJ_PEAI_TAG_IWORD) {
            if (st->vslot_live) {
                st->vslot_live = 0;
                tag[k] = MJ_PEAI_TAG_DROP_CLOSE;
                return 1;
            }
            if (!st->cleared && !st->departed) {
                return 0;
            }
            st->retired = 1;
            st->rb->close_k = (int32_t)k;
            st->rb->ret_filled_mask = st->filled_mask;
            return 1;
        }
        if (mj_peai_is_obj_tag(tag[a[0]])) {
            return 0;
        }
        if (ins->imm == _PyJIT_CLOSE_NODRAIN || st->departed) {
            return 1;
        }
        uint32_t nw = 0;
        if (st->cleared || st->vslot_live ||
            !mj_pea_find_close_next_word(st->ctx->m, st->b, k, &nw)) {
            return 0;
        }
        tag[k] = (nw == UINT32_MAX) ? MJ_PEAI_TAG_CLOSE_DEFER
                                    : MJ_PEAI_TAG_CLOSE_GUARD;
        if (nw != UINT32_MAX) {
            if (st->has_close_guard &&
                (st->cg_loc_kind != st->loc_kind ||
                 st->cg_loc_idx != st->loc_idx ||
                 st->cg_shape != st->cur_shape ||
                 st->cg_filled != st->filled_mask ||
                 st->cg_norder != st->norder)) {
                return 0;
            }
            st->has_close_guard = 1;
            st->cg_loc_kind = st->loc_kind;
            st->cg_loc_idx = st->loc_idx;
            st->cg_shape = st->cur_shape;
            st->cg_filled = st->filled_mask;
            st->cg_norder = st->norder;
            st->rb->has_close_guard = 1;
        }
        cval[k] = (int64_t)nw;
        return 1;
    }
    for (int i = 0; i < ins->nargs; i++) {
        if (a[i] < k && mj_peai_is_obj_tag(tag[a[i]])) {
            return 0;
        }
    }
    if (ins->op == _PyJIT_OP_val_Present && ins->nargs == 1 &&
        a[0] < k && is_const[a[0]]) {
        is_const[k] = 1;
        cval[k] = (cval[a[0]] != 0) ? 1 : 0;
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
        _PyJitRef cond = a[0];
        if (cond < k && (tag[cond] == MJ_PEAI_TAG_TRUE ||
                         (is_const[cond] && cval[cond] != 0))) {
            return 1;
        }
        if (ins->snap == _PyJIT_NO_SNAP || ins->snap >= st->b->nguards) {
            return 0;
        }
        int32_t gt = st->b->guard_targets[ins->snap];
        if (cond < k && st->ir->ins[cond].op == _PyJIT_OP_arith_Eq &&
            st->ir->ins[cond].nargs == 2) {
            const _PyJitRef *ca = _PyJitIR_Operands(st->ir, &st->ir->ins[cond]);
            if ((ca[0] < cond && tag[ca[0]] == MJ_PEAI_TAG_ISHAPE) ||
                (ca[1] < cond && tag[ca[1]] == MJ_PEAI_TAG_ISHAPE)) {
                st->last_shape_guard_tgt = gt;
            }
        }
        int retire_only = (!st->vslot_live) && mj_pea_is_retire_only_block(
            st->ctx->m, gt, st->loc_kind, st->loc_idx);
        int32_t ext_tgt = gt;
        if (!retire_only) {
            ext_tgt = mj_pea_resolve_cold_exit_tgt(st->ctx->m, gt);
            if (st->departed || st->cleared || ext_tgt < 0) {
                return 0;
            }
        }
        if (st->record_exits &&
            !mj_pea_inst_add_exit(st, ins->snap, ext_tgt,
                                  (uint8_t)retire_only)) {
            return 0;
        }
        return 1;
    }
    if (ins->snap != _PyJIT_NO_SNAP) {
        if (ins->snap >= st->b->nguards) {
            return 0;
        }
        int32_t gt = st->b->guard_targets[ins->snap];
        int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(st->ctx->m, gt);
        if (st->departed || st->cleared || ext_tgt < 0) {
            return 0;
        }
        if (st->record_exits && !mj_pea_inst_add_exit(st, ins->snap, ext_tgt, 0)) {
            return 0;
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->reentry >= _PyJIT_REENTRY_FRAME ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_allocates |
                          _PyJIT_EFFECT_raises)) != 0 ||
        (!mj_pea_is_frame_header_load(st->ir, ins) &&
         _PyMethodJit_InsCanObserveFrameSlots(st->ir, ins))) {
        return 0;
    }
    int64_t folded = 0;
    if (mj_pea_fold_pure_const(st->ir, k, is_const, cval, &folded)) {
        is_const[k] = 1;
        cval[k] = folded;
    }
    return 1;
}

static int
mj_pea_inst_classify_block(MJPeaInstCtx *ctx, MJPeaInstBlk *rb,
                           uint8_t *tag, uint8_t *is_const, int64_t *cval,
                           _PyJitRef *guard_off_ref, int64_t *guard_off_val,
                           int32_t *guard_off_tgt, int record_exits)
{
    const MJBlock *b = &ctx->m->blocks[rb->bid];
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    int64_t afb_off_s[256];
    uint8_t has_afb_s[256];
    int64_t *afb_off = nins <= 256 ? afb_off_s : _PyJitZone_Alloc(&ctx->m->zone, nins * sizeof(int64_t));
    uint8_t *has_afb = nins <= 256 ? has_afb_s : _PyJitZone_Alloc(&ctx->m->zone, nins);
    if (afb_off == NULL || has_afb == NULL) {
        return 0;
    }
    memset(tag, 0, nins);
    memset(is_const, 0, nins);
    memset(cval, 0, nins * sizeof(int64_t));
    memset(afb_off, 0, nins * sizeof(int64_t));
    memset(has_afb, 0, nins);
    for (uint32_t k = 0; k < nins; k++) {
        guard_off_ref[k] = _PyJIT_NO_REF;
        guard_off_val[k] = 0;
        guard_off_tgt[k] = -1;
    }
    for (uint32_t k = 0; k < rb->start_k && k < nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_trace_Const) {
            is_const[k] = 1;
            cval[k] = ir->ins[k].imm;
        }
    }
    if (rb->bid == ctx->init_bid) {
        tag[ctx->tw_k] = MJ_PEAI_TAG_IWORD;
        tag[ctx->dup_k] = MJ_PEAI_TAG_IWORD;
    }
    MJPeaInstStep st = {
        .ctx = ctx, .rb = rb, .b = b, .ir = ir,
        .tag = tag, .is_const = is_const, .cval = cval,
        .afb_off = afb_off, .has_afb_off = has_afb,
        .guard_off_ref = guard_off_ref, .guard_off_val = guard_off_val,
        .guard_off_tgt = guard_off_tgt, .record_exits = record_exits,
        .vslot_live = rb->in_vslot_live, .vslot_tpl = rb->in_vslot_tpl,
        .loc_kind = rb->in_loc_kind, .loc_idx = rb->in_loc_idx,
        .cleared = rb->in_cleared, .departed = rb->in_departed,
        .retired = 0, .cur_shape = rb->in_shape, .filled_mask = rb->in_filled,
        .norder = rb->in_norder, .last_shape_guard_tgt = -1,
        .active_recipe_k = -1, .recipe_off = -1, .recipe_shape_to = -1,
    };
    memcpy(st.order, rb->in_order, sizeof(st.order));

    for (uint32_t k = rb->start_k; k < nins; k++) {
        if (!mj_pea_inst_step_ins(&st, k)) {
            return 0;
        }
    }
    for (uint32_t k = 0; k < nins; k++) {
        if (mj_peai_is_obj_tag(tag[k]) && mj_ref_used_by_term(b, (_PyJitRef)k)) {
            return 0;
        }
    }
    rb->out_vslot_live = st.vslot_live;
    rb->out_loc_kind = st.loc_kind;
    rb->out_loc_idx = st.loc_idx;
    rb->out_cleared = st.cleared;
    rb->out_departed = st.departed;
    rb->out_shape = st.cur_shape;
    rb->out_filled = st.filled_mask;
    rb->out_norder = st.norder;
    memcpy(rb->out_order, st.order, sizeof(rb->out_order));
    rb->retired = st.retired;
    if (st.has_close_guard &&
        (rb->out_vslot_live ||
         st.cg_loc_kind != rb->out_loc_kind ||
         st.cg_loc_idx != rb->out_loc_idx ||
         st.cg_shape != rb->out_shape ||
         st.cg_filled != rb->out_filled ||
         st.cg_norder != rb->out_norder)) {
        return 0;
    }

    if (!st.retired && record_exits) {
        if (b->term == MJ_TERM_JUMP) {
            int32_t s = b->succ[0];
            int need_clone = 0;
            if (!mj_pea_inst_can_enter(ctx, s, &need_clone) ||
                !mj_pea_inst_add_blk(ctx, (uint32_t)s, 0, st.vslot_live,
                                     st.vslot_tpl, st.loc_kind, st.loc_idx,
                                     st.cleared, st.departed, st.cur_shape,
                                     st.filled_mask, st.norder, st.order)) {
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
                if (!mj_pea_inst_can_enter(ctx, s, &need_clone) ||
                    !mj_pea_inst_add_blk(ctx, (uint32_t)s, 0, st.vslot_live,
                                         st.vslot_tpl, st.loc_kind, st.loc_idx,
                                         st.cleared, st.departed, st.cur_shape,
                                         st.filled_mask, st.norder, st.order)) {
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
                    if (!mj_pea_inst_can_enter(ctx, s, &need_clone) ||
                        need_clone ||
                        !mj_pea_inst_add_blk(ctx, (uint32_t)s, 0, st.vslot_live,
                                             st.vslot_tpl, st.loc_kind, st.loc_idx,
                                             st.cleared, st.departed, st.cur_shape,
                                             st.filled_mask, st.norder, st.order)) {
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
mj_pea_inst_verify_region(MJPeaInstCtx *ctx)
{
    if (ctx->clone_blk_idx >= 0 && !ctx->blks[ctx->clone_blk_idx].retired) {
        return 0;
    }
    uint32_t reg_bids[MJ_PEA_LIST_MAX_BLOCKS];
    for (int i = 0; i < ctx->nblks; i++) {
        reg_bids[i] = ctx->blks[i].bid;
    }
    int32_t exit_tgts[MJ_MAX_GUARD_FIXUPS];
    for (int ei = 0; ei < ctx->nexits; ei++) {
        exit_tgts[ei] = ctx->exits[ei].exit_tgt;
    }
    for (int i = 1; i < ctx->nblks; i++) {
        if (i == ctx->clone_blk_idx) {
            continue;
        }
        uint32_t bid = ctx->blks[i].bid;
        /* If bid is a cold-rejoin (e.g. after inlined len(lst)), verify every
         * cold predecessor is only reachable from elided guards inside our region. */
        if (ctx->dt->is_cold_rejoin[bid] &&
            !mj_pea_cold_rejoin_is_dead(ctx->m, bid, reg_bids, ctx->nblks,
                                        exit_tgts, ctx->nexits)) {
            return 0;
        }
        for (uint32_t pi = ctx->dt->pred_off[bid];
             pi < ctx->dt->pred_off[bid + 1]; pi++) {
            uint32_t p = ctx->dt->pred_edges[pi];
            if (ctx->m->blocks[p].is_cold && ctx->dt->is_cold_rejoin[bid]) {
                continue;
            }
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
    if (ctx->nexits > 0 &&
        ctx->m->max_tpl_slots + (uint32_t)ctx->k + 1 > MJ_EBB_MAX_TPL) {
        return 0;
    }
    return 1;
}

static void
mj_pea_inst_emit_retire_closes(_PyJitIR *nir, int k_slots, uint8_t mask,
                               const uint16_t *attr_tpl, int64_t cimm)
{
    _PyJitIns zc = {
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
        .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    _PyJitRef zr = _PyJitIR_Emit(nir, &zc, NULL);
    for (int i = 0; i < k_slots; i++) {
        if (!(mask & (1u << i))) {
            continue;
        }
        _PyJitIns ld = {
            .op = _PyJIT_OP_trace_TplLoad, .rep = _PyJIT_REP_WORD,
            .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            .imm = (int64_t)attr_tpl[i],
        };
        _PyJitRef ar = _PyJitIR_Emit(nir, &ld, NULL);
        _PyJitIns st0 = {
            .op = _PyJIT_OP_trace_TplStore, .rep = _PyJIT_REP_NONE,
            .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            .imm = (int64_t)attr_tpl[i],
        };
        _PyJitIR_Emit(nir, &st0, &zr);
        _PyJitIns cl = {
            .op = _PyJIT_OP_own_Close, .rep = _PyJIT_REP_NONE,
            .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            .imm = cimm,
        };
        _PyJitIR_Emit(nir, &cl, &ar);
    }
}

static int
mj_pea_inst_emit_off_guard(MJPeaInstCtx *ctx, MJBlock *b, uint32_t bid,
                           _PyJitIR *nir, _PyJitRef mapped_off,
                           int64_t expected_off, int32_t tgt_bid)
{
    int ng = _PyMethodJit_AddGuard(ctx->m, b, tgt_bid);
    if (ng < 0) {
        return -1;
    }
    int found = 0;
    for (int ei = 0; ei < ctx->nexits; ei++) {
        if (ctx->exits[ei].bid == bid &&
            b->guard_targets[ctx->exits[ei].guard_idx] == tgt_bid) {
            if (ctx->nexits >= MJ_MAX_GUARD_FIXUPS) {
                return -1;
            }
            MJPeaInstExit copy = ctx->exits[ei];
            copy.guard_idx = (uint16_t)ng;
            ctx->exits[ctx->nexits++] = copy;
            found = 1;
            break;
        }
    }
    if (!found) {
        return -1;
    }
    _PyJitIns oc = {
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_I64,
        .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        .imm = expected_off,
    };
    _PyJitRef ocr = _PyJitIR_Emit(nir, &oc, NULL);
    _PyJitRef eq_a[2] = { mapped_off, ocr };
    _PyJitIns eq = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL,
        .nargs = 2, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef eqr = _PyJitIR_Emit(nir, &eq, eq_a);
    _PyJitIns gd = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE,
        .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = (uint16_t)ng, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitIR_Emit(nir, &gd, &eqr);
    return 0;
}

static int
mj_pea_inst_rebuild_block(MJPeaInstCtx *ctx, MJPeaInstBlk *rb,
                          const uint16_t *attr_tpl)
{
    MJMethod *m = ctx->m;
    MJBlock *b = &m->blocks[rb->bid];
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (old_n == 0) {
        return 0;
    }
    uint8_t *tag = _PyJitZone_Alloc(&m->zone, (size_t)old_n);
    uint8_t *is_const = _PyJitZone_Alloc(&m->zone, (size_t)old_n);
    int64_t *cval = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int64_t));
    _PyJitRef *g_oref = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    int64_t *g_oval = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int64_t));
    int32_t *g_otgt = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int32_t));
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    if (tag == NULL || is_const == NULL || cval == NULL ||
        g_oref == NULL || g_oval == NULL || g_otgt == NULL ||
        map == NULL || nir == NULL) {
        return -1;
    }
    if (!mj_pea_inst_classify_block(ctx, rb, tag, is_const, cval,
                                    g_oref, g_oval, g_otgt, 0)) {
        return -1;
    }
    if (rb->bid != ctx->init_bid && b->py_word >= 0) {
        b->no_ext_entry = 1;
        _PyMethodJit_HoistBodyGate(m, rb->bid, ctx->gate_host_bid);
    }

    for (uint32_t k = 0; k < old_n; k++) {
        map[k] = _PyJIT_NO_REF;
        const _PyJitIns *ins = &old_ir->ins[k];
        if (rb->bid == ctx->init_bid && (int32_t)k == ctx->tw_k) {
            _PyJitIns zc = {
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
            };
            _PyJitRef zr = _PyJitIR_Emit(nir, &zc, NULL);
            for (int i = 0; i < ctx->k; i++) {
                _PyJitIns st0 = {
                    .op = _PyJIT_OP_trace_TplStore, .rep = _PyJIT_REP_NONE,
                    .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                    .imm = (int64_t)attr_tpl[i],
                };
                _PyJitIR_Emit(nir, &st0, &zr);
            }
            map[k] = zr;
            continue;
        }
        if (rb->bid == ctx->init_bid && (int32_t)k == ctx->dup_k) {
            _PyJitIns zc = {
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
            };
            map[k] = _PyJitIR_Emit(nir, &zc, NULL);
            continue;
        }
        if (k < rb->start_k) {
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef na[_PyJIT_MAX_ARGS];
            for (int i = 0; i < ins->nargs; i++) {
                na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
            }
            _PyJitIns cp = *ins;
            if (cp.keeper < old_n) cp.keeper = map[cp.keeper];
            map[k] = _PyJitIR_Emit(nir, &cp, ins->nargs ? na : NULL);
            continue;
        }
        if ((int32_t)k == rb->close_k) {
            mj_pea_inst_emit_retire_closes(
                nir, ctx->k, rb->ret_filled_mask, attr_tpl, ins->imm);
            continue;
        }
        if (g_oref[k] != _PyJIT_NO_REF && g_otgt[k] >= 0) {
            if (mj_pea_inst_emit_off_guard(ctx, b, rb->bid, nir, map[g_oref[k]],
                                           g_oval[k], g_otgt[k]) < 0) {
                return -1;
            }
            continue;
        }
        if ((int32_t)k == rb->clr_store_k ||
            tag[k] == MJ_PEAI_TAG_IOBJ || tag[k] == MJ_PEAI_TAG_IIVPTR ||
            tag[k] == MJ_PEAI_TAG_DROP_CLOSE ||
            tag[k] == MJ_PEAI_TAG_RECIPE_DEAD ||
            (tag[k] >= MJ_PEAI_TAG_ISLOT0 &&
             tag[k] < MJ_PEAI_TAG_ISLOT0 + MJ_PEA_INST_MAX_ATTRS)) {
            continue;
        }
        if (tag[k] == MJ_PEAI_TAG_IWORD || tag[k] == MJ_PEAI_TAG_NULL_WORD) {
            _PyJitIns zc = {
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
            };
            map[k] = _PyJitIR_Emit(nir, &zc, NULL);
            continue;
        }
        if (tag[k] == MJ_PEAI_TAG_ITYPE || tag[k] == MJ_PEAI_TAG_ITVER ||
            tag[k] == MJ_PEAI_TAG_IBASIC || tag[k] == MJ_PEAI_TAG_ISHAPE ||
            tag[k] == MJ_PEAI_TAG_TRUE) {
            uint8_t rep = (tag[k] == MJ_PEAI_TAG_ITYPE) ? _PyJIT_REP_PTR :
                          (tag[k] == MJ_PEAI_TAG_TRUE) ? _PyJIT_REP_BOOL :
                                                         _PyJIT_REP_I64;
            _PyJitIns cc = {
                .op = _PyJIT_OP_trace_Const, .rep = rep,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = cval[k],
            };
            map[k] = _PyJitIR_Emit(nir, &cc, NULL);
            continue;
        }
        if (tag[k] >= MJ_PEAI_TAG_LOAD_A0 &&
            tag[k] < MJ_PEAI_TAG_LOAD_A0 + MJ_PEA_INST_MAX_ATTRS) {
            int ai = (int)(tag[k] - MJ_PEAI_TAG_LOAD_A0);
            _PyJitIns ld = {
                .op = _PyJIT_OP_trace_TplLoad, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)attr_tpl[ai],
            };
            map[k] = _PyJitIR_Emit(nir, &ld, NULL);
            continue;
        }
        if (tag[k] >= MJ_PEAI_TAG_INIT_A0 &&
            tag[k] < MJ_PEAI_TAG_INIT_A0 + MJ_PEA_INST_MAX_ATTRS) {
            int ai = (int)(tag[k] - MJ_PEAI_TAG_INIT_A0);
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef nv = (oa[1] < old_n) ? map[oa[1]] : oa[1];
            _PyJitIns st = {
                .op = _PyJIT_OP_trace_TplStore, .rep = _PyJIT_REP_NONE,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)attr_tpl[ai],
            };
            _PyJitIR_Emit(nir, &st, &nv);
            _PyJitIns zc = {
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
            };
            map[k] = _PyJitIR_Emit(nir, &zc, NULL);
            continue;
        }
        if (tag[k] >= MJ_PEAI_TAG_SWAP_A0 &&
            tag[k] < MJ_PEAI_TAG_SWAP_A0 + MJ_PEA_INST_MAX_ATTRS) {
            int ai = (int)(tag[k] - MJ_PEAI_TAG_SWAP_A0);
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef nv = (oa[1] < old_n) ? map[oa[1]] : oa[1];
            _PyJitIns ld = {
                .op = _PyJIT_OP_trace_TplLoad, .rep = _PyJIT_REP_WORD,
                .nargs = 0, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)attr_tpl[ai],
            };
            map[k] = _PyJitIR_Emit(nir, &ld, NULL);
            _PyJitIns st = {
                .op = _PyJIT_OP_trace_TplStore, .rep = _PyJIT_REP_NONE,
                .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)attr_tpl[ai],
            };
            _PyJitIR_Emit(nir, &st, &nv);
            continue;
        }
        if (tag[k] == MJ_PEAI_TAG_CLOSE_DEFER ||
            tag[k] == MJ_PEAI_TAG_CLOSE_GUARD) {
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef nv = (oa[0] < old_n) ? map[oa[0]] : oa[0];
            _PyJitIns cp = *ins;
            cp.imm = _PyJIT_CLOSE_NODRAIN;
            if (cp.keeper < old_n) cp.keeper = map[cp.keeper];
            map[k] = _PyJitIR_Emit(nir, &cp, &nv);
            if (tag[k] == MJ_PEAI_TAG_CLOSE_GUARD) {
                int32_t dbid = mj_pea_make_drain_interpret_block(
                    m, (uint32_t)cval[k]);
                if (dbid < 0) return -1;
                b = &m->blocks[rb->bid];
                int ng = _PyMethodJit_AddGuard(m, b, dbid);
                if (ng < 0) return -1;
                if (ctx->nexits >= MJ_MAX_GUARD_FIXUPS) return -1;
                MJPeaInstExit ex = {
                    .bid = rb->bid, .guard_idx = (uint16_t)ng,
                    .exit_tgt = dbid,
                    .vslot_live = 0, .vslot_tpl = rb->in_vslot_tpl,
                    .loc_kind = rb->out_loc_kind, .loc_idx = rb->out_loc_idx,
                    .cur_shape = rb->out_shape, .filled_mask = rb->out_filled,
                    .norder = rb->out_norder, .close_only = 0,
                };
                memcpy(ex.order, rb->out_order, sizeof(ex.order));
                ctx->exits[ctx->nexits++] = ex;
                if (mj_pea_emit_drain_guard(nir, (uint16_t)ng) < 0) {
                    return -1;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
            _PyJitRef cond = _PyJitIR_Operands(old_ir, ins)[0];
            if (cond < k && (tag[cond] == MJ_PEAI_TAG_TRUE ||
                             (is_const[cond] && cval[cond] != 0))) {
                continue;
            }
        }
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns cp = *ins;
        if (cp.keeper < old_n) cp.keeper = map[cp.keeper];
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
    mj_pea_remap_close_ips(b, map, old_n);
    if (rb->const_branch_succ >= 0 && b->term == MJ_TERM_BRANCH) {
        b->term = MJ_TERM_JUMP;
        b->succ[0] = rb->const_branch_succ;
        b->succ[1] = -1;
    }
    return 0;
}

static int
mj_pea_inst_emit_cold_mat(MJPeaInstCtx *ctx, const uint16_t *attr_tpl,
                          uint16_t mat_slot)
{
    MJMethod *m = ctx->m;
    if (ctx->nexits == 0) {
        return 0;
    }
    int32_t oom_bid = -1;
    int64_t tp_word = (int64_t)_PyValue_Word(
        PyValue_FromObjectBorrow((PyObject *)ctx->tp));

    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaInstExit *ge = &ctx->exits[ei];
        int32_t orig_tgt = ge->exit_tgt;
        if (ge->close_only) {
            int32_t cbid = mj_pea_emit_close_only_stub(
                m, ctx->k, ge->filled_mask, attr_tpl, orig_tgt);
            if (cbid < 0) {
                return -1;
            }
            m->blocks[ge->bid].guard_targets[ge->guard_idx] = cbid;
            continue;
        }
        if (oom_bid < 0) {
            int32_t raise_tgt = -1;
            if (mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                      &raise_tgt) < 0) {
                return -1;
            }
            oom_bid = mj_pea_emit_close_only_stub(
                m, ctx->k, (uint8_t)((1u << ctx->k) - 1u), attr_tpl, raise_tgt);
            if (oom_bid < 0) {
                return -1;
            }
        }
        uint64_t meta = ((uint64_t)(ge->norder & 0xFu)) |
                        ((uint64_t)ge->cur_shape << 4);
        for (int j = 0; j < (int)ge->norder; j++) {
            meta |= ((uint64_t)(ge->order[j] & 0x7u)) << (12 + j * 3);
        }
        PyValue meta_v = PyValue_FromInt64((int64_t)meta);
        int32_t alloc_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (alloc_bid < 0 || init_bid < 0) {
            return -1;
        }
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, alloc_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef fn_c = _PyMethodJit_BeConst(
            &abe, _PyJIT_REP_PTR,
            (int64_t)(uintptr_t)(void (*)(void))mj_pea_alloc_shaped_instance);
        _PyJitRef tp_c = _PyMethodJit_BeConst(&abe, _PyJIT_REP_WORD, tp_word);
        _PyJitRef mt_c = _PyMethodJit_BeConst(
            &abe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(meta_v));
        MJBlock *ab = &m->blocks[alloc_bid];
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_call_CValue1;
        ab->u.cases.call_args[0] = fn_c;
        ab->u.cases.call_args[1] = tp_c;
        ab->u.cases.call_args[2] = mt_c;
        ab->u.cases.call_nargs = 3;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.ncases = 2;
        ab->u.cases.drain_after = 0;
        ab->u.cases.payload_slot[0] = (int16_t)mat_slot;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;
        ab->succ[0] = init_bid;
        ab->succ[1] = oom_bid;

        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, init_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef ow = _PyMethodJit_BeLoadTpl(&ibe, mat_slot, _PyJIT_REP_WORD);
        _PyJitRef oo = _PyMethodJit_BeEmitUnary(
            &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, ow);
        _PyJitRef z = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_WORD, 0);
        for (int i = 0; i < ctx->k; i++) {
            if (!(ge->filled_mask & (1u << i))) {
                continue;
            }
            _PyJitRef av = _PyMethodJit_BeLoadTpl(&ibe, attr_tpl[i], _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(&ibe, attr_tpl[i], z);
            _PyJitRef sa[2] = {oo, av};
            (void)_PyMethodJit_BeEmitOp(
                &ibe, _PyJIT_OP_mem_Store64, _PyJIT_REP_NONE, 0,
                (int64_t)(24 + i * 8), sa, 2);
        }
        if (ge->vslot_live) {
            _PyJitRef dup_w = _PyMethodJit_BeDup(&ibe, ow);
            _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)ge->vslot_tpl, ow);
            if (ge->loc_kind == MJ_PEA_LOC_FRAME) {
                _PyMethodJit_BeStoreHome(&ibe, ge->loc_idx, dup_w);
            }
            else {
                _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)ge->loc_idx, dup_w);
            }
        }
        else if (ge->loc_kind == MJ_PEA_LOC_FRAME) {
            _PyMethodJit_BeStoreHome(&ibe, ge->loc_idx, ow);
        }
        else {
            _PyMethodJit_BeStoreTpl(&ibe, (uint16_t)ge->loc_idx, ow);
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

static int
mj_pea_inst_commit(MJPeaInstCtx *ctx)
{
    MJMethod *m = ctx->m;
    uint16_t attr_tpl[MJ_PEA_INST_MAX_ATTRS];
    for (int i = 0; i < ctx->k; i++) {
        attr_tpl[i] = (uint16_t)(m->max_tpl_slots++);
    }
    uint16_t mat_slot = (uint16_t)(m->max_tpl_slots++);

    /* 1. Rewrite producer P: drop MJ_TERM_ALLOC_INIT -> MJ_TERM_JUMP(init_bid). */
    MJBlock *P = &m->blocks[ctx->prod_bid];
    P->term = MJ_TERM_JUMP;
    P->succ[0] = (int32_t)ctx->init_bid;
    P->succ[1] = -1;

    /* 2. Clone external-entry retiring consumer block if needed. */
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

    /* 3. Rewrite all blocks in region. */
    for (int i = 0; i < ctx->nblks; i++) {
        if (mj_pea_inst_rebuild_block(ctx, &ctx->blks[i], attr_tpl) < 0) {
            return -1;
        }
    }

    /* 4. Emit cold materialization stubs (also handles any added offset guards). */
    if (mj_pea_inst_emit_cold_mat(ctx, attr_tpl, mat_slot) < 0) {
        return -1;
    }
    m->pea_tuples_sunk++;
    return 1;
}

static int
mj_pea_sink_instances(MJMethod *m, const MJDomTree *in_dt)
{
    if (m->code == NULL || m->nblocks < 2) {
        return 0;
    }
    int any_sunk = 0;
    for (int round = 0; round < 16; round++) {
        int has_cand = 0;
        for (uint32_t bi = 0; bi < m->nblocks; bi++) {
            if (!m->blocks[bi].is_cold &&
                m->blocks[bi].term == MJ_TERM_ALLOC_INIT) {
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
            MJPeaInstCtx ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.m = m;
            ctx.dt = dt;
            ctx.pred_count = pred_count;
            ctx.is_entry_blk = is_entry_blk;
            if (!mj_pea_inst_parse_init(&ctx, bi)) {
                continue;
            }
            uint32_t start_k = (uint32_t)(
                ctx.fn_pub_k > ctx.vslot_k ? ctx.fn_pub_k : ctx.vslot_k) + 1;
            uint8_t empty_ord[MJ_PEA_INST_MAX_ATTRS] = {0};
            if (!mj_pea_inst_add_blk(&ctx, ctx.init_bid, start_k,
                                     1, ctx.vslot_tpl, MJ_PEA_LOC_FRAME,
                                     (int16_t)ctx.fn_slot, 0, 0, 0, 0, 0,
                                     empty_ord)) {
                continue;
            }
            int ok = 1;
            for (int idx = 0; idx < ctx.nblks && ok; idx++) {
                uint32_t nins = m->blocks[ctx.blks[idx].bid].ir->nins;
                uint8_t tag_s[256], ic_s[256];
                int64_t cv_s[256], gov_s[256];
                _PyJitRef gor_s[256];
                int32_t got_s[256];
                uint8_t *tag = nins <= 256 ? tag_s : _PyJitZone_Alloc(&m->zone, nins);
                uint8_t *ic = nins <= 256 ? ic_s : _PyJitZone_Alloc(&m->zone, nins);
                int64_t *cv = nins <= 256 ? cv_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(int64_t));
                _PyJitRef *gor = nins <= 256 ? gor_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(_PyJitRef));
                int64_t *gov = nins <= 256 ? gov_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(int64_t));
                int32_t *got = nins <= 256 ? got_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(int32_t));
                if (tag == NULL || ic == NULL || cv == NULL ||
                    gor == NULL || gov == NULL || got == NULL) {
                    return -1;
                }
                if (!mj_pea_inst_classify_block(&ctx, &ctx.blks[idx],
                                                tag, ic, cv, gor, gov, got, 1)) {
                    ok = 0;
                }
            }
            if (!ok || !mj_pea_inst_verify_region(&ctx)) {
                continue;
            }
            int r = mj_pea_inst_commit(&ctx);
            if (r < 0) {
                return -1;
            }
            if (r > 0) {
                any_sunk = 1;
                sunk_this_round = 1;
                break;
            }
        }
        if (!sunk_this_round) {
            break;
        }
    }
    return any_sunk;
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
    const MJDomTree *cur_dt = any_sunk ? NULL : in_dt;
    int r_inst = mj_pea_sink_instances(m, cur_dt);
    if (r_inst < 0) {
        return -1;
    }
    if (r_inst > 0) {
        any_sunk = 1;
        cur_dt = NULL;
    }
    int r_list = mj_pea_sink_lists(m, cur_dt);
    if (r_list < 0) {
        return -1;
    }
    if (r_list > 0) {
        any_sunk = 1;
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
