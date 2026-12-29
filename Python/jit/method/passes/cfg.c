/*
 * Atomic CFG rewriter (mj_cfg_*), explicit virtual-iterator and 2D buffer-lease
 * region tracking (MJRegion), canonical reachability and external-entry queries,
 * empty-jump threading, empty-exit deduplication, and constant TplStore jump
 * folding for the Method JIT.
 *
 * All pass-layer writes to succ[], guard_targets[], entry_block, no_ext_entry,
 * and block terminators route through _PyMethodCfg_* / mj_cfg_* here so
 * m->cfg->cfg_epoch, target bounds, MJRegion membership, and viter/lease exit
 * sealing stay synchronized by construction.
 *
 * _PyMethodCfg_ComputeReachable and _PyMethodCfg_CollectExtEntries define the
 * single source of truth for executable reachability and external word entries
 * shared by dom.c, rc.c, known_zero.c, sink_copies.c, and verify.c.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_FINALIZERS_PENDING_BIT, _PY_EVAL_LOOP_SWITCH_BIT
#include "pycore_ir_outcomes.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#include "opt.h"
#define PYJIT_ALLOW_CFG_IMPL
#include "cfg_impl.h"
#undef PYJIT_ALLOW_CFG_IMPL

/* ---- Block allocation, guard management, and read/write CFG accessors ---- */

static inline MJBlock *
mj_cfg_blk_mut(MJMethod *m, JitBlockId bid)
{
    assert(m != NULL && bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    return &m->cfg->blocks[bid.v];
}

static inline const MJBlock *
mj_cfg_blk(const MJMethod *m, JitBlockId bid)
{
    assert(m != NULL && bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    return &m->cfg->blocks[bid.v];
}

static inline int
mj_cfg_block_nsucc_raw(const MJBlock *b)
{
    const MJTermSpec *spec = mj_term_spec(b->term);
    if (spec->succ_kind == MJ_TERM_SUCC_CASES) {
        int n = (int)b->u.cases.ncases;
        return n <= MJ_MAX_CASES ? n : MJ_MAX_CASES;
    }
    return (int)spec->nsucc_min;
}

static uint32_t
mj_initial_blocks_cap(const MJMethod *m)
{
    uint32_t est = 0;
    if (m->exec != NULL && m->exec->jit_state.est_blocks > 0) {
        uint32_t base = (uint32_t)m->exec->jit_state.est_blocks;
        /* Reserve ~15% headroom above the pre-expansion estimate so typical
         * compilations complete without growing m->cfg->blocks during expansion. */
        est = base + (base >> 3) + 16u;
    }
    else {
        uint32_t nw = m->nwords;
        est = (nw <= 2048u) ? (nw * 3u + 16u) : 6144u;
    }
    if (est < 32u) {
        est = 32u;
    }
    else if (est > MJ_BUDGET_MAX_BLOCKS) {
        est = MJ_BUDGET_MAX_BLOCKS;
    }
    est = (est + 31u) & ~31u;
    return est;
}

static int32_t
mj_cfg_alloc_block_raw(MJMethod *m, int32_t py_word, uint8_t is_cold)
{
    if (m->failed) {
        return -1;
    }
    if (!m->budget.suspended && m->budget.max_blocks != 0 &&
        m->cfg->nblocks >= m->budget.max_blocks)
    {
        m->budget.exhausted = 1;
        m->failed = 1;
        return -1;
    }
    if (m->cfg->nblocks == m->cfg->blocks_cap) {
        uint32_t want;
        if (m->cfg->blocks_cap == 0) {
            want = mj_initial_blocks_cap(m);
        }
        else if (m->cfg->blocks_cap <= UINT32_MAX / 2u) {
            want = m->cfg->blocks_cap * 2u;
        }
        else {
            m->failed = 1;
            return -1;
        }
        size_t want_n = (size_t)want;
        if (want_n > SIZE_MAX / sizeof(MJBlock)) {
            m->failed = 1;
            return -1;
        }
        /* Each newly live MJBlock is zeroed immediately below, so leave unused
         * tail capacity uninitialized to avoid touching pages unnecessarily. */
        MJBlock *more = _PyJitZone_GrowRaw(&m->zone, m->cfg->blocks,
                                           (size_t)m->cfg->blocks_cap * sizeof(MJBlock),
                                           want_n * sizeof(MJBlock));
        if (more == NULL) {
            m->failed = 1;
            return -1;
        }
        m->cfg->blocks = more;
        m->cfg->blocks_cap = want;
    }
    uint32_t id = m->cfg->nblocks++;
    MJBlock *b = &m->cfg->blocks[id];
    memset(b, 0, sizeof(*b));
    b->id = id;
    b->py_word = py_word;
    b->is_cold = is_cold;
    b->ir_dirty = 1;
    b->fast_ret_slot0 = -1;
    b->fast_ret_slot1 = -1;
    b->fast_t2_bid = -1;
    b->viter_mat_id = -1;
    b->viter_hdr_id = -1;
    for (int i = 0; i < MJ_MAX_CASES; i++) {
        b->succ[i] = -1;
    }
    b->ir = _PyJitIR_New(&m->zone, 0);
    if (b->ir == NULL) {
        m->failed = 1;
        return -1;
    }
    _PyJitIR_SetLocTab(b->ir, m->loctab);
    mj_cfg_bump_epoch(m);
    return (int32_t)id;
}

static void mj_cfg_on_edge_written(MJMethod *m, int32_t from_bid,
                                   int32_t *target_io);

int
_PyMethodCfg_Init(MJMethod *m)
{
    MJCfgStore *cfg = _PyJitZone_Alloc(&m->zone, sizeof(MJCfgStore));
    if (cfg == NULL) {
        m->failed = 1;
        return -1;
    }
    m->cfg = cfg;
    return 0;
}

uint32_t
_PyMethodCfg_NumBlocks(const MJMethod *m)
{
    return (m != NULL && m->cfg != NULL) ? m->cfg->nblocks : 0u;
}

uint32_t
_PyMethodCfg_Epoch(const MJMethod *m)
{
    return (m != NULL && m->cfg != NULL) ? m->cfg->cfg_epoch : 0u;
}

void
_PyMethodCfg_BumpEpoch(MJMethod *m)
{
    assert(m != NULL && m->cfg != NULL);
    mj_cfg_bump_epoch(m);
}

int
_PyMethodCfg_HasPendingSeals(const MJMethod *m)
{
    if (m == NULL || m->cfg == NULL) {
        return 0;
    }
    return m->cfg->regions.viter_seal_pending ||
           m->cfg->regions.lease_seal_pending;
}

const uint32_t *
_PyMethodCfg_ViterMaskTable(const MJMethod *m, uint32_t *out_cap)
{
    if (m == NULL || m->cfg == NULL || !m->cfg->regions.synced) {
        if (out_cap != NULL) {
            *out_cap = 0u;
        }
        return NULL;
    }
    if (out_cap != NULL) {
        *out_cap = m->cfg->regions.block_cap;
    }
    return m->cfg->regions.block_viter_mask;
}

const _PyJitIR *
_PyMethodCfg_BlockIR(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->ir;
}

_PyJitIR *
_PyMethodCfg_BlockIRMut(MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk_mut(m, bid)->ir;
}

void
_PyMethodCfg_ReplaceIR(MJMethod *m, JitBlockId bid, _PyJitIR *new_ir)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->ir = new_ir;
    b->ir_dirty = 1;
}

int
_PyMethodCfg_IsIRDirty(const MJMethod *m, JitBlockId bid)
{
    return (int)mj_cfg_blk(m, bid)->ir_dirty;
}

void
_PyMethodCfg_MarkIRDirty(MJMethod *m, JitBlockId bid)
{
    mj_cfg_blk_mut(m, bid)->ir_dirty = 1;
}

void
_PyMethodCfg_ClearIRDirty(MJMethod *m, JitBlockId bid)
{
    mj_cfg_blk_mut(m, bid)->ir_dirty = 0;
}

MJTermUseIter
_PyMethodCfg_TermUses(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    MJTermUseIter it;
    it.index = 0;
    it.count = 0;
#define MJ_TERM_EMIT_VAL(slot) (it.refs[it.count++] = (slot))
    MJ_TERM_VISIT_REFS(b, MJ_TERM_EMIT_VAL);
#undef MJ_TERM_EMIT_VAL
    assert(it.count <= MJ_MAX_TERM_REFS);
    return it;
}

static int
mj_cfg_block_visit_roots(const void *owner, JitVisitRefFn visit, void *ctx)
{
    const MJBlock *b = (const MJBlock *)owner;
    MJTermUseIter tit = {0};
#define MJ_TERM_EMIT_VAL(slot) (tit.refs[tit.count++] = (slot))
    MJ_TERM_VISIT_REFS(b, MJ_TERM_EMIT_VAL);
#undef MJ_TERM_EMIT_VAL
    _PyJitRef tr;
    while (mj_term_use_next(&tit, &tr)) {
        if (visit(ctx, tr, JIT_ROOT_TERM) < 0) {
            return -1;
        }
    }
    return 0;
}

typedef struct {
    _PyJitRef mapped[MJ_MAX_TERM_REFS];
    int count;
} MJPreparedTermRemap;

static int
mj_cfg_block_prepare_remap(const void *owner, const JitRemap *remap,
                           void **out_prepared)
{
    const MJBlock *b = (const MJBlock *)owner;
    MJTermUseIter tit = {0};
#define MJ_TERM_EMIT_VAL(slot) (tit.refs[tit.count++] = (slot))
    MJ_TERM_VISIT_REFS(b, MJ_TERM_EMIT_VAL);
#undef MJ_TERM_EMIT_VAL
    MJPreparedTermRemap *prep = _PyJitZone_Alloc(_PyJitIR_Zone(b->ir),
                                                 sizeof(MJPreparedTermRemap));
    if (prep == NULL) {
        return -1;
    }
    prep->count = tit.count;
    for (int i = 0; i < tit.count; i++) {
        _PyJitRef r = tit.refs[i];
        if (r < remap->old_n) {
            _PyJitRef mref = _PyJitRemap_Value(remap, r);
            assert(mref != _PyJIT_NO_REF);
            prep->mapped[i] = mref;
        }
        else {
            prep->mapped[i] = r;
        }
    }
    *out_prepared = prep;
    return 0;
}

static void
mj_cfg_block_commit_remap(void *owner, void *prepared)
{
    MJBlock *b = (MJBlock *)owner;
    const MJPreparedTermRemap *prep = (const MJPreparedTermRemap *)prepared;
    if (prep == NULL) {
        return;
    }
    _PyJitRef *refs[MJ_MAX_TERM_REFS];
    int n = mj_block_term_refs(b, refs);
    assert(n == prep->count);
    for (int i = 0; i < n; i++) {
        *refs[i] = prep->mapped[i];
    }
}

static void
mj_cfg_block_replace_ref(void *owner, _PyJitRef old_r, _PyJitRef new_r)
{
    MJBlock *b = (MJBlock *)owner;
    _PyJitRef *refs[MJ_MAX_TERM_REFS];
    int n = mj_block_term_refs(b, refs);
    for (int i = 0; i < n; i++) {
        if (*refs[i] == old_r) {
            *refs[i] = new_r;
        }
    }
}

static const JitBoundaryOps mj_block_boundary_ops = {
    .visit_roots = mj_cfg_block_visit_roots,
    .prepare_remap = mj_cfg_block_prepare_remap,
    .commit_remap = mj_cfg_block_commit_remap,
    .abort_remap = NULL,
    .replace_ref = mj_cfg_block_replace_ref,
};

typedef struct {
    MJMethod *m;
    JitBlockId bid;
} MJBlockRwCtx;

static int
mj_cfg_rw_visit_roots(const void *owner, JitVisitRefFn visit, void *ctx)
{
    const MJBlockRwCtx *c = (const MJBlockRwCtx *)owner;
    return mj_cfg_block_visit_roots(mj_cfg_blk(c->m, c->bid), visit, ctx);
}

static int
mj_cfg_rw_prepare_remap(const void *owner, const JitRemap *remap,
                        void **out_prepared)
{
    const MJBlockRwCtx *c = (const MJBlockRwCtx *)owner;
    return mj_cfg_block_prepare_remap(mj_cfg_blk(c->m, c->bid), remap,
                                      out_prepared);
}

static void
mj_cfg_rw_commit_remap(void *owner, void *prepared)
{
    MJBlockRwCtx *c = (MJBlockRwCtx *)owner;
    mj_cfg_block_commit_remap(mj_cfg_blk_mut(c->m, c->bid), prepared);
}

static void
mj_cfg_rw_replace_ref(void *owner, _PyJitRef old_r, _PyJitRef new_r)
{
    MJBlockRwCtx *c = (MJBlockRwCtx *)owner;
    mj_cfg_block_replace_ref(mj_cfg_blk_mut(c->m, c->bid), old_r, new_r);
}

static void
mj_cfg_rw_publish_ir(void *owner, _PyJitIR *new_ir)
{
    MJBlockRwCtx *c = (MJBlockRwCtx *)owner;
    MJBlock *b = mj_cfg_blk_mut(c->m, c->bid);
    b->ir = new_ir;
    b->ir_dirty = 1;
}

static void
mj_cfg_rw_mark_dirty(void *owner)
{
    MJBlockRwCtx *c = (MJBlockRwCtx *)owner;
    MJBlock *b = mj_cfg_blk_mut(c->m, c->bid);
    b->ir_dirty = 1;
}

static const JitBoundaryOps mj_block_rw_ops = {
    .visit_roots = mj_cfg_rw_visit_roots,
    .prepare_remap = mj_cfg_rw_prepare_remap,
    .commit_remap = mj_cfg_rw_commit_remap,
    .abort_remap = NULL,
    .replace_ref = mj_cfg_rw_replace_ref,
    .publish_ir = mj_cfg_rw_publish_ir,
    .mark_dirty = mj_cfg_rw_mark_dirty,
};

JitRewriter *
_PyMethodCfg_BeginRewrite(MJMethod *m, JitBlockId bid, JitRwMode mode)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    MJBlockRwCtx *ctx = _PyJitZone_Alloc(&m->zone, sizeof(*ctx));
    if (ctx == NULL) {
        m->failed = 1;
        return NULL;
    }
    ctx->m = m;
    ctx->bid = bid;
    JitRwHost host = {
        .boundary = &mj_block_rw_ops,
        .boundary_ctx = ctx,
        .an = NULL,
        .zone = &m->zone,
        .inplace = (uint8_t)(mode == JIT_RW_EDIT ? 1 : 0),
        .copy_snaps = (uint8_t)(mode == JIT_RW_REBUILD ? 1 : 0),
        .track_work = 0,
        .track_members = 0,
        .dirty_flag = NULL,
        .target_ir = NULL,
    };
    return _PyJitRw_Begin(b->ir, mode, &host);
}

void
_PyMethodCfg_RemapTermRefs(MJMethod *m, JitBlockId bid, const JitRemap *remap)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    _PyJitRef *refs[MJ_MAX_TERM_REFS];
    int n = mj_block_term_refs(b, refs);
    for (int i = 0; i < n; i++) {
        if (*refs[i] < remap->old_n) {
            _PyJitRef mapped = _PyJitRemap_Value(remap, *refs[i]);
            assert(mapped != _PyJIT_NO_REF);
            *refs[i] = mapped;
        }
    }
}

static int
mj_cfg_compact_is_removable(const _PyJitIR *ir, uint32_t k, void *ctx)
{
    (void)ctx;
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->snap != _PyJIT_NO_SNAP || ins->own != _PyJIT_OWN_NONE) {
        return 0;
    }
    if (ins->op == _PyJIT_OP_core_Const) {
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    return info->lowering == _PyJIT_LOWER_MACHINE &&
           ins->rep != _PyJIT_REP_NONE &&
           !_PyJitOp_IsBlockPrelude(ins->op) &&
           ins->op != _PyJIT_OP_core_Slot &&
           !_PyJitOp_IsDceRoot(ins->op) &&
           !_PyJitOp_IsRc(ins->op) &&
           (info->effects & ~_PyJIT_EFFECT_reads) == 0;
}

int
_PyMethodCfg_CompactBlockIR(MJMethod *m, JitBlockId bid)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->ir_dirty = 0;
    _PyJitIR *ir = b->ir;
    uint32_t nins = _PyJitIR_NIns(ir);
    if (ir == NULL || nins == 0 ||
        _PyJitIR_NHomes(ir) != 0 || _PyJitIR_NReleases(ir) != 0)
    {
        return 0;
    }
    uint8_t dead_s[256];
    uint8_t *dead = (nins <= 256u)
        ? dead_s : _PyJitZone_Alloc(&m->zone, (size_t)nins);
    if (dead == NULL) {
        return 0;
    }
    uint32_t ndead = 0;
    if (_PyJitIR_MarkDead(ir, &mj_block_boundary_ops, b,
                          mj_cfg_compact_is_removable, NULL, NULL,
                          dead, &ndead) < 0 || ndead == 0)
    {
        return 0;
    }
    JitRemap remap;
    if (_PyJitIR_CompactInPlace(ir, dead, &remap) < 0) {
        return 0;
    }
    _PyMethodCfg_RemapTermRefs(m, bid, &remap);
    return 1;
}

int
_PyMethodCfg_RefOnlyUsedBy(const MJMethod *m, JitBlockId bid,
                           _PyJitRef r, uint32_t only_k)
{
    if (mj_ref_used_by_term(m, bid, r)) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(mj_cfg_blk(m, bid)->ir);
    for (uint32_t k = (uint32_t)r + 1; k < sp.n; k++) {
        if (k == only_k) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->keeper == r) {
            return 0;
        }
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] == r) {
                return 0;
            }
        }
    }
    return 1;
}

int32_t
_PyMethodCfg_PyWord(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->py_word;
}

void
_PyMethodCfg_SetPyWord(MJMethod *m, JitBlockId bid, int32_t py_word)
{
    mj_cfg_blk_mut(m, bid)->py_word = py_word;
}

int
_PyMethodCfg_IsCold(const MJMethod *m, JitBlockId bid)
{
    return (int)mj_cfg_blk(m, bid)->is_cold;
}

void
_PyMethodCfg_SetCold(MJMethod *m, JitBlockId bid, uint8_t is_cold)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    if (b->is_cold != is_cold) {
        b->is_cold = is_cold;
        mj_cfg_bump_epoch(m);
    }
}

int
_PyMethodCfg_HasBodyGate(const MJMethod *m, JitBlockId bid)
{
    return (int)mj_cfg_blk(m, bid)->has_body_gate;
}

void
_PyMethodCfg_SetBodyGate(MJMethod *m, JitBlockId bid, uint8_t has_body_gate)
{
    mj_cfg_blk_mut(m, bid)->has_body_gate = has_body_gate;
}

int
_PyMethodCfg_NoExtEntry(const MJMethod *m, JitBlockId bid)
{
    return (int)mj_cfg_blk(m, bid)->no_ext_entry;
}

int
_PyMethodCfg_HasViterDivert(const MJMethod *m, JitBlockId bid)
{
    return (int)mj_cfg_blk(m, bid)->has_viter_divert;
}

JitBlockId
_PyMethodCfg_ViterDivertBid(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    return b->has_viter_divert ? jit_block_id(b->viter_divert_bid) : JIT_BLOCK_NONE;
}

void
_PyMethodCfg_SetViterDivert(MJMethod *m, JitBlockId bid, JitBlockId divert_bid)
{
    assert(divert_bid.v >= 0 && (uint32_t)divert_bid.v < m->cfg->nblocks);
    int32_t tgt = divert_bid.v;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    if (!b->has_viter_divert || b->viter_divert_bid != tgt) {
        b->has_viter_divert = 1;
        b->viter_divert_bid = tgt;
        mj_cfg_bump_epoch(m);
    }
}

void
_PyMethodCfg_ClearViterDivert(MJMethod *m, JitBlockId bid)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    if (b->has_viter_divert) {
        b->has_viter_divert = 0;
        b->viter_divert_bid = 0;
        mj_cfg_bump_epoch(m);
    }
}

int8_t
_PyMethodCfg_ViterMatId(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->viter_mat_id;
}

void
_PyMethodCfg_SetViterMatId(MJMethod *m, JitBlockId bid, int8_t vid)
{
    mj_cfg_blk_mut(m, bid)->viter_mat_id = vid;
}

int8_t
_PyMethodCfg_ViterHdrId(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->viter_hdr_id;
}

void
_PyMethodCfg_SetViterHdrId(MJMethod *m, JitBlockId bid, int8_t vid)
{
    mj_cfg_blk_mut(m, bid)->viter_hdr_id = vid;
}

uint8_t
_PyMethodCfg_LoopDepth(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->loop_depth;
}

int16_t
_PyMethodCfg_LoopId(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->loop_id;
}

JitLocId
_PyMethodCfg_TermLoc(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->term_loc;
}

void
_PyMethodCfg_SetTermLoc(MJMethod *m, JitBlockId bid, JitLocId loc)
{
    mj_cfg_blk_mut(m, bid)->term_loc = loc;
}

MJFastRetInfo
_PyMethodCfg_FastRet(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    return (MJFastRetInfo){
        .kind = b->has_fast_ret,
        .slot0 = b->fast_ret_slot0,
        .slot1 = b->fast_ret_slot1,
    };
}

void
_PyMethodCfg_SetFastRet(MJMethod *m, JitBlockId bid, uint8_t kind,
                        int16_t slot0, int16_t slot1)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->has_fast_ret = kind;
    b->fast_ret_slot0 = slot0;
    b->fast_ret_slot1 = slot1;
}

uint8_t
_PyMethodCfg_FastDrainAfter(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->fast_drain_after;
}

void
_PyMethodCfg_SetFastDrainAfter(MJMethod *m, JitBlockId bid, uint8_t flag)
{
    mj_cfg_blk_mut(m, bid)->fast_drain_after = flag;
}

JitBlockId
_PyMethodCfg_FastT2Bid(const MJMethod *m, JitBlockId bid)
{
    return jit_block_id(mj_cfg_blk(m, bid)->fast_t2_bid);
}

void
_PyMethodCfg_SetFastT2Bid(MJMethod *m, JitBlockId bid, JitBlockId target)
{
    assert(target.v == -1 || (target.v >= 0 && (uint32_t)target.v < m->cfg->nblocks));
    int32_t tgt = target.v;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    if (b->fast_t2_bid != tgt) {
        b->fast_t2_bid = tgt;
        mj_cfg_bump_epoch(m);
    }
}

MJBlockSlotMasks
_PyMethodCfg_SlotMasks(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    return (MJBlockSlotMasks){
        .uncounted = b->always_uncounted_slots,
        .ints = b->always_int_slots,
        .floats = b->always_float_slots,
    };
}

void
_PyMethodCfg_SetSlotMasks(MJMethod *m, JitBlockId bid, MJBlockSlotMasks masks)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->always_uncounted_slots = masks.uncounted;
    b->always_int_slots = masks.ints;
    b->always_float_slots = masks.floats;
}

uint8_t
_PyMethodCfg_WbMask(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->wb_mask;
}

uint8_t
_PyMethodCfg_WbUncountedMask(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->wb_uncounted_mask;
}

void
_PyMethodCfg_SetWbMasks(MJMethod *m, JitBlockId bid,
                        uint8_t wb_mask, uint8_t wb_uncounted_mask)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->wb_mask = wb_mask;
    b->wb_uncounted_mask = wb_uncounted_mask;
}

uint32_t
_PyMethodCfg_AnnotFlags(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->annot_flags;
}

void
_PyMethodCfg_OrAnnotFlags(MJMethod *m, JitBlockId bid, uint32_t flags)
{
    mj_cfg_blk_mut(m, bid)->annot_flags |= flags;
}

uint8_t
_PyMethodCfg_NumSunkCopies(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->nsunk_copies;
}

void
_PyMethodCfg_GetSunkCopy(const MJMethod *m, JitBlockId bid, uint8_t idx,
                         uint16_t *out_dst, uint16_t *out_src)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(idx < b->nsunk_copies);
    if (out_dst != NULL) {
        *out_dst = b->sunk_dst[idx];
    }
    if (out_src != NULL) {
        *out_src = b->sunk_src[idx];
    }
}

void
_PyMethodCfg_AddSunkCopy(MJMethod *m, JitBlockId bid, uint16_t dst, uint16_t src)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    assert(b->nsunk_copies < MJ_MAX_SUNK_COPIES);
    uint8_t i = b->nsunk_copies++;
    b->sunk_dst[i] = dst;
    b->sunk_src[i] = src;
}

void
_PyMethodCfg_ClearSunkCopies(MJMethod *m, JitBlockId bid)
{
    mj_cfg_blk_mut(m, bid)->nsunk_copies = 0;
}

/* ---- Outlined empty terminal exit table ---- */

static inline uint64_t
mj_exit_action_hash(const MJExitAction *a)
{
    uint64_t h = (uint64_t)a->kind * 0x9e3779b97f4a7c15ULL;
    h ^= ((uint64_t)a->word << 32) | (uint64_t)a->entry;
    h ^= (uint64_t)a->use_frame_ip << 63;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

static inline int
mj_exit_action_eq(const MJExitAction *a, const MJExitAction *b)
{
    if (a->kind != b->kind) {
        return 0;
    }
    if (a->kind == MJ_EXIT_REDIRECT) {
        return 1;
    }
    if (a->kind == MJ_EXIT_RAISE) {
        return a->word == b->word &&
               a->entry == b->entry &&
               a->use_frame_ip == b->use_frame_ip;
    }
    return a->word == b->word;
}

static int
mj_exit_table_rehash(MJMethod *m, uint32_t new_ht_cap)
{
    MJExitTable *et = &m->cfg->exits;
    int32_t *ht = _PyJitZone_AllocRaw(&m->zone, (size_t)new_ht_cap * sizeof(int32_t));
    if (ht == NULL) {
        m->failed = 1;
        return -1;
    }
    memset(ht, 0xFF, (size_t)new_ht_cap * sizeof(int32_t));
    uint32_t mask = new_ht_cap - 1u;
    for (uint32_t i = 0; i < et->n; i++) {
        uint32_t slot = (uint32_t)mj_exit_action_hash(&et->items[i]) & mask;
        while (ht[slot] >= 0) {
            slot = (slot + 1u) & mask;
        }
        ht[slot] = (int32_t)i;
    }
    et->ht = ht;
    et->ht_cap = new_ht_cap;
    return 0;
}

MJExitId
_PyMethodCfg_InternExit(MJMethod *m, const MJExitAction *act)
{
    if (m->failed) {
        return MJ_EXIT_NONE;
    }
    MJExitAction norm = *act;
    if (norm.kind == MJ_EXIT_REDIRECT) {
        norm.word = 0;
        norm.entry = 0;
        norm.use_frame_ip = 0;
    }
    else if (norm.kind != MJ_EXIT_RAISE) {
        norm.entry = 0;
        norm.use_frame_ip = 0;
    }
    MJExitTable *et = &m->cfg->exits;
    if (et->ht_cap == 0 || (et->n + 1u) * 2u > et->ht_cap) {
        uint32_t want = et->ht_cap ? et->ht_cap * 2u : 32u;
        if (mj_exit_table_rehash(m, want) < 0) {
            return MJ_EXIT_NONE;
        }
    }
    uint32_t mask = et->ht_cap - 1u;
    uint32_t slot = (uint32_t)mj_exit_action_hash(&norm) & mask;
    for (;;) {
        int32_t prev = et->ht[slot];
        if (prev < 0) {
            break;
        }
        if (mj_exit_action_eq(&et->items[prev], &norm)) {
            return (MJExitId){(uint32_t)prev};
        }
        slot = (slot + 1u) & mask;
    }
    if (et->n == et->cap) {
        uint32_t want = et->cap ? et->cap * 2u : 16u;
        MJExitAction *more = _PyJitZone_Grow(
            &m->zone, et->items,
            (size_t)et->cap * sizeof(MJExitAction),
            (size_t)want * sizeof(MJExitAction));
        if (more == NULL) {
            m->failed = 1;
            return MJ_EXIT_NONE;
        }
        et->items = more;
        et->cap = want;
    }
    uint32_t id = et->n++;
    et->items[id] = norm;
    et->ht[slot] = (int32_t)id;
    mj_cfg_bump_epoch(m);
    return (MJExitId){id};
}

uint32_t
_PyMethodCfg_NumExits(const MJMethod *m)
{
    return (m != NULL && m->cfg != NULL) ? m->cfg->exits.n : 0u;
}

const MJExitAction *
_PyMethodCfg_ExitAction(const MJMethod *m, MJExitId eid)
{
    assert(m != NULL && m->cfg != NULL && eid.v < m->cfg->exits.n);
    return &m->cfg->exits.items[eid.v];
}

int
_PyMethodCfg_AddGuardTarget(MJMethod *m, JitBlockId bid, MJTarget target)
{
    if (m->failed) {
        return -1;
    }
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(target.raw == -1 ||
           (target.raw >= 0 && (uint32_t)target.raw < m->cfg->nblocks) ||
           (mj_raw_is_exit(target.raw) && mj_raw_to_exit(target.raw).v < m->cfg->exits.n));
    int32_t tgt = target.raw;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    MJBlock *b = &m->cfg->blocks[bid.v];
    if (b->nguards >= MJ_MAX_BLOCK_GUARDS) {
        m->failed = 1;
        return -1;
    }
    if (b->nguards == b->guards_cap) {
        uint16_t want = b->guards_cap ? (uint16_t)(b->guards_cap * 2) : 8;
        int32_t *more = _PyJitZone_Grow(&m->zone, b->guard_targets,
                                        (size_t)b->guards_cap * sizeof(int32_t),
                                        (size_t)want * sizeof(int32_t));
        if (more == NULL) {
            m->failed = 1;
            return -1;
        }
        b->guard_targets = more;
        b->guards_cap = want;
    }
    int idx = (int)b->nguards++;
    b->guard_targets[idx] = tgt;
    uint16_t snap = _PyJitIR_Snapshot(b->ir, _PyJIT_SNAP_BEFORE, 0, 0,
                                      NULL, 0, NULL, 0, NULL, 0);
    if (snap == _PyJIT_NO_SNAP || (int)snap != idx) {
        m->failed = 1;
        return -1;
    }
    mj_cfg_bump_epoch(m);
    return idx;
}

int
_PyMethodCfg_AddGuard(MJMethod *m, JitBlockId bid, JitBlockId target)
{
    return _PyMethodCfg_AddGuardTarget(m, bid, mj_target_from_block(target));
}

uint16_t
_PyMethodCfg_NumGuards(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->nguards;
}

MJTarget
_PyMethodCfg_GuardTargetEx(const MJMethod *m, JitBlockId bid, uint16_t gi)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->ir != NULL && b->nguards == _PyJitIR_NSnaps(b->ir) && gi < b->nguards);
    return mj_target_from_raw(b->guard_targets[gi]);
}

JitBlockId
_PyMethodCfg_GuardTarget(const MJMethod *m, JitBlockId bid, uint16_t gi)
{
    int32_t raw = _PyMethodCfg_GuardTargetEx(m, bid, gi).raw;
    return raw >= 0 ? jit_block_id(raw) : JIT_BLOCK_NONE;
}

_PyJitSnap *
_PyMethodCfg_GuardSnap(const MJMethod *m, JitBlockId bid, uint16_t gi)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->ir != NULL && b->nguards == _PyJitIR_NSnaps(b->ir) &&
           gi < b->nguards && gi < _PyJitIR_NSnaps(b->ir));
    return _PyJitIR_SnapMut(b->ir, gi);
}

MJGuard
_PyMethodCfg_GetGuard(const MJMethod *m, JitBlockId bid, uint16_t gi,
                      int depart_ins)
{
    return (MJGuard){
        .target_bid = _PyMethodCfg_GuardTarget(m, bid, gi).v,
        .depart_ins = depart_ins,
        .snap_idx = gi,
    };
}

MJTermKind
_PyMethodCfg_TermKind(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_blk(m, bid)->term;
}

int
_PyMethodCfg_TermNSucc(const MJMethod *m, JitBlockId bid)
{
    return mj_cfg_block_nsucc_raw(mj_cfg_blk(m, bid));
}

MJTarget
_PyMethodCfg_SuccTarget(const MJMethod *m, JitBlockId bid, int idx)
{
    assert(idx >= 0 && idx < MJ_MAX_CASES);
    return mj_target_from_raw(mj_cfg_blk(m, bid)->succ[idx]);
}

JitBlockId
_PyMethodCfg_Succ(const MJMethod *m, JitBlockId bid, int idx)
{
    int32_t raw = _PyMethodCfg_SuccTarget(m, bid, idx).raw;
    return raw >= 0 ? jit_block_id(raw) : JIT_BLOCK_NONE;
}

void
_PyMethodCfg_BlockSuccs(const MJMethod *m, JitBlockId bid,
                        int32_t out[MJ_MAX_CASES], int *nout)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    int nsucc = mj_cfg_block_nsucc_raw(b);
    int n = 0;
    for (int i = 0; i < nsucc; i++) {
        if (b->succ[i] >= 0) {
            out[n++] = b->succ[i];
        }
    }
    *nout = n;
}

int
_PyMethodCfg_AuxEdges(const MJMethod *m, JitBlockId bid,
                      int32_t out[MJ_AUX_COUNT])
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    int n = 0;
#define MJ_COLLECT_AUX(id, field, cond)                                       \
    do {                                                                      \
        int32_t _t = (cond) ? (field) : -1;                                   \
        out[(id)] = _t;                                                       \
        if (_t >= 0) {                                                        \
            n++;                                                              \
        }                                                                     \
    } while (0);
    MJ_BLOCK_AUX_EDGES(b, MJ_COLLECT_AUX)
#undef MJ_COLLECT_AUX
    return n;
}

int
_PyMethodCfg_HasAuxEdges(const MJMethod *m, JitBlockId bid)
{
    int32_t aux[MJ_AUX_COUNT];
    return _PyMethodCfg_AuxEdges(m, bid, aux) > 0;
}

int
_PyMethodCfg_VerifyAuxEdges(const MJMethod *m, JitBlockId bid,
                            const char **out_err)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    if (MJ_IS_DISPATCH(b) && b->u.dispatch.fast_call &&
        b->u.dispatch.leaf_call)
    {
        if (out_err != NULL) {
            *out_err = "EXIT_DISPATCH has both fast_call and leaf_call set";
        }
        return -1;
    }
    if (MJ_IS_DISPATCH(b)) {
#define MJ_VERIFY_AUX(id, field, cond)                                        \
        do {                                                                  \
            if ((id) != MJ_AUX_DIVERT && !(cond) && (field) != -1) {          \
                if (out_err != NULL) {                                        \
                    *out_err = "inactive EXIT_DISPATCH aux edge != -1 (" #id ")"; \
                }                                                             \
                return -1;                                                    \
            }                                                                 \
        } while (0);
        MJ_BLOCK_AUX_EDGES(b, MJ_VERIFY_AUX)
#undef MJ_VERIFY_AUX
    }
    int nsucc = mj_cfg_block_nsucc_raw(b);
    for (int i = nsucc; i < MJ_MAX_CASES; i++) {
        if (b->succ[i] != -1) {
            if (out_err != NULL) {
                *out_err = "unused succ[nsucc..] != -1";
            }
            return -1;
        }
    }
    return 0;
}

MJSuccIter
_PyMethodCfg_SuccIter(const MJMethod *m, JitBlockId bid)
{
    MJSuccIter it;
    it.pos = 0;
    it.idx = -1;
    if (m == NULL || bid.v < 0 || (uint32_t)bid.v >= m->cfg->nblocks) {
        it.nsucc = 0;
        return it;
    }
    const MJBlock *b = &m->cfg->blocks[bid.v];
    int n = mj_cfg_block_nsucc_raw(b);
    it.nsucc = n;
    for (int i = 0; i < n; i++) {
        it.succ[i] = b->succ[i];
    }
    return it;
}

MJEdgeIter
_PyMethodCfg_EdgeIter(const MJMethod *m, JitBlockId bid, uint8_t kinds)
{
    MJEdgeIter it;
    it.guard_targets = NULL;
    it.pos = 0u;
    it.kinds = kinds;
    it.kind = 0u;
    it.idx = 0u;
    if (m == NULL || bid.v < 0 || (uint32_t)bid.v >= m->cfg->nblocks || kinds == 0u) {
        it.nsucc = 0u;
        it.nguards = 0u;
        it.phase = 3u;
        return it;
    }
    const MJBlock *b = &m->cfg->blocks[bid.v];
    it.nsucc = (kinds & MJ_EDGE_SUCC) ? (uint16_t)mj_cfg_block_nsucc_raw(b) : 0u;
    for (uint16_t i = 0; i < it.nsucc; i++) {
        it.succ[i] = b->succ[i];
    }
    it.guard_targets = b->guard_targets;
    it.nguards = ((kinds & MJ_EDGE_GUARD) && b->guard_targets != NULL)
        ? b->nguards : 0u;
    if (kinds & MJ_EDGE_AUX) {
#define MJ_CFG_ITER_COLLECT_AUX(id, field, cond)                              \
        do {                                                                  \
            it.aux[(id)] = (cond) ? (field) : -1;                             \
        } while (0);
        MJ_BLOCK_AUX_EDGES(b, MJ_CFG_ITER_COLLECT_AUX)
#undef MJ_CFG_ITER_COLLECT_AUX
    }
    if (it.nsucc > 0u) {
        it.phase = 0u;
    }
    else if (it.nguards > 0u) {
        it.phase = 1u;
    }
    else if (kinds & MJ_EDGE_AUX) {
        it.phase = 2u;
    }
    else {
        it.phase = 3u;
    }
    return it;
}

void
_PyMethodCfg_ForEachEdge(const MJMethod *m, JitBlockId bid,
                         void (*fn)(const MJBlockEdge *edge, void *ctx),
                         void *ctx)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    int nsucc = mj_cfg_block_nsucc_raw(b);
    for (int si = 0; si < nsucc; si++) {
        if (b->succ[si] >= 0) {
            MJBlockEdge e = {
                .target = b->succ[si],
                .depart_ins = -1,
                .kind = MJ_EDGE_SUCC,
                .is_guard = 0,
                .idx = (uint16_t)si,
            };
            fn(&e, ctx);
        }
    }
    if (b->nguards > 0) {
        int depart_at[MJ_MAX_BLOCK_GUARDS];
        uint16_t ng = b->nguards < MJ_MAX_BLOCK_GUARDS
            ? b->nguards : MJ_MAX_BLOCK_GUARDS;
        for (uint16_t g = 0; g < ng; g++) {
            depart_at[g] = -1;
        }
        if (b->ir != NULL) {
            JitInsSpan sp = _PyJitIR_Span(b->ir);
            for (uint32_t k = 0; k < sp.n; k++) {
                uint16_t s = sp.ins[k].snap;
                if (s != _PyJIT_NO_SNAP && s < ng && depart_at[s] < 0) {
                    depart_at[s] = (int)k;
                }
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (b->guard_targets[g] >= 0) {
                MJBlockEdge e = {
                    .target = b->guard_targets[g],
                    .depart_ins = (g < ng) ? depart_at[g] : -1,
                    .kind = MJ_EDGE_GUARD,
                    .is_guard = 1,
                    .idx = g,
                };
                fn(&e, ctx);
            }
        }
    }
#define MJ_VISIT_AUX(id, field, cond)                                         \
    do {                                                                      \
        if ((cond) && (field) >= 0) {                                         \
            MJBlockEdge e = {                                                 \
                .target = (field),                                            \
                .depart_ins = -1,                                             \
                .kind = MJ_EDGE_AUX,                                          \
                .is_guard = 0,                                                \
                .idx = (uint16_t)(id),                                        \
            };                                                                \
            fn(&e, ctx);                                                      \
        }                                                                     \
    } while (0);
    MJ_BLOCK_AUX_EDGES(b, MJ_VISIT_AUX)
#undef MJ_VISIT_AUX
}

const MJTermBranch *
_PyMethodCfg_TermBranch(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_BRANCH);
    return &b->u.branch;
}

const MJTermCases *
_PyMethodCfg_TermCases(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_CASES);
    return &b->u.cases;
}

const MJTermJumpWarm *
_PyMethodCfg_TermJumpWarm(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_JUMP_WARM);
    return &b->u.jump_warm;
}

const MJTermTakeArgs *
_PyMethodCfg_TermTakeArgs(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_TAKE_ARGS);
    return &b->u.take_args;
}

const MJTermSpendArgs *
_PyMethodCfg_TermSpendArgs(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_SPEND_ARGS);
    return &b->u.spend_args;
}

const MJTermAllocInit *
_PyMethodCfg_TermAllocInit(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_ALLOC_INIT);
    return &b->u.alloc_init;
}

const MJTermMaterialize *
_PyMethodCfg_TermMaterialize(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_MATERIALIZE);
    return &b->u.materialize;
}

uint32_t
_PyMethodCfg_MatBorrowedParamMask(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_MATERIALIZE);
    return b->mat_borrowed_param_mask;
}

const MJTermGenSuspend *
_PyMethodCfg_TermGenSuspend(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_GEN_SUSPEND);
    return &b->u.gen_suspend;
}

const MJTermGenReturn *
_PyMethodCfg_TermGenReturn(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_GEN_RETURN);
    return &b->u.gen_return;
}

const MJTermExit *
_PyMethodCfg_TermExit(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_EXIT_INTERPRET || b->term == MJ_TERM_EXIT_MISS);
    return &b->u.exit;
}

const MJTermExitRaise *
_PyMethodCfg_TermExitRaise(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_EXIT_RAISE);
    return &b->u.exit_raise;
}

const MJTermDispatch *
_PyMethodCfg_TermDispatch(const MJMethod *m, JitBlockId bid)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    assert(b->term == MJ_TERM_EXIT_DISPATCH);
    return &b->u.dispatch;
}

void
_PyMethodCfg_FillBlockEmit(const MJMethod *m, JitBlockId bid,
                           int label, int loop_body_label,
                           _PyJitMethodBlockEmit *out)
{
    const MJBlock *b = mj_cfg_blk(m, bid);
    memset(out, 0, sizeof(*out));
    out->id = b->id;
    out->label = label;
    out->loop_body_label = loop_body_label;
    out->is_cold = b->is_cold;
    out->no_ext_entry = b->no_ext_entry;
    out->wb_mask = b->wb_mask;
    out->has_fast_ret = b->has_fast_ret;
    out->fast_ret_slot0 = b->fast_ret_slot0;
    out->fast_ret_slot1 = b->fast_ret_slot1;
    out->fast_t2_bid = b->fast_t2_bid;
    out->term = b->term;
    out->succ0 = b->succ[0];
    switch (b->term) {
        case MJ_TERM_JUMP_WARM:
            out->u.jump_warm = b->u.jump_warm;
            break;
        case MJ_TERM_MATERIALIZE:
            out->u.materialize = b->u.materialize;
            break;
        case MJ_TERM_GEN_SUSPEND:
            out->u.gen_suspend = b->u.gen_suspend;
            break;
        case MJ_TERM_GEN_RETURN:
            out->u.gen_return = b->u.gen_return;
            break;
        case MJ_TERM_EXIT_INTERPRET:
        case MJ_TERM_EXIT_MISS:
            out->u.exit = b->u.exit;
            break;
        case MJ_TERM_EXIT_RAISE:
            out->u.exit_raise = b->u.exit_raise;
            break;
        case MJ_TERM_EXIT_DISPATCH:
            out->u.dispatch = b->u.dispatch;
            break;
        default:
            break;
    }
}

/* ---- Explicit MJRegion tracking and exit sealing ---- */

static inline int
mj_cfg_is_interp_exit_term(MJTermKind term)
{
    return term == MJ_TERM_EXIT_INTERPRET || term == MJ_TERM_EXIT_MISS;
}

static int
mj_cfg_block_has_lease_release(const MJBlock *b)
{
    if (b->ir == NULL) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(b->ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        if (sp.ins[k].op == _PyJIT_OP_obj_BufferLeaseRelease) {
            return 1;
        }
    }
    return 0;
}

static inline int
mj_cfg_block_is_lease_acquire(const MJBlock *b)
{
    return b->term == MJ_TERM_CASES &&
           b->u.cases.call_op == _PyJIT_OP_obj_BufferLeaseAcquire2D;
}

static int
mj_cfg_block_retires_viter(const MJMethod *m, int32_t bid, int vid)
{
    if (bid < 0 || (uint32_t)bid >= m->cfg->nblocks ||
        vid < 0 || vid >= m->regions.nviter_loops)
    {
        return 0;
    }
    const MJBlock *b = &m->cfg->blocks[bid];
    return b->py_word >= 0 && (uint32_t)b->py_word < m->nwords &&
           m->winfo[b->py_word].handler == ROP_HANDLER_IterClose_Retire &&
           (int)IR_A(m->words[b->py_word]) == m->regions.viters[vid].it_slot;
}

static int
mj_cfg_ensure_region_cap(MJMethod *m, uint32_t need)
{
    MJRegionTable *rt = &m->cfg->regions;
    if (need <= rt->block_cap) {
        return 0;
    }
    uint32_t ncap = rt->block_cap ? rt->block_cap : 64u;
    while (ncap < need) {
        if (ncap > (UINT32_MAX >> 1)) {
            ncap = need;
            break;
        }
        ncap <<= 1;
    }
    uint32_t *vm = _PyJitZone_Alloc(&m->zone, (size_t)ncap * sizeof(uint32_t));
    uint32_t *lm = _PyJitZone_Alloc(&m->zone, (size_t)ncap * sizeof(uint32_t));
    uint8_t *vb = _PyJitZone_Alloc(&m->zone, (size_t)ncap);
    uint8_t *lb = _PyJitZone_Alloc(&m->zone, (size_t)ncap);
    if (vm == NULL || lm == NULL || vb == NULL || lb == NULL) {
        m->failed = 1;
        return -1;
    }
    if (rt->block_cap > 0) {
        memcpy(vm, rt->block_viter_mask, (size_t)rt->block_cap * sizeof(uint32_t));
        memcpy(lm, rt->block_lease_mask, (size_t)rt->block_cap * sizeof(uint32_t));
        memcpy(vb, rt->block_is_viter_boundary, (size_t)rt->block_cap);
        memcpy(lb, rt->block_is_lease_boundary, (size_t)rt->block_cap);
    }
    rt->block_viter_mask = vm;
    rt->block_lease_mask = lm;
    rt->block_is_viter_boundary = vb;
    rt->block_is_lease_boundary = lb;
    rt->block_cap = ncap;
    return 0;
}

static uint32_t
mj_cfg_block_out_viter_mask(const MJMethod *m, int32_t bid)
{
    if (!m->cfg->regions.synced || bid < 0 ||
        (uint32_t)bid >= m->cfg->regions.block_cap)
    {
        return 0u;
    }
    uint32_t vm = m->cfg->regions.block_viter_mask[bid];
    if (vm == 0u) {
        return 0u;
    }
    uint32_t rem = vm;
    while (rem != 0u) {
        int vid = __builtin_ctz(rem);
        rem &= rem - 1u;
        if (mj_cfg_block_retires_viter(m, bid, vid)) {
            vm &= ~(1u << vid);
        }
    }
    return vm;
}

typedef struct {
    const MJMethod *m;
    const MJVirtualIterLoop *vl;
    int vid;
    uint32_t nb;
    uint32_t *viter_mask;
    uint32_t *bfs_q;
    uint32_t *qt;
} MJRegViterBfsCtx;

static void
mj_reg_viter_bfs_cb(const MJBlockEdge *edge, void *vctx)
{
    MJRegViterBfsCtx *ctx = (MJRegViterBfsCtx *)vctx;
    int32_t tgt = edge->target;
    if (tgt < 0 || (uint32_t)tgt >= ctx->nb) {
        return;
    }
    if (tgt == ctx->vl->header_bid || tgt == ctx->vl->done_bid) {
        return;
    }
    const MJBlock *tb = &ctx->m->cfg->blocks[tgt];
    if (tb->viter_mat_id == ctx->vid || mj_cfg_is_interp_exit_term(tb->term)) {
        return;
    }
    uint32_t bit = 1u << ctx->vid;
    if ((ctx->viter_mask[tgt] & bit) == 0u) {
        ctx->viter_mask[tgt] |= bit;
        ctx->bfs_q[(*ctx->qt)++] = (uint32_t)tgt;
    }
}

static void
mj_reg_cache_viter_tramps(const MJMethod *m, MJRegion *reg, int vid)
{
    uint32_t nb = m->cfg->nblocks;
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *tb = &m->cfg->blocks[bi];
        if (tb->viter_mat_id != vid || tb->nguards == 0 ||
            tb->term != MJ_TERM_JUMP)
        {
            continue;
        }
        uint32_t smask = 1u << vid;
        int32_t cur = tb->guard_targets[0];
        for (int hop = 0; hop < 16 && cur >= 0 && (uint32_t)cur < nb; hop++) {
            const MJBlock *cb = &m->cfg->blocks[cur];
            if (cb->viter_mat_id >= 0 && cb->viter_mat_id < MJ_MAX_VITER_LOOPS &&
                cb->nguards > 0 && cb->term == MJ_TERM_JUMP)
            {
                smask |= (1u << cb->viter_mat_id);
                cur = cb->guard_targets[0];
                continue;
            }
            break;
        }
        if (cur >= 0 && (uint32_t)cur < nb &&
            mj_cfg_is_interp_exit_term(m->cfg->blocks[cur].term) &&
            reg->ntramps < MJ_REGION_TRAMP_CAP)
        {
            uint8_t idx = reg->ntramps++;
            reg->tramp_orig[idx] = cur;
            reg->tramp_bid[idx] = (int32_t)bi;
            reg->tramp_sealed_mask[idx] = smask;
        }
    }
}

typedef struct {
    const MJMethod *m;
    MJRegion *reg;
    uint32_t nb;
    uint32_t bit;
    uint32_t *lease_mask;
    const uint8_t *is_lease_boundary;
    uint32_t *bfs_q;
    uint32_t *qt;
} MJRegLeaseBfsCtx;

static void
mj_reg_lease_bfs_cb(const MJBlockEdge *edge, void *vctx)
{
    MJRegLeaseBfsCtx *ctx = (MJRegLeaseBfsCtx *)vctx;
    int32_t tgt = edge->target;
    if (tgt < 0 || (uint32_t)tgt >= ctx->nb) {
        return;
    }
    if (ctx->is_lease_boundary[tgt]) {
        const MJBlock *tb = &ctx->m->cfg->blocks[tgt];
        if (mj_cfg_block_has_lease_release(tb)) {
            if (ctx->reg->done_bid < 0) {
                ctx->reg->done_bid = tgt;
            }
            if (tb->term == MJ_TERM_JUMP && tb->nguards == 0 &&
                tb->ir != NULL && _PyJitIR_NIns(tb->ir) == 1 && tb->succ[0] >= 0 &&
                ctx->reg->ntramps < MJ_REGION_TRAMP_CAP)
            {
                int dup = 0;
                for (uint8_t i = 0; i < ctx->reg->ntramps; i++) {
                    if (ctx->reg->tramp_orig[i] == tb->succ[0]) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    uint8_t idx = ctx->reg->ntramps++;
                    ctx->reg->tramp_orig[idx] = tb->succ[0];
                    ctx->reg->tramp_bid[idx] = tgt;
                    ctx->reg->tramp_sealed_mask[idx] = ctx->bit;
                }
            }
        }
        return;
    }
    if ((ctx->lease_mask[tgt] & ctx->bit) == 0u) {
        ctx->lease_mask[tgt] |= ctx->bit;
        ctx->bfs_q[(*ctx->qt)++] = (uint32_t)tgt;
    }
}

static void
mj_reg_sync_viters(MJMethod *m, uint32_t nb, uint32_t *bfs_q)
{
    MJRegionTable *rt = &m->cfg->regions;
    for (int vid = 0; vid < m->regions.nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->regions.viters[vid];
        if (!vl->expanded || vl->body_entry_bid < 0) {
            continue;
        }
        MJRegion *reg = NULL;
        if (rt->nregions < MJ_REGION_TABLE_CAP) {
            reg = &rt->items[rt->nregions++];
            memset(reg, 0, sizeof(*reg));
            reg->kind = MJ_REGION_VITER;
            reg->bit = (uint8_t)vid;
            reg->parent = -1;
            reg->entry_bid = vl->header_bid;
            reg->done_bid = vl->done_bid;
            reg->data = (uint32_t)vid;
        }
        if (vl->header_bid >= 0 && (uint32_t)vl->header_bid < nb) {
            rt->block_is_viter_boundary[vl->header_bid] = 1;
        }
        if (vl->step_bid >= 0 && (uint32_t)vl->step_bid < nb) {
            rt->block_is_viter_boundary[vl->step_bid] = 1;
        }
        if (vl->body_entry_bid >= 0 && (uint32_t)vl->body_entry_bid < nb) {
            rt->block_is_viter_boundary[vl->body_entry_bid] = 1;
        }
        if (vl->done_bid >= 0 && (uint32_t)vl->done_bid < nb) {
            rt->block_is_viter_boundary[vl->done_bid] = 1;
        }
        for (uint32_t bi = 0; bi < nb; bi++) {
            const MJBlock *b = &m->cfg->blocks[bi];
            if (b->viter_mat_id == vid || b->viter_hdr_id == vid ||
                mj_cfg_block_retires_viter(m, (int32_t)bi, vid))
            {
                rt->block_is_viter_boundary[bi] = 1;
            }
        }
        uint32_t qh = 0, qt = 0;
        uint32_t bit = 1u << vid;
        if ((uint32_t)vl->body_entry_bid < nb &&
            vl->body_entry_bid != vl->header_bid &&
            vl->body_entry_bid != vl->done_bid &&
            m->cfg->blocks[vl->body_entry_bid].viter_mat_id != vid &&
            !mj_cfg_is_interp_exit_term(m->cfg->blocks[vl->body_entry_bid].term))
        {
            rt->block_viter_mask[vl->body_entry_bid] |= bit;
            bfs_q[qt++] = (uint32_t)vl->body_entry_bid;
        }
        if (vl->step_bid >= 0 && (uint32_t)vl->step_bid < nb &&
            vl->step_bid != vl->header_bid && vl->step_bid != vl->done_bid &&
            m->cfg->blocks[vl->step_bid].viter_mat_id != vid &&
            !mj_cfg_is_interp_exit_term(m->cfg->blocks[vl->step_bid].term) &&
            (rt->block_viter_mask[vl->step_bid] & bit) == 0u)
        {
            rt->block_viter_mask[vl->step_bid] |= bit;
            bfs_q[qt++] = (uint32_t)vl->step_bid;
        }
        if (vl->header_bid >= 0 && (uint32_t)vl->header_bid < nb) {
            const MJBlock *hb = &m->cfg->blocks[vl->header_bid];
            if (hb->has_body_gate && hb->has_viter_divert) {
                int32_t db = hb->viter_divert_bid;
                if (db >= 0 && (uint32_t)db < nb &&
                    m->cfg->blocks[db].viter_mat_id != vid &&
                    !mj_cfg_is_interp_exit_term(m->cfg->blocks[db].term) &&
                    (rt->block_viter_mask[db] & bit) == 0u)
                {
                    rt->block_viter_mask[db] |= bit;
                    bfs_q[qt++] = (uint32_t)db;
                }
            }
        }
        MJRegViterBfsCtx bctx = {
            .m = m,
            .vl = vl,
            .vid = vid,
            .nb = nb,
            .viter_mask = rt->block_viter_mask,
            .bfs_q = bfs_q,
            .qt = &qt,
        };
        while (qh < qt) {
            uint32_t bi = bfs_q[qh++];
            const MJBlock *b = &m->cfg->blocks[bi];
            if (mj_cfg_is_interp_exit_term(b->term) ||
                mj_cfg_block_retires_viter(m, (int32_t)bi, vid))
            {
                continue;
            }
            _PyMethodCfg_ForEachEdge(m, jit_block_id((int32_t)bi),
                                     mj_reg_viter_bfs_cb, &bctx);
        }
        if (reg != NULL) {
            mj_reg_cache_viter_tramps(m, reg, vid);
        }
    }
}

static void
mj_reg_sync_leases(MJMethod *m, uint32_t nb, uint32_t *bfs_q)
{
    MJRegionTable *rt = &m->cfg->regions;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (mj_cfg_block_has_lease_release(&m->cfg->blocks[bi]) ||
            mj_cfg_block_is_lease_acquire(&m->cfg->blocks[bi]))
        {
            rt->block_is_lease_boundary[bi] = 1;
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->cfg->blocks[bi];
        if (!mj_cfg_block_is_lease_acquire(b)) {
            continue;
        }
        if (rt->nleases >= 32u || rt->nregions >= MJ_REGION_TABLE_CAP) {
            break;
        }
        uint32_t lid = rt->nleases++;
        MJRegion *reg = &rt->items[rt->nregions++];
        memset(reg, 0, sizeof(*reg));
        reg->kind = MJ_REGION_LEASE;
        reg->bit = (uint8_t)lid;
        reg->parent = -1;
        reg->entry_bid = (int32_t)bi;
        reg->done_bid = -1;
        reg->data = bi;

        int32_t s0 = b->succ[0];
        if (s0 < 0 || (uint32_t)s0 >= nb || rt->block_is_lease_boundary[s0]) {
            continue;
        }
        uint32_t bit = 1u << lid;
        uint32_t qh = 0, qt = 0;
        rt->block_lease_mask[s0] |= bit;
        bfs_q[qt++] = (uint32_t)s0;
        MJRegLeaseBfsCtx lctx = {
            .m = m,
            .reg = reg,
            .nb = nb,
            .bit = bit,
            .lease_mask = rt->block_lease_mask,
            .is_lease_boundary = rt->block_is_lease_boundary,
            .bfs_q = bfs_q,
            .qt = &qt,
        };
        while (qh < qt) {
            uint32_t u = bfs_q[qh++];
            _PyMethodCfg_ForEachEdge(m, jit_block_id((int32_t)u),
                                     mj_reg_lease_bfs_cb, &lctx);
        }
    }
}

int
_PyMethodCfg_SyncRegions(MJMethod *m)
{
    uint32_t nb = m->cfg->nblocks;
    MJRegionTable *rt = &m->cfg->regions;
    rt->nregions = 0;
    rt->nleases = 0;
    rt->viter_seal_pending = 0;
    rt->lease_seal_pending = 0;
    if (nb == 0) {
        rt->synced = 1;
        return 0;
    }
    if (mj_cfg_ensure_region_cap(m, nb) < 0) {
        return -1;
    }
    memset(rt->block_viter_mask, 0, (size_t)nb * sizeof(uint32_t));
    memset(rt->block_lease_mask, 0, (size_t)nb * sizeof(uint32_t));
    memset(rt->block_is_viter_boundary, 0, (size_t)nb);
    memset(rt->block_is_lease_boundary, 0, (size_t)nb);

    uint32_t *bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (bfs_q == NULL) {
        m->failed = 1;
        return -1;
    }
    if (m->regions.nviter_loops > 0) {
        mj_reg_sync_viters(m, nb, bfs_q);
    }
    mj_reg_sync_leases(m, nb, bfs_q);

    /* Link enclosing parent regions via entry_bid membership. */
    for (uint32_t i = 0; i < rt->nregions; i++) {
        int32_t eb = rt->items[i].entry_bid;
        if (eb < 0 || (uint32_t)eb >= nb) {
            continue;
        }
        uint32_t vm = rt->block_viter_mask[eb];
        uint32_t lm = rt->block_lease_mask[eb];
        for (uint32_t j = 0; j < rt->nregions; j++) {
            if (j == i) {
                continue;
            }
            const MJRegion *cand = &rt->items[j];
            int encloses = (cand->kind == MJ_REGION_VITER)
                ? ((vm & (1u << cand->bit)) != 0u)
                : ((lm & (1u << cand->bit)) != 0u);
            if (encloses) {
                rt->items[i].parent = (int16_t)j;
            }
        }
    }
    rt->synced = 1;
    return 0;
}

uint32_t
_PyMethodCfg_BlockViterMask(const MJMethod *m, JitBlockId bid)
{
    if (!m->cfg->regions.synced || bid.v < 0 ||
        (uint32_t)bid.v >= m->cfg->regions.block_cap)
    {
        return 0u;
    }
    return m->cfg->regions.block_viter_mask[bid.v];
}

uint32_t
_PyMethodCfg_BlockLeaseMask(const MJMethod *m, JitBlockId bid)
{
    if (!m->cfg->regions.synced || bid.v < 0 ||
        (uint32_t)bid.v >= m->cfg->regions.block_cap)
    {
        return 0u;
    }
    return m->cfg->regions.block_lease_mask[bid.v];
}

uint32_t
_PyMethodCfg_HeaderOwnViterMask(const MJMethod *m, JitBlockId bid)
{
    if (m->regions.nviter_loops <= 0 || bid.v < 0) {
        return 0u;
    }
    uint32_t mask = 0u;
    for (int vid = 0; vid < m->regions.nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->regions.viters[vid];
        if (vl->expanded && vl->header_bid == bid.v) {
            mask |= (1u << vid);
        }
    }
    return mask;
}

int
_PyMethodCfg_IsRegionBoundary(const MJMethod *m, JitBlockId bid)
{
    if (bid.v < 0 || (uint32_t)bid.v >= m->cfg->nblocks) {
        return 0;
    }
    if (m->cfg->regions.synced && (uint32_t)bid.v < m->cfg->regions.block_cap) {
        if (m->cfg->regions.block_is_viter_boundary[bid.v] ||
            m->cfg->regions.block_is_lease_boundary[bid.v])
        {
            return 1;
        }
        return 0;
    }
    /* Fallback before OptimizeCFG syncs m->cfg->regions. */
    const MJBlock *b = &m->cfg->blocks[bid.v];
    if (b->viter_mat_id >= 0 || b->viter_hdr_id >= 0 ||
        mj_cfg_block_is_lease_acquire(b) ||
        mj_cfg_block_has_lease_release(b))
    {
        return 1;
    }
    for (int vid = 0; vid < m->regions.nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->regions.viters[vid];
        if (!vl->expanded) {
            continue;
        }
        if (bid.v == vl->header_bid || bid.v == vl->step_bid ||
            bid.v == vl->body_entry_bid || bid.v == vl->done_bid ||
            mj_cfg_block_retires_viter(m, bid.v, vid))
        {
            return 1;
        }
    }
    return 0;
}

void
_PyMethodCfg_MarkLeaseBoundary(MJMethod *m, JitBlockId bid)
{
    if (bid.v < 0 || (uint32_t)bid.v >= m->cfg->nblocks || !m->cfg->regions.synced) {
        return;
    }
    if (mj_cfg_ensure_region_cap(m, (uint32_t)bid.v + 1u) < 0) {
        return;
    }
    m->cfg->regions.block_is_lease_boundary[bid.v] = 1;
    m->cfg->regions.block_lease_mask[bid.v] = 0u;
}

void
_PyMethodCfg_SetBlockRegions(MJMethod *m, JitBlockId bid,
                             uint32_t viter_mask, uint32_t lease_mask)
{
    if (bid.v < 0 || (uint32_t)bid.v >= m->cfg->nblocks || !m->cfg->regions.synced) {
        return;
    }
    if (mj_cfg_ensure_region_cap(m, (uint32_t)bid.v + 1u) < 0) {
        return;
    }
    m->cfg->regions.block_viter_mask[bid.v] = viter_mask;
    m->cfg->regions.block_lease_mask[bid.v] = lease_mask;
}

static int32_t
mj_cfg_find_cached_viter_tramp(const MJMethod *m, int32_t exit_bid,
                               uint32_t need_vmask)
{
    const MJRegionTable *rt = &m->cfg->regions;
    for (uint32_t i = 0; i < rt->nregions; i++) {
        const MJRegion *reg = &rt->items[i];
        if (reg->kind != MJ_REGION_VITER ||
            (need_vmask & (1u << reg->bit)) == 0u)
        {
            continue;
        }
        for (uint8_t k = 0; k < reg->ntramps; k++) {
            if (reg->tramp_orig[k] == exit_bid &&
                (reg->tramp_sealed_mask[k] & need_vmask) == need_vmask)
            {
                return reg->tramp_bid[k];
            }
        }
    }
    return -1;
}

static MJRegion *
mj_cfg_find_lease_region(MJMethod *m, uint32_t lease_mask)
{
    if (lease_mask == 0u) {
        return NULL;
    }
    uint8_t bit = (uint8_t)__builtin_ctz(lease_mask);
    MJRegionTable *rt = &m->cfg->regions;
    for (uint32_t i = 0; i < rt->nregions; i++) {
        if (rt->items[i].kind == MJ_REGION_LEASE && rt->items[i].bit == bit) {
            return &rt->items[i];
        }
    }
    return NULL;
}

static int32_t
mj_cfg_find_cached_lease_tramp(const MJMethod *m, int32_t orig_tgt,
                               uint32_t lease_mask)
{
    if (lease_mask == 0u) {
        return -1;
    }
    uint8_t bit = (uint8_t)__builtin_ctz(lease_mask);
    const MJRegionTable *rt = &m->cfg->regions;
    for (uint32_t i = 0; i < rt->nregions; i++) {
        const MJRegion *reg = &rt->items[i];
        if (reg->kind != MJ_REGION_LEASE || reg->bit != bit) {
            continue;
        }
        for (uint8_t k = 0; k < reg->ntramps; k++) {
            if (reg->tramp_orig[k] == orig_tgt) {
                return reg->tramp_bid[k];
            }
        }
    }
    return -1;
}

static int32_t
mj_cfg_emit_lease_tramp(MJMethod *m, MJRegion *lreg, int32_t orig_tgt,
                        uint32_t viter_mask)
{
    JitBlockId tbid = _PyMethodCfg_AddBlockInRegion(m, -1, 1, viter_mask, 0u);
    if (!jit_block_is_valid(tbid)) {
        return -1;
    }
    _PyMethodCfg_MarkLeaseBoundary(m, tbid);
    (void)_PyMethodCfg_MarkNoExtEntry(m, tbid);
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, tbid.v, (uint32_t)-1, MJ_FRAME_LIVE, NULL);
    (void)_PyMethodJit_BeEmitOp(
        &rbe, _PyJIT_OP_obj_BufferLeaseRelease, _PyJIT_REP_NONE, 0, 0, NULL, 0);
    _PyMethodCfg_SetJumpTarget(m, tbid, mj_target_from_raw(orig_tgt));
    if (m->failed) {
        return -1;
    }
    if (lreg != NULL && lreg->ntramps < MJ_REGION_TRAMP_CAP) {
        uint8_t idx = lreg->ntramps++;
        lreg->tramp_orig[idx] = orig_tgt;
        lreg->tramp_bid[idx] = tbid.v;
        lreg->tramp_sealed_mask[idx] = 1u << lreg->bit;
    }
    return tbid.v;
}

static int32_t
mj_cfg_seal_raw_exit_for_masks(MJMethod *m, int32_t raw_target,
                               uint32_t viter_mask, uint32_t lease_mask)
{
    if (raw_target == -1 || !m->cfg->regions.synced) {
        return raw_target;
    }
    int is_exit = mj_raw_is_exit(raw_target);
    if (!is_exit && (raw_target < 0 || (uint32_t)raw_target >= m->cfg->nblocks)) {
        return raw_target;
    }
    int32_t sealed = raw_target;
    int is_interp_exit = 0;
    if (is_exit) {
        const MJExitAction *act = &m->cfg->exits.items[mj_raw_to_exit(raw_target).v];
        is_interp_exit = (act->kind == MJ_EXIT_INTERPRET || act->kind == MJ_EXIT_MISS);
    }
    else {
        is_interp_exit = mj_cfg_is_interp_exit_term(m->cfg->blocks[sealed].term);
    }
    if (viter_mask != 0u && is_interp_exit) {
        int32_t vt = mj_cfg_find_cached_viter_tramp(m, sealed, viter_mask);
        if (vt >= 0) {
            sealed = vt;
        }
        else {
            m->cfg->regions.viter_seal_pending = 1;
        }
    }
    if (lease_mask != 0u) {
        uint32_t tgt_lm = (sealed >= 0)
            ? _PyMethodCfg_BlockLeaseMask(m, jit_block_id(sealed)) : 0u;
        int tgt_is_rel = (sealed >= 0 &&
                          (uint32_t)sealed < m->cfg->regions.block_cap &&
                          m->cfg->regions.block_is_lease_boundary[sealed]);
        if ((tgt_lm & lease_mask) != lease_mask && !tgt_is_rel) {
            int32_t lt = mj_cfg_find_cached_lease_tramp(m, sealed, lease_mask);
            if (lt >= 0) {
                sealed = lt;
            }
            else {
                MJRegion *lreg = mj_cfg_find_lease_region(m, lease_mask);
                sealed = mj_cfg_emit_lease_tramp(m, lreg, sealed, viter_mask);
            }
        }
    }
    return sealed;
}

JitBlockId
_PyMethodCfg_SealExitForMasks(MJMethod *m, JitBlockId target_bid,
                              uint32_t viter_mask, uint32_t lease_mask)
{
    return jit_block_id(mj_cfg_seal_raw_exit_for_masks(
        m, target_bid.v, viter_mask, lease_mask));
}

JitBlockId
_PyMethodCfg_SealRegionExit(MJMethod *m, JitBlockId from_bid,
                            JitBlockId target_bid)
{
    if (from_bid.v < 0 || (uint32_t)from_bid.v >= m->cfg->nblocks || !m->cfg->regions.synced) {
        return target_bid;
    }
    uint32_t vm = mj_cfg_block_out_viter_mask(m, from_bid.v);
    uint32_t lm = _PyMethodCfg_BlockLeaseMask(m, from_bid);
    return _PyMethodCfg_SealExitForMasks(m, target_bid, vm, lm);
}

typedef struct {
    MJMethod *m;
    uint32_t *wk;
    uint32_t  wk_cap;
    uint32_t *qt;
    uint32_t  cur_vm;
} MJRegPropCtx;

static uint32_t
mj_cfg_filter_viter_stop(const MJMethod *m, uint32_t vm, int32_t tgt)
{
    uint32_t active = 0u;
    uint32_t rem = vm;
    while (rem != 0u) {
        int vid = __builtin_ctz(rem);
        rem &= rem - 1u;
        if (vid < m->regions.nviter_loops && m->regions.viters[vid].expanded) {
            const MJVirtualIterLoop *vl = &m->regions.viters[vid];
            if (tgt == vl->header_bid || tgt == vl->done_bid ||
                m->cfg->blocks[tgt].viter_mat_id == vid)
            {
                continue;
            }
            active |= (1u << vid);
        }
    }
    return active;
}

static void
mj_reg_prop_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJRegPropCtx *pc = (MJRegPropCtx *)vctx;
    int32_t tgt = edge->target;
    if (tgt < 0 || (uint32_t)tgt >= pc->m->cfg->nblocks ||
        (uint32_t)tgt >= pc->m->cfg->regions.block_cap)
    {
        return;
    }
    uint32_t active = mj_cfg_filter_viter_stop(pc->m, pc->cur_vm, tgt);
    if (active == 0u) {
        return;
    }
    if (mj_cfg_is_interp_exit_term(pc->m->cfg->blocks[tgt].term)) {
        pc->m->cfg->regions.viter_seal_pending = 1;
        return;
    }
    uint32_t old_m = pc->m->cfg->regions.block_viter_mask[tgt];
    if ((old_m & active) != active) {
        pc->m->cfg->regions.block_viter_mask[tgt] = old_m | active;
        if (*pc->qt < pc->wk_cap) {
            pc->wk[(*pc->qt)++] = (uint32_t)tgt;
        }
        else {
            pc->m->cfg->regions.viter_seal_pending = 1;
        }
    }
}

static void
mj_cfg_propagate_viter_mask(MJMethod *m, int32_t start_bid, uint32_t add_vm)
{
    if (!m->cfg->regions.synced || start_bid < 0 ||
        (uint32_t)start_bid >= m->cfg->regions.block_cap)
    {
        return;
    }
    uint32_t old_m = m->cfg->regions.block_viter_mask[start_bid];
    if ((old_m & add_vm) == add_vm) {
        return;
    }
    m->cfg->regions.block_viter_mask[start_bid] = old_m | add_vm;

    uint32_t wk_stack[128];
    uint32_t qh = 0, qt = 0;
    wk_stack[qt++] = (uint32_t)start_bid;
    MJRegPropCtx pctx = {
        .m = m,
        .wk = wk_stack,
        .wk_cap = (uint32_t)Py_ARRAY_LENGTH(wk_stack),
        .qt = &qt,
        .cur_vm = 0u,
    };
    while (qh < qt) {
        uint32_t u = wk_stack[qh++];
        const MJBlock *ub = &m->cfg->blocks[u];
        if (ub->has_body_gate && !ub->has_viter_divert) {
            m->cfg->regions.viter_seal_pending = 1;
        }
        uint32_t out_vm = mj_cfg_block_out_viter_mask(m, (int32_t)u);
        if (out_vm == 0u || mj_cfg_is_interp_exit_term(ub->term)) {
            continue;
        }
        pctx.cur_vm = out_vm;
        _PyMethodCfg_ForEachEdge(m, jit_block_id((int32_t)u),
                                 mj_reg_prop_edge_cb, &pctx);
    }
}

/* Check an edge written by a non-allocating mj_cfg_set_* mutator. Uses cached
 * trampolines in O(1) without growing m->cfg->blocks, propagates active viter masks
 * to non-boundary targets, and flags *_seal_pending for any uncached exit. */
static void
mj_cfg_on_edge_written(MJMethod *m, int32_t from_bid, int32_t *target_io)
{
    if (!m->cfg->regions.synced || from_bid < 0 ||
        (uint32_t)from_bid >= m->cfg->nblocks ||
        (uint32_t)from_bid >= m->cfg->regions.block_cap)
    {
        return;
    }
    int32_t tgt = *target_io;
    int is_exit = mj_raw_is_exit(tgt);
    if (!is_exit && (tgt < 0 || (uint32_t)tgt >= m->cfg->nblocks)) {
        return;
    }
    uint32_t vm = mj_cfg_block_out_viter_mask(m, from_bid);
    if (vm != 0u) {
        if (is_exit) {
            const MJExitAction *act = &m->cfg->exits.items[mj_raw_to_exit(tgt).v];
            if (act->kind == MJ_EXIT_INTERPRET || act->kind == MJ_EXIT_MISS) {
                int32_t vt = mj_cfg_find_cached_viter_tramp(m, tgt, vm);
                if (vt >= 0) {
                    tgt = vt;
                    *target_io = vt;
                    is_exit = 0;
                }
                else {
                    m->cfg->regions.viter_seal_pending = 1;
                }
            }
        }
        else {
            uint32_t active = mj_cfg_filter_viter_stop(m, vm, tgt);
            if (active != 0u) {
                if (mj_cfg_is_interp_exit_term(m->cfg->blocks[tgt].term)) {
                    int32_t vt = mj_cfg_find_cached_viter_tramp(m, tgt, active);
                    if (vt >= 0) {
                        tgt = vt;
                        *target_io = vt;
                    }
                    else {
                        m->cfg->regions.viter_seal_pending = 1;
                    }
                }
                else if ((uint32_t)tgt < m->cfg->regions.block_cap &&
                         (m->cfg->regions.block_viter_mask[tgt] & active) != active)
                {
                    mj_cfg_propagate_viter_mask(m, tgt, active);
                }
            }
        }
    }
    uint32_t lm = _PyMethodCfg_BlockLeaseMask(m, jit_block_id(from_bid));
    if (lm != 0u) {
        uint32_t tgt_lm = is_exit ? 0u : _PyMethodCfg_BlockLeaseMask(m, jit_block_id(tgt));
        int tgt_is_rel = (!is_exit && (uint32_t)tgt < m->cfg->regions.block_cap &&
                          m->cfg->regions.block_is_lease_boundary[tgt]);
        if ((tgt_lm & lm) != lm && !tgt_is_rel) {
            int32_t lt = mj_cfg_find_cached_lease_tramp(m, tgt, lm);
            if (lt >= 0) {
                *target_io = lt;
            }
            else {
                m->cfg->regions.lease_seal_pending = 1;
            }
        }
    }
}

static int
mj_cfg_flush_pending_leases(MJMethod *m)
{
    uint32_t nb = m->cfg->nblocks;
    for (uint32_t bi = 0; bi < nb; bi++) {
        uint32_t lm = _PyMethodCfg_BlockLeaseMask(m, jit_block_id((int32_t)bi));
        if (lm == 0u) {
            continue;
        }
        uint32_t vm = mj_cfg_block_out_viter_mask(m, (int32_t)bi);
        uint16_t ng = m->cfg->blocks[bi].nguards;
        for (uint16_t g = 0; g < ng; g++) {
            int32_t tgt = m->cfg->blocks[bi].guard_targets[g];
            if (tgt == -1) {
                continue;
            }
            int32_t sealed = mj_cfg_seal_raw_exit_for_masks(m, tgt, vm, lm);
            if (sealed == -1) {
                return -1;
            }
            if (sealed != tgt) {
                m->cfg->blocks[bi].guard_targets[g] = sealed;
                mj_cfg_bump_epoch(m);
            }
        }
        int nsucc = mj_cfg_block_nsucc_raw(&m->cfg->blocks[bi]);
        for (int si = 0; si < nsucc; si++) {
            int32_t tgt = m->cfg->blocks[bi].succ[si];
            if (tgt == -1) {
                continue;
            }
            int32_t sealed = mj_cfg_seal_raw_exit_for_masks(m, tgt, vm, lm);
            if (sealed == -1) {
                return -1;
            }
            if (sealed != tgt) {
                m->cfg->blocks[bi].succ[si] = sealed;
                mj_cfg_bump_epoch(m);
            }
        }
    }
    m->cfg->regions.lease_seal_pending = 0;
    return 0;
}

int
_PyMethodCfg_SealPending(MJMethod *m)
{
    if (!m->cfg->regions.synced) {
        return 0;
    }
    if (m->cfg->regions.lease_seal_pending) {
        if (mj_cfg_flush_pending_leases(m) < 0) {
            return -1;
        }
    }
    if (m->cfg->regions.viter_seal_pending) {
        m->cfg->regions.viter_seal_pending = 0;
        if (m->regions.nviter_loops > 0) {
            if (_PyMethodSpecial_FinalizeVirtualIters(m) < 0 || m->failed) {
                return -1;
            }
            mj_cfg_bump_epoch(m);
            if (_PyMethodCfg_SyncRegions(m) < 0) {
                return -1;
            }
        }
    }
    return 0;
}

/* ---- Atomic CFG mutation primitives (single writer for passes/) ---- */

static inline void
mj_cfg_clear_unused_succs(MJBlock *b, int nsucc)
{
    for (int i = nsucc; i < MJ_MAX_CASES; i++) {
        b->succ[i] = -1;
    }
}

void
_PyMethodCfg_ResetBlockTerm(MJBlock *b, MJTermKind term)
{
    b->term = term;
    if (term != MJ_TERM_MATERIALIZE) {
        b->mat_borrowed_param_mask = 0;
    }
    mj_cfg_clear_unused_succs(b, 0);
}

JitBlockId
_PyMethodCfg_AddBlockInRegion(MJMethod *m, int32_t py_word, uint8_t is_cold,
                              uint32_t viter_mask, uint32_t lease_mask)
{
    int32_t bid = mj_cfg_alloc_block_raw(m, py_word, is_cold);
    if (bid < 0) {
        return JIT_BLOCK_NONE;
    }
    if (m->cfg->regions.synced) {
        if (mj_cfg_ensure_region_cap(m, m->cfg->nblocks) < 0) {
            return JIT_BLOCK_NONE;
        }
        m->cfg->regions.block_viter_mask[bid] = viter_mask;
        m->cfg->regions.block_lease_mask[bid] = lease_mask;
        m->cfg->regions.block_is_viter_boundary[bid] = 0;
        m->cfg->regions.block_is_lease_boundary[bid] = 0;
    }
    mj_cfg_bump_epoch(m);
    return jit_block_id(bid);
}

JitBlockId
_PyMethodCfg_AddBlock(MJMethod *m, int32_t py_word, uint8_t is_cold)
{
    return _PyMethodCfg_AddBlockInRegion(m, py_word, is_cold, 0u, 0u);
}

JitBlockId
_PyMethodCfg_AddBlockFrom(MJMethod *m, int32_t py_word, uint8_t is_cold,
                          JitBlockId parent_bid)
{
    uint32_t vm = _PyMethodCfg_BlockViterMask(m, parent_bid);
    uint32_t lm = _PyMethodCfg_BlockLeaseMask(m, parent_bid);
    return _PyMethodCfg_AddBlockInRegion(m, py_word, is_cold, vm, lm);
}

JitBlockId
_PyMethodCfg_GetMissBlock(MJMethod *m, uint32_t word)
{
    assert(word < m->nwords);
    if (m->winfo[word].miss_block >= 0) {
        return jit_block_id(m->winfo[word].miss_block);
    }
    JitBlockId id = _PyMethodCfg_AddBlock(m, -1, 1);
    if (!jit_block_is_valid(id)) {
        return JIT_BLOCK_NONE;
    }
    _PyMethodCfg_SetExitMiss(m, id, word);
    m->winfo[word].miss_block = id.v;
    return id;
}

JitBlockId
_PyMethodCfg_GetInterpretBlock(MJMethod *m, uint32_t word)
{
    assert(word < m->nwords);
    if (m->winfo[word].interpret_block >= 0) {
        return jit_block_id(m->winfo[word].interpret_block);
    }
    JitBlockId id = _PyMethodCfg_AddBlock(m, -1, 1);
    if (!jit_block_is_valid(id)) {
        return JIT_BLOCK_NONE;
    }
    _PyMethodCfg_SetExitInterpret(m, id, word);
    m->winfo[word].interpret_block = id.v;
    return id;
}

int
_PyMethodCfg_InheritNewBlocks(MJMethod *m, uint32_t nb_before,
                              JitBlockId parent_bid)
{
    if (m->cfg->nblocks <= nb_before) {
        return 0;
    }
    if (m->cfg->regions.synced) {
        if (mj_cfg_ensure_region_cap(m, m->cfg->nblocks) < 0) {
            return -1;
        }
        uint32_t vm = _PyMethodCfg_BlockViterMask(m, parent_bid);
        uint32_t lm = _PyMethodCfg_BlockLeaseMask(m, parent_bid);
        for (uint32_t bi = nb_before; bi < m->cfg->nblocks; bi++) {
            m->cfg->regions.block_viter_mask[bi] = vm;
            m->cfg->regions.block_lease_mask[bi] = lm;
            m->cfg->regions.block_is_viter_boundary[bi] = 0;
            m->cfg->regions.block_is_lease_boundary[bi] = 0;
        }
    }
    mj_cfg_bump_epoch(m);
    return 0;
}

int
_PyMethodCfg_MoveBodyTo(MJMethod *m, JitBlockId src_bid, JitBlockId dst_bid)
{
    _PyJitIR *fresh_ir = _PyJitIR_New(&m->zone, 0);
    if (fresh_ir == NULL) {
        m->failed = 1;
        return -1;
    }
    _PyJitIR_SetLocTab(fresh_ir, m->loctab);
    MJBlock *src = mj_cfg_blk_mut(m, src_bid);
    MJBlock *dst = mj_cfg_blk_mut(m, dst_bid);
    dst->ir = src->ir;
    dst->guard_targets = src->guard_targets;
    dst->nguards = src->nguards;
    dst->guards_cap = src->guards_cap;
    dst->ir_dirty = 1;
    _PyMethodCfg_CopyTerm(m, dst_bid, src_bid);

    src = mj_cfg_blk_mut(m, src_bid);
    src->ir = fresh_ir;
    src->guard_targets = NULL;
    src->nguards = 0;
    src->guards_cap = 0;
    src->ir_dirty = 1;
    _PyMethodCfg_ClearTerm(m, src_bid);
    return 0;
}

void
_PyMethodCfg_SetSuccTarget(MJMethod *m, JitBlockId bid, int idx, MJTarget target)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(idx >= 0 && idx < MJ_MAX_CASES);
    assert(target.raw == -1 ||
           (target.raw >= 0 && (uint32_t)target.raw < m->cfg->nblocks) ||
           (mj_raw_is_exit(target.raw) && mj_raw_to_exit(target.raw).v < m->cfg->exits.n));
    int32_t tgt = target.raw;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    MJBlock *b = &m->cfg->blocks[bid.v];
    if (b->succ[idx] != tgt) {
        b->succ[idx] = tgt;
        mj_cfg_bump_epoch(m);
    }
}

void
_PyMethodCfg_SetSucc(MJMethod *m, JitBlockId bid, int idx, JitBlockId target)
{
    _PyMethodCfg_SetSuccTarget(m, bid, idx, mj_target_from_block(target));
}

void
_PyMethodCfg_SetJumpTarget(MJMethod *m, JitBlockId bid, MJTarget target)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(target.raw == -1 ||
           (target.raw >= 0 && (uint32_t)target.raw < m->cfg->nblocks) ||
           (mj_raw_is_exit(target.raw) && mj_raw_to_exit(target.raw).v < m->cfg->exits.n));
    int32_t tgt = target.raw;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    MJBlock *b = &m->cfg->blocks[bid.v];
    int changed = (b->term != MJ_TERM_JUMP || b->succ[0] != tgt ||
                   b->fast_drain_after != 0 || b->term_loc != JIT_LOC_NONE);
    for (int i = 1; i < MJ_MAX_CASES; i++) {
        if (b->succ[i] != -1) {
            changed = 1;
        }
    }
    b->term = MJ_TERM_JUMP;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->succ[0] = tgt;
    mj_cfg_clear_unused_succs(b, 1);
    if (changed) {
        mj_cfg_bump_epoch(m);
    }
}

void
_PyMethodCfg_SetJump(MJMethod *m, JitBlockId bid, JitBlockId target)
{
    _PyMethodCfg_SetJumpTarget(m, bid, mj_target_from_block(target));
}

void
_PyMethodCfg_SetBranchTarget(MJMethod *m, JitBlockId bid, _PyJitRef cond,
                             MJTarget t_tgt, MJTarget f_tgt)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(t_tgt.raw == -1 ||
           (t_tgt.raw >= 0 && (uint32_t)t_tgt.raw < m->cfg->nblocks) ||
           (mj_raw_is_exit(t_tgt.raw) &&
            mj_raw_to_exit(t_tgt.raw).v < m->cfg->exits.n));
    assert(f_tgt.raw == -1 ||
           (f_tgt.raw >= 0 && (uint32_t)f_tgt.raw < m->cfg->nblocks) ||
           (mj_raw_is_exit(f_tgt.raw) &&
            mj_raw_to_exit(f_tgt.raw).v < m->cfg->exits.n));
    int32_t tb = t_tgt.raw;
    int32_t fb = f_tgt.raw;
    mj_cfg_on_edge_written(m, bid.v, &tb);
    mj_cfg_on_edge_written(m, bid.v, &fb);
    MJBlock *b = &m->cfg->blocks[bid.v];
    b->term = MJ_TERM_BRANCH;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->u.branch.cond = cond;
    b->succ[0] = tb;
    b->succ[1] = fb;
    mj_cfg_clear_unused_succs(b, 2);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetBranch(MJMethod *m, JitBlockId bid, _PyJitRef cond,
                       JitBlockId t_bid, JitBlockId f_bid)
{
    _PyMethodCfg_SetBranchTarget(m, bid, cond,
                                 mj_target_from_block(t_bid),
                                 mj_target_from_block(f_bid));
}

void
_PyMethodCfg_SetJumpWarm(MJMethod *m, JitBlockId bid, JitBlockId target,
                         uint32_t word, uint32_t target_w, uint32_t site_idx)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(target.v == -1 || (target.v >= 0 && (uint32_t)target.v < m->cfg->nblocks));
    int32_t tgt = target.v;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    MJBlock *b = &m->cfg->blocks[bid.v];
    b->term = MJ_TERM_JUMP_WARM;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->succ[0] = tgt;
    mj_cfg_clear_unused_succs(b, 1);
    b->u.jump_warm.word = word;
    b->u.jump_warm.target = target_w;
    b->u.jump_warm.site_idx = site_idx;
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetCases(MJMethod *m, JitBlockId bid, uint16_t call_op,
                      const _PyJitRef *call_args, uint8_t call_nargs,
                      _PyJitRef call_out_slot, uint8_t ncases,
                      uint8_t drain_after, const int32_t *succs,
                      const int16_t *payload_slots,
                      const int16_t *second_slots)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(ncases >= 1 && ncases <= MJ_MAX_CASES);
    assert(call_nargs <= _PyJIT_MAX_ARGS + 1);
    MJBlock *b = &m->cfg->blocks[bid.v];
    b->term = MJ_TERM_CASES;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->u.cases.call_op = call_op;
    b->u.cases.call_nargs = call_nargs;
    b->u.cases.ncases = ncases;
    b->u.cases.drain_after = drain_after;
    b->u.cases.writes_slots_direct = 0;
    b->u.cases.call_out_slot = call_out_slot;
    for (uint8_t i = 0; i < call_nargs; i++) {
        b->u.cases.call_args[i] = call_args[i];
    }
    for (uint8_t i = 0; i < ncases; i++) {
        int32_t s = succs[i];
        assert(s == -1 || (s >= 0 && (uint32_t)s < m->cfg->nblocks) ||
               (mj_raw_is_exit(s) && mj_raw_to_exit(s).v < m->cfg->exits.n));
        mj_cfg_on_edge_written(m, bid.v, &s);
        b->succ[i] = s;
        b->u.cases.payload_slot[i] = payload_slots ? payload_slots[i] : -1;
        b->u.cases.second_slot[i] = second_slots ? second_slots[i] : -1;
    }
    for (int i = ncases; i < MJ_MAX_CASES; i++) {
        b->succ[i] = -1;
        b->u.cases.payload_slot[i] = -1;
        b->u.cases.second_slot[i] = -1;
    }
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetCases2(MJMethod *m, JitBlockId bid, uint16_t call_op,
                       _PyJitRef arg0, JitBlockId dst0, JitBlockId dst1)
{
    int32_t succs[2] = { dst0.v, dst1.v };
    _PyMethodCfg_SetCases(m, bid, call_op, &arg0, 1, _PyJIT_NO_REF, 2, 0,
                          succs, NULL, NULL);
}

void
_PyMethodCfg_MarkCasesWritesSlotsDirect(MJMethod *m, JitBlockId bid)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    MJBlock *b = &m->cfg->blocks[bid.v];
    assert(b->term == MJ_TERM_CASES);
    b->u.cases.writes_slots_direct = 1;
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetTakeArgs(MJMethod *m, JitBlockId bid, JitBlockId target,
                         const MJTermTakeArgs *spec)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(target.v == -1 || (target.v >= 0 && (uint32_t)target.v < m->cfg->nblocks));
    int32_t tgt = target.v;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    MJBlock *b = &m->cfg->blocks[bid.v];
    b->term = MJ_TERM_TAKE_ARGS;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->succ[0] = tgt;
    mj_cfg_clear_unused_succs(b, 1);
    b->u.take_args = *spec;
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetSpendArgs(MJMethod *m, JitBlockId bid, JitBlockId target,
                          uint32_t word, int64_t kept_slot)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(target.v == -1 || (target.v >= 0 && (uint32_t)target.v < m->cfg->nblocks));
    int32_t tgt = target.v;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    MJBlock *b = &m->cfg->blocks[bid.v];
    b->term = MJ_TERM_SPEND_ARGS;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->succ[0] = tgt;
    mj_cfg_clear_unused_succs(b, 1);
    b->u.spend_args.word = word;
    b->u.spend_args.kept_slot = kept_slot;
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetAllocInit(MJMethod *m, JitBlockId bid,
                          JitBlockId ok_bid, JitBlockId err_bid,
                          const MJTermAllocInit *spec)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(ok_bid.v == -1 || (ok_bid.v >= 0 && (uint32_t)ok_bid.v < m->cfg->nblocks));
    assert(err_bid.v == -1 || (err_bid.v >= 0 && (uint32_t)err_bid.v < m->cfg->nblocks));
    int32_t ok = ok_bid.v;
    int32_t err = err_bid.v;
    mj_cfg_on_edge_written(m, bid.v, &ok);
    mj_cfg_on_edge_written(m, bid.v, &err);
    MJBlock *b = &m->cfg->blocks[bid.v];
    b->term = MJ_TERM_ALLOC_INIT;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->succ[0] = ok;
    b->succ[1] = err;
    mj_cfg_clear_unused_succs(b, 2);
    b->u.alloc_init = *spec;
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetMaterialize(MJMethod *m, JitBlockId bid, const MJMatDesc *desc,
                            uint32_t borrowed_param_mask)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->term = MJ_TERM_MATERIALIZE;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->u.materialize.desc = desc;
    b->mat_borrowed_param_mask = borrowed_param_mask;
    mj_cfg_clear_unused_succs(b, 0);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetGenSuspend(MJMethod *m, JitBlockId bid,
                           const MJTermGenSuspend *spec)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->term = MJ_TERM_GEN_SUSPEND;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->u.gen_suspend = *spec;
    mj_cfg_clear_unused_succs(b, 0);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetGenReturn(MJMethod *m, JitBlockId bid,
                          const MJTermGenReturn *spec)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->term = MJ_TERM_GEN_RETURN;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->u.gen_return = *spec;
    mj_cfg_clear_unused_succs(b, 0);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetExitInterpret(MJMethod *m, JitBlockId bid, uint32_t word)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->term = MJ_TERM_EXIT_INTERPRET;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->u.exit.word = word;
    mj_cfg_clear_unused_succs(b, 0);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetExitMiss(MJMethod *m, JitBlockId bid, uint32_t word)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->term = MJ_TERM_EXIT_MISS;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->u.exit.word = word;
    mj_cfg_clear_unused_succs(b, 0);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetExitRaise(MJMethod *m, JitBlockId bid, uint32_t word,
                          uint32_t entry, uint8_t use_frame_ip)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->term = MJ_TERM_EXIT_RAISE;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    b->u.exit_raise.word = word;
    b->u.exit_raise.entry = entry;
    b->u.exit_raise.use_frame_ip = use_frame_ip;
    mj_cfg_clear_unused_succs(b, 0);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetExitRedirect(MJMethod *m, JitBlockId bid)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->term = MJ_TERM_EXIT_REDIRECT;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    mj_cfg_clear_unused_succs(b, 0);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetExitDispatch(MJMethod *m, JitBlockId bid,
                             _PyJitRef frame, _PyJitRef pc, uint8_t entry_zero)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    _PyMethodCfg_ResetBlockTerm(b, MJ_TERM_EXIT_DISPATCH);
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    memset(&b->u.dispatch, 0, sizeof(b->u.dispatch));
    b->u.dispatch.frame = frame;
    b->u.dispatch.pc = pc;
    b->u.dispatch.entry_zero = entry_zero;
    b->u.dispatch.aux_slot = UINT16_MAX;
    b->u.dispatch.ret1_bid = -1;
    b->u.dispatch.ret2_bid = -1;
    b->u.dispatch.tail_t2_bid = -1;
    b->u.dispatch.leaf_fb_bid = -1;
    b->u.dispatch.ret_tpl0 = -1;
    b->u.dispatch.ret_tpl1 = -1;
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_UpdateDispatch(MJMethod *m, JitBlockId bid,
                            const MJTermDispatch *spec)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    assert(b->term == MJ_TERM_EXIT_DISPATCH);
    assert(!(spec->fast_call && spec->leaf_call));
    MJTermDispatch d = *spec;
    if (d.fast_call || d.leaf_call) {
        mj_cfg_on_edge_written(m, bid.v, &d.ret1_bid);
    }
    if (d.fast_call) {
        mj_cfg_on_edge_written(m, bid.v, &d.ret2_bid);
        mj_cfg_on_edge_written(m, bid.v, &d.tail_t2_bid);
    }
    if (d.leaf_call) {
        mj_cfg_on_edge_written(m, bid.v, &d.leaf_fb_bid);
    }
    b->u.dispatch = d;
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetDispatchRet1(MJMethod *m, JitBlockId bid, JitBlockId target)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    assert(MJ_IS_DISPATCH(b) &&
           (b->u.dispatch.fast_call || b->u.dispatch.leaf_call));
    int32_t tgt = target.v;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    if (b->u.dispatch.ret1_bid != tgt) {
        b->u.dispatch.ret1_bid = tgt;
        mj_cfg_bump_epoch(m);
    }
}

void
_PyMethodCfg_ClearTerm(MJMethod *m, JitBlockId bid)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    b->term = MJ_TERM_NONE;
    b->fast_drain_after = 0;
    b->term_loc = JIT_LOC_NONE;
    mj_cfg_clear_unused_succs(b, 0);
    memset(&b->u, 0, sizeof(b->u));
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_CopyTerm(MJMethod *m, JitBlockId dst_bid, JitBlockId src_bid)
{
    MJBlock *dst = mj_cfg_blk_mut(m, dst_bid);
    const MJBlock *src = mj_cfg_blk(m, src_bid);
    dst->term = src->term;
    dst->fast_drain_after = src->fast_drain_after;
    dst->term_loc = src->term_loc;
    dst->mat_borrowed_param_mask = src->mat_borrowed_param_mask;
    dst->u = src->u;
    int nsucc = mj_cfg_block_nsucc_raw(src);
    for (int i = 0; i < nsucc; i++) {
        int32_t s = src->succ[i];
        mj_cfg_on_edge_written(m, dst_bid.v, &s);
        dst->succ[i] = s;
    }
    mj_cfg_clear_unused_succs(dst, nsucc);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_SetGuardTargetEx(MJMethod *m, JitBlockId bid, uint16_t gidx,
                              MJTarget target)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    assert(gidx < b->nguards);
    assert(target.raw == -1 ||
           (target.raw >= 0 && (uint32_t)target.raw < m->cfg->nblocks) ||
           (mj_raw_is_exit(target.raw) && mj_raw_to_exit(target.raw).v < m->cfg->exits.n));
    int32_t tgt = target.raw;
    mj_cfg_on_edge_written(m, bid.v, &tgt);
    if (b->guard_targets[gidx] != tgt) {
        b->guard_targets[gidx] = tgt;
        mj_cfg_bump_epoch(m);
    }
}

void
_PyMethodCfg_SetGuardTarget(MJMethod *m, JitBlockId bid, uint16_t gidx,
                            JitBlockId target)
{
    _PyMethodCfg_SetGuardTargetEx(m, bid, gidx, mj_target_from_block(target));
}

void
_PyMethodCfg_RemoveGuard(MJMethod *m, JitBlockId bid, uint16_t gidx)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    _PyJitIR *ir = b->ir;
    assert(gidx < b->nguards && b->nguards == _PyJitIR_NSnaps(ir));
    for (uint16_t g = gidx; g + 1u < b->nguards; g++) {
        b->guard_targets[g] = b->guard_targets[g + 1u];
    }
    b->nguards--;
    _PyJitIR_RemoveSnap(ir, gidx);
    mj_cfg_bump_epoch(m);
}

void
_PyMethodCfg_TruncateGuards(MJMethod *m, JitBlockId bid, uint32_t keep_nins)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    _PyJitIR *ir = b->ir;
    assert(keep_nins <= _PyJitIR_NIns(ir));
    int32_t old_guards[MJ_MAX_BLOCK_GUARDS];
    uint16_t old_ng = b->nguards;
    if (old_ng > 0) {
        memcpy(old_guards, b->guard_targets, (size_t)old_ng * sizeof(int32_t));
    }
    uint16_t new_ng = 0;
    uint16_t src_for_new[MJ_MAX_BLOCK_GUARDS];
    _PyJitIR_CompactGuardSnaps(ir, keep_nins, &new_ng, src_for_new);
    for (uint16_t g = 0; g < new_ng; g++) {
        assert(src_for_new[g] < old_ng);
        b->guard_targets[g] = old_guards[src_for_new[g]];
    }
    b->nguards = new_ng;
    mj_cfg_bump_epoch(m);
}

void
_PyMethodOpt_CompactBlockGuards(MJMethod *m, JitBlockId bid)
{
    MJBlock *b = mj_cfg_blk_mut(m, bid);
    _PyJitIR *ir = b->ir;
    assert(b->nguards == _PyJitIR_NSnaps(ir));
    uint16_t remap[MJ_MAX_BLOCK_GUARDS];
    int32_t new_targets[MJ_MAX_BLOCK_GUARDS];
    uint16_t new_n = 0;
    for (uint16_t g = 0; g < b->nguards; g++) {
        remap[g] = _PyJIT_NO_SNAP;
    }
    int changed = 0;
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        uint16_t s = sp.ins[k].snap;
        if (s != _PyJIT_NO_SNAP) {
            assert(s < b->nguards);
            if (remap[s] == _PyJIT_NO_SNAP) {
                remap[s] = new_n;
                if (new_n != s) {
                    changed = 1;
                }
                new_targets[new_n] = b->guard_targets[s];
                new_n++;
            }
        }
    }
    if (changed || new_n != b->nguards) {
        b->ir_dirty = 1;
        _PyJitIR_RemapGuardSnaps(ir, remap, b->nguards, new_n);
        if (new_n > 0) {
            memcpy(b->guard_targets, new_targets, (size_t)new_n * sizeof(int32_t));
        }
        b->nguards = new_n;
    }
}

static int
mj_cfg_block_remap_edges(MJBlock *b,
                         int32_t (*map_fn)(int32_t target, void *ctx),
                         void *ctx)
{
    int changed = 0;
    int nsucc = mj_cfg_block_nsucc_raw(b);
    for (int si = 0; si < nsucc; si++) {
        int32_t old_t = b->succ[si];
        if (old_t >= 0) {
            int32_t new_t = map_fn(old_t, ctx);
            if (new_t != old_t) {
                b->succ[si] = new_t;
                changed = 1;
            }
        }
    }
    for (uint16_t g = 0; g < b->nguards; g++) {
        int32_t old_t = b->guard_targets[g];
        if (old_t >= 0) {
            int32_t new_t = map_fn(old_t, ctx);
            if (new_t != old_t) {
                b->guard_targets[g] = new_t;
                changed = 1;
            }
        }
    }
#define MJ_REMAP_AUX(id, field, cond)                                         \
    do {                                                                      \
        if ((cond) && (field) >= 0) {                                         \
            int32_t _old = (field);                                           \
            int32_t _new = map_fn(_old, ctx);                                 \
            if (_new != _old) {                                               \
                (field) = _new;                                               \
                changed = 1;                                                  \
            }                                                                 \
        }                                                                     \
    } while (0);
    MJ_BLOCK_AUX_EDGES(b, MJ_REMAP_AUX)
#undef MJ_REMAP_AUX
    return changed;
}

typedef struct {
    MJMethod *m;
    int32_t   bid;
    int32_t (*map_fn)(int32_t target, void *ctx);
    void     *ctx;
} MJCfgRemapWrapCtx;

static int32_t
mj_cfg_remap_wrap_cb(int32_t target, void *vctx)
{
    MJCfgRemapWrapCtx *wc = (MJCfgRemapWrapCtx *)vctx;
    int32_t new_t = wc->map_fn(target, wc->ctx);
    if (new_t != target) {
        mj_cfg_on_edge_written(wc->m, wc->bid, &new_t);
    }
    return new_t;
}

int
_PyMethodCfg_RemapEdges(MJMethod *m, JitBlockId bid,
                        int32_t (*map_fn)(int32_t target, void *ctx),
                        void *ctx)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    MJCfgRemapWrapCtx wc = {
        .m = m,
        .bid = bid.v,
        .map_fn = map_fn,
        .ctx = ctx,
    };
    int changed = mj_cfg_block_remap_edges(&m->cfg->blocks[bid.v],
                                           mj_cfg_remap_wrap_cb, &wc);
    if (changed) {
        mj_cfg_bump_epoch(m);
    }
    return changed;
}

typedef struct {
    int32_t old_target;
    int32_t new_target;
} MJRedirectCtx;

static int32_t
mj_redirect_map_cb(int32_t target, void *vctx)
{
    const MJRedirectCtx *rc = (const MJRedirectCtx *)vctx;
    return target == rc->old_target ? rc->new_target : target;
}

int
_PyMethodCfg_RedirectEdge(MJMethod *m, JitBlockId bid,
                          JitBlockId old_t, JitBlockId new_t)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    assert(new_t.v == -1 || (new_t.v >= 0 && (uint32_t)new_t.v < m->cfg->nblocks));
    MJRedirectCtx rc = { .old_target = old_t.v, .new_target = new_t.v };
    return _PyMethodCfg_RemapEdges(m, bid, mj_redirect_map_cb, &rc);
}

void
_PyMethodCfg_SetEntry(MJMethod *m, uint32_t word, JitBlockId bid)
{
    assert(word < m->nwords);
    assert(bid.v == -1 || (bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks));
    if (m->winfo[word].entry_block != bid.v) {
        m->winfo[word].entry_block = bid.v;
        mj_cfg_bump_epoch(m);
    }
}

int
_PyMethodCfg_RedirectEntries(MJMethod *m, JitBlockId old_bid, JitBlockId new_bid)
{
    assert(old_bid.v >= 0 && (uint32_t)old_bid.v < m->cfg->nblocks);
    assert(new_bid.v == -1 || (new_bid.v >= 0 && (uint32_t)new_bid.v < m->cfg->nblocks));
    if (old_bid.v == new_bid.v) {
        return 0;
    }
    int changed = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].ebb_head == w &&
            m->winfo[w].entry_block == old_bid.v)
        {
            m->winfo[w].entry_block = new_bid.v;
            changed = 1;
        }
    }
    if (changed) {
        mj_cfg_bump_epoch(m);
    }
    return changed;
}

int
_PyMethodCfg_MarkNoExtEntry(MJMethod *m, JitBlockId bid)
{
    assert(bid.v >= 0 && (uint32_t)bid.v < m->cfg->nblocks);
    if (!m->cfg->blocks[bid.v].no_ext_entry) {
        m->cfg->blocks[bid.v].no_ext_entry = 1;
        mj_cfg_bump_epoch(m);
        return 1;
    }
    return 0;
}

void
_PyMethodCfg_TransferViterDivert(MJMethod *m, JitBlockId src_bid,
                                 JitBlockId dst_bid)
{
    MJBlock *sb = mj_cfg_blk_mut(m, src_bid);
    MJBlock *db = mj_cfg_blk_mut(m, dst_bid);
    if (sb->has_viter_divert) {
        int32_t tgt = sb->viter_divert_bid;
        mj_cfg_on_edge_written(m, dst_bid.v, &tgt);
        db->has_viter_divert = 1;
        db->viter_divert_bid = tgt;
        sb->has_viter_divert = 0;
        sb->viter_divert_bid = 0;
        mj_cfg_bump_epoch(m);
    }
}

/* ---- CFG reachability, threading, and exit deduplication ---- */

static int
mj_ir_is_const_only(const _PyJitIR *ir)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        if (sp.ins[k].op != _PyJIT_OP_core_Const) {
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
    const MJBlock *b = &m->cfg->blocks[bid];
    return !b->has_body_gate && b->nguards == 0 &&
           b->has_fast_ret == 0 &&
           !_PyMethodCfg_HasAuxEdges(m, jit_block_id(bid)) &&
           b->fast_drain_after == 0 &&
           !_PyMethodCfg_IsRegionBoundary(m, jit_block_id(bid)) &&
           b->term == MJ_TERM_JUMP && b->succ[0] >= 0 && b->succ[0] != bid &&
           mj_ir_is_const_only(b->ir);
}

static int32_t
mj_resolve_empty(const MJMethod *m, int32_t bid)
{
    int32_t slow = bid, fast = bid;
    while (mj_is_empty_jump(m, fast)) {
        fast = m->cfg->blocks[fast].succ[0];
        if (!mj_is_empty_jump(m, fast)) {
            return fast;
        }
        fast = m->cfg->blocks[fast].succ[0];
        slow = m->cfg->blocks[slow].succ[0];
        if (fast == slow) {
            return bid;
        }
    }
    return fast;
}

static int32_t
mj_thread_map_cb(int32_t target, void *vctx)
{
    return mj_resolve_empty((const MJMethod *)vctx, target);
}

static int
mj_thread_empty_jumps(MJMethod *m)
{
    int changed = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].entry_block >= 0)
        {
            int32_t eb = m->winfo[w].entry_block;
            int32_t resolved = mj_resolve_empty(m, eb);
            if (resolved != eb &&
                (!m->cfg->blocks[eb].no_ext_entry || m->cfg->blocks[resolved].no_ext_entry))
            {
                _PyMethodCfg_SetEntry(m, w, jit_block_id(resolved));
                changed = 1;
            }
        }
    }
    for (uint32_t bi = 0; bi < m->cfg->nblocks; bi++) {
        if (_PyMethodCfg_RemapEdges(m, jit_block_id((int32_t)bi),
                                    mj_thread_map_cb, m))
        {
            changed = 1;
        }
    }
    return changed;
}

static inline uint64_t
mj_hash_empty_exit(const MJBlock *b)
{
    uint64_t h = (uint64_t)b->term * 0x9e3779b97f4a7c15ULL;
    if (b->term == MJ_TERM_EXIT_RAISE) {
        h ^= (((uint64_t)b->u.exit_raise.word << 32) |
              (uint64_t)b->u.exit_raise.entry) ^
             ((uint64_t)b->u.exit_raise.use_frame_ip << 63);
    }
    else {
        h ^= (uint64_t)b->u.exit.word;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

static int32_t
mj_dedup_map_cb(int32_t target, void *vctx)
{
    const int32_t *remap = (const int32_t *)vctx;
    return remap[target];
}

static int
mj_block_is_dedup_exit(const MJMethod *m, uint32_t bi)
{
    const MJBlock *b = &m->cfg->blocks[bi];
    JitBlockId bid = jit_block_id((int32_t)bi);
    if (_PyJitIR_NIns(b->ir) != 0 || b->has_body_gate ||
        b->has_fast_ret != 0 || _PyMethodCfg_HasAuxEdges(m, bid) ||
        b->fast_drain_after != 0 ||
        _PyMethodCfg_IsRegionBoundary(m, bid) ||
        _PyMethodCfg_BlockViterMask(m, bid) != 0u ||
        _PyMethodCfg_BlockLeaseMask(m, bid) != 0u)
    {
        return 0;
    }
    return b->term == MJ_TERM_EXIT_REDIRECT ||
           b->term == MJ_TERM_EXIT_RAISE ||
           b->term == MJ_TERM_EXIT_MISS ||
           b->term == MJ_TERM_EXIT_INTERPRET;
}

static int
mj_dedup_empty_exits(MJMethod *m)
{
    uint32_t nb = m->cfg->nblocks;
    uint32_t ncand = 0;
    uint32_t nredir = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!mj_block_is_dedup_exit(m, bi)) {
            continue;
        }
        if (m->cfg->blocks[bi].term == MJ_TERM_EXIT_REDIRECT) {
            nredir++;
        }
        else {
            ncand++;
        }
    }
    if (ncand <= 1 && nredir <= 1) {
        return 0;
    }
    int32_t *remap = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(int32_t));
    if (remap == NULL) {
        return 0;
    }
    int32_t ht_stack[256];
    int32_t *ht = NULL;
    uint32_t ht_mask = 0;
    if (ncand >= 2) {
        uint32_t ht_cap = 16;
        uint32_t need = (ncand <= (UINT32_MAX >> 2)) ? (ncand * 2u) : ncand;
        while (ht_cap < need && ht_cap < (1u << 30)) {
            ht_cap <<= 1;
        }
        if (ht_cap <= 256) {
            ht = ht_stack;
        }
        else {
            ht = _PyJitZone_Alloc(&m->zone, (size_t)ht_cap * sizeof(int32_t));
            if (ht == NULL) {
                return 0;
            }
        }
        memset(ht, 0xFF, (size_t)ht_cap * sizeof(int32_t));
        ht_mask = ht_cap - 1u;
    }
    int32_t canon_redirect = -1;
    int changed = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        remap[bi] = (int32_t)bi;
        if (!mj_block_is_dedup_exit(m, bi)) {
            continue;
        }
        const MJBlock *b = &m->cfg->blocks[bi];
        if (b->term == MJ_TERM_EXIT_REDIRECT) {
            if (canon_redirect < 0) {
                canon_redirect = (int32_t)bi;
            }
            else {
                remap[bi] = canon_redirect;
                changed = 1;
            }
        }
        else if (ht != NULL) {
            uint32_t slot = (uint32_t)mj_hash_empty_exit(b) & ht_mask;
            for (;;) {
                int32_t prev = ht[slot];
                if (prev < 0) {
                    ht[slot] = (int32_t)bi;
                    break;
                }
                const MJBlock *p = &m->cfg->blocks[prev];
                if (p->term == b->term) {
                    int same = (b->term == MJ_TERM_EXIT_RAISE)
                        ? (p->u.exit_raise.word == b->u.exit_raise.word &&
                           p->u.exit_raise.entry == b->u.exit_raise.entry &&
                           p->u.exit_raise.use_frame_ip == b->u.exit_raise.use_frame_ip)
                        : (p->u.exit.word == b->u.exit.word);
                    if (same) {
                        remap[bi] = prev;
                        changed = 1;
                        break;
                    }
                }
                slot = (slot + 1u) & ht_mask;
            }
        }
    }
    if (!changed) {
        return 0;
    }
    int edge_changed = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].entry_block >= 0)
        {
            int32_t old_eb = m->winfo[w].entry_block;
            int32_t new_eb = remap[old_eb];
            if (new_eb != old_eb) {
                _PyMethodCfg_SetEntry(m, w, jit_block_id(new_eb));
                edge_changed = 1;
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (_PyMethodCfg_RemapEdges(m, jit_block_id((int32_t)bi),
                                    mj_dedup_map_cb, remap))
        {
            edge_changed = 1;
        }
    }
    return edge_changed;
}

static int
mj_cfg_block_to_exit_action(const MJBlock *b, MJExitAction *out)
{
    memset(out, 0, sizeof(*out));
    switch (b->term) {
        case MJ_TERM_EXIT_INTERPRET:
            out->kind = MJ_EXIT_INTERPRET;
            out->word = b->u.exit.word;
            return 1;
        case MJ_TERM_EXIT_MISS:
            out->kind = MJ_EXIT_MISS;
            out->word = b->u.exit.word;
            return 1;
        case MJ_TERM_EXIT_RAISE:
            out->kind = MJ_EXIT_RAISE;
            out->word = b->u.exit_raise.word;
            out->entry = b->u.exit_raise.entry;
            out->use_frame_ip = b->u.exit_raise.use_frame_ip;
            return 1;
        case MJ_TERM_EXIT_REDIRECT:
            out->kind = MJ_EXIT_REDIRECT;
            return 1;
        default:
            return 0;
    }
}

static void
mj_cfg_compact_outlined_blocks(MJMethod *m, const uint8_t *drop)
{
    uint32_t nb = m->cfg->nblocks;
    int32_t *new_id = _PyJitZone_AllocRaw(&m->zone, (size_t)nb * sizeof(int32_t));
    if (new_id == NULL) {
        return;
    }
    uint32_t out_n = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (drop[bi]) {
            new_id[bi] = -1;
        }
        else {
            new_id[bi] = (int32_t)out_n++;
        }
    }
    if (out_n == nb || out_n == 0) {
        return;
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        int32_t nid = new_id[bi];
        if (nid < 0) {
            continue;
        }
        if ((uint32_t)nid != bi) {
            m->cfg->blocks[nid] = m->cfg->blocks[bi];
        }
        MJBlock *b = &m->cfg->blocks[nid];
        b->id = (uint32_t)nid;
        int nsucc = mj_cfg_block_nsucc_raw(b);
        for (int si = 0; si < nsucc; si++) {
            if (b->succ[si] >= 0) {
                assert(new_id[b->succ[si]] >= 0);
                b->succ[si] = new_id[b->succ[si]];
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (b->guard_targets[g] >= 0) {
                assert(new_id[b->guard_targets[g]] >= 0);
                b->guard_targets[g] = new_id[b->guard_targets[g]];
            }
        }
#define MJ_COMPACT_AUX(id, field, cond)                                       \
        do {                                                                  \
            if ((cond) && (field) >= 0) {                                     \
                assert(new_id[(field)] >= 0);                                 \
                (field) = new_id[(field)];                                    \
            }                                                                 \
        } while (0);
        MJ_BLOCK_AUX_EDGES(b, MJ_COMPACT_AUX)
#undef MJ_COMPACT_AUX
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].entry_block >= 0) {
            m->winfo[w].entry_block = new_id[m->winfo[w].entry_block];
        }
        if (m->winfo[w].miss_block >= 0) {
            m->winfo[w].miss_block = new_id[m->winfo[w].miss_block];
        }
        if (m->winfo[w].interpret_block >= 0) {
            m->winfo[w].interpret_block = new_id[m->winfo[w].interpret_block];
        }
    }
    if (m->plan.shared_ret_deliver_bid_plus1 > 0) {
        int32_t nid = new_id[m->plan.shared_ret_deliver_bid_plus1 - 1];
        m->plan.shared_ret_deliver_bid_plus1 = nid >= 0 ? nid + 1 : 0;
    }
    if (m->plan.shared_ret_funcobj_bid_plus1 > 0) {
        int32_t nid = new_id[m->plan.shared_ret_funcobj_bid_plus1 - 1];
        m->plan.shared_ret_funcobj_bid_plus1 = nid >= 0 ? nid + 1 : 0;
    }
    m->cfg->nblocks = out_n;
    if (m->cfg->regions.synced) {
        m->cfg->regions.synced = 0;
        (void)_PyMethodCfg_SyncRegions(m);
    }
    mj_cfg_bump_epoch(m);
}

int
_PyMethodCfg_OutlineEmptyExits(MJMethod *m)
{
    uint32_t nb = m->cfg->nblocks;
    if (nb <= 1) {
        return 0;
    }
    uint8_t *pinned = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    int32_t *exit_raw = _PyJitZone_AllocRaw(&m->zone, (size_t)nb * sizeof(int32_t));
    if (pinned == NULL || exit_raw == NULL) {
        return 0;
    }
    /* Pin any block referenced as a word entry, aux target, or by a
     * non-outlinable terminator / active region block. */
    for (uint32_t w = 0; w < m->nwords; w++) {
        int32_t eb = m->winfo[w].entry_block;
        if (eb >= 0 && (uint32_t)eb < nb) {
            pinned[eb] = 1;
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->cfg->blocks[bi];
        int32_t aux[MJ_AUX_COUNT];
        (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)bi), aux);
        for (int ai = 0; ai < MJ_AUX_COUNT; ai++) {
            if (aux[ai] >= 0 && (uint32_t)aux[ai] < nb) {
                pinned[aux[ai]] = 1;
            }
        }
        int in_region = (_PyMethodCfg_BlockViterMask(m, jit_block_id((int32_t)bi)) != 0u ||
                         _PyMethodCfg_BlockLeaseMask(m, jit_block_id((int32_t)bi)) != 0u);
        int term_can_outline = (b->term == MJ_TERM_JUMP ||
                                b->term == MJ_TERM_BRANCH ||
                                b->term == MJ_TERM_CASES);
        int nsucc = mj_cfg_block_nsucc_raw(b);
        if (in_region || !term_can_outline) {
            for (int si = 0; si < nsucc; si++) {
                if (b->succ[si] >= 0 && (uint32_t)b->succ[si] < nb) {
                    pinned[b->succ[si]] = 1;
                }
            }
        }
        if (in_region) {
            for (uint16_t g = 0; g < b->nguards; g++) {
                int32_t gt = b->guard_targets[g];
                if (gt >= 0 && (uint32_t)gt < nb) {
                    pinned[gt] = 1;
                }
            }
        }
    }

    uint32_t noutlined = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        exit_raw[bi] = -1;
        if (pinned[bi] || !mj_block_is_dedup_exit(m, bi)) {
            continue;
        }
        MJExitAction act;
        if (!mj_cfg_block_to_exit_action(&m->cfg->blocks[bi], &act)) {
            continue;
        }
        MJExitId eid = _PyMethodCfg_InternExit(m, &act);
        if (eid.v == UINT32_MAX) {
            return 0;
        }
        exit_raw[bi] = mj_exit_to_raw(eid);
        noutlined++;
    }
    if (noutlined == 0) {
        return 0;
    }

    int changed = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        MJBlock *b = &m->cfg->blocks[bi];
        int term_can_outline = (b->term == MJ_TERM_JUMP ||
                                b->term == MJ_TERM_BRANCH ||
                                b->term == MJ_TERM_CASES);
        if (term_can_outline) {
            int nsucc = mj_cfg_block_nsucc_raw(b);
            for (int si = 0; si < nsucc; si++) {
                int32_t s = b->succ[si];
                if (s >= 0 && (uint32_t)s < nb && exit_raw[s] <= -2) {
                    b->succ[si] = exit_raw[s];
                    changed = 1;
                }
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb && exit_raw[gt] <= -2) {
                b->guard_targets[g] = exit_raw[gt];
                changed = 1;
            }
        }
    }
    if (!changed) {
        return 0;
    }
    mj_cfg_bump_epoch(m);

    /* Physically reclaim outlined blocks when no region tables cache block IDs,
     * cutting nblocks by ~22-28% before DomBuild, RegAlloc, and Verify. */
    if (m->regions.nviter_loops == 0 &&
        m->cfg->regions.nregions == 0 &&
        m->cfg->regions.nleases == 0)
    {
        uint8_t *drop = _PyJitZone_Alloc(&m->zone, (size_t)nb);
        if (drop != NULL) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (exit_raw[bi] <= -2) {
                    drop[bi] = 1;
                }
            }
            mj_cfg_compact_outlined_blocks(m, drop);
        }
    }
    return 1;
}

void
_PyMethodJit_ThreadAndDedupCFG(MJMethod *m)
{
    (void)mj_thread_empty_jumps(m);
    (void)mj_dedup_empty_exits(m);
    (void)_PyMethodCfg_OutlineEmptyExits(m);
}

int
_PyMethodPass_ThreadCfg(MJMethod *m, MJPassCtx *ctx)
{
    (void)ctx;
    int c1 = mj_thread_empty_jumps(m);
    int c2 = mj_dedup_empty_exits(m);
    int c3 = _PyMethodCfg_OutlineEmptyExits(m);
    return (c1 || c2 || c3) ? MJ_PASS_CHANGED_CFG : MJ_PASS_UNCHANGED;
}

/* ---- Canonical reachability and external-entry queries ---- */

int
_PyMethodCfg_WordIsExtEntry(const MJMethod *m, uint32_t w)
{
    if (w >= m->nwords) {
        return 0;
    }
    const MJWordInfo *wi = &m->winfo[w];
    if (!wi->is_head || !wi->lowered || wi->ebb_head != w) {
        return 0;
    }
    int32_t eb = wi->entry_block;
    if (eb < 0 || (uint32_t)eb >= m->cfg->nblocks) {
        return 0;
    }
    return w == 0 || !m->cfg->blocks[eb].no_ext_entry;
}

int32_t
_PyMethodCfg_EntryWordOfBlock(const MJMethod *m, JitBlockId bid)
{
    if (bid.v < 0 || (uint32_t)bid.v >= m->cfg->nblocks) {
        return -1;
    }
    const MJBlock *b = &m->cfg->blocks[bid.v];
    if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
        uint32_t w = (uint32_t)b->py_word;
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].ebb_head == w &&
            m->winfo[w].entry_block == bid.v)
        {
            return (int32_t)w;
        }
    }
    if (b->py_word < 0 && b->term == MJ_TERM_JUMP &&
        b->succ[0] >= 0 && (uint32_t)b->succ[0] < m->cfg->nblocks)
    {
        int32_t sw = m->cfg->blocks[b->succ[0]].py_word;
        if (sw >= 0 && (uint32_t)sw < m->nwords &&
            m->winfo[sw].is_head && m->winfo[sw].lowered &&
            m->winfo[sw].ebb_head == (uint32_t)sw &&
            m->winfo[sw].entry_block == bid.v)
        {
            return sw;
        }
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].ebb_head == w &&
            m->winfo[w].entry_block == bid.v)
        {
            return (int32_t)w;
        }
    }
    return -1;
}

MJEntryKind
_PyMethodCfg_EntryKind(const MJMethod *m, JitBlockId bid)
{
    if (bid.v < 0 || (uint32_t)bid.v >= m->cfg->nblocks) {
        return MJ_ENTRY_INTERNAL;
    }
    int32_t w = _PyMethodCfg_EntryWordOfBlock(m, bid);
    if (w < 0 || !_PyMethodCfg_WordIsExtEntry(m, (uint32_t)w)) {
        return MJ_ENTRY_INTERNAL;
    }
    const MJBlock *b = &m->cfg->blocks[bid.v];
    if (b->is_cold && b->py_word < 0 && b->term == MJ_TERM_JUMP &&
        b->succ[0] >= 0 && (uint32_t)b->succ[0] < m->cfg->nblocks &&
        m->cfg->blocks[b->succ[0]].no_ext_entry)
    {
        return MJ_ENTRY_GUARDED_EXTERNAL;
    }
    return MJ_ENTRY_EXTERNAL;
}

int
_PyMethodCfg_BlockIsExtEntry(const MJMethod *m, JitBlockId bid)
{
    return _PyMethodCfg_EntryKind(m, bid) != MJ_ENTRY_INTERNAL;
}

/* ---- Stack-local edge-transition builder (MJTransition) ---- */

int
_PyMethodCfg_EmitDrainGuardIR(_PyJitIR *ir, uint16_t snap, int check_switch)
{
    JitLocId saved_loc = _PyJitIR_CurLoc(ir);
    JitLocTable *lt = _PyJitIR_LocTab(ir);
    if (lt != NULL && saved_loc == JIT_LOC_NONE) {
        uint32_t n = _PyJitIR_NIns(ir);
        JitLocId last_loc = n > 0 ? _PyJitIR_InsLoc(ir, n - 1) : JIT_LOC_NONE;
        if (last_loc != JIT_LOC_NONE) {
            _PyJitIR_SetCurLoc(ir, last_loc);
        }
        else {
            JitLocEntry syn = {
                .parent = JIT_LOC_NONE,
                .cw = JIT_LOC_NO_CW,
                .aux = JIT_LOC_NO_AUX,
                .code = 0,
                .tpl = JIT_LOC_NO_TPL,
                .macro = 0,
                .kind = (uint8_t)JIT_LOC_SYNTHETIC,
                .flags = 0,
            };
            _PyJitIR_SetCurLoc(ir, _PyJitLocTable_Append(lt, &syn));
        }
    }
    _PyJitIns fi = {
        .op = _PyJIT_OP_own_DrainFence, .rep = _PyJIT_REP_NONE, .nargs = 0,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = snap, .field = _PyJIT_FIELD_COUNT,
        .imm = check_switch ? _PyJIT_DRAIN_FENCE_SWITCH
                            : _PyJIT_DRAIN_FENCE_FINALIZERS,
    };
    _PyJitIR_Emit(ir, &fi, NULL);
    _PyJitIR_SetCurLoc(ir, saved_loc);
    return _PyJitIR_Error(ir) ? -1 : 0;
}

int
_PyMethodCfg_EmitCloseGroup(MJMethod *m, JitBlockId bid, JitRewriter *rw,
                            const JitCloseGroup *g, uint16_t *guard_idx)
{
    if (m == NULL || g == NULL || !jit_block_is_valid(bid)) {
        return -1;
    }
    uint16_t ng = _PyJIT_NO_SNAP;
    if (g->mode == JIT_CLOSE_NODRAIN && g->resume_word != UINT32_MAX) {
        MJTransition tr;
        if (_PyMethodCfg_TransitionBegin(m, bid, g->origin_word, g->resume_word,
                                         MJ_EDGE_INTERPRET, &tr) < 0)
        {
            return -1;
        }
        tr.obligations = MJ_TR_OBL_NODRAIN_CLOSE;
        if (g->check_switch) {
            tr.obligations |= MJ_TR_OBL_CHECK_SWITCH;
        }
        MJBlockEmit dbe;
        _PyMethodJit_BeInit(&dbe, m, bid.v, g->origin_word, MJ_FRAME_LIVE, NULL);
        if (_PyMethodCfg_TransitionFinish(&dbe, &tr) < 0) {
            return -1;
        }
        int gidx = _PyMethodCfg_AddGuard(m, bid, jit_block_id(tr.cold_bid));
        if (gidx < 0) {
            return -1;
        }
        ng = (uint16_t)gidx;
        if (guard_idx != NULL) {
            *guard_idx = ng;
        }
    }
    if (rw != NULL) {
        return _PyJitRw_EmitCloseGroup(rw, g, ng);
    }
    JitRewriter *local_rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
    if (local_rw == NULL) {
        m->failed = 1;
        return -1;
    }
    if (_PyJitRw_EmitCloseGroup(local_rw, g, ng) < 0) {
        _PyJitRw_Abort(local_rw);
        m->failed = 1;
        return -1;
    }
    if (_PyJitRw_Commit(local_rw) & JIT_CHANGE_ERROR) {
        m->failed = 1;
        return -1;
    }
    return m->failed ? -1 : 0;
}

int
_PyMethodCfg_EmitInlineDrainIR(MJMethod *m, _PyJitIR *ir,
                               uint32_t origin_cw, uint32_t resume_cw)
{
    JitLocId saved_loc = _PyJitIR_CurLoc(ir);
    JitLocTable *lt = _PyJitIR_LocTab(ir);
    if (lt != NULL) {
        JitLocEntry be_e = {
            .parent = JIT_LOC_NONE,
            .cw = origin_cw < m->nwords ? origin_cw : JIT_LOC_NO_CW,
            .aux = JIT_LOC_NO_AUX,
            .code = 0,
            .tpl = JIT_LOC_NO_TPL,
            .macro = 0,
            .kind = (uint8_t)(origin_cw < m->nwords ? JIT_LOC_BODY : JIT_LOC_SYNTHETIC),
            .flags = 0,
        };
        JitLocId body_loc = _PyJitLocTable_Append(lt, &be_e);
        if (body_loc == JIT_LOC_NONE) {
            m->failed = 1;
            return -1;
        }
        _PyJitIR_SetCurLoc(ir, body_loc);
    }
    if (origin_cw < m->nwords) {
        _PyJitIns fr_ins = {
            .op = _PyJIT_OP_core_Frame, .rep = _PyJIT_REP_PTR,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        };
        _PyJitRef fr = _PyJitIR_Emit(ir, &fr_ins, NULL);
        _PyJitIns ip_ci = {
            .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_PTR,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            .imm = (int64_t)(uintptr_t)&m->words[origin_cw],
        };
        _PyJitRef ip = _PyJitIR_Emit(ir, &ip_ci, NULL);
        _PyJitRef sa[2] = {fr, ip};
        _PyJitIns ip_st = {
            .op = _PyJIT_OP_frame_WriteHdr, .rep = _PyJIT_REP_NONE,
            .nargs = 2, .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Frame_instr_ptr, .imm = -1,
        };
        (void)_PyJitIR_Emit(ir, &ip_st, sa);
    }
    _PyJitIns ts_ins = {
        .op = _PyJIT_OP_core_Thread, .rep = _PyJIT_REP_PTR,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ts = _PyJitIR_Emit(ir, &ts_ins, NULL);
    if (lt != NULL && origin_cw < m->nwords &&
        resume_cw < m->nwords && origin_cw != resume_cw)
    {
        JitLocId drain_loc = mj_make_drain_loc(m, origin_cw, resume_cw);
        if (drain_loc == JIT_LOC_NONE) {
            _PyJitIR_SetCurLoc(ir, saved_loc);
            return -1;
        }
        _PyJitIR_SetCurLoc(ir, drain_loc);
    }
    _PyJitIns dr = {
        .op = _PyJIT_OP_frame_DrainFinalizers,
        .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
    };
    (void)_PyJitIR_Emit(ir, &dr, &ts);
    _PyJitIR_SetCurLoc(ir, saved_loc);
    return _PyJitIR_Error(ir) ? -1 : 0;
}

int
_PyMethodCfg_TransitionBegin(const MJMethod *m, JitBlockId from_bid,
                             uint32_t origin_cw, uint32_t resume_cw,
                             MJTransitionKind kind, MJTransition *out)
{
    if (from_bid.v < 0 || (uint32_t)from_bid.v >= m->cfg->nblocks) {
        return -1;
    }
    out->from_bid = from_bid.v;
    out->origin_cw = origin_cw;
    out->resume_cw = resume_cw;
    out->active.viters = _PyMethodCfg_BlockViterMask(m, from_bid);
    out->active.leases = _PyMethodCfg_BlockLeaseMask(m, from_bid);
    out->kind = kind;
    out->obligations = 0;
    out->cold_bid = -1;
    out->cont_bid = -1;
    return 0;
}

int
_PyMethodCfg_TransitionFinish(MJBlockEmit *be, MJTransition *tr)
{
    MJMethod *m = be->m;
    if (tr->kind == MJ_EDGE_MATERIALIZE) {
        if ((tr->obligations & MJ_TR_OBL_NODRAIN_CLOSE) != 0) {
            if (tr->cold_bid < 0) {
                return -1;
            }
            if (_PyMethodJit_BeEmitDrainFence(
                    be, tr->cold_bid,
                    (tr->obligations & MJ_TR_OBL_CHECK_SWITCH) != 0) < 0)
            {
                return -1;
            }
        }
        if (tr->cont_bid >= 0) {
            _PyMethodCfg_SetJump(m, jit_block_id(be->bid),
                                 jit_block_id(tr->cont_bid));
        }
        return m->failed ? -1 : 0;
    }

    if (tr->kind == MJ_EDGE_INTERPRET) {
        if (tr->origin_cw >= m->nwords || tr->resume_cw >= m->nwords) {
            return -1;
        }
        if ((tr->obligations & MJ_TR_OBL_INLINE_DRAIN) != 0) {
            return _PyMethodCfg_EmitInlineDrainIR(
                m, m->cfg->blocks[be->bid].ir, tr->origin_cw, tr->resume_cw);
        }
        JitBlockId interp_bid = _PyMethodCfg_GetInterpretBlock(m, tr->resume_cw);
        JitBlockId drain_bid = _PyMethodCfg_AddBlockInRegion(
            m, -1, 1, tr->active.viters, tr->active.leases);
        if (!jit_block_is_valid(interp_bid) || !jit_block_is_valid(drain_bid)) {
            return -1;
        }
        JitBlockId exit_bid = _PyMethodCfg_SealExitForMasks(
            m, interp_bid, tr->active.viters, tr->active.leases);
        if (!jit_block_is_valid(exit_bid)) {
            return -1;
        }
        if (_PyMethodCfg_EmitInlineDrainIR(
                m, m->cfg->blocks[drain_bid.v].ir, tr->origin_cw, tr->resume_cw) < 0)
        {
            return -1;
        }
        _PyMethodCfg_SetJump(m, drain_bid, exit_bid);
        tr->cold_bid = drain_bid.v;
        return m->failed ? -1 : 0;
    }

    if (tr->cont_bid >= 0) {
        _PyMethodCfg_SetJump(m, jit_block_id(be->bid),
                             jit_block_id(tr->cont_bid));
    }
    return m->failed ? -1 : 0;
}

void
_PyMethodCfg_CollectExtEntries(const MJMethod *m, uint8_t *out_ext, uint32_t nb)
{
    memset(out_ext, 0, (size_t)nb);
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!_PyMethodCfg_WordIsExtEntry(m, w)) {
            continue;
        }
        uint32_t eb = (uint32_t)m->winfo[w].entry_block;
        if (eb < nb) {
            out_ext[eb] = 1;
        }
    }
}

typedef struct {
    const MJMethod *m;
    MJReachView     view;
    uint8_t        *reachable;
    uint32_t       *bfs_q;
    uint32_t       *qt;
} MJReachCtx;

static void
mj_reach_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJReachCtx *rc = (MJReachCtx *)vctx;
    if (edge->target < 0) {
        return;
    }
    uint32_t s = (uint32_t)edge->target;
    if (s >= rc->m->cfg->nblocks) {
        return;
    }
    if (rc->view == MJ_REACH_HOT) {
        if (edge->kind == MJ_EDGE_AUX &&
            (edge->idx == MJ_AUX_LEAF_FB || edge->idx == MJ_AUX_DIVERT))
        {
            return;
        }
        if (rc->m->cfg->blocks[s].is_cold) {
            return;
        }
    }
    if (!rc->reachable[s]) {
        rc->reachable[s] = 1;
        rc->bfs_q[(*rc->qt)++] = s;
    }
}

void
_PyMethodCfg_ComputeReachable(const MJMethod *m, MJReachView view,
                              uint8_t *out_reach, uint32_t *bfs_q)
{
    uint32_t nb = m->cfg->nblocks;
    memset(out_reach, 0, (size_t)nb);
    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!_PyMethodCfg_WordIsExtEntry(m, w)) {
            continue;
        }
        uint32_t eb = (uint32_t)m->winfo[w].entry_block;
        if (view == MJ_REACH_HOT && m->cfg->blocks[eb].is_cold) {
            continue;
        }
        if (!out_reach[eb]) {
            out_reach[eb] = 1;
            bfs_q[qt++] = eb;
        }
    }
    MJReachCtx rctx = {
        .m = m,
        .view = view,
        .reachable = out_reach,
        .bfs_q = bfs_q,
        .qt = &qt,
    };
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        _PyMethodCfg_ForEachEdge(m, jit_block_id((int32_t)bi),
                                 mj_reach_edge_cb, &rctx);
    }
}

void
_PyMethodJit_ComputeReachability(const MJMethod *m, uint8_t *reachable,
                                 uint32_t *bfs_q)
{
    _PyMethodCfg_ComputeReachable(m, MJ_REACH_ALL, reachable, bfs_q);
}

/* ---- Constant-TplStore jump folding ---- */

/* Fold constant-TplStore jump adapters into pure MJ_TERM_BRANCH targets:
 * e.g. B_yes: TplStore(1, #0); jump(B_test) + B_test: Eq(TplLoad #0, 0) ? F : T
 * redirects B_yes directly to T (and B_no directly to F).  Subsequent backward
 * tpl_slot liveness deletes the now-dead TplStore and threads the empty jump. */
int
_PyMethodPass_FoldTplJumps(MJMethod *m, MJPassCtx *ctx)
{
    (void)ctx;
    int changed = 0;
    for (uint32_t bi = 0; bi < m->cfg->nblocks; bi++) {
        MJBlock *p = &m->cfg->blocks[bi];
        if (p->has_body_gate || p->nguards != 0 || p->term != MJ_TERM_JUMP) {
            continue;
        }
        int32_t tbid = p->succ[0];
        if (tbid < 0 || tbid == (int32_t)bi ||
            _PyMethodCfg_IsRegionBoundary(m, jit_block_id(tbid)))
        {
            continue;
        }
        const MJBlock *t = &m->cfg->blocks[tbid];
        JitInsSpan tsp = _PyJitIR_Span(t->ir);
        if (t->has_body_gate || tsp.n == 0 || tsp.n > 64) {
            continue;
        }
        int is_pure_branch = (t->nguards == 0 && t->term == MJ_TERM_BRANCH &&
                              t->u.branch.cond != _PyJIT_NO_REF &&
                              t->u.branch.cond < tsp.n);
        /* P must contain only trace.Const and trace.TplStore(const, slot<64). */
        uint64_t has_slot = 0;
        int64_t slot_val[64];
        JitInsSpan psp = _PyJitIR_Span(p->ir);
        int p_ok = 1;
        for (uint32_t k = 0; k < psp.n; k++) {
            const _PyJitIns *ins = &psp.ins[k];
            if (ins->op == _PyJIT_OP_core_Const) {
                continue;
            }
            if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
                ins->imm >= 0 && ins->imm < 64) {
                _PyJitRef v = _PyJitSpan_Operands(psp, ins)[0];
                if (v < psp.n && psp.ins[v].op == _PyJIT_OP_core_Const) {
                    has_slot |= (1ULL << ins->imm);
                    slot_val[ins->imm] = psp.ins[v].imm;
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
        for (uint32_t k = 0; k < tsp.n; k++) {
            const _PyJitIns *ins = &tsp.ins[k];
            t_has[k] = 0;
            if (ins->op == _PyJIT_OP_core_Guard && ins->nargs == 1 &&
                ins->snap != _PyJIT_NO_SNAP) {
                _PyJitRef cond = _PyJitSpan_Operands(tsp, ins)[0];
                if (cond < k && t_has[cond] && t_val[cond] == 0) {
                    _PyMethodCfg_SetSuccTarget(
                        m, jit_block_id((int32_t)bi), 0,
                        mj_target_from_raw(t->guard_targets[ins->snap]));
                    changed = 1;
                    redirected = 1;
                    break;
                }
                t_ok = 0;
                break;
            }
            if (ins->op == _PyJIT_OP_core_Const) {
                t_has[k] = 1;
                t_val[k] = ins->imm;
            }
            else if (ins->op == _PyJIT_OP_tpl_Load &&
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
            int32_t dst = (t_val[t->u.branch.cond] != 0) ? t->succ[0] : t->succ[1];
            _PyMethodCfg_SetSuccTarget(m, jit_block_id((int32_t)bi), 0,
                                       mj_target_from_raw(dst));
            changed = 1;
        }
    }
    return changed ? MJ_PASS_CHANGED_CFG : MJ_PASS_UNCHANGED;
}

#endif  /* _PY_JIT_SUPPORTED */
