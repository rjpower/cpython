/*
 * Partial escape analysis, scalarization, and post-PEA 2/3-tuple inline
 * lowering for the Method JIT (_PyMethodPass_Pea, _PyMethodPass_LowerTuple).
 * Transforms short-lived tuples, fixed-length lists, and shaped instances
 * from heap allocations into trace.TplSlot scalar temporaries across
 * discovered CFG regions, cloning join blocks up to budget when needed.
 *
 * Every escaping edge, guard failure, or frame observation either is proven
 * unreachable or receives a cold materialization stub that reconstructs the
 * object, its shape/elements, and any live aliases before continuing. Draining
 * own.Close steps on virtual fields defer or guard against frame observation.
 * Expansion-time container specialization lives in special_containers.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_ir_exception.h"
#include "pycore_mimalloc.h"
#include "jit_ir.h"
#include "jit_simplify.h"
#include "pycore_object.h"
#include "pycore_runtime.h"
#include "pycore_typeobject.h"
#include "pycore_value.h"

#include <stdint.h>
#include <string.h>

#ifdef _PY_JIT_SUPPORTED

#include "expand.h"
#include "opt.h"
#include "cfg_iter.h"

/* ---- Unified PEA Types & Tag Model ---- */

#define MJ_PEA_TERM_EXIT0  (UINT16_MAX - 1)
#define MJ_PEA_TERM_EXIT   UINT16_MAX

#define MJ_PEA_INST_INLINE_BASE  ((int64_t)sizeof(PyObject))
#define MJ_PEA_INST_VALS_OFF     ((int64_t)offsetof(PyDictValues, values))
#define MJ_PEA_INST_ATTR0_OFF    (MJ_PEA_INST_INLINE_BASE + MJ_PEA_INST_VALS_OFF)
#define MJ_PEA_INST_SLOT_STRIDE  ((int64_t)sizeof(PyValue))

typedef enum {
    MJ_PEA_KIND_TUPLE = 0,
    MJ_PEA_KIND_LIST  = 1,
    MJ_PEA_KIND_INST  = 2,
} MJPeaKind;

enum {
    MJ_PEA_LOC_NONE    = 0,
    MJ_PEA_LOC_FRAME   = 1,
    MJ_PEA_LOC_TPL     = 2,
    MJ_PEA_LOC_TPL_OBJ = 3,
};

/* Compact 1-byte per-instruction rewrite tags.  Attribute-indexed ranges derive
 * their base offsets from MJ_PEA_MAX_ATTRS so changing attribute budgets cannot
 * silently overlap neighboring tag ranges. */
enum {
    MJ_PEA_TAG_NONE        = 0,
    MJ_PEA_TAG_WORD        = 1,   /* virtual object word -> Const(WORD, 0) */
    MJ_PEA_TAG_OBJ         = 2,   /* virtual PyObject* -> drop */
    MJ_PEA_TAG_AUX_OBJ     = 3,   /* tuple/list items ptr, inline-values ptr -> drop */
    MJ_PEA_TAG_ISLOT0      = 4,   /* instance inline attr slot ptr -> drop */
    MJ_PEA_TAG_DROP        = MJ_PEA_TAG_ISLOT0 + MJ_PEA_MAX_ATTRS,
    MJ_PEA_TAG_CONST_PTR,         /* -> Const(PTR, cval[k]) */
    MJ_PEA_TAG_CONST_SIZE,        /* -> Const(SIZE, cval[k]) */
    MJ_PEA_TAG_CONST_I64,         /* -> Const(I64, cval[k]) */
    MJ_PEA_TAG_CONST_BOOL,        /* -> Const(BOOL, cval[k]) */
    MJ_PEA_TAG_CONST_WORD0,       /* -> Const(WORD, 0) (uninit attr read) */
    MJ_PEA_TAG_LOAD0,             /* -> TplLoad(slot_tpl[i]) */
    MJ_PEA_TAG_INIT0       = MJ_PEA_TAG_LOAD0 + MJ_PEA_MAX_ATTRS,
    MJ_PEA_TAG_SWAP0       = MJ_PEA_TAG_INIT0 + MJ_PEA_MAX_ATTRS,
    MJ_PEA_TAG_CLOSE_DEFER = MJ_PEA_TAG_SWAP0 + MJ_PEA_MAX_ATTRS,
    MJ_PEA_TAG_CLOSE_GUARD,       /* own.Close -> NODRAIN + drain guard */
    MJ_PEA_TAG_LIMIT,
};

static_assert(MJ_PEA_MAX_ELEMS <= MJ_PEA_MAX_ATTRS,
              "PEA tuple/list element tags fit inside MJ_PEA_MAX_ATTRS range");
static_assert(MJ_PEA_MAX_ATTRS <= 8,
              "PEA attribute bitmasks (filled_mask) must fit in uint8_t");
static_assert(MJ_PEA_TAG_ISLOT0 + MJ_PEA_MAX_ATTRS <= MJ_PEA_TAG_DROP,
              "PEA instance slot tags must not overlap scalar tags");
static_assert(MJ_PEA_TAG_LOAD0 + MJ_PEA_MAX_ATTRS <= MJ_PEA_TAG_INIT0,
              "PEA load tags must not overlap initialization tags");
static_assert(MJ_PEA_TAG_INIT0 + MJ_PEA_MAX_ATTRS <= MJ_PEA_TAG_SWAP0,
              "PEA initialization tags must not overlap swap tags");
static_assert(MJ_PEA_TAG_SWAP0 + MJ_PEA_MAX_ATTRS <= MJ_PEA_TAG_CLOSE_DEFER,
              "PEA swap tags must not overlap close tags");
static_assert(MJ_PEA_TAG_LIMIT <= UINT8_MAX,
              "PEA instruction rewrite tags must fit in uint8_t");

static inline uint8_t
mj_pea_tag_islot(int idx)
{
    assert(idx >= 0 && idx < MJ_PEA_MAX_ATTRS);
    return (uint8_t)(MJ_PEA_TAG_ISLOT0 + idx);
}

static inline uint8_t
mj_pea_tag_load(int idx)
{
    assert(idx >= 0 && idx < MJ_PEA_MAX_ATTRS);
    return (uint8_t)(MJ_PEA_TAG_LOAD0 + idx);
}

static inline uint8_t
mj_pea_tag_init(int idx)
{
    assert(idx >= 0 && idx < MJ_PEA_MAX_ATTRS);
    return (uint8_t)(MJ_PEA_TAG_INIT0 + idx);
}

static inline uint8_t
mj_pea_tag_swap(int idx)
{
    assert(idx >= 0 && idx < MJ_PEA_MAX_ATTRS);
    return (uint8_t)(MJ_PEA_TAG_SWAP0 + idx);
}

static inline int
mj_pea_decode_islot(uint8_t tg, int *idx_out)
{
    if (tg >= MJ_PEA_TAG_ISLOT0 && tg < MJ_PEA_TAG_ISLOT0 + MJ_PEA_MAX_ATTRS) {
        if (idx_out != NULL) {
            *idx_out = (int)(tg - MJ_PEA_TAG_ISLOT0);
        }
        return 1;
    }
    return 0;
}

static inline int
mj_pea_decode_load(uint8_t tg, int *idx_out)
{
    if (tg >= MJ_PEA_TAG_LOAD0 && tg < MJ_PEA_TAG_LOAD0 + MJ_PEA_MAX_ATTRS) {
        if (idx_out != NULL) {
            *idx_out = (int)(tg - MJ_PEA_TAG_LOAD0);
        }
        return 1;
    }
    return 0;
}

static inline int
mj_pea_decode_init(uint8_t tg, int *idx_out)
{
    if (tg >= MJ_PEA_TAG_INIT0 && tg < MJ_PEA_TAG_INIT0 + MJ_PEA_MAX_ATTRS) {
        if (idx_out != NULL) {
            *idx_out = (int)(tg - MJ_PEA_TAG_INIT0);
        }
        return 1;
    }
    return 0;
}

static inline int
mj_pea_decode_swap(uint8_t tg, int *idx_out)
{
    if (tg >= MJ_PEA_TAG_SWAP0 && tg < MJ_PEA_TAG_SWAP0 + MJ_PEA_MAX_ATTRS) {
        if (idx_out != NULL) {
            *idx_out = (int)(tg - MJ_PEA_TAG_SWAP0);
        }
        return 1;
    }
    return 0;
}

static inline int
mj_pea_is_obj_tag(uint8_t tg)
{
    return tg == MJ_PEA_TAG_WORD || tg == MJ_PEA_TAG_OBJ ||
           tg == MJ_PEA_TAG_AUX_OBJ || mj_pea_decode_islot(tg, NULL);
}

typedef enum {
    MJ_PEA_OOM_ROOT = 0,          /* root exit or existing oom_chain_tgt */
    MJ_PEA_OOM_MAT_SAME = 1,      /* same callee frame: clone mat at prod origin_cw */
    MJ_PEA_OOM_DISCARD_ROOT = 2,  /* cross-frame callee exit: discard vframe(s), raise in root */
    MJ_PEA_OOM_DISCARD_INNER = 3, /* chain exit whose outer == prod_md: discard inner, mat outer */
} MJPeaOomMode;

typedef struct {
    uint32_t bid;
    uint16_t guard_idx;
    int32_t exit_tgt;
    uint8_t loc_kind;
    int16_t loc_idx;
    uint8_t close_only;
    uint8_t oom_mode;
    uint8_t alias_live;
    uint8_t alias_owned;
    uint8_t alias_kind[MJ_PEA_MAX_ALIASES];
    int16_t alias_idx[MJ_PEA_MAX_ALIASES];
    uint8_t cur_shape;
    uint8_t filled_mask;
    uint8_t norder;
    uint8_t order[MJ_PEA_MAX_ATTRS];
    uint64_t oom_clear_locals;
    uint64_t oom_clear_tpls;
    uint64_t oom_zero_tpls;
} MJPeaExit;

typedef struct {
    uint8_t loc_kind;
    int16_t loc_idx;
    uint8_t cleared;
    uint8_t departed;
    uint8_t res_slot_dead;
    uint8_t moved_tpl_dead;
    uint64_t cslot_mask;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
    uint64_t unc_slot_mask;
    uint32_t ctpl_mask;
    int64_t ctpl_val[MJ_PEA_MAX_CTPL];
    uint8_t unc_elems;
    uint8_t alias_live;
    uint8_t alias_owned;
    uint8_t pending_dups;
    uint8_t alias_kind[MJ_PEA_MAX_ALIASES];
    int16_t alias_idx[MJ_PEA_MAX_ALIASES];
    uint8_t shape;
    uint8_t filled;
    uint8_t norder;
    uint8_t order[MJ_PEA_MAX_ATTRS];
    uint64_t fresh_tpls;
} MJPeaBlkState;

typedef struct {
    uint32_t bid;
    uint32_t start_k;
    MJPeaBlkState in;
    MJPeaBlkState out;
    uint8_t retired;
    uint8_t need_clone;
    uint8_t has_close_guard;
    uint8_t cg_loc_kind;
    int16_t cg_loc_idx;
    uint8_t cg_shape;
    uint8_t cg_filled;
    uint8_t cg_norder;
    uint8_t cg_order[MJ_PEA_MAX_ATTRS];
    uint8_t needs_reclassify;
    int32_t close_k;
    int32_t retire_fixed_k;
    int32_t clr_store_k;
    int32_t const_branch_succ;
    int32_t clone_gate_host;
    /* Tuple element-transfer tracking: */
    int32_t move_store_k;
    uint16_t elem_reads[MJ_PEA_MAX_ELEMS];
    int32_t elem_k[MJ_PEA_MAX_ELEMS];
    int32_t elem_dup_k[MJ_PEA_MAX_ELEMS];
    uint8_t elem_guard_after;
    /* Instance retirement mask: */
    uint8_t ret_filled_mask;
    uint8_t is_loop_retire;
    uint8_t is_jump_warm_backedge;
    int32_t jw_orig_bid;
    int32_t jw_orig_succ;
    uint32_t jw_word;
    uint32_t jw_target;
    uint32_t jw_site;
    int32_t init_overwrite_k;
    int16_t init_overwrite_slot;
    uint32_t branch_close_nw;
    uint64_t dead_spill_tpls;
    uint64_t oom_clear_locals;
    int32_t first_ext_mut_k;
} MJPeaBlk;

typedef struct {
    MJPeaKind kind;
    MJMethod *m;
    const MJDomTree *dt;
    int nfixed;
    const uint32_t *pred_count;
    const uint8_t *is_entry_blk;

    uint32_t prod_bid;
    uint32_t init_bid;
    int32_t extra_excl_bids[MJ_PEA_MAX_EXTRA_EXCL]; /* inline list init/GC-check blocks */
    uint8_t n_extra_excl;
    int32_t err_bid;
    uint32_t raise_word;
    int32_t gate_host_bid;
    int nclones;
    uint32_t clone_insns;

    int n;                      /* n elems (tuple/list) or k attrs (inst) */
    uint8_t init_loc_kind;
    int16_t init_loc_idx;
    uint64_t init_cslot_mask;
    int64_t init_cslot_val[MJ_DOM_MAX_SLOTS];

    /* Producer-specific init metadata: */
    int16_t res_slot;           /* t_slot (tuple) / ok_pslot (list) */
    int32_t tw_k;               /* tw_k (tuple/inst) / lw_k (list) */
    int32_t to_k;               /* to_k (tuple) / dup_k (inst) */
    int32_t pub_k;              /* pub_k (tuple/list) / fn_pub_k (inst) */
    int32_t init_k[MJ_PEA_MAX_ELEMS]; /* Tuple init_k / List store_k */
    int32_t track_k;            /* Tuple track_k */
    int32_t dead_tpl_store_k;   /* Tuple dead_tpl_store_k */
    int16_t moved_from_tpl;     /* Tuple moved_from_tpl */
    uint8_t moved_from_tpl_used;
    uint8_t is_inline_shape;    /* List inline-embedded shape */
    int32_t slot_k;             /* List trace.Slot */
    int32_t tpl_k;              /* List TplStore(items_tpl) */
    uint64_t dead_spill_tpls;   /* List dead LOBJ spill mask */
    PyTypeObject *tp;           /* Inst concrete type */
    uint8_t is_slots_type;      /* Inst is fixed-slot __slots__ leaf class */
    uint8_t inst_retire_order[MJ_PEA_MAX_ATTRS]; /* Canonical clear_slots/inline order */
    uint32_t expected_tv;       /* Inst guarded tp_version_tag */
    int32_t vslot_k;            /* Inst TplStore(vslot0, tw) */
    int16_t vslot_tpl;          /* Inst vslot0 tpl slot */
    int32_t old_cls_close_k;    /* Inst post_alloc own.Close(old_cls) */
    uint16_t cls_tpl;           /* Inst tpl_slot keeping old_cls alive */
    int32_t loop_hdr_bid;       /* Enclosing loop header for prod/init, or -1 */
    int16_t loop_local_slot;    /* Local slot carried across loop header, or -1 */
    uint8_t entered_loop_hdr;   /* 1 once PEA cloned loop_hdr_bid */

    MJPeaBlk blks[MJ_PEA_MAX_BLOCKS];
    int nblks;
    MJPeaExit exits[MJ_PEA_MAX_EXITS];
    int nexits;
} MJPeaCtx;

typedef struct {
    int8_t slot;
    uint16_t gen;
} MJPeaDetachedTok;

typedef struct {
    MJPeaCtx *ctx;
    MJPeaBlk *rb;
    JitBlockId bid;
    const _PyJitIR *ir;
    JitInsSpan sp;
    uint8_t *tag;
    uint8_t *is_const;
    int64_t *cval;
    int8_t *word_src;           /* -1=primary, -2=fresh dup, 0..3=alias slot */
    uint16_t *word_gen;         /* alias generation captured when loaded */
    uint8_t *dup_used;          /* 1 once fresh dup/moved ref is consumed */
    uint8_t *ref_unc;
    uint16_t *load_gen;
    int64_t *afb_off;
    uint8_t *has_afb_off;
    _PyJitRef *guard_off_ref;
    int64_t *guard_off_val;
    int32_t *guard_off_gidx;    /* exact shape guard_idx for shape-check binding */
    int record_exits;

    MJPeaBlkState bs;
    uint16_t elem_gen[MJ_PEA_MAX_ATTRS];
    uint16_t slot_gen[MJ_DOM_MAX_SLOTS];
    uint16_t alias_gen[MJ_PEA_MAX_ALIASES];
    MJPeaDetachedTok detached[MJ_PEA_MAX_ALIASES];
    uint8_t ndetached;
    uint8_t retired;
    uint8_t primary_in_ssa;
    int32_t sole_dup_ref;
    uint8_t elem_seen_mask;
    uint8_t has_close_guard;
    uint8_t cg_loc_kind;
    int16_t cg_loc_idx;
    uint8_t cg_shape;
    uint8_t cg_filled;
    uint8_t cg_norder;
    uint8_t cg_order[MJ_PEA_MAX_ATTRS];
    uint32_t pending_close_defer_cw;
    int32_t last_shape_guard_idx;
    int32_t active_recipe_k;
    int64_t recipe_off;
    int64_t recipe_shape_to;
} MJPeaStep;

static inline int
mj_pea_alias_ref_is_live(const MJPeaStep *st, int8_t src, uint16_t gen)
{
    return src >= 0 && src < MJ_PEA_MAX_ALIASES &&
           (st->bs.alias_live & (1u << src)) &&
           st->alias_gen[src] == gen;
}

static inline int
mj_pea_push_detached(MJPeaStep *st, int8_t slot, uint16_t gen)
{
    if (st->ndetached >= MJ_PEA_MAX_ALIASES ||
        st->bs.pending_dups >= MJ_PEA_MAX_ALIASES) {
        return 0;
    }
    st->detached[st->ndetached].slot = slot;
    st->detached[st->ndetached].gen = gen;
    st->ndetached++;
    st->bs.pending_dups++;
    st->sole_dup_ref = -1;
    return 1;
}

static inline int
mj_pea_consume_detached(MJPeaStep *st, int8_t slot, uint16_t gen)
{
    for (uint8_t i = 0; i < st->ndetached; i++) {
        if (st->detached[i].slot == slot && st->detached[i].gen == gen) {
            st->detached[i] = st->detached[--st->ndetached];
            st->bs.pending_dups--;
            st->sole_dup_ref = -1;
            return 1;
        }
    }
    return 0;
}

static inline int
mj_pea_is_tpl_loc_kind(uint8_t kind)
{
    return kind == MJ_PEA_LOC_TPL || kind == MJ_PEA_LOC_TPL_OBJ;
}

static inline int
mj_pea_has_visible_local_alias(const MJPeaBlkState *bs, int nfixed)
{
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if ((bs->alias_live & (1u << i)) &&
            bs->alias_kind[i] == MJ_PEA_LOC_FRAME &&
            bs->alias_idx[i] >= 0 && bs->alias_idx[i] < nfixed) {
            return 1;
        }
    }
    return 0;
}

static inline int
mj_pea_find_alias(const MJPeaBlkState *bs, uint8_t kind, int16_t idx)
{
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if ((bs->alias_live & (1u << i)) &&
            bs->alias_kind[i] == kind && bs->alias_idx[i] == idx) {
            return i;
        }
    }
    return -1;
}

static inline int
mj_pea_find_any_tpl_alias(const MJPeaBlkState *bs, int16_t idx)
{
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if ((bs->alias_live & (1u << i)) &&
            mj_pea_is_tpl_loc_kind(bs->alias_kind[i]) &&
            bs->alias_idx[i] == idx) {
            return i;
        }
    }
    return -1;
}

static inline int
mj_pea_alloc_alias(MJPeaBlkState *bs, uint8_t kind, int16_t idx, int owned)
{
    int is_tpl = mj_pea_is_tpl_loc_kind(kind);
    if ((!bs->cleared && bs->loc_idx == idx &&
         (bs->loc_kind == kind || (is_tpl && bs->loc_kind == MJ_PEA_LOC_TPL))) ||
        (is_tpl ? mj_pea_find_any_tpl_alias(bs, idx)
                : mj_pea_find_alias(bs, kind, idx)) >= 0) {
        return -1;
    }
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if (!(bs->alias_live & (1u << i))) {
            bs->alias_live |= (uint8_t)(1u << i);
            if (owned) {
                bs->alias_owned |= (uint8_t)(1u << i);
            }
            else {
                bs->alias_owned &= (uint8_t)~(1u << i);
            }
            bs->alias_kind[i] = kind;
            bs->alias_idx[i] = idx;
            return i;
        }
    }
    return -1;
}

static inline int
mj_pea_aliases_equal(const MJPeaBlkState *a, const MJPeaBlkState *b)
{
    if (a->alias_live != b->alias_live || a->alias_owned != b->alias_owned ||
        a->pending_dups != b->pending_dups) {
        return 0;
    }
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if ((a->alias_live & (1u << i)) &&
            (a->alias_kind[i] != b->alias_kind[i] ||
             a->alias_idx[i] != b->alias_idx[i])) {
            return 0;
        }
    }
    return 1;
}

static void
mj_pea_mark_tpl_written(const MJPeaCtx *ctx, MJPeaBlkState *st, int16_t sl)
{
    if (sl < 0) return;
    if (sl < MJ_PEA_MAX_CTPL) {
        st->ctpl_mask &= ~(1u << sl);
    }
    if (sl < 64) {
        st->fresh_tpls &= ~(1ULL << sl);
    }
    if (ctx->kind != MJ_PEA_KIND_TUPLE) return;
    if (sl == ctx->res_slot) {
        st->res_slot_dead = 1;
    }
    if (ctx->moved_from_tpl_used && sl == ctx->moved_from_tpl) {
        st->moved_tpl_dead = 1;
    }
}

static void
mj_pea_emit_store_with_aliases(MJBlockEmit *ibe, const MJPeaExit *ge, _PyJitRef ow)
{
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if (!(ge->alias_live & (1u << i))) continue;
        if (ge->alias_kind[i] == MJ_PEA_LOC_TPL_OBJ) {
            _PyJitRef oo = _PyMethodJit_BeEmitUnary(
                ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, ow);
            _PyMethodJit_BeStoreTpl(ibe, jit_tpl_slot((uint16_t)ge->alias_idx[i]), oo);
            continue;
        }
        _PyJitRef aw = (ge->alias_owned & (1u << i))
            ? _PyMethodJit_BeDup(ibe, ow) : ow;
        if (ge->alias_kind[i] == MJ_PEA_LOC_FRAME) {
            _PyMethodJit_BeStoreHome(ibe, ge->alias_idx[i], aw);
        }
        else {
            _PyMethodJit_BeStoreTpl(ibe, jit_tpl_slot((uint16_t)ge->alias_idx[i]), aw);
        }
    }
    if (ge->loc_kind == MJ_PEA_LOC_FRAME) {
        _PyMethodJit_BeStoreHome(ibe, ge->loc_idx, ow);
    }
    else {
        _PyMethodJit_BeStoreTpl(ibe, jit_tpl_slot((uint16_t)ge->loc_idx), ow);
    }
}

static inline void
mj_pea_patch_exit_edge(MJMethod *m, const MJPeaExit *ge, int32_t new_tgt)
{
    JitBlockId bid = jit_block_id((int32_t)ge->bid);
    JitBlockId tgt = jit_block_id(new_tgt);
    if (ge->guard_idx == MJ_PEA_TERM_EXIT0) {
        _PyMethodCfg_SetSucc(m, bid, 0, tgt);
    }
    else if (ge->guard_idx == MJ_PEA_TERM_EXIT) {
        _PyMethodCfg_SetSucc(m, bid, 1, tgt);
    }
    else {
        _PyMethodCfg_SetGuardTarget(m, bid, ge->guard_idx, tgt);
    }
}

/* ---- Compact IR Emit & Block Rebuild Helpers ---- */

static inline _PyJitRef
mj_pea_emit_const(_PyJitIR *nir, uint8_t rep, int64_t imm)
{
    _PyJitIns ins = {
        .op = _PyJIT_OP_core_Const, .rep = rep,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = imm,
    };
    return _PyJitIR_Emit(nir, &ins, NULL);
}

static inline _PyJitRef
mj_pea_emit_tpl_load(_PyJitIR *nir, uint16_t slot)
{
    _PyJitIns ins = {
        .op = _PyJIT_OP_tpl_Load, .rep = _PyJIT_REP_WORD,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)slot,
    };
    return _PyJitIR_Emit(nir, &ins, NULL);
}

static inline void
mj_pea_emit_tpl_store(_PyJitIR *nir, uint16_t slot, _PyJitRef val)
{
    _PyJitIns ins = {
        .op = _PyJIT_OP_tpl_Store, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)slot,
    };
    _PyJitIR_Emit(nir, &ins, &val);
}

static inline _PyJitRef
mj_pea_emit_close(_PyJitIR *nir, _PyJitRef val, MJCloseMode close_mode)
{
    _PyJitIns ins = {
        .op = _PyJIT_OP_own_Close, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        .imm = mj_close_imm_build(close_mode, 0, 0),
    };
    return _PyJitIR_Emit(nir, &ins, &val);
}

static int
mj_pea_finish_rebuild(MJMethod *m, JitBlockId bid, JitRewriter *rw,
                      int32_t const_branch_succ)
{
    if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
        return -1;
    }
    if (const_branch_succ != -1 && _PyMethodCfg_TermKind(m, bid) == MJ_TERM_BRANCH) {
        _PyMethodCfg_SetJumpTarget(m, bid, mj_target_from_raw(const_branch_succ));
    }
    return 0;
}

typedef enum {
    MJ_PEA_DRAIN_NONE   = 0, /* raise/OOM path or single draining close */
    MJ_PEA_DRAIN_BARE   = 1, /* departed/retired frame: bare frame.DrainFinalizers */
    MJ_PEA_DRAIN_INLINE = 2, /* live frame: publish Frame.instr_ptr + DrainFinalizers */
} MJPeaDrainMode;

/* Canonical virtual-object teardown helper: close live scalarized elements in
 * exact tp_dealloc order (ascending member `retire_order` for instances;
 * reverse index order for tuples/lists), optionally clear each TplSlot,
 * optionally close and clear an instance's `cls_tpl`, and optionally emit a
 * single trailing finalizer drain when at least one close was emitted. */
static _PyJitRef
mj_pea_emit_vobj_teardown(MJMethod *m, _PyJitIR *nir, int nslots, uint8_t mask,
                          const uint16_t *tpl_slots, const uint8_t *retire_order,
                          int32_t cls_tpl, MJCloseMode elem_mode, int clear_tpl,
                          MJPeaDrainMode drain_mode, uint32_t origin_cw,
                          uint32_t resume_cw)
{
    _PyJitRef zr = (clear_tpl || cls_tpl >= 0)
        ? mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0) : _PyJIT_NO_REF;
    _PyJitRef last = _PyJIT_NO_REF;
    for (int step = 0; step < nslots; step++) {
        int i = (retire_order != NULL) ? (int)retire_order[step]
                                       : (nslots - 1 - step);
        if (!(mask & (1u << i))) {
            continue;
        }
        _PyJitRef ar = mj_pea_emit_tpl_load(nir, tpl_slots[i]);
        if (clear_tpl) {
            mj_pea_emit_tpl_store(nir, tpl_slots[i], zr);
        }
        last = mj_pea_emit_close(nir, ar, elem_mode);
    }
    if (cls_tpl >= 0) {
        _PyJitRef cr = mj_pea_emit_tpl_load(nir, (uint16_t)cls_tpl);
        mj_pea_emit_tpl_store(nir, (uint16_t)cls_tpl, zr);
        last = mj_pea_emit_close(nir, cr, elem_mode);
    }
    if (last != _PyJIT_NO_REF && drain_mode == MJ_PEA_DRAIN_BARE) {
        _PyJitIns ts_ins = {
            .op = _PyJIT_OP_core_Thread, .rep = _PyJIT_REP_PTR,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        };
        _PyJitRef ts = _PyJitIR_Emit(nir, &ts_ins, NULL);
        _PyJitIns dr = {
            .op = _PyJIT_OP_frame_DrainFinalizers,
            .rep = _PyJIT_REP_NONE, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        };
        (void)_PyJitIR_Emit(nir, &dr, &ts);
    }
    else if (last != _PyJIT_NO_REF && drain_mode == MJ_PEA_DRAIN_INLINE) {
        (void)_PyMethodCfg_EmitInlineDrainIR(m, nir, origin_cw, resume_cw);
    }
    return last;
}

void
_PyMethodJit_HoistBodyGate(MJMethod *m, uint32_t src_bid, int32_t host_bid)
{
    if (host_bid < 0 || src_bid >= _PyMethodCfg_NumBlocks(m) ||
        (uint32_t)host_bid >= _PyMethodCfg_NumBlocks(m) || src_bid == (uint32_t)host_bid) {
        return;
    }
    JitBlockId sbid = jit_block_id((int32_t)src_bid);
    JitBlockId hbid = jit_block_id(host_bid);
    int32_t spw = _PyMethodCfg_PyWord(m, sbid);
    int32_t hpw = _PyMethodCfg_PyWord(m, hbid);
    if (!_PyMethodCfg_HasBodyGate(m, sbid) || spw < 0 || hpw < 0) {
        return;
    }
    uint32_t old_gw = (uint32_t)spw;
    uint32_t new_gw = (uint32_t)hpw;
    _PyMethodCfg_SetBodyGate(m, sbid, 0);
    m->winfo[old_gw].has_body_gate = 0;
    _PyMethodCfg_SetBodyGate(m, hbid, 1);
    _PyMethodCfg_TransferViterDivert(m, sbid, hbid);
    m->winfo[new_gw].has_body_gate = 1;
    m->winfo[new_gw].needs_gate = 1;
    m->winfo[new_gw].gate_word = new_gw;
    for (uint32_t u = 0; u < m->nwords; u++) {
        if (m->winfo[u].gate_word == old_gw) {
            m->winfo[u].gate_word = new_gw;
        }
    }
}

/* ---- Shared CFG, Gate-Host, Cold-Exit, and Clone Helpers ---- */

static int32_t
mj_pea_find_internal_gate_host(const MJMethod *m, uint32_t prod_bid)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    uint32_t q[128];
    int qh = 0, qt = 0;
    q[qt++] = prod_bid;
    int32_t cand = -1;
    while (qh < qt) {
        uint32_t u = q[qh++];
        if (_PyMethodCfg_PyWord(m, jit_block_id((int32_t)u)) >= 0) {
            if (cand < 0) cand = (int32_t)u;
            else if (cand != (int32_t)u) return -1;
            continue;
        }
        int found_pred = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!mj_block_targets(m, jit_block_id((int32_t)bi),
                                  (int32_t)u, MJ_EDGE_ALL)) {
                continue;
            }
            found_pred = 1;
            int seen = 0;
            for (int i = 0; i < qt; i++) {
                if (q[i] == bi) { seen = 1; break; }
            }
            if (!seen) {
                if (qt >= 128) return -1;
                q[qt++] = bi;
            }
        }
        if (!found_pred) return -1;
    }
    if (cand >= 0) {
        JitBlockId cbid = jit_block_id(cand);
        if (_PyMethodCfg_PyWord(m, cbid) >= 0 &&
            !_PyMethodCfg_IsCold(m, cbid) &&
            _PyMethodCfg_HasBodyGate(m, cbid)) {
            return cand;
        }
    }
    return -1;
}

/* Resolve the MJ_TERM_MATERIALIZE block of the inlined callee frame that
 * produced the virtual object (following up to two cold jump hops from
 * ctx->err_bid, e.g. nested AllocInit error blocks), or JIT_BLOCK_NONE if
 * the producer is in the root frame. */
static JitBlockId
mj_pea_prod_mat_block(const MJMethod *m, const MJPeaCtx *ctx)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    int32_t cur = ctx->err_bid;
    for (int hops = 0; hops < 3 && cur >= 0 && (uint32_t)cur < nb; hops++) {
        JitBlockId cbid = jit_block_id(cur);
        MJTermKind tk = _PyMethodCfg_TermKind(m, cbid);
        if (tk == MJ_TERM_MATERIALIZE) {
            return cbid;
        }
        if (tk != MJ_TERM_JUMP || !_PyMethodCfg_IsCold(m, cbid)) {
            break;
        }
        cur = _PyMethodCfg_Succ(m, cbid, 0).v;
    }
    return JIT_BLOCK_NONE;
}

static const MJMatDesc *
mj_pea_prod_mat_desc(const MJMethod *m, const MJPeaCtx *ctx)
{
    JitBlockId mbid = mj_pea_prod_mat_block(m, ctx);
    return jit_block_is_valid(mbid)
        ? _PyMethodCfg_TermMaterialize(m, mbid)->desc : NULL;
}

/* True if two MJMatDesc records materialize the exact same active inlined
 * callee frame (including matching outer frame for chained descriptors). */
static int
mj_pea_same_mat_frame(const MJMatDesc *a, const MJMatDesc *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    int a_chain = (a->flags & MJ_MAT_F_CHAIN) != 0;
    int b_chain = (b->flags & MJ_MAT_F_CHAIN) != 0;
    if (a_chain != b_chain) {
        return 0;
    }
    if (!a_chain) {
        return a->callee_exec == b->callee_exec &&
               a->call_w == b->call_w &&
               a->tpl_base == b->tpl_base &&
               a->nslots == b->nslots;
    }
    const MJMatChain *ca = (const MJMatChain *)(const void *)a->callee_exec;
    const MJMatChain *cb = (const MJMatChain *)(const void *)b->callee_exec;
    if (ca == NULL || cb == NULL) {
        return 0;
    }
    return ca->outer_exec == cb->outer_exec &&
           ca->inner_exec == cb->inner_exec &&
           ca->outer_call_w == cb->outer_call_w &&
           ca->inner_call_w == cb->inner_call_w &&
           a->tpl_base == b->tpl_base &&
           ca->inner_vframe_off == cb->inner_vframe_off &&
           a->nslots == b->nslots;
}

/* True if `chain_md` is a 2-level MJ_MAT_F_CHAIN whose outer frame matches
 * single-frame `prod_md` (e.g. a nested Call.Init inside an inlined callee). */
static int
mj_pea_chain_outer_matches(const MJMatDesc *prod_md, const MJMatDesc *chain_md)
{
    if (prod_md == NULL || chain_md == NULL ||
        (prod_md->flags & MJ_MAT_F_CHAIN) != 0 ||
        (chain_md->flags & MJ_MAT_F_CHAIN) == 0)
    {
        return 0;
    }
    const MJMatChain *ch =
        (const MJMatChain *)(const void *)chain_md->callee_exec;
    if (ch == NULL || ch->outer_exec == NULL) {
        return 0;
    }
    return ch->outer_exec == prod_md->callee_exec &&
           ch->outer_call_w == prod_md->call_w &&
           chain_md->tpl_base == prod_md->tpl_base;
}

static int
mj_pea_exit_is_vobj_tpl(const MJPeaExit *ge, int tsl)
{
    if (ge == NULL) {
        return 0;
    }
    if (ge->loc_kind == MJ_PEA_LOC_TPL && ge->loc_idx == tsl) {
        return 1;
    }
    for (int ai = 0; ai < MJ_PEA_MAX_ALIASES; ai++) {
        if ((ge->alias_live & (1u << ai)) &&
            ge->alias_kind[ai] == MJ_PEA_LOC_TPL &&
            ge->alias_idx[ai] == tsl)
        {
            return 1;
        }
    }
    return 0;
}

static uint64_t
mj_pea_exit_vobj_tpl_mask(const MJPeaExit *ge)
{
    uint64_t m = 0;
    if (ge->loc_kind == MJ_PEA_LOC_TPL && ge->loc_idx >= 0 && ge->loc_idx < 64) {
        m |= (1ULL << ge->loc_idx);
    }
    for (int ai = 0; ai < MJ_PEA_MAX_ALIASES; ai++) {
        if ((ge->alias_live & (1u << ai)) &&
            ge->alias_kind[ai] == MJ_PEA_LOC_TPL &&
            ge->alias_idx[ai] >= 0 && ge->alias_idx[ai] < 64)
        {
            m |= (1ULL << ge->alias_idx[ai]);
        }
    }
    return m;
}

/* Collect all owned tpl_slots in one materialized virtual frame (excluding
 * borrowed constants, borrowed Mode-1 caller-local parameters, and the
 * virtual object's own unmaterialized tpl_slots).
 * Returns 0 if any owned slot index is out of 64-bit mask range. */
static int
mj_pea_collect_vframe_owned_tpls(const _PyCodeExec *exec, uint16_t base,
                                 uint8_t flags, uint32_t borrowed_param_mask,
                                 const MJPeaExit *ge, uint64_t *mask_io)
{
    if (exec == NULL || exec->code == NULL) {
        return 0;
    }
    if ((flags & MJ_MAT_F_FN_OWNED) != 0) {
        if (base >= 64) {
            return 0;
        }
        *mask_io |= (1ULL << base);
    }
    if ((flags & MJ_MAT_F_BOUND_OWNED) != 0) {
        if ((uint32_t)base + 1u >= 64u) {
            return 0;
        }
        *mask_io |= (1ULL << (base + 1u));
    }
    int nslots = _PyFrame_NumSlotsForCodeObject(exec->code);
    int cfirst = (int)exec->const_first;
    int cend = cfirst + (int)exec->nconst;
    for (int s = 0; s < nslots; s++) {
        if (s >= cfirst && s < cend) {
            continue;
        }
        if (s < 32 && (borrowed_param_mask & (1u << s)) != 0) {
            continue;
        }
        int tsl = (int)base + 2 + s;
        if (tsl < 0 || tsl >= 64) {
            return 0;
        }
        if (mj_pea_exit_is_vobj_tpl(ge, tsl)) {
            continue;
        }
        *mask_io |= (1ULL << tsl);
    }
    return 1;
}

static int
mj_pea_mat_vframe_owned_tpls(const MJMatDesc *md, uint32_t borrowed_param_mask,
                             int include_outer, const MJPeaExit *ge,
                             uint64_t *out_mask)
{
    *out_mask = 0;
    if (md == NULL) {
        return 0;
    }
    uint64_t mask = 0;
    if ((md->flags & MJ_MAT_F_CHAIN) != 0) {
        const MJMatChain *ch =
            (const MJMatChain *)(const void *)md->callee_exec;
        if (ch == NULL) {
            return 0;
        }
        if (include_outer && ch->outer_exec != NULL) {
            if (!mj_pea_collect_vframe_owned_tpls(
                    ch->outer_exec, md->tpl_base, ch->outer_flags,
                    borrowed_param_mask, ge, &mask))
            {
                return 0;
            }
        }
        uint32_t inner_bmask = (ch->outer_exec == NULL) ? borrowed_param_mask : 0u;
        if (!mj_pea_collect_vframe_owned_tpls(
                ch->inner_exec, (uint16_t)(md->tpl_base + ch->inner_vframe_off),
                ch->inner_flags, inner_bmask, ge, &mask))
        {
            return 0;
        }
        for (uint8_t ci = 0; ci < ch->npost_closes; ci++) {
            int tsl = (int)md->tpl_base + (int)ch->post_close_off[ci];
            if (tsl < 0 || tsl >= 64) {
                return 0;
            }
            if (!mj_pea_exit_is_vobj_tpl(ge, tsl)) {
                mask |= (1ULL << tsl);
            }
        }
        if (ch->has_pub) {
            int tsl = (int)md->tpl_base + (int)ch->pub_val_off;
            if (tsl < 0 || tsl >= 64) {
                return 0;
            }
            if (!mj_pea_exit_is_vobj_tpl(ge, tsl)) {
                mask |= (1ULL << tsl);
            }
        }
        *out_mask = mask;
        return 1;
    }
    if (!mj_pea_collect_vframe_owned_tpls(
            md->callee_exec, md->tpl_base, md->flags,
            borrowed_param_mask, ge, &mask))
    {
        return 0;
    }
    *out_mask = mask;
    return 1;
}

static void
mj_pea_find_gate_and_raise(MJPeaCtx *ctx)
{
    const MJMethod *m = ctx->m;
    const MJDomTree *dt = ctx->dt;
    int32_t gate_host = -1;
    uint32_t raise_word = 0;
    int have_rw = 0;
    if (mj_raw_is_exit(ctx->err_bid)) {
        const MJExitAction *act = _PyMethodCfg_ExitAction(
            m, mj_raw_to_exit(ctx->err_bid));
        if (act->kind == MJ_EXIT_RAISE) {
            raise_word = act->word;
            have_rw = 1;
        }
    }
    else if (ctx->err_bid >= 0 &&
             _PyMethodCfg_TermKind(m, jit_block_id(ctx->err_bid)) == MJ_TERM_EXIT_RAISE) {
        raise_word = _PyMethodCfg_TermExitRaise(m, jit_block_id(ctx->err_bid))->word;
        have_rw = 1;
    }
    else {
        const MJMatDesc *pmd = mj_pea_prod_mat_desc(m, ctx);
        if (pmd != NULL) {
            if ((pmd->flags & MJ_MAT_F_CHAIN) != 0) {
                const MJMatChain *ch =
                    (const MJMatChain *)(const void *)pmd->callee_exec;
                if (ch != NULL) {
                    raise_word = ch->outer_call_w;
                    have_rw = 1;
                }
            }
            else {
                raise_word = pmd->call_w;
                have_rw = 1;
            }
        }
    }
    int32_t cur = (int32_t)ctx->prod_bid;
    int32_t plh = (dt->loop_hdr != NULL) ? dt->loop_hdr[ctx->prod_bid] : -1;
    while (cur >= 0 && (uint32_t)cur < _PyMethodCfg_NumBlocks(m)) {
        JitBlockId cbid = jit_block_id(cur);
        int32_t cpw = _PyMethodCfg_PyWord(m, cbid);
        if (!have_rw && cpw >= 0) {
            raise_word = (uint32_t)cpw;
            have_rw = 1;
        }
        int32_t clh = (dt->loop_hdr != NULL) ? dt->loop_hdr[cur] : -1;
        if (gate_host < 0 && clh == plh && cpw >= 0 &&
            !_PyMethodCfg_IsCold(m, cbid) &&
            (_PyMethodCfg_HasBodyGate(m, cbid) || (uint32_t)cur == ctx->prod_bid)) {
            gate_host = cur;
        }
        if (gate_host >= 0 && have_rw) break;
        int32_t next = dt->idom[cur];
        if (next == cur) break;
        cur = next;
    }
    if (gate_host < 0 &&
        _PyMethodCfg_PyWord(m, jit_block_id((int32_t)ctx->prod_bid)) < 0) {
        gate_host = mj_pea_find_internal_gate_host(m, ctx->prod_bid);
        if (!have_rw && gate_host >= 0) {
            int32_t gpw = _PyMethodCfg_PyWord(m, jit_block_id(gate_host));
            if (gpw >= 0) {
                raise_word = (uint32_t)gpw;
            }
        }
    }
    ctx->gate_host_bid = gate_host;
    ctx->raise_word = raise_word;
}

static int
mj_pea_is_safe_nonframe_raw_store(JitInsSpan sp, const _PyJitIns *ins,
                                  const uint8_t *is_const)
{
    if (!_PyJitOp_IsRawMem(ins->op) || !_PyJitOp_IsStore(ins->op) ||
        ins->nargs < 1) {
        return 0;
    }
    _PyJitRef base = _PyJitSpan_Operands(sp, ins)[0];
    if (base >= sp.n) {
        return 0;
    }
    if (is_const[base]) {
        return 1;
    }
    const _PyJitIns *bi = &sp.ins[base];
    if (bi->op == _PyJIT_OP_frame_SlotAddr) {
        return 0;
    }
    if ((bi->op == _PyJIT_OP_obj_AddressAt || bi->op == _PyJIT_OP_arith_Add) &&
        bi->nargs >= 1) {
        if (bi->op == _PyJIT_OP_obj_AddressAt &&
            bi->field == _PyJIT_FIELD_Frame_slots) {
            return 0;
        }
        _PyJitRef b0 = _PyJitSpan_Operands(sp, bi)[0];
        if (b0 >= sp.n) {
            return 0;
        }
        if (is_const[b0]) {
            return 1;
        }
        bi = &sp.ins[b0];
    }
    if (bi->op == _PyJIT_OP_val_AsObject || bi->op == _PyJIT_OP_core_Slot) {
        return 1;
    }
    if (bi->op == _PyJIT_OP_obj_LoadField) {
        switch (bi->field) {
            case _PyJIT_FIELD_List_items:
            case _PyJIT_FIELD_Tuple_items:
            case _PyJIT_FIELD_Dict_keys:
            case _PyJIT_FIELD_Dict_values:
            case _PyJIT_FIELD_InlineValues_values:
            case _PyJIT_FIELD_ManagedDictPointer_dict:
            case _PyJIT_FIELD_Module_dict:
            case _PyJIT_FIELD_Cell_ref:
            case _PyJIT_FIELD_ListIter_seq:
            case _PyJIT_FIELD_TupleIter_seq:
                return 1;
            default:
                return 0;
        }
    }
    return 0;
}

static int
mj_pea_is_frame_header_load(JitInsSpan sp, const _PyJitIns *ins)
{
    if ((ins->op != _PyJIT_OP_mem_Load8 && ins->op != _PyJIT_OP_mem_Load16 &&
         ins->op != _PyJIT_OP_mem_Load32 && ins->op != _PyJIT_OP_mem_Load64) ||
        ins->nargs != 1 || ins->imm < 0 ||
        ins->imm >= (int64_t)offsetof(_PyInterpreterFrame, slots)) {
        return 0;
    }
    _PyJitRef base = _PyJitSpan_Operands(sp, ins)[0];
    return base < sp.n && sp.ins[base].op == _PyJIT_OP_core_Frame;
}

static int
mj_pea_cold_tgt_exits_ctx(const MJMethod *m, int32_t gt, const MJPeaCtx *ctx,
                          int allow_hot_outside)
{
    if (mj_raw_is_exit(gt)) {
        return mj_raw_to_exit(gt).v < _PyMethodCfg_NumExits(m);
    }
    if (gt < 0 || (uint32_t)gt >= _PyMethodCfg_NumBlocks(m)) return 0;
    if (!_PyMethodCfg_IsCold(m, jit_block_id(gt))) return 0;
    uint32_t q[24];
    int qh = 0, qt = 0;
    q[qt++] = (uint32_t)gt;
    while (qh < qt) {
        uint32_t u = q[qh++];
        JitBlockId ubid = jit_block_id((int32_t)u);
        MJTermKind tk = _PyMethodCfg_TermKind(m, ubid);
        if (tk == MJ_TERM_NONE || tk == MJ_TERM_JUMP_WARM ||
            tk == MJ_TERM_ALLOC_INIT || tk == MJ_TERM_GEN_SUSPEND ||
            tk == MJ_TERM_GEN_RETURN)
        {
            return 0;
        }
        MJEdgeIter eit = mj_edge_iter_init(m, ubid);
        int32_t tgt;
        while (mj_edge_next(&eit, &tgt, NULL)) {
            if ((uint32_t)tgt >= _PyMethodCfg_NumBlocks(m)) return 0;
            if (!_PyMethodCfg_IsCold(m, jit_block_id(tgt))) {
                if (!allow_hot_outside) return 0;
                if (ctx != NULL) {
                    if (((uint32_t)tgt == ctx->prod_bid &&
                         !ctx->entered_loop_hdr) ||
                        (uint32_t)tgt == ctx->init_bid) {
                        return 0;
                    }
                    for (int j = 0; j < ctx->nblks; j++) {
                        if (ctx->blks[j].bid == (uint32_t)tgt &&
                            !ctx->blks[j].need_clone) {
                            return 0;
                        }
                    }
                }
                continue;
            }
            int seen = 0;
            for (int i = 0; i < qt; i++) {
                if (q[i] == (uint32_t)tgt) { seen = 1; break; }
            }
            if (!seen) {
                if (qt >= 24) return 0;
                q[qt++] = (uint32_t)tgt;
            }
        }
    }
    return 1;
}

static int
mj_pea_cold_tgt_exits(const MJMethod *m, int32_t gt)
{
    return mj_pea_cold_tgt_exits_ctx(m, gt, NULL, 0);
}

static int32_t
mj_pea_resolve_cold_exit_tgt(const MJMethod *m, int32_t gt)
{
    if (mj_pea_cold_tgt_exits_ctx(m, gt, NULL, 0)) return gt;
    if (gt < 0 || (uint32_t)gt >= _PyMethodCfg_NumBlocks(m)) return -1;
    JitBlockId gbid = jit_block_id(gt);
    uint16_t ng = _PyMethodCfg_NumGuards(m, gbid);
    if (_PyMethodCfg_IsCold(m, gbid) &&
        _PyMethodCfg_TermKind(m, gbid) == MJ_TERM_JUMP && ng > 0) {
        int32_t miss_bid = _PyMethodCfg_GuardTargetEx(m, gbid, 0).raw;
        int is_miss_or_interp = 0;
        if (mj_raw_is_exit(miss_bid)) {
            const MJExitAction *act = _PyMethodCfg_ExitAction(m, mj_raw_to_exit(miss_bid));
            is_miss_or_interp = (act->kind == MJ_EXIT_MISS ||
                                 act->kind == MJ_EXIT_INTERPRET);
        }
        else if (miss_bid >= 0 && (uint32_t)miss_bid < _PyMethodCfg_NumBlocks(m) &&
                 _PyMethodCfg_IsCold(m, jit_block_id(miss_bid)) &&
                 (_PyMethodCfg_TermKind(m, jit_block_id(miss_bid)) == MJ_TERM_EXIT_MISS ||
                  _PyMethodCfg_TermKind(m, jit_block_id(miss_bid)) == MJ_TERM_EXIT_INTERPRET))
        {
            is_miss_or_interp = 1;
        }
        if (is_miss_or_interp) {
            int all_same = 1;
            for (uint16_t g = 1; g < ng; g++) {
                if (_PyMethodCfg_GuardTargetEx(m, gbid, g).raw != miss_bid) {
                    all_same = 0;
                    break;
                }
            }
            if (all_same) return miss_bid;
        }
    }
    if (mj_pea_cold_tgt_exits_ctx(m, gt, NULL, 1)) return gt;
    return -1;
}

static int
mj_pea_cold_rejoin_is_dead(const MJPeaCtx *ctx, uint32_t bid)
{
    MJMethod *m = ctx->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (!mj_work(m, (uint64_t)nb + 1u)) {
        return 0;
    }
    uint32_t set[MJ_PEA_MAX_BLOCKS];
    int nset = 0;
    for (uint32_t cb = 0; cb < nb; cb++) {
        JitBlockId cbid = jit_block_id((int32_t)cb);
        if (!_PyMethodCfg_IsCold(m, cbid)) continue;
        if (mj_block_targets(m, cbid, (int32_t)bid, MJ_EDGE_ALL)) {
            if (nset >= MJ_PEA_MAX_BLOCKS) return 0;
            set[nset++] = cb;
        }
    }
    for (int idx = 0; idx < nset; idx++) {
        int32_t cur = (int32_t)set[idx];
        if (ctx->dt->is_must_ext[cur]) {
            return 0;
        }
        if (ctx->is_entry_blk[cur] && !_PyMethodCfg_NoExtEntry(m, jit_block_id(cur))) {
            return 0;
        }
        for (int ei = 0; ei < ctx->nexits; ei++) {
            if (ctx->exits[ei].exit_tgt == cur) return 0;
        }
        if (!mj_work(m, (uint64_t)nb + 1u)) {
            return 0;
        }
        for (uint32_t ob = 0; ob < nb; ob++) {
            int skip = 0;
            for (int j = 0; j < ctx->nblks && !skip; j++) {
                if (ctx->blks[j].bid == ob &&
                    !ctx->blks[j].retired &&
                    !ctx->blks[j].need_clone) {
                    skip = 1;
                }
            }
            for (int j = 0; j < nset && !skip; j++) {
                if (set[j] == ob) skip = 1;
            }
            if (skip) continue;
            JitBlockId obid = jit_block_id((int32_t)ob);
            if (mj_block_targets(m, obid, cur, MJ_EDGE_ALL)) {
                if (!_PyMethodCfg_IsCold(m, obid) || nset >= MJ_PEA_MAX_BLOCKS) return 0;
                set[nset++] = ob;
            }
        }
    }
    return 1;
}

static int
mj_pea_retire_slot_load_ok(JitInsSpan gsp, uint32_t load_k, int sl,
                           const MJPeaBlkState *bs)
{
    int matches_vobj = (bs->loc_kind == MJ_PEA_LOC_FRAME && sl == bs->loc_idx);
    for (int i = 0; !matches_vobj && i < MJ_PEA_MAX_ALIASES; i++) {
        if ((bs->alias_live & (1u << i)) &&
            bs->alias_kind[i] == MJ_PEA_LOC_FRAME &&
            sl == bs->alias_idx[i]) {
            matches_vobj = 1;
        }
    }
    if (!matches_vobj) {
        return 1;
    }
    if (!bs->departed) {
        return 0;
    }
    /* Allow a retired close-only stub's slot-retire sequence
     * (`%v = LoadSlot[sl]; StoreSlot[sl] = 0; own.Close %v`):
     * once PEA clears `sl` to 0, it becomes a harmless no-op. */
    for (uint32_t u = load_k + 1; u < gsp.n; u++) {
        const _PyJitIns *ui = &gsp.ins[u];
        const _PyJitRef *ua = _PyJitSpan_Operands(gsp, ui);
        for (uint8_t ai = 0; ai < ui->nargs; ai++) {
            if (ua[ai] == load_k && ui->op != _PyJIT_OP_own_Close) {
                return 0;
            }
        }
    }
    return 1;
}

static int
mj_pea_is_retire_only_block(const MJMethod *m, int32_t gt,
                            const MJPeaBlkState *bs)
{
    if (bs->cleared || bs->pending_dups != 0) return 0;
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if ((bs->alias_live & (1u << i)) &&
            bs->alias_kind[i] != MJ_PEA_LOC_FRAME) {
            return 0;
        }
    }
    int32_t cur = gt;
    for (int hop = 0; hop < 8; hop++) {
        if (cur < 0 || (uint32_t)cur >= _PyMethodCfg_NumBlocks(m)) return 0;
        JitBlockId gbid = jit_block_id(cur);
        MJTermKind gtk = _PyMethodCfg_TermKind(m, gbid);
        if (!_PyMethodCfg_IsCold(m, gbid) ||
            _PyMethodCfg_NumGuards(m, gbid) != 0 ||
            (gtk != MJ_TERM_JUMP && gtk != MJ_TERM_EXIT_DISPATCH)) {
            return 0;
        }
        const _PyJitIR *gir = _PyMethodCfg_BlockIR(m, gbid);
        JitInsSpan gsp = _PyJitIR_Span(gir);
        int saw_retire = 0;
        for (uint32_t k = 0; k < gsp.n; k++) {
            const _PyJitIns *ins = &gsp.ins[k];
            if (ins->op == _PyJIT_OP_own_RetireFrame ||
                ins->op == _PyJIT_OP_own_RetireFixed) {
                const _PyJitRef *a = _PyJitSpan_Operands(gsp, ins);
                if (ins->op == _PyJIT_OP_own_RetireFixed) {
                    if (ins->nargs != 4 || a[1] >= k || a[2] >= k ||
                        gsp.ins[a[1]].op != _PyJIT_OP_core_Frame ||
                        gsp.ins[a[2]].op != _PyJIT_OP_core_Const) {
                        return 0;
                    }
                    int64_t hwm = gsp.ins[a[2]].imm;
                    if (bs->loc_kind == MJ_PEA_LOC_FRAME &&
                        (bs->loc_idx < 0 || bs->loc_idx >= hwm)) {
                        return 0;
                    }
                    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
                        if ((bs->alias_live & (1u << i)) &&
                            (bs->alias_idx[i] < 0 || bs->alias_idx[i] >= hwm)) {
                            return 0;
                        }
                    }
                }
                else {
                    if (ins->nargs != 2 || a[1] >= k ||
                        gsp.ins[a[1]].op != _PyJIT_OP_core_Frame) {
                        return 0;
                    }
                }
                saw_retire = 1;
                continue;
            }
            if (!saw_retire) {
                if (ins->op == _PyJIT_OP_own_Close) {
                    if (!mj_ins_close_is_nodrain(ins) && !bs->departed) {
                        return 0;
                    }
                }
                else if (ins->op == _PyJIT_OP_frame_DrainFinalizers) {
                    if (!bs->departed) {
                        return 0;
                    }
                }
                else {
                    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                    if (ins->op == _PyJIT_OP_frame_SlotAddr ||
                        (ins->op == _PyJIT_OP_obj_AddressAt &&
                         ins->field == _PyJIT_FIELD_Frame_slots) ||
                        _PyJitOp_MayTouchFrame(info) ||
                        info->frame_args ||
                        (info->effects & _PyJIT_EFFECT_runs_python)) {
                        return 0;
                    }
                }
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_load(gir, ins, &sl) &&
                !mj_pea_retire_slot_load_ok(gsp, k, sl, bs)) {
                return 0;
            }
            if (bs->loc_kind == MJ_PEA_LOC_TPL &&
                ins->op == _PyJIT_OP_tpl_Load && ins->imm == bs->loc_idx) {
                return 0;
            }
        }
        if (saw_retire) return 1;
        if (gtk != MJ_TERM_JUMP) return 0;
        cur = _PyMethodCfg_Succ(m, gbid, 0).v;
    }
    return 0;
}

static int
mj_pea_retire_tgt_slot_is_cleared(const MJMethod *m, int32_t orig_tgt, int slot)
{
    int32_t cur = orig_tgt;
    for (int hop = 0; hop < 8; hop++) {
        if (cur < 0 || (uint32_t)cur >= _PyMethodCfg_NumBlocks(m)) {
            return 0;
        }
        JitBlockId obid = jit_block_id(cur);
        const _PyJitIR *oir = _PyMethodCfg_BlockIR(m, obid);
        if (!_PyMethodCfg_IsCold(m, obid) || oir == NULL) {
            return 0;
        }
        JitInsSpan osp = _PyJitIR_Span(oir);
        for (uint32_t k = 0; k < osp.n; k++) {
            const _PyJitIns *ins = &osp.ins[k];
            if (ins->op == _PyJIT_OP_own_RetireFixed ||
                ins->op == _PyJIT_OP_own_RetireFrame) {
                return 0;
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_store(oir, ins, &sl) &&
                sl == slot && ins->nargs >= 2)
            {
                _PyJitRef sv = _PyJitSpan_Operands(osp, ins)[1];
                if (sv < k && osp.ins[sv].op == _PyJIT_OP_core_Const &&
                    osp.ins[sv].imm == 0)
                {
                    return 1;
                }
            }
        }
        if (_PyMethodCfg_TermKind(m, obid) != MJ_TERM_JUMP) {
            return 0;
        }
        cur = _PyMethodCfg_Succ(m, obid, 0).v;
    }
    return 0;
}

static void
mj_pea_retire_tgt_drain_info(const MJMethod *m, int32_t orig_tgt,
                             int *out_has_drain, int *out_has_retire,
                             int *out_retire_live, int64_t *out_hwm,
                             uint64_t *out_cleared_mask,
                             int *out_cleared_ge64)
{
    *out_has_drain = 0;
    *out_has_retire = 0;
    *out_retire_live = 0;
    *out_hwm = -1;
    *out_cleared_mask = 0;
    *out_cleared_ge64 = 0;
    int32_t cur = orig_tgt;
    int saw_drain = 0;
    uint64_t cleared = 0;
    int cleared_ge64 = 0;
    for (int hop = 0; hop < 8; hop++) {
        if (cur < 0 || (uint32_t)cur >= _PyMethodCfg_NumBlocks(m)) {
            return;
        }
        JitBlockId obid = jit_block_id(cur);
        const _PyJitIR *oir = _PyMethodCfg_BlockIR(m, obid);
        if (!_PyMethodCfg_IsCold(m, obid) || oir == NULL) {
            return;
        }
        JitInsSpan osp = _PyJitIR_Span(oir);
        for (uint32_t k = 0; k < osp.n; k++) {
            const _PyJitIns *ins = &osp.ins[k];
            if (ins->op == _PyJIT_OP_frame_DrainFinalizers) {
                saw_drain = 1;
            }
            else if (ins->op == _PyJIT_OP_own_RetireFixed && ins->nargs == 4) {
                *out_has_retire = 1;
                const _PyJitRef *a = _PyJitSpan_Operands(osp, ins);
                if (saw_drain && a[2] < k &&
                    osp.ins[a[2]].op == _PyJIT_OP_core_Const)
                {
                    *out_has_drain = 1;
                    *out_hwm = osp.ins[a[2]].imm;
                    *out_cleared_mask = cleared;
                    *out_cleared_ge64 = cleared_ge64;
                }
                return;
            }
            else if (ins->op == _PyJIT_OP_own_RetireFrame) {
                *out_has_retire = 1;
                *out_retire_live = 1;
                return;
            }
            else {
                int sl = -1;
                if (mj_is_cur_frame_slot_store(oir, ins, &sl) &&
                    sl >= 0 && ins->nargs >= 2)
                {
                    _PyJitRef sv = _PyJitSpan_Operands(osp, ins)[1];
                    if (sv < k && osp.ins[sv].op == _PyJIT_OP_core_Const &&
                        osp.ins[sv].imm == 0)
                    {
                        if (sl < 64) {
                            cleared |= (1ULL << sl);
                        }
                        else {
                            cleared_ge64 = 1;
                        }
                    }
                }
            }
        }
        if (_PyMethodCfg_TermKind(m, obid) != MJ_TERM_JUMP) {
            return;
        }
        cur = _PyMethodCfg_Succ(m, obid, 0).v;
    }
}

static int32_t
mj_pea_emit_close_only_stub(MJMethod *m, int n, uint8_t live_mask,
                            const uint16_t *tpl_slots,
                            const uint8_t *retire_order, int32_t extra_tpl,
                            uint8_t loc_kind, int16_t loc_idx,
                            int32_t orig_tgt, int32_t parent_bid)
{
    JitBlockId bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, jit_block_id(parent_bid));
    if (!jit_block_is_valid(bid)) return -1;
    int has_drain = 0;
    int has_retire = 0;
    int retire_live = 0;
    int64_t retire_hwm = -1;
    uint64_t cleared_mask = 0;
    int cleared_ge64 = 0;
    mj_pea_retire_tgt_drain_info(m, orig_tgt, &has_drain, &has_retire,
                                 &retire_live, &retire_hwm, &cleared_mask,
                                 &cleared_ge64);
    int32_t ppw = (parent_bid >= 0 && (uint32_t)parent_bid < _PyMethodCfg_NumBlocks(m))
        ? _PyMethodCfg_PyWord(m, jit_block_id(parent_bid)) : -1;
    uint32_t parent_cw = (ppw >= 0 && (uint32_t)ppw < m->nwords)
        ? (uint32_t)ppw : UINT32_MAX;
    uint32_t stub_pw = (parent_bid >= 0 && (uint32_t)parent_bid < _PyMethodCfg_NumBlocks(m))
        ? mj_block_origin_word(m, jit_block_id(parent_bid)) : JIT_LOC_NO_CW;
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, bid.v,
                        stub_pw < m->nwords ? stub_pw : 0u,
                        (has_drain || (has_retire && !retire_live))
                            ? MJ_FRAME_RETIRED : MJ_FRAME_LIVE,
                        NULL);
    if (has_drain) {
        _PyJitRef zero_w = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0);
        _PyJitRef ts = _PyMethodJit_BeThread(&cbe);
        (void)_PyMethodJit_BeEmitOp(&cbe, _PyJIT_OP_frame_DrainFinalizers,
                                    _PyJIT_REP_NONE, 0, 0, &ts, 1);
        if (loc_kind == MJ_PEA_LOC_FRAME && loc_idx >= 0 &&
            retire_hwm > (int64_t)loc_idx + 1)
        {
            for (int s = (int)retire_hwm - 1; s > (int)loc_idx; s--) {
                if (s < 64) {
                    if ((cleared_mask & (1ULL << s)) != 0) {
                        continue;
                    }
                }
                else if (cleared_ge64 &&
                         mj_pea_retire_tgt_slot_is_cleared(m, orig_tgt, s)) {
                    continue;
                }
                _PyJitRef sv = _PyMethodJit_BeLoadHome(&cbe, s);
                _PyMethodJit_BeStoreHome(&cbe, s, zero_w);
                _PyMethodJit_BeClose(&cbe, sv);
            }
        }
    }
    _PyJitIR *cir = _PyMethodCfg_BlockIRMut(m, bid);
    _PyJitIR_SetLocTab(cir, m->loctab);
    _PyJitIR_SetCurLoc(cir, mj_block_default_loc(m, bid));
    MJPeaDrainMode dmode = MJ_PEA_DRAIN_NONE;
    if (has_drain || has_retire) {
        dmode = (retire_live && !has_drain && parent_cw < m->nwords)
            ? MJ_PEA_DRAIN_INLINE : MJ_PEA_DRAIN_BARE;
    }
    (void)mj_pea_emit_vobj_teardown(
        m, cir, n, live_mask, tpl_slots, retire_order, extra_tpl,
        MJ_CLOSE_NODRAIN, 1, dmode, parent_cw, UINT32_MAX);
    _PyMethodCfg_SetJumpTarget(m, bid, mj_target_from_raw(orig_tgt));
    return m->failed ? -1 : bid.v;
}

static int
mj_pea_fold_pure_const(JitInsSpan sp, uint32_t k,
                       const uint8_t *is_const, const int64_t *cval,
                       int64_t *out)
{
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->nargs == 0 || ins->nargs > _PyJIT_MAX_ARGS ||
        !_PyJit_Ops[ins->op].pure || _PyJit_Ops[ins->op].ncases != 1 ||
        _PyJit_Ops[ins->op].nrequires != 0) {
        return 0;
    }
    const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
    uint64_t cv[_PyJIT_MAX_ARGS] = {0};
    for (int i = 0; i < ins->nargs; i++) {
        if (a[i] >= k || !is_const[a[i]]) return 0;
        cv[i] = (uint64_t)cval[a[i]];
    }
    return _PyJitFold_EvalPureOp(ins->op, cv, ins->nargs, out);
}

static int
mj_pea_find_close_next_word(const MJMethod *m, JitBlockId bid, uint32_t k,
                            uint32_t *out_next_w, uint32_t *saved_branch_nw,
                            int record)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int32_t cw_i = mj_close_ip_word(m, ir, k, NULL, NULL);
    if (cw_i < 0 || (uint32_t)cw_i >= m->nwords) return 0;
    uint32_t cw = (uint32_t)cw_i;
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[cw]);
    int32_t stgt = _PyIR_StaticTarget(m->words, cw);
    uint32_t nw = cw + wlen;
    if (stgt >= 0) {
        /* Branching word (e.g. ForIter.Range item vs exhausted arm): resolve
         * the exact post-word resume target from succ[0] on the first pass
         * (before cloning clears succ[0]'s py_word) and reuse on rebuild. */
        if (!record && saved_branch_nw != NULL &&
            *saved_branch_nw < m->nwords) {
            nw = *saved_branch_nw;
        }
        else {
            if (_PyMethodCfg_TermKind(m, bid) != MJ_TERM_JUMP) {
                return 0;
            }
            JitBlockId s0 = _PyMethodCfg_Succ(m, bid, 0);
            if (!jit_block_is_valid(s0) || (uint32_t)s0.v >= _PyMethodCfg_NumBlocks(m)) {
                return 0;
            }
            int32_t spw = _PyMethodCfg_PyWord(m, s0);
            if (spw < 0 ||
                ((uint32_t)spw != cw + wlen && spw != stgt)) {
                return 0;
            }
            for (uint32_t j = k + 1; j < sp.n; j++) {
                const _PyJitIns *ji = &sp.ins[j];
                if (ji->op == _PyJIT_OP_own_Close) {
                    if (mj_close_ip_word(m, ir, j, NULL, NULL) != (int32_t)cw) {
                        return 0;
                    }
                }
                else if (ji->op != _PyJIT_OP_core_Const) {
                    return 0;
                }
            }
            nw = (uint32_t)spw;
            if (saved_branch_nw != NULL) {
                *saved_branch_nw = nw;
            }
        }
    }
    if (wlen == 0 || nw >= m->nwords || !m->winfo[nw].is_head) return 0;
    /* A pre-publish or intermediate own.Close followed by any store in the
     * same root bytecode word (including multi-slot Unpack) cannot be deferred
     * or turned into a post-word close-tail guard: deferring past a subsequent
     * store lets __del__ observe the later write, and exiting early to nw
     * would skip the later store and leak owned SSA temps. */
    int has_locs = (m->loctab != NULL && _PyJitIR_HasLocs(ir));
    for (uint32_t j = k + 1; j < sp.n; j++) {
        uint32_t jw = has_locs
            ? mj_loc_root_cw(m->loctab, _PyJitIR_InsLoc(ir, j)) : UINT32_MAX;
        if (jw != cw) {
            continue;
        }
        const _PyJitIns *ji = &sp.ins[j];
        int tmp_sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ji, &tmp_sl) ||
            ji->op == _PyJIT_OP_frame_WriteSlot ||
            ji->op == _PyJIT_OP_tpl_Store ||
            ji->op == _PyJIT_OP_obj_StoreField ||
            ji->op == _PyJIT_OP_obj_InitField)
        {
            return 0;
        }
    }
    for (uint32_t j = k + 1; j < sp.n; j++) {
        if (sp.ins[j].op == _PyJIT_OP_own_Close &&
            mj_close_ip_word(m, ir, j, NULL, NULL) == (int32_t)cw)
        {
            *out_next_w = UINT32_MAX;
            return 1;
        }
    }
    *out_next_w = nw;
    return 1;
}

static int32_t mj_pea_clone_block(MJMethod *m, uint32_t src_bid);

static MJMatDesc *
mj_pea_make_oom_mat_desc(MJMethod *m, const MJMatDesc *orig_md)
{
    MJMatDesc *oom_md = _PyJitZone_Alloc(&m->zone, sizeof(*oom_md));
    if (oom_md == NULL) {
        m->failed = 1;
        return NULL;
    }
    *oom_md = *orig_md;
    oom_md->flags = (uint8_t)((orig_md->flags & ~(MJ_MAT_F_MISS | MJ_MAT_F_DRAIN)) |
                              MJ_MAT_F_RAISE);
    oom_md->raise_entry = 0;
    if ((orig_md->flags & MJ_MAT_F_CHAIN) != 0) {
        const MJMatChain *orig_ch = (const MJMatChain *)(const void *)orig_md->callee_exec;
        if (orig_ch != NULL && (orig_ch->has_pub || orig_ch->npost_closes > 0)) {
            MJMatChain *oom_ch = PyMem_RawMalloc(sizeof(*oom_ch));
            if (oom_ch == NULL) {
                m->failed = 1;
                return NULL;
            }
            *oom_ch = *orig_ch;
            oom_ch->has_pub = 0;
            oom_ch->npost_closes = 0;
            oom_ch->pub_dst_slot = 0;
            oom_ch->pub_val_off = 0;
            oom_ch->next = m->regions.mat_chains;
            m->regions.mat_chains = oom_ch;
            oom_md->callee_exec = (const _PyCodeExec *)(const void *)oom_ch;
        }
    }
    return oom_md;
}

static int32_t
mj_pea_resolve_exit_orig_tgt(const MJMethod *m, const MJPeaExit *ge)
{
    if (ge->exit_tgt != -1) {
        return ge->exit_tgt;
    }
    JitBlockId gbid = jit_block_id((int32_t)ge->bid);
    if (ge->guard_idx == MJ_PEA_TERM_EXIT0) {
        return _PyMethodCfg_SuccTarget(m, gbid, 0).raw;
    }
    if (ge->guard_idx == MJ_PEA_TERM_EXIT) {
        return _PyMethodCfg_SuccTarget(m, gbid, 1).raw;
    }
    return _PyMethodCfg_GuardTargetEx(m, gbid, ge->guard_idx).raw;
}

static int
mj_pea_is_cold_mat_cases_op(uint16_t op)
{
    return op == _PyJIT_OP_call_CValue1 ||
           op == _PyJIT_OP_obj_AllocTuple ||
           op == _PyJIT_OP_obj_BuildList;
}

/* Classify how an exit's original target unwinds on OOM:
 * - *out_oom_chain_tgt: existing cold raise/materialize-raise chain (reuse directly)
 * - *out_mat_tgt: non-raise MJ_TERM_MATERIALIZE block to clone with MJ_MAT_F_RAISE
 * - *out_mat_prefix: optional non-empty cold jump block preceding *out_mat_tgt */
static void
mj_pea_classify_exit_oom_tgt(const MJMethod *m, int32_t orig_tgt,
                             int32_t *out_mat_tgt, int32_t *out_mat_prefix,
                             int32_t *out_oom_chain_tgt)
{
    *out_mat_tgt = -1;
    *out_mat_prefix = -1;
    *out_oom_chain_tgt = -1;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (orig_tgt < 0 || (uint32_t)orig_tgt >= nb) {
        return;
    }
    JitBlockId obid = jit_block_id(orig_tgt);
    MJTermKind otk = _PyMethodCfg_TermKind(m, obid);
    if (otk == MJ_TERM_MATERIALIZE) {
        if (_PyMethodCfg_TermMaterialize(m, obid)->desc->flags & MJ_MAT_F_RAISE) {
            *out_oom_chain_tgt = orig_tgt;
        }
        else {
            *out_mat_tgt = orig_tgt;
        }
        return;
    }
    if (otk == MJ_TERM_JUMP) {
        int32_t os0 = _PyMethodCfg_Succ(m, obid, 0).v;
        if (os0 >= 0 && (uint32_t)os0 < nb &&
            _PyMethodCfg_TermKind(m, jit_block_id(os0)) == MJ_TERM_MATERIALIZE)
        {
            if (_PyMethodCfg_TermMaterialize(m, jit_block_id(os0))->desc->flags &
                MJ_MAT_F_RAISE)
            {
                *out_oom_chain_tgt = orig_tgt;
            }
            else {
                *out_mat_tgt = os0;
                if (_PyJitIR_NIns(_PyMethodCfg_BlockIR(m, obid)) > 0) {
                    *out_mat_prefix = orig_tgt;
                }
            }
        }
        return;
    }
    if (_PyMethodCfg_IsCold(m, obid) && otk == MJ_TERM_CASES) {
        const MJTermCases *otc = _PyMethodCfg_TermCases(m, obid);
        int32_t os1 = _PyMethodCfg_Succ(m, obid, 1).v;
        if (otc->ncases == 2 && mj_pea_is_cold_mat_cases_op(otc->call_op) &&
            os1 >= 0 && (uint32_t)os1 < nb &&
            _PyMethodCfg_IsCold(m, jit_block_id(os1)))
        {
            int32_t cur = os1;
            for (int hops = 0; hops < 4 && cur >= 0 && (uint32_t)cur < nb &&
                 _PyMethodCfg_IsCold(m, jit_block_id(cur));
                 hops++)
            {
                JitBlockId cbid = jit_block_id(cur);
                MJTermKind ctk = _PyMethodCfg_TermKind(m, cbid);
                if (ctk == MJ_TERM_EXIT_RAISE ||
                    (ctk == MJ_TERM_MATERIALIZE &&
                     (_PyMethodCfg_TermMaterialize(m, cbid)->desc->flags &
                      MJ_MAT_F_RAISE)))
                {
                    *out_oom_chain_tgt = os1;
                    return;
                }
                if (ctk != MJ_TERM_JUMP) {
                    break;
                }
                cur = _PyMethodCfg_Succ(m, cbid, 0).v;
            }
        }
    }
}

static int32_t
mj_pea_emit_clear_locals_stub(MJMethod *m, uint64_t clear_locals,
                              uint64_t clear_tpls, uint64_t zero_tpls,
                              int32_t next_tgt, int32_t parent_bid)
{
    JitBlockId bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, jit_block_id(parent_bid));
    if (!jit_block_is_valid(bid)) {
        return -1;
    }
    uint32_t stub_pw = (parent_bid >= 0 && (uint32_t)parent_bid < _PyMethodCfg_NumBlocks(m))
        ? mj_block_origin_word(m, jit_block_id(parent_bid)) : JIT_LOC_NO_CW;
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, bid.v,
                        stub_pw < m->nwords ? stub_pw : 0u, MJ_FRAME_LIVE, NULL);
    _PyJitRef zero_w = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0);
    uint64_t rem = clear_locals;
    while (rem != 0) {
        int s = __builtin_ctzll(rem);
        rem &= rem - 1u;
        _PyJitRef sv = _PyMethodJit_BeLoadHome(&cbe, s);
        _PyMethodJit_BeStoreHome(&cbe, s, zero_w);
        _PyMethodJit_BeCloseEx(&cbe, sv, 1);
    }
    uint64_t trem = clear_tpls;
    while (trem != 0) {
        int ts = __builtin_ctzll(trem);
        trem &= trem - 1u;
        _PyJitRef tv = _PyMethodJit_BeLoadTpl(
            &cbe, jit_tpl_slot((uint16_t)ts), _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&cbe, jit_tpl_slot((uint16_t)ts), zero_w);
        _PyMethodJit_BeCloseEx(&cbe, tv, 1);
    }
    uint64_t zrem = zero_tpls & ~clear_tpls;
    while (zrem != 0) {
        int ts = __builtin_ctzll(zrem);
        zrem &= zrem - 1u;
        _PyMethodJit_BeStoreTpl(&cbe, jit_tpl_slot((uint16_t)ts), zero_w);
    }
    _PyMethodCfg_SetJump(m, bid, jit_block_id(next_tgt));
    return m->failed ? -1 : bid.v;
}

static int32_t
mj_pea_wrap_mat_prefix(MJMethod *m, int32_t mat_prefix, int32_t next)
{
    if (mat_prefix < 0) {
        return next;
    }
    int32_t pcloned = mj_pea_clone_block(m, (uint32_t)mat_prefix);
    if (pcloned < 0) {
        return -1;
    }
    JitBlockId pbid = jit_block_id(pcloned);
    _PyMethodCfg_SetCold(m, pbid, 1);
    _PyMethodCfg_SetJump(m, pbid, jit_block_id(next));
    return pcloned;
}

static int32_t
mj_pea_make_outer_mat_raise(MJMethod *m, const MJMatDesc *prod_md,
                            uint32_t borrowed_param_mask, int32_t parent_bid)
{
    JitBlockId mbid = _PyMethodCfg_AddBlockFrom(m, -1, 1, jit_block_id(parent_bid));
    if (!jit_block_is_valid(mbid)) {
        return -1;
    }
    MJMatDesc *oom_md = mj_pea_make_oom_mat_desc(m, prod_md);
    if (oom_md == NULL) {
        return -1;
    }
    oom_md->origin_cw = prod_md->origin_cw;
    oom_md->resume_cw = prod_md->origin_cw;
    if (borrowed_param_mask != 0) {
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, mbid.v, prod_md->call_w,
                            MJ_FRAME_LIVE, NULL);
        for (uint32_t rest = borrowed_param_mask; rest; rest &= rest - 1u) {
            int s = __builtin_ctz(rest);
            uint16_t tsl = (uint16_t)(prod_md->tpl_base + 2u + (uint16_t)s);
            _PyJitRef bv = _PyMethodJit_BeLoadTpl(&mbe, jit_tpl_slot(tsl),
                                                  _PyJIT_REP_WORD);
            _PyJitRef dv = _PyMethodJit_BeDup(&mbe, bv);
            _PyMethodJit_BeStoreTpl(&mbe, jit_tpl_slot(tsl), dv);
        }
        if (m->failed) {
            return -1;
        }
    }
    _PyMethodCfg_SetMaterialize(m, mbid, oom_md, borrowed_param_mask);
    return mbid.v;
}

static int32_t
mj_pea_clone_mat_for_oom(MJMethod *m, int32_t mat_tgt, int32_t mat_prefix,
                         const MJMatDesc *prod_md,
                         uint64_t oom_clear_locals, uint64_t oom_clear_tpls)
{
    uint32_t orig_bmask = _PyMethodCfg_MatBorrowedParamMask(
        m, jit_block_id(mat_tgt));
    int32_t cloned = mj_pea_clone_block(m, (uint32_t)mat_tgt);
    if (cloned < 0) {
        return -1;
    }
    JitBlockId cbid = jit_block_id(cloned);
    _PyMethodCfg_SetCold(m, cbid, 1);
    const MJMatDesc *orig_md = _PyMethodCfg_TermMaterialize(m, cbid)->desc;
    MJMatDesc *oom_md = mj_pea_make_oom_mat_desc(m, orig_md);
    if (oom_md == NULL) {
        return -1;
    }
    if (prod_md != NULL && mj_pea_same_mat_frame(prod_md, orig_md)) {
        /* Report the OOM at the producer's allocation instruction inside the
         * same callee frame so tb_lineno matches the cleared locals state. */
        oom_md->origin_cw = prod_md->origin_cw;
        oom_md->resume_cw = prod_md->origin_cw;
    }
    _PyMethodCfg_SetMaterialize(m, cbid, oom_md, orig_bmask);
    int32_t next = cloned;
    if (oom_clear_locals != 0 || oom_clear_tpls != 0) {
        next = mj_pea_emit_clear_locals_stub(
            m, oom_clear_locals, oom_clear_tpls, 0, cloned, cloned);
        if (next < 0) {
            return -1;
        }
    }
    return mj_pea_wrap_mat_prefix(m, mat_prefix, next);
}

static int
mj_pea_make_raise_tgt(MJMethod *m, int32_t err_bid, uint32_t raise_word,
                      int32_t *out_tgt)
{
    /* Root-frame OOM exits must raise in the root frame; never reuse or clone
     * a producer's MJ_TERM_MATERIALIZE block whose inlined callee may have
     * already returned and closed its virtual frame slots. */
    int32_t raise_tgt = err_bid;
    if (raise_tgt < 0 ||
        _PyMethodCfg_TermKind(m, jit_block_id(raise_tgt)) != MJ_TERM_EXIT_RAISE ||
        _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, jit_block_id(raise_tgt))) != 0) {
        JitBlockId rbid = _PyMethodCfg_AddBlock(m, -1, 1);
        if (!jit_block_is_valid(rbid)) return -1;
        _PyMethodCfg_SetExitRaise(m, rbid, raise_word, 0, 0);
        raise_tgt = rbid.v;
    }
    *out_tgt = raise_tgt;
    return 0;
}

static int32_t
mj_pea_clone_block(MJMethod *m, uint32_t src_bid)
{
    JitBlockId sbid = jit_block_id((int32_t)src_bid);
    JitBlockId dbid = _PyMethodCfg_AddBlockFrom(m, -1, 0, sbid);
    if (!jit_block_is_valid(dbid)) return -1;
    (void)_PyMethodCfg_MarkNoExtEntry(m, dbid);
    _PyMethodCfg_CopyTerm(m, dbid, sbid);
    uint16_t sng = _PyMethodCfg_NumGuards(m, sbid);
    for (uint16_t g = 0; g < sng; g++) {
        if (_PyMethodCfg_AddGuardTarget(
                m, dbid, _PyMethodCfg_GuardTargetEx(m, sbid, g)) < 0) {
            return -1;
        }
    }
    const _PyJitIR *sir = _PyMethodCfg_BlockIR(m, sbid);
    _PyJitIR *dir = _PyMethodCfg_BlockIRMut(m, dbid);
    JitInsSpan ssp = _PyJitIR_Span(sir);
    for (uint32_t k = 0; k < ssp.n; k++) {
        const _PyJitIns *ins = &ssp.ins[k];
        const _PyJitRef *sa = _PyJitSpan_Operands(ssp, ins);
        _PyJitIR_EmitLike(dir, sir, k, ins, ins->nargs ? sa : NULL);
    }
    if (_PyJitIR_Error(dir) || m->failed) return -1;
    if (_PyJitIR_CopySnaps(dir, sir, 0) < 0) {
        m->failed = 1;
        return -1;
    }
    return dbid.v;
}

/* ---- Unified Region Ops (can_enter, add_blk, add_exit, verify, clone) ---- */

/* Helper: test if hot CFG (including hot guard edges, ignoring edges through
 * `avoid_bid`) reaches `dst_bid` from `src_bid`.
 * Returns 1 if reachable, 0 if not reachable, -1 on allocation failure so
 * callers fail closed. */
static int
mj_pea_hot_reaches_avoid(MJMethod *m, uint32_t src_bid, uint32_t dst_bid,
                         int32_t avoid_bid)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (src_bid >= nb || dst_bid >= nb ||
        _PyMethodCfg_IsCold(m, jit_block_id((int32_t)src_bid)) ||
        (int32_t)src_bid == avoid_bid) {
        return 0;
    }
    if (src_bid == dst_bid) {
        return 1;
    }
    uint8_t seen_s[256];
    uint32_t q_s[256];
    uint8_t *seen = nb <= 256 ? seen_s : _PyJitZone_Alloc(&m->zone, nb);
    uint32_t *q = nb <= 256 ? q_s
        : _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (seen == NULL || q == NULL) {
        return -1;
    }
    memset(seen, 0, nb);
    uint32_t qh = 0, qt = 0;
    seen[src_bid] = 1;
    q[qt++] = src_bid;
    while (qh < qt) {
        uint32_t u = q[qh++];
        MJEdgeIter eit = mj_edge_iter_init(m, jit_block_id((int32_t)u));
        int32_t v;
        while (mj_edge_next(&eit, &v, NULL)) {
            if ((uint32_t)v >= nb || _PyMethodCfg_IsCold(m, jit_block_id(v)) ||
                v == avoid_bid || seen[v])
            {
                continue;
            }
            if ((uint32_t)v == dst_bid) {
                return 1;
            }
            seen[v] = 1;
            q[qt++] = (uint32_t)v;
        }
    }
    return 0;
}

static int mj_pea_block_may_reenter_ex(const MJMethod *m, JitBlockId bid,
                                       int ignore_close);
static int mj_pea_is_cloned_blk(const MJPeaCtx *ctx, uint32_t bid);

/* Check that every hot predecessor path to `bid` stays inside `host_bid`
 * (backward BFS stops at `host_bid` without hitting function entry or any
 * external-entry block other than `bid` itself). */
static int
mj_pea_loop_exit_host_ok(const MJPeaCtx *ctx, uint32_t bid, uint32_t host_bid)
{
    const MJMethod *m = ctx->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    JitBlockId hbid = jit_block_id((int32_t)host_bid);
    if (!_PyMethodCfg_HasBodyGate(m, hbid) || _PyMethodCfg_PyWord(m, hbid) < 0) {
        return 0;
    }
    uint32_t q[64];
    int qh = 0, qt = 0;
    for (uint32_t pi = ctx->dt->pred_off[bid];
         pi < ctx->dt->pred_off[bid + 1]; pi++) {
        uint32_t p = ctx->dt->pred_edges[pi];
        if (p >= nb || _PyMethodCfg_IsCold(m, jit_block_id((int32_t)p)) ||
            p == host_bid) continue;
        int seen = 0;
        for (int j = 0; j < qt; j++) {
            if (q[j] == p) { seen = 1; break; }
        }
        if (!seen) {
            if (qt >= 64) return 0;
            q[qt++] = p;
        }
    }
    if (qt == 0) {
        /* Direct successor of host_bid (no intervening blocks). */
        for (uint32_t pi = ctx->dt->pred_off[bid];
             pi < ctx->dt->pred_off[bid + 1]; pi++) {
            if (ctx->dt->pred_edges[pi] == host_bid) return 1;
        }
        return 0;
    }
    while (qh < qt) {
        uint32_t u = q[qh++];
        JitBlockId ubid = jit_block_id((int32_t)u);
        if (_PyMethodCfg_IsCold(m, ubid) || u == 0 ||
            (_PyMethodCfg_PyWord(m, ubid) >= 0 &&
             !_PyMethodCfg_NoExtEntry(m, ubid)) ||
            ctx->dt->is_cold_rejoin[u] ||
            mj_pea_block_may_reenter_ex(
                m, ubid, mj_pea_is_cloned_blk(ctx, u))) {
            return 0;
        }
        int had_pred = 0;
        for (uint32_t pi = ctx->dt->pred_off[u];
             pi < ctx->dt->pred_off[u + 1]; pi++) {
            uint32_t p = ctx->dt->pred_edges[pi];
            if (p >= nb || _PyMethodCfg_IsCold(m, jit_block_id((int32_t)p))) continue;
            had_pred = 1;
            if (p == host_bid) continue;
            int seen = 0;
            for (int j = 0; j < qt; j++) {
                if (q[j] == p) { seen = 1; break; }
            }
            if (!seen) {
                if (qt >= 64) return 0;
                q[qt++] = p;
            }
        }
        if (!had_pred) return 0;
    }
    return 1;
}

/* Verify that `init_bid` (blks[0]) cleanly overwrites local frame slot `slot`
 * with the new virtual instance before any surviving guard, Python call, or
 * observable read of `slot` (allowing only the standard old-slot load feeding
 * an own.Close after the store). */
/* Check whether guard `ir->ins[g_k]` is a redundant `val.Present(arg)` check
 * on a moved-out caller temp call-argument slot (`sl >= nfixed`, immediately
 * zeroed by `InitField(Frame.slots[sl], 0)`).  Register-IR call arguments in
 * temp slots are always present on entry to `Call.Init`, so this guard can
 * never fire at runtime. */
static int
mj_pea_is_guaranteed_present_call_arg(const _PyJitIR *ir, JitInsSpan sp,
                                      uint32_t g_k, int nfixed)
{
    if (g_k >= sp.n) {
        return 0;
    }
    const _PyJitIns *gins = &sp.ins[g_k];
    if (gins->op != _PyJIT_OP_core_Guard || gins->nargs != 1) {
        return 0;
    }
    _PyJitRef cond = _PyJitSpan_Operands(sp, gins)[0];
    if (cond >= g_k || sp.ins[cond].op != _PyJIT_OP_val_Present ||
        sp.ins[cond].nargs != 1) {
        return 0;
    }
    _PyJitRef v = _PyJitSpan_Operands(sp, &sp.ins[cond])[0];
    while (v < g_k && sp.ins[v].op == _PyJIT_OP_own_Dup &&
           sp.ins[v].nargs >= 1) {
        v = _PyJitSpan_Operands(sp, &sp.ins[v])[0];
    }
    int sl = -1;
    if (v >= g_k || !mj_is_cur_frame_slot_load(ir, &sp.ins[v], &sl) ||
        sl < nfixed) {
        return 0;
    }
    uint32_t lim = ((uint32_t)v + 4u < g_k) ? ((uint32_t)v + 4u) : g_k;
    for (uint32_t u = (uint32_t)v + 1u; u < lim; u++) {
        int sl2 = -1;
        const _PyJitIns *uins = &sp.ins[u];
        if (uins->op == _PyJIT_OP_obj_InitField &&
            mj_is_cur_frame_slot_store(ir, uins, &sl2) && sl2 == sl &&
            uins->nargs >= 2) {
            _PyJitRef sv = _PyJitSpan_Operands(sp, uins)[1];
            if (sv < u && sp.ins[sv].op == _PyJIT_OP_core_Const &&
                sp.ins[sv].imm == 0) {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_pea_inst_init_overwrites_cleanly(const MJPeaCtx *ctx, int16_t slot)
{
    if (ctx->kind != MJ_PEA_KIND_INST || ctx->loop_hdr_bid < 0 ||
        slot < 0 || slot >= ctx->nfixed || ctx->nblks == 0) {
        return 0;
    }
    const MJPeaBlk *ib = &ctx->blks[0];
    if (ib->bid != ctx->init_bid || ib->init_overwrite_k < 0 ||
        ib->init_overwrite_slot != slot) {
        return 0;
    }
    JitBlockId ibid = jit_block_id((int32_t)ctx->init_bid);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(ctx->m, ibid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t ow_k = (uint32_t)ib->init_overwrite_k;
    if (ow_k >= sp.n) {
        return 0;
    }
    /* No surviving PEA exit guard at or before ow_k in init_bid. */
    for (int ei = 0; ei < ctx->nexits; ei++) {
        if (ctx->exits[ei].bid != ctx->init_bid) {
            continue;
        }
        uint16_t g = ctx->exits[ei].guard_idx;
        if (g == MJ_PEA_TERM_EXIT || g == MJ_PEA_TERM_EXIT0) {
            continue;
        }
        for (uint32_t k = 0; k <= ow_k; k++) {
            if (sp.ins[k].snap == g &&
                !mj_pea_is_guaranteed_present_call_arg(ir, sp, k, ctx->nfixed)) {
                return 0;
            }
        }
    }
    int32_t old_load_k = -1;
    for (uint32_t k = 0; k < ow_k; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (k < ib->start_k && ins->snap != _PyJIT_NO_SNAP) {
            return 0;
        }
        if ((info->effects & (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame |
                              _PyJIT_EFFECT_raises)) != 0) {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close &&
            !mj_ins_close_is_nodrain(ins)) {
            return 0;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl) && sl == (int)slot) {
            if (old_load_k >= 0) {
                return 0;
            }
            old_load_k = (int32_t)k;
        }
        else if (mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == (int)slot) {
            return 0;
        }
    }
    if (old_load_k >= 0) {
        /* The sole pre-overwrite load of `slot` may only be consumed by an
         * own.Close after `ow_k` (never observed before overwrite). */
        for (uint32_t k = (uint32_t)old_load_k + 1; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            int uses = (ins->keeper == (_PyJitRef)old_load_k);
            for (int j = 0; j < ins->nargs && !uses; j++) {
                if (a[j] == (_PyJitRef)old_load_k) uses = 1;
            }
            if (uses && (k <= ow_k || ins->op != _PyJIT_OP_own_Close)) {
                return 0;
            }
        }
        if (mj_ref_used_by_term(ctx->m, ibid, (_PyJitRef)old_load_k)) {
            return 0;
        }
    }
    return 1;
}

static int
mj_pea_is_extra_excl(const MJPeaCtx *ctx, int32_t bid)
{
    for (uint8_t i = 0; i < ctx->n_extra_excl; i++) {
        if (ctx->extra_excl_bids[i] == bid) {
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_can_enter(const MJPeaCtx *ctx, int32_t bid, int parent_cloned,
                 int allow_cold, int *out_need_clone)
{
    *out_need_clone = 0;
    if (bid < 0 || (uint32_t)bid == ctx->init_bid ||
        mj_pea_is_extra_excl(ctx, bid)) {
        return 0;
    }
    int is_loop_prod_retire = (ctx->entered_loop_hdr &&
                               ctx->kind == MJ_PEA_KIND_INST &&
                               parent_cloned &&
                               (uint32_t)bid == ctx->prod_bid);
    if ((uint32_t)bid == ctx->prod_bid && !is_loop_prod_retire) {
        return 0;
    }
    const MJMethod *m = ctx->m;
    JitBlockId b = jit_block_id(bid);
    int b_cold = _PyMethodCfg_IsCold(m, b);
    int b_gate = _PyMethodCfg_HasBodyGate(m, b);
    int32_t b_pw = _PyMethodCfg_PyWord(m, b);
    if (b_cold && (!allow_cold || b_gate)) {
        return 0;
    }
    int is_loop_hdr_clone = (ctx->kind == MJ_PEA_KIND_INST &&
                             ctx->loop_hdr_bid >= 0 &&
                             bid == ctx->loop_hdr_bid &&
                             ctx->entered_loop_hdr &&
                             !b_cold && !_PyMethodCfg_HasViterDivert(m, b));
    if (!is_loop_hdr_clone &&
        ctx->dt->loop_id_of_hdr != NULL && ctx->dt->loop_id_of_hdr[bid] >= 0) {
        return 0;
    }
    if (!is_loop_hdr_clone &&
        b_gate && (b_pw < 0 || ctx->gate_host_bid < 0)) {
        return 0;
    }
    if (!is_loop_hdr_clone && !is_loop_prod_retire &&
        !b_cold && !parent_cloned &&
        mj_dom_dominates(ctx->dt, ctx->init_bid, (uint32_t)bid) &&
        !(b_pw >= 0 && !_PyMethodCfg_NoExtEntry(m, b) && ctx->dt->is_must_ext[bid]) &&
        !(ctx->dt->is_cold_rejoin[bid] &&
          !mj_pea_cold_rejoin_is_dead(ctx, (uint32_t)bid))) {
        return 1;
    }
    /* Never clone a block carrying a body gate unless it has a valid py_word
     * and gate_host_bid (or it is the enclosing loop header whose original
     * copy keeps its gate); mj_pea_verify_region further validates hosts. */
    if (!is_loop_hdr_clone &&
        b_gate && (b_pw < 0 || ctx->gate_host_bid < 0)) {
        return 0;
    }
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].bid == (uint32_t)bid) {
            if (!ctx->blks[i].need_clone) return 0;
            *out_need_clone = 1;
            return 1;
        }
    }
    uint32_t max_clone = (ctx->kind == MJ_PEA_KIND_INST) ? 512u : 256u;
    uint32_t bnins = _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, b));
    if (ctx->nclones < MJ_PEA_MAX_CLONES &&
        bnins <= max_clone &&
        ctx->clone_insns + bnins <= MJ_PEA_MAX_CLONE_INSNS) {
        *out_need_clone = 1;
        return 1;
    }
    return 0;
}

static int
mj_pea_add_blk(MJPeaCtx *ctx, uint32_t bid, uint32_t start_k,
               const MJPeaBlkState *st, int need_clone)
{
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].bid == bid) {
            if (ctx->blks[i].need_clone != (uint8_t)need_clone) {
                return 0;
            }
            MJPeaBlkState *e = &ctx->blks[i].in;
            if (e->loc_kind != st->loc_kind || e->loc_idx != st->loc_idx ||
                e->cleared != st->cleared || e->departed != st->departed ||
                !mj_pea_aliases_equal(e, st)) {
                return 0;
            }
            if (ctx->kind == MJ_PEA_KIND_INST &&
                (e->shape != st->shape || e->filled != st->filled ||
                 e->norder != st->norder ||
                 (st->norder > 0 &&
                  memcmp(e->order, st->order, st->norder) != 0))) {
                return 0;
            }
            uint8_t old_res = e->res_slot_dead;
            uint8_t old_moved = e->moved_tpl_dead;
            uint64_t old_cslot = e->cslot_mask;
            uint64_t old_unc_slot = e->unc_slot_mask;
            uint8_t old_unc_elems = e->unc_elems;
            uint32_t old_ctpl = e->ctpl_mask;
            uint64_t old_fresh = e->fresh_tpls;
            if (ctx->kind == MJ_PEA_KIND_TUPLE) {
                e->res_slot_dead &= st->res_slot_dead;
                e->moved_tpl_dead &= st->moved_tpl_dead;
            }
            if (ctx->kind != MJ_PEA_KIND_INST) {
                uint64_t common = e->cslot_mask & st->cslot_mask;
                for (uint64_t cm = common; cm; cm &= cm - 1) {
                    int s = __builtin_ctzll(cm);
                    if (e->cslot_val[s] != st->cslot_val[s]) {
                        common &= ~(1ULL << s);
                    }
                }
                e->cslot_mask = common;
            }
            e->unc_slot_mask &= st->unc_slot_mask;
            e->unc_elems &= st->unc_elems;
            e->fresh_tpls &= st->fresh_tpls;
            {
                uint32_t tcommon = e->ctpl_mask & st->ctpl_mask;
                for (uint32_t tm = tcommon; tm; tm &= tm - 1) {
                    int s = __builtin_ctz(tm);
                    if (e->ctpl_val[s] != st->ctpl_val[s]) {
                        tcommon &= ~(1u << s);
                    }
                }
                e->ctpl_mask = tcommon;
            }
            if (e->res_slot_dead != old_res || e->moved_tpl_dead != old_moved ||
                e->cslot_mask != old_cslot || e->ctpl_mask != old_ctpl ||
                e->unc_slot_mask != old_unc_slot ||
                e->unc_elems != old_unc_elems ||
                e->fresh_tpls != old_fresh)
            {
                /* Narrowed entry state: invalidate any pre-merge const_branch_succ
                 * decision and re-queue this block for fixed-point reclassification. */
                ctx->blks[i].needs_reclassify = 1;
                ctx->blks[i].const_branch_succ = -1;
            }
            return 1;
        }
    }
    if (ctx->nblks >= MJ_PEA_MAX_BLOCKS) return 0;
    MJPeaBlk *rb = &ctx->blks[ctx->nblks++];
    memset(rb, 0, sizeof(*rb));
    rb->bid = bid;
    rb->start_k = start_k;
    rb->in = *st;
    rb->need_clone = (uint8_t)need_clone;
    rb->needs_reclassify = 1;
    rb->close_k = -1;
    rb->retire_fixed_k = -1;
    rb->clr_store_k = -1;
    rb->move_store_k = -1;
    rb->init_overwrite_k = -1;
    rb->init_overwrite_slot = -1;
    rb->branch_close_nw = UINT32_MAX;
    rb->jw_orig_bid = -1;
    rb->jw_orig_succ = -1;
    rb->const_branch_succ = -1;
    rb->clone_gate_host = -1;
    rb->first_ext_mut_k = -1;
    for (int i = 0; i < MJ_PEA_MAX_ELEMS; i++) {
        rb->elem_k[i] = -1;
        rb->elem_dup_k[i] = -1;
    }
    if (need_clone) {
        ctx->nclones++;
        ctx->clone_insns += _PyJitIR_NIns(_PyMethodCfg_BlockIR(ctx->m, jit_block_id((int32_t)bid)));
    }
    return 1;
}

static int
mj_pea_add_exit(MJPeaCtx *ctx, const MJPeaExit *ex)
{
    for (int i = 0; i < ctx->nexits; i++) {
        if (ctx->exits[i].bid == ex->bid &&
            ctx->exits[i].guard_idx == ex->guard_idx) {
            return 1;
        }
    }
    if (ctx->nexits >= MJ_PEA_MAX_EXITS) return 0;
    ctx->exits[ctx->nexits++] = *ex;
    return 1;
}

static int
mj_pea_record_exit_state(MJPeaCtx *ctx, uint32_t bid, const MJPeaBlkState *bs,
                         uint16_t g, int32_t exit_tgt, uint8_t close_only)
{
    MJPeaExit ex;
    memset(&ex, 0, sizeof(ex));
    ex.bid = bid;
    ex.guard_idx = g;
    ex.exit_tgt = exit_tgt;
    ex.loc_kind = bs->loc_kind;
    ex.loc_idx = bs->loc_idx;
    ex.close_only = close_only;
    ex.alias_live = bs->alias_live;
    ex.alias_owned = bs->alias_owned;
    memcpy(ex.alias_kind, bs->alias_kind, sizeof(ex.alias_kind));
    memcpy(ex.alias_idx, bs->alias_idx, sizeof(ex.alias_idx));
    if (ctx->kind == MJ_PEA_KIND_INST) {
        ex.cur_shape = bs->shape;
        ex.filled_mask = bs->filled;
        ex.norder = bs->norder;
        memcpy(ex.order, bs->order, sizeof(ex.order));
    }
    return mj_pea_add_exit(ctx, &ex);
}

static int
mj_pea_record_guard_exit(MJPeaStep *st, uint16_t g, int32_t exit_tgt,
                         uint8_t close_only)
{
    return mj_pea_record_exit_state(st->ctx, st->rb->bid, &st->bs,
                                    g, exit_tgt, close_only);
}

/* Propagate the block-exit virtual-object state `out_st` across `b`'s
 * terminator into region successors, or record cold/deopt exit edges for
 * later materialization.  `is_const`/`cval` hold intra-block constant-fold
 * results used to collapse constant branches. */
static int
mj_pea_record_term_cold_exit(MJPeaCtx *ctx, MJPeaBlk *rb,
                             const MJPeaBlkState *out_st, int32_t cold_s,
                             uint16_t gidx, int tuple_direct_exit)
{
    if (out_st->departed || out_st->cleared || out_st->pending_dups != 0) {
        return 0;
    }
    int32_t ext_tgt = (tuple_direct_exit && ctx->kind == MJ_PEA_KIND_TUPLE)
        ? (mj_pea_cold_tgt_exits(ctx->m, cold_s) ? cold_s : -1)
        : mj_pea_resolve_cold_exit_tgt(ctx->m, cold_s);
    if (ext_tgt == -1 ||
        !mj_pea_record_exit_state(ctx, rb->bid, out_st, gidx, ext_tgt, 0)) {
        return 0;
    }
    if (ctx->kind == MJ_PEA_KIND_TUPLE) {
        rb->elem_guard_after |= (uint8_t)((1u << ctx->n) - 1u);
    }
    return 1;
}

static int
mj_pea_follow_succs(MJPeaCtx *ctx, MJPeaBlk *rb, JitBlockId bid,
                    uint32_t nins, const uint8_t *is_const,
                    const int64_t *cval, const MJPeaBlkState *out_st)
{
    /* Pending own.Dup SSA temps cannot cross CFG edges in MJPeaBlkState. */
    if (out_st->pending_dups != 0) {
        return 0;
    }
    const MJMethod *m = ctx->m;
    MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
    int32_t s0 = _PyMethodCfg_SuccTarget(m, bid, 0).raw;
    int32_t s1 = _PyMethodCfg_SuccTarget(m, bid, 1).raw;
    int b_cold = _PyMethodCfg_IsCold(m, bid);
    MJPeaBlkState succ_st = *out_st;
    const MJPeaBlkState *target_st[2] = { &succ_st, &succ_st };
    int32_t targets[2];
    int ntargets = 0;
    int allow_clone = 1;
    if (tk == MJ_TERM_JUMP) {
        /* Loop backedges require a clean FRAME instance overwritten at init. */
        if (ctx->kind == MJ_PEA_KIND_INST && ctx->loop_hdr_bid >= 0 &&
            s0 == ctx->loop_hdr_bid) {
            if (out_st->loc_kind != MJ_PEA_LOC_FRAME ||
                out_st->loc_idx < 0 || out_st->loc_idx >= ctx->nfixed ||
                out_st->alias_live != 0 || out_st->cleared || out_st->departed ||
                (ctx->loop_local_slot >= 0 &&
                 ctx->loop_local_slot != out_st->loc_idx) ||
                !mj_pea_inst_init_overwrites_cleanly(ctx, out_st->loc_idx)) {
                return 0;
            }
            ctx->loop_local_slot = out_st->loc_idx;
            ctx->entered_loop_hdr = 1;
        }
        targets[0] = s0;
        ntargets = 1;
    }
    else if (tk == MJ_TERM_JUMP_WARM) {
        /* Lower JUMP_WARM on inst loop backedges to an eval-breaker guard. */
        if (ctx->kind != MJ_PEA_KIND_INST || ctx->loop_hdr_bid < 0 ||
            s0 != ctx->loop_hdr_bid ||
            out_st->loc_kind != MJ_PEA_LOC_FRAME ||
            out_st->loc_idx < 0 || out_st->loc_idx >= ctx->nfixed ||
            out_st->alias_live != 0 || out_st->cleared || out_st->departed ||
            _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, bid)) + 8 >= _PyJIT_MAX_INS ||
            _PyMethodCfg_NumGuards(m, bid) + 1 >= MJ_MAX_BLOCK_GUARDS ||
            (ctx->loop_local_slot >= 0 &&
             ctx->loop_local_slot != out_st->loc_idx) ||
            !mj_pea_inst_init_overwrites_cleanly(ctx, out_st->loc_idx)) {
            return 0;
        }
        const MJTermJumpWarm *jw = _PyMethodCfg_TermJumpWarm(m, bid);
        ctx->loop_local_slot = out_st->loc_idx;
        ctx->entered_loop_hdr = 1;
        rb->is_jump_warm_backedge = 1;
        rb->jw_orig_succ = s0;
        rb->jw_word = jw->word;
        rb->jw_target = jw->target;
        rb->jw_site = jw->site_idx;
        targets[0] = s0;
        ntargets = 1;
    }
    else if (tk == MJ_TERM_BRANCH) {
        _PyJitRef cond = _PyMethodCfg_TermBranch(m, bid)->cond;
        if (cond < nins && is_const[cond]) {
            targets[0] = cval[cond] ? s0 : s1;
            rb->const_branch_succ = targets[0];
            ntargets = 1;
        }
        else {
            int s0_cold = mj_raw_is_exit(s0) ||
                          (s0 >= 0 && (uint32_t)s0 < _PyMethodCfg_NumBlocks(m) &&
                           _PyMethodCfg_IsCold(m, jit_block_id(s0)));
            int s1_cold = mj_raw_is_exit(s1) ||
                          (s1 >= 0 && (uint32_t)s1 < _PyMethodCfg_NumBlocks(m) &&
                           _PyMethodCfg_IsCold(m, jit_block_id(s1)));
            if (s0_cold != s1_cold) {
                int32_t cold_s = s0_cold ? s0 : s1;
                int32_t hot_s = s0_cold ? s1 : s0;
                MJTermKind ctk = mj_raw_is_exit(cold_s)
                    ? MJ_TERM_EXIT_INTERPRET
                    : _PyMethodCfg_TermKind(m, jit_block_id(cold_s));
                if (b_cold &&
                    (ctk == MJ_TERM_BRANCH || ctk == MJ_TERM_JUMP)) {
                    /* Cold-internal diamond: keep both arms without cloning. */
                    targets[0] = s0;
                    targets[1] = s1;
                    ntargets = 2;
                    allow_clone = 0;
                }
                else {
                    /* Hot->cold split: materialize out_st on cold exit edge. */
                    uint16_t gidx = s0_cold ? MJ_PEA_TERM_EXIT0 : MJ_PEA_TERM_EXIT;
                    if (!mj_pea_record_term_cold_exit(ctx, rb, out_st, cold_s, gidx, 0)) {
                        return 0;
                    }
                    targets[0] = hot_s;
                    ntargets = 1;
                }
            }
            else {
                /* Dual-hot/cold split: disallow tail cloning across arms. */
                targets[0] = s0;
                targets[1] = s1;
                ntargets = 2;
                allow_clone = 0;
            }
        }
    }
    else if (tk == MJ_TERM_ALLOC_INIT) {
        /* Materialize out_st on succ[1]; invalidate result_slot ctpl for succ[0]. */
        int16_t rsl = _PyMethodCfg_TermAllocInit(m, bid)->result_slot;
        if ((out_st->loc_kind == MJ_PEA_LOC_TPL && out_st->loc_idx == rsl) ||
            mj_pea_find_any_tpl_alias(out_st, rsl) >= 0 ||
            !mj_pea_record_term_cold_exit(ctx, rb, out_st, s1, MJ_PEA_TERM_EXIT, 1)) {
            return 0;
        }
        mj_pea_mark_tpl_written(ctx, &succ_st, rsl);
        if (rsl >= 0 && rsl < 64) {
            succ_st.fresh_tpls |= (1ULL << rsl);
        }
        targets[0] = s0;
        ntargets = 1;
        allow_clone = 0;
    }
    else if (tk == MJ_TERM_CASES) {
        const MJTermCases *tc = _PyMethodCfg_TermCases(m, bid);
        if (tc->call_op == _PyJIT_OP_fb_Tick && tc->ncases == 2) {
            if (!mj_pea_record_term_cold_exit(ctx, rb, out_st, s1, MJ_PEA_TERM_EXIT, 1)) {
                return 0;
            }
            targets[0] = s0;
            ntargets = 1;
            allow_clone = 0;
        }
        else if (tc->call_op == _PyJIT_OP_obj_DictFirstProbe &&
                 tc->ncases == 2 && !tc->drain_after) {
            if (out_st->departed || out_st->cleared || out_st->pending_dups != 0) {
                return 0;
            }
            int16_t psl = tc->payload_slot[0];
            if (psl >= 0 &&
                ((out_st->loc_kind == MJ_PEA_LOC_TPL && out_st->loc_idx == psl) ||
                 mj_pea_find_any_tpl_alias(out_st, psl) >= 0)) {
                return 0;
            }
            if (s1 >= 0 && (uint32_t)s1 < _PyMethodCfg_NumBlocks(m) &&
                !_PyMethodCfg_IsCold(m, jit_block_id(s1))) {
                /* Hot miss path: keep both arms in-region without cloning.
                 * DictFirstProbe writes payload_slot[0] on hit (s0) only,
                 * never on miss (s1). */
                mj_pea_mark_tpl_written(ctx, &succ_st, psl);
                targets[0] = s0;
                targets[1] = s1;
                target_st[1] = out_st;
                ntargets = 2;
                allow_clone = 0;
            }
            else {
                if (!mj_pea_record_term_cold_exit(ctx, rb, out_st, s1, MJ_PEA_TERM_EXIT, 1)) {
                    return 0;
                }
                mj_pea_mark_tpl_written(ctx, &succ_st, psl);
                targets[0] = s0;
                ntargets = 1;
                allow_clone = 0;
            }
        }
        else if (tc->ncases == 2 && !tc->drain_after &&
                 (tc->call_op == _PyJIT_OP_obj_AllocTuple ||
                  tc->call_op == _PyJIT_OP_obj_BuildList ||
                  tc->call_op == _PyJIT_OP_obj_CellGet ||
                  tc->call_op == _PyJIT_OP_obj_MakeCell ||
                  tc->call_op == _PyJIT_OP_obj_BuildMap)) {
            /* Non-draining CASES: ensure slots don't alias obj; materialize succ[1]. */
            int16_t psl = tc->payload_slot[0];
            int16_t ssl = tc->second_slot[0];
            if ((psl >= 0 &&
                 ((out_st->loc_kind == MJ_PEA_LOC_TPL && out_st->loc_idx == psl) ||
                  mj_pea_find_any_tpl_alias(out_st, psl) >= 0)) ||
                (ssl >= 0 &&
                 ((out_st->loc_kind == MJ_PEA_LOC_TPL && out_st->loc_idx == ssl) ||
                  mj_pea_find_any_tpl_alias(out_st, ssl) >= 0)) ||
                !mj_pea_record_term_cold_exit(ctx, rb, out_st, s1, MJ_PEA_TERM_EXIT, 0)) {
                return 0;
            }
            mj_pea_mark_tpl_written(ctx, &succ_st, psl);
            mj_pea_mark_tpl_written(ctx, &succ_st, ssl);
            if (psl >= 0 && psl < 64 &&
                tc->call_op != _PyJIT_OP_obj_CellGet)
            {
                succ_st.fresh_tpls |= (1ULL << psl);
            }
            targets[0] = s0;
            ntargets = 1;
            allow_clone = 0;
        }
        else {
            return 0;
        }
    }
    else {
        return 0;
    }
    /* Cold entry requires folded const branch or cold pred; obey allow_clone. */
    int allow_cold = (rb->const_branch_succ >= 0 || b_cold);
    for (int si = 0; si < ntargets; si++) {
        int need_clone = 0;
        if (!mj_pea_can_enter(ctx, targets[si], rb->need_clone,
                              allow_cold, &need_clone)) {
            return 0;
        }
        if (!allow_clone && !rb->need_clone && need_clone) {
            return 0;
        }
        if (!mj_pea_add_blk(ctx, (uint32_t)targets[si], 0, target_st[si], need_clone)) {
            return 0;
        }
    }
    return 1;
}

static uint32_t
mj_pea_blk_live_end(const MJPeaBlk *rb, uint32_t nins)
{
    if (rb->close_k >= 0) {
        return (uint32_t)rb->close_k;
    }
    if (rb->retire_fixed_k >= 0) {
        return (uint32_t)rb->retire_fixed_k;
    }
    return nins;
}

/* Classify guard index `g` in `pb` relative to `rb`'s live PEA interval
 * [rb->start_k, live_end):
 *   1: used exclusively by trace.Guard instructions inside [start_k, live_end)
 *   0: never used by trace.Guard inside [start_k, live_end)
 *  -1: shared across the boundary (used both by a live trace.Guard and outside
 *      [start_k, live_end) or by a non-trace.Guard instruction). */
static int
mj_pea_classify_guard_usage(const MJMethod *m, JitBlockId pbid,
                            const MJPeaBlk *rb, uint16_t g)
{
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, pbid));
    uint32_t start_k = rb->start_k;
    uint32_t live_end = mj_pea_blk_live_end(rb, sp.n);
    int used_in_guard = 0;
    int used_other = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->snap != g) {
            continue;
        }
        if ((ins->op == _PyJIT_OP_core_Guard ||
             ins->op == _PyJIT_OP_own_DrainFence) &&
            k >= start_k && k < live_end)
        {
            used_in_guard = 1;
        }
        else {
            used_other = 1;
        }
    }
    if (used_in_guard && used_other) {
        return -1;
    }
    return used_in_guard ? 1 : 0;
}

static int
mj_pea_block_may_reenter_ex(const MJMethod *m, JitBlockId bid, int ignore_close)
{
    MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
    if (tk == MJ_TERM_CASES) {
        const MJTermCases *tc = _PyMethodCfg_TermCases(m, bid);
        const _PyJitOpInfo *cinfo = &_PyJit_Ops[tc->call_op];
        if (tc->drain_after ||
            (cinfo->effects & (_PyJIT_EFFECT_runs_python |
                               _PyJIT_EFFECT_polls |
                               _PyJIT_EFFECT_switches_frame)) != 0) {
            return 1;
        }
    }
    else if (tk != MJ_TERM_JUMP && tk != MJ_TERM_BRANCH) {
        return 1;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if ((info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame)) != 0) {
            return 1;
        }
        if (!ignore_close && ins->op == _PyJIT_OP_own_Close &&
            !mj_ins_close_is_nodrain(ins)) {
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_block_may_reenter(const MJMethod *m, JitBlockId bid)
{
    return mj_pea_block_may_reenter_ex(m, bid, 0);
}

static int
mj_pea_is_cloned_blk(const MJPeaCtx *ctx, uint32_t bid)
{
    for (int j = 0; j < ctx->nblks; j++) {
        if (ctx->blks[j].bid == bid) {
            return ctx->blks[j].need_clone != 0;
        }
    }
    return 0;
}

/* Choose a sound host block to receive a hoisted body gate for cloned block
 * `bid`. Preserves the existing ctx->gate_host_bid path for inlined-callee
 * return merges, and for MJ_PEA_KIND_TUPLE additionally allows hoisting to a
 * dominating gated block in the same loop (e.g. an `if/else` branch feeding
 * a shared `Unpack.Tuple` merge) when no intervening hot block can re-enter
 * Python or respecialize bytecode. */
static int32_t
mj_pea_find_clone_gate_host(const MJPeaCtx *ctx, uint32_t bid)
{
    const MJMethod *m = ctx->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (_PyMethodCfg_PyWord(m, jit_block_id((int32_t)bid)) < 0) {
        return -1;
    }
    if (ctx->gate_host_bid >= 0 &&
        (ctx->dt->loop_hdr == NULL ||
         ctx->dt->loop_hdr[bid] == ctx->dt->loop_hdr[ctx->gate_host_bid]))
    {
        int ok = 1;
        for (uint32_t pi = ctx->dt->pred_off[bid];
             pi < ctx->dt->pred_off[bid + 1]; pi++) {
            uint32_t p = ctx->dt->pred_edges[pi];
            if (p >= nb || _PyMethodCfg_IsCold(m, jit_block_id((int32_t)p))) continue;
            int found = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                if (ctx->blks[j].bid == p) { found = 1; break; }
            }
            if (found) continue;
            if (_PyMethodCfg_PyWord(m, jit_block_id((int32_t)p)) < 0 &&
                (mj_dom_dominates(ctx->dt, (uint32_t)ctx->gate_host_bid, p) ||
                 mj_pea_find_internal_gate_host(m, p) == ctx->gate_host_bid)) {
                continue;
            }
            ok = 0;
            break;
        }
        if (ok) {
            return ctx->gate_host_bid;
        }
    }

    if ((ctx->kind != MJ_PEA_KIND_TUPLE && ctx->kind != MJ_PEA_KIND_INST) ||
        ctx->dt->is_must_ext[bid] || ctx->dt->is_cold_rejoin[bid])
    {
        return -1;
    }
    int32_t cur = ctx->dt->idom[bid];
    int32_t blh = (ctx->dt->loop_hdr != NULL) ? ctx->dt->loop_hdr[bid] : -1;
    int32_t host = -1;
    while (cur >= 0 && (uint32_t)cur < nb) {
        JitBlockId cbid = jit_block_id(cur);
        int32_t clh = (ctx->dt->loop_hdr != NULL) ? ctx->dt->loop_hdr[cur] : -1;
        if (clh != blh &&
            !(ctx->entered_loop_hdr && cur == ctx->loop_hdr_bid)) {
            break;
        }
        if (!_PyMethodCfg_IsCold(m, cbid) &&
            _PyMethodCfg_HasBodyGate(m, cbid) &&
            _PyMethodCfg_PyWord(m, cbid) >= 0 &&
            (!mj_pea_is_cloned_blk(ctx, (uint32_t)cur) ||
             (ctx->entered_loop_hdr && cur == ctx->loop_hdr_bid)) &&
            !mj_pea_block_may_reenter(m, cbid))
        {
            host = cur;
            break;
        }
        int32_t next = ctx->dt->idom[cur];
        if (next == cur) {
            break;
        }
        cur = next;
    }
    if (host < 0) {
        return -1;
    }

    /* Backward BFS from all hot predecessors of `bid` up to `host`: verify
     * every intervening hot block is dominated by `host`, in the same loop,
     * has no cold rejoin, and cannot run Python / respecialize. */
    uint32_t q[64];
    int qh = 0, qt = 0;
    for (uint32_t pi = ctx->dt->pred_off[bid];
         pi < ctx->dt->pred_off[bid + 1]; pi++) {
        uint32_t p = ctx->dt->pred_edges[pi];
        if (p >= nb || _PyMethodCfg_IsCold(m, jit_block_id((int32_t)p)) ||
            p == (uint32_t)host) continue;
        int seen = 0;
        for (int j = 0; j < qt; j++) {
            if (q[j] == p) { seen = 1; break; }
        }
        if (!seen) {
            if (qt >= 64) return -1;
            q[qt++] = p;
        }
    }
    while (qh < qt) {
        uint32_t u = q[qh++];
        JitBlockId ubid = jit_block_id((int32_t)u);
        if (_PyMethodCfg_IsCold(m, ubid) ||
            !mj_dom_dominates(ctx->dt, (uint32_t)host, u) ||
            (ctx->dt->loop_hdr != NULL && ctx->dt->loop_hdr[u] != blh) ||
            ctx->dt->is_cold_rejoin[u] ||
            mj_pea_block_may_reenter_ex(
                m, ubid, ctx->entered_loop_hdr && mj_pea_is_cloned_blk(ctx, u))) {
            return -1;
        }
        for (uint32_t pi = ctx->dt->pred_off[u];
             pi < ctx->dt->pred_off[u + 1]; pi++) {
            uint32_t p = ctx->dt->pred_edges[pi];
            if (p >= nb || _PyMethodCfg_IsCold(m, jit_block_id((int32_t)p)) ||
                p == (uint32_t)host) continue;
            int seen = 0;
            for (int j = 0; j < qt; j++) {
                if (q[j] == p) { seen = 1; break; }
            }
            if (!seen) {
                if (qt >= 64) return -1;
                q[qt++] = p;
            }
        }
    }
    return host;
}

typedef struct {
    uint32_t nb;
    uint64_t *spill_in;
    uint8_t  *in_q;
    uint32_t *wq;
    uint32_t  wqh;
    uint32_t  wqt;
    uint32_t  qcount;
} MJPeaSpillCtx;

static inline void
mj_pea_spill_prop(MJPeaSpillCtx *sc, int32_t tgt, uint64_t bits)
{
    if (bits == 0 || tgt < 0 || (uint32_t)tgt >= sc->nb) {
        return;
    }
    uint32_t u = (uint32_t)tgt;
    uint64_t next = sc->spill_in[u] | bits;
    if (next != sc->spill_in[u]) {
        sc->spill_in[u] = next;
        if (!sc->in_q[u]) {
            sc->in_q[u] = 1;
            sc->wq[sc->wqt] = u;
            sc->wqt = (sc->wqt + 1u == sc->nb) ? 0u : sc->wqt + 1u;
            sc->qcount++;
        }
    }
}

static void
mj_pea_spill_prop_term_edges(MJPeaSpillCtx *sc, const MJMethod *m,
                             JitBlockId bid, uint64_t cur,
                             int32_t const_branch_succ)
{
    if (cur == 0) {
        return;
    }
    MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
    if (tk == MJ_TERM_BRANCH && const_branch_succ >= 0) {
        mj_pea_spill_prop(sc, const_branch_succ, cur);
    }
    else if (tk == MJ_TERM_CASES) {
        const MJTermCases *tc = _PyMethodCfg_TermCases(m, bid);
        for (int ci = 0; ci < tc->ncases; ci++) {
            uint64_t ecur = cur;
            int16_t ps = tc->payload_slot[ci];
            int16_t ss = tc->second_slot[ci];
            if (ps >= 0 && ps < 64) {
                ecur &= ~(1ULL << ps);
            }
            if (ss >= 0 && ss < 64) {
                ecur &= ~(1ULL << ss);
            }
            mj_pea_spill_prop(sc, _PyMethodCfg_Succ(m, bid, ci).v, ecur);
        }
    }
    else if (tk == MJ_TERM_ALLOC_INIT) {
        uint64_t ecur0 = cur;
        int16_t rs = _PyMethodCfg_TermAllocInit(m, bid)->result_slot;
        if (rs >= 0 && rs < 64) {
            ecur0 &= ~(1ULL << rs);
        }
        mj_pea_spill_prop(sc, _PyMethodCfg_Succ(m, bid, 0).v, ecur0);
        mj_pea_spill_prop(sc, _PyMethodCfg_Succ(m, bid, 1).v, cur);
    }
    else {
        MJSuccIter sit = mj_succ_iter_init(m, bid);
        int32_t sdst;
        while (mj_succ_next(&sit, &sdst)) {
            mj_pea_spill_prop(sc, sdst, cur);
        }
    }
    int32_t aux[MJ_AUX_COUNT];
    (void)_PyMethodCfg_AuxEdges(m, bid, aux);
    mj_pea_spill_prop(sc, aux[MJ_AUX_FAST_T2], cur);
    if (aux[MJ_AUX_RET1] >= 0) {
        const MJTermDispatch *td = _PyMethodCfg_TermDispatch(m, bid);
        uint64_t r1 = cur;
        if (td->ret_tpl0 >= 0 && td->ret_tpl0 < 64) {
            r1 &= ~(1ULL << td->ret_tpl0);
        }
        mj_pea_spill_prop(sc, aux[MJ_AUX_RET1], r1);
    }
    if (aux[MJ_AUX_RET2] >= 0 || aux[MJ_AUX_TAIL_T2] >= 0) {
        const MJTermDispatch *td = _PyMethodCfg_TermDispatch(m, bid);
        uint64_t r2 = cur;
        if (td->ret_tpl0 >= 0 && td->ret_tpl0 < 64) {
            r2 &= ~(1ULL << td->ret_tpl0);
        }
        if (td->ret_tpl1 >= 0 && td->ret_tpl1 < 64) {
            r2 &= ~(1ULL << td->ret_tpl1);
        }
        mj_pea_spill_prop(sc, aux[MJ_AUX_RET2], r2);
        mj_pea_spill_prop(sc, aux[MJ_AUX_TAIL_T2], r2);
    }
    mj_pea_spill_prop(sc, aux[MJ_AUX_LEAF_FB], cur);
    mj_pea_spill_prop(sc, aux[MJ_AUX_DIVERT], cur);
}

/* Exact forward reachability proof that no dropped dead-spill tpl_slot can
 * reach any TplLoad, fast_ret_slot*, or MJ_TERM_MATERIALIZE in any reachable
 * successor block (region, non-region, or cold) before overwrite. */
static int
mj_pea_verify_dead_spills(const MJPeaCtx *ctx)
{
    MJMethod *m = ctx->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    uint64_t *spill_in = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint64_t));
    uint8_t *in_q = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *wq = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (spill_in == NULL || in_q == NULL || wq == NULL) {
        return 0;
    }
    memset(spill_in, 0, (size_t)nb * sizeof(uint64_t));
    memset(in_q, 0, (size_t)nb);
    MJPeaSpillCtx sc = {
        .nb = nb, .spill_in = spill_in, .in_q = in_q, .wq = wq,
        .wqh = 0, .wqt = 0, .qcount = 0,
    };
    for (int i = 0; i < ctx->nblks; i++) {
        const MJPeaBlk *rb = &ctx->blks[i];
        if (rb->dead_spill_tpls == 0) {
            continue;
        }
        mj_pea_spill_prop_term_edges(&sc, m, jit_block_id((int32_t)rb->bid),
                                     rb->dead_spill_tpls,
                                     rb->const_branch_succ);
    }
    while (sc.qcount > 0) {
        uint32_t bi = wq[sc.wqh];
        sc.wqh = (sc.wqh + 1u == nb) ? 0u : sc.wqh + 1u;
        sc.qcount--;
        in_q[bi] = 0;

        JitBlockId bbid = jit_block_id((int32_t)bi);
        JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bbid));
        uint64_t cur = spill_in[bi];
        for (uint32_t k = 0; k < bsp.n && cur != 0; k++) {
            const _PyJitIns *ins = &bsp.ins[k];
            if (ins->snap != _PyJIT_NO_SNAP) {
                mj_pea_spill_prop(&sc,
                                  _PyMethodCfg_GuardTarget(m, bbid, ins->snap).v,
                                  cur);
            }
            if (ins->op == _PyJIT_OP_tpl_Load &&
                ins->imm >= 0 && ins->imm < 64 &&
                (cur & (1ULL << ins->imm))) {
                return 0;
            }
            if (ins->op == _PyJIT_OP_tpl_Store &&
                ins->imm >= 0 && ins->imm < 64) {
                cur &= ~(1ULL << ins->imm);
            }
        }
        if (cur == 0) {
            continue;
        }
        MJFastRetInfo fr = _PyMethodCfg_FastRet(m, bbid);
        if ((fr.kind >= 1 && fr.slot0 >= 0 &&
             fr.slot0 < 64 && (cur & (1ULL << fr.slot0))) ||
            (fr.kind >= 2 && fr.slot1 >= 0 &&
             fr.slot1 < 64 && (cur & (1ULL << fr.slot1)))) {
            return 0;
        }
        if (_PyMethodCfg_TermKind(m, bbid) == MJ_TERM_MATERIALIZE) {
            const MJMatDesc *md = _PyMethodCfg_TermMaterialize(m, bbid)->desc;
            if (md != NULL) {
                for (uint16_t ti = 0; ti < md->tpl_count; ti++) {
                    int s = (int)md->tpl_base + (int)ti;
                    if (s >= 0 && s < 64 && (cur & (1ULL << s))) {
                        return 0;
                    }
                }
                int extra_sl[MJ_MAT_MAX_POST_CLOSES + 1];
                int nextra = mj_mat_desc_extra_tpl_slots(
                    md, extra_sl, MJ_MAT_MAX_POST_CLOSES + 1);
                for (int ei = 0; ei < nextra; ei++) {
                    if (extra_sl[ei] >= 0 && extra_sl[ei] < 64 &&
                        (cur & (1ULL << extra_sl[ei])))
                    {
                        return 0;
                    }
                }
            }
        }
        int32_t cbs = -1;
        for (int i = 0; i < ctx->nblks; i++) {
            if (ctx->blks[i].bid == bi) {
                cbs = ctx->blks[i].const_branch_succ;
                break;
            }
        }
        mj_pea_spill_prop_term_edges(&sc, m, bbid, cur, cbs);
    }
    return 1;
}

static int
mj_pea_exit_tpl_target_ok(const MJMethod *m, const MJPeaCtx *ctx,
                          const MJPeaExit *ge)
{
    int ok_mat = (ge->exit_tgt >= 0 &&
                  _PyMethodCfg_TermKind(m, jit_block_id(ge->exit_tgt)) == MJ_TERM_MATERIALIZE);
    if (ok_mat == 0 && ge->exit_tgt >= 0) {
        int32_t mat_tgt = -1, mat_prefix = -1, oom_chain_tgt = -1;
        mj_pea_classify_exit_oom_tgt(m, ge->exit_tgt, &mat_tgt, &mat_prefix,
                                     &oom_chain_tgt);
        if (mat_tgt >= 0 || oom_chain_tgt >= 0) {
            ok_mat = 1;
        }
    }
    if (!ok_mat && ge->exit_tgt >= 0) {
        int32_t cur = ge->exit_tgt;
        int saw_load = 0;
        for (int hops = 0; hops < 4; hops++) {
            if (mj_raw_is_exit(cur)) {
                const MJExitAction *act = _PyMethodCfg_ExitAction(
                    m, mj_raw_to_exit(cur));
                if (act->kind == MJ_EXIT_INTERPRET && saw_load) {
                    ok_mat = 1;
                }
                break;
            }
            if (cur < 0 || (uint32_t)cur >= _PyMethodCfg_NumBlocks(m) ||
                !_PyMethodCfg_IsCold(m, jit_block_id(cur)))
            {
                break;
            }
            JitBlockId cbid = jit_block_id(cur);
            MJTermKind ctk = _PyMethodCfg_TermKind(m, cbid);
            if (ctk == MJ_TERM_EXIT_INTERPRET) {
                if (saw_load) {
                    ok_mat = 1;
                }
                break;
            }
            const _PyJitIR *cir = _PyMethodCfg_BlockIR(m, cbid);
            if (cir != NULL) {
                JitInsSpan csp = _PyJitIR_Span(cir);
                for (uint32_t k = 0; k < csp.n; k++) {
                    if (csp.ins[k].op == _PyJIT_OP_tpl_Load &&
                        csp.ins[k].imm == ge->loc_idx)
                    {
                        saw_load = 1;
                        break;
                    }
                }
            }
            if (ctk != MJ_TERM_JUMP) {
                break;
            }
            cur = _PyMethodCfg_SuccTarget(m, cbid, 0).raw;
        }
    }
    if (ok_mat) {
        return 1;
    }
    if (mj_raw_is_exit(ctx->err_bid)) {
        if (_PyMethodCfg_ExitAction(m, mj_raw_to_exit(ctx->err_bid))->kind == MJ_EXIT_RAISE) {
            return 1;
        }
    }
    else if (ctx->err_bid >= 0) {
        JitBlockId ebid = jit_block_id(ctx->err_bid);
        MJTermKind etk = _PyMethodCfg_TermKind(m, ebid);
        if (etk == MJ_TERM_EXIT_RAISE &&
            _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, ebid)) == 0) {
            return 1;
        }
        if (etk == MJ_TERM_MATERIALIZE) {
            const MJMatDesc *md = _PyMethodCfg_TermMaterialize(m, ebid)->desc;
            if (ge->loc_idx >= md->tpl_base &&
                ge->loc_idx < md->tpl_base + (int16_t)md->tpl_count) {
                return 1;
            }
        }
    }
    return 0;
}

/* Verify that predecessor `p` delivers live virtual-object state along every
 * active edge into non-cloned region block `bid` (rejecting post-retirement
 * terminators/guards, cloned predecessors, pre-start_k guards, materialization
 * exits, and aux edges). */
static int
mj_pea_verify_noncloned_pred(const MJPeaCtx *ctx, uint32_t bid, uint32_t p)
{
    const MJMethod *m = ctx->m;
    JitBlockId pbid = jit_block_id((int32_t)p);
    if (_PyMethodCfg_IsCold(m, pbid) && ctx->dt->is_cold_rejoin[bid]) {
        return 1;
    }
    int pj = -1;
    for (int j = 0; j < ctx->nblks; j++) {
        if (ctx->blks[j].bid == p) {
            pj = j;
            break;
        }
    }
    if (pj < 0 || ctx->blks[pj].need_clone) {
        return 0;
    }
    const MJPeaBlk *prb = &ctx->blks[pj];
    uint16_t png = _PyMethodCfg_NumGuards(m, pbid);
    for (uint16_t g = 0; g < png; g++) {
        if (_PyMethodCfg_GuardTarget(m, pbid, g).v != (int32_t)bid) continue;
        if (mj_pea_classify_guard_usage(m, pbid, prb, g) <= 0) {
            return 0;
        }
        for (int ei = 0; ei < ctx->nexits; ei++) {
            if (ctx->exits[ei].bid == p &&
                ctx->exits[ei].guard_idx == g) {
                return 0;
            }
        }
    }
    MJTermKind ptk = _PyMethodCfg_TermKind(m, pbid);
    MJSuccIter sit = mj_succ_iter_init(m, pbid);
    int32_t sdst;
    while (mj_succ_next(&sit, &sdst)) {
        if (sdst != (int32_t)bid) continue;
        if (ptk == MJ_TERM_BRANCH && prb->const_branch_succ >= 0 &&
            prb->const_branch_succ != (int32_t)bid) {
            continue;
        }
        if (prb->retired) {
            return 0;
        }
        uint16_t tg = (sit.idx == 0) ? MJ_PEA_TERM_EXIT0 : MJ_PEA_TERM_EXIT;
        for (int ei = 0; ei < ctx->nexits; ei++) {
            if (ctx->exits[ei].bid == p &&
                ctx->exits[ei].guard_idx == tg) {
                return 0;
            }
        }
    }
    int32_t aux[MJ_AUX_COUNT];
    (void)_PyMethodCfg_AuxEdges(m, pbid, aux);
    for (int ae = 0; ae < MJ_AUX_COUNT; ae++) {
        if (aux[ae] == (int32_t)bid) {
            return 0;
        }
    }
    return 1;
}

static int
mj_pea_code_word_in_try(PyCodeObject *code, uint32_t w)
{
    if (code == NULL || code->_co_ir == NULL) {
        return 0;
    }
    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(code);
    const unsigned char *cursor = semantic.exceptions;
    const unsigned char *end = cursor + semantic.exceptions_size;
    while (cursor < end) {
        _PyIRExceptionEntry e;
        if (_PyIR_ExceptionNext(&cursor, end, &e) < 0) {
            return 1;
        }
        if ((int)w < e.start) {
            break;
        }
        if ((int)w < e.end) {
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_mat_desc_in_try(const MJMethod *m, const MJMatDesc *md)
{
    if (md == NULL) {
        return 1;
    }
    if ((md->flags & MJ_MAT_F_CHAIN) != 0) {
        const MJMatChain *ch = (const MJMatChain *)(const void *)md->callee_exec;
        if (ch == NULL) {
            return 1;
        }
        if (mj_pea_code_word_in_try(m->code, ch->outer_call_w)) {
            return 1;
        }
        if (ch->outer_exec != NULL &&
            mj_pea_code_word_in_try(ch->outer_exec->code, ch->inner_call_w))
        {
            return 1;
        }
        if (ch->inner_exec != NULL &&
            mj_pea_code_word_in_try(ch->inner_exec->code, md->origin_cw))
        {
            return 1;
        }
        return 0;
    }
    if (mj_pea_code_word_in_try(m->code, md->call_w)) {
        return 1;
    }
    if (md->callee_exec != NULL &&
        mj_pea_code_word_in_try(md->callee_exec->code, md->origin_cw))
    {
        return 1;
    }
    return 0;
}

static int32_t
mj_pea_block_enclosing_py_word(const MJMethod *m, const MJDomTree *dt,
                               uint32_t bi)
{
    int32_t cur = (int32_t)bi;
    while (cur >= 0 && (uint32_t)cur < _PyMethodCfg_NumBlocks(m)) {
        int32_t pw = _PyMethodCfg_PyWord(m, jit_block_id(cur));
        if (pw >= 0) {
            return pw;
        }
        if (dt == NULL || (uint32_t)cur >= dt->nb) {
            break;
        }
        int32_t next = dt->idom[cur];
        if (next == cur) {
            break;
        }
        cur = next;
    }
    return -1;
}

static JitBlockId
mj_pea_exit_oom_mat_block(const MJMethod *m, int32_t mat_tgt,
                          int32_t oom_chain_tgt)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (mat_tgt >= 0 && (uint32_t)mat_tgt < nb &&
        _PyMethodCfg_TermKind(m, jit_block_id(mat_tgt)) == MJ_TERM_MATERIALIZE)
    {
        return jit_block_id(mat_tgt);
    }
    if (oom_chain_tgt >= 0) {
        int32_t cur = oom_chain_tgt;
        for (int hops = 0; hops < 4 && cur >= 0 && (uint32_t)cur < nb; hops++) {
            JitBlockId cbid = jit_block_id(cur);
            MJTermKind ctk = _PyMethodCfg_TermKind(m, cbid);
            if (ctk == MJ_TERM_MATERIALIZE) {
                return cbid;
            }
            if (ctk != MJ_TERM_JUMP) {
                break;
            }
            cur = _PyMethodCfg_Succ(m, cbid, 0).v;
        }
    }
    return JIT_BLOCK_NONE;
}

/* True if the MemoryError raised when a cold materialization stub fails to
 * allocate would be caught by an exception handler in `m->code` or in an
 * inlined callee frame materialized by the OOM exit. */
static int
mj_pea_oom_raise_in_try(const MJMethod *m, const MJPeaCtx *ctx, int32_t orig_tgt)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    const MJMatDesc *prod_md = mj_pea_prod_mat_desc(m, ctx);
    if (orig_tgt >= 0 && (uint32_t)orig_tgt < nb) {
        int32_t mat_tgt = -1, mat_prefix = -1, oom_chain_tgt = -1;
        mj_pea_classify_exit_oom_tgt(m, orig_tgt, &mat_tgt, &mat_prefix,
                                     &oom_chain_tgt);
        if (mat_tgt >= 0) {
            if (mj_pea_mat_desc_in_try(
                    m, _PyMethodCfg_TermMaterialize(m, jit_block_id(mat_tgt))->desc))
            {
                return 1;
            }
            if (prod_md != NULL && mj_pea_mat_desc_in_try(m, prod_md)) {
                return 1;
            }
            return 0;
        }
        if (oom_chain_tgt >= 0) {
            int32_t cur = oom_chain_tgt;
            for (int hops = 0; hops < 4 && cur >= 0 && (uint32_t)cur < nb; hops++) {
                JitBlockId cbid = jit_block_id(cur);
                MJTermKind ctk = _PyMethodCfg_TermKind(m, cbid);
                if (ctk == MJ_TERM_EXIT_RAISE) {
                    return mj_pea_code_word_in_try(
                        m->code, _PyMethodCfg_TermExitRaise(m, cbid)->word);
                }
                if (ctk == MJ_TERM_MATERIALIZE) {
                    if (mj_pea_mat_desc_in_try(
                            m, _PyMethodCfg_TermMaterialize(m, cbid)->desc))
                    {
                        return 1;
                    }
                    if (prod_md != NULL && mj_pea_mat_desc_in_try(m, prod_md)) {
                        return 1;
                    }
                    return 0;
                }
                if (ctk != MJ_TERM_JUMP) {
                    break;
                }
                cur = _PyMethodCfg_Succ(m, cbid, 0).v;
            }
        }
    }
    if (mj_raw_is_exit(ctx->err_bid)) {
        const MJExitAction *act = _PyMethodCfg_ExitAction(
            m, mj_raw_to_exit(ctx->err_bid));
        if (act->kind == MJ_EXIT_RAISE) {
            return mj_pea_code_word_in_try(m->code, act->word);
        }
    }
    else if (ctx->err_bid >= 0 && (uint32_t)ctx->err_bid < nb) {
        JitBlockId ebid = jit_block_id(ctx->err_bid);
        if (_PyMethodCfg_TermKind(m, ebid) == MJ_TERM_EXIT_RAISE) {
            return mj_pea_code_word_in_try(
                m->code, _PyMethodCfg_TermExitRaise(m, ebid)->word);
        }
    }
    return mj_pea_code_word_in_try(m->code, ctx->raise_word);
}

static int
mj_pea_is_vobj_local_slot(const MJPeaCtx *ctx, const MJPeaBlk *rb, int sl)
{
    if (ctx->init_loc_kind == MJ_PEA_LOC_FRAME && ctx->init_loc_idx == sl) {
        return 1;
    }
    if ((rb->in.loc_kind == MJ_PEA_LOC_FRAME && rb->in.loc_idx == sl) ||
        (rb->out.loc_kind == MJ_PEA_LOC_FRAME && rb->out.loc_idx == sl))
    {
        return 1;
    }
    for (int ai = 0; ai < MJ_PEA_MAX_ALIASES; ai++) {
        if (((rb->in.alias_live & (1u << ai)) &&
             rb->in.alias_kind[ai] == MJ_PEA_LOC_FRAME &&
             rb->in.alias_idx[ai] == sl) ||
            ((rb->out.alias_live & (1u << ai)) &&
             rb->out.alias_kind[ai] == MJ_PEA_LOC_FRAME &&
             rb->out.alias_idx[ai] == sl))
        {
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_is_vobj_tpl_slot(const MJPeaCtx *ctx, const MJPeaBlk *rb, int tsl)
{
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL && ctx->init_loc_idx == tsl) {
        return 1;
    }
    if ((rb->in.loc_kind == MJ_PEA_LOC_TPL && rb->in.loc_idx == tsl) ||
        (rb->out.loc_kind == MJ_PEA_LOC_TPL && rb->out.loc_idx == tsl))
    {
        return 1;
    }
    for (int ai = 0; ai < MJ_PEA_MAX_ALIASES; ai++) {
        if (((rb->in.alias_live & (1u << ai)) &&
             rb->in.alias_kind[ai] == MJ_PEA_LOC_TPL &&
             rb->in.alias_idx[ai] == tsl) ||
            ((rb->out.alias_live & (1u << ai)) &&
             rb->out.alias_kind[ai] == MJ_PEA_LOC_TPL &&
             rb->out.alias_idx[ai] == tsl))
        {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    const PyCodeObject *code;
    int slots_tpl_base;
    int nlocals;
    uint64_t outer_local_tpls;
} MJPeaCalleeLocals;

static int
mj_pea_init_callee_locals(const MJMatDesc *md, MJPeaCalleeLocals *out)
{
    memset(out, 0, sizeof(*out));
    out->slots_tpl_base = -1;
    if (md == NULL) {
        return 0;
    }
    if ((md->flags & MJ_MAT_F_CHAIN) != 0) {
        const MJMatChain *ch = (const MJMatChain *)(const void *)md->callee_exec;
        if (ch == NULL || ch->inner_exec == NULL || ch->inner_exec->code == NULL) {
            return 0;
        }
        out->code = ch->inner_exec->code;
        out->slots_tpl_base = (int)md->tpl_base + (int)ch->inner_vframe_off + 2;
        out->nlocals = out->code->co_nlocals;
        if (ch->outer_exec != NULL && ch->outer_exec->code != NULL) {
            int onl = ch->outer_exec->code->co_nlocals;
            int obase = (int)md->tpl_base + 2;
            for (int s = 0; s < onl; s++) {
                int tsl = obase + s;
                if (tsl >= 0 && tsl < 64) {
                    out->outer_local_tpls |= (1ULL << tsl);
                }
            }
        }
        return 1;
    }
    if (md->callee_exec == NULL || md->callee_exec->code == NULL) {
        return 0;
    }
    out->code = md->callee_exec->code;
    out->slots_tpl_base = (int)md->tpl_base + 2;
    out->nlocals = out->code->co_nlocals;
    return 1;
}

static uint32_t
mj_pea_blk_live_end_k(const MJPeaBlk *rb, uint32_t nins)
{
    if (!rb->retired) {
        return nins;
    }
    uint32_t end_k = nins;
    if (rb->close_k >= 0 && (uint32_t)rb->close_k < end_k) {
        end_k = (uint32_t)rb->close_k;
    }
    if (rb->retire_fixed_k >= 0 && (uint32_t)rb->retire_fixed_k < end_k) {
        end_k = (uint32_t)rb->retire_fixed_k;
    }
    if (rb->clr_store_k >= 0 && (uint32_t)rb->clr_store_k < end_k) {
        end_k = (uint32_t)rb->clr_store_k;
    }
    return end_k;
}

static void
mj_pea_scan_blk_local_stores(const MJPeaCtx *ctx, const MJPeaBlk *rb,
                             int is_init_blk, uint32_t stop_k, int nlocals,
                             const MJPeaCalleeLocals *cloc,
                             uint64_t *mask_io, uint8_t *hi_io,
                             uint64_t *tpl_mask_io)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(ctx->m, jit_block_id((int32_t)rb->bid));
    if (ir == NULL) {
        return;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t start_k = is_init_blk ? rb->start_k : 0;
    if (stop_k > sp.n) {
        stop_k = sp.n;
    }
    for (uint32_t k = start_k; k < stop_k; k++) {
        if (is_init_blk && (int32_t)k == ctx->pub_k) {
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, &sp.ins[k], &sl)) {
            if (sl < 0 || sl >= nlocals) {
                continue;
            }
            if (mj_pea_is_vobj_local_slot(ctx, rb, sl)) {
                continue;
            }
            if (sl >= 64) {
                *hi_io = 1;
            }
            else {
                *mask_io |= (1ULL << sl);
            }
            continue;
        }
        if (cloc != NULL && cloc->slots_tpl_base >= 0 &&
            sp.ins[k].op == _PyJIT_OP_tpl_Store)
        {
            int64_t tsl = sp.ins[k].imm;
            if (tsl < 0 || tsl >= 64) {
                continue;
            }
            int in_inner = (tsl >= cloc->slots_tpl_base &&
                            tsl < cloc->slots_tpl_base + cloc->nlocals);
            int in_outer = ((cloc->outer_local_tpls & (1ULL << tsl)) != 0);
            if (!in_inner && !in_outer) {
                continue;
            }
            if (mj_pea_is_vobj_tpl_slot(ctx, rb, (int)tsl)) {
                continue;
            }
            *tpl_mask_io |= (1ULL << tsl);
        }
    }
}

/* Compute bitmask of root local slots [0..min(nlocals,64)-1] (and, when the
 * producer is inside an inlined callee, callee virtual-frame local tpl_slots)
 * that may already be bound upon entering ctx->prod_bid. */
static uint64_t
mj_pea_compute_pre_bound_locals(MJPeaCtx *ctx, int nlocals,
                                const MJPeaCalleeLocals *cloc,
                                uint64_t *out_pre_tpl)
{
    MJMethod *m = ctx->m;
    const PyCodeObject *co = m->code;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    uint64_t pre = 0;
    uint64_t pre_tpl = (cloc != NULL) ? cloc->outer_local_tpls : 0;
    int nparams = co->co_argcount + co->co_kwonlyargcount +
                  ((co->co_flags & CO_VARARGS) != 0) +
                  ((co->co_flags & CO_VARKEYWORDS) != 0);
    for (int s = 0; s < nparams && s < nlocals && s < 64; s++) {
        pre |= (1ULL << s);
    }
    if (cloc != NULL && cloc->code != NULL && cloc->slots_tpl_base >= 0) {
        const PyCodeObject *cco = cloc->code;
        int cnparams = cco->co_argcount + cco->co_kwonlyargcount +
                       ((cco->co_flags & CO_VARARGS) != 0) +
                       ((cco->co_flags & CO_VARKEYWORDS) != 0);
        for (int s = 0; s < cnparams && s < cloc->nlocals; s++) {
            int tsl = cloc->slots_tpl_base + s;
            if (tsl >= 0 && tsl < 64) {
                pre_tpl |= (1ULL << tsl);
            }
        }
    }
    uint8_t *reach_prod = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *q = _PyJitZone_AllocRaw(&m->zone, (size_t)nb * sizeof(*q));
    if (reach_prod == NULL || q == NULL) {
        if (out_pre_tpl != NULL) {
            *out_pre_tpl = UINT64_MAX;
        }
        return UINT64_MAX;
    }
    uint32_t qh = 0, qt = 0;
    for (uint32_t pi = ctx->dt->pred_off[ctx->prod_bid];
         pi < ctx->dt->pred_off[ctx->prod_bid + 1]; pi++)
    {
        uint32_t p = ctx->dt->pred_edges[pi];
        if (p < nb && !reach_prod[p]) {
            reach_prod[p] = 1;
            q[qt++] = p;
        }
    }
    while (qh < qt) {
        uint32_t cur = q[qh++];
        for (uint32_t pi = ctx->dt->pred_off[cur];
             pi < ctx->dt->pred_off[cur + 1]; pi++)
        {
            uint32_t p = ctx->dt->pred_edges[pi];
            if (p < nb && !reach_prod[p]) {
                reach_prod[p] = 1;
                q[qt++] = p;
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach_prod[bi] && bi != ctx->prod_bid && bi != ctx->init_bid) {
            continue;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
        if (ir == NULL) {
            continue;
        }
        JitInsSpan sp = _PyJitIR_Span(ir);
        uint32_t lim = sp.n;
        if (bi == ctx->init_bid && !reach_prod[bi]) {
            lim = ctx->blks[0].start_k;
        }
        for (uint32_t k = 0; k < lim; k++) {
            if (bi == ctx->init_bid && (int32_t)k == ctx->pub_k) {
                continue;
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, &sp.ins[k], &sl) &&
                sl >= 0 && sl < nlocals && sl < 64)
            {
                pre |= (1ULL << sl);
            }
            if (cloc != NULL && cloc->slots_tpl_base >= 0 &&
                sp.ins[k].op == _PyJIT_OP_tpl_Store)
            {
                int64_t tsl = sp.ins[k].imm;
                if (tsl >= cloc->slots_tpl_base &&
                    tsl < cloc->slots_tpl_base + cloc->nlocals &&
                    tsl < 64)
                {
                    pre_tpl |= (1ULL << tsl);
                }
            }
        }
    }
    if (out_pre_tpl != NULL) {
        *out_pre_tpl = pre_tpl;
    }
    return pre;
}

/* Verify that deferred materialization OOM cannot expose a traceback frame
 * with an impossible f_locals state or a phantom inlined callee frame:
 * - Cross-frame OOM exits (a virtual object produced in an outer frame exiting
 *   inside a deeper materialized callee frame) reject deferred virtualization.
 * - Newly-bound locals (root frame slots for root exits, or callee virtual
 *   frame tpl_slots for same-frame callee exits) are recorded in
 *   ge->oom_clear_locals / ge->oom_clear_tpls so the cold OOM stub clears them
 *   before raising at the producer's allocation site.
 * - Overwriting an already-bound local rejects deferred virtualization. */
static int
mj_pea_mat_prefix_stores_local(const MJMethod *m, int32_t mat_prefix,
                               int nlocals, const MJPeaCalleeLocals *cloc)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (mat_prefix < 0 || (uint32_t)mat_prefix >= nb) {
        return 0;
    }
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, jit_block_id(mat_prefix));
    if (pir == NULL) {
        return 0;
    }
    JitInsSpan psp = _PyJitIR_Span(pir);
    for (uint32_t k = 0; k < psp.n; k++) {
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, &psp.ins[k], &sl) &&
            sl >= 0 && sl < nlocals)
        {
            return 1;
        }
        if (cloc != NULL && psp.ins[k].op == _PyJIT_OP_tpl_Store) {
            int64_t tsl = psp.ins[k].imm;
            if (tsl >= 0 && tsl < 64 &&
                ((tsl >= cloc->slots_tpl_base &&
                  tsl < cloc->slots_tpl_base + cloc->nlocals) ||
                 (cloc->outer_local_tpls & (1ULL << tsl)) != 0))
            {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_pea_oom_chain_reads_tpl(const MJMethod *m, int32_t oom_chain_tgt,
                           uint64_t tmask)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    int32_t cur = oom_chain_tgt;
    for (int hops = 0; hops < 4 && cur >= 0 && (uint32_t)cur < nb; hops++) {
        JitBlockId cbid = jit_block_id(cur);
        const _PyJitIR *oir = _PyMethodCfg_BlockIR(m, cbid);
        if (oir != NULL) {
            JitInsSpan osp = _PyJitIR_Span(oir);
            for (uint32_t k = 0; k < osp.n; k++) {
                if (osp.ins[k].op == _PyJIT_OP_tpl_Load &&
                    osp.ins[k].imm >= 0 && osp.ins[k].imm < 64 &&
                    (tmask & (1ULL << osp.ins[k].imm)) != 0)
                {
                    return 1;
                }
            }
        }
        if (_PyMethodCfg_TermKind(m, cbid) != MJ_TERM_JUMP) {
            break;
        }
        cur = _PyMethodCfg_Succ(m, cbid, 0).v;
    }
    return 0;
}

static int
mj_pea_oom_chain_reads_slot(const MJMethod *m, int32_t oom_chain_tgt,
                            uint64_t mask)
{
    const _PyJitIR *oir = _PyMethodCfg_BlockIR(m, jit_block_id(oom_chain_tgt));
    if (oir == NULL) {
        return 0;
    }
    JitInsSpan osp = _PyJitIR_Span(oir);
    for (uint32_t k = 0; k < osp.n; k++) {
        if (osp.ins[k].op == _PyJIT_OP_frame_LoadSlot &&
            osp.ins[k].imm >= 0 && osp.ins[k].imm < 64 &&
            (mask & (1ULL << osp.ins[k].imm)) != 0)
        {
            return 1;
        }
    }
    return 0;
}

/* Track SSA values and tpl_slots that hold freshly-allocated, unescaped
 * objects created after ctx->prod_bid (or stack-local core.Slot buffers).
 * Writes into such objects cannot leak caller-visible heap state on OOM. */
static void
mj_pea_track_fresh_ref(JitInsSpan sp, uint32_t k, uint64_t *fresh_tpls,
                       uint8_t *is_fresh)
{
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
    if (ins->op == _PyJIT_OP_core_Slot) {
        is_fresh[k] = 1;
        return;
    }
    if (ins->op == _PyJIT_OP_tpl_Load) {
        if (ins->imm >= 0 && ins->imm < 64 &&
            (*fresh_tpls & (1ULL << ins->imm)) != 0)
        {
            is_fresh[k] = 1;
        }
        return;
    }
    if (ins->op == _PyJIT_OP_tpl_Store) {
        if (ins->imm >= 0 && ins->imm < 64) {
            if (ins->nargs >= 1 && a[0] < k && is_fresh[a[0]]) {
                *fresh_tpls |= (1ULL << ins->imm);
            }
            else {
                *fresh_tpls &= ~(1ULL << ins->imm);
            }
        }
        return;
    }
    if (ins->nargs >= 1 && a[0] < k && is_fresh[a[0]]) {
        if (ins->op == _PyJIT_OP_val_AsObject ||
            ins->op == _PyJIT_OP_val_FromObject ||
            ins->op == _PyJIT_OP_own_Dup ||
            ins->op == _PyJIT_OP_obj_AddressAt ||
            ins->op == _PyJIT_OP_arith_Add)
        {
            is_fresh[k] = 1;
        }
        else if (ins->op == _PyJIT_OP_obj_LoadField &&
                 (ins->field == _PyJIT_FIELD_List_items ||
                  ins->field == _PyJIT_FIELD_Tuple_items ||
                  ins->field == _PyJIT_FIELD_InlineValues_values ||
                  ins->field == _PyJIT_FIELD_Dict_keys ||
                  ins->field == _PyJIT_FIELD_Dict_values))
        {
            is_fresh[k] = 1;
        }
    }
}

/* True if untagged instruction `sp.ins[k]` performs an externally visible
 * non-frame heap mutation (e.g. StoreAttr, SetItem, StoreGlobal, StoreDeref)
 * that would survive if a later deferred materialization raises MemoryError. */
static int
mj_pea_ins_is_ext_mut(const _PyJitIR *ir, JitInsSpan sp, uint32_t k,
                      const uint8_t *is_fresh)
{
    const _PyJitIns *ins = &sp.ins[k];
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_own_Close || op == _PyJIT_OP_tpl_Store) {
        return 0;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if ((info->effects & _PyJIT_EFFECT_writes) == 0 && !_PyJitOp_IsStore(op)) {
        return 0;
    }
    if (info->ns == _PyJIT_NS_FB ||
        op == _PyJIT_OP_frame_WriteHdr ||
        op == _PyJIT_OP_frame_InitHdr ||
        op == _PyJIT_OP_frame_SetOrigin ||
        op == _PyJIT_OP_frame_MarkDeparture ||
        op == _PyJIT_OP_frame_LeaveActivation ||
        op == _PyJIT_OP_thread_Write ||
        op == _PyJIT_OP_cache_Store ||
        op == _PyJIT_OP_obj_TupleTrack ||
        op == _PyJIT_OP_obj_BufferLeaseRelease)
    {
        return 0;
    }
    if (is_fresh != NULL && ins->nargs >= 1 &&
        (op == _PyJIT_OP_obj_StoreField ||
         op == _PyJIT_OP_obj_InitField ||
         _PyJitOp_IsRawMem(op) ||
         op == _PyJIT_OP_obj_AppendShapeSlot ||
         op == _PyJIT_OP_obj_MaybeAppendValuesSlot ||
         op == _PyJIT_OP_obj_ListPlaceItem))
    {
        _PyJitRef dst = _PyJitSpan_Operands(sp, ins)[0];
        if (dst < k && is_fresh[dst]) {
            return 0;
        }
    }
    return 1;
}

static int
mj_pea_mat_prefix_has_ext_mut(const MJMethod *m, int32_t mat_prefix)
{
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (mat_prefix < 0 || (uint32_t)mat_prefix >= nb) {
        return 0;
    }
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, jit_block_id(mat_prefix));
    if (pir == NULL) {
        return 0;
    }
    JitInsSpan psp = _PyJitIR_Span(pir);
    for (uint32_t k = 0; k < psp.n; k++) {
        if (mj_pea_ins_is_ext_mut(pir, psp, k, NULL)) {
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_verify_oom_exit(const MJPeaCtx *ctx, MJPeaExit *ge, int nlocals,
                       JitBlockId prod_mat_bid, const MJMatDesc *prod_md,
                       const MJPeaCalleeLocals *cloc,
                       uint64_t pre_bound, uint64_t pre_bound_tpl,
                       const uint64_t *loc_in, const uint8_t *hi_in,
                       const uint64_t *tpl_in, const uint8_t *ext_mut_in)
{
    const MJMethod *m = ctx->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    ge->oom_mode = MJ_PEA_OOM_ROOT;
    ge->oom_clear_locals = 0;
    ge->oom_clear_tpls = 0;
    ge->oom_zero_tpls = 0;
    if (ge->close_only) {
        return 1;
    }
    int bi = -1;
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].bid == ge->bid) {
            bi = i;
            break;
        }
    }
    if (bi < 0) {
        return 0;
    }
    const MJPeaBlk *rb = &ctx->blks[bi];
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)rb->bid));
    uint32_t stop_k = ir != NULL ? _PyJitIR_NIns(ir) : 0;
    if (ir != NULL && ge->guard_idx < MJ_PEA_TERM_EXIT0) {
        JitInsSpan sp = _PyJitIR_Span(ir);
        uint32_t last_k = UINT32_MAX;
        for (uint32_t k = 0; k < sp.n; k++) {
            if (sp.ins[k].snap == ge->guard_idx) {
                last_k = k;
            }
        }
        if (last_k != UINT32_MAX) {
            stop_k = last_k;
        }
    }
    if (ext_mut_in[bi] != 0 ||
        (rb->first_ext_mut_k >= 0 && (uint32_t)rb->first_ext_mut_k < stop_k))
    {
        return 0;
    }
    uint64_t mask = loc_in[bi];
    uint8_t hi = hi_in[bi];
    uint64_t tmask = tpl_in[bi];
    mj_pea_scan_blk_local_stores(ctx, rb, bi == 0, stop_k, nlocals, cloc,
                                 &mask, &hi, &tmask);
    int32_t orig_tgt = mj_pea_resolve_exit_orig_tgt(m, ge);
    int32_t mat_tgt = -1, mat_prefix = -1, oom_chain_tgt = -1;
    mj_pea_classify_exit_oom_tgt(m, orig_tgt, &mat_tgt, &mat_prefix,
                                 &oom_chain_tgt);
    if (mj_pea_mat_prefix_has_ext_mut(m, mat_prefix)) {
        return 0;
    }
    JitBlockId exit_mat_bid = mj_pea_exit_oom_mat_block(
        m, mat_tgt, oom_chain_tgt);
    const MJMatDesc *exit_md = jit_block_is_valid(exit_mat_bid)
        ? _PyMethodCfg_TermMaterialize(m, exit_mat_bid)->desc : NULL;
    uint32_t exit_bmask = jit_block_is_valid(exit_mat_bid)
        ? _PyMethodCfg_MatBorrowedParamMask(m, exit_mat_bid) : 0u;
    /* Distinguish a direct (or 1-jump) MJ_TERM_MATERIALIZE block (even if
     * MJ_MAT_F_RAISE is set) from an existing chained PEA cold-alloc stub. */
    int is_prior_pea_chain =
        (oom_chain_tgt >= 0 && orig_tgt >= 0 && (uint32_t)orig_tgt < nb &&
         _PyMethodCfg_TermKind(m, jit_block_id(orig_tgt)) == MJ_TERM_CASES);
    if (exit_md != NULL) {
        if (prod_md != NULL && mj_pea_same_mat_frame(prod_md, exit_md)) {
            /* Same live callee frame: clear newly-bound callee locals and
             * materialize the callee raising at prod_md->origin_cw. */
            if ((exit_md->flags & MJ_MAT_F_CHAIN) != 0) {
                const MJMatChain *ch =
                    (const MJMatChain *)(const void *)exit_md->callee_exec;
                if (ch == NULL || ch->has_pub || ch->npost_closes > 0) {
                    return 0;
                }
            }
            if (hi != 0 || mask != 0 || (tmask & pre_bound_tpl) != 0) {
                return 0;
            }
            if (mj_pea_mat_prefix_stores_local(m, mat_prefix, nlocals, cloc)) {
                return 0;
            }
            if (oom_chain_tgt >= 0) {
                if (tmask != 0 &&
                    mj_pea_oom_chain_reads_tpl(m, oom_chain_tgt, tmask))
                {
                    return 0;
                }
                ge->oom_zero_tpls = mj_pea_exit_vobj_tpl_mask(ge);
            }
            ge->oom_mode = MJ_PEA_OOM_MAT_SAME;
            ge->oom_clear_tpls = tmask;
            return 1;
        }
        if (is_prior_pea_chain) {
            /* Already-chained cross-frame callee OOM: decline cleanly. */
            return 0;
        }
        if (prod_md != NULL && mj_pea_chain_outer_matches(prod_md, exit_md)) {
            /* Producer is the outer frame of this 2-level chain (e.g.
             * nested Call.Init inside an inlined callee): discard the
             * inner callee's virtual frame, clear newly-bound outer locals,
             * and materialize only the outer callee raising at prod_md. */
            if (!jit_block_is_valid(prod_mat_bid) ||
                _PyMethodCfg_MatBorrowedParamMask(m, prod_mat_bid) != exit_bmask)
            {
                return 0;
            }
            if (hi != 0 || mask != 0 || (tmask & pre_bound_tpl) != 0) {
                return 0;
            }
            uint64_t inner_discard = 0;
            if (!mj_pea_mat_vframe_owned_tpls(
                    exit_md, exit_bmask, 0, ge, &inner_discard))
            {
                return 0;
            }
            ge->oom_mode = MJ_PEA_OOM_DISCARD_INNER;
            ge->oom_clear_tpls = tmask | inner_discard;
            return 1;
        }
        /* Cross-frame callee exit for a root (or returned-callee) object:
         * discard the callee's virtual frame(s), clear newly-bound root
         * locals, and raise directly in the root frame at ctx->raise_word
         * so no phantom callee frame appears on exc.__traceback__. */
        if (hi != 0 || (mask & pre_bound) != 0) {
            return 0;
        }
        uint64_t discard_tpls = 0;
        if (!mj_pea_mat_vframe_owned_tpls(
                exit_md, exit_bmask, 1, ge, &discard_tpls))
        {
            return 0;
        }
        ge->oom_mode = MJ_PEA_OOM_DISCARD_ROOT;
        ge->oom_clear_locals = mask;
        ge->oom_clear_tpls = discard_tpls;
        return 1;
    }
    if (hi != 0 || (mask & pre_bound) != 0) {
        return 0;
    }
    if (oom_chain_tgt >= 0) {
        ge->oom_zero_tpls = mj_pea_exit_vobj_tpl_mask(ge);
    }
    if (mask != 0) {
        /* An existing OOM chain prefix block may execute IR before raising;
         * decline only if it reads a local we would clear before it. */
        if (oom_chain_tgt >= 0 &&
            mj_pea_oom_chain_reads_slot(m, oom_chain_tgt, mask))
        {
            return 0;
        }
        ge->oom_clear_locals = mask;
    }
    return 1;
}

static int
mj_pea_verify_oom_locals(MJPeaCtx *ctx, int njw, int has_any_cg)
{
    const MJMethod *m = ctx->m;
    if (m->code == NULL) {
        return 1;
    }
    int nlocals = m->code->co_nlocals;
    JitBlockId prod_mat_bid = mj_pea_prod_mat_block(m, ctx);
    const MJMatDesc *prod_md = jit_block_is_valid(prod_mat_bid)
        ? _PyMethodCfg_TermMaterialize(m, prod_mat_bid)->desc : NULL;
    MJPeaCalleeLocals cloc;
    int has_cloc = mj_pea_init_callee_locals(prod_md, &cloc);
    const MJPeaCalleeLocals *cloc_p = has_cloc ? &cloc : NULL;
    uint64_t pre_bound_tpl = 0;
    uint64_t pre_bound = mj_pea_compute_pre_bound_locals(
        ctx, nlocals, cloc_p, &pre_bound_tpl);
    uint64_t loc_in[MJ_PEA_MAX_BLOCKS] = {0};
    uint64_t loc_out[MJ_PEA_MAX_BLOCKS] = {0};
    uint64_t tpl_in[MJ_PEA_MAX_BLOCKS] = {0};
    uint64_t tpl_out[MJ_PEA_MAX_BLOCKS] = {0};
    uint8_t hi_in[MJ_PEA_MAX_BLOCKS] = {0};
    uint8_t hi_out[MJ_PEA_MAX_BLOCKS] = {0};
    uint8_t ext_mut_in[MJ_PEA_MAX_BLOCKS] = {0};
    uint8_t ext_mut_out[MJ_PEA_MAX_BLOCKS] = {0};
    for (int iter = 0; iter < ctx->nblks + 1; iter++) {
        int changed = 0;
        for (int i = 0; i < ctx->nblks; i++) {
            const MJPeaBlk *rb = &ctx->blks[i];
            const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)rb->bid));
            uint32_t nins = ir != NULL ? _PyJitIR_NIns(ir) : 0;
            uint32_t end_k = mj_pea_blk_live_end_k(rb, nins);
            uint64_t mask = loc_in[i];
            uint8_t hi = hi_in[i];
            uint64_t tmask = tpl_in[i];
            uint8_t emut = ext_mut_in[i];
            if (rb->first_ext_mut_k >= 0 && (uint32_t)rb->first_ext_mut_k < end_k) {
                emut = 1;
            }
            mj_pea_scan_blk_local_stores(ctx, rb, i == 0, end_k, nlocals,
                                         cloc_p, &mask, &hi, &tmask);
            if (mask != loc_out[i] || hi != hi_out[i] ||
                tmask != tpl_out[i] || emut != ext_mut_out[i])
            {
                loc_out[i] = mask;
                hi_out[i] = hi;
                tpl_out[i] = tmask;
                ext_mut_out[i] = emut;
                changed = 1;
            }
            JitBlockId rbid = jit_block_id((int32_t)rb->bid);
            uint16_t ng = _PyMethodCfg_NumGuards(m, rbid);
            if (ir != NULL && ng > 0) {
                JitInsSpan sp = _PyJitIR_Span(ir);
                uint32_t g_start_k = (i == 0) ? rb->start_k : 0;
                for (uint16_t g = 0; g < ng; g++) {
                    int32_t gdst = _PyMethodCfg_GuardTargetEx(m, rbid, g).raw;
                    int gj = -1;
                    for (int j = 0; j < ctx->nblks; j++) {
                        if ((int32_t)ctx->blks[j].bid == gdst) {
                            gj = j;
                            break;
                        }
                    }
                    if (gj < 0) {
                        continue;
                    }
                    uint32_t g_last_k = UINT32_MAX;
                    for (uint32_t k = g_start_k; k < end_k && k < sp.n; k++) {
                        if (sp.ins[k].snap == g) {
                            g_last_k = k;
                        }
                    }
                    if (g_last_k == UINT32_MAX) {
                        continue;
                    }
                    uint64_t gmask = loc_in[i];
                    uint8_t ghi = hi_in[i];
                    uint64_t gtmask = tpl_in[i];
                    uint8_t gemut = ext_mut_in[i];
                    if (rb->first_ext_mut_k >= 0 &&
                        (uint32_t)rb->first_ext_mut_k < g_last_k)
                    {
                        gemut = 1;
                    }
                    mj_pea_scan_blk_local_stores(ctx, rb, i == 0, g_last_k,
                                                 nlocals, cloc_p,
                                                 &gmask, &ghi, &gtmask);
                    if ((loc_in[gj] | gmask) != loc_in[gj] ||
                        (hi_in[gj] | ghi) != hi_in[gj] ||
                        (tpl_in[gj] | gtmask) != tpl_in[gj] ||
                        (ext_mut_in[gj] | gemut) != ext_mut_in[gj])
                    {
                        loc_in[gj] |= gmask;
                        hi_in[gj] |= ghi;
                        tpl_in[gj] |= gtmask;
                        ext_mut_in[gj] |= gemut;
                        changed = 1;
                    }
                }
            }
            if (rb->retired) {
                continue;
            }
            MJSuccIter sit = mj_succ_iter_init(m, rbid);
            int32_t sdst;
            while (mj_succ_next(&sit, &sdst)) {
                if (rb->const_branch_succ >= 0 && sdst != rb->const_branch_succ) {
                    continue;
                }
                for (int j = 0; j < ctx->nblks; j++) {
                    if ((int32_t)ctx->blks[j].bid != sdst) {
                        continue;
                    }
                    if ((loc_in[j] | mask) != loc_in[j] ||
                        (hi_in[j] | hi) != hi_in[j] ||
                        (tpl_in[j] | tmask) != tpl_in[j] ||
                        (ext_mut_in[j] | emut) != ext_mut_in[j])
                    {
                        loc_in[j] |= mask;
                        hi_in[j] |= hi;
                        tpl_in[j] |= tmask;
                        ext_mut_in[j] |= emut;
                        changed = 1;
                    }
                    break;
                }
            }
        }
        if (!changed) {
            break;
        }
    }
    for (int ei = 0; ei < ctx->nexits; ei++) {
        if (!mj_pea_verify_oom_exit(ctx, &ctx->exits[ei], nlocals, prod_mat_bid,
                                    prod_md, cloc_p, pre_bound, pre_bound_tpl,
                                    loc_in, hi_in, tpl_in, ext_mut_in))
        {
            return 0;
        }
    }
    for (int i = 0; i < ctx->nblks; i++) {
        ctx->blks[i].oom_clear_locals = 0;
        if ((has_any_cg && ctx->blks[i].has_close_guard) ||
            (njw > 0 && ctx->blks[i].is_jump_warm_backedge))
        {
            if (hi_out[i] != 0 || (loc_out[i] & pre_bound) != 0 ||
                ext_mut_out[i] != 0)
            {
                return 0;
            }
            ctx->blks[i].oom_clear_locals = loc_out[i];
        }
    }
    return 1;
}

static int
mj_pea_verify_deferred_exits(MJPeaCtx *ctx, int njw, int has_any_cg)
{
    const MJMethod *m = ctx->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    uint32_t need = (uint32_t)ctx->n + (ctx->kind == MJ_PEA_KIND_LIST ? 2u : 1u);
    if (m->plan.max_tpl_slots + need > MJ_EBB_MAX_TPL) {
        return 0;
    }
    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaExit *ge = &ctx->exits[ei];
        if (ge->close_only) {
            continue;
        }
        if (ge->loc_kind == MJ_PEA_LOC_TPL &&
            !mj_pea_exit_tpl_target_ok(m, ctx, ge))
        {
            return 0;
        }
        /* Reject deferred materialization when a MemoryError on the cold
         * allocation stub would be caught by an active exception handler:
         * the OOM exit closes virtual fields while leaving any local slot
         * that held or was overwritten by the virtual object zeroed. */
        int32_t orig_tgt = mj_pea_resolve_exit_orig_tgt(m, ge);
        if (mj_pea_oom_raise_in_try(m, ctx, orig_tgt)) {
            return 0;
        }
        int32_t gpw = mj_pea_block_enclosing_py_word(m, ctx->dt, ge->bid);
        if (gpw >= 0 && mj_pea_code_word_in_try(m->code, (uint32_t)gpw)) {
            return 0;
        }
        if (mj_raw_is_exit(orig_tgt)) {
            const MJExitAction *act = _PyMethodCfg_ExitAction(m, mj_raw_to_exit(orig_tgt));
            if ((act->kind == MJ_EXIT_INTERPRET || act->kind == MJ_EXIT_MISS) &&
                mj_pea_code_word_in_try(m->code, act->word))
            {
                return 0;
            }
        }
        else if (orig_tgt >= 0 && (uint32_t)orig_tgt < nb) {
            JitBlockId obid = jit_block_id(orig_tgt);
            MJTermKind otk = _PyMethodCfg_TermKind(m, obid);
            if ((otk == MJ_TERM_EXIT_INTERPRET || otk == MJ_TERM_EXIT_MISS) &&
                mj_pea_code_word_in_try(
                    m->code, _PyMethodCfg_TermExit(m, obid)->word))
            {
                return 0;
            }
        }
    }
    if (has_any_cg || njw > 0) {
        if (mj_pea_oom_raise_in_try(m, ctx, -1)) {
            return 0;
        }
        for (int i = 0; i < ctx->nblks; i++) {
            if (ctx->blks[i].is_jump_warm_backedge &&
                mj_pea_code_word_in_try(m->code, ctx->blks[i].jw_word))
            {
                return 0;
            }
            if (ctx->blks[i].has_close_guard) {
                int32_t bpw = mj_pea_block_enclosing_py_word(
                    m, ctx->dt, ctx->blks[i].bid);
                if (bpw >= 0 &&
                    mj_pea_code_word_in_try(m->code, (uint32_t)bpw))
                {
                    return 0;
                }
            }
        }
    }
    return mj_pea_verify_oom_locals(ctx, njw, has_any_cg);
}

static int
mj_pea_verify_region(MJPeaCtx *ctx)
{
    const MJMethod *m = ctx->m;
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (ctx->nclones > 0) {
        for (int j = 0; j < ctx->nblks; j++) {
            const MJPeaBlk *rb = &ctx->blks[j];
            JitBlockId pbid = jit_block_id((int32_t)rb->bid);
            uint16_t png = _PyMethodCfg_NumGuards(m, pbid);
            for (int i = 0; i < ctx->nblks; i++) {
                if (!ctx->blks[i].need_clone) continue;
                int32_t target_bid = (int32_t)ctx->blks[i].bid;
                for (uint16_t g = 0; g < png; g++) {
                    if (_PyMethodCfg_GuardTarget(m, pbid, g).v != target_bid) continue;
                    if (mj_pea_classify_guard_usage(m, pbid, rb, g) < 0) {
                        return 0;
                    }
                }
            }
        }
    }
    int used_idom_host = 0;
    int njw = 0;
    if (ctx->entered_loop_hdr) {
        if (ctx->kind != MJ_PEA_KIND_INST || ctx->loop_hdr_bid < 0 ||
            ctx->loop_local_slot < 0 ||
            !mj_pea_inst_init_overwrites_cleanly(ctx, ctx->loop_local_slot)) {
            return 0;
        }
        /* Every hot block along the loop-header PEA region must be free of
         * Python reentry so original loop_hdr_bid's body gate remains valid
         * across subsequent iterations in the cloned loop cycle. */
        for (int i = 0; i < ctx->nblks; i++) {
            JitBlockId rbid = jit_block_id((int32_t)ctx->blks[i].bid);
            if (ctx->blks[i].is_jump_warm_backedge) {
                njw++;
                continue;
            }
            if (ctx->blks[i].is_loop_retire) {
                /* prod_bid is MJ_TERM_ALLOC_INIT before rewrite; check IR only. */
                JitInsSpan psp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, rbid));
                for (uint32_t k = 0; k < psp.n; k++) {
                    const _PyJitIns *ins = &psp.ins[k];
                    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                    if ((info->effects & (_PyJIT_EFFECT_runs_python |
                                          _PyJIT_EFFECT_polls |
                                          _PyJIT_EFFECT_switches_frame)) != 0 ||
                        (ins->op == _PyJIT_OP_own_Close &&
                         !mj_ins_close_is_nodrain(ins))) {
                        return 0;
                    }
                }
                continue;
            }
            if (mj_pea_block_may_reenter_ex(m, rbid, 1)) {
                return 0;
            }
        }
        if (ctx->nexits + njw > MJ_PEA_MAX_EXITS) {
            return 0;
        }
    }
    for (int i = 1; i < ctx->nblks; i++) {
        uint32_t bid = ctx->blks[i].bid;
        if (ctx->blks[i].need_clone) {
            if (!_PyMethodCfg_HasBodyGate(m, jit_block_id((int32_t)bid))) continue;
            if (ctx->entered_loop_hdr) {
                int reach = ((int32_t)bid == ctx->loop_hdr_bid ||
                             bid == ctx->prod_bid)
                    ? 0
                    : mj_pea_hot_reaches_avoid(ctx->m, (uint32_t)ctx->loop_hdr_bid,
                                               ctx->prod_bid, (int32_t)bid);
                if (reach < 0) {
                    return 0;
                }
                if (reach == 0) {
                    /* Original block is on every hot path from loop_hdr_bid to
                     * prod_bid and executes on iteration 0 with its body gate
                     * intact; keep original's gate in place. */
                    ctx->blks[i].clone_gate_host = (int32_t)bid;
                    continue;
                }
                if (mj_pea_loop_exit_host_ok(ctx, bid,
                                             (uint32_t)ctx->loop_hdr_bid)) {
                    ctx->blks[i].clone_gate_host = ctx->loop_hdr_bid;
                    continue;
                }
            }
            int32_t host = mj_pea_find_clone_gate_host(ctx, bid);
            if (host < 0) {
                return 0;
            }
            if (host != ctx->gate_host_bid) {
                used_idom_host = 1;
            }
            ctx->blks[i].clone_gate_host = host;
            continue;
        }
        if (ctx->dt->is_cold_rejoin[bid] &&
            !mj_pea_cold_rejoin_is_dead(ctx, bid)) {
            return 0;
        }
        for (uint32_t pi = ctx->dt->pred_off[bid];
             pi < ctx->dt->pred_off[bid + 1]; pi++) {
            if (!mj_pea_verify_noncloned_pred(ctx, bid,
                                              ctx->dt->pred_edges[pi])) {
                return 0;
            }
        }
    }
    /* If any cloned gated block used an idom host above ctx->gate_host_bid
     * (e.g. a merge block with an external hot predecessor), ensure every
     * downstream cloned gated block whose original copy is reachable from
     * outside ctx->gate_host_bid ALSO hoists to a dominating idom host rather
     * than ctx->gate_host_bid (which does not dominate the external arm). */
    if (used_idom_host) {
        for (int i = 1; i < ctx->nblks; i++) {
            uint32_t bid = ctx->blks[i].bid;
            if (!ctx->blks[i].need_clone ||
                !_PyMethodCfg_HasBodyGate(m, jit_block_id((int32_t)bid))) {
                continue;
            }
            int32_t cur_host = ctx->blks[i].clone_gate_host;
            if (cur_host >= 0 &&
                !mj_dom_dominates(ctx->dt, (uint32_t)cur_host, bid))
            {
                /* Force idom-based host lookup by temporarily checking idom. */
                int32_t saved_gate_host = ctx->gate_host_bid;
                ctx->gate_host_bid = -1;
                int32_t idom_host = mj_pea_find_clone_gate_host(ctx, bid);
                ctx->gate_host_bid = saved_gate_host;
                if (idom_host < 0) {
                    return 0;
                }
                ctx->blks[i].clone_gate_host = idom_host;
            }
        }
    }
    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaExit *ge = &ctx->exits[ei];
        if (ge->close_only || ge->exit_tgt == -1) continue;
        if (!mj_pea_cold_tgt_exits_ctx(m, ge->exit_tgt, ctx, 1)) {
            return 0;
        }
    }
    if (ctx->dead_spill_tpls != 0 && !mj_pea_verify_dead_spills(ctx)) {
        return 0;
    }
    int has_any_cg = 0;
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].has_close_guard) {
            has_any_cg = 1;
            break;
        }
    }
    if ((ctx->nexits > 0 || njw > 0 || has_any_cg) &&
        !mj_pea_verify_deferred_exits(ctx, njw, has_any_cg))
    {
        return 0;
    }
    if (ctx->kind != MJ_PEA_KIND_INST && ctx->init_loc_kind == MJ_PEA_LOC_TPL) {
        int16_t vt = ctx->init_loc_idx;
        for (uint32_t bi = 0; bi < nb; bi++) {
            JitBlockId bbid = jit_block_id((int32_t)bi);
            if (!ctx->dt->reach[bi] || bi == ctx->prod_bid ||
                mj_pea_is_extra_excl(ctx, (int32_t)bi) ||
                _PyMethodCfg_IsCold(m, bbid)) {
                continue;
            }
            int in_reg = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                if (ctx->blks[j].bid == bi) { in_reg = 1; break; }
            }
            if (in_reg) continue;
            JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bbid));
            int overwritten = 0;
            for (uint32_t k = 0; k < bsp.n; k++) {
                if (bsp.ins[k].op == _PyJIT_OP_tpl_Store &&
                    bsp.ins[k].imm == vt) {
                    overwritten = 1;
                    break;
                }
                if (bsp.ins[k].op == _PyJIT_OP_tpl_Load &&
                    bsp.ins[k].imm == vt) {
                    return 0;
                }
            }
            if (!overwritten) {
                MJFastRetInfo fr = _PyMethodCfg_FastRet(m, bbid);
                if ((fr.kind >= 1 && fr.slot0 == vt) ||
                    (fr.kind >= 2 && fr.slot1 == vt)) {
                    return 0;
                }
                if (_PyMethodCfg_TermKind(m, bbid) == MJ_TERM_MATERIALIZE) {
                    const MJMatDesc *md = _PyMethodCfg_TermMaterialize(m, bbid)->desc;
                    if (md != NULL &&
                        ((vt >= md->tpl_base &&
                          vt < md->tpl_base + (int16_t)md->tpl_count) ||
                         mj_mat_desc_has_extra_tpl_slot(md, vt))) {
                        return 0;
                    }
                }
            }
        }
    }
    return 1;
}

static int
mj_pea_apply_clone(MJPeaCtx *ctx)
{
    if (ctx->nclones == 0) return 0;
    MJMethod *m = ctx->m;
    uint32_t orig_bids[MJ_PEA_MAX_BLOCKS];
    int32_t clone_bids[MJ_PEA_MAX_BLOCKS];
    for (int i = 0; i < ctx->nblks; i++) {
        orig_bids[i] = ctx->blks[i].bid;
        clone_bids[i] = -1;
        if (!ctx->blks[i].need_clone) continue;
        int32_t cb = mj_pea_clone_block(m, orig_bids[i]);
        if (cb < 0) return -1;
        JitBlockId obid = jit_block_id((int32_t)orig_bids[i]);
        if (_PyMethodCfg_HasBodyGate(m, obid) &&
            ctx->blks[i].clone_gate_host != (int32_t)orig_bids[i]) {
            int32_t opw = _PyMethodCfg_PyWord(m, obid);
            int32_t host = ctx->blks[i].clone_gate_host >= 0
                ? ctx->blks[i].clone_gate_host : ctx->gate_host_bid;
            assert(opw >= 0 && host >= 0);
            _PyMethodJit_HoistBodyGate(m, orig_bids[i], host);
            /* Disallow external entry into the uncloned original block (and
             * any DomOpt cold entry adapter targeting its word) so returning
             * from a cold call/interpreter can never bypass the hoisted gate
             * on host. */
            (void)_PyMethodCfg_MarkNoExtEntry(m, obid);
            int32_t eb = m->winfo[opw].entry_block;
            if (eb >= 0) {
                (void)_PyMethodCfg_MarkNoExtEntry(m, jit_block_id(eb));
            }
        }
        clone_bids[i] = cb;
        if (ctx->blks[i].is_jump_warm_backedge) {
            ctx->blks[i].jw_orig_bid = (int32_t)orig_bids[i];
        }
        ctx->blks[i].bid = (uint32_t)cb;
    }
    for (int j = 0; j < ctx->nblks; j++) {
        MJPeaBlk *rb = &ctx->blks[j];
        JitBlockId pbid = jit_block_id((int32_t)rb->bid);
        for (int i = 0; i < ctx->nblks; i++) {
            if (clone_bids[i] < 0) continue;
            if (!rb->retired) {
                MJSuccIter sit = mj_succ_iter_init(m, pbid);
                int32_t sdst;
                while (mj_succ_next(&sit, &sdst)) {
                    if (sdst == (int32_t)orig_bids[i]) {
                        _PyMethodCfg_SetSucc(m, pbid, sit.idx,
                                             jit_block_id(clone_bids[i]));
                    }
                }
            }
            uint16_t png = _PyMethodCfg_NumGuards(m, pbid);
            for (uint16_t g = 0; g < png; g++) {
                if (_PyMethodCfg_GuardTarget(m, pbid, g).v == (int32_t)orig_bids[i] &&
                    mj_pea_classify_guard_usage(m, pbid, rb, g) > 0) {
                    _PyMethodCfg_SetGuardTarget(m, pbid, g,
                                                jit_block_id(clone_bids[i]));
                }
            }
            if (!rb->retired &&
                rb->const_branch_succ == (int32_t)orig_bids[i]) {
                rb->const_branch_succ = clone_bids[i];
            }
        }
    }
    for (int ei = 0; ei < ctx->nexits; ei++) {
        for (int i = 0; i < ctx->nblks; i++) {
            if (clone_bids[i] >= 0 && ctx->exits[ei].bid == orig_bids[i]) {
                ctx->exits[ei].bid = (uint32_t)clone_bids[i];
                break;
            }
        }
    }
    /* Cloned original blocks whose hot predecessors were all redirected to
     * clones (and that cannot be externally entered) are now cold-only.
     * Marking them cold prevents subsequent PEA rounds from mistaking dead
     * cold-rejoin copies for hot predecessors / must-ext entries. */
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 0; i < ctx->nblks; i++) {
            if (clone_bids[i] < 0) continue;
            uint32_t obid = orig_bids[i];
            JitBlockId oid = jit_block_id((int32_t)obid);
            if (_PyMethodCfg_IsCold(m, oid) ||
                _PyMethodCfg_HasBodyGate(m, oid) ||
                (_PyMethodCfg_PyWord(m, oid) >= 0 &&
                 !_PyMethodCfg_NoExtEntry(m, oid))) {
                continue;
            }
            int has_hot_pred = 0;
            for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m) && !has_hot_pred; bi++) {
                JitBlockId pbid = jit_block_id((int32_t)bi);
                if (_PyMethodCfg_IsCold(m, pbid) || bi == obid) continue;
                if (mj_block_targets(m, pbid, (int32_t)obid, MJ_EDGE_ALL)) {
                    has_hot_pred = 1;
                }
            }
            if (!has_hot_pred) {
                _PyMethodCfg_SetCold(m, oid, 1);
                changed = 1;
            }
        }
    }
    return 0;
}

/* ---- Unified Instruction Stepping (Common + Per-Kind Object Rules) ---- */

static inline int
mj_pea_ref_is_unc(const MJPeaStep *st, uint32_t limit, _PyJitRef r)
{
    if (r >= limit) {
        return 0;
    }
    if (st->ref_unc[r] || st->tag[r] == MJ_PEA_TAG_CONST_WORD0) {
        return 1;
    }
    return _PyMethodOpt_InsResultIsUncounted(&st->sp.ins[r]);
}

static inline void
mj_pea_apply_guard_unc(MJPeaStep *st, uint32_t k, _PyJitRef cond)
{
    if (cond >= k) {
        return;
    }
    const _PyJitIR *ir = st->ir;
    JitInsSpan sp = st->sp;
    const _PyJitIns *ci = &sp.ins[cond];
    const _PyJitOpInfo *cinfo = &_PyJit_Ops[ci->op];
    if (cinfo->ntests == 0) {
        return;
    }
    const _PyJitRef *ca = _PyJitSpan_Operands(sp, ci);
    for (int ti = 0; ti < cinfo->ntests; ti++) {
        uint8_t ai = cinfo->tests[ti].arg;
        uint8_t tf = cinfo->tests[ti].fact;
        if (ai >= ci->nargs ||
            (_PyJit_Facts[tf].implies & _PyJIT_FACTS_UNCOUNTED) == 0)
        {
            continue;
        }
        _PyJitRef v = ca[ai];
        if (v >= cond) {
            continue;
        }
        st->ref_unc[v] = 1;
        int lidx = -1;
        int lsl = -1;
        if (mj_pea_decode_load(st->tag[v], &lidx) &&
            lidx < MJ_PEA_MAX_ATTRS &&
            st->load_gen[v] == st->elem_gen[lidx])
        {
            st->bs.unc_elems |= (uint8_t)(1u << lidx);
        }
        else if (mj_is_cur_frame_slot_load(ir, &sp.ins[v], &lsl) &&
                 lsl >= 0 && lsl < MJ_DOM_MAX_SLOTS &&
                 st->load_gen[v] == st->slot_gen[lsl])
        {
            st->bs.unc_slot_mask |= (1ULL << lsl);
        }
    }
}

/* Return: 1 handled, 0 not handled (fall through), -1 reject candidate. */
static int
mj_pea_step_frame_store(MJPeaStep *st, uint32_t k, int sl, _PyJitRef vr)
{
    MJPeaCtx *ctx = st->ctx;
    if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS) {
        st->slot_gen[sl]++;
    }
    uint8_t vtg = (vr < k) ? st->tag[vr] : MJ_PEA_TAG_NONE;
    if (mj_pea_is_obj_tag(vtg)) {
        if (vtg != MJ_PEA_TAG_WORD || st->retired || sl >= MJ_DOM_MAX_SLOTS) {
            return -1;
        }
        st->bs.unc_slot_mask &= ~(1ULL << sl);
        int8_t src = st->word_src[vr];
        if (src == -2) {
            int ai;
            if (st->dup_used[vr] || st->bs.pending_dups == 0 ||
                (ai = mj_pea_alloc_alias(&st->bs, MJ_PEA_LOC_FRAME,
                                         (int16_t)sl, 1)) < 0) {
                return -1;
            }
            st->alias_gen[ai]++;
            st->word_src[vr] = (int8_t)ai;
            st->word_gen[vr] = st->alias_gen[ai];
            st->bs.pending_dups--;
            st->sole_dup_ref = -1;
            st->bs.cslot_mask &= ~(1ULL << sl);
            return 1;
        }
        if (src >= 0 && !mj_pea_alias_ref_is_live(st, src, st->word_gen[vr])) {
            int ai;
            if (st->dup_used[vr] ||
                !mj_pea_consume_detached(st, src, st->word_gen[vr]) ||
                (ai = mj_pea_alloc_alias(&st->bs, MJ_PEA_LOC_FRAME,
                                         (int16_t)sl, 1)) < 0) {
                return -1;
            }
            st->alias_gen[ai]++;
            st->word_src[vr] = (int8_t)ai;
            st->word_gen[vr] = st->alias_gen[ai];
            st->bs.cslot_mask &= ~(1ULL << sl);
            return 1;
        }
        if (src != -1 ||
            mj_pea_find_alias(&st->bs, MJ_PEA_LOC_FRAME, (int16_t)sl) >= 0) {
            return -1;
        }
        if (ctx->kind == MJ_PEA_KIND_TUPLE) {
            if (!st->bs.cleared) {
                if (st->bs.loc_kind != MJ_PEA_LOC_TPL ||
                    (ctx->moved_from_tpl_used && st->record_exits &&
                     st->rb->move_store_k != (int32_t)k)) {
                    return -1;
                }
                if (st->record_exits) {
                    ctx->moved_from_tpl = st->bs.loc_idx;
                    ctx->moved_from_tpl_used = 1;
                }
                st->rb->move_store_k = (int32_t)k;
                st->bs.moved_tpl_dead = 0;
            }
            else if (st->bs.loc_kind != MJ_PEA_LOC_FRAME &&
                     !st->primary_in_ssa) {
                return -1;
            }
        }
        else if (!st->bs.cleared &&
                 !(ctx->kind == MJ_PEA_KIND_INST &&
                   st->bs.loc_kind == MJ_PEA_LOC_TPL)) {
            return -1;
        }
        st->bs.loc_kind = MJ_PEA_LOC_FRAME;
        st->bs.loc_idx = (int16_t)sl;
        st->bs.cleared = 0;
        st->primary_in_ssa = 0;
        st->bs.cslot_mask &= ~(1ULL << sl);
        if (ctx->kind == MJ_PEA_KIND_INST && st->rb->bid == ctx->init_bid &&
            sl >= 0 && sl < ctx->nfixed && st->rb->init_overwrite_k < 0) {
            st->rb->init_overwrite_k = (int32_t)k;
            st->rb->init_overwrite_slot = (int16_t)sl;
        }
        return 1;
    }
    if (!st->retired) {
        int ai = mj_pea_find_alias(&st->bs, MJ_PEA_LOC_FRAME, (int16_t)sl);
        if (ai >= 0) {
            uint16_t old_gen = st->alias_gen[ai];
            st->bs.alias_live &= (uint8_t)~(1u << ai);
            st->alias_gen[ai]++;
            if (st->bs.alias_owned & (1u << ai)) {
                st->bs.alias_owned &= (uint8_t)~(1u << ai);
                if (!mj_pea_push_detached(st, (int8_t)ai, old_gen)) {
                    return -1;
                }
            }
        }
    }
    if (!st->retired && !st->bs.cleared &&
        st->bs.loc_kind == MJ_PEA_LOC_FRAME && sl == st->bs.loc_idx) {
        if (vr < k && st->is_const[vr] && st->cval[vr] == 0) {
            if (st->rb->clr_store_k >= 0 && st->rb->clr_store_k != (int32_t)k) {
                return -1;
            }
            st->rb->clr_store_k = (int32_t)k;
            st->bs.cleared = 1;
        }
        else if (ctx->kind == MJ_PEA_KIND_TUPLE ||
                 ctx->kind == MJ_PEA_KIND_INST) {
            st->bs.cleared = 1;
        }
        else {
            return -1;
        }
    }
    if (ctx->kind != MJ_PEA_KIND_INST && sl >= 0 && sl < MJ_DOM_MAX_SLOTS) {
        if (vr < k && st->is_const[vr]) {
            st->bs.cslot_mask |= (1ULL << sl);
            st->bs.cslot_val[sl] = st->cval[vr];
        }
        else {
            st->bs.cslot_mask &= ~(1ULL << sl);
        }
    }
    if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS) {
        if (mj_pea_ref_is_unc(st, k, vr)) {
            st->bs.unc_slot_mask |= (1ULL << sl);
        }
        else {
            st->bs.unc_slot_mask &= ~(1ULL << sl);
        }
    }
    return 1;
}

static int
mj_pea_step_tpl_store(MJPeaStep *st, uint32_t k, int64_t imm, _PyJitRef vr)
{
    JitInsSpan sp = st->sp;
    MJPeaCtx *ctx = st->ctx;
    if (vr < k && st->tag[vr] == MJ_PEA_TAG_OBJ) {
        if (st->retired ||
            (st->bs.loc_kind == MJ_PEA_LOC_TPL && !st->bs.cleared &&
             imm == st->bs.loc_idx) ||
            mj_pea_find_any_tpl_alias(&st->bs, (int16_t)imm) >= 0) {
            return -1;
        }
        if (imm >= 0 && imm < MJ_PEA_MAX_CTPL) {
            st->bs.ctpl_mask &= ~(1u << imm);
        }
        int dead_spill = (imm >= 0 && imm < 64);
        int overwritten_local = 0;
        for (uint32_t j = k + 1; dead_spill && j < sp.n; j++) {
            const _PyJitIns *ji = &sp.ins[j];
            if (ji->snap != _PyJIT_NO_SNAP ||
                (ji->op == _PyJIT_OP_tpl_Load && ji->imm == imm)) {
                dead_spill = 0;
                break;
            }
            if (ji->op == _PyJIT_OP_tpl_Store && ji->imm == imm) {
                overwritten_local = 1;
                break;
            }
        }
        if (dead_spill && !overwritten_local) {
            MJFastRetInfo fr = _PyMethodCfg_FastRet(ctx->m, st->bid);
            if ((fr.kind >= 1 && fr.slot0 == imm) ||
                (fr.kind >= 2 && fr.slot1 == imm)) {
                dead_spill = 0;
            }
            if (_PyMethodCfg_TermKind(ctx->m, st->bid) == MJ_TERM_MATERIALIZE) {
                const MJMatDesc *md =
                    _PyMethodCfg_TermMaterialize(ctx->m, st->bid)->desc;
                if (md != NULL &&
                    ((imm >= md->tpl_base &&
                      imm < md->tpl_base + (int64_t)md->tpl_count) ||
                     mj_mat_desc_has_extra_tpl_slot(md, imm))) {
                    dead_spill = 0;
                }
            }
        }
        if (dead_spill &&
            (ctx->kind == MJ_PEA_KIND_LIST || ctx->kind == MJ_PEA_KIND_TUPLE)) {
            st->tag[k] = MJ_PEA_TAG_DROP;
            if (!overwritten_local) {
                ctx->dead_spill_tpls |= (1ULL << imm);
                st->rb->dead_spill_tpls |= (1ULL << imm);
            }
            return 1;
        }
        int ai = mj_pea_alloc_alias(&st->bs, MJ_PEA_LOC_TPL_OBJ,
                                    (int16_t)imm, 0);
        if (ai < 0) {
            return -1;
        }
        st->alias_gen[ai]++;
        st->tag[k] = MJ_PEA_TAG_DROP;
        return 1;
    }
    if (vr < k && mj_pea_is_obj_tag(st->tag[vr])) {
        if (st->tag[vr] != MJ_PEA_TAG_WORD || st->retired) {
            return -1;
        }
        if (imm >= 0 && imm < MJ_PEA_MAX_CTPL) {
            st->bs.ctpl_mask &= ~(1u << imm);
        }
        int8_t src = st->word_src[vr];
        if (src == -2) {
            int ai;
            if (st->dup_used[vr] || st->bs.pending_dups == 0 ||
                (ai = mj_pea_alloc_alias(&st->bs, MJ_PEA_LOC_TPL,
                                         (int16_t)imm, 1)) < 0) {
                return -1;
            }
            st->alias_gen[ai]++;
            st->word_src[vr] = (int8_t)ai;
            st->word_gen[vr] = st->alias_gen[ai];
            st->bs.pending_dups--;
            st->sole_dup_ref = -1;
            return 1;
        }
        if (src >= 0 && !mj_pea_alias_ref_is_live(st, src, st->word_gen[vr])) {
            int ai;
            if (st->dup_used[vr] ||
                !mj_pea_consume_detached(st, src, st->word_gen[vr]) ||
                (ai = mj_pea_alloc_alias(&st->bs, MJ_PEA_LOC_TPL,
                                         (int16_t)imm, 1)) < 0) {
                return -1;
            }
            st->alias_gen[ai]++;
            st->word_src[vr] = (int8_t)ai;
            st->word_gen[vr] = st->alias_gen[ai];
            return 1;
        }
        if (src == -1 && st->bs.cleared &&
            mj_pea_find_any_tpl_alias(&st->bs, (int16_t)imm) < 0) {
            st->bs.loc_kind = MJ_PEA_LOC_TPL;
            st->bs.loc_idx = (int16_t)imm;
            st->bs.cleared = 0;
            st->primary_in_ssa = 0;
            return 1;
        }
        if ((src == -1 && !st->bs.cleared) ||
            mj_pea_alias_ref_is_live(st, src, st->word_gen[vr])) {
            int ai = mj_pea_alloc_alias(&st->bs, MJ_PEA_LOC_TPL,
                                        (int16_t)imm, 0);
            if (ai < 0) {
                return -1;
            }
            st->alias_gen[ai]++;
            return 1;
        }
        return -1;
    }
    if (imm >= 0 && imm < MJ_PEA_MAX_CTPL) {
        if (vr < k && st->is_const[vr]) {
            st->bs.ctpl_mask |= (1u << imm);
            st->bs.ctpl_val[imm] = st->cval[vr];
        }
        else {
            st->bs.ctpl_mask &= ~(1u << imm);
        }
    }
    if (!st->retired) {
        int ai = mj_pea_find_any_tpl_alias(&st->bs, (int16_t)imm);
        if (ai >= 0) {
            uint16_t old_gen = st->alias_gen[ai];
            if (st->bs.alias_owned & (1u << ai)) {
                if (!(vr < k && st->is_const[vr] && st->cval[vr] == 0)) {
                    return -1;
                }
                st->bs.alias_live &= (uint8_t)~(1u << ai);
                st->bs.alias_owned &= (uint8_t)~(1u << ai);
                st->alias_gen[ai]++;
                if (!mj_pea_push_detached(st, (int8_t)ai, old_gen)) {
                    return -1;
                }
            }
            else {
                st->bs.alias_live &= (uint8_t)~(1u << ai);
                st->alias_gen[ai]++;
            }
            return 1;
        }
    }
    if (!st->retired && !st->bs.cleared &&
        st->bs.loc_kind == MJ_PEA_LOC_TPL && imm == st->bs.loc_idx) {
        if (ctx->kind == MJ_PEA_KIND_TUPLE) {
            st->bs.cleared = 1;
            return 1;
        }
        if (vr < k && st->is_const[vr] && st->cval[vr] == 0) {
            st->bs.cleared = 1;
            st->rb->clr_store_k = (int32_t)k;
            return 1;
        }
        return -1;
    }
    if (ctx->kind == MJ_PEA_KIND_TUPLE) {
        if (imm == ctx->res_slot) {
            st->bs.res_slot_dead = 1;
        }
        if (ctx->moved_from_tpl_used && imm == ctx->moved_from_tpl) {
            st->bs.moved_tpl_dead = 1;
        }
    }
    return 1;
}

static int
mj_pea_step_frame_and_tpl(MJPeaStep *st, uint32_t k)
{
    const _PyJitIR *ir = st->ir;
    JitInsSpan sp = st->sp;
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
    MJPeaCtx *ctx = st->ctx;
    int sl = -1;

    if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
        if (!st->retired) {
            if (!st->bs.cleared &&
                st->bs.loc_kind == MJ_PEA_LOC_FRAME && sl == st->bs.loc_idx) {
                st->tag[k] = MJ_PEA_TAG_WORD;
                st->word_src[k] = -1;
                return 1;
            }
            int ai = mj_pea_find_alias(&st->bs, MJ_PEA_LOC_FRAME, (int16_t)sl);
            if (ai >= 0) {
                st->tag[k] = MJ_PEA_TAG_WORD;
                st->word_src[k] = (int8_t)ai;
                st->word_gen[k] = st->alias_gen[ai];
                return 1;
            }
        }
        if (ctx->kind != MJ_PEA_KIND_INST && sl >= 0 &&
            sl < MJ_DOM_MAX_SLOTS && (st->bs.cslot_mask & (1ULL << sl))) {
            st->is_const[k] = 1;
            st->cval[k] = st->bs.cslot_val[sl];
        }
        if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS) {
            st->load_gen[k] = st->slot_gen[sl];
            MJBlockSlotMasks sm = _PyMethodCfg_SlotMasks(ctx->m, st->bid);
            if (((st->bs.unc_slot_mask | sm.uncounted |
                  sm.ints | sm.floats) &
                 (1ULL << sl)) != 0)
            {
                st->ref_unc[k] = 1;
            }
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_tpl_Load) {
        if (ctx->kind == MJ_PEA_KIND_TUPLE &&
            ((ins->imm == ctx->res_slot && !st->bs.res_slot_dead) ||
             (ctx->moved_from_tpl_used && ins->imm == ctx->moved_from_tpl &&
              !st->bs.moved_tpl_dead))) {
            return -1;
        }
        if (!st->retired) {
            int ai = mj_pea_find_any_tpl_alias(&st->bs, (int16_t)ins->imm);
            if (ai >= 0) {
                if (st->bs.alias_kind[ai] == MJ_PEA_LOC_TPL_OBJ) {
                    st->tag[k] = MJ_PEA_TAG_OBJ;
                    return 1;
                }
                st->tag[k] = MJ_PEA_TAG_WORD;
                st->word_src[k] = (int8_t)ai;
                st->word_gen[k] = st->alias_gen[ai];
                return 1;
            }
            if (!st->bs.cleared &&
                st->bs.loc_kind == MJ_PEA_LOC_TPL && ins->imm == st->bs.loc_idx) {
                st->tag[k] = MJ_PEA_TAG_WORD;
                st->word_src[k] = -1;
                return 1;
            }
        }
        if (ins->imm >= 0 && ins->imm < MJ_PEA_MAX_CTPL &&
            (st->bs.ctpl_mask & (1u << ins->imm))) {
            st->is_const[k] = 1;
            st->cval[k] = st->bs.ctpl_val[ins->imm];
        }
        return 1;
    }
    if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
        return mj_pea_step_frame_store(st, k, sl, a[1]);
    }
    if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
        ins->imm >= 0 && ins->imm < 64) {
        return mj_pea_step_tpl_store(st, k, ins->imm, a[0]);
    }
    return 0;
}

static int
mj_pea_tuple_step_obj(MJPeaStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(st->sp, ins);
    MJPeaCtx *ctx = st->ctx;
    MJPeaBlk *rb = st->rb;

    if (ins->op == _PyJIT_OP_val_IntIndex && ins->nargs == 1 &&
        a[0] < k && st->is_const[a[0]]) {
        PyValue w = {(uintptr_t)st->cval[a[0]]};
        if (PyValue_IsInlineInt(w)) {
            st->is_const[k] = 1;
            st->cval[k] = PyValue_InlineInt64(w);
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_BothInlineInt && ins->nargs == 2 &&
        a[0] < k && a[1] < k && st->is_const[a[0]] && st->is_const[a[1]]) {
        PyValue w0 = {(uintptr_t)st->cval[a[0]]};
        PyValue w1 = {(uintptr_t)st->cval[a[1]]};
        if (PyValue_IsInlineInt(w0) && PyValue_IsInlineInt(w1)) {
            st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
            st->is_const[k] = 1;
            st->cval[k] = 1;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs >= 1 &&
        a[0] < k && st->tag[a[0]] == MJ_PEA_TAG_OBJ) {
        if (ins->field == _PyJIT_FIELD_Object_type) {
            st->tag[k] = MJ_PEA_TAG_CONST_PTR;
            st->is_const[k] = 1;
            st->cval[k] = (int64_t)(uintptr_t)&PyTuple_Type;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_Tuple_size ||
            ins->field == _PyJIT_FIELD_VarObject_size) {
            if (ins->rep == _PyJIT_REP_I64) {
                st->tag[k] = MJ_PEA_TAG_CONST_I64;
            }
            else if (ins->rep == _PyJIT_REP_SIZE) {
                st->tag[k] = MJ_PEA_TAG_CONST_SIZE;
            }
            else {
                return -1;
            }
            st->is_const[k] = 1;
            st->cval[k] = (int64_t)ctx->n;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_Tuple_items) {
            int64_t idx = (ins->nargs == 1) ? ins->imm
                : ((ins->nargs == 2 && a[1] < k && st->is_const[a[1]])
                   ? st->cval[a[1]] : -1);
            if (idx >= 0 && idx < ctx->n) {
                st->tag[k] = mj_pea_tag_load((int)idx);
                rb->elem_reads[idx]++;
                rb->elem_k[idx] = (int32_t)k;
                st->elem_seen_mask |= (uint8_t)(1u << idx);
                return 1;
            }
        }
        return -1;
    }
    if (ins->op == _PyJIT_OP_frame_SlotAddr) {
        if (!st->retired && st->bs.loc_kind == MJ_PEA_LOC_FRAME) {
            return -1;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt) {
        if (ins->nargs >= 1 && a[0] < k && st->tag[a[0]] == MJ_PEA_TAG_OBJ) {
            int64_t off = (ins->nargs == 2 && a[1] < k && st->is_const[a[1]])
                ? st->cval[a[1]] : (ins->nargs == 1 ? ins->imm : -1);
            if (off == (int64_t)offsetof(PyTupleObject, ob_item)) {
                st->tag[k] = MJ_PEA_TAG_AUX_OBJ;
                return 1;
            }
            return -1;
        }
        if (ins->field == _PyJIT_FIELD_Frame_slots && !st->retired &&
            st->bs.loc_kind == MJ_PEA_LOC_FRAME &&
            (ins->imm < 0 || ins->imm == st->bs.loc_idx)) {
            return -1;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 && a[0] < k) {
        if (st->tag[a[0]] == MJ_PEA_TAG_AUX_OBJ) {
            if (ins->imm >= 0 && (ins->imm & 7) == 0 && (ins->imm >> 3) < ctx->n) {
                int idx = (int)(ins->imm >> 3);
                st->tag[k] = mj_pea_tag_load(idx);
                rb->elem_reads[idx]++;
                rb->elem_k[idx] = (int32_t)k;
                st->elem_seen_mask |= (uint8_t)(1u << idx);
                return 1;
            }
            return -1;
        }
        if (st->tag[a[0]] == MJ_PEA_TAG_OBJ &&
            ins->imm == (int64_t)offsetof(PyVarObject, ob_size)) {
            if (ins->rep == _PyJIT_REP_I64) {
                st->tag[k] = MJ_PEA_TAG_CONST_I64;
            }
            else if (ins->rep == _PyJIT_REP_SIZE) {
                st->tag[k] = MJ_PEA_TAG_CONST_SIZE;
            }
            else {
                return -1;
            }
            st->is_const[k] = 1;
            st->cval[k] = (int64_t)ctx->n;
            return 1;
        }
        if (st->tag[a[0]] == MJ_PEA_TAG_OBJ &&
            ins->rep == _PyJIT_REP_WORD &&
            ins->imm >= (int64_t)offsetof(PyTupleObject, ob_item) &&
            ((ins->imm - (int64_t)offsetof(PyTupleObject, ob_item)) & 7) == 0) {
            int64_t idx = (ins->imm - (int64_t)offsetof(PyTupleObject, ob_item)) >> 3;
            if (idx >= 0 && idx < ctx->n) {
                st->tag[k] = mj_pea_tag_load((int)idx);
                rb->elem_reads[idx]++;
                rb->elem_k[idx] = (int32_t)k;
                st->elem_seen_mask |= (uint8_t)(1u << idx);
                return 1;
            }
            return -1;
        }
        if (mj_pea_is_obj_tag(st->tag[a[0]])) return -1;
    }
    if ((ins->op == _PyJIT_OP_arith_Eq || ins->op == _PyJIT_OP_arith_Lt) &&
        ins->nargs == 2 && a[0] < k && a[1] < k &&
        st->is_const[a[0]] && st->is_const[a[1]]) {
        int res = (ins->op == _PyJIT_OP_arith_Eq)
            ? (st->cval[a[0]] == st->cval[a[1]])
            : (st->cval[a[0]] < st->cval[a[1]]);
        st->is_const[k] = 1;
        st->cval[k] = res;
        if (res) st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        return 1;
    }
    if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1 && a[0] < k) {
        uint8_t vtg = st->tag[a[0]];
        if (mj_pea_is_obj_tag(vtg)) return -1;
        int load_idx = -1;
        if (mj_pea_decode_load(vtg, &load_idx) && load_idx < ctx->n) {
            rb->elem_dup_k[load_idx] = (int32_t)k;
        }
        return 1;
    }
    return 0;
}

static int
mj_pea_list_step_obj(MJPeaStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(st->sp, ins);
    uint8_t *tag = st->tag;
    int64_t *cval = st->cval;

    if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs >= 1 &&
        a[0] < k && tag[a[0]] == MJ_PEA_TAG_OBJ) {
        if (ins->field == _PyJIT_FIELD_Object_type && ins->nargs == 1) {
            tag[k] = MJ_PEA_TAG_CONST_PTR;
            st->is_const[k] = 1;
            cval[k] = (int64_t)(uintptr_t)&PyList_Type;
            return 1;
        }
        if ((ins->field == _PyJIT_FIELD_List_size ||
             ins->field == _PyJIT_FIELD_VarObject_size) && ins->nargs == 1) {
            if (ins->rep == _PyJIT_REP_I64) {
                tag[k] = MJ_PEA_TAG_CONST_I64;
            }
            else if (ins->rep == _PyJIT_REP_SIZE) {
                tag[k] = MJ_PEA_TAG_CONST_SIZE;
            }
            else {
                return -1;
            }
            st->is_const[k] = 1;
            cval[k] = (int64_t)st->ctx->n;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_List_items && ins->nargs == 1 &&
            ins->imm == -1) {
            tag[k] = MJ_PEA_TAG_AUX_OBJ;
            return 1;
        }
        if (ins->field == _PyJIT_FIELD_List_items && ins->nargs == 2 &&
            a[1] < k && st->is_const[a[1]] &&
            cval[a[1]] >= 0 && cval[a[1]] < st->ctx->n) {
            int lidx = (int)cval[a[1]];
            tag[k] = mj_pea_tag_load(lidx);
            st->load_gen[k] = st->elem_gen[lidx];
            if ((st->bs.unc_elems & (1u << lidx)) != 0) {
                st->ref_unc[k] = 1;
            }
            return 1;
        }
        return -1;
    }
    if (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 && a[0] < k) {
        if (tag[a[0]] == MJ_PEA_TAG_AUX_OBJ && ins->imm >= 0 &&
            (ins->imm % 8) == 0 && ins->imm / 8 < st->ctx->n) {
            int lidx = (int)(ins->imm / 8);
            tag[k] = mj_pea_tag_load(lidx);
            st->load_gen[k] = st->elem_gen[lidx];
            if ((st->bs.unc_elems & (1u << lidx)) != 0) {
                st->ref_unc[k] = 1;
            }
            return 1;
        }
        if (tag[a[0]] == MJ_PEA_TAG_OBJ &&
            ins->imm == (int64_t)offsetof(PyVarObject, ob_size)) {
            if (ins->rep == _PyJIT_REP_I64) {
                tag[k] = MJ_PEA_TAG_CONST_I64;
            }
            else if (ins->rep == _PyJIT_REP_SIZE) {
                tag[k] = MJ_PEA_TAG_CONST_SIZE;
            }
            else {
                return -1;
            }
            st->is_const[k] = 1;
            cval[k] = (int64_t)st->ctx->n;
            return 1;
        }
        if (mj_pea_is_obj_tag(tag[a[0]])) return -1;
    }
    if (ins->op == _PyJIT_OP_obj_StoreField &&
        ins->field == _PyJIT_FIELD_List_items && ins->nargs == 3 &&
        a[0] < k && tag[a[0]] == MJ_PEA_TAG_OBJ &&
        a[1] < k && st->is_const[a[1]] &&
        cval[a[1]] >= 0 && cval[a[1]] < st->ctx->n) {
        if (a[2] < k && mj_pea_is_obj_tag(tag[a[2]])) return -1;
        int sidx = (int)cval[a[1]];
        tag[k] = mj_pea_tag_swap(sidx);
        if ((st->bs.unc_elems & (1u << sidx)) != 0) {
            st->ref_unc[k] = 1;
        }
        st->elem_gen[sidx]++;
        if (mj_pea_ref_is_unc(st, k, a[2])) {
            st->bs.unc_elems |= (uint8_t)(1u << sidx);
        }
        else {
            st->bs.unc_elems &= (uint8_t)~(1u << sidx);
        }
        return 1;
    }
    return 0;
}

/* Step one IR instruction `k` against a virtual shaped instance in `st`.
 * Updates `tag[]`/`cval[]` and `st->bs` (`shape`, `filled`, `order[]`),
 * returning 1 if handled, 0 if unrelated, or -1 on escaping/invalid use. */
static int
mj_pea_inst_step_obj(MJPeaStep *st, uint32_t k)
{
    JitInsSpan sp = st->sp;
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
    uint8_t *tag = st->tag;
    uint8_t *is_const = st->is_const;
    int64_t *cval = st->cval;
    int is_slots = st->ctx->is_slots_type;
    /* Inline-values instances embed PyDictValues before slot 0, whereas
     * __slots__ types place slot 0 directly after PyObject; `ibase` is the
     * base offset expected by AddressAt displacements. */
    int64_t attr0 = is_slots ? (int64_t)sizeof(PyObject) : MJ_PEA_INST_ATTR0_OFF;
    int64_t ibase = attr0 - MJ_PEA_INST_VALS_OFF;

    /* Cache feedback-proven AttrEntry offsets matching expected_tv so later
     * dynamic AddressAt accesses can be tied to the active shape guard. */
    if (ins->op == _PyJIT_OP_cache_Load &&
        ins->field == _PyJIT_FIELD_AttrEntry_offset && ins->nargs == 1 &&
        a[0] < k && is_const[a[0]] && cval[a[0]] != 0) {
        const _PyFbAttr *afb = (const _PyFbAttr *)(uintptr_t)cval[a[0]];
        if (((const _PyFbHeader *)afb)->kind == FB_ATTR &&
            afb->type_version == st->ctx->expected_tv &&
            (int64_t)afb->offset >= attr0 &&
            (((int64_t)afb->offset - attr0) % MJ_PEA_INST_SLOT_STRIDE) == 0 &&
            ((int64_t)afb->offset - attr0) / MJ_PEA_INST_SLOT_STRIDE <
                (int64_t)st->ctx->n) {
            st->has_afb_off[k] = 1;
            st->afb_off[k] = (int64_t)afb->offset;
        }
        return 1;
    }
    /* Track stack-allocated _PyAttrRecipe setup so obj.AppendShapeSlot can
     * fold shape transitions without materializing the recipe or object. */
    if (ins->op == _PyJIT_OP_core_Slot &&
        ins->imm == (int64_t)sizeof(_PyAttrRecipe)) {
        st->active_recipe_k = (int32_t)k;
        st->recipe_off = -1;
        st->recipe_shape_to = -1;
        return 1;
    }
    if (st->active_recipe_k >= 0 && ins->op == _PyJIT_OP_cache_Store &&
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
        a[0] < k && tag[a[0]] == MJ_PEA_TAG_WORD &&
        st->active_recipe_k >= 0 && a[1] == (_PyJitRef)st->active_recipe_k) {
        /* Shape transition is only valid after the target attribute slot has
         * already been filled; drop the recipe slot, its stores, and call. */
        if (st->recipe_off < MJ_PEA_INST_ATTR0_OFF ||
            ((st->recipe_off - MJ_PEA_INST_ATTR0_OFF) % MJ_PEA_INST_SLOT_STRIDE) != 0 ||
            st->recipe_shape_to < 0 || st->recipe_shape_to > 255 ||
            st->bs.norder >= st->ctx->n) {
            return -1;
        }
        int idx = (int)((st->recipe_off - MJ_PEA_INST_ATTR0_OFF) / MJ_PEA_INST_SLOT_STRIDE);
        if (idx >= st->ctx->n || !(st->bs.filled & (1u << idx))) return -1;
        tag[st->active_recipe_k] = MJ_PEA_TAG_DROP;
        for (uint32_t j = (uint32_t)st->active_recipe_k + 1; j < k; j++) {
            const _PyJitIns *ji = &sp.ins[j];
            if (ji->op == _PyJIT_OP_cache_Store && ji->nargs == 2 &&
                _PyJitSpan_Operands(sp, ji)[0] == (_PyJitRef)st->active_recipe_k) {
                tag[j] = MJ_PEA_TAG_DROP;
            }
        }
        tag[k] = MJ_PEA_TAG_DROP;
        st->bs.order[st->bs.norder++] = (uint8_t)idx;
        st->bs.shape = (uint8_t)st->recipe_shape_to;
        st->active_recipe_k = -1;
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_AppendShapeSlot && ins->nargs == 2 &&
        a[0] < k && !mj_pea_is_obj_tag(tag[a[0]]) &&
        a[1] < k && !mj_pea_is_obj_tag(tag[a[1]])) {
        return 1;
    }
    /* Fold metadata loads on the virtual object/type/inline-values pointer
     * and translate inline-slot loads into TplLoad or zero word if unfilled. */
    if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs == 1 && a[0] < k) {
        if (tag[a[0]] == MJ_PEA_TAG_OBJ &&
            ins->field == _PyJIT_FIELD_Object_type) {
            tag[k] = MJ_PEA_TAG_CONST_PTR;
            is_const[k] = 1;
            cval[k] = (int64_t)(uintptr_t)st->ctx->tp;
            return 1;
        }
        if (tag[a[0]] == MJ_PEA_TAG_CONST_PTR &&
            cval[a[0]] == (int64_t)(uintptr_t)st->ctx->tp) {
            if (ins->field == _PyJIT_FIELD_Type_version) {
                tag[k] = MJ_PEA_TAG_CONST_I64;
                is_const[k] = 1;
                cval[k] = (int64_t)st->ctx->expected_tv;
                return 1;
            }
            if (ins->field == _PyJIT_FIELD_Type_basicsize) {
                tag[k] = MJ_PEA_TAG_CONST_I64;
                is_const[k] = 1;
                cval[k] = (int64_t)st->ctx->tp->tp_basicsize;
                return 1;
            }
        }
        if (tag[a[0]] == MJ_PEA_TAG_AUX_OBJ &&
            ins->field == _PyJIT_FIELD_InlineValues_shape) {
            tag[k] = MJ_PEA_TAG_CONST_I64;
            is_const[k] = 1;
            cval[k] = (int64_t)st->bs.shape;
            return 1;
        }
        if (tag[a[0]] == MJ_PEA_TAG_AUX_OBJ &&
            ins->field == _PyJIT_FIELD_InlineValues_valid) {
            tag[k] = MJ_PEA_TAG_CONST_I64;
            is_const[k] = 1;
            cval[k] = 1;
            return 1;
        }
        int islot_idx = -1;
        if (mj_pea_decode_islot(tag[a[0]], &islot_idx) &&
            ins->field == _PyJIT_FIELD_InlineValues_values) {
            if (!(st->bs.filled & (1u << islot_idx))) {
                tag[k] = MJ_PEA_TAG_CONST_WORD0;
                is_const[k] = 1;
                cval[k] = 0;
            }
            else {
                tag[k] = mj_pea_tag_load(islot_idx);
            }
            return 1;
        }
        return mj_pea_is_obj_tag(tag[a[0]]) ? -1 : 1;
    }
    /* Map interior AddressAt pointers either to InlineValues (tp_basicsize),
     * a constant attribute slot, or a feedback-cached AttrEntry offset whose
     * equality guard rebuild will emit against last_shape_guard_idx. */
    if (ins->op == _PyJIT_OP_obj_AddressAt && ins->nargs == 2 &&
        a[0] < k && tag[a[0]] == MJ_PEA_TAG_OBJ) {
        _PyJitRef disp_r = a[1];
        if (disp_r < k && is_const[disp_r]) {
            if (sp.ins[disp_r].op == _PyJIT_OP_obj_LoadField &&
                sp.ins[disp_r].field == _PyJIT_FIELD_Type_basicsize) {
                tag[k] = MJ_PEA_TAG_AUX_OBJ;
                return 1;
            }
            int64_t disp = cval[disp_r];
            if (disp >= ibase &&
                ((disp - ibase) % MJ_PEA_INST_SLOT_STRIDE) == 0 &&
                (disp - ibase) / MJ_PEA_INST_SLOT_STRIDE < st->ctx->n) {
                tag[k] = mj_pea_tag_islot(
                    (int)((disp - ibase) / MJ_PEA_INST_SLOT_STRIDE));
                return 1;
            }
            return -1;
        }
        if (disp_r < k && sp.ins[disp_r].op == _PyJIT_OP_arith_Sub &&
            sp.ins[disp_r].nargs == 2 && st->last_shape_guard_idx >= 0) {
            const _PyJitRef *sa = _PyJitSpan_Operands(sp, &sp.ins[disp_r]);
            if (sa[0] < disp_r && st->has_afb_off[sa[0]] &&
                sa[1] < disp_r && is_const[sa[1]] &&
                cval[sa[1]] == MJ_PEA_INST_VALS_OFF) {
                int64_t aoff = st->afb_off[sa[0]];
                tag[k] = mj_pea_tag_islot(
                    (int)((aoff - attr0) / MJ_PEA_INST_SLOT_STRIDE));
                st->guard_off_ref[k] = sa[0];
                st->guard_off_val[k] = aoff;
                st->guard_off_gidx[k] = st->last_shape_guard_idx;
                return 1;
            }
        }
        return -1;
    }
    /* __slots__ types bypass InlineValues and emit direct mem_Load64 /
     * mem_Store64 at PyObject + slot*8; refuse self-referential stores. */
    if (is_slots && ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 &&
        a[0] < k && tag[a[0]] == MJ_PEA_TAG_OBJ) {
        if (ins->rep == _PyJIT_REP_WORD &&
            ins->imm >= attr0 &&
            ((ins->imm - attr0) % MJ_PEA_INST_SLOT_STRIDE) == 0 &&
            (ins->imm - attr0) / MJ_PEA_INST_SLOT_STRIDE < (int64_t)st->ctx->n) {
            int idx = (int)((ins->imm - attr0) / MJ_PEA_INST_SLOT_STRIDE);
            if (!(st->bs.filled & (1u << idx))) {
                tag[k] = MJ_PEA_TAG_CONST_WORD0;
                is_const[k] = 1;
                cval[k] = 0;
            }
            else {
                tag[k] = mj_pea_tag_load(idx);
            }
            return 1;
        }
        return -1;
    }
    if (is_slots && ins->op == _PyJIT_OP_mem_Store64 && ins->nargs == 2 &&
        a[0] < k && tag[a[0]] == MJ_PEA_TAG_OBJ) {
        if (a[1] < k && mj_pea_is_obj_tag(tag[a[1]])) return -1;
        if (ins->imm >= attr0 &&
            ((ins->imm - attr0) % MJ_PEA_INST_SLOT_STRIDE) == 0 &&
            (ins->imm - attr0) / MJ_PEA_INST_SLOT_STRIDE < (int64_t)st->ctx->n) {
            int idx = (int)((ins->imm - attr0) / MJ_PEA_INST_SLOT_STRIDE);
            st->bs.filled |= (uint8_t)(1u << idx);
            tag[k] = mj_pea_tag_init(idx);
            return 1;
        }
        return -1;
    }
    /* InlineValues attribute store: first write produces a zero-word init
     * (no prior owner), while an overwrite swaps out the old value first. */
    int store_islot_idx = -1;
    if (ins->op == _PyJIT_OP_obj_StoreField &&
        ins->field == _PyJIT_FIELD_InlineValues_values && ins->nargs == 2 &&
        a[0] < k && mj_pea_decode_islot(tag[a[0]], &store_islot_idx)) {
        if (a[1] < k && mj_pea_is_obj_tag(tag[a[1]])) return -1;
        if (!(st->bs.filled & (1u << store_islot_idx))) {
            st->bs.filled |= (uint8_t)(1u << store_islot_idx);
            tag[k] = mj_pea_tag_init(store_islot_idx);
        }
        else {
            tag[k] = mj_pea_tag_swap(store_islot_idx);
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_Present && ins->nargs == 1 &&
        a[0] < k && is_const[a[0]]) {
        is_const[k] = 1;
        cval[k] = (cval[a[0]] != 0) ? 1 : 0;
        return 1;
    }
    return 0;
}

static int
mj_pea_step_close(MJPeaStep *st, uint32_t k)
{
    JitInsSpan sp = st->sp;
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
    MJPeaCtx *ctx = st->ctx;
    if (ins->nargs != 1 || a[0] >= k) return 0;

    if (st->tag[a[0]] == MJ_PEA_TAG_WORD) {
        int8_t src = st->word_src[a[0]];
        if (src == -2) {
            if (st->dup_used[a[0]] || st->bs.pending_dups == 0) return 0;
            st->dup_used[a[0]] = 1;
            st->bs.pending_dups--;
            st->sole_dup_ref = -1;
            st->tag[k] = MJ_PEA_TAG_DROP;
            return 1;
        }
        if (src >= 0) {
            if (st->dup_used[a[0]]) return 0;
            if (mj_pea_alias_ref_is_live(st, src, st->word_gen[a[0]])) {
                if (!(st->bs.alias_owned & (1u << src))) return 0;
                st->bs.alias_live &= (uint8_t)~(1u << src);
                st->bs.alias_owned &= (uint8_t)~(1u << src);
                st->alias_gen[src]++;
                st->dup_used[a[0]] = 1;
                st->tag[k] = MJ_PEA_TAG_DROP;
                return 1;
            }
            if (!mj_pea_consume_detached(st, src, st->word_gen[a[0]])) return 0;
            st->dup_used[a[0]] = 1;
            st->tag[k] = MJ_PEA_TAG_DROP;
            return 1;
        }
        /* Inlined-return identity transfer: %1 = own.Dup %0; own.Close %0
         * transfers primary ownership from dead callee TPL slot into %1. */
        if (st->bs.alias_owned == 0 && st->bs.alias_live == 0 &&
            st->bs.pending_dups == 1 && st->ndetached == 0 &&
            st->sole_dup_ref >= 0 && !st->dup_used[st->sole_dup_ref] &&
            !st->retired && !st->bs.cleared && !st->bs.departed &&
            st->bs.loc_kind == MJ_PEA_LOC_TPL) {
            int tpl_reread = 0;
            for (uint32_t j = k + 1; j < sp.n; j++) {
                const _PyJitIns *ji = &sp.ins[j];
                if (ji->op == _PyJIT_OP_tpl_Store &&
                    ji->imm == st->bs.loc_idx) {
                    break;
                }
                if (ji->op == _PyJIT_OP_tpl_Load &&
                    ji->imm == st->bs.loc_idx) {
                    tpl_reread = 1;
                    break;
                }
            }
            if (!tpl_reread) {
                st->word_src[st->sole_dup_ref] = -1;
                st->sole_dup_ref = -1;
                st->bs.pending_dups = 0;
                st->bs.cleared = 1;
                st->primary_in_ssa = 1;
                st->tag[k] = MJ_PEA_TAG_DROP;
                return 1;
            }
        }
        if (st->bs.alias_owned != 0 || st->bs.pending_dups != 0) {
            return 0;
        }
        if (st->retired || st->pending_close_defer_cw != UINT32_MAX ||
            (st->bs.loc_kind == MJ_PEA_LOC_FRAME &&
             !st->bs.cleared && !st->bs.departed)) {
            return 0;
        }
        st->bs.alias_live = 0;
        st->retired = 1;
        st->primary_in_ssa = 0;
        st->rb->close_k = (int32_t)k;
        st->rb->ret_filled_mask = st->bs.filled;
        return 1;
    }
    if (mj_pea_is_obj_tag(st->tag[a[0]])) return 0;
    if (st->tag[a[0]] == MJ_PEA_TAG_CONST_WORD0 ||
        (a[0] < k && st->ref_unc[a[0]] &&
         (sp.ins[a[0]].own != _PyJIT_OWN_OWNED ||
          mj_pea_decode_swap(st->tag[a[0]], NULL))))
    {
        st->tag[k] = MJ_PEA_TAG_DROP;
        return 1;
    }
    {
        int nlim = (ctx->nfixed < MJ_DOM_MAX_SLOTS) ? ctx->nfixed : MJ_DOM_MAX_SLOTS;
        uint64_t lmask = (ctx->nfixed >= MJ_DOM_MAX_SLOTS)
            ? ~0ULL : ((1ULL << ctx->nfixed) - 1ULL);
        st->bs.unc_slot_mask &= ~lmask;
        for (int s = 0; s < nlim; s++) {
            st->slot_gen[s]++;
        }
    }

    if (ctx->kind == MJ_PEA_KIND_TUPLE) {
        if (!mj_ins_close_is_nodrain(ins)) {
            uint64_t lmask = (ctx->nfixed >= MJ_DOM_MAX_SLOTS)
                ? ~0ULL : ((1ULL << ctx->nfixed) - 1ULL);
            st->bs.cslot_mask &= ~lmask;
        }
        if (st->retired || st->bs.departed || mj_ins_close_is_nodrain(ins)) {
            return 1;
        }
        if (st->bs.loc_kind == MJ_PEA_LOC_TPL ||
            st->bs.loc_idx >= ctx->nfixed || st->bs.cleared) {
            /* Even when the primary tuple location is not a visible fixed
             * local, a live alias in a visible fixed local currently holds
             * NULL (0) in the frame and cannot be exposed to a draining close. */
            if (mj_pea_has_visible_local_alias(&st->bs, ctx->nfixed)) {
                return 0;
            }
            return 1;
        }
        /* Tuple lives in a visible local frame slot across a draining close:
         * lower to deferred NODRAIN + drain guard (identical to LIST/INST). */
        uint32_t nw = 0;
        if (!mj_pea_find_close_next_word(ctx->m, st->bid, k, &nw,
                                         &st->rb->branch_close_nw,
                                         st->record_exits)) {
            return 0;
        }
        int32_t cw_i = mj_close_ip_word(ctx->m, st->ir, k, NULL, NULL);
        if (cw_i < 0) {
            return 0;
        }
        uint32_t cw = (uint32_t)cw_i;
        if (st->pending_close_defer_cw != UINT32_MAX &&
            st->pending_close_defer_cw != cw) {
            return 0;
        }
        if (nw != UINT32_MAX &&
            (st->bs.alias_live != 0 || st->bs.pending_dups != 0)) {
            return 0;
        }
        st->tag[k] = (nw == UINT32_MAX) ? MJ_PEA_TAG_CLOSE_DEFER
                                        : MJ_PEA_TAG_CLOSE_GUARD;
        if (nw == UINT32_MAX) {
            st->pending_close_defer_cw = cw;
        }
        else {
            st->pending_close_defer_cw = UINT32_MAX;
            if (st->has_close_guard &&
                (st->cg_loc_kind != st->bs.loc_kind ||
                 st->cg_loc_idx != st->bs.loc_idx)) {
                return 0;
            }
            st->has_close_guard = 1;
            st->cg_loc_kind = st->bs.loc_kind;
            st->cg_loc_idx = st->bs.loc_idx;
            st->rb->has_close_guard = 1;
            st->rb->elem_guard_after |= st->elem_seen_mask;
        }
        st->cval[k] = (int64_t)nw;
        return 1;
    }
    if (mj_ins_close_is_nodrain(ins) || st->bs.departed) return 1;
    uint32_t nw = 0;
    if (st->bs.cleared || !mj_pea_find_close_next_word(ctx->m, st->bid, k, &nw,
                                                       &st->rb->branch_close_nw,
                                                       st->record_exits)) {
        return 0;
    }
    int32_t cw_i = mj_close_ip_word(ctx->m, st->ir, k, NULL, NULL);
    if (cw_i < 0) {
        return 0;
    }
    uint32_t cw = (uint32_t)cw_i;
    if (st->pending_close_defer_cw != UINT32_MAX &&
        st->pending_close_defer_cw != cw) {
        return 0;
    }
    if (nw != UINT32_MAX &&
        (st->bs.alias_live != 0 || st->bs.pending_dups != 0)) {
        return 0;
    }
    st->tag[k] = (nw == UINT32_MAX) ? MJ_PEA_TAG_CLOSE_DEFER
                                    : MJ_PEA_TAG_CLOSE_GUARD;
    if (nw == UINT32_MAX) {
        st->pending_close_defer_cw = cw;
    }
    else {
        st->pending_close_defer_cw = UINT32_MAX;
        if (st->has_close_guard &&
            (st->cg_loc_kind != st->bs.loc_kind ||
             st->cg_loc_idx != st->bs.loc_idx ||
             (ctx->kind == MJ_PEA_KIND_INST &&
              (st->cg_shape != st->bs.shape ||
               st->cg_filled != st->bs.filled ||
               st->cg_norder != st->bs.norder ||
               (st->cg_norder > 0 &&
                memcmp(st->cg_order, st->bs.order, st->cg_norder) != 0))))) {
            return 0;
        }
        st->has_close_guard = 1;
        st->cg_loc_kind = st->bs.loc_kind;
        st->cg_loc_idx = st->bs.loc_idx;
        st->cg_shape = st->bs.shape;
        st->cg_filled = st->bs.filled;
        st->cg_norder = st->bs.norder;
        memcpy(st->cg_order, st->bs.order, sizeof(st->cg_order));
        st->rb->has_close_guard = 1;
    }
    st->cval[k] = (int64_t)nw;
    return 1;
}

static int
mj_pea_step_guard_or_other(MJPeaStep *st, uint32_t k)
{
    const _PyJitIR *ir = st->ir;
    JitInsSpan sp = st->sp;
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
    MJPeaCtx *ctx = st->ctx;

    for (int i = 0; i < ins->nargs; i++) {
        if (a[i] < k && mj_pea_is_obj_tag(st->tag[a[i]])) return 0;
    }
    if ((ins->op == _PyJIT_OP_core_Guard && ins->nargs == 1) ||
        ins->op == _PyJIT_OP_own_DrainFence)
    {
        int is_cond_guard = (ins->op == _PyJIT_OP_core_Guard);
        _PyJitRef cond = is_cond_guard ? a[0] : _PyJIT_NO_REF;
        if (is_cond_guard && cond < k &&
            ((st->tag[cond] == MJ_PEA_TAG_CONST_BOOL && st->cval[cond] != 0) ||
             (st->is_const[cond] && st->cval[cond] != 0)))
        {
            mj_pea_apply_guard_unc(st, k, cond);
            return 1;
        }
        if (st->retired) {
            if (is_cond_guard) {
                mj_pea_apply_guard_unc(st, k, cond);
            }
            return 1;
        }
        if (st->bs.pending_dups != 0) return 0;
        if (ins->snap == _PyJIT_NO_SNAP ||
            ins->snap >= _PyMethodCfg_NumGuards(ctx->m, st->bid)) return 0;
        int32_t gt = _PyMethodCfg_GuardTargetEx(ctx->m, st->bid, ins->snap).raw;
        if (gt >= 0 && (uint32_t)gt < _PyMethodCfg_NumBlocks(ctx->m) &&
            !_PyMethodCfg_IsCold(ctx->m, jit_block_id(gt))) {
            if (st->primary_in_ssa) return 0;
            if (st->record_exits) {
                int need_clone = 0;
                if (!mj_pea_can_enter(ctx, gt, st->rb->need_clone, 0, &need_clone) ||
                    !mj_pea_add_blk(ctx, (uint32_t)gt, 0, &st->bs, need_clone)) {
                    return 0;
                }
            }
            if (ctx->kind == MJ_PEA_KIND_TUPLE) {
                st->rb->elem_guard_after |= st->elem_seen_mask;
            }
            if (is_cond_guard) {
                mj_pea_apply_guard_unc(st, k, cond);
            }
            return 1;
        }
        if (ctx->kind == MJ_PEA_KIND_TUPLE) {
            int retire_only = mj_pea_is_retire_only_block(ctx->m, gt, &st->bs);
            if (retire_only) {
                if (st->record_exits &&
                    !mj_pea_record_guard_exit(st, ins->snap, gt, 1)) {
                    return 0;
                }
                st->rb->elem_guard_after |= st->elem_seen_mask;
                if (is_cond_guard) {
                    mj_pea_apply_guard_unc(st, k, cond);
                }
                return 1;
            }
            if (st->bs.departed || st->bs.cleared) {
                return 0;
            }
            int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(ctx->m, gt);
            if (ext_tgt == -1 ||
                (st->record_exits &&
                 !mj_pea_record_guard_exit(st, ins->snap, ext_tgt, 0))) {
                return 0;
            }
            st->rb->elem_guard_after |= st->elem_seen_mask;
            if (is_cond_guard) {
                mj_pea_apply_guard_unc(st, k, cond);
            }
            return 1;
        }
        if (is_cond_guard && ctx->kind == MJ_PEA_KIND_INST && cond < k &&
            sp.ins[cond].op == _PyJIT_OP_arith_Eq && sp.ins[cond].nargs == 2) {
            const _PyJitRef *ca = _PyJitSpan_Operands(sp, &sp.ins[cond]);
            uint16_t want_field = ctx->is_slots_type
                ? _PyJIT_FIELD_Type_version : _PyJIT_FIELD_InlineValues_shape;
            int is_sh0 = (ca[0] < cond && sp.ins[ca[0]].op == _PyJIT_OP_obj_LoadField &&
                          sp.ins[ca[0]].field == want_field &&
                          st->tag[ca[0]] == MJ_PEA_TAG_CONST_I64);
            int is_sh1 = (ca[1] < cond && sp.ins[ca[1]].op == _PyJIT_OP_obj_LoadField &&
                          sp.ins[ca[1]].field == want_field &&
                          st->tag[ca[1]] == MJ_PEA_TAG_CONST_I64);
            if (is_sh0 || is_sh1) {
                st->last_shape_guard_idx = (int32_t)ins->snap;
            }
        }
        int retire_only = mj_pea_is_retire_only_block(ctx->m, gt, &st->bs);
        int32_t ext_tgt = retire_only ? gt
            : mj_pea_resolve_cold_exit_tgt(ctx->m, gt);
        if (!retire_only && (st->bs.departed || st->bs.cleared || ext_tgt == -1)) {
            return 0;
        }
        if (st->record_exits &&
            !mj_pea_record_guard_exit(st, ins->snap, ext_tgt, (uint8_t)retire_only))
        {
            return 0;
        }
        if (is_cond_guard) {
            mj_pea_apply_guard_unc(st, k, cond);
        }
        return 1;
    }
    if (!st->retired && ins->snap != _PyJIT_NO_SNAP) {
        if (st->bs.pending_dups != 0) return 0;
        uint16_t ng = _PyMethodCfg_NumGuards(ctx->m, st->bid);
        if (ctx->kind == MJ_PEA_KIND_TUPLE) {
            if (st->bs.departed || st->bs.cleared || ins->snap >= ng) {
                return 0;
            }
            int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(
                ctx->m, _PyMethodCfg_GuardTargetEx(ctx->m, st->bid, ins->snap).raw);
            if (ext_tgt == -1 ||
                (st->record_exits &&
                 !mj_pea_record_guard_exit(st, ins->snap, ext_tgt, 0))) {
                return 0;
            }
            st->rb->elem_guard_after |= st->elem_seen_mask;
        }
        else {
            if (ins->snap >= ng) return 0;
            int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(
                ctx->m, _PyMethodCfg_GuardTargetEx(ctx->m, st->bid, ins->snap).raw);
            if (st->bs.departed || st->bs.cleared || ext_tgt == -1) return 0;
            if (st->record_exits &&
                !mj_pea_record_guard_exit(st, ins->snap, ext_tgt, 0)) {
                return 0;
            }
        }
    }
    if (!st->retired) {
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        int obs_ok = mj_pea_is_frame_header_load(sp, ins) ||
                     ins->op == _PyJIT_OP_fb_RecordCallTarget ||
                     ins->op == _PyJIT_OP_fb_ExtensionApplies ||
                     ins->op == _PyJIT_OP_obj_AppendShapeSlot;
        if (_PyJitOp_MayTouchFrame(info) ||
            (info->effects & (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame |
                              _PyJIT_EFFECT_allocates |
                              _PyJIT_EFFECT_raises)) != 0 ||
            (!obs_ok && mj_ins_may_read_frame_slots(ir, ins))) {
            return 0;
        }
        if (ctx->kind == MJ_PEA_KIND_TUPLE &&
            mj_ins_may_write_frame_slots(NULL, ins) &&
            ins->op != _PyJIT_OP_obj_AppendShapeSlot &&
            !mj_pea_is_safe_nonframe_raw_store(sp, ins, st->is_const)) {
            return 0;
        }
    }
    {
        int64_t folded = 0;
        if (mj_pea_fold_pure_const(sp, k, st->is_const, st->cval, &folded)) {
            st->is_const[k] = 1;
            st->cval[k] = folded;
        }
    }
    if (ctx->kind != MJ_PEA_KIND_INST &&
        mj_ins_may_write_frame_slots(NULL, ins) &&
        !(ctx->kind == MJ_PEA_KIND_TUPLE &&
          mj_pea_is_safe_nonframe_raw_store(sp, ins, st->is_const))) {
        st->bs.cslot_mask = 0;
    }
    if (mj_ins_may_write_frame_slots(ir, ins) &&
        !mj_pea_is_safe_nonframe_raw_store(sp, ins, st->is_const))
    {
        st->bs.unc_slot_mask = 0;
        for (int s = 0; s < MJ_DOM_MAX_SLOTS; s++) {
            st->slot_gen[s]++;
        }
    }
    else if ((_PyJit_Ops[ins->op].effects & _PyJIT_EFFECT_runs_python) != 0) {
        int nlim = (ctx->nfixed < MJ_DOM_MAX_SLOTS) ? ctx->nfixed : MJ_DOM_MAX_SLOTS;
        uint64_t lmask = (ctx->nfixed >= MJ_DOM_MAX_SLOTS)
            ? ~0ULL : ((1ULL << ctx->nfixed) - 1ULL);
        st->bs.unc_slot_mask &= ~lmask;
        for (int s = 0; s < nlim; s++) {
            st->slot_gen[s]++;
        }
    }
    if (_PyMethodOpt_InsResultIsUncounted(ins)) {
        st->ref_unc[k] = 1;
    }
    return 1;
}

static int
mj_pea_step_retire_frame(MJPeaStep *st, uint32_t k)
{
    JitInsSpan sp = st->sp;
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
    if (st->retired || st->bs.cleared || st->bs.pending_dups != 0 ||
        st->pending_close_defer_cw != UINT32_MAX) {
        return 0;
    }
    int64_t limit = INT64_MAX;
    if (ins->op == _PyJIT_OP_own_RetireFixed) {
        if (ins->nargs != 4 || a[1] >= k || a[2] >= k ||
            sp.ins[a[1]].op != _PyJIT_OP_core_Frame || !st->is_const[a[2]]) {
            return 0;
        }
        limit = st->cval[a[2]];
    }
    else {
        if (ins->nargs != 2 || a[1] >= k ||
            sp.ins[a[1]].op != _PyJIT_OP_core_Frame) {
            return 0;
        }
    }
    if (st->bs.loc_kind != MJ_PEA_LOC_FRAME ||
        st->bs.loc_idx < 0 || st->bs.loc_idx >= limit) {
        return 0;
    }
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if ((st->bs.alias_live & (1u << i)) &&
            (st->bs.alias_kind[i] != MJ_PEA_LOC_FRAME ||
             st->bs.alias_idx[i] < 0 || st->bs.alias_idx[i] >= limit)) {
            return 0;
        }
    }
    st->bs.alias_live = 0;
    st->bs.alias_owned = 0;
    st->retired = 1;
    st->rb->retire_fixed_k = (int32_t)k;
    st->rb->ret_filled_mask = st->bs.filled;
    return 1;
}

static int
mj_pea_step_ins(MJPeaStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->sp.ins[k];
    const _PyJitRef *a = _PyJitSpan_Operands(st->sp, ins);
    MJPeaCtx *ctx = st->ctx;

    if (ins->op == _PyJIT_OP_core_Const) {
        st->is_const[k] = 1;
        st->cval[k] = ins->imm;
        if (_PyMethodOpt_InsResultIsUncounted(ins)) {
            st->ref_unc[k] = 1;
        }
        return 1;
    }
    if (st->retired) {
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < k && mj_pea_is_obj_tag(st->tag[a[i]])) return 0;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
        if (st->pending_close_defer_cw != UINT32_MAX) {
            return 0;
        }
        st->bs.departed = 1;
        return 1;
    }
    int frc = mj_pea_step_frame_and_tpl(st, k);
    if (frc != 0) return frc > 0 ? 1 : 0;

    if ((ins->op == _PyJIT_OP_arith_Ne || ins->op == _PyJIT_OP_arith_Eq) &&
        ins->nargs == 2 && a[0] < k && a[1] < k &&
        ((st->tag[a[0]] == MJ_PEA_TAG_WORD && st->is_const[a[1]]) ||
         (st->tag[a[1]] == MJ_PEA_TAG_WORD && st->is_const[a[0]]))) {
        st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        st->is_const[k] = 1;
        st->cval[k] = (ins->op == _PyJIT_OP_arith_Ne) ? 1 : 0;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_IsObject && ins->nargs == 1 &&
        a[0] < k && st->tag[a[0]] == MJ_PEA_TAG_WORD) {
        st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        st->is_const[k] = 1;
        st->cval[k] = 1;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_Present && ins->nargs == 1 &&
        a[0] < k && st->tag[a[0]] == MJ_PEA_TAG_WORD) {
        st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        st->is_const[k] = 1;
        st->cval[k] = 1;
        return 1;
    }
    if ((ins->op == _PyJIT_OP_val_OwnerIsNone ||
         ins->op == _PyJIT_OP_val_OwnerIsNotImplemented ||
         ins->op == _PyJIT_OP_val_ExactNone ||
         ins->op == _PyJIT_OP_val_ExactBool ||
         ins->op == _PyJIT_OP_val_ExactInt ||
         ins->op == _PyJIT_OP_obj_ExactAnySet ||
         ins->op == _PyJIT_OP_obj_ExactAnyDict) &&
        ins->nargs == 1 && a[0] < k && st->tag[a[0]] == MJ_PEA_TAG_WORD) {
        st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        st->is_const[k] = 1;
        st->cval[k] = 0;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_NotNone &&
        ins->nargs == 1 && a[0] < k && st->tag[a[0]] == MJ_PEA_TAG_WORD) {
        st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        st->is_const[k] = 1;
        st->cval[k] = 1;
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_ExactSequence &&
        (ctx->kind == MJ_PEA_KIND_TUPLE || ctx->kind == MJ_PEA_KIND_LIST) &&
        ins->nargs == 1 && a[0] < k && st->tag[a[0]] == MJ_PEA_TAG_WORD) {
        st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        st->is_const[k] = 1;
        st->cval[k] = 1;
        return 1;
    }
    if ((ins->op == _PyJIT_OP_arith_Eq || ins->op == _PyJIT_OP_arith_Ne) &&
        ins->nargs == 2 && a[0] < k && a[1] < k &&
        ((st->tag[a[0]] == MJ_PEA_TAG_OBJ && !mj_pea_is_obj_tag(st->tag[a[1]])) ||
         (st->tag[a[1]] == MJ_PEA_TAG_OBJ && !mj_pea_is_obj_tag(st->tag[a[0]])))) {
        st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        st->is_const[k] = 1;
        st->cval[k] = (ins->op == _PyJIT_OP_arith_Ne) ? 1 : 0;
        return 1;
    }
    if ((ins->op == _PyJIT_OP_val_BothInlineInt ||
         ins->op == _PyJIT_OP_val_BothInlineFloat ||
         ins->op == _PyJIT_OP_val_FloatOperands) &&
        ins->nargs == 2 && a[0] < k && a[1] < k &&
        ((st->tag[a[0]] == MJ_PEA_TAG_WORD && !mj_pea_is_obj_tag(st->tag[a[1]])) ||
         (st->tag[a[1]] == MJ_PEA_TAG_WORD && !mj_pea_is_obj_tag(st->tag[a[0]])))) {
        st->tag[k] = MJ_PEA_TAG_CONST_BOOL;
        st->is_const[k] = 1;
        st->cval[k] = 0;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_AsObject && ins->nargs == 1 && a[0] < k) {
        if (st->tag[a[0]] == MJ_PEA_TAG_WORD) {
            st->tag[k] = MJ_PEA_TAG_OBJ;
            return 1;
        }
        if (!mj_pea_is_obj_tag(st->tag[a[0]]) && st->is_const[a[0]]) {
            PyValue cw = {(uintptr_t)st->cval[a[0]]};
            if (PyValue_IsObject(cw)) {
                st->is_const[k] = 1;
                st->cval[k] = (int64_t)(uintptr_t)BITS_TO_PTR_MASKED(cw);
            }
            return 1;
        }
    }
    if (ins->op == _PyJIT_OP_val_ExactBool && ins->nargs == 1 &&
        a[0] < k && !mj_pea_is_obj_tag(st->tag[a[0]]) && st->is_const[a[0]]) {
        PyValue cw = {(uintptr_t)st->cval[a[0]]};
        int is_b = PyValue_IsObject(cw) &&
            (BITS_TO_PTR_MASKED(cw) == Py_True || BITS_TO_PTR_MASKED(cw) == Py_False);
        st->is_const[k] = 1;
        st->cval[k] = is_b;
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_BoolIsTrue && ins->nargs == 1 &&
        a[0] < k && !mj_pea_is_obj_tag(st->tag[a[0]]) && st->is_const[a[0]]) {
        PyValue cw = {(uintptr_t)st->cval[a[0]]};
        if (PyValue_IsObject(cw)) {
            PyObject *co = BITS_TO_PTR_MASKED(cw);
            if (co == Py_True || co == Py_False) {
                st->is_const[k] = 1;
                st->cval[k] = (co == Py_True) ? 1 : 0;
            }
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1 && a[0] < k) {
        if (st->tag[a[0]] == MJ_PEA_TAG_WORD) {
            if (st->retired || st->bs.pending_dups >= MJ_PEA_MAX_ALIASES) return 0;
            st->sole_dup_ref = (st->bs.pending_dups == 0 && st->ndetached == 0)
                ? (int32_t)k : -1;
            st->tag[k] = MJ_PEA_TAG_WORD;
            st->word_src[k] = -2;
            st->bs.pending_dups++;
            return 1;
        }
        if (!mj_pea_is_obj_tag(st->tag[a[0]]) && st->is_const[a[0]]) {
            st->is_const[k] = 1;
            st->cval[k] = st->cval[a[0]];
        }
    }
    int orc = (ctx->kind == MJ_PEA_KIND_TUPLE) ? mj_pea_tuple_step_obj(st, k)
            : (ctx->kind == MJ_PEA_KIND_LIST)  ? mj_pea_list_step_obj(st, k)
                                               : mj_pea_inst_step_obj(st, k);
    if (orc != 0) return orc > 0 ? 1 : 0;

    if (ins->op == _PyJIT_OP_own_Close) {
        return mj_pea_step_close(st, k);
    }
    if (ins->op == _PyJIT_OP_own_RetireFixed ||
        ins->op == _PyJIT_OP_own_RetireFrame) {
        return mj_pea_step_retire_frame(st, k);
    }
    return mj_pea_step_guard_or_other(st, k);
}

static uint64_t
mj_pea_init_pre_start_unc(const MJPeaCtx *ctx, const _PyJitIR *ir,
                          uint32_t start_k, uint8_t *ref_unc)
{
    MJBlockSlotMasks ism = _PyMethodCfg_SlotMasks(
        ctx->m, jit_block_id((int32_t)ctx->init_bid));
    uint64_t cur = ism.uncounted | ism.ints | ism.floats;
    if ((ctx->kind == MJ_PEA_KIND_LIST && ctx->is_inline_shape) ||
        (ctx->kind == MJ_PEA_KIND_TUPLE && ctx->prod_bid != ctx->init_bid))
    {
        /* Inline list/tuple allocation blocks between prod_bid and init_bid
         * run no Python and write no local slots; init_bid's own post-pub_k
         * close is what cleared always_uncounted_slots in dom_opt. */
        MJBlockSlotMasks psm = _PyMethodCfg_SlotMasks(
            ctx->m, jit_block_id((int32_t)ctx->prod_bid));
        cur |= psm.uncounted | psm.ints | psm.floats;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint64_t lmask = (ctx->nfixed >= MJ_DOM_MAX_SLOTS)
        ? ~0ULL : ((1ULL << ctx->nfixed) - 1ULL);
    uint32_t limit = start_k < sp.n ? start_k : sp.n;
    for (uint32_t k = 0; k < limit; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
                (cur & (1ULL << sl)) != 0 && ref_unc != NULL)
            {
                ref_unc[k] = 1;
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS) {
                _PyJitRef vr = _PyJitSpan_Operands(sp, ins)[1];
                int vr_unc = ((int32_t)vr != ctx->tw_k &&
                              (int32_t)vr != ctx->to_k &&
                              vr < k &&
                              ((ref_unc != NULL && ref_unc[vr]) ||
                               _PyMethodOpt_InsResultIsUncounted(&sp.ins[vr])));
                if (vr_unc) {
                    cur |= (1ULL << sl);
                }
                else {
                    cur &= ~(1ULL << sl);
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            _PyJitRef a0 = (ins->nargs >= 1) ? _PyJitSpan_Operands(sp, ins)[0]
                                             : _PyJIT_NO_REF;
            if (a0 >= k || ref_unc == NULL || !ref_unc[a0]) {
                cur &= ~lmask;
            }
            continue;
        }
        if (mj_ins_may_write_frame_slots(ir, ins)) {
            cur = 0;
        }
        else if ((_PyJit_Ops[ins->op].effects & _PyJIT_EFFECT_runs_python) != 0) {
            cur &= ~lmask;
        }
        if (ref_unc != NULL && _PyMethodOpt_InsResultIsUncounted(ins)) {
            ref_unc[k] = 1;
        }
    }
    return cur;
}

static int
mj_pea_classify_block(MJPeaCtx *ctx, MJPeaBlk *rb,
                      uint8_t *tag, uint8_t *is_const, int64_t *cval,
                      _PyJitRef *g_oref, int64_t *g_oval, int32_t *g_ogidx,
                      int record_exits)
{
    JitBlockId bid = jit_block_id((int32_t)rb->bid);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(ctx->m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    int64_t afb_off_s[256];
    uint8_t has_afb_s[256];
    int8_t word_src_s[256];
    uint16_t word_gen_s[256];
    uint8_t dup_used_s[256];
    uint8_t ref_unc_s[256];
    uint8_t is_fresh_s[256];
    uint16_t load_gen_s[256];
    int64_t *afb_off = NULL;
    uint8_t *has_afb = NULL;
    int8_t *word_src = nins <= 256 ? word_src_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins);
    uint16_t *word_gen = nins <= 256 ? word_gen_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins * sizeof(uint16_t));
    uint8_t *dup_used = nins <= 256 ? dup_used_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins);
    uint8_t *ref_unc = nins <= 256 ? ref_unc_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins);
    uint8_t *is_fresh = nins <= 256 ? is_fresh_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins);
    uint16_t *load_gen = nins <= 256 ? load_gen_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins * sizeof(uint16_t));
    if (word_src == NULL || word_gen == NULL || dup_used == NULL ||
        ref_unc == NULL || is_fresh == NULL || load_gen == NULL) return 0;
    memset(word_src, -1, nins);
    memset(word_gen, 0, nins * sizeof(uint16_t));
    memset(dup_used, 0, nins);
    memset(ref_unc, 0, nins);
    memset(is_fresh, 0, nins);
    memset(load_gen, 0, nins * sizeof(uint16_t));
    rb->first_ext_mut_k = -1;
    if (ctx->kind == MJ_PEA_KIND_INST) {
        afb_off = nins <= 256 ? afb_off_s
            : _PyJitZone_Alloc(&ctx->m->zone, nins * sizeof(int64_t));
        has_afb = nins <= 256 ? has_afb_s
            : _PyJitZone_Alloc(&ctx->m->zone, nins);
        if (afb_off == NULL || has_afb == NULL) return 0;
        memset(afb_off, 0, nins * sizeof(int64_t));
        memset(has_afb, 0, nins);
        for (uint32_t k = 0; k < nins; k++) {
            g_oref[k] = _PyJIT_NO_REF;
            g_oval[k] = 0;
            g_ogidx[k] = -1;
        }
    }
    memset(tag, 0, nins);
    memset(is_const, 0, nins);
    memset(cval, 0, nins * sizeof(int64_t));
    if (rb->bid == ctx->init_bid) {
        (void)mj_pea_init_pre_start_unc(ctx, ir, rb->start_k, ref_unc);
    }
    for (uint32_t k = 0; k < rb->start_k && k < nins; k++) {
        if (sp.ins[k].op == _PyJIT_OP_core_Const) {
            is_const[k] = 1;
            cval[k] = sp.ins[k].imm;
        }
        if (_PyMethodOpt_InsResultIsUncounted(&sp.ins[k])) {
            ref_unc[k] = 1;
        }
    }
    if (rb->bid == ctx->init_bid) {
        if (ctx->kind == MJ_PEA_KIND_INST) {
            tag[ctx->tw_k] = MJ_PEA_TAG_WORD;
            word_src[ctx->tw_k] = 0;
            tag[ctx->to_k] = MJ_PEA_TAG_WORD;
            word_src[ctx->to_k] = -1;
        }
        else {
            tag[ctx->tw_k] = MJ_PEA_TAG_WORD;
            word_src[ctx->tw_k] = -1;
            is_const[ctx->tw_k] = 0;
            if (ctx->kind == MJ_PEA_KIND_TUPLE && ctx->to_k >= 0) {
                tag[ctx->to_k] = MJ_PEA_TAG_OBJ;
                is_const[ctx->to_k] = 0;
            }
        }
    }
    MJPeaStep st = {
        .ctx = ctx, .rb = rb, .bid = bid, .ir = ir, .sp = sp,
        .tag = tag, .is_const = is_const, .cval = cval,
        .word_src = word_src, .word_gen = word_gen, .dup_used = dup_used,
        .ref_unc = ref_unc, .load_gen = load_gen,
        .afb_off = afb_off, .has_afb_off = has_afb,
        .guard_off_ref = g_oref, .guard_off_val = g_oval,
        .guard_off_gidx = g_ogidx, .record_exits = record_exits,
        .bs = rb->in, .sole_dup_ref = -1,
        .pending_close_defer_cw = UINT32_MAX,
        .last_shape_guard_idx = -1,
        .active_recipe_k = -1, .recipe_off = -1, .recipe_shape_to = -1,
    };
    for (uint32_t k = rb->start_k; k < nins; k++) {
        if (!mj_pea_step_ins(&st, k)) {
            return 0;
        }
        if (!st.retired) {
            mj_pea_track_fresh_ref(sp, k, &st.bs.fresh_tpls, is_fresh);
            if (tag[k] == MJ_PEA_TAG_NONE && rb->first_ext_mut_k < 0 &&
                mj_pea_ins_is_ext_mut(ir, sp, k, is_fresh))
            {
                rb->first_ext_mut_k = (int32_t)k;
            }
        }
    }
    for (uint32_t k = 0; k < nins; k++) {
        if (mj_pea_is_obj_tag(tag[k]) &&
            mj_ref_used_by_term(ctx->m, bid, (_PyJitRef)k)) {
            return 0;
        }
    }
    if (st.pending_close_defer_cw != UINT32_MAX) {
        return 0;
    }
    rb->out = st.bs;
    rb->retired = st.retired;
    if (st.primary_in_ssa && !st.retired) {
        return 0;
    }
    if (st.has_close_guard) {
        rb->cg_loc_kind = st.cg_loc_kind;
        rb->cg_loc_idx = st.cg_loc_idx;
        rb->cg_shape = st.cg_shape;
        rb->cg_filled = st.cg_filled;
        rb->cg_norder = st.cg_norder;
        memcpy(rb->cg_order, st.cg_order, sizeof(rb->cg_order));
    }
    if (ctx->entered_loop_hdr && ctx->kind == MJ_PEA_KIND_INST &&
        rb->need_clone && (rb->bid == ctx->prod_bid || rb->is_loop_retire)) {
        if (st.retired || st.bs.cleared || st.bs.departed ||
            st.bs.alias_live != 0 || st.bs.pending_dups != 0 ||
            st.bs.loc_kind != MJ_PEA_LOC_FRAME ||
            st.bs.loc_idx != ctx->loop_local_slot ||
            (record_exits &&
             !mj_pea_inst_init_overwrites_cleanly(ctx, ctx->loop_local_slot))) {
            return 0;
        }
        rb->is_loop_retire = 1;
        rb->retired = 1;
        rb->ret_filled_mask = st.bs.filled;
        return 1;
    }
    if (!st.retired && record_exits) {
        return mj_pea_follow_succs(ctx, rb, bid, nins, is_const, cval, &st.bs);
    }
    return 1;
}

/* ---- Unified Block Rebuilder (Tuple, List, Instance) ---- */

static int
mj_pea_inst_emit_off_guard(MJPeaCtx *ctx, JitBlockId bid,
                           _PyJitIR *nir, _PyJitRef mapped_off,
                           int64_t expected_off, int32_t shape_guard_idx)
{
    if (shape_guard_idx < 0 ||
        (uint16_t)shape_guard_idx >= _PyMethodCfg_NumGuards(ctx->m, bid)) {
        return -1;
    }
    MJTarget tgt_bid = _PyMethodCfg_GuardTargetEx(ctx->m, bid,
                                                  (uint16_t)shape_guard_idx);
    int ng = _PyMethodCfg_AddGuardTarget(ctx->m, bid, tgt_bid);
    if (ng < 0) return -1;
    int found = 0;
    for (int ei = 0; ei < ctx->nexits; ei++) {
        if (ctx->exits[ei].bid == (uint32_t)bid.v &&
            ctx->exits[ei].guard_idx == (uint16_t)shape_guard_idx) {
            if (ctx->nexits >= MJ_PEA_MAX_EXITS) return -1;
            MJPeaExit copy = ctx->exits[ei];
            copy.guard_idx = (uint16_t)ng;
            ctx->exits[ctx->nexits++] = copy;
            found = 1;
            break;
        }
    }
    if (!found) return -1;
    _PyJitRef ocr = mj_pea_emit_const(nir, _PyJIT_REP_I64, expected_off);
    _PyJitRef eq_a[2] = { mapped_off, ocr };
    _PyJitIns eq = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef eqr = _PyJitIR_Emit(nir, &eq, eq_a);
    _PyJitIns gd = {
        .op = _PyJIT_OP_core_Guard, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = (uint16_t)ng, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitIR_Emit(nir, &gd, &eqr);
    return 0;
}

static int
mj_pea_rebuild_close_defer_or_guard(MJPeaCtx *ctx, MJPeaBlk *rb, JitBlockId bid,
                                    const _PyJitIR *old_ir, JitInsSpan old_sp,
                                    JitRewriter *rw, uint32_t k,
                                    int is_guard, uint32_t next_w)
{
    (void)old_sp;
    MJMethod *m = ctx->m;
    uint32_t close_w = UINT32_MAX;
    if (is_guard) {
        int32_t cw_i = mj_close_ip_word(m, old_ir, k, NULL, NULL);
        close_w = (cw_i >= 0) ? (uint32_t)cw_i : UINT32_MAX;
        if (close_w >= m->nwords) {
            int32_t bpw = _PyMethodCfg_PyWord(m, bid);
            if (bpw < 0 || (uint32_t)bpw >= m->nwords) {
                return -1;
            }
            close_w = (uint32_t)bpw;
        }
    }
    JitCloseGroup g = {
        .first = k,
        .end = k + 1,
        .mode = JIT_CLOSE_NODRAIN,
        .origin_word = close_w,
        .resume_word = is_guard ? next_w : UINT32_MAX,
    };
    uint16_t ng = _PyJIT_NO_SNAP;
    if (_PyMethodCfg_EmitCloseGroup(m, bid, rw, &g, &ng) < 0) {
        return -1;
    }
    if (!is_guard) {
        return 0;
    }
    MJPeaExit ex;
    memset(&ex, 0, sizeof(ex));
    ex.bid = rb->bid;
    ex.guard_idx = ng;
    ex.exit_tgt = _PyMethodCfg_GuardTargetEx(m, bid, ng).raw;
    ex.loc_kind = rb->cg_loc_kind;
    ex.loc_idx = rb->cg_loc_idx;
    ex.oom_clear_locals = rb->oom_clear_locals;
    if (ctx->kind == MJ_PEA_KIND_INST) {
        ex.cur_shape = rb->cg_shape;
        ex.filled_mask = rb->cg_filled;
        ex.norder = rb->cg_norder;
        memcpy(ex.order, rb->cg_order, sizeof(ex.order));
    }
    return mj_pea_add_exit(ctx, &ex) ? 0 : -1;
}

static void
mj_pea_emit_virtual_close(const MJPeaCtx *ctx, const MJPeaBlk *rb,
                          JitBlockId bid, JitRewriter *rw,
                          const uint16_t *slot_tpl, uint8_t all_mask,
                          uint8_t transferred_mask, uint32_t k,
                          const _PyJitIns *ins)
{
    /* Virtual-object own.Close retires scalarized fields; tuples skip slots
     * already moved via transferred_mask, while lists and instances clear
     * their TplSlots so cold exits cannot double-close. Multi-slot draining
     * closes defer finalizer draining until all elements have been decref'd
     * in reverse order, matching container tp_dealloc semantics. */
    MJMethod *m = ctx->m;
    _PyJitIR *nir = _PyJitRw_OutIR(rw);
    uint8_t cmask = (ctx->kind == MJ_PEA_KIND_INST)
        ? rb->ret_filled_mask : (uint8_t)(all_mask & ~transferred_mask);
    int clear_tpl = (ctx->kind != MJ_PEA_KIND_TUPLE);
    JitCloseMode cmode = mj_ins_close_mode(ins);
    int ncloses = (ctx->kind == MJ_PEA_KIND_INST) ? 1 : 0;
    for (int i = 0; i < ctx->n; i++) {
        if (cmask & (1u << i)) {
            ncloses++;
        }
    }
    int defer_drain = (ncloses > 1 && _PyJitClose_ModeDrains(cmode));
    JitCloseMode elem_mode = (defer_drain || !_PyJitClose_ModeDrains(cmode))
        ? JIT_CLOSE_NODRAIN : JIT_CLOSE_DRAINING;
    JitLocId saved_loc = _PyJitIR_CurLoc(nir);
    if (ncloses > 1 && m->loctab != NULL) {
        /* Multiple element closes drop the original single-close CLOSE_TAIL
         * tag and publish Frame.instr_ptr explicitly before DrainFinalizers. */
        const JitLocEntry *orig_e = _PyJitLocTable_Get(m->loctab, saved_loc);
        if (orig_e != NULL && orig_e->kind == (uint8_t)JIT_LOC_CLOSE_TAIL) {
            JitLocEntry body_e = *orig_e;
            body_e.kind = (uint8_t)JIT_LOC_BODY;
            body_e.aux = JIT_LOC_NO_AUX;
            JitLocId bid_loc = _PyJitLocTable_Append(m->loctab, &body_e);
            if (bid_loc != JIT_LOC_NONE) {
                _PyJitIR_SetCurLoc(nir, bid_loc);
            }
        }
    }
    const uint8_t *rorder = (ctx->kind == MJ_PEA_KIND_INST)
        ? ctx->inst_retire_order : NULL;
    int32_t cls_tpl = (ctx->kind == MJ_PEA_KIND_INST)
        ? (int32_t)ctx->cls_tpl : -1;
    uint32_t cw = UINT32_MAX;
    uint32_t drain_rw = UINT32_MAX;
    if (defer_drain) {
        uint8_t has_res = 0;
        uint32_t res_w = 0;
        int32_t cw_i = mj_close_ip_word(m, _PyMethodCfg_BlockIR(m, bid),
                                        k, &has_res, &res_w);
        cw = (cw_i >= 0) ? (uint32_t)cw_i : UINT32_MAX;
        int32_t bpw = _PyMethodCfg_PyWord(m, bid);
        if (cw >= m->nwords && bpw >= 0) {
            cw = (uint32_t)bpw;
        }
        if (has_res && res_w < m->nwords) {
            drain_rw = res_w;
        }
        else if (cw < m->nwords) {
            int h = IR_HANDLER(m->words[cw]);
            if ((_PyIR_FormatOf(h)->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) == 0 &&
                _PyIR_HandlerFamily[h] != IR_FAMILY_Return)
            {
                uint32_t nw = cw + (uint32_t)_PyIR_WordLength(m->words[cw]);
                if (nw < m->nwords) {
                    drain_rw = nw;
                }
            }
        }
    }
    _PyJitRef last_close = mj_pea_emit_vobj_teardown(
        m, nir, ctx->n, cmask, slot_tpl, rorder, cls_tpl, elem_mode, clear_tpl,
        defer_drain ? MJ_PEA_DRAIN_INLINE : MJ_PEA_DRAIN_NONE, cw, drain_rw);
    _PyJitIR_SetCurLoc(nir, saved_loc);
    if (ncloses == 1) {
        _PyJitRw_Alias(rw, k, last_close);
    }
}

static void
mj_pea_emit_inst_loop_retire(const MJPeaCtx *ctx, const MJPeaBlk *rb,
                             JitBlockId bid, _PyJitIR *nir,
                             const uint16_t *slot_tpl)
{
    MJMethod *m = ctx->m;
    int32_t bpw = _PyMethodCfg_PyWord(m, bid);
    int32_t ipw = _PyMethodCfg_PyWord(m, jit_block_id((int32_t)ctx->init_bid));
    uint32_t cw = (bpw >= 0 && (uint32_t)bpw < m->nwords)
        ? (uint32_t)bpw
        : ((ipw >= 0 && (uint32_t)ipw < m->nwords)
               ? (uint32_t)ipw : UINT32_MAX);
    (void)mj_pea_emit_vobj_teardown(
        m, nir, ctx->n, rb->ret_filled_mask, slot_tpl, ctx->inst_retire_order,
        (int32_t)ctx->cls_tpl, MJ_CLOSE_NODRAIN, 1,
        MJ_PEA_DRAIN_INLINE, cw, UINT32_MAX);
}

static int
mj_pea_rebuild_jump_warm_backedge(MJPeaCtx *ctx, const MJPeaBlk *rb)
{
    MJMethod *m = ctx->m;
    JitBlockId rbid = jit_block_id((int32_t)rb->bid);
    JitBlockId jw_succ = _PyMethodCfg_Succ(m, rbid, 0);
    int32_t cold_jw_bid = rb->jw_orig_bid;
    if (cold_jw_bid < 0) {
        JitBlockId cjbid = _PyMethodCfg_AddBlockFrom(m, -1, 1, rbid);
        if (!jit_block_is_valid(cjbid)) {
            return -1;
        }
        _PyMethodCfg_SetJumpWarm(
            m, cjbid, jit_block_id(rb->jw_orig_succ),
            rb->jw_word, rb->jw_target, rb->jw_site);
        cold_jw_bid = cjbid.v;
    }
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, (int32_t)rb->bid, rb->jw_word,
                        MJ_FRAME_LIVE, NULL);
    _PyJitRef ts = _PyMethodJit_BeThread(&pbe);
    _PyJitRef eb = _PyMethodJit_BeLoadFieldCached(
        &pbe, ts, JIT_FIELD(Thread_eval_breaker), _PyJIT_REP_I64, -1);
    _PyJitRef masked = _PyMethodJit_BeEmitBinop(
        &pbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, eb,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64,
                             (int64_t)_PY_EVAL_EVENTS_MASK));
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        &pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, masked,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 0));
    uint16_t ng = _PyMethodCfg_NumGuards(m, rbid);
    if (_PyMethodJit_BeEmitGuard(&pbe, ok, cold_jw_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(m, rbid, jw_succ);
    if (!mj_pea_record_exit_state(ctx, rb->bid, &rb->out, ng,
                                  cold_jw_bid, 0)) {
        return -1;
    }
    ctx->exits[ctx->nexits - 1].oom_clear_locals = rb->oom_clear_locals;
    return 0;
}

/* Rewrite one verified region block `rb` in place, replacing virtual object
 * allocations and field/element accesses with `slot_tpl[]` scalar operations.
 * `transferred_mask` marks tuple elements whose own.Dup moved directly to a
 * consumer so retirement closes skip them without double-closing. */
static int
mj_pea_rebuild_block(MJPeaCtx *ctx, MJPeaBlk *rb, const uint16_t *slot_tpl,
                     uint8_t transferred_mask)
{
    MJMethod *m = ctx->m;
    JitBlockId bid = jit_block_id((int32_t)rb->bid);
    const _PyJitIR *old_ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan old_sp = _PyJitIR_Span(old_ir);
    int32_t bpw = _PyMethodCfg_PyWord(m, bid);
    uint32_t old_n = old_sp.n;
    if (old_n == 0) {
        /* Empty-IR region blocks still require external-entry locking, loop
         * retirement closes, and JUMP_WARM poll lowering. */
        if (rb->bid != ctx->init_bid && bpw >= 0) {
            (void)_PyMethodCfg_MarkNoExtEntry(m, bid);
            int32_t eb = m->winfo[bpw].entry_block;
            if (eb >= 0) {
                (void)_PyMethodCfg_MarkNoExtEntry(m, jit_block_id(eb));
            }
            _PyMethodJit_HoistBodyGate(m, rb->bid, ctx->gate_host_bid);
        }
        if (rb->is_loop_retire && ctx->kind == MJ_PEA_KIND_INST) {
            _PyJitIR *rnir = _PyJitIR_New(&m->zone, 0);
            if (rnir == NULL) return -1;
            _PyJitIR_SetLocTab(rnir, m->loctab);
            _PyJitIR_SetCurLoc(rnir, mj_block_default_loc(m, bid));
            mj_pea_emit_inst_loop_retire(ctx, rb, bid, rnir, slot_tpl);
            _PyMethodCfg_ReplaceIR(m, bid, rnir);
        }
        if (rb->is_jump_warm_backedge) {
            return mj_pea_rebuild_jump_warm_backedge(ctx, rb);
        }
        return 0;
    }

    /* Re-run classification in rewrite mode (record_exits=0) to recover exact
     * per-instruction tags, folded constants, and instance offset-guard
     * anchors without mutating ctx->exits. */
    uint8_t *tag = _PyJitZone_Alloc(&m->zone, (size_t)old_n);
    uint8_t *is_const = _PyJitZone_Alloc(&m->zone, (size_t)old_n);
    int64_t *cval = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int64_t));
    _PyJitRef *g_oref = NULL;
    int64_t *g_oval = NULL;
    int32_t *g_ogidx = NULL;
    if (ctx->kind == MJ_PEA_KIND_INST) {
        g_oref = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
        g_oval = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int64_t));
        g_ogidx = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int32_t));
        if (g_oref == NULL || g_oval == NULL || g_ogidx == NULL) return -1;
    }
    if (tag == NULL || is_const == NULL || cval == NULL ||
        !mj_pea_classify_block(ctx, rb, tag, is_const, cval,
                               g_oref, g_oval, g_ogidx, 0)) {
        return -1;
    }
    if (!rb->retired && _PyMethodCfg_TermKind(m, bid) == MJ_TERM_BRANCH) {
        _PyJitRef cond = _PyMethodCfg_TermBranch(m, bid)->cond;
        int32_t expected_cbs = (cond < old_n && is_const[cond])
            ? (cval[cond] ? _PyMethodCfg_SuccTarget(m, bid, 0).raw
                          : _PyMethodCfg_SuccTarget(m, bid, 1).raw) : -1;
        assert(rb->const_branch_succ == expected_cbs);
        if (rb->const_branch_succ != -1 && rb->const_branch_succ != expected_cbs) {
            return -1;
        }
    }
    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_REBUILD);
    if (rw == NULL) {
        return -1;
    }
    _PyJitIR *nir = _PyJitRw_OutIR(rw);
    /* Seal non-init blocks against external interpreter entry so no path can
     * jump into scalarized code without passing through init_bid. */
    if (rb->bid != ctx->init_bid && bpw >= 0) {
        (void)_PyMethodCfg_MarkNoExtEntry(m, bid);
        int32_t eb = m->winfo[bpw].entry_block;
        if (eb >= 0) {
            (void)_PyMethodCfg_MarkNoExtEntry(m, jit_block_id(eb));
        }
        _PyMethodJit_HoistBodyGate(m, rb->bid, ctx->gate_host_bid);
    }

    JitLocId def_loc = mj_block_default_loc(m, bid);
    uint8_t all_mask = (uint8_t)((1u << ctx->n) - 1u);
    for (uint32_t k = 0; k < old_n; k++) {
        JitLocId kloc = _PyJitIR_InsLoc(old_ir, k);
        _PyJitIR_SetCurLoc(nir, kloc != JIT_LOC_NONE ? kloc : def_loc);
        const _PyJitIns *ins = &old_sp.ins[k];
        if (ctx->kind == MJ_PEA_KIND_INST && rb->bid == ctx->init_bid) {
            /* In init_bid, zero all scalar attribute TplSlots at allocation
             * time and stash the class reference in ctx->cls_tpl so both
             * retirement and cold materialization have a valid owner. */
            if ((int32_t)k == ctx->tw_k) {
                _PyJitRef zr = mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0);
                for (int i = 0; i < ctx->n; i++) {
                    mj_pea_emit_tpl_store(nir, slot_tpl[i], zr);
                }
                _PyJitRw_Alias(rw, k, zr);
                continue;
            }
            if ((int32_t)k == ctx->to_k) {
                _PyJitRw_Alias(rw, k, mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0));
                continue;
            }
            if ((int32_t)k == ctx->old_cls_close_k) {
                const _PyJitRef *oa = _PyJitSpan_Operands(old_sp, ins);
                _PyJitRef cv = (oa[0] < old_n) ? _PyJitRw_MapRef(rw, oa[0]) : oa[0];
                mj_pea_emit_tpl_store(nir, ctx->cls_tpl, cv);
                continue;
            }
        }
        if (k < rb->start_k) {
            if (_PyJitRw_Clone(rw, k) == _PyJIT_NO_REF) {
                _PyJitRw_Abort(rw);
                return -1;
            }
            continue;
        }
        if ((int32_t)k == rb->close_k) {
            mj_pea_emit_virtual_close(ctx, rb, bid, rw, slot_tpl, all_mask,
                                      transferred_mask, k, ins);
            continue;
        }
        if (ctx->kind == MJ_PEA_KIND_INST &&
            g_oref[k] != _PyJIT_NO_REF && g_ogidx[k] >= 0) {
            /* Guard the dynamic AttrEntry_offset against the scalarized slot
             * offset before dropping the AddressAt that consumed it. */
            if (mj_pea_inst_emit_off_guard(ctx, bid, nir,
                                           _PyJitRw_MapRef(rw, g_oref[k]),
                                           g_oval[k], g_ogidx[k]) < 0) {
                _PyJitRw_Abort(rw);
                return -1;
            }
            continue;
        }
        if ((int32_t)k == rb->clr_store_k ||
            tag[k] == MJ_PEA_TAG_OBJ || tag[k] == MJ_PEA_TAG_AUX_OBJ ||
            tag[k] == MJ_PEA_TAG_DROP || mj_pea_decode_islot(tag[k], NULL)) {
            continue;
        }
        if (tag[k] == MJ_PEA_TAG_WORD || tag[k] == MJ_PEA_TAG_CONST_WORD0) {
            _PyJitRw_Alias(rw, k, mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0));
            continue;
        }
        if (tag[k] >= MJ_PEA_TAG_CONST_PTR && tag[k] <= MJ_PEA_TAG_CONST_BOOL) {
            uint8_t rep = (tag[k] == MJ_PEA_TAG_CONST_PTR)  ? _PyJIT_REP_PTR :
                          (tag[k] == MJ_PEA_TAG_CONST_SIZE) ? _PyJIT_REP_SIZE :
                          (tag[k] == MJ_PEA_TAG_CONST_I64)  ? _PyJIT_REP_I64 :
                                                              _PyJIT_REP_BOOL;
            _PyJitRw_Alias(rw, k, mj_pea_emit_const(nir, rep, cval[k]));
            continue;
        }
        int ai = -1;
        if (mj_pea_decode_load(tag[k], &ai)) {
            _PyJitRw_Alias(rw, k, mj_pea_emit_tpl_load(nir, slot_tpl[ai]));
            continue;
        }
        if (mj_pea_decode_init(tag[k], &ai)) {
            const _PyJitRef *oa = _PyJitSpan_Operands(old_sp, ins);
            _PyJitRef nv = (oa[1] < old_n) ? _PyJitRw_MapRef(rw, oa[1]) : oa[1];
            mj_pea_emit_tpl_store(nir, slot_tpl[ai], nv);
            _PyJitRw_Alias(rw, k, mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0));
            continue;
        }
        if (mj_pea_decode_swap(tag[k], &ai)) {
            /* Load the displaced old attribute/element value into map[k]
             * before overwriting slot_tpl[ai] with the new value. */
            const _PyJitRef *oa = _PyJitSpan_Operands(old_sp, ins);
            _PyJitRef vsrc = oa[ins->nargs - 1];
            _PyJitRef nv = (vsrc < old_n) ? _PyJitRw_MapRef(rw, vsrc) : vsrc;
            _PyJitRw_Alias(rw, k, mj_pea_emit_tpl_load(nir, slot_tpl[ai]));
            mj_pea_emit_tpl_store(nir, slot_tpl[ai], nv);
            continue;
        }
        if (tag[k] == MJ_PEA_TAG_CLOSE_DEFER ||
            tag[k] == MJ_PEA_TAG_CLOSE_GUARD) {
            if (mj_pea_rebuild_close_defer_or_guard(
                    ctx, rb, bid, old_ir, old_sp, rw, k,
                    tag[k] == MJ_PEA_TAG_CLOSE_GUARD, (uint32_t)cval[k]) < 0) {
                _PyJitRw_Abort(rw);
                return -1;
            }
            continue;
        }
        if (ctx->kind == MJ_PEA_KIND_TUPLE && rb->retired &&
            transferred_mask != 0 && ins->op == _PyJIT_OP_own_Dup) {
            /* Consumer dup for a transferred tuple element: reuse the loaded
             * element ref directly instead of duping and closing at retire. */
            int elided = 0;
            for (int ei = 0; ei < ctx->n; ei++) {
                if ((transferred_mask & (1u << ei)) &&
                    rb->elem_dup_k[ei] == (int32_t)k && rb->elem_k[ei] >= 0) {
                    _PyJitRw_Alias(rw, k,
                                   _PyJitRw_MapRef(rw, (_PyJitRef)rb->elem_k[ei]));
                    elided = 1;
                    break;
                }
            }
            if (elided) continue;
        }
        if (ins->op == _PyJIT_OP_core_Guard && ins->nargs == 1) {
            _PyJitRef cond = _PyJitSpan_Operands(old_sp, ins)[0];
            if (cond < k && ((tag[cond] == MJ_PEA_TAG_CONST_BOOL && cval[cond] != 0) ||
                             (is_const[cond] && cval[cond] != 0))) {
                continue;
            }
        }
        if ((int32_t)k == rb->retire_fixed_k) {
            /* Fixed-slot overwrite retires the scalarized object immediately
             * BEFORE instruction `k` (own.RetireFixed) executes, draining
             * queued finalizers once before own.RetireFixed closes remaining
             * locals on the retired frame. */
            uint8_t cmask = (ctx->kind == MJ_PEA_KIND_INST)
                ? rb->ret_filled_mask : (uint8_t)(all_mask & ~transferred_mask);
            int clear_tpl = (ctx->kind != MJ_PEA_KIND_TUPLE);
            const uint8_t *rorder = (ctx->kind == MJ_PEA_KIND_INST)
                ? ctx->inst_retire_order : NULL;
            int32_t cls_tpl = (ctx->kind == MJ_PEA_KIND_INST)
                ? (int32_t)ctx->cls_tpl : -1;
            (void)mj_pea_emit_vobj_teardown(
                m, nir, ctx->n, cmask, slot_tpl, rorder, cls_tpl,
                MJ_CLOSE_NODRAIN, clear_tpl, MJ_PEA_DRAIN_BARE,
                UINT32_MAX, UINT32_MAX);
        }
        if (_PyJitRw_Clone(rw, k) == _PyJIT_NO_REF) {
            _PyJitRw_Abort(rw);
            return -1;
        }
    }
    if (rb->is_loop_retire && ctx->kind == MJ_PEA_KIND_INST) {
        _PyJitIR_SetCurLoc(nir, def_loc);
        mj_pea_emit_inst_loop_retire(ctx, rb, bid, nir, slot_tpl);
    }
    if (mj_pea_finish_rebuild(m, bid, rw, rb->const_branch_succ) < 0) {
        return -1;
    }
    if (rb->is_jump_warm_backedge) {
        return mj_pea_rebuild_jump_warm_backedge(ctx, rb);
    }
    return 0;
}

/* ---- Adapter 1: Tuple Parse + Cold Materialization + Commit ---- */

static int
mj_pea_tuple_parse_init(MJPeaCtx *ctx, uint32_t prod_bid)
{
    MJMethod *m = ctx->m;
    JitBlockId pbid = jit_block_id((int32_t)prod_bid);
    if (_PyMethodCfg_IsCold(m, pbid) ||
        _PyMethodCfg_TermKind(m, pbid) != MJ_TERM_CASES) {
        return 0;
    }
    const MJTermCases *ptc = _PyMethodCfg_TermCases(m, pbid);
    if (ptc->call_op != _PyJIT_OP_obj_AllocTuple ||
        ptc->ncases != 2 || ptc->call_nargs != 1 || ptc->drain_after) {
        return 0;
    }
    JitInsSpan psp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, pbid));
    _PyJitRef nref = ptc->call_args[0];
    if (nref >= psp.n || psp.ins[nref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t n = psp.ins[nref].imm;
    int32_t init_bid = _PyMethodCfg_Succ(m, pbid, 0).v;
    int16_t t_slot = ptc->payload_slot[0];
    if (n < 1 || n > MJ_PEA_MAX_ELEMS || init_bid < 0 ||
        (uint32_t)init_bid == prod_bid ||
        _PyMethodCfg_IsCold(m, jit_block_id(init_bid)) ||
        t_slot < 0 || t_slot >= 64 || ctx->pred_count[init_bid] != 1 ||
        ctx->is_entry_blk[init_bid] ||
        m->plan.max_tpl_slots + (uint32_t)n > MJ_EBB_MAX_TPL) {
        return 0;
    }

    JitBlockId ibid = jit_block_id(init_bid);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, ibid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int32_t tw_k = -1, to_k = -1, track_k = -1, pub_k = -1, dead_tpl_k = -1;
    int32_t dead_tpl_clear_k = -1;
    int16_t dead_tpl_slot = -1;
    int dead_tpl_cleared = 0;
    int32_t init_k[MJ_PEA_MAX_ELEMS] = {-1, -1, -1, -1};
    uint8_t init_loc_kind = MJ_PEA_LOC_NONE;
    int16_t init_loc_idx = -1;
    uint64_t cslot_mask = 0;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
    memset(cslot_val, 0, sizeof(cslot_val));

    for (uint32_t k = 0; k < sp.n && pub_k < 0; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        if (tw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) {
            int all_inited = (track_k >= 0 &&
                              (dead_tpl_k < 0 || dead_tpl_cleared));
            for (int i = 0; all_inited && i < n; i++) {
                if (init_k[i] < 0) {
                    all_inited = 0;
                }
            }
            if (!all_inited) {
                return 0;
            }
            pub_k = (dead_tpl_clear_k > track_k) ? dead_tpl_clear_k : track_k;
            init_loc_kind = MJ_PEA_LOC_TPL;
            init_loc_idx = t_slot;
            break;
        }
        if (ins->op == _PyJIT_OP_tpl_Load && ins->imm == t_slot) {
            if (tw_k >= 0) return 0;
            tw_k = (int32_t)k;
            continue;
        }
        if ((tw_k >= 0 && ins->keeper == (_PyJitRef)tw_k) ||
            (to_k >= 0 && ins->keeper == (_PyJitRef)to_k)) {
            return 0;
        }
        if (tw_k >= 0 && ins->op == _PyJIT_OP_val_AsObject &&
            ins->nargs == 1 && a[0] == (_PyJitRef)tw_k) {
            if (to_k >= 0) return 0;
            to_k = (int32_t)k;
            continue;
        }
        if (to_k >= 0 && ins->op == _PyJIT_OP_obj_InitField &&
            ins->field == _PyJIT_FIELD_Tuple_items && ins->nargs == 2 &&
            a[0] == (_PyJitRef)to_k) {
            if (ins->imm < 0 || ins->imm >= n || init_k[ins->imm] >= 0 ||
                a[1] == (_PyJitRef)tw_k || a[1] == (_PyJitRef)to_k) {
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
            if (track_k >= 0) return 0;
            track_k = (int32_t)k;
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (tw_k >= 0 && a[1] == (_PyJitRef)tw_k) {
                if (sl >= MJ_DOM_MAX_SLOTS ||
                    (dead_tpl_k >= 0 && !dead_tpl_cleared)) {
                    return 0;
                }
                pub_k = (int32_t)k;
                init_loc_kind = MJ_PEA_LOC_FRAME;
                init_loc_idx = (int16_t)sl;
                continue;
            }
            if (sl < MJ_DOM_MAX_SLOTS) {
                if (a[1] < k && sp.ins[a[1]].op == _PyJIT_OP_core_Const) {
                    cslot_mask |= (1ULL << sl);
                    cslot_val[sl] = sp.ins[a[1]].imm;
                }
                else {
                    cslot_mask &= ~(1ULL << sl);
                }
            }
        }
        else if (tw_k >= 0 && ins->op == _PyJIT_OP_tpl_Store &&
                 ins->nargs == 1 && ins->imm >= 0 && ins->imm < 64) {
            if (a[0] == (_PyJitRef)tw_k) {
                int later_frame_pub = 0;
                for (uint32_t j = k + 1; j < sp.n; j++) {
                    int fsl = -1;
                    if (mj_is_cur_frame_slot_store(ir, &sp.ins[j], &fsl) &&
                        _PyJitSpan_Operands(sp, &sp.ins[j])[1] == (_PyJitRef)tw_k) {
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
                a[0] < k && sp.ins[a[0]].op == _PyJIT_OP_core_Const &&
                sp.ins[a[0]].imm == 0) {
                dead_tpl_cleared = 1;
                dead_tpl_clear_k = (int32_t)k;
            }
        }
        else if (dead_tpl_k >= 0 && ins->op == _PyJIT_OP_tpl_Load &&
                 ins->imm == dead_tpl_slot && !dead_tpl_cleared) {
            return 0;
        }
        for (int i = 0; i < ins->nargs; i++) {
            if ((tw_k >= 0 && a[i] == (_PyJitRef)tw_k) ||
                (to_k >= 0 && a[i] == (_PyJitRef)to_k)) {
                return 0;
            }
        }
        if (mj_ins_may_write_frame_slots(NULL, ins)) cslot_mask = 0;
    }
    if (tw_k < 0 || to_k < 0 || pub_k < 0) return 0;
    for (int i = 0; i < n; i++) {
        if (init_k[i] < 0) return 0;
    }
    if (mj_ref_used_by_term(m, ibid, (_PyJitRef)tw_k) ||
        mj_ref_used_by_term(m, ibid, (_PyJitRef)to_k)) {
        return 0;
    }

    ctx->prod_bid = prod_bid;
    ctx->init_bid = (uint32_t)init_bid;
    ctx->n_extra_excl = 0;
    ctx->err_bid = _PyMethodCfg_SuccTarget(m, pbid, 1).raw;
    ctx->res_slot = t_slot;
    ctx->n = (int)n;
    ctx->tw_k = tw_k;
    ctx->to_k = to_k;
    memcpy(ctx->init_k, init_k, sizeof(init_k));
    ctx->track_k = track_k;
    ctx->dead_tpl_store_k = dead_tpl_k;
    ctx->pub_k = pub_k;
    ctx->init_loc_kind = init_loc_kind;
    ctx->init_loc_idx = init_loc_idx;
    ctx->init_cslot_mask = cslot_mask;
    memcpy(ctx->init_cslot_val, cslot_val, sizeof(cslot_val));
    ctx->moved_from_tpl = -1;
    mj_pea_find_gate_and_raise(ctx);
    return 1;
}

static int
mj_pea_tuple_emit_cold_mat(MJPeaCtx *ctx, const uint16_t *elem_tpl,
                           uint16_t mat_t_slot)
{
    MJMethod *m = ctx->m;
    if (ctx->nexits == 0) return 0;
    int32_t raise_tgt = -1;
    int32_t shared_oom_bid = -1;
    uint8_t all_mask = (uint8_t)((1u << ctx->n) - 1u);

    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaExit *ge = &ctx->exits[ei];
        JitBlockId gbid = jit_block_id((int32_t)ge->bid);
        int32_t orig_tgt = mj_pea_resolve_exit_orig_tgt(m, ge);
        if (ge->close_only) {
            int32_t stub = mj_pea_emit_close_only_stub(
                m, ctx->n, all_mask, elem_tpl, NULL, -1,
                ge->loc_kind, ge->loc_idx, orig_tgt, (int32_t)ge->bid);
            if (stub < 0) return -1;
            mj_pea_patch_exit_edge(m, ge, stub);
            continue;
        }
        int32_t mat_tgt = -1, mat_prefix = -1, oom_chain_tgt = -1;
        mj_pea_classify_exit_oom_tgt(m, orig_tgt, &mat_tgt, &mat_prefix,
                                     &oom_chain_tgt);
        if (mat_prefix < 0 && oom_chain_tgt >= 0 &&
            _PyMethodCfg_TermKind(m, jit_block_id(oom_chain_tgt)) == MJ_TERM_JUMP &&
            _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, jit_block_id(oom_chain_tgt))) > 0)
        {
            mat_prefix = oom_chain_tgt;
        }
        JitBlockId prod_mat_bid = mj_pea_prod_mat_block(m, ctx);
        const MJMatDesc *prod_md = jit_block_is_valid(prod_mat_bid)
            ? _PyMethodCfg_TermMaterialize(m, prod_mat_bid)->desc : NULL;
        uint32_t prod_bmask = jit_block_is_valid(prod_mat_bid)
            ? _PyMethodCfg_MatBorrowedParamMask(m, prod_mat_bid) : 0u;
        int32_t exit_oom = -1;
        if (ge->oom_mode == MJ_PEA_OOM_DISCARD_ROOT) {
            if (raise_tgt < 0 &&
                mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                      &raise_tgt) < 0)
            {
                return -1;
            }
            int32_t disc_tgt = raise_tgt;
            if (ge->oom_clear_locals != 0 || ge->oom_clear_tpls != 0) {
                disc_tgt = mj_pea_emit_clear_locals_stub(
                    m, ge->oom_clear_locals, ge->oom_clear_tpls, 0,
                    raise_tgt, (int32_t)ge->bid);
                if (disc_tgt < 0) return -1;
            }
            disc_tgt = mj_pea_wrap_mat_prefix(m, mat_prefix, disc_tgt);
            if (disc_tgt < 0) return -1;
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, all_mask, elem_tpl, NULL, -1,
                MJ_PEA_LOC_NONE, -1, disc_tgt, (int32_t)ge->bid);
            if (exit_oom < 0) return -1;
        }
        else if (ge->oom_mode == MJ_PEA_OOM_DISCARD_INNER) {
            int32_t outer_mat = mj_pea_make_outer_mat_raise(
                m, prod_md, prod_bmask, (int32_t)ge->bid);
            if (outer_mat < 0) return -1;
            int32_t disc_tgt = outer_mat;
            if (ge->oom_clear_tpls != 0) {
                disc_tgt = mj_pea_emit_clear_locals_stub(
                    m, 0, ge->oom_clear_tpls, 0, outer_mat, (int32_t)ge->bid);
                if (disc_tgt < 0) return -1;
            }
            disc_tgt = mj_pea_wrap_mat_prefix(m, mat_prefix, disc_tgt);
            if (disc_tgt < 0) return -1;
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, all_mask, elem_tpl, NULL, -1,
                MJ_PEA_LOC_NONE, -1, disc_tgt, (int32_t)ge->bid);
            if (exit_oom < 0) return -1;
        }
        else if (oom_chain_tgt >= 0) {
            int32_t next_tgt = oom_chain_tgt;
            if (ge->oom_clear_locals != 0 || ge->oom_clear_tpls != 0 ||
                ge->oom_zero_tpls != 0)
            {
                next_tgt = mj_pea_emit_clear_locals_stub(
                    m, ge->oom_clear_locals, ge->oom_clear_tpls,
                    ge->oom_zero_tpls, next_tgt, (int32_t)ge->bid);
                if (next_tgt < 0) return -1;
            }
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, all_mask, elem_tpl, NULL, -1,
                MJ_PEA_LOC_NONE, -1, next_tgt, (int32_t)ge->bid);
            if (exit_oom < 0) return -1;
        }
        else if (mat_tgt >= 0) {
            int32_t cloned_mat = mj_pea_clone_mat_for_oom(
                m, mat_tgt, mat_prefix, prod_md,
                ge->oom_clear_locals, ge->oom_clear_tpls);
            if (cloned_mat < 0) return -1;
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, all_mask, elem_tpl, NULL, -1,
                MJ_PEA_LOC_NONE, -1, cloned_mat, (int32_t)ge->bid);
            if (exit_oom < 0) return -1;
        }
        else {
            if (raise_tgt < 0 &&
                mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                      &raise_tgt) < 0)
            {
                return -1;
            }
            if (ge->oom_clear_locals != 0) {
                int32_t clr_bid = mj_pea_emit_clear_locals_stub(
                    m, ge->oom_clear_locals, 0, 0, raise_tgt, (int32_t)ge->bid);
                if (clr_bid < 0) return -1;
                exit_oom = mj_pea_emit_close_only_stub(
                    m, ctx->n, all_mask, elem_tpl, NULL, -1,
                    MJ_PEA_LOC_NONE, -1, clr_bid, (int32_t)ge->bid);
                if (exit_oom < 0) return -1;
            }
            else {
                if (shared_oom_bid < 0) {
                    shared_oom_bid = mj_pea_emit_close_only_stub(
                        m, ctx->n, all_mask, elem_tpl, NULL, -1,
                        MJ_PEA_LOC_NONE, -1, raise_tgt, (int32_t)ctx->init_bid);
                    if (shared_oom_bid < 0) return -1;
                }
                exit_oom = shared_oom_bid;
            }
        }
        JitBlockId alloc_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, gbid);
        JitBlockId init_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, gbid);
        if (!jit_block_is_valid(alloc_bid) || !jit_block_is_valid(init_bid)) {
            return -1;
        }

        uint32_t mat_pw = mj_block_origin_word(m, gbid);
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, alloc_bid.v, mat_pw, MJ_FRAME_LIVE, NULL);
        _PyJitRef n_c = _PyMethodJit_BeConst(&abe, _PyJIT_REP_SIZE, (int64_t)ctx->n);
        int32_t a_succs[2] = { init_bid.v, exit_oom };
        int16_t a_pslots[2] = { (int16_t)mat_t_slot, -1 };
        _PyMethodCfg_SetCases(m, alloc_bid, _PyJIT_OP_obj_AllocTuple,
                              &n_c, 1, _PyJIT_NO_REF, 2, 0,
                              a_succs, a_pslots, NULL);

        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, init_bid.v, mat_pw, MJ_FRAME_LIVE, NULL);
        _PyJitRef tw = _PyMethodJit_BeLoadTpl(&ibe, jit_tpl_slot((uint16_t)(mat_t_slot)), _PyJIT_REP_WORD);
        _PyJitRef to = _PyMethodJit_BeEmitUnary(
            &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, tw);
        for (int i = 0; i < ctx->n; i++) {
            _PyJitRef ev = _PyMethodJit_BeLoadTpl(&ibe, jit_tpl_slot((uint16_t)(elem_tpl[i])), _PyJIT_REP_WORD);
            _PyJitRef ia[2] = {to, ev};
            _PyJitIns ii = {
                .op = _PyJIT_OP_obj_InitField, .rep = _PyJIT_REP_NONE,
                .nargs = 2, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_Tuple_items,
                .imm = (int64_t)i,
            };
            _PyMethodJit_BeEmit(&ibe, &ii, ia);
        }
        _PyJitIns ti = {
            .op = _PyJIT_OP_obj_TupleTrack, .rep = _PyJIT_REP_NONE,
            .nargs = 1, .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        };
        _PyMethodJit_BeEmit(&ibe, &ti, &to);
        mj_pea_emit_store_with_aliases(&ibe, ge, tw);
        _PyMethodCfg_SetJumpTarget(m, init_bid, mj_target_from_raw(orig_tgt));
        if (m->failed) return -1;
        mj_pea_patch_exit_edge(m, ge, alloc_bid.v);
    }
    return 0;
}

static uint8_t
mj_pea_tuple_transferred_mask(const MJPeaCtx *ctx)
{
    uint8_t mask = 0;
    int nret = 0, ret_idx = -1;
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].retired) { nret++; ret_idx = i; }
    }
    if (nret != 1) return 0;
    const MJPeaBlk *rb = &ctx->blks[ret_idx];
    JitBlockId ret_bid = jit_block_id((int32_t)rb->bid);
    for (int ei = 0; ei < ctx->n; ei++) {
        uint32_t total_reads = 0;
        for (int j = 0; j < ctx->nblks; j++) {
            total_reads += ctx->blks[j].elem_reads[ei];
        }
        if (total_reads == 1 && rb->elem_reads[ei] == 1 &&
            rb->elem_k[ei] >= 0 && rb->elem_dup_k[ei] >= 0 &&
            !(rb->elem_guard_after & (1u << ei)) &&
            _PyMethodCfg_RefOnlyUsedBy(ctx->m, ret_bid, (_PyJitRef)rb->elem_k[ei],
                                       (uint32_t)rb->elem_dup_k[ei])) {
            mask |= (uint8_t)(1u << ei);
        }
    }
    return mask;
}

static int
mj_pea_tuple_rewrite_producer(MJPeaCtx *ctx, const uint16_t *elem_tpl)
{
    MJMethod *m = ctx->m;
    JitBlockId ibid = jit_block_id((int32_t)ctx->init_bid);
    _PyMethodCfg_SetJump(m, jit_block_id((int32_t)ctx->prod_bid), ibid);

    JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, ibid, JIT_RW_EDIT);
    if (rw == NULL) {
        m->failed = 1;
        return -1;
    }
    JitInsSpan sp = _PyJitRw_Input(rw);
    _PyJitIns zero_w = {
        .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_WORD,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    _PyJitRw_ReplaceIns(rw, (uint32_t)ctx->tw_k, &zero_w, NULL);
    _PyJitRw_Erase(rw, (uint32_t)ctx->to_k);
    if (ctx->track_k >= 0) _PyJitRw_Erase(rw, (uint32_t)ctx->track_k);
    if (ctx->dead_tpl_store_k >= 0) _PyJitRw_Erase(rw, (uint32_t)ctx->dead_tpl_store_k);
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL && ctx->nexits == 0 &&
        sp.ins[ctx->pub_k].op == _PyJIT_OP_tpl_Store &&
        sp.ins[ctx->pub_k].nargs == 1 &&
        _PyJitSpan_Operands(sp, &sp.ins[ctx->pub_k])[0] == (_PyJitRef)ctx->tw_k)
    {
        _PyJitRw_Erase(rw, (uint32_t)ctx->pub_k);
    }
    for (uint32_t k = 0; k < (uint32_t)ctx->pub_k; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_obj_LoadField &&
            ins->field == _PyJIT_FIELD_Tuple_size && ins->nargs == 1 &&
            _PyJitSpan_Operands(sp, ins)[0] == (_PyJitRef)ctx->to_k) {
            _PyJitIns sz_c = {
                .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_SIZE,
                .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)ctx->n,
            };
            _PyJitRw_ReplaceIns(rw, k, &sz_c, NULL);
        }
    }
    for (int i = 0; i < ctx->n; i++) {
        uint32_t ik = (uint32_t)ctx->init_k[i];
        _PyJitRef val = _PyJitSpan_Operands(sp, &sp.ins[ik])[1];
        _PyJitIns st = {
            .op = _PyJIT_OP_tpl_Store, .rep = _PyJIT_REP_NONE, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            .imm = (int64_t)elem_tpl[i],
        };
        _PyJitRw_ReplaceIns(rw, ik, &st, &val);
    }
    JitChange ch = _PyJitRw_Commit(rw);
    if (ch & JIT_CHANGE_ERROR) {
        m->failed = 1;
        return -1;
    }
    return 0;
}

/* ---- Adapter 2: List Parse + Cold Materialization + Producer Rewrite ---- */

static int
mj_pea_list_find_slot_stores(JitInsSpan sp, int32_t slot_k,
                             uint32_t end_k, int n, int32_t *store_k)
{
    for (int i = 0; i < MJ_PEA_MAX_ELEMS; i++) store_k[i] = -1;
    if (slot_k < 0 || (uint32_t)slot_k >= end_k ||
        sp.ins[slot_k].op != _PyJIT_OP_core_Slot ||
        sp.ins[slot_k].imm != (int64_t)n * 8) {
        return 0;
    }
    int first_store = -1;
    for (uint32_t k = (uint32_t)slot_k + 1; k < end_k; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        if (first_store >= 0 && ins->snap != _PyJIT_NO_SNAP) return 0;
        if (ins->op == _PyJIT_OP_mem_Store64 && ins->nargs == 2 &&
            a[0] == (_PyJitRef)slot_k) {
            if (ins->imm < 0 || (ins->imm % 8) != 0 || ins->imm / 8 >= n ||
                store_k[ins->imm / 8] >= 0 || a[1] == (_PyJitRef)slot_k) {
                return 0;
            }
            if (first_store < 0) first_store = (int)k;
            store_k[ins->imm / 8] = (int32_t)k;
            continue;
        }
        if (ins->keeper == (_PyJitRef)slot_k) return 0;
        for (int j = 0; j < ins->nargs; j++) {
            if (a[j] == (_PyJitRef)slot_k) return 0;
        }
    }
    for (int i = 0; i < n; i++) {
        if (store_k[i] < 0) return 0;
    }
    return 1;
}

static int
mj_pea_list_ir_is_pure_init(const _PyJitIR *ir, int16_t ok_pslot)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl) ||
            ins->op == _PyJIT_OP_own_Close || ins->op == _PyJIT_OP_own_Dup ||
            _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL ||
            (ins->op == _PyJIT_OP_tpl_Store && ins->imm != ok_pslot)) {
            return 0;
        }
    }
    return 1;
}

static int
mj_pea_bid_in_list(const int32_t *list, int n, int32_t bid)
{
    for (int i = 0; i < n; i++) {
        if (list[i] == bid) return 1;
    }
    return 0;
}

/* Validate the closed, acyclic inline list init / dynamic GC-tracking sub-DAG
 * between prod_bid and ok_bid, and record interior hot blocks in out_hot[]. */
static int
mj_pea_list_validate_inline_dag(const MJPeaCtx *ctx, uint32_t prod_bid,
                                int32_t slow_bid, int32_t ok_bid,
                                int16_t ok_pslot, int32_t *out_empty_bid,
                                int32_t *out_hot, uint8_t *out_nhot)
{
    const MJMethod *m = ctx->m;
    JitBlockId pbid = jit_block_id((int32_t)prod_bid);
    MJTermKind ptk = _PyMethodCfg_TermKind(m, pbid);
    int32_t dag[MJ_PEA_MAX_EXTRA_EXCL];
    int ndag = 0;
    int32_t list_init_bid = (int32_t)prod_bid;
    int32_t empty_bid = -1;
    int reached_ok = 0;

    if (ptk == MJ_TERM_JUMP) {
        list_init_bid = _PyMethodCfg_Succ(m, pbid, 0).v;
        if (list_init_bid < 0 || (uint32_t)list_init_bid == prod_bid ||
            list_init_bid == ok_bid ||
            _PyMethodCfg_IsCold(m, jit_block_id(list_init_bid))) {
            return 0;
        }
        uint16_t png = _PyMethodCfg_NumGuards(m, pbid);
        for (uint16_t g = 0; g < png; g++) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, pbid, g).v;
            if (gt < 0 || gt == slow_bid ||
                !_PyMethodCfg_IsCold(m, jit_block_id(gt))) continue;
            JitBlockId ebid = jit_block_id(gt);
            if (_PyMethodCfg_TermKind(m, ebid) == MJ_TERM_JUMP &&
                _PyMethodCfg_Succ(m, ebid, 0).v == list_init_bid) {
                int guards_ok = 1;
                uint16_t eng = _PyMethodCfg_NumGuards(m, ebid);
                for (uint16_t eg = 0; eg < eng; eg++) {
                    if (_PyMethodCfg_GuardTarget(m, ebid, eg).v != slow_bid) {
                        guards_ok = 0;
                        break;
                    }
                }
                if (guards_ok) {
                    if (empty_bid >= 0 && empty_bid != gt) return 0;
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
        dag[ndag++] = list_init_bid;
    }
    else if (ptk == MJ_TERM_BRANCH) {
        MJSuccIter pit = mj_succ_iter_init(m, pbid);
        int32_t s;
        int seen_s = 0;
        while (mj_succ_next(&pit, &s)) {
            seen_s++;
            if ((uint32_t)s == prod_bid || s == slow_bid) return 0;
            if (s == ok_bid) {
                reached_ok = 1;
            }
            else if (!mj_pea_bid_in_list(dag, ndag, s)) {
                if (ndag >= MJ_PEA_MAX_EXTRA_EXCL) return 0;
                dag[ndag++] = s;
            }
        }
        if (seen_s != 2) return 0;
    }
    else {
        return 0;
    }

    for (int qi = 0; qi < ndag; qi++) {
        int32_t b = dag[qi];
        if (b < 0 || (uint32_t)b == prod_bid || b == ok_bid ||
            b == slow_bid || b == empty_bid || ctx->is_entry_blk[b]) {
            return 0;
        }
        JitBlockId bbid = jit_block_id(b);
        MJTermKind btk = _PyMethodCfg_TermKind(m, bbid);
        if (_PyMethodCfg_NumGuards(m, bbid) != 0 ||
            (btk != MJ_TERM_JUMP && btk != MJ_TERM_BRANCH) ||
            !mj_pea_list_ir_is_pure_init(_PyMethodCfg_BlockIR(m, bbid), ok_pslot)) {
            return 0;
        }
        MJSuccIter sit = mj_succ_iter_init(m, bbid);
        int32_t s;
        int seen_s = 0;
        while (mj_succ_next(&sit, &s)) {
            seen_s++;
            if ((uint32_t)s == prod_bid || s == slow_bid || s == empty_bid) {
                return 0;
            }
            if (s == ok_bid) {
                reached_ok = 1;
            }
            else if (!mj_pea_bid_in_list(dag, ndag, s)) {
                if (ndag >= MJ_PEA_MAX_EXTRA_EXCL) return 0;
                dag[ndag++] = s;
            }
        }
        if (seen_s != sit.nsucc) return 0;
    }
    if (!reached_ok) return 0;

    /* Verify every interior block is entered strictly from within the sub-DAG
     * (or prod_bid for unsplit entry) and that the sub-DAG is acyclic. */
    int indeg[MJ_PEA_MAX_EXTRA_EXCL];
    memset(indeg, 0, sizeof(indeg));
    for (int i = 0; i < ndag; i++) {
        int32_t b = dag[i];
        if (list_init_bid != (int32_t)prod_bid && b == list_init_bid) continue;
        for (uint32_t pi = ctx->dt->pred_off[b];
             pi < ctx->dt->pred_off[b + 1]; pi++) {
            int32_t pr = (int32_t)ctx->dt->pred_edges[pi];
            if (mj_pea_bid_in_list(dag, ndag, pr)) {
                indeg[i]++;
            }
            else if (!(list_init_bid == (int32_t)prod_bid &&
                       pr == (int32_t)prod_bid)) {
                return 0;
            }
        }
    }
    int kq[MJ_PEA_MAX_EXTRA_EXCL];
    int khead = 0, ktail = 0;
    for (int i = 0; i < ndag; i++) {
        if (indeg[i] == 0) kq[ktail++] = i;
    }
    while (khead < ktail) {
        int u = kq[khead++];
        MJSuccIter sit = mj_succ_iter_init(m, jit_block_id(dag[u]));
        int32_t s;
        while (mj_succ_next(&sit, &s)) {
            for (int v = 0; v < ndag; v++) {
                if (dag[v] == s && --indeg[v] == 0) {
                    kq[ktail++] = v;
                }
            }
        }
    }
    if (ktail != ndag) return 0;

    for (uint32_t pi = ctx->dt->pred_off[ok_bid];
         pi < ctx->dt->pred_off[ok_bid + 1]; pi++) {
        int32_t pr = (int32_t)ctx->dt->pred_edges[pi];
        if (pr == slow_bid || mj_pea_bid_in_list(dag, ndag, pr)) continue;
        if (list_init_bid == (int32_t)prod_bid && pr == (int32_t)prod_bid) continue;
        return 0;
    }

    uint8_t nhot = 0;
    for (int i = 0; i < ndag; i++) {
        if (!_PyMethodCfg_IsCold(m, jit_block_id(dag[i]))) {
            out_hot[nhot++] = dag[i];
        }
    }
    *out_empty_bid = empty_bid;
    *out_nhot = nhot;
    return 1;
}

static int
mj_pea_list_parse_inline_prod(MJPeaCtx *ctx, uint32_t prod_bid)
{
    MJMethod *m = ctx->m;
    JitBlockId pbid = jit_block_id((int32_t)prod_bid);
    MJTermKind ptk = _PyMethodCfg_TermKind(m, pbid);
    if (_PyMethodCfg_IsCold(m, pbid) ||
        (ptk != MJ_TERM_JUMP && ptk != MJ_TERM_BRANCH)) {
        return 0;
    }
    int32_t slow_bid = -1;
    uint16_t png = _PyMethodCfg_NumGuards(m, pbid);
    for (uint16_t g = 0; g < png; g++) {
        int32_t gt = _PyMethodCfg_GuardTarget(m, pbid, g).v;
        if (gt < 0 || !_PyMethodCfg_IsCold(m, jit_block_id(gt))) continue;
        JitBlockId sbid = jit_block_id(gt);
        if (_PyMethodCfg_TermKind(m, sbid) == MJ_TERM_CASES) {
            const MJTermCases *stc = _PyMethodCfg_TermCases(m, sbid);
            if (stc->call_op == _PyJIT_OP_obj_BuildList &&
                stc->ncases == 2 && stc->call_nargs == 2 && !stc->drain_after) {
                slow_bid = gt;
                break;
            }
        }
    }
    if (slow_bid < 0) return 0;
    JitBlockId sbid = jit_block_id(slow_bid);
    const MJTermCases *sbtc = _PyMethodCfg_TermCases(m, sbid);
    JitInsSpan sbsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, sbid));
    int32_t ok_bid = _PyMethodCfg_Succ(m, sbid, 0).v;
    if (ok_bid < 0 || (uint32_t)ok_bid == prod_bid ||
        _PyMethodCfg_IsCold(m, jit_block_id(ok_bid)) ||
        ctx->is_entry_blk[ok_bid]) {
        return 0;
    }
    _PyJitRef sref = sbtc->call_args[0];
    _PyJitRef nref = sbtc->call_args[1];
    if (sref >= sbsp.n || nref >= sbsp.n ||
        sbsp.ins[sref].op != _PyJIT_OP_tpl_Load ||
        sbsp.ins[nref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t n = sbsp.ins[nref].imm;
    int16_t items_tpl = (int16_t)sbsp.ins[sref].imm;
    int16_t ok_pslot = sbtc->payload_slot[0];
    if (n < 1 || n > MJ_PEA_MAX_ELEMS || ok_pslot < 0 || ok_pslot >= 64) {
        return 0;
    }
    int32_t empty_bid = -1;
    int32_t hot_excl[MJ_PEA_MAX_EXTRA_EXCL];
    uint8_t n_hot_excl = 0;
    if (!mj_pea_list_validate_inline_dag(ctx, prod_bid, slow_bid, ok_bid,
                                         ok_pslot, &empty_bid,
                                         hot_excl, &n_hot_excl)) {
        return 0;
    }
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pbid);
    JitInsSpan psp = _PyJitIR_Span(pir);
    int32_t tpl_k = -1, slot_k = -1;
    for (uint32_t k = 0; k < psp.n; k++) {
        const _PyJitIns *ins = &psp.ins[k];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            ins->imm == items_tpl) {
            _PyJitRef sr = _PyJitSpan_Operands(psp, ins)[0];
            if (sr < k && psp.ins[sr].op == _PyJIT_OP_core_Slot &&
                psp.ins[sr].imm == n * 8) {
                tpl_k = (int32_t)k;
                slot_k = (int32_t)sr;
            }
        }
    }
    if (tpl_k < 0 ||
        !mj_pea_list_find_slot_stores(psp, slot_k, (uint32_t)tpl_k, (int)n,
                                      ctx->init_k)) {
        return 0;
    }
    int saw_ok_store = 0;
    for (uint32_t k = (uint32_t)tpl_k + 1; k < psp.n; k++) {
        const _PyJitIns *ins = &psp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, ins, &sl) ||
            ins->op == _PyJIT_OP_own_Close || ins->op == _PyJIT_OP_own_Dup ||
            _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL) {
            return 0;
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, pbid, ins->snap).v;
            if (gt != slow_bid && (empty_bid < 0 || gt != empty_bid)) return 0;
        }
        if (ins->op == _PyJIT_OP_tpl_Store) {
            if (ins->imm != ok_pslot) return 0;
            saw_ok_store = 1;
        }
    }
    if (!saw_ok_store) return 0;

    ctx->prod_bid = prod_bid;
    ctx->n_extra_excl = n_hot_excl;
    for (uint8_t i = 0; i < n_hot_excl; i++) {
        ctx->extra_excl_bids[i] = hot_excl[i];
    }
    ctx->init_bid = (uint32_t)ok_bid;
    ctx->err_bid = _PyMethodCfg_SuccTarget(m, sbid, 1).raw;
    ctx->res_slot = ok_pslot;
    ctx->n = (int)n;
    ctx->is_inline_shape = 1;
    ctx->slot_k = slot_k;
    ctx->tpl_k = tpl_k;
    return 1;
}

static int
mj_pea_list_parse_cases_prod(MJPeaCtx *ctx, uint32_t prod_bid)
{
    MJMethod *m = ctx->m;
    JitBlockId pbid = jit_block_id((int32_t)prod_bid);
    if (_PyMethodCfg_IsCold(m, pbid) ||
        _PyMethodCfg_TermKind(m, pbid) != MJ_TERM_CASES) {
        return 0;
    }
    const MJTermCases *ptc = _PyMethodCfg_TermCases(m, pbid);
    if (ptc->call_op != _PyJIT_OP_obj_BuildList ||
        ptc->ncases != 2 || ptc->call_nargs != 2 || ptc->drain_after) {
        return 0;
    }
    JitInsSpan psp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, pbid));
    _PyJitRef sref = ptc->call_args[0];
    _PyJitRef nref = ptc->call_args[1];
    if (sref >= psp.n || nref >= psp.n ||
        psp.ins[nref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t n = psp.ins[nref].imm;
    int32_t ok_bid = _PyMethodCfg_Succ(m, pbid, 0).v;
    int16_t ok_pslot = ptc->payload_slot[0];
    if (n < 1 || n > MJ_PEA_MAX_ELEMS || ok_bid < 0 ||
        (uint32_t)ok_bid == prod_bid ||
        _PyMethodCfg_IsCold(m, jit_block_id(ok_bid)) ||
        ok_pslot < 0 || ok_pslot >= 64 ||
        ctx->pred_count[ok_bid] != 1 || ctx->is_entry_blk[ok_bid] ||
        !mj_pea_list_find_slot_stores(psp, (int32_t)sref, psp.n,
                                      (int)n, ctx->init_k)) {
        return 0;
    }
    ctx->prod_bid = prod_bid;
    ctx->n_extra_excl = 0;
    ctx->init_bid = (uint32_t)ok_bid;
    ctx->err_bid = _PyMethodCfg_SuccTarget(m, pbid, 1).raw;
    ctx->res_slot = ok_pslot;
    ctx->n = (int)n;
    ctx->is_inline_shape = 0;
    ctx->slot_k = (int32_t)sref;
    ctx->tpl_k = -1;
    return 1;
}

static int
mj_pea_list_parse_init(MJPeaCtx *ctx, uint32_t prod_bid)
{
    if (!mj_pea_list_parse_inline_prod(ctx, prod_bid) &&
        !mj_pea_list_parse_cases_prod(ctx, prod_bid)) {
        return 0;
    }
    MJMethod *m = ctx->m;
    if (m->plan.max_tpl_slots + (uint32_t)ctx->n + 2 > MJ_EBB_MAX_TPL) return 0;

    JitBlockId ibid = jit_block_id((int32_t)ctx->init_bid);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, ibid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int32_t lw_k = -1, pub_k = -1;
    uint8_t loc_kind = MJ_PEA_LOC_NONE;
    int16_t loc_idx = -1;
    uint64_t cslot_mask = 0;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
    memset(cslot_val, 0, sizeof(cslot_val));

    for (uint32_t k = 0; k < sp.n && pub_k < 0; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        if (lw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) return 0;
        if (ins->op == _PyJIT_OP_tpl_Load && ins->imm == ctx->res_slot) {
            if (lw_k >= 0) return 0;
            lw_k = (int32_t)k;
            continue;
        }
        if (lw_k >= 0 && ins->keeper == (_PyJitRef)lw_k) return 0;
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (lw_k >= 0 && a[1] == (_PyJitRef)lw_k) {
                if (sl >= MJ_DOM_MAX_SLOTS) return 0;
                pub_k = (int32_t)k;
                loc_kind = MJ_PEA_LOC_FRAME;
                loc_idx = (int16_t)sl;
                continue;
            }
            if (sl < MJ_DOM_MAX_SLOTS) {
                if (a[1] < k && sp.ins[a[1]].op == _PyJIT_OP_core_Const) {
                    cslot_mask |= (1ULL << sl);
                    cslot_val[sl] = sp.ins[a[1]].imm;
                }
                else {
                    cslot_mask &= ~(1ULL << sl);
                }
            }
        }
        else if (lw_k >= 0 && ins->op == _PyJIT_OP_tpl_Store &&
                 ins->nargs == 1 && ins->imm >= 0 && ins->imm < 64 &&
                 a[0] == (_PyJitRef)lw_k) {
            pub_k = (int32_t)k;
            loc_kind = MJ_PEA_LOC_TPL;
            loc_idx = (int16_t)ins->imm;
            continue;
        }
        for (int j = 0; j < ins->nargs; j++) {
            if (lw_k >= 0 && a[j] == (_PyJitRef)lw_k) return 0;
        }
        if (mj_ins_may_write_frame_slots(NULL, ins)) cslot_mask = 0;
    }
    if (lw_k < 0 || pub_k < 0) return 0;
    if (mj_ref_used_by_term(m, ibid, (_PyJitRef)lw_k)) return 0;

    ctx->tw_k = lw_k;
    ctx->pub_k = pub_k;
    ctx->init_loc_kind = loc_kind;
    ctx->init_loc_idx = loc_idx;
    ctx->init_cslot_mask = cslot_mask;
    memcpy(ctx->init_cslot_val, cslot_val, sizeof(cslot_val));
    mj_pea_find_gate_and_raise(ctx);
    return 1;
}

static int
mj_pea_list_emit_cold_mat(MJPeaCtx *ctx, const uint16_t *elem_tpl,
                          uint16_t mat_slot)
{
    MJMethod *m = ctx->m;
    if (ctx->nexits == 0) return 0;
    int32_t raise_tgt = -1;
    uint8_t all_mask = (uint8_t)((1u << ctx->n) - 1u);
    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaExit *ge = &ctx->exits[ei];
        int32_t orig_tgt = mj_pea_resolve_exit_orig_tgt(m, ge);
        if (ge->close_only) {
            int32_t cbid = mj_pea_emit_close_only_stub(
                m, ctx->n, all_mask, elem_tpl, NULL, -1,
                ge->loc_kind, ge->loc_idx, orig_tgt, (int32_t)ge->bid);
            if (cbid < 0) return -1;
            mj_pea_patch_exit_edge(m, ge, cbid);
            continue;
        }
        int32_t mat_tgt = -1, mat_prefix = -1, oom_chain_tgt = -1;
        mj_pea_classify_exit_oom_tgt(m, orig_tgt, &mat_tgt, &mat_prefix,
                                     &oom_chain_tgt);
        if (mat_prefix < 0 && oom_chain_tgt >= 0 &&
            _PyMethodCfg_TermKind(m, jit_block_id(oom_chain_tgt)) == MJ_TERM_JUMP &&
            _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, jit_block_id(oom_chain_tgt))) > 0)
        {
            mat_prefix = oom_chain_tgt;
        }
        JitBlockId prod_mat_bid = mj_pea_prod_mat_block(m, ctx);
        const MJMatDesc *prod_md = jit_block_is_valid(prod_mat_bid)
            ? _PyMethodCfg_TermMaterialize(m, prod_mat_bid)->desc : NULL;
        uint32_t prod_bmask = jit_block_is_valid(prod_mat_bid)
            ? _PyMethodCfg_MatBorrowedParamMask(m, prod_mat_bid) : 0u;
        int32_t exit_oom = -1;
        if (ge->oom_mode == MJ_PEA_OOM_DISCARD_ROOT) {
            if (raise_tgt < 0 &&
                mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                      &raise_tgt) < 0)
            {
                return -1;
            }
            exit_oom = raise_tgt;
            if (ge->oom_clear_locals != 0 || ge->oom_clear_tpls != 0) {
                exit_oom = mj_pea_emit_clear_locals_stub(
                    m, ge->oom_clear_locals, ge->oom_clear_tpls, 0,
                    raise_tgt, (int32_t)ge->bid);
                if (exit_oom < 0) return -1;
            }
            exit_oom = mj_pea_wrap_mat_prefix(m, mat_prefix, exit_oom);
            if (exit_oom < 0) return -1;
        }
        else if (ge->oom_mode == MJ_PEA_OOM_DISCARD_INNER) {
            int32_t outer_mat = mj_pea_make_outer_mat_raise(
                m, prod_md, prod_bmask, (int32_t)ge->bid);
            if (outer_mat < 0) return -1;
            exit_oom = outer_mat;
            if (ge->oom_clear_tpls != 0) {
                exit_oom = mj_pea_emit_clear_locals_stub(
                    m, 0, ge->oom_clear_tpls, 0, outer_mat, (int32_t)ge->bid);
                if (exit_oom < 0) return -1;
            }
            exit_oom = mj_pea_wrap_mat_prefix(m, mat_prefix, exit_oom);
            if (exit_oom < 0) return -1;
        }
        else if (oom_chain_tgt >= 0) {
            exit_oom = oom_chain_tgt;
            if (ge->oom_clear_locals != 0 || ge->oom_clear_tpls != 0 ||
                ge->oom_zero_tpls != 0)
            {
                exit_oom = mj_pea_emit_clear_locals_stub(
                    m, ge->oom_clear_locals, ge->oom_clear_tpls,
                    ge->oom_zero_tpls, exit_oom, (int32_t)ge->bid);
                if (exit_oom < 0) return -1;
            }
        }
        else if (mat_tgt >= 0) {
            exit_oom = mj_pea_clone_mat_for_oom(
                m, mat_tgt, mat_prefix, prod_md,
                ge->oom_clear_locals, ge->oom_clear_tpls);
            if (exit_oom < 0) return -1;
        }
        else {
            if (raise_tgt < 0 &&
                mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                      &raise_tgt) < 0)
            {
                return -1;
            }
            if (ge->oom_clear_locals != 0) {
                exit_oom = mj_pea_emit_clear_locals_stub(
                    m, ge->oom_clear_locals, 0, 0, raise_tgt, (int32_t)ge->bid);
                if (exit_oom < 0) return -1;
            }
            else {
                exit_oom = raise_tgt;
            }
        }
        JitBlockId gbid = jit_block_id((int32_t)ge->bid);
        JitBlockId build_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, gbid);
        JitBlockId store_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, gbid);
        if (!jit_block_is_valid(build_bid) || !jit_block_is_valid(store_bid)) {
            return -1;
        }

        uint32_t mat_pw = mj_block_origin_word(m, gbid);
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, build_bid.v, mat_pw, MJ_FRAME_LIVE, NULL);
        _PyJitRef slot = _PyMethodJit_BeEmitOp(
            &bbe, _PyJIT_OP_core_Slot, _PyJIT_REP_PTR, 0,
            (int64_t)ctx->n * 8, NULL, 0);
        _PyJitRef z = _PyMethodJit_BeConst(&bbe, _PyJIT_REP_WORD, 0);
        for (int i = 0; i < ctx->n; i++) {
            _PyJitRef ev = _PyMethodJit_BeLoadTpl(&bbe, jit_tpl_slot((uint16_t)(elem_tpl[i])), _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(&bbe, jit_tpl_slot((uint16_t)(elem_tpl[i])), z);
            _PyMethodJit_BeStoreOwnedAtOff(&bbe, slot, (int64_t)i * 8, ev);
        }
        _PyJitRef nc = _PyMethodJit_BeConst(&bbe, _PyJIT_REP_SIZE, (int64_t)ctx->n);
        _PyJitRef b_args[2] = { slot, nc };
        int32_t b_succs[2] = { store_bid.v, exit_oom };
        int16_t b_pslots[2] = { (int16_t)mat_slot, -1 };
        _PyMethodCfg_SetCases(m, build_bid, _PyJIT_OP_obj_BuildList,
                              b_args, 2, _PyJIT_NO_REF, 2, 0,
                              b_succs, b_pslots, NULL);

        MJBlockEmit sbe;
        _PyMethodJit_BeInit(&sbe, m, store_bid.v, mat_pw, MJ_FRAME_LIVE, NULL);
        _PyJitRef lw = _PyMethodJit_BeLoadTpl(&sbe, jit_tpl_slot((uint16_t)(mat_slot)), _PyJIT_REP_WORD);
        mj_pea_emit_store_with_aliases(&sbe, ge, lw);
        _PyMethodCfg_SetJumpTarget(m, store_bid, mj_target_from_raw(orig_tgt));
        if (m->failed) return -1;
        mj_pea_patch_exit_edge(m, ge, build_bid.v);
    }
    return 0;
}

static int
mj_pea_list_rewrite_producer(MJPeaCtx *ctx, const uint16_t *elem_tpl)
{
    MJMethod *m = ctx->m;
    JitBlockId pbid = jit_block_id((int32_t)ctx->prod_bid);
    JitBlockId ibid = jit_block_id((int32_t)ctx->init_bid);
    JitRewriter *prw = _PyMethodCfg_BeginRewrite(m, pbid, JIT_RW_EDIT);
    if (prw == NULL) {
        m->failed = 1;
        return -1;
    }
    JitInsSpan psp = _PyJitRw_Input(prw);
    _PyJitRw_Erase(prw, (uint32_t)ctx->slot_k);
    for (int i = 0; i < ctx->n; i++) {
        uint32_t ik = (uint32_t)ctx->init_k[i];
        _PyJitRef val = _PyJitSpan_Operands(psp, &psp.ins[ik])[1];
        _PyJitIns st = {
            .op = _PyJIT_OP_tpl_Store, .rep = _PyJIT_REP_NONE, .nargs = 1,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
            .imm = (int64_t)elem_tpl[i],
        };
        _PyJitRw_ReplaceIns(prw, ik, &st, &val);
    }
    JitChange pch = _PyJitRw_Commit(prw);
    if (pch & JIT_CHANGE_ERROR) {
        m->failed = 1;
        return -1;
    }
    if (ctx->is_inline_shape) {
        _PyMethodCfg_TruncateGuards(m, pbid, (uint32_t)ctx->tpl_k);
    }
    _PyMethodCfg_SetJump(m, pbid, ibid);

    JitRewriter *irw = _PyMethodCfg_BeginRewrite(m, ibid, JIT_RW_EDIT);
    if (irw == NULL) {
        m->failed = 1;
        return -1;
    }
    _PyJitIns zero_w = {
        .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_WORD,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    _PyJitRw_ReplaceIns(irw, (uint32_t)ctx->tw_k, &zero_w, NULL);
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL) {
        _PyJitRw_Erase(irw, (uint32_t)ctx->pub_k);
    }
    JitChange ich = _PyJitRw_Commit(irw);
    if (ich & JIT_CHANGE_ERROR) {
        m->failed = 1;
        return -1;
    }
    return 0;
}

/* ---- Adapter 3: Shaped Instance Parse + Cold Materialization ---- */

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
    if (obj == NULL) return PyValue_NULL;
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

static PyValue
mj_pea_alloc_slots_instance(PyValueBorrow tp_word,
                            const PyValue *args, Py_ssize_t nargs,
                            PyObject *kwnames)
{
    (void)args;
    (void)nargs;
    (void)kwnames;
    PyTypeObject *tp = (PyTypeObject *)PyValue_AsKnownObjectBorrow(tp_word);
    PyObject *obj = tp->tp_alloc(tp, 0);
    if (obj == NULL) return PyValue_NULL;
    return PyValue_FromNonNumberSteal(obj);
}

int
_PyMethodPea_IsPureAllocFn(const void *fn)
{
    return fn == (const void *)(void (*)(void))mj_pea_alloc_shaped_instance ||
           fn == (const void *)(void (*)(void))mj_pea_alloc_slots_instance;
}

static int
mj_pea_type_is_slots_leaf(PyTypeObject *tp, uint32_t expected_tv, int *out_k)
{
    const unsigned long forbid_flags =
        Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES |
        Py_TPFLAGS_MANAGED_WEAKREF | Py_TPFLAGS_PREHEADER;
    if (tp == NULL || !PyType_Check(tp) || expected_tv == 0 ||
        tp->tp_version_tag != expected_tv ||
        !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || !PyType_IS_GC(tp) ||
        (tp->tp_flags & forbid_flags) != 0 ||
        _PyType_PreHeaderSize(tp) != 0 ||
        tp->tp_dictoffset != 0 || tp->tp_weaklistoffset != 0 ||
        tp->tp_itemsize != 0 ||
        tp->tp_alloc != PyType_GenericAlloc ||
        tp->tp_new != PyBaseObject_Type.tp_new ||
        tp->tp_free != PyObject_GC_Del ||
        tp->tp_finalize != NULL || tp->tp_del != NULL) {
        return 0;
    }
    Py_ssize_t extra = tp->tp_basicsize - (Py_ssize_t)sizeof(PyObject);
    if (extra <= 0 || (extra % (Py_ssize_t)sizeof(PyValue)) != 0) {
        return 0;
    }
    Py_ssize_t k = extra / (Py_ssize_t)sizeof(PyValue);
    if (k < 1 || k > MJ_PEA_MAX_ATTRS) {
        return 0;
    }
    uint32_t covered = 0;
    PyTypeObject *cur = tp;
    while (cur != &PyBaseObject_Type) {
        if (cur == NULL || !(cur->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
            (cur->tp_flags & forbid_flags) != 0 ||
            cur->tp_dictoffset != 0 || cur->tp_weaklistoffset != 0 ||
            cur->tp_itemsize != 0 ||
            cur->tp_finalize != NULL || cur->tp_del != NULL) {
            return 0;
        }
        Py_ssize_t nmem = Py_SIZE(cur);
        PyMemberDef *mp = cur->tp_members;
        if (nmem > 0 && mp == NULL) {
            return 0;
        }
        for (Py_ssize_t mi = 0; mi < nmem; mi++, mp++) {
            if ((mp->type != _Py_T_VALUE && mp->type != _Py_T_VALUE_EX) ||
                mp->offset < (Py_ssize_t)sizeof(PyObject) ||
                ((mp->offset - (Py_ssize_t)sizeof(PyObject)) %
                 (Py_ssize_t)sizeof(PyValue)) != 0) {
                return 0;
            }
            Py_ssize_t si = (mp->offset - (Py_ssize_t)sizeof(PyObject)) /
                            (Py_ssize_t)sizeof(PyValue);
            if (si < 0 || si >= k) {
                return 0;
            }
            covered |= (1u << si);
        }
        cur = cur->tp_base;
    }
    if (covered != ((1u << k) - 1u)) {
        return 0;
    }
    *out_k = (int)k;
    return 1;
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
        tp->tp_itemsize != 0 || Py_SIZE(tp) != 0 ||
        tp->tp_alloc != PyType_GenericAlloc ||
        tp->tp_free != PyObject_GC_Del ||
        tp->tp_finalize != NULL || tp->tp_del != NULL) {
        return 0;
    }
    PyTypeObject *base = tp->tp_base;
    while (base != &PyBaseObject_Type) {
        if (base == NULL || base->tp_basicsize != (Py_ssize_t)sizeof(PyObject) ||
            base->tp_itemsize != 0 || Py_SIZE(base) != 0 ||
            base->tp_finalize != NULL || base->tp_del != NULL) {
            return 0;
        }
        base = base->tp_base;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
    if (ht->ht_cached_keys == NULL) return 0;
    Py_ssize_t k = ht->ht_cached_keys->dk_nentries;
    if (k < 1 || k > MJ_PEA_MAX_ATTRS) return 0;
    *out_k = (int)k;
    return 1;
}

static PyTypeObject *
mj_pea_type_from_const_word(int64_t imm, uint32_t expected_tv, int *out_k,
                            uint8_t *out_is_slots)
{
    PyValueBorrow vb = { (uintptr_t)imm };
    if (!PyValue_IsObject(vb)) return NULL;
    PyTypeObject *tp = (PyTypeObject *)PyValue_AsKnownObjectBorrow(vb);
    if (mj_pea_type_is_inline_leaf(tp, expected_tv, out_k)) {
        *out_is_slots = 0;
        return tp;
    }
    if (mj_pea_type_is_slots_leaf(tp, expected_tv, out_k)) {
        *out_is_slots = 1;
        return tp;
    }
    return NULL;
}

static PyTypeObject *
mj_pea_resolve_const_type(const MJMethod *m, const MJDomTree *dt,
                          uint32_t prod_bid, uint8_t cls_loc_kind,
                          int16_t cls_loc_idx, uint32_t expected_tv,
                          int *out_k, uint8_t *out_is_slots)
{
    int32_t cur = (int32_t)prod_bid;
    for (int hop = 0; hop < 8 && cur >= 0 && (uint32_t)cur < _PyMethodCfg_NumBlocks(m); hop++) {
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id(cur));
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (int32_t k = (int32_t)sp.n - 1; k >= 0; k--) {
            const _PyJitIns *ins = &sp.ins[k];
            int sl = -1;
            _PyJitRef vr = _PyJIT_NO_REF;
            if (cls_loc_kind == MJ_PEA_LOC_FRAME &&
                mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == cls_loc_idx) {
                vr = _PyJitSpan_Operands(sp, ins)[1];
            }
            else if (cls_loc_kind == MJ_PEA_LOC_TPL &&
                     ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
                     ins->imm == cls_loc_idx) {
                vr = _PyJitSpan_Operands(sp, ins)[0];
            }
            if (vr != _PyJIT_NO_REF) {
                if (vr < (uint32_t)k && sp.ins[vr].op == _PyJIT_OP_own_Dup &&
                    sp.ins[vr].nargs == 1) {
                    vr = _PyJitSpan_Operands(sp, &sp.ins[vr])[0];
                }
                if (vr >= (uint32_t)k || sp.ins[vr].op != _PyJIT_OP_core_Const) {
                    return NULL;
                }
                return mj_pea_type_from_const_word(sp.ins[vr].imm,
                                                   expected_tv, out_k,
                                                   out_is_slots);
            }
            if (cls_loc_kind == MJ_PEA_LOC_FRAME &&
                mj_ins_may_write_frame_slots(NULL, ins)) {
                return NULL;
            }
        }
        int32_t next = dt->idom[cur];
        if (next == cur) break;
        cur = next;
    }
    return NULL;
}

static int32_t
mj_pea_find_enclosing_loop_hdr(MJMethod *m, const MJDomTree *dt,
                               uint32_t prod_bid, uint32_t init_bid)
{
    int32_t best = -1;
    int32_t best_rpo = -1;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        JitBlockId bbid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_IsCold(m, bbid) || !dt->reach[bi]) {
            continue;
        }
        MJTermKind tk = _PyMethodCfg_TermKind(m, bbid);
        if (tk != MJ_TERM_JUMP_WARM && tk != MJ_TERM_JUMP) {
            continue;
        }
        int32_t h = _PyMethodCfg_Succ(m, bbid, 0).v;
        if (h < 0 || (uint32_t)h >= _PyMethodCfg_NumBlocks(m) ||
            _PyMethodCfg_IsCold(m, jit_block_id(h))) {
            continue;
        }
        /* For plain MJ_TERM_JUMP, require strict backedge via RPO; for
         * MJ_TERM_JUMP_WARM, it is by construction a loop backedge. */
        if (tk == MJ_TERM_JUMP && dt->rpo_idx[h] >= dt->rpo_idx[bi]) {
            continue;
        }
        /* Loop header `h` must reach `prod_bid` in hot CFG without going
         * through the backedge `bi`, and `init_bid` must reach `bi` in hot CFG
         * without passing through `h`. */
        if (mj_pea_hot_reaches_avoid(m, (uint32_t)h, prod_bid, (int32_t)bi) != 1 ||
            mj_pea_hot_reaches_avoid(m, init_bid, bi, h) != 1) {
            continue;
        }
        if (dt->rpo_idx[h] > best_rpo) {
            best_rpo = dt->rpo_idx[h];
            best = h;
        }
    }
    return best;
}

static int
mj_pea_inst_parse_init(MJPeaCtx *ctx, uint32_t prod_bid)
{
    MJMethod *m = ctx->m;
    JitBlockId pbid = jit_block_id((int32_t)prod_bid);
    if (_PyMethodCfg_IsCold(m, pbid) ||
        _PyMethodCfg_TermKind(m, pbid) != MJ_TERM_ALLOC_INIT) return 0;
    const MJTermAllocInit *pai = _PyMethodCfg_TermAllocInit(m, pbid);
    int32_t init_bid = _PyMethodCfg_Succ(m, pbid, 0).v;
    int16_t res_slot = pai->result_slot;
    if (init_bid < 0 || (uint32_t)init_bid == prod_bid ||
        _PyMethodCfg_IsCold(m, jit_block_id(init_bid)) ||
        res_slot < 0 || res_slot >= 64 ||
        ctx->pred_count[init_bid] != 1 || ctx->is_entry_blk[init_bid]) {
        return 0;
    }
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pbid);
    JitInsSpan psp = _PyJitIR_Span(pir);
    _PyJitRef cls_ref = pai->cls;
    if (cls_ref >= psp.n || psp.ins[cls_ref].op != _PyJIT_OP_val_AsObject ||
        psp.ins[cls_ref].nargs != 1) {
        return 0;
    }
    uint32_t expected_tv = 0;
    for (uint32_t k = cls_ref + 1; k < psp.n; k++) {
        const _PyJitIns *ins = &psp.ins[k];
        if (ins->op == _PyJIT_OP_arith_Eq && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitSpan_Operands(psp, ins);
            if (a[0] < k && a[1] < k &&
                psp.ins[a[0]].op == _PyJIT_OP_obj_LoadField &&
                psp.ins[a[0]].field == _PyJIT_FIELD_Type_version &&
                _PyJitSpan_Operands(psp, &psp.ins[a[0]])[0] == cls_ref &&
                psp.ins[a[1]].op == _PyJIT_OP_core_Const &&
                psp.ins[a[1]].imm > 0 && psp.ins[a[1]].imm <= UINT32_MAX) {
                expected_tv = (uint32_t)psp.ins[a[1]].imm;
                break;
            }
        }
    }
    _PyJitRef cls_w = _PyJitSpan_Operands(psp, &psp.ins[cls_ref])[0];
    if (expected_tv == 0 || cls_w >= cls_ref) return 0;

    int k_slots = 0;
    uint8_t is_slots = 0;
    PyTypeObject *tp = NULL;
    uint8_t cls_loc_kind = MJ_PEA_LOC_NONE;
    int16_t cls_loc_idx = -1;
    int fn_slot = -1;
    if (mj_is_cur_frame_slot_load(pir, &psp.ins[cls_w], &fn_slot) &&
        fn_slot >= 0 && fn_slot < MJ_DOM_MAX_SLOTS) {
        cls_loc_kind = MJ_PEA_LOC_FRAME;
        cls_loc_idx = (int16_t)fn_slot;
        tp = mj_pea_resolve_const_type(m, ctx->dt, prod_bid, cls_loc_kind,
                                       cls_loc_idx, expected_tv, &k_slots,
                                       &is_slots);
    }
    else if (psp.ins[cls_w].op == _PyJIT_OP_tpl_Load &&
             psp.ins[cls_w].imm >= 0 && psp.ins[cls_w].imm < 64) {
        cls_loc_kind = MJ_PEA_LOC_TPL;
        cls_loc_idx = (int16_t)psp.ins[cls_w].imm;
        tp = mj_pea_resolve_const_type(m, ctx->dt, prod_bid, cls_loc_kind,
                                       cls_loc_idx, expected_tv, &k_slots,
                                       &is_slots);
    }
    else if (psp.ins[cls_w].op == _PyJIT_OP_core_Const) {
        tp = mj_pea_type_from_const_word(psp.ins[cls_w].imm, expected_tv,
                                         &k_slots, &is_slots);
    }
    else if (psp.ins[cls_w].op == _PyJIT_OP_own_Dup && psp.ins[cls_w].nargs == 1) {
        _PyJitRef c0 = _PyJitSpan_Operands(psp, &psp.ins[cls_w])[0];
        if (c0 < cls_w && psp.ins[c0].op == _PyJIT_OP_core_Const) {
            tp = mj_pea_type_from_const_word(psp.ins[c0].imm, expected_tv,
                                             &k_slots, &is_slots);
        }
    }
    if (tp == NULL) {
        PyTypeObject *cand = _PyType_LookupByVersion(expected_tv);
        if (mj_pea_type_is_inline_leaf(cand, expected_tv, &k_slots)) {
            tp = cand;
            is_slots = 0;
        }
        else if (mj_pea_type_is_slots_leaf(cand, expected_tv, &k_slots)) {
            tp = cand;
            is_slots = 1;
        }
    }
    if (tp == NULL || m->plan.max_tpl_slots + (uint32_t)k_slots + 3 > MJ_EBB_MAX_TPL) {
        return 0;
    }

    const _PyJitIR *iir = _PyMethodCfg_BlockIR(m, jit_block_id(init_bid));
    JitInsSpan isp = _PyJitIR_Span(iir);
    int32_t tw_k = -1, dup_k = -1, fn_pub_k = -1, vslot_k = -1, old_cls_close_k = -1;
    uint8_t init_loc_kind = MJ_PEA_LOC_NONE;
    int16_t init_loc_idx = -1, vslot_tpl = -1;
    for (uint32_t k = 0; k < isp.n && (fn_pub_k < 0 || vslot_k < 0); k++) {
        const _PyJitIns *ins = &isp.ins[k];
        const _PyJitRef *a = _PyJitSpan_Operands(isp, ins);
        if (tw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) return 0;
        if (ins->op == _PyJIT_OP_tpl_Load && ins->imm == res_slot) {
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
            a[1] == (_PyJitRef)dup_k) {
            if (fn_pub_k >= 0 || sl < 0 || sl >= MJ_DOM_MAX_SLOTS ||
                (cls_loc_kind == MJ_PEA_LOC_FRAME && sl != cls_loc_idx)) {
                return 0;
            }
            fn_pub_k = (int32_t)k;
            init_loc_kind = MJ_PEA_LOC_FRAME;
            init_loc_idx = (int16_t)sl;
            continue;
        }
        if (dup_k >= 0 && ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            a[0] == (_PyJitRef)dup_k && ins->imm >= 0 && ins->imm < 64) {
            if (fn_pub_k >= 0 ||
                (cls_loc_kind == MJ_PEA_LOC_TPL && ins->imm != cls_loc_idx)) {
                return 0;
            }
            fn_pub_k = (int32_t)k;
            init_loc_kind = MJ_PEA_LOC_TPL;
            init_loc_idx = (int16_t)ins->imm;
            continue;
        }
        if (fn_pub_k >= 0 && old_cls_close_k < 0 &&
            ins->op == _PyJIT_OP_own_Close && ins->nargs == 1 &&
            a[0] < (uint32_t)fn_pub_k) {
            int osl = -1;
            int is_cls_load = (init_loc_kind == MJ_PEA_LOC_FRAME)
                ? (mj_is_cur_frame_slot_load(iir, &isp.ins[a[0]], &osl) &&
                   osl == init_loc_idx)
                : (isp.ins[a[0]].op == _PyJIT_OP_tpl_Load &&
                   isp.ins[a[0]].imm == init_loc_idx);
            if (is_cls_load) {
                old_cls_close_k = (int32_t)k;
                continue;
            }
        }
        if (tw_k >= 0 && ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            a[0] == (_PyJitRef)tw_k && ins->imm >= 0 && ins->imm < 64) {
            if (vslot_k >= 0) return 0;
            vslot_k = (int32_t)k;
            vslot_tpl = (int16_t)ins->imm;
            continue;
        }
        if ((tw_k >= 0 && ins->keeper == (_PyJitRef)tw_k) ||
            (dup_k >= 0 && ins->keeper == (_PyJitRef)dup_k)) {
            return 0;
        }
        for (int j = 0; j < ins->nargs; j++) {
            if ((tw_k >= 0 && a[j] == (_PyJitRef)tw_k) ||
                (dup_k >= 0 && a[j] == (_PyJitRef)dup_k)) {
                return 0;
            }
        }
    }
    if (tw_k < 0 || dup_k < 0 || fn_pub_k < 0 || vslot_k < 0 ||
        old_cls_close_k < 0 ||
        (init_loc_kind == MJ_PEA_LOC_TPL && init_loc_idx == vslot_tpl)) {
        return 0;
    }

    ctx->prod_bid = prod_bid;
    ctx->init_bid = (uint32_t)init_bid;
    ctx->n_extra_excl = 0;
    ctx->err_bid = _PyMethodCfg_SuccTarget(m, pbid, 1).raw;
    ctx->tp = tp;
    ctx->is_slots_type = is_slots;
    if (is_slots) {
        /* Record the exact teardown order of subtype_dealloc(): walk from `tp`
         * up the tp_base chain, visiting each class's tp_members in ascending
         * order (matching clear_slots()). */
        int norder = 0;
        PyTypeObject *cur = tp;
        while (cur != &PyBaseObject_Type) {
            Py_ssize_t nmem = Py_SIZE(cur);
            PyMemberDef *mp = cur->tp_members;
            for (Py_ssize_t mi = 0; mi < nmem; mi++, mp++) {
                Py_ssize_t si = (mp->offset - (Py_ssize_t)sizeof(PyObject)) /
                                (Py_ssize_t)sizeof(PyValue);
                assert(si >= 0 && si < k_slots && norder < k_slots);
                ctx->inst_retire_order[norder++] = (uint8_t)si;
            }
            cur = cur->tp_base;
        }
        assert(norder == k_slots);
    }
    else {
        /* subtype_inline_leaf_dealloc() closes inline values in ascending
         * index order 0 .. k_slots - 1. */
        for (int i = 0; i < k_slots; i++) {
            ctx->inst_retire_order[i] = (uint8_t)i;
        }
    }
    ctx->expected_tv = expected_tv;
    ctx->n = k_slots;
    ctx->tw_k = tw_k;
    ctx->to_k = dup_k;
    ctx->pub_k = fn_pub_k;
    ctx->vslot_k = vslot_k;
    ctx->vslot_tpl = vslot_tpl;
    ctx->old_cls_close_k = old_cls_close_k;
    ctx->init_loc_kind = init_loc_kind;
    ctx->init_loc_idx = init_loc_idx;
    ctx->loop_hdr_bid = mj_pea_find_enclosing_loop_hdr(
        m, ctx->dt, prod_bid, (uint32_t)init_bid);
    ctx->loop_local_slot = -1;
    ctx->entered_loop_hdr = 0;
    mj_pea_find_gate_and_raise(ctx);
    return 1;
}

static int32_t
mj_pea_inst_make_mat_oom_tgt(MJMethod *m, int32_t mat_bid, int32_t mat_prefix,
                             const MJMatDesc *prod_md,
                             uint64_t oom_clear_locals, uint64_t oom_clear_tpls,
                             int k_slots, const uint16_t *attr_tpl,
                             const uint8_t *retire_order, uint16_t cls_tpl)
{
    int32_t cloned = mj_pea_clone_mat_for_oom(
        m, mat_bid, mat_prefix, prod_md, oom_clear_locals, oom_clear_tpls);
    if (cloned < 0) return -1;
    return mj_pea_emit_close_only_stub(
        m, k_slots, (uint8_t)((1u << k_slots) - 1u), attr_tpl, retire_order,
        (int32_t)cls_tpl, MJ_PEA_LOC_NONE, -1, cloned, cloned);
}

static int
mj_pea_exit_same_mat_stub(const MJPeaExit *a, const MJPeaExit *b)
{
    if (a->exit_tgt != b->exit_tgt || a->close_only != b->close_only ||
        a->oom_mode != b->oom_mode ||
        a->loc_kind != b->loc_kind || a->loc_idx != b->loc_idx ||
        a->alias_live != b->alias_live || a->alias_owned != b->alias_owned ||
        a->cur_shape != b->cur_shape || a->filled_mask != b->filled_mask ||
        a->norder != b->norder || a->oom_clear_locals != b->oom_clear_locals ||
        a->oom_clear_tpls != b->oom_clear_tpls ||
        a->oom_zero_tpls != b->oom_zero_tpls)
    {
        return 0;
    }
    if (a->norder > 0 && memcmp(a->order, b->order, a->norder) != 0) {
        return 0;
    }
    for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
        if ((a->alias_live & (1u << i)) &&
            (a->alias_kind[i] != b->alias_kind[i] ||
             a->alias_idx[i] != b->alias_idx[i]))
        {
            return 0;
        }
    }
    return 1;
}

static int
mj_pea_inst_emit_cold_mat(MJPeaCtx *ctx, const uint16_t *attr_tpl,
                          uint16_t mat_slot)
{
    MJMethod *m = ctx->m;
    if (ctx->nexits == 0) return 0;
    int32_t oom_bid = -1;
    int32_t stub_bid[MJ_PEA_MAX_EXITS];

    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaExit *ge = &ctx->exits[ei];
        int32_t reused = -1;
        for (int pi = 0; pi < ei; pi++) {
            if (mj_pea_exit_same_mat_stub(&ctx->exits[pi], ge)) {
                reused = stub_bid[pi];
                break;
            }
        }
        if (reused >= 0) {
            stub_bid[ei] = reused;
            mj_pea_patch_exit_edge(m, ge, reused);
            continue;
        }
        int32_t orig_tgt = ge->exit_tgt;
        if (ge->close_only) {
            int32_t cbid = mj_pea_emit_close_only_stub(
                m, ctx->n, ge->filled_mask, attr_tpl, ctx->inst_retire_order,
                (int32_t)ctx->cls_tpl, ge->loc_kind, ge->loc_idx,
                orig_tgt, (int32_t)ge->bid);
            if (cbid < 0) return -1;
            stub_bid[ei] = cbid;
            mj_pea_patch_exit_edge(m, ge, cbid);
            continue;
        }
        int32_t mat_tgt = -1;
        int32_t mat_prefix = -1;
        int32_t oom_chain_tgt = -1;
        mj_pea_classify_exit_oom_tgt(m, orig_tgt, &mat_tgt, &mat_prefix,
                                     &oom_chain_tgt);
        if (mat_prefix < 0 && oom_chain_tgt >= 0 &&
            _PyMethodCfg_TermKind(m, jit_block_id(oom_chain_tgt)) == MJ_TERM_JUMP &&
            _PyJitIR_NIns(_PyMethodCfg_BlockIR(m, jit_block_id(oom_chain_tgt))) > 0)
        {
            mat_prefix = oom_chain_tgt;
        }
        JitBlockId prod_mat_bid = mj_pea_prod_mat_block(m, ctx);
        const MJMatDesc *prod_md = jit_block_is_valid(prod_mat_bid)
            ? _PyMethodCfg_TermMaterialize(m, prod_mat_bid)->desc : NULL;
        uint32_t prod_bmask = jit_block_is_valid(prod_mat_bid)
            ? _PyMethodCfg_MatBorrowedParamMask(m, prod_mat_bid) : 0u;
        int32_t exit_oom = -1;
        if (ge->oom_mode == MJ_PEA_OOM_DISCARD_ROOT) {
            int32_t raise_tgt = -1;
            if (mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                      &raise_tgt) < 0)
            {
                return -1;
            }
            int32_t disc_tgt = raise_tgt;
            if (ge->oom_clear_locals != 0 || ge->oom_clear_tpls != 0) {
                disc_tgt = mj_pea_emit_clear_locals_stub(
                    m, ge->oom_clear_locals, ge->oom_clear_tpls, 0,
                    raise_tgt, (int32_t)ge->bid);
                if (disc_tgt < 0) return -1;
            }
            disc_tgt = mj_pea_wrap_mat_prefix(m, mat_prefix, disc_tgt);
            if (disc_tgt < 0) return -1;
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, (uint8_t)((1u << ctx->n) - 1u), attr_tpl,
                ctx->inst_retire_order, (int32_t)ctx->cls_tpl, MJ_PEA_LOC_NONE,
                -1, disc_tgt, (int32_t)ge->bid);
            if (exit_oom < 0) return -1;
        }
        else if (ge->oom_mode == MJ_PEA_OOM_DISCARD_INNER) {
            int32_t outer_mat = mj_pea_make_outer_mat_raise(
                m, prod_md, prod_bmask, (int32_t)ge->bid);
            if (outer_mat < 0) return -1;
            int32_t disc_tgt = outer_mat;
            if (ge->oom_clear_tpls != 0) {
                disc_tgt = mj_pea_emit_clear_locals_stub(
                    m, 0, ge->oom_clear_tpls, 0, outer_mat, (int32_t)ge->bid);
                if (disc_tgt < 0) return -1;
            }
            disc_tgt = mj_pea_wrap_mat_prefix(m, mat_prefix, disc_tgt);
            if (disc_tgt < 0) return -1;
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, (uint8_t)((1u << ctx->n) - 1u), attr_tpl,
                ctx->inst_retire_order, (int32_t)ctx->cls_tpl, MJ_PEA_LOC_NONE,
                -1, disc_tgt, (int32_t)ge->bid);
            if (exit_oom < 0) return -1;
        }
        else if (oom_chain_tgt >= 0) {
            int32_t next_tgt = oom_chain_tgt;
            if (ge->oom_clear_locals != 0 || ge->oom_clear_tpls != 0 ||
                ge->oom_zero_tpls != 0)
            {
                next_tgt = mj_pea_emit_clear_locals_stub(
                    m, ge->oom_clear_locals, ge->oom_clear_tpls,
                    ge->oom_zero_tpls, next_tgt, (int32_t)ge->bid);
                if (next_tgt < 0) return -1;
            }
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, (uint8_t)((1u << ctx->n) - 1u), attr_tpl,
                ctx->inst_retire_order, (int32_t)ctx->cls_tpl, MJ_PEA_LOC_NONE,
                -1, next_tgt, (int32_t)ge->bid);
            if (exit_oom < 0) return -1;
        }
        else if (mat_tgt >= 0) {
            exit_oom = mj_pea_inst_make_mat_oom_tgt(
                m, mat_tgt, mat_prefix, prod_md, ge->oom_clear_locals,
                ge->oom_clear_tpls, ctx->n, attr_tpl,
                ctx->inst_retire_order, ctx->cls_tpl);
            if (exit_oom < 0) return -1;
        }
        else if (ge->oom_clear_locals != 0) {
            int32_t raise_tgt = -1;
            if (mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                      &raise_tgt) < 0)
            {
                return -1;
            }
            int32_t clr_bid = mj_pea_emit_clear_locals_stub(
                m, ge->oom_clear_locals, 0, 0, raise_tgt, (int32_t)ge->bid);
            if (clr_bid < 0) return -1;
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, (uint8_t)((1u << ctx->n) - 1u), attr_tpl,
                ctx->inst_retire_order, (int32_t)ctx->cls_tpl,
                MJ_PEA_LOC_NONE, -1, clr_bid, (int32_t)ge->bid);
            if (exit_oom < 0) return -1;
        }
        else {
            if (oom_bid < 0) {
                int32_t raise_tgt = -1;
                if (mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word,
                                          &raise_tgt) < 0) {
                    return -1;
                }
                oom_bid = mj_pea_emit_close_only_stub(
                    m, ctx->n, (uint8_t)((1u << ctx->n) - 1u), attr_tpl,
                    ctx->inst_retire_order, (int32_t)ctx->cls_tpl,
                    MJ_PEA_LOC_NONE, -1, raise_tgt, (int32_t)ctx->init_bid);
                if (oom_bid < 0) return -1;
            }
            exit_oom = oom_bid;
        }
        uint64_t meta = ((uint64_t)(ge->norder & 0xFu)) |
                        ((uint64_t)ge->cur_shape << 4);
        for (int j = 0; j < (int)ge->norder; j++) {
            meta |= ((uint64_t)(ge->order[j] & 0x7u)) << (12 + j * 3);
        }
        PyValue meta_v = PyValue_FromInt64((int64_t)meta);
        JitBlockId gbid = jit_block_id((int32_t)ge->bid);
        JitBlockId alloc_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, gbid);
        JitBlockId init_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, gbid);
        if (!jit_block_is_valid(alloc_bid) || !jit_block_is_valid(init_bid)) {
            return -1;
        }

        uint32_t raw_mat_pw = mj_block_origin_word(m, gbid);
        uint32_t mat_pw = raw_mat_pw < m->nwords ? raw_mat_pw : 0u;
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, alloc_bid.v, mat_pw, MJ_FRAME_LIVE, NULL);
        _PyJitRef fn_c = _PyMethodJit_BeConst(
            &abe, _PyJIT_REP_PTR,
            (int64_t)(uintptr_t)(void (*)(void))(
                ctx->is_slots_type ? mj_pea_alloc_slots_instance
                                   : mj_pea_alloc_shaped_instance));
        _PyJitRef tp_c = _PyMethodJit_BeLoadTpl(&abe, jit_tpl_slot((uint16_t)(ctx->cls_tpl)), _PyJIT_REP_WORD);
        _PyJitRef mt_c = _PyMethodJit_BeConst(
            &abe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(meta_v));
        _PyJitRef c_args[3] = { fn_c, tp_c, mt_c };
        int32_t c_succs[2] = { init_bid.v, exit_oom };
        int16_t c_pslots[2] = { (int16_t)mat_slot, -1 };
        _PyMethodCfg_SetCases(m, alloc_bid, _PyJIT_OP_call_CValue1,
                              c_args, 3, _PyJIT_NO_REF, 2, 0,
                              c_succs, c_pslots, NULL);

        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, init_bid.v, mat_pw, MJ_FRAME_LIVE, NULL);
        _PyJitRef ow = _PyMethodJit_BeLoadTpl(&ibe, jit_tpl_slot((uint16_t)(mat_slot)), _PyJIT_REP_WORD);
        _PyJitRef oo = _PyMethodJit_BeEmitUnary(
            &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, ow);
        _PyJitRef z = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_WORD, 0);
        int64_t mat_attr0 = ctx->is_slots_type
            ? (int64_t)sizeof(PyObject) : MJ_PEA_INST_ATTR0_OFF;
        for (int i = 0; i < ctx->n; i++) {
            if (!(ge->filled_mask & (1u << i))) continue;
            _PyJitRef av = _PyMethodJit_BeLoadTpl(&ibe, jit_tpl_slot((uint16_t)(attr_tpl[i])), _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(&ibe, jit_tpl_slot((uint16_t)(attr_tpl[i])), z);
            _PyMethodJit_BeStoreOwnedAtOff(
                &ibe, oo, mat_attr0 + (int64_t)i * MJ_PEA_INST_SLOT_STRIDE, av);
        }
        mj_pea_emit_store_with_aliases(&ibe, ge, ow);
        _PyJitRef cls_v = _PyMethodJit_BeLoadTpl(&ibe, jit_tpl_slot((uint16_t)(ctx->cls_tpl)), _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&ibe, jit_tpl_slot((uint16_t)(ctx->cls_tpl)), z);
        _PyMethodJit_BeCloseEx(&ibe, cls_v, 1);
        _PyMethodCfg_SetJumpTarget(m, init_bid, mj_target_from_raw(orig_tgt));
        if (m->failed) return -1;
        stub_bid[ei] = alloc_bid.v;
        mj_pea_patch_exit_edge(m, ge, alloc_bid.v);
    }
    return 0;
}

/* ---- Unified Commit + Driver ---- */

static int
mj_pea_commit(MJPeaCtx *ctx)
{
    MJMethod *m = ctx->m;
    uint16_t slot_tpl[MJ_PEA_MAX_ATTRS];
    for (int i = 0; i < ctx->n; i++) {
        slot_tpl[i] = (uint16_t)(m->plan.max_tpl_slots++);
    }
    int has_any_cg = 0;
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].has_close_guard) {
            has_any_cg = 1;
            break;
        }
    }
    uint16_t mat_slot = (ctx->kind != MJ_PEA_KIND_TUPLE || ctx->nexits > 0 || has_any_cg)
        ? (uint16_t)(m->plan.max_tpl_slots++) : 0;
    if (ctx->kind == MJ_PEA_KIND_INST) {
        ctx->cls_tpl = (uint16_t)(m->plan.max_tpl_slots++);
    }
    uint8_t transferred_mask = (ctx->kind == MJ_PEA_KIND_TUPLE)
        ? mj_pea_tuple_transferred_mask(ctx) : 0;

    if (ctx->kind == MJ_PEA_KIND_TUPLE) {
        if (mj_pea_tuple_rewrite_producer(ctx, slot_tpl) < 0) return -1;
    }
    else if (ctx->kind == MJ_PEA_KIND_LIST) {
        if (mj_pea_list_rewrite_producer(ctx, slot_tpl) < 0) return -1;
    }
    else {
        _PyMethodCfg_SetJump(m, jit_block_id((int32_t)ctx->prod_bid),
                             jit_block_id((int32_t)ctx->init_bid));
    }

    if (mj_pea_apply_clone(ctx) < 0) return -1;
    for (int i = 0; i < ctx->nblks; i++) {
        if (mj_pea_rebuild_block(ctx, &ctx->blks[i], slot_tpl,
                                 transferred_mask) < 0) {
            return -1;
        }
    }
    int rc = (ctx->kind == MJ_PEA_KIND_TUPLE)
        ? mj_pea_tuple_emit_cold_mat(ctx, slot_tpl, mat_slot)
        : (ctx->kind == MJ_PEA_KIND_LIST)
        ? mj_pea_list_emit_cold_mat(ctx, slot_tpl, mat_slot)
        : mj_pea_inst_emit_cold_mat(ctx, slot_tpl, mat_slot);
    if (rc < 0) return -1;
    m->stats.pea_tuples_sunk++;
    return 1;
}

static inline int
mj_pea_is_cand_block(const MJMethod *m, MJPeaKind kind, uint32_t bi)
{
    JitBlockId bid = jit_block_id((int32_t)bi);
    if (_PyMethodCfg_IsCold(m, bid)) return 0;
    MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
    if (kind == MJ_PEA_KIND_TUPLE) {
        return tk == MJ_TERM_CASES &&
               _PyMethodCfg_TermCases(m, bid)->call_op == _PyJIT_OP_obj_AllocTuple;
    }
    if (kind == MJ_PEA_KIND_INST) {
        return tk == MJ_TERM_ALLOC_INIT;
    }
    if (tk == MJ_TERM_CASES &&
        _PyMethodCfg_TermCases(m, bid)->call_op == _PyJIT_OP_obj_BuildList) {
        return 1;
    }
    uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
    if ((tk == MJ_TERM_BRANCH || tk == MJ_TERM_JUMP) && ng >= 2) {
        for (uint16_t g = 0; g < ng; g++) {
            int32_t gt = _PyMethodCfg_GuardTarget(m, bid, g).v;
            if (gt >= 0 && _PyMethodCfg_IsCold(m, jit_block_id(gt)) &&
                _PyMethodCfg_TermKind(m, jit_block_id(gt)) == MJ_TERM_CASES &&
                _PyMethodCfg_TermCases(m, jit_block_id(gt))->call_op ==
                    _PyJIT_OP_obj_BuildList) {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_pea_has_cand(const MJMethod *m, MJPeaKind kind)
{
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m); bi++) {
        if (mj_pea_is_cand_block(m, kind, bi)) {
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_try_sink_at(MJMethod *m, const MJDomTree *dt, int nfixed,
                   const uint32_t *pred_count, const uint8_t *is_entry_blk,
                   MJPeaKind kind, uint32_t bi, MJPeaCtx *ctx)
{
    memset(ctx, 0, offsetof(MJPeaCtx, blks));
    ctx->nblks = 0;
    ctx->nexits = 0;
    ctx->kind = kind;
    ctx->m = m;
    ctx->dt = dt;
    ctx->nfixed = nfixed;
    ctx->pred_count = pred_count;
    ctx->is_entry_blk = is_entry_blk;

    int parsed = (kind == MJ_PEA_KIND_TUPLE) ? mj_pea_tuple_parse_init(ctx, bi)
               : (kind == MJ_PEA_KIND_LIST)  ? mj_pea_list_parse_init(ctx, bi)
                                             : mj_pea_inst_parse_init(ctx, bi);
    if (!parsed) return 0;

    uint32_t start_k = (kind == MJ_PEA_KIND_INST)
        ? (uint32_t)(ctx->pub_k > ctx->vslot_k ? ctx->pub_k : ctx->vslot_k) + 1u
        : (uint32_t)ctx->pub_k + 1u;
    MJPeaBlkState init_st;
    memset(&init_st, 0, sizeof(init_st));
    init_st.loc_kind = ctx->init_loc_kind;
    init_st.loc_idx = ctx->init_loc_idx;
    {
        const _PyJitIR *iir = _PyMethodCfg_BlockIR(
            m, jit_block_id((int32_t)ctx->init_bid));
        uint32_t iir_n = _PyJitIR_NIns(iir);
        uint8_t pre_unc_s[256];
        uint8_t *pre_unc = (iir_n <= 256)
            ? pre_unc_s : _PyJitZone_Alloc(&m->zone, iir_n);
        if (pre_unc != NULL) {
            memset(pre_unc, 0, iir_n);
        }
        init_st.unc_slot_mask = mj_pea_init_pre_start_unc(
            ctx, iir, start_k, pre_unc);
    }
    if (kind == MJ_PEA_KIND_INST) {
        init_st.alias_live = 1u;
        init_st.alias_owned = 1u;
        init_st.alias_kind[0] = MJ_PEA_LOC_TPL;
        init_st.alias_idx[0] = ctx->vslot_tpl;
    }
    else {
        init_st.cslot_mask = ctx->init_cslot_mask;
        memcpy(init_st.cslot_val, ctx->init_cslot_val, sizeof(init_st.cslot_val));
    }
    if (!mj_pea_add_blk(ctx, ctx->init_bid, start_k, &init_st, 0)) return 0;

    /* Fixed-point classification over the discovered escape-free region.
     *
     * When a new predecessor merges into an already-visited block,
     * mj_pea_add_blk() rejects any mismatch in structural/materialization
     * state (loc_kind/loc_idx, cleared/departed, aliases, and instance
     * shape/filled/order) and only narrows monotone optimistic facts
     * (res_slot_dead, moved_tpl_dead, cslot_mask, ctpl_mask).  Losing a
     * known constant can undo a constant-folded branch or constant-index
     * read and expose additional successors, so the block's per-pass
     * classification fields are reset and recomputed.
     *
     * Previously recorded ctx->exits stay valid across revisits because
     * mj_pea_add_exit() deduplicates by (bid, guard_idx) and records only
     * the structural materialization state that mj_pea_add_blk() requires
     * to match identically on every entry edge.  Because this loop is
     * strictly read-only analysis (all IR/CFG mutations happen only in
     * mj_pea_commit() after mj_pea_verify_region()), returning 0 when the
     * iteration bound is exceeded safely abandons the candidate with the
     * method untouched. */
    int reclass_iters = 0;
    for (;;) {
        int any_work = 0;
        for (int idx = 0; idx < ctx->nblks; idx++) {
            MJPeaBlk *rb = &ctx->blks[idx];
            if (!rb->needs_reclassify) {
                continue;
            }
            rb->needs_reclassify = 0;
            rb->const_branch_succ = -1;
            rb->close_k = -1;
            rb->retire_fixed_k = -1;
            rb->clr_store_k = -1;
            rb->has_close_guard = 0;
            rb->elem_guard_after = 0;
            rb->retired = 0;
            rb->is_loop_retire = 0;
            rb->is_jump_warm_backedge = 0;
            rb->init_overwrite_k = -1;
            rb->init_overwrite_slot = -1;
            rb->dead_spill_tpls = 0;
            for (int ei = 0; ei < MJ_PEA_MAX_ELEMS; ei++) {
                rb->elem_reads[ei] = 0;
                rb->elem_k[ei] = -1;
                rb->elem_dup_k[ei] = -1;
            }
            any_work = 1;
            uint32_t nins = _PyJitIR_NIns(_PyMethodCfg_BlockIR(
                m, jit_block_id((int32_t)rb->bid)));
            uint8_t tag_s[256], ic_s[256];
            int64_t cv_s[256], gov_s[256];
            _PyJitRef gor_s[256];
            int32_t gog_s[256];
            uint8_t *tag = nins <= 256 ? tag_s : _PyJitZone_Alloc(&m->zone, nins);
            uint8_t *ic = nins <= 256 ? ic_s : _PyJitZone_Alloc(&m->zone, nins);
            int64_t *cv = nins <= 256 ? cv_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(int64_t));
            _PyJitRef *gor = NULL;
            int64_t *gov = NULL;
            int32_t *gog = NULL;
            if (kind == MJ_PEA_KIND_INST) {
                gor = nins <= 256 ? gor_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(_PyJitRef));
                gov = nins <= 256 ? gov_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(int64_t));
                gog = nins <= 256 ? gog_s : _PyJitZone_Alloc(&m->zone, nins * sizeof(int32_t));
                if (gor == NULL || gov == NULL || gog == NULL) return -1;
            }
            if (tag == NULL || ic == NULL || cv == NULL) return -1;
            if (!mj_pea_classify_block(ctx, rb, tag, ic, cv,
                                       gor, gov, gog, 1)) {
                return 0;
            }
        }
        if (!any_work) {
            break;
        }
        if (++reclass_iters > MJ_PEA_MAX_BLOCKS * 4) {
            return 0;
        }
    }
    if (!mj_pea_verify_region(ctx)) return 0;
    return mj_pea_commit(ctx);
}

static int
mj_pea_run_pass(MJMethod *m, MJPassCtx *ctx, int nfixed, MJPeaKind kind,
                MJPeaCtx **pctx)
{
    int any_sunk = 0;
    for (int round = 0; round < 16; round++) {
        if (m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
        if (!mj_pea_has_cand(m, kind)) break;
        const MJDomTree *dt = _PyMethodAn_Dom(
            ctx, MJ_AN_DOM_STRUCT | MJ_AN_DOM_IDOM | MJ_AN_DOM_LOOPS);
        if (m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
        if (m->failed) {
            return -1;
        }
        if (dt == NULL) {
            break;
        }
        uint32_t nb = _PyMethodCfg_NumBlocks(m);
        uint32_t *pred_count = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
        uint8_t *is_entry_blk = _PyJitZone_Alloc(&m->zone, (size_t)nb);
        if (pred_count == NULL || is_entry_blk == NULL) return -1;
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
            if (!dt->reach[bi] || !mj_pea_is_cand_block(m, kind, bi)) continue;
            if (!mj_work(m, 32u)) {
                return MJ_PASS_BUDGET;
            }
            if (*pctx == NULL) {
                *pctx = PyMem_RawMalloc(sizeof(MJPeaCtx));
                if (*pctx == NULL) {
                    return -1;
                }
            }
            int r = mj_pea_try_sink_at(m, dt, nfixed, pred_count, is_entry_blk,
                                       kind, bi, *pctx);
            if (m->budget.exhausted) {
                return MJ_PASS_BUDGET;
            }
            if (r < 0) return -1;
            if (r > 0) {
                any_sunk = 1;
                sunk_this_round = 1;
                break;
            }
        }
        if (!sunk_this_round) break;
    }
    return any_sunk;
}

static int
mj_pea_mat_desc_compatible_for_nonraise(const MJMatDesc *cand,
                                        const MJMatDesc *ref)
{
    if (cand == NULL || ref == NULL ||
        (cand->flags & MJ_MAT_F_RAISE) != 0)
    {
        return 0;
    }
    const uint8_t eq_flags = (uint8_t)(
        MJ_MAT_F_IS_INIT | MJ_MAT_F_FN_OWNED | MJ_MAT_F_BOUND_OWNED |
        MJ_MAT_F_CHAIN | MJ_MAT_F_SYNC_CORO);
    if ((cand->flags & eq_flags) != (ref->flags & eq_flags) ||
        cand->origin_cw != ref->origin_cw ||
        cand->resume_cw != ref->resume_cw ||
        cand->call_w != ref->call_w ||
        cand->ret_w != ref->ret_w ||
        cand->return_slot != ref->return_slot ||
        cand->nslots != ref->nslots ||
        cand->tpl_base != ref->tpl_base ||
        cand->tpl_count != ref->tpl_count)
    {
        return 0;
    }
    if ((ref->flags & MJ_MAT_F_CHAIN) != 0) {
        const MJMatChain *c1 = (const MJMatChain *)(const void *)cand->callee_exec;
        const MJMatChain *c2 = (const MJMatChain *)(const void *)ref->callee_exec;
        if (c1 == NULL || c2 == NULL || c1->has_pub || c2->has_pub ||
            c1->npost_closes > 0 || c2->npost_closes > 0) {
            return 0;
        }
        if (c1 != c2 &&
            (c1->outer_exec != c2->outer_exec ||
             c1->inner_exec != c2->inner_exec ||
             c1->outer_call_w != c2->outer_call_w ||
             c1->outer_ret_w != c2->outer_ret_w ||
             c1->outer_return_slot != c2->outer_return_slot ||
             c1->outer_flags != c2->outer_flags ||
             c1->inner_flags != c2->inner_flags ||
             c1->inner_call_w != c2->inner_call_w ||
             c1->inner_ret_w != c2->inner_ret_w ||
             c1->inner_return_slot != c2->inner_return_slot ||
             c1->inner_vframe_off != c2->inner_vframe_off))
        {
            return 0;
        }
    }
    else if (cand->callee_exec != ref->callee_exec) {
        return 0;
    }
    return 1;
}

/* Lower hot MJ_TERM_CASES(arith.ValueCompareTruth) blocks in PEA-candidate
 * methods to a guarded inline-scalar (float/int51) MJ_TERM_BRANCH fast path
 * with a clean cold exit_interpret / materialize fallback.
 *
 * When both operands are inline numbers (FloatOperands || BothInlineInt),
 * neither custom __lt__/__eq__ nor exceptions can run, so PEA can keep virtual
 * objects live across both branches while materializing cleanly on the cold
 * fallback arm before any Python comparison executes. */
static int
mj_pea_find_valcmp_slow_exit(MJMethod *m, uint32_t bi, uint32_t *out_word,
                             int32_t *out_slow_bid)
{
    JitBlockId bid = jit_block_id((int32_t)bi);
    int32_t err_bid = _PyMethodCfg_SuccTarget(m, bid, 2).raw;
    JitBlockId ebid = JIT_BLOCK_NONE;
    MJTermKind etk = MJ_TERM_NONE;
    uint32_t raise_w = UINT32_MAX;
    if (mj_raw_is_exit(err_bid)) {
        const MJExitAction *act = _PyMethodCfg_ExitAction(m, mj_raw_to_exit(err_bid));
        if (act->kind == MJ_EXIT_RAISE && act->word < m->nwords) {
            raise_w = act->word;
        }
        else {
            return 0;
        }
    }
    else {
        if (err_bid < 0 || (uint32_t)err_bid >= _PyMethodCfg_NumBlocks(m) ||
            !_PyMethodCfg_IsCold(m, jit_block_id(err_bid))) {
            return 0;
        }
        ebid = jit_block_id(err_bid);
        etk = _PyMethodCfg_TermKind(m, ebid);
        if (etk == MJ_TERM_EXIT_RAISE &&
            _PyMethodCfg_TermExitRaise(m, ebid)->word < m->nwords) {
            raise_w = _PyMethodCfg_TermExitRaise(m, ebid)->word;
        }
    }
    if (raise_w < m->nwords) {
        uint32_t w = raise_w;
        if (_PyMethodCfg_PyWord(m, bid) == (int32_t)w) {
            *out_word = w;
            *out_slow_bid = -1;
            return 1;
        }
        /* Check every hot predecessor of `bi` is at the same py_word `w` with
         * no frame-slot writes or closes (e.g. FbHeader.counter tick block). */
        int found_hot_pred = 0;
        for (uint32_t pi = 0; pi < _PyMethodCfg_NumBlocks(m); pi++) {
            JitBlockId pbid = jit_block_id((int32_t)pi);
            if (_PyMethodCfg_IsCold(m, pbid) ||
                !mj_block_targets(m, pbid, (int32_t)bi, MJ_EDGE_ALL)) {
                continue;
            }
            found_hot_pred = 1;
            if (_PyMethodCfg_PyWord(m, pbid) != (int32_t)w) {
                return 0;
            }
            const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pbid);
            JitInsSpan psp = _PyJitIR_Span(pir);
            for (uint32_t k = 0; k < psp.n; k++) {
                const _PyJitIns *ins = &psp.ins[k];
                int sl = -1;
                if (mj_is_cur_frame_slot_store(pir, ins, &sl) ||
                    ins->op == _PyJIT_OP_own_Close ||
                    (_PyJit_Ops[ins->op].effects &
                     (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_raises |
                      _PyJIT_EFFECT_releases)) != 0) {
                    return 0;
                }
            }
        }
        if (found_hot_pred) {
            *out_word = w;
            *out_slow_bid = -1;
            return 1;
        }
    }
    else if (etk == MJ_TERM_MATERIALIZE) {
        /* Inlined callee: reuse a compatible non-raise MJ_TERM_MATERIALIZE exit
         * from every hot predecessor's counter/guard cold path, verifying exact
         * frame-chain, resume_cw, ownership, and template-layout match. */
        const MJMatDesc *ref_md = _PyMethodCfg_TermMaterialize(m, ebid)->desc;
        if (ref_md == NULL) {
            return 0;
        }
        int found_hot_pred = 0;
        int32_t found_mat = -1;
        for (uint32_t pi = 0; pi < _PyMethodCfg_NumBlocks(m); pi++) {
            JitBlockId pbid = jit_block_id((int32_t)pi);
            if (_PyMethodCfg_IsCold(m, pbid) ||
                !mj_block_targets(m, pbid, (int32_t)bi, MJ_EDGE_ALL)) {
                continue;
            }
            found_hot_pred = 1;
            uint16_t png = _PyMethodCfg_NumGuards(m, pbid);
            if (png == 0) return 0;
            const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, pbid);
            JitInsSpan psp = _PyJitIR_Span(pir);
            for (uint32_t k = 0; k < psp.n; k++) {
                const _PyJitIns *ins = &psp.ins[k];
                int sl = -1;
                if (mj_is_cur_frame_slot_store(pir, ins, &sl) ||
                    ins->op == _PyJIT_OP_tpl_Store ||
                    ins->op == _PyJIT_OP_own_Close ||
                    (_PyJit_Ops[ins->op].effects &
                     (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_raises |
                      _PyJIT_EFFECT_releases)) != 0)
                {
                    return 0;
                }
            }
            int32_t pred_mat = -1;
            for (uint16_t g = 0; g < png; g++) {
                int32_t gt = _PyMethodCfg_GuardTarget(m, pbid, g).v;
                if (gt < 0 || (uint32_t)gt >= _PyMethodCfg_NumBlocks(m)) continue;
                JitBlockId gbid = jit_block_id(gt);
                if (!_PyMethodCfg_IsCold(m, gbid)) continue;
                MJTermKind gtk = _PyMethodCfg_TermKind(m, gbid);
                if (gtk == MJ_TERM_MATERIALIZE &&
                    mj_pea_mat_desc_compatible_for_nonraise(
                        _PyMethodCfg_TermMaterialize(m, gbid)->desc, ref_md))
                {
                    pred_mat = gt;
                    break;
                }
                if (gtk == MJ_TERM_JUMP && _PyMethodCfg_NumGuards(m, gbid) == 1) {
                    int32_t gt2 = _PyMethodCfg_GuardTarget(m, gbid, 0).v;
                    if (gt2 >= 0 && (uint32_t)gt2 < _PyMethodCfg_NumBlocks(m) &&
                        _PyMethodCfg_IsCold(m, jit_block_id(gt2)) &&
                        _PyMethodCfg_TermKind(m, jit_block_id(gt2)) == MJ_TERM_MATERIALIZE &&
                        mj_pea_mat_desc_compatible_for_nonraise(
                            _PyMethodCfg_TermMaterialize(m, jit_block_id(gt2))->desc,
                            ref_md))
                    {
                        pred_mat = gt2;
                        break;
                    }
                }
            }
            if (pred_mat < 0) return 0;
            if (found_mat < 0) {
                found_mat = pred_mat;
            }
            else if (found_mat != pred_mat) {
                return 0;
            }
        }
        if (found_hot_pred && found_mat >= 0) {
            int32_t bpw = _PyMethodCfg_PyWord(m, bid);
            *out_word = (bpw >= 0) ? (uint32_t)bpw : 0u;
            *out_slow_bid = found_mat;
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_lower_scalar_compare_cases(MJMethod *m)
{
    static_assert(Py_LT == 0 && Py_LE == 1 && Py_EQ == 2 &&
                  Py_NE == 3 && Py_GT == 4 && Py_GE == 5,
                  "ValueCompareTruth relation enum matches Py_LT..Py_GE");
    int changed = 0;
    uint32_t orig_nb = _PyMethodCfg_NumBlocks(m);
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (_PyMethodCfg_IsCold(m, bid) ||
            _PyMethodCfg_TermKind(m, bid) != MJ_TERM_CASES) {
            continue;
        }
        const MJTermCases *tc = _PyMethodCfg_TermCases(m, bid);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        MJTarget s0 = _PyMethodCfg_SuccTarget(m, bid, 0);
        MJTarget s1 = _PyMethodCfg_SuccTarget(m, bid, 1);
        MJTarget s2 = _PyMethodCfg_SuccTarget(m, bid, 2);
        if (tc->call_op != _PyJIT_OP_arith_ValueCompareTruth ||
            tc->ncases != 3 || tc->call_nargs != 3 ||
            !mj_target_is_valid(s0) || !mj_target_is_valid(s1) ||
            !mj_target_is_valid(s2) ||
            sp.n + 10 >= _PyJIT_MAX_INS ||
            _PyMethodCfg_NumGuards(m, bid) + 1 >= MJ_MAX_BLOCK_GUARDS) {
            continue;
        }
        _PyJitRef rel_ref = tc->call_args[0];
        _PyJitRef a_ref = tc->call_args[1];
        _PyJitRef b_ref = tc->call_args[2];
        if (rel_ref >= sp.n || a_ref >= sp.n || b_ref >= sp.n ||
            sp.ins[rel_ref].op != _PyJIT_OP_core_Const) {
            continue;
        }
        int64_t rel_val = sp.ins[rel_ref].imm;
        if (rel_val < Py_LT || rel_val > Py_GE) {
            continue;
        }
        /* Skip if either operand is a constant non-numeric object (str/None/bool),
         * and require numeric evidence on at least one operand so polymorphic
         * custom-object TestBranch.Generic (e.g. k == i) stays in-unit. */
        int skip_non_num = 0;
        int has_num_hint = 0;
        uint64_t always_flt = _PyMethodCfg_SlotMasks(m, bid).floats;
        _PyJitRef opds[2] = { a_ref, b_ref };
        for (int oi = 0; oi < 2; oi++) {
            const _PyJitIns *oins = &sp.ins[opds[oi]];
            if (oins->op == _PyJIT_OP_core_Const) {
                if (!_PyValue_BitsAreInlineNumber((uintptr_t)oins->imm)) {
                    skip_non_num = 1;
                    break;
                }
                has_num_hint = 1;
            }
            else {
                const _PyJitOpInfo *oinfo = &_PyJit_Ops[oins->op];
                for (int ei = 0; ei < oinfo->nensures; ei++) {
                    if (oinfo->ensures[ei].subject == _PyJIT_FACT_RESULT &&
                        (oinfo->ensures[ei].fact == _PyJIT_FACT_INLINE_INT ||
                         oinfo->ensures[ei].fact == _PyJIT_FACT_INLINE_FLOAT))
                    {
                        has_num_hint = 1;
                        break;
                    }
                }
                int osl = -1;
                if (!has_num_hint &&
                    mj_is_cur_frame_slot_load(ir, oins, &osl) &&
                    osl >= 0 && osl < 64 &&
                    (always_flt & (UINT64_C(1) << osl)) != 0)
                {
                    has_num_hint = 1;
                }
            }
        }
        if (skip_non_num || !has_num_hint) {
            continue;
        }
        /* Verify block IR has no side effects other than Frame.instr_ptr store. */
        int pure_body = 1;
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if ((ins->op == _PyJIT_OP_frame_WriteHdr ||
                 ins->op == _PyJIT_OP_frame_InitHdr) &&
                ins->field == _PyJIT_FIELD_Frame_instr_ptr) {
                continue;
            }
            if ((info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_runs_python |
                                  _PyJIT_EFFECT_raises | _PyJIT_EFFECT_releases |
                                  _PyJIT_EFFECT_allocates)) != 0) {
                pure_body = 0;
                break;
            }
        }
        if (!pure_body) {
            continue;
        }
        uint32_t exit_word = 0;
        int32_t slow_bid = -1;
        if (!mj_pea_find_valcmp_slow_exit(m, bi, &exit_word, &slow_bid)) {
            continue;
        }
        if (slow_bid < 0) {
            JitBlockId sbid = _PyMethodCfg_AddBlock(m, -1, 1);
            if (!jit_block_is_valid(sbid)) {
                return -1;
            }
            _PyMethodCfg_SetExitInterpret(m, sbid, exit_word);
            slow_bid = sbid.v;
        }
        JitBlockId guard_slow = _PyMethodCfg_SealRegionExit(
            m, bid, jit_block_id(slow_bid));
        if (!jit_block_is_valid(guard_slow)) {
            return -1;
        }
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, (int32_t)bi, exit_word, MJ_FRAME_LIVE, NULL);
        _PyJitRef flt_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_val_FloatOperands, _PyJIT_REP_BOOL, a_ref, b_ref);
        _PyJitRef int_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, a_ref, b_ref);
        _PyJitRef num_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, flt_ok, int_ok);
        if (_PyMethodJit_BeEmitGuard(&be, num_ok, guard_slow.v) < 0) {
            return -1;
        }
        _PyJitRef da = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, a_ref);
        _PyJitRef db = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, b_ref);
        _PyJitRef cmp;
        int swap_succ = 0;
        switch (rel_val) {
            case Py_LT:
                cmp = _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_arith_LtDoubles,
                                               _PyJIT_REP_BOOL, da, db);
                break;
            case Py_LE:
                cmp = _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_arith_LeDoubles,
                                               _PyJIT_REP_BOOL, da, db);
                break;
            case Py_EQ:
                cmp = _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_arith_EqDoubles,
                                               _PyJIT_REP_BOOL, da, db);
                break;
            case Py_NE:
                cmp = _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_arith_EqDoubles,
                                               _PyJIT_REP_BOOL, da, db);
                swap_succ = 1;
                break;
            case Py_GT:
                cmp = _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_arith_LtDoubles,
                                               _PyJIT_REP_BOOL, db, da);
                break;
            case Py_GE:
            default:
                cmp = _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_arith_LeDoubles,
                                               _PyJIT_REP_BOOL, db, da);
                break;
        }
        if (m->failed) {
            return -1;
        }
        _PyMethodCfg_SetBranchTarget(m, bid, cmp,
                                     swap_succ ? s1 : s0,
                                     swap_succ ? s0 : s1);
        changed = 1;
    }
    if (changed && _PyMethodCfg_SealPending(m) < 0) {
        return -1;
    }
    return changed;
}

int
_PyMethodPass_Pea(MJMethod *m, MJPassCtx *ctx)
{
    /* Scan for PEA candidates BEFORE paying for dominator/idom construction:
     * methods with zero alloc candidates skip domtree work altogether. */
    const MJCandScan *cs = _PyMethodAn_CandScan(ctx);
    if (!cs->has_pea_cand || m->code == NULL || _PyMethodCfg_NumBlocks(m) < 2) {
        return 0;
    }
    int any_sunk = 0;
    int cmp_changed = mj_pea_lower_scalar_compare_cases(m);
    if (m->budget.exhausted) {
        return MJ_PASS_BUDGET;
    }
    if (cmp_changed < 0) return -1;
    if (cmp_changed > 0) {
        any_sunk = 1;
    }
    static const MJPeaKind order[3] = {
        MJ_PEA_KIND_TUPLE, MJ_PEA_KIND_INST, MJ_PEA_KIND_LIST
    };
    int nfixed = _PyCode_IRFixed(m->code);
    MJPeaCtx *pea_ctx = NULL;
    int status = MJ_PASS_UNCHANGED;
    for (int i = 0; i < 3; i++) {
        int r = mj_pea_run_pass(m, ctx, nfixed, order[i], &pea_ctx);
        if (r == MJ_PASS_BUDGET || m->budget.exhausted) {
            status = MJ_PASS_BUDGET;
            goto done;
        }
        if (r < 0) {
            status = -1;
            goto done;
        }
        if (r > 0) {
            any_sunk = 1;
        }
    }
    status = any_sunk ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
                      : MJ_PASS_UNCHANGED;
done:
    PyMem_RawFree(pea_ctx);
    return status;
}

/* ---- Post-PEA inline lowering for escaping 2/3-tuple alloc & track ---- */

static void
mark_term_live_refs(const MJMethod *m, JitBlockId bid, uint32_t limit,
                    uint8_t *live)
{
    MJTermUseIter it = mj_term_uses(m, bid);
    _PyJitRef tr;
    while (mj_term_use_next(&it, &tr)) {
        if (tr < limit) {
            live[tr] = 1;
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
    JitBlockId bid = jit_block_id((int32_t)bi);
    if (_PyMethodCfg_IsCold(m, bid) ||
        _PyMethodCfg_TermKind(m, bid) != MJ_TERM_CASES) {
        return 0;
    }
    const MJTermCases *tc = _PyMethodCfg_TermCases(m, bid);
    JitInsSpan bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    if (tc->call_op != _PyJIT_OP_obj_AllocTuple ||
        tc->ncases != 2 || tc->call_nargs != 1 ||
        tc->drain_after || tc->payload_slot[0] < 0 ||
        _PyMethodCfg_NumGuards(m, bid) >= MJ_MAX_BLOCK_GUARDS - 8 ||
        bsp.n >= _PyJIT_MAX_INS - 32) {
        return 0;
    }
    _PyJitRef nref = tc->call_args[0];
    if (nref >= bsp.n || bsp.ins[nref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t n = bsp.ins[nref].imm;
    if (n < 1 || n > 4) {
        return 0;
    }
    int32_t ok_bid = _PyMethodCfg_SuccTarget(m, bid, 0).raw;
    int32_t err_bid = _PyMethodCfg_SuccTarget(m, bid, 1).raw;
    int16_t ok_pslot = tc->payload_slot[0];
    int32_t py_word = _PyMethodCfg_PyWord(m, bid);
    uint32_t py_w = py_word >= 0 ? (uint32_t)py_word : 0;

    JitBlockId slow_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, bid);
    JitBlockId init_bid = _PyMethodCfg_AddBlockFrom(m, -1, 0, bid);
    if (!jit_block_is_valid(slow_bid) || !jit_block_is_valid(init_bid)) {
        return -1;
    }
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid.v, py_w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&sbe);
    _PyJitRef s_arg0 = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, n);
    int32_t s_succs[2] = { ok_bid, err_bid };
    int16_t s_pslots[2] = { ok_pslot, -1 };
    _PyMethodCfg_SetCases(m, slow_bid, _PyJIT_OP_obj_AllocTuple,
                          &s_arg0, 1, _PyJIT_NO_REF, 2, 0,
                          s_succs, s_pslots, NULL);

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, (int32_t)bi, py_w, MJ_FRAME_LIVE, NULL);
    bsp = _PyJitIR_Span(_PyMethodCfg_BlockIR(m, bid));
    for (uint32_t k = 0; k < bsp.n; k++) {
        if (bsp.ins[k].op == _PyJIT_OP_core_Thread) {
            be.thread = (_PyJitRef)k;
            break;
        }
    }
    size_t fl_off = offsetof(struct _Py_freelists, tuples) +
                    (size_t)(n - 1) * sizeof(struct _Py_freelist);
    size_t alloc_bytes = (sizeof(PyTupleObject) - sizeof(PyValue)) +
                         (size_t)n * sizeof(PyValue);
#ifdef _Py_NO_GC_HEAD
    int is_gc_pop = 0;
#else
    int is_gc_pop = 1;
#endif
    uint32_t nb_before_pop = _PyMethodCfg_NumBlocks(m);
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, py_w, MJ_FRAME_LIVE, &be, fl_off,
            (int)_Py_MIMALLOC_HEAP_GC, alloc_bytes, is_gc_pop,
            ok_pslot, init_bid.v, slow_bid.v) < 0 ||
        _PyMethodCfg_InheritNewBlocks(m, nb_before_pop, bid) < 0)
    {
        return -1;
    }

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid.v, py_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tup = _PyMethodJit_BeLoadTpl(&ibe, jit_tpl_slot((uint16_t)ok_pslot), _PyJIT_REP_PTR);
    int64_t rc_full = mj_pack_refcnt_full(1, _Py_OBJ_HAVE_GC);
#ifdef _Py_NO_GC_HEAD
    static_assert(offsetof(PyObject, ob_gc_bits) == 5,
                  "post-PEA tuple alloc expects ob_gc_bits at byte 5");
    rc_full |= ((int64_t)_PyGC_BITS_UNCOUNTED << 40);
#endif
    _PyMethodJit_BeInitField(
        &ibe, tup, JIT_FIELD(Object_refcnt_full), -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeInitField(
        &ibe, tup, JIT_FIELD(Object_type), -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyTuple_Type));
    _PyMethodJit_BeInitField(
        &ibe, tup, JIT_FIELD(Tuple_size), -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, n));
    _PyMethodJit_BeStoreAtOff(
        &ibe, tup, (int64_t)offsetof(PyTupleObject, ob_hash),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1));
    _PyMethodCfg_SetJumpTarget(m, init_bid, mj_target_from_raw(ok_bid));
    return m->failed ? -1 : 1;
}

enum {
    MJ_TTRACK_UNCOUNTED = 0,
    MJ_TTRACK_COUNTED_ATOMIC = 1,
    MJ_TTRACK_MUST_TRACK = 2,
    MJ_TTRACK_DYNAMIC = 3,
};

static int
mj_classify_tuple_track_item(JitInsSpan sp, _PyJitRef ref)
{
    const _PyJitIns *ins = &sp.ins[ref];
    if (_PyMethodOpt_InsResultIsUncounted(ins)) {
        return MJ_TTRACK_UNCOUNTED;
    }
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_WORD) {
        PyValueBorrow cv = { (uintptr_t)ins->imm };
        if (!PyValue_RefcountOnObject(cv)) {
            return MJ_TTRACK_UNCOUNTED;
        }
        PyObject *op = _PyValue_AsKnownObjectBorrowPointer(cv);
        return (op->ob_flags & _Py_OBJ_HAVE_GC)
            ? MJ_TTRACK_MUST_TRACK : MJ_TTRACK_COUNTED_ATOMIC;
    }
#endif
    return MJ_TTRACK_DYNAMIC;
}

static inline _PyJitRef
mj_pea_load_word_ob_flags(MJBlockEmit *be, _PyJitRef word_val)
{
    _PyJitRef o = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, word_val);
    return _PyMethodJit_BeLoadFieldCached(
        be, o, JIT_FIELD(Object_ob_flags), _PyJIT_REP_I64, -1);
}

static int
mj_emit_tuple_track_and_count_to(MJMethod *m, MJBlockEmit *be, uint32_t py_w,
                                 uint16_t tv_slot, int32_t cont_bid, _PyJitRef tv)
{
#ifdef _Py_NO_GC_HEAD
    static_assert(sizeof(((struct gc_generation *)0)->count) == 4 &&
                  sizeof(((struct gc_generation *)0)->threshold) == 4,
                  "inline tuple track expects 32-bit gen0 count/threshold");
    JitBlockId cold_track_bid = _PyMethodCfg_AddBlockFrom(
        m, -1, 1, jit_block_id(be->bid));
    if (!jit_block_is_valid(cold_track_bid)) {
        return -1;
    }
    MJBlockEmit ctbe;
    _PyMethodJit_BeInit(&ctbe, m, cold_track_bid.v, py_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ctv = _PyMethodJit_BeLoadTpl(&ctbe, jit_tpl_slot((uint16_t)(tv_slot)), _PyJIT_REP_PTR);
    (void)_PyMethodJit_BeEmitOp(
        &ctbe, _PyJIT_OP_obj_TupleTrack, _PyJIT_REP_NONE, 0, 0, &ctv, 1);
    _PyMethodCfg_SetJump(m, cold_track_bid, jit_block_id(cont_bid));

    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, tstate, JIT_FIELD(Thread_interp), _PyJIT_REP_PTR, -1);
    int64_t cnt_off = (int64_t)offsetof(
        PyInterpreterState, gc.generations[0].count);
    int64_t thr_off = (int64_t)offsetof(
        PyInterpreterState, gc.generations[0].threshold);
    _PyJitRef thr = _PyMethodJit_BeLoadU32At(be, interp, thr_off);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, thr,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)0x80000000u),
                     cold_track_bid.v) < 0) {
        return -1;
    }
    _PyJitRef cnt = _PyMethodJit_BeLoadU32At(be, interp, cnt_off);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, cnt, thr,
                     cold_track_bid.v) < 0) {
        return -1;
    }
    _PyJitRef cnt1 = be_arith_i64(
        be, _PyJIT_OP_arith_Add, cnt,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreU32At(be, interp, cnt_off, cnt1);
#else
    (void)m; (void)py_w;
#endif
    uint32_t nb_before_gc = _PyMethodCfg_NumBlocks(m);
    if (_PyMethodSpecial_EmitGcTrackFreshTo(be, tv, tv_slot, cont_bid) < 0 ||
        _PyMethodCfg_InheritNewBlocks(m, nb_before_gc, jit_block_id(be->bid)) < 0)
    {
        return -1;
    }
    return 0;
}

static int
mj_emit_tuple_track_checks(MJMethod *m, MJBlockEmit *be, uint32_t py_w,
                           uint16_t tv_slot, int32_t cont_bid, _PyJitRef tv,
                           const uint8_t *dyn_idx, const _PyJitRef *dyn_ref,
                           int ndyn, int const_has_counted, int const_must_track)
{
    JitBlockId be_bid = jit_block_id(be->bid);
    JitBlockId cont_id = jit_block_id(cont_bid);
    if (const_must_track) {
        _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)(tv_slot)), tv);
        return mj_emit_tuple_track_and_count_to(m, be, py_w, tv_slot, cont_bid, tv);
    }
    if (ndyn == 0) {
        if (!const_has_counted) {
            _PyJitRef flags_val = _PyMethodJit_BeConst(
                be, _PyJIT_REP_I64,
                (int64_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_NO_COUNTED_REFS));
            _PyJitRef sa[2] = {tv, flags_val};
            (void)_PyMethodJit_BeEmitOp(
                be, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
                (int64_t)offsetof(PyObject, ob_flags), sa, 2);
        }
        _PyMethodCfg_SetJump(m, be_bid, cont_id);
        return m->failed ? -1 : 0;
    }

    JitBlockId track_bid = _PyMethodCfg_AddBlockFrom(m, -1, 1, be_bid);
    if (!jit_block_is_valid(track_bid)) return -1;
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, track_bid.v, py_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef stv_t = _PyMethodJit_BeLoadTpl(&tbe, jit_tpl_slot((uint16_t)(tv_slot)), _PyJIT_REP_PTR);
    if (mj_emit_tuple_track_and_count_to(m, &tbe, py_w, tv_slot, cont_bid, stv_t) < 0) {
        return -1;
    }

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    JitBlockId obj_chk_bid[4];
    for (int d = 0; d < ndyn; d++) {
        obj_chk_bid[d] = _PyMethodCfg_AddBlockFrom(m, -1, 1, be_bid);
        if (!jit_block_is_valid(obj_chk_bid[d])) return -1;
    }

    /* Hot path in `be`: fast-path tuples whose dynamic items are all uncounted
     * (inline int51/float, None/True/False, immortals); on the first counted
     * object item `d`, jump directly to `obj_chk_bid[d]` where item `d` is
     * already known to be a valid non-NULL PyObject*. */
    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)(tv_slot)), tv);
    for (int d = 0; d < ndyn; d++) {
        _PyJitNode un = _PyJitB_val_IsUncounted(dyn_ref[d]);
        _PyJitRef unc = _PyMethodJit_BeEmitOp(
            be, un.ins.op, _PyJIT_REP_BOOL, un.ins.field, un.ins.imm,
            un.args, (int)un.ins.nargs);
        if (_PyMethodJit_BeEmitGuard(be, unc, obj_chk_bid[d].v) < 0) {
            return -1;
        }
    }
    if (!const_has_counted) {
        _PyJitRef flags_val = _PyMethodJit_BeConst(
            be, _PyJIT_REP_I64,
            (int64_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_NO_COUNTED_REFS));
        _PyJitRef sa[2] = {tv, flags_val};
        (void)_PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
            (int64_t)offsetof(PyObject, ob_flags), sa, 2);
    }
    _PyMethodCfg_SetJump(m, be_bid, cont_id);

    /* Per-item counted-object check DAG: inspects each remaining item at most
     * once, leaving atomic objects (str/bytes/heap-int/object) untracked
     * without any C call, and tracking GC objects inline in `track_bid`. */
    for (int d = 0; d < ndyn; d++) {
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, obj_chk_bid[d].v, py_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef ctv = _PyMethodJit_BeLoadTpl(&cbe, jit_tpl_slot((uint16_t)(tv_slot)), _PyJIT_REP_PTR);
        _PyJitRef w_d = _PyMethodJit_BeLoadFieldCached(
            &cbe, ctv, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD,
            (int64_t)dyn_idx[d]);
        _PyJitRef fl_d = mj_pea_load_word_ob_flags(&cbe, w_d);
        _PyJitRef gc_d = be_arith_i64(
            &cbe, _PyJIT_OP_arith_And, fl_d,
            _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)_Py_OBJ_HAVE_GC));
        _PyJitRef czero = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 0);
        if (be_guard_cmp(&cbe, _PyJIT_OP_arith_Eq, gc_d, czero, track_bid.v) < 0) {
            return -1;
        }
        if (d + 1 < ndyn) {
            for (int j = d + 1; j < ndyn; j++) {
                _PyJitRef w_j = _PyMethodJit_BeLoadFieldCached(
                    &cbe, ctv, JIT_FIELD(Tuple_items), _PyJIT_REP_WORD,
                    (int64_t)dyn_idx[j]);
                _PyJitNode un_j = _PyJitB_val_IsUncounted(w_j);
                _PyJitRef unc_j = _PyMethodJit_BeEmitOp(
                    &cbe, un_j.ins.op, _PyJIT_REP_BOOL, un_j.ins.field,
                    un_j.ins.imm, un_j.args, (int)un_j.ins.nargs);
                if (_PyMethodJit_BeEmitGuard(&cbe, unc_j, obj_chk_bid[j].v) < 0) {
                    return -1;
                }
            }
        }
        _PyMethodCfg_SetJump(m, obj_chk_bid[d], cont_id);
    }
#else
    _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)(tv_slot)), tv);
    _PyJitRef bfalse = _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0);
    for (int d = 0; d < ndyn; d++) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, dyn_ref[d]);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, is_obj, bfalse, track_bid.v) < 0) {
            return -1;
        }
    }
    if (!const_has_counted) {
        _PyJitRef flags_val = _PyMethodJit_BeConst(
            be, _PyJIT_REP_I64,
            (int64_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_NO_COUNTED_REFS));
        _PyJitRef sa[2] = {tv, flags_val};
        (void)_PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
            (int64_t)offsetof(PyObject, ob_flags), sa, 2);
    }
    _PyMethodCfg_SetJump(m, be_bid, cont_id);
#endif
    return m->failed ? -1 : 0;
}

static int
lower_post_pea_tuple_track(MJMethod *m, uint32_t bi)
{
    JitBlockId bid = jit_block_id((int32_t)bi);
    if (_PyMethodCfg_IsCold(m, bid) ||
        _PyMethodCfg_NumGuards(m, bid) >= MJ_MAX_BLOCK_GUARDS - 8) return 0;
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t old_nins = sp.n;
    int32_t k_track = -1;
    for (uint32_t k = 0; k < old_nins; k++) {
        if (sp.ins[k].op == _PyJIT_OP_obj_TupleTrack && sp.ins[k].nargs == 1 &&
            sp.ins[k].snap == _PyJIT_NO_SNAP) {
            k_track = (int32_t)k;
            break;
        }
    }
    if (k_track < 0) return 0;
    _PyJitRef tv = _PyJitSpan_Operands(sp, &sp.ins[k_track])[0];
    if (tv >= (uint32_t)k_track) return 0;

    _PyJitRef item_ref[_PyJIT_MAX_ARGS];
    for (int i = 0; i < _PyJIT_MAX_ARGS; i++) {
        item_ref[i] = _PyJIT_NO_REF;
    }
    uint32_t seen_mask = 0;
    for (uint32_t k = 0; k < (uint32_t)k_track; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        assert(ins->nargs <= _PyJIT_MAX_ARGS);
        if (ins->op == _PyJIT_OP_obj_InitField &&
            ins->field == _PyJIT_FIELD_Tuple_items && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            if (a[0] == tv) {
                if (ins->imm < 0 || ins->imm >= 4 ||
                    a[1] >= (uint32_t)k_track ||
                    sp.ins[a[1]].rep != _PyJIT_REP_WORD) {
                    return 0;
                }
                seen_mask |= (1u << (uint32_t)ins->imm);
                item_ref[ins->imm] = a[1];
            }
        }
    }
    int n = (seen_mask == 0x1u) ? 1
          : (seen_mask == 0x3u) ? 2
          : (seen_mask == 0x7u) ? 3
          : (seen_mask == 0xFu) ? 4 : 0;
    if (n == 0 || (uint32_t)k_track + 32 >= _PyJIT_MAX_INS) return 0;

    uint8_t dyn_idx[4];
    _PyJitRef dyn_ref[4];
    int ndyn = 0;
    int const_has_counted = 0;
    int const_must_track = 0;
    for (int k = 0; k < n; k++) {
        int cls = mj_classify_tuple_track_item(sp, item_ref[k]);
        if (cls == MJ_TTRACK_COUNTED_ATOMIC) {
            const_has_counted = 1;
        }
        else if (cls == MJ_TTRACK_MUST_TRACK) {
            const_must_track = 1;
        }
        else if (cls == MJ_TTRACK_DYNAMIC) {
            dyn_idx[ndyn] = (uint8_t)k;
            dyn_ref[ndyn] = item_ref[k];
            ndyn++;
        }
    }

    /* Fast compile-time elision: all items are statically atomic with at least
     * one counted ref (e.g. ("key", int)) — tuple stays untracked and keeps
     * ob_flags = _Py_OBJ_HAVE_GC, so obj.TupleTrack is a pure no-op. */
    if (ndyn == 0 && !const_must_track && const_has_counted) {
        JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
        if (rw == NULL) {
            m->failed = 1;
            return -1;
        }
        _PyJitRw_Erase(rw, (uint32_t)k_track);
        JitChange ch = _PyJitRw_Commit(rw);
        if (ch & JIT_CHANGE_ERROR) {
            m->failed = 1;
            return -1;
        }
        return 1;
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
    if (live == NULL || map == NULL || spill_slot == NULL) return -1;
    memset(live, 0, old_nins);
    for (uint32_t k = (uint32_t)k_track + 1; k < old_nins; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < (uint32_t)k_track) live[a[i]] = 1;
        }
        if (ins->keeper != _PyJIT_NO_REF && ins->keeper < (uint32_t)k_track) {
            live[ins->keeper] = 1;
        }
    }
    mark_term_live_refs(m, bid, (uint32_t)k_track, live);

    uint32_t nspills = 0;
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        spill_slot[r] = -1;
        if (!live[r] || _PyJitOp_IsBlockPrelude(sp.ins[r].op)) continue;
        uint8_t rep = sp.ins[r].rep;
        if (rep == _PyJIT_REP_F64 || rep == _PyJIT_REP_NONE ||
            rep == _PyJIT_REP_ANY) {
            return 0;
        }
        nspills++;
    }
    if (m->plan.max_tpl_slots + nspills + 1 > MJ_EBB_MAX_TPL ||
        (uint32_t)k_track + nspills + 24 >= _PyJIT_MAX_INS) {
        return 0;
    }

    int32_t py_word = _PyMethodCfg_PyWord(m, bid);
    uint32_t py_w = py_word >= 0 ? (uint32_t)py_word : 0;
    JitBlockId cont_bid = _PyMethodCfg_AddBlockFrom(m, py_word, 0, bid);
    if (!jit_block_is_valid(cont_bid)) return -1;

    ir = _PyMethodCfg_BlockIR(m, bid);
    sp = _PyJitIR_Span(ir);
    _PyJitIR *cont_ir = _PyMethodCfg_BlockIRMut(m, cont_bid);
    (void)_PyMethodCfg_MarkNoExtEntry(m, cont_bid);

    uint16_t tv_slot = (uint16_t)(m->plan.max_tpl_slots++);
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (!live[r] || _PyJitOp_IsBlockPrelude(sp.ins[r].op)) continue;
        spill_slot[r] = (int16_t)(m->plan.max_tpl_slots++);
    }

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid.v, py_w, MJ_FRAME_LIVE, NULL);
    for (uint32_t k = 0; k < old_nins; k++) map[k] = _PyJIT_NO_REF;
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (!live[r]) continue;
        const _PyJitIns *ri = &sp.ins[r];
        if (_PyJitOp_IsBlockPrelude(ri->op)) {
            map[r] = _PyJitIR_EmitLike(cont_ir, ir, r, ri, NULL);
            if (map[r] == _PyJIT_NO_REF) { m->failed = 1; return -1; }
        }
        else {
            map[r] = _PyMethodJit_BeLoadTpl(&cbe, jit_tpl_slot((uint16_t)spill_slot[r]), ri->rep);
        }
    }
    for (uint32_t k = (uint32_t)k_track + 1; k < old_nins; k++) {
        _PyJitIns ci = sp.ins[k];
        JitArgBuf na;
        _PyJitSpan_CopyArgs(sp, &sp.ins[k], &na);
        for (int i = 0; i < ci.nargs; i++) {
            if (na.v[i] < old_nins) {
                na.v[i] = map[na.v[i]];
            }
        }
        if (ci.keeper != _PyJIT_NO_REF && ci.keeper < old_nins) {
            ci.keeper = map[ci.keeper];
        }
        if (ci.snap != _PyJIT_NO_SNAP) {
            int ng = _PyMethodCfg_AddGuardTarget(
                m, cont_bid, _PyMethodCfg_GuardTargetEx(m, bid, ci.snap));
            if (ng < 0) return -1;
            ci.snap = (uint16_t)ng;
        }
        _PyJitRef nr = _PyJitIR_EmitLike(cont_ir, ir, k, &ci, ci.nargs ? na.v : NULL);
        if (nr == _PyJIT_NO_REF) { m->failed = 1; return -1; }
        map[k] = nr;
    }
    _PyMethodCfg_CopyTerm(m, cont_bid, bid);
    JitRemap cont_remap = {
        .values = map, .positions = NULL, .old_n = old_nins,
        .new_n = _PyJitIR_NIns(cont_ir),
    };
    _PyMethodCfg_RemapTermRefs(m, cont_bid, &cont_remap);

    _PyMethodCfg_TruncateGuards(m, bid, (uint32_t)k_track);

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, (int32_t)bi, py_w, MJ_FRAME_LIVE, NULL);
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (spill_slot[r] >= 0) {
            _PyMethodJit_BeStoreTpl(&be, jit_tpl_slot((uint16_t)spill_slot[r]), (_PyJitRef)r);
        }
    }
    if (mj_emit_tuple_track_checks(m, &be, py_w, tv_slot, cont_bid.v, tv,
                                   dyn_idx, dyn_ref, ndyn,
                                   const_has_counted, const_must_track) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

int
_PyMethodPass_LowerTuple(MJMethod *m, MJPassCtx *ctx)
{
    const MJCandScan *cs = _PyMethodAn_CandScan(ctx);
    if ((!cs->has_alloc_tuple && !cs->has_tuple_track) ||
        !mj_can_inline_freelist_alloc() || _PyMethodCfg_NumBlocks(m) == 0) {
        return 0;
    }
    int changed = 0;
    uint32_t limit = _PyMethodCfg_NumBlocks(m) * 8 + 128;
    for (uint32_t bi = 0; bi < _PyMethodCfg_NumBlocks(m) && bi < limit; bi++) {
        if (!mj_work(m, 1u)) {
            return MJ_PASS_BUDGET;
        }
        int r1 = lower_post_pea_alloc_tuple(m, bi);
        if (m->budget.exhausted) return MJ_PASS_BUDGET;
        if (r1 < 0) return -1;
        if (r1 > 0) changed = 1;
        int r2;
        while ((r2 = lower_post_pea_tuple_track(m, bi)) > 0) {
            changed = 1;
            if (m->budget.exhausted) return MJ_PASS_BUDGET;
        }
        if (m->budget.exhausted) return MJ_PASS_BUDGET;
        if (r2 < 0) return -1;
    }
    return changed ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
                   : MJ_PASS_UNCHANGED;
}

#endif  /* _PY_JIT_SUPPORTED */
