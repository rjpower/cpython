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

typedef struct {
    uint32_t bid;
    uint16_t guard_idx;
    int32_t exit_tgt;
    uint8_t loc_kind;
    int16_t loc_idx;
    uint8_t close_only;
    uint8_t alias_live;
    uint8_t alias_owned;
    uint8_t alias_kind[MJ_PEA_MAX_ALIASES];
    int16_t alias_idx[MJ_PEA_MAX_ALIASES];
    uint8_t cur_shape;
    uint8_t filled_mask;
    uint8_t norder;
    uint8_t order[MJ_PEA_MAX_ATTRS];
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
    uint32_t ctpl_mask;
    int64_t ctpl_val[MJ_PEA_MAX_CTPL];
    uint8_t alias_live;
    uint8_t alias_owned;
    uint8_t pending_dups;
    uint8_t alias_kind[MJ_PEA_MAX_ALIASES];
    int16_t alias_idx[MJ_PEA_MAX_ALIASES];
    uint8_t shape;
    uint8_t filled;
    uint8_t norder;
    uint8_t order[MJ_PEA_MAX_ATTRS];
} MJPeaBlkState;

typedef struct {
    uint32_t bid;
    uint32_t start_k;
    MJPeaBlkState in;
    MJPeaBlkState out;
    uint8_t retired;
    uint8_t need_clone;
    uint8_t has_close_guard;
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
    const MJBlock *b;
    const _PyJitIR *ir;
    uint8_t *tag;
    uint8_t *is_const;
    int64_t *cval;
    int8_t *word_src;           /* -1=primary, -2=fresh dup, 0..3=alias slot */
    uint16_t *word_gen;         /* alias generation captured when loaded */
    uint8_t *dup_used;          /* 1 once fresh dup/moved ref is consumed */
    int64_t *afb_off;
    uint8_t *has_afb_off;
    _PyJitRef *guard_off_ref;
    int64_t *guard_off_val;
    int32_t *guard_off_gidx;    /* exact shape guard_idx for shape-check binding */
    int record_exits;

    MJPeaBlkState bs;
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
            _PyMethodJit_BeStoreTpl(ibe, (uint16_t)ge->alias_idx[i], oo);
            continue;
        }
        _PyJitRef aw = (ge->alias_owned & (1u << i))
            ? _PyMethodJit_BeDup(ibe, ow) : ow;
        if (ge->alias_kind[i] == MJ_PEA_LOC_FRAME) {
            _PyMethodJit_BeStoreHome(ibe, ge->alias_idx[i], aw);
        }
        else {
            _PyMethodJit_BeStoreTpl(ibe, (uint16_t)ge->alias_idx[i], aw);
        }
    }
    if (ge->loc_kind == MJ_PEA_LOC_FRAME) {
        _PyMethodJit_BeStoreHome(ibe, ge->loc_idx, ow);
    }
    else {
        _PyMethodJit_BeStoreTpl(ibe, (uint16_t)ge->loc_idx, ow);
    }
}

static inline void
mj_pea_patch_exit_edge(MJMethod *m, const MJPeaExit *ge, int32_t new_tgt)
{
    if (ge->guard_idx == MJ_PEA_TERM_EXIT0) {
        m->blocks[ge->bid].succ[0] = new_tgt;
    }
    else if (ge->guard_idx == MJ_PEA_TERM_EXIT) {
        m->blocks[ge->bid].succ[1] = new_tgt;
    }
    else {
        m->blocks[ge->bid].guard_targets[ge->guard_idx] = new_tgt;
    }
}

/* ---- Compact IR Emit & Block Rebuild Helpers ---- */

static inline _PyJitRef
mj_pea_emit_const(_PyJitIR *nir, uint8_t rep, int64_t imm)
{
    _PyJitIns ins = {
        .op = _PyJIT_OP_trace_Const, .rep = rep,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = imm,
    };
    return _PyJitIR_Emit(nir, &ins, NULL);
}

static inline _PyJitRef
mj_pea_emit_tpl_load(_PyJitIR *nir, uint16_t slot)
{
    _PyJitIns ins = {
        .op = _PyJIT_OP_trace_TplLoad, .rep = _PyJIT_REP_WORD,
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
        .op = _PyJIT_OP_trace_TplStore, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)slot,
    };
    _PyJitIR_Emit(nir, &ins, &val);
}

static inline _PyJitRef
mj_pea_emit_close(_PyJitIR *nir, _PyJitRef val, int64_t cimm)
{
    _PyJitIns ins = {
        .op = _PyJIT_OP_own_Close, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = cimm,
    };
    return _PyJitIR_Emit(nir, &ins, &val);
}

static inline _PyJitRef
mj_pea_copy_ins(const _PyJitIR *old_ir, _PyJitIR *nir,
                const _PyJitRef *map, uint32_t old_n, uint32_t k)
{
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
    return _PyJitIR_Emit(nir, &cp, ins->nargs ? na : NULL);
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
mj_pea_finish_rebuild(MJBlock *b, _PyJitIR *old_ir, _PyJitIR *nir,
                      const _PyJitRef *map, uint32_t old_n,
                      int32_t const_branch_succ)
{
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
    if (const_branch_succ >= 0 && b->term == MJ_TERM_BRANCH) {
        b->term = MJ_TERM_JUMP;
        b->succ[0] = const_branch_succ;
        for (int i = 1; i < MJ_MAX_CASES; i++) {
            b->succ[i] = -1;
        }
    }
    return 0;
}

static _PyJitRef
mj_pea_emit_retire_closes(_PyJitIR *nir, int nslots, uint8_t mask,
                          const uint16_t *tpl_slots, int64_t cimm, int clear_tpl)
{
    _PyJitRef zr = clear_tpl ? mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0)
                             : _PyJIT_NO_REF;
    _PyJitRef last = _PyJIT_NO_REF;
    /* Retire elements in reverse index order to match list_dealloc and
     * tuple_dealloc finalizer queueing order. */
    for (int i = nslots - 1; i >= 0; i--) {
        if (!(mask & (1u << i))) {
            continue;
        }
        _PyJitRef ar = mj_pea_emit_tpl_load(nir, tpl_slots[i]);
        if (clear_tpl) {
            mj_pea_emit_tpl_store(nir, tpl_slots[i], zr);
        }
        last = mj_pea_emit_close(nir, ar, cimm);
    }
    return last;
}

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
    if (sb->has_viter_divert) {
        gh->has_viter_divert = 1;
        gh->viter_divert_bid = sb->viter_divert_bid;
        sb->has_viter_divert = 0;
        sb->viter_divert_bid = 0;
    }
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
    uint32_t nb = m->nblocks;
    uint32_t q[128];
    int qh = 0, qt = 0;
    q[qt++] = prod_bid;
    int32_t cand = -1;
    while (qh < qt) {
        uint32_t u = q[qh++];
        if (m->blocks[u].py_word >= 0) {
            if (cand < 0) cand = (int32_t)u;
            else if (cand != (int32_t)u) return -1;
            continue;
        }
        int found_pred = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            const MJBlock *pb = &m->blocks[bi];
            int hits = 0;
            int nsucc = (pb->term == MJ_TERM_CASES)
                ? pb->u.cases.ncases : MJ_MAX_CASES;
            for (int si = 0; si < nsucc && !hits; si++) {
                if (pb->succ[si] == (int32_t)u) hits = 1;
            }
            for (uint16_t g = 0; g < pb->nguards && !hits; g++) {
                if (pb->guard_targets[g] == (int32_t)u) hits = 1;
            }
            if (!hits) continue;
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
    if (cand >= 0 && m->blocks[cand].py_word >= 0 &&
        !m->blocks[cand].is_cold && m->blocks[cand].has_body_gate) {
        return cand;
    }
    return -1;
}

static void
mj_pea_find_gate_and_raise(MJPeaCtx *ctx)
{
    const MJMethod *m = ctx->m;
    const MJDomTree *dt = ctx->dt;
    int32_t gate_host = -1;
    uint32_t raise_word = 0;
    int have_rw = 0;
    if (ctx->err_bid >= 0 && m->blocks[ctx->err_bid].term == MJ_TERM_EXIT_RAISE) {
        raise_word = m->blocks[ctx->err_bid].u.exit_raise.word;
        have_rw = 1;
    }
    int32_t cur = (int32_t)ctx->prod_bid;
    int32_t plh = (dt->loop_hdr != NULL) ? dt->loop_hdr[ctx->prod_bid] : -1;
    while (cur >= 0 && (uint32_t)cur < m->nblocks) {
        const MJBlock *cb = &m->blocks[cur];
        if (!have_rw && cb->py_word >= 0) {
            raise_word = (uint32_t)cb->py_word;
            have_rw = 1;
        }
        int32_t clh = (dt->loop_hdr != NULL) ? dt->loop_hdr[cur] : -1;
        if (gate_host < 0 && clh == plh && cb->py_word >= 0 && !cb->is_cold &&
            (cb->has_body_gate || (uint32_t)cur == ctx->prod_bid)) {
            gate_host = cur;
        }
        if (gate_host >= 0 && have_rw) break;
        int32_t next = dt->idom[cur];
        if (next == cur) break;
        cur = next;
    }
    if (gate_host < 0 && m->blocks[ctx->prod_bid].py_word < 0) {
        gate_host = mj_pea_find_internal_gate_host(m, ctx->prod_bid);
        if (!have_rw && gate_host >= 0 && m->blocks[gate_host].py_word >= 0) {
            raise_word = (uint32_t)m->blocks[gate_host].py_word;
        }
    }
    ctx->gate_host_bid = gate_host;
    ctx->raise_word = raise_word;
}

static int
mj_pea_is_safe_nonframe_raw_store(const _PyJitIR *ir, const _PyJitIns *ins,
                                  const uint8_t *is_const)
{
    if (!_PyJitOp_IsRawMem(ins->op) || !_PyJitOp_IsStore(ins->op) ||
        ins->nargs < 1) {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
    if (base >= ir->nins) {
        return 0;
    }
    if (is_const[base]) {
        return 1;
    }
    const _PyJitIns *bi = &ir->ins[base];
    if ((bi->op == _PyJIT_OP_obj_AddressAt || bi->op == _PyJIT_OP_arith_Add) &&
        bi->nargs >= 1) {
        if (bi->op == _PyJIT_OP_obj_AddressAt &&
            bi->field == _PyJIT_FIELD_Frame_slots) {
            return 0;
        }
        _PyJitRef b0 = _PyJitIR_Operands(ir, bi)[0];
        if (b0 >= ir->nins) {
            return 0;
        }
        if (is_const[b0]) {
            return 1;
        }
        bi = &ir->ins[b0];
    }
    if (bi->op == _PyJIT_OP_val_AsObject || bi->op == _PyJIT_OP_trace_Slot) {
        return 1;
    }
    if (bi->op == _PyJIT_OP_obj_LoadField) {
        switch (bi->field) {
            case _PyJIT_FIELD_Thread_current_frame:
            case _PyJIT_FIELD_Frame_previous:
            case _PyJIT_FIELD_Frame_slots:
                return 0;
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
mj_pea_cold_tgt_exits_ctx(const MJMethod *m, int32_t gt, const MJPeaCtx *ctx,
                          int allow_hot_outside)
{
    if (gt < 0 || (uint32_t)gt >= m->nblocks) return 0;
    if (!m->blocks[gt].is_cold) return 0;
    uint32_t q[24];
    int qh = 0, qt = 0;
    q[qt++] = (uint32_t)gt;
    while (qh < qt) {
        uint32_t u = q[qh++];
        const MJBlock *gb = &m->blocks[u];
        for (uint16_t g = 0; g < gb->nguards; g++) {
            int32_t tgt = gb->guard_targets[g];
            if (tgt < 0 || (uint32_t)tgt >= m->nblocks) return 0;
            if (!m->blocks[tgt].is_cold) {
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
        int nsucc = 0;
        switch (gb->term) {
            case MJ_TERM_EXIT_MISS:
            case MJ_TERM_EXIT_INTERPRET:
            case MJ_TERM_EXIT_RAISE:
            case MJ_TERM_EXIT_DISPATCH:
            case MJ_TERM_EXIT_REDIRECT:
            case MJ_TERM_MATERIALIZE:
                nsucc = 0;
                break;
            case MJ_TERM_JUMP:
            case MJ_TERM_TAKE_ARGS:
            case MJ_TERM_SPEND_ARGS:
                nsucc = 1;
                break;
            case MJ_TERM_BRANCH:
                nsucc = 2;
                break;
            case MJ_TERM_CASES:
                nsucc = gb->u.cases.ncases;
                break;
            default:
                return 0;
        }
        for (int si = 0; si < nsucc; si++) {
            int32_t tgt = gb->succ[si];
            if (tgt < 0 || (uint32_t)tgt >= m->nblocks) return 0;
            if (!m->blocks[tgt].is_cold) {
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
    if (gt < 0 || (uint32_t)gt >= m->nblocks) return -1;
    const MJBlock *gb = &m->blocks[gt];
    if (gb->is_cold && gb->term == MJ_TERM_JUMP && gb->nguards > 0) {
        int32_t miss_bid = gb->guard_targets[0];
        if (miss_bid >= 0 && (uint32_t)miss_bid < m->nblocks &&
            m->blocks[miss_bid].is_cold &&
            (m->blocks[miss_bid].term == MJ_TERM_EXIT_MISS ||
             m->blocks[miss_bid].term == MJ_TERM_EXIT_INTERPRET)) {
            int all_same = 1;
            for (uint16_t g = 1; g < gb->nguards; g++) {
                if (gb->guard_targets[g] != miss_bid) { all_same = 0; break; }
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
    const MJMethod *m = ctx->m;
    uint32_t nb = m->nblocks;
    uint32_t set[MJ_PEA_MAX_BLOCKS];
    int nset = 0;
    for (uint32_t cb = 0; cb < nb; cb++) {
        const MJBlock *cold_b = &m->blocks[cb];
        if (!cold_b->is_cold) continue;
        int nsucc = (cold_b->term == MJ_TERM_CASES)
            ? cold_b->u.cases.ncases : MJ_MAX_CASES;
        for (int si = 0; si < nsucc; si++) {
            if (cold_b->succ[si] == (int32_t)bid) {
                if (nset >= MJ_PEA_MAX_BLOCKS) return 0;
                set[nset++] = cb;
                break;
            }
        }
    }
    for (int idx = 0; idx < nset; idx++) {
        int32_t cur = (int32_t)set[idx];
        if (ctx->dt->is_must_ext[cur]) {
            return 0;
        }
        for (uint32_t w = 0; w < m->nwords; w++) {
            if (m->winfo[w].is_head && m->winfo[w].lowered &&
                m->winfo[w].entry_block == cur &&
                !m->blocks[cur].no_ext_entry) {
                return 0;
            }
        }
        for (int ei = 0; ei < ctx->nexits; ei++) {
            if (ctx->exits[ei].exit_tgt == cur) return 0;
        }
        for (uint32_t ob = 0; ob < nb; ob++) {
            int skip = 0;
            for (int j = 0; j < ctx->nblks && !skip; j++) {
                if (ctx->blks[j].bid == ob) skip = 1;
            }
            for (int j = 0; j < nset && !skip; j++) {
                if (set[j] == ob) skip = 1;
            }
            if (skip) continue;
            const MJBlock *obb = &m->blocks[ob];
            int targets = 0;
            for (uint16_t g = 0; g < obb->nguards && !targets; g++) {
                if (obb->guard_targets[g] == cur) targets = 1;
            }
            int os = (obb->term == MJ_TERM_CASES)
                ? obb->u.cases.ncases : MJ_MAX_CASES;
            for (int si = 0; si < os && !targets; si++) {
                if (obb->succ[si] == cur) targets = 1;
            }
            if (targets) {
                if (!obb->is_cold || nset >= MJ_PEA_MAX_BLOCKS) return 0;
                set[nset++] = ob;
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
        if (cur < 0 || (uint32_t)cur >= m->nblocks) return 0;
        const MJBlock *gb = &m->blocks[cur];
        if (!gb->is_cold || gb->nguards != 0 ||
            (gb->term != MJ_TERM_JUMP && gb->term != MJ_TERM_EXIT_DISPATCH)) {
            return 0;
        }
        const _PyJitIR *gir = gb->ir;
        int saw_retire = 0;
        for (uint32_t k = 0; k < gir->nins; k++) {
            const _PyJitIns *ins = &gir->ins[k];
            if (ins->op == _PyJIT_OP_own_RetireFrame ||
                ins->op == _PyJIT_OP_own_RetireFixed) {
                const _PyJitRef *a = _PyJitIR_Operands(gir, ins);
                if (ins->op == _PyJIT_OP_own_RetireFixed) {
                    if (ins->nargs != 4 || a[1] >= k || a[2] >= k ||
                        gir->ins[a[1]].op != _PyJIT_OP_trace_Frame ||
                        gir->ins[a[2]].op != _PyJIT_OP_trace_Const) {
                        return 0;
                    }
                    int64_t hwm = gir->ins[a[2]].imm;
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
                        gir->ins[a[1]].op != _PyJIT_OP_trace_Frame) {
                        return 0;
                    }
                }
                saw_retire = 1;
                continue;
            }
            if (!saw_retire) {
                if (ins->op == _PyJIT_OP_own_Close) {
                    if (!(ins->imm & _PyJIT_CLOSE_NODRAIN)) {
                        return 0;
                    }
                }
                else {
                    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                    if ((ins->op == _PyJIT_OP_obj_AddressAt &&
                         ins->field == _PyJIT_FIELD_Frame_slots) ||
                        info->reentry >= _PyJIT_REENTRY_FRAME ||
                        info->frame_args ||
                        (info->effects & _PyJIT_EFFECT_runs_python)) {
                        return 0;
                    }
                }
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_load(gir, ins, &sl)) {
                if (bs->loc_kind == MJ_PEA_LOC_FRAME && sl == bs->loc_idx) {
                    return 0;
                }
                for (int i = 0; i < MJ_PEA_MAX_ALIASES; i++) {
                    if ((bs->alias_live & (1u << i)) &&
                        bs->alias_kind[i] == MJ_PEA_LOC_FRAME &&
                        sl == bs->alias_idx[i]) {
                        return 0;
                    }
                }
            }
            if (bs->loc_kind == MJ_PEA_LOC_TPL &&
                ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == bs->loc_idx) {
                return 0;
            }
        }
        if (saw_retire) return 1;
        if (gb->term != MJ_TERM_JUMP) return 0;
        cur = gb->succ[0];
    }
    return 0;
}

static int32_t
mj_pea_emit_close_only_stub(MJMethod *m, int n, uint8_t live_mask,
                            const uint16_t *tpl_slots, int32_t extra_tpl,
                            int32_t orig_tgt)
{
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) return -1;
    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, bid, 0, MJ_FRAME_LIVE, NULL);
    _PyJitRef zero_w = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_WORD, 0);
    for (int i = n - 1; i >= 0; i--) {
        if (!(live_mask & (1u << i))) continue;
        _PyJitRef v = _PyMethodJit_BeLoadTpl(&cbe, tpl_slots[i], _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&cbe, tpl_slots[i], zero_w);
        _PyMethodJit_BeCloseEx(&cbe, v, 1);
    }
    if (extra_tpl >= 0) {
        _PyJitRef ev = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)extra_tpl, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&cbe, (uint16_t)extra_tpl, zero_w);
        _PyMethodJit_BeCloseEx(&cbe, ev, 1);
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
        if (a[i] >= k || !is_const[a[i]]) return 0;
        cv[i] = (uint64_t)cval[a[i]];
    }
    return _PyJitFold_EvalPureOp(ins->op, cv, ins->nargs, out);
}

static int
mj_pea_find_close_next_word(const MJMethod *m, const MJBlock *b, uint32_t k,
                            uint32_t *out_next_w, uint32_t *saved_branch_nw,
                            int record)
{
    uint32_t cw = UINT32_MAX;
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        if (b->close_ips[ci].ins_idx == (uint16_t)k) {
            cw = b->close_ips[ci].py_word;
            break;
        }
    }
    if (cw >= m->nwords) return 0;
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[cw]);
    int32_t stgt = _PyIR_StaticTarget(m->words, cw);
    uint32_t nw = cw + wlen;
    if (stgt >= 0) {
        /* Branching word (e.g. ForIter.Range item vs exhausted arm): resolve
         * the exact post-word resume target from b->succ[0] on the first pass
         * (before cloning clears succ[0]'s py_word) and reuse on rebuild. */
        if (!record && saved_branch_nw != NULL &&
            *saved_branch_nw < m->nwords) {
            nw = *saved_branch_nw;
        }
        else {
            if (b->term != MJ_TERM_JUMP || b->succ[0] < 0 ||
                (uint32_t)b->succ[0] >= m->nblocks) {
                return 0;
            }
            int32_t spw = m->blocks[b->succ[0]].py_word;
            if (spw < 0 ||
                ((uint32_t)spw != cw + wlen && spw != stgt)) {
                return 0;
            }
            for (uint32_t j = k + 1; j < b->ir->nins; j++) {
                const _PyJitIns *ji = &b->ir->ins[j];
                if (ji->op == _PyJIT_OP_own_Close) {
                    int same_w = 0;
                    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
                        if (b->close_ips[ci].ins_idx == (uint16_t)j &&
                            b->close_ips[ci].py_word == cw) {
                            same_w = 1;
                            break;
                        }
                    }
                    if (!same_w) return 0;
                }
                else if (ji->op != _PyJIT_OP_trace_Const) {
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
    if (interp_bid < 0 || drain_bid < 0) return -1;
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
        .op = _PyJIT_OP_trace_Thread, .rep = _PyJIT_REP_PTR,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ts = _PyJitIR_Emit(nir, &ti, NULL);
    _PyJitIns ld = {
        .op = _PyJIT_OP_obj_LoadField, .rep = _PyJIT_REP_I64, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_Thread_eval_breaker,
        .imm = -1,
    };
    _PyJitRef brk = _PyJitIR_Emit(nir, &ld, &ts);
    _PyJitRef mask = mj_pea_emit_const(nir, _PyJIT_REP_I64,
                                       (int64_t)_PY_FINALIZERS_PENDING_BIT);
    _PyJitRef aa[2] = {brk, mask};
    _PyJitIns ai = {
        .op = _PyJIT_OP_arith_And, .rep = _PyJIT_REP_I64, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef bits = _PyJitIR_Emit(nir, &ai, aa);
    _PyJitRef z = mj_pea_emit_const(nir, _PyJIT_REP_I64, 0);
    _PyJitRef ea[2] = {bits, z};
    _PyJitIns ei = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL, .nargs = 2,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef eq = _PyJitIR_Emit(nir, &ei, ea);
    _PyJitIns gi = {
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = snap, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitIR_Emit(nir, &gi, &eq);
    return nir->error ? -1 : 0;
}

static int32_t mj_pea_clone_block(MJMethod *m, uint32_t src_bid);

static int
mj_pea_make_raise_tgt(MJMethod *m, int32_t err_bid, uint32_t raise_word,
                      int32_t *out_tgt)
{
    int32_t raise_tgt = err_bid;
    if (raise_tgt >= 0 && m->blocks[raise_tgt].term == MJ_TERM_MATERIALIZE) {
        const MJMatDesc *orig_md = m->blocks[raise_tgt].u.materialize.desc;
        if (orig_md->flags & MJ_MAT_F_RAISE) {
            *out_tgt = raise_tgt;
            return 0;
        }
        int32_t cloned = mj_pea_clone_block(m, (uint32_t)raise_tgt);
        if (cloned < 0) return -1;
        MJBlock *cb = &m->blocks[cloned];
        cb->is_cold = 1;
        MJMatDesc *oom_md = _PyJitZone_Alloc(&m->zone, sizeof(*oom_md));
        if (oom_md == NULL) { m->failed = 1; return -1; }
        *oom_md = *orig_md;
        oom_md->flags = (uint8_t)((orig_md->flags & ~MJ_MAT_F_MISS) | MJ_MAT_F_RAISE);
        oom_md->raise_entry = 0;
        cb->u.materialize.desc = oom_md;
        *out_tgt = cloned;
        return 0;
    }
    if (raise_tgt < 0 || m->blocks[raise_tgt].term != MJ_TERM_EXIT_RAISE ||
        m->blocks[raise_tgt].ir->nins != 0) {
        raise_tgt = _PyMethodJit_NewBlock(m, -1, 1);
        if (raise_tgt < 0) return -1;
        m->blocks[raise_tgt].term = MJ_TERM_EXIT_RAISE;
        m->blocks[raise_tgt].u.exit_raise.word = raise_word;
        m->blocks[raise_tgt].u.exit_raise.entry = 0;
        m->blocks[raise_tgt].u.exit_raise.use_frame_ip = 0;
    }
    *out_tgt = raise_tgt;
    return 0;
}

static int32_t
mj_pea_clone_block(MJMethod *m, uint32_t src_bid)
{
    int32_t dst_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (dst_bid < 0) return -1;
    const MJBlock *src = &m->blocks[src_bid];
    MJBlock *dst = &m->blocks[dst_bid];
    dst->no_ext_entry = 1;
    dst->term = src->term;
    dst->u = src->u;
    for (int i = 0; i < MJ_MAX_CASES; i++) dst->succ[i] = src->succ[i];
    for (uint16_t g = 0; g < src->nguards; g++) {
        if (_PyMethodJit_AddGuard(m, dst, src->guard_targets[g]) < 0) return -1;
    }
    const _PyJitIR *sir = src->ir;
    _PyJitIR *dir = dst->ir;
    for (uint32_t k = 0; k < sir->nins; k++) {
        const _PyJitIns *ins = &sir->ins[k];
        const _PyJitRef *sa = _PyJitIR_Operands(sir, ins);
        _PyJitIR_Emit(dir, ins, ins->nargs ? sa : NULL);
    }
    if (dir->error || m->failed) return -1;
    if (sir->nframes > 0) {
        _PyJitSnapFrame *nf = _PyJitZone_Alloc(
            &m->zone, (size_t)sir->nframes * sizeof(_PyJitSnapFrame));
        if (nf == NULL) {
            m->failed = 1;
            return -1;
        }
        memcpy(nf, sir->frames, (size_t)sir->nframes * sizeof(_PyJitSnapFrame));
        dir->frames = nf;
        dir->nframes = sir->nframes;
        dir->frames_cap = sir->nframes;
    }
    else {
        dir->frames = NULL;
        dir->nframes = 0;
        dir->frames_cap = 0;
    }
    if (src->nclose_ips > 0) {
        MJCloseIp *cc = _PyJitZone_Alloc(
            &m->zone, (size_t)src->nclose_ips * sizeof(MJCloseIp));
        if (cc == NULL) { m->failed = 1; return -1; }
        memcpy(cc, src->close_ips, (size_t)src->nclose_ips * sizeof(MJCloseIp));
        dst->close_ips = cc;
        dst->close_ips_cap = src->nclose_ips;
        dst->nclose_ips = src->nclose_ips;
    }
    return dst_bid;
}

/* ---- Unified Region Ops (can_enter, add_blk, add_exit, verify, clone) ---- */

typedef struct {
    const MJMethod *m;
    uint32_t nb;
    uint32_t dst_bid;
    int32_t avoid_bid;
    uint8_t *seen;
    uint32_t *q;
    uint32_t *qt;
    int found;
} MJPeaHotReachCtx;

static void
mj_pea_hot_reach_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJPeaHotReachCtx *ctx = (MJPeaHotReachCtx *)vctx;
    if (ctx->found) {
        return;
    }
    int32_t v = edge->target;
    if (v < 0 || (uint32_t)v >= ctx->nb || ctx->m->blocks[v].is_cold ||
        v == ctx->avoid_bid || ctx->seen[v])
    {
        return;
    }
    if ((uint32_t)v == ctx->dst_bid) {
        ctx->found = 1;
        return;
    }
    ctx->seen[v] = 1;
    ctx->q[(*ctx->qt)++] = (uint32_t)v;
}

/* Helper: test if hot CFG (including hot guard edges, ignoring edges through
 * `avoid_bid`) reaches `dst_bid` from `src_bid`.
 * Returns 1 if reachable, 0 if not reachable, -1 on allocation failure so
 * callers fail closed. */
static int
mj_pea_hot_reaches_avoid(const MJMethod *m, uint32_t src_bid, uint32_t dst_bid,
                         int32_t avoid_bid)
{
    uint32_t nb = m->nblocks;
    if (src_bid >= nb || dst_bid >= nb || m->blocks[src_bid].is_cold ||
        (int32_t)src_bid == avoid_bid) {
        return 0;
    }
    if (src_bid == dst_bid) {
        return 1;
    }
    uint8_t seen_s[256];
    uint32_t q_s[256];
    uint8_t *seen = nb <= 256 ? seen_s : _PyJitZone_Alloc(&((MJMethod *)m)->zone, nb);
    uint32_t *q = nb <= 256 ? q_s
        : _PyJitZone_Alloc(&((MJMethod *)m)->zone, (size_t)nb * sizeof(uint32_t));
    if (seen == NULL || q == NULL) {
        return -1;
    }
    memset(seen, 0, nb);
    uint32_t qh = 0, qt = 0;
    seen[src_bid] = 1;
    q[qt++] = src_bid;
    MJPeaHotReachCtx rctx = {
        .m = m,
        .nb = nb,
        .dst_bid = dst_bid,
        .avoid_bid = avoid_bid,
        .seen = seen,
        .q = q,
        .qt = &qt,
        .found = 0,
    };
    while (qh < qt) {
        uint32_t u = q[qh++];
        const MJBlock *ub = &m->blocks[u];
        _PyMethodOpt_BlockForEachEdge(ub, mj_pea_hot_reach_edge_cb, &rctx);
        if (rctx.found) {
            return 1;
        }
    }
    return 0;
}

static int mj_pea_block_may_reenter_ex(const MJBlock *b, int ignore_close);
static int mj_pea_is_cloned_blk(const MJPeaCtx *ctx, uint32_t bid);

/* Check that every hot predecessor path to `bid` stays inside `host_bid`
 * (backward BFS stops at `host_bid` without hitting function entry or any
 * external-entry block other than `bid` itself). */
static int
mj_pea_loop_exit_host_ok(const MJPeaCtx *ctx, uint32_t bid, uint32_t host_bid)
{
    const MJMethod *m = ctx->m;
    uint32_t nb = m->nblocks;
    if (!m->blocks[host_bid].has_body_gate || m->blocks[host_bid].py_word < 0) {
        return 0;
    }
    uint32_t q[64];
    int qh = 0, qt = 0;
    for (uint32_t pi = ctx->dt->pred_off[bid];
         pi < ctx->dt->pred_off[bid + 1]; pi++) {
        uint32_t p = ctx->dt->pred_edges[pi];
        if (p >= nb || m->blocks[p].is_cold || p == host_bid) continue;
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
        const MJBlock *ub = &m->blocks[u];
        if (ub->is_cold || u == 0 ||
            (ub->py_word >= 0 && !ub->no_ext_entry) ||
            ctx->dt->is_cold_rejoin[u] ||
            mj_pea_block_may_reenter_ex(
                ub, mj_pea_is_cloned_blk(ctx, u))) {
            return 0;
        }
        int had_pred = 0;
        for (uint32_t pi = ctx->dt->pred_off[u];
             pi < ctx->dt->pred_off[u + 1]; pi++) {
            uint32_t p = ctx->dt->pred_edges[pi];
            if (p >= nb || m->blocks[p].is_cold) continue;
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
mj_pea_is_guaranteed_present_call_arg(const _PyJitIR *ir, uint32_t g_k,
                                      int nfixed)
{
    if (g_k >= ir->nins) {
        return 0;
    }
    const _PyJitIns *gins = &ir->ins[g_k];
    if (gins->op != _PyJIT_OP_trace_Guard || gins->nargs != 1) {
        return 0;
    }
    _PyJitRef cond = _PyJitIR_Operands(ir, gins)[0];
    if (cond >= g_k || ir->ins[cond].op != _PyJIT_OP_val_Present ||
        ir->ins[cond].nargs != 1) {
        return 0;
    }
    _PyJitRef v = _PyJitIR_Operands(ir, &ir->ins[cond])[0];
    while (v < g_k && ir->ins[v].op == _PyJIT_OP_own_Dup &&
           ir->ins[v].nargs >= 1) {
        v = _PyJitIR_Operands(ir, &ir->ins[v])[0];
    }
    int sl = -1;
    if (v >= g_k || !mj_is_cur_frame_slot_load(ir, &ir->ins[v], &sl) ||
        sl < nfixed) {
        return 0;
    }
    uint32_t lim = ((uint32_t)v + 4u < g_k) ? ((uint32_t)v + 4u) : g_k;
    for (uint32_t u = (uint32_t)v + 1u; u < lim; u++) {
        int sl2 = -1;
        const _PyJitIns *uins = &ir->ins[u];
        if (uins->op == _PyJIT_OP_obj_InitField &&
            mj_is_cur_frame_slot_store(ir, uins, &sl2) && sl2 == sl &&
            uins->nargs >= 2) {
            _PyJitRef sv = _PyJitIR_Operands(ir, uins)[1];
            if (sv < u && ir->ins[sv].op == _PyJIT_OP_trace_Const &&
                ir->ins[sv].imm == 0) {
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
    const MJBlock *b = &ctx->m->blocks[ctx->init_bid];
    const _PyJitIR *ir = b->ir;
    uint32_t ow_k = (uint32_t)ib->init_overwrite_k;
    if (ow_k >= ir->nins) {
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
            if (ir->ins[k].snap == g &&
                !mj_pea_is_guaranteed_present_call_arg(ir, k, ctx->nfixed)) {
                return 0;
            }
        }
    }
    int32_t old_load_k = -1;
    for (uint32_t k = 0; k < ow_k; k++) {
        const _PyJitIns *ins = &ir->ins[k];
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
            (ins->imm & _PyJIT_CLOSE_NODRAIN) == 0) {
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
        for (uint32_t k = (uint32_t)old_load_k + 1; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            int uses = (ins->keeper == (_PyJitRef)old_load_k);
            for (int j = 0; j < ins->nargs && !uses; j++) {
                if (a[j] == (_PyJitRef)old_load_k) uses = 1;
            }
            if (uses && (k <= ow_k || ins->op != _PyJIT_OP_own_Close)) {
                return 0;
            }
        }
        if (mj_ref_used_by_term(b, (_PyJitRef)old_load_k)) {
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
    const MJBlock *b = &ctx->m->blocks[bid];
    if (b->is_cold && (!allow_cold || b->has_body_gate)) {
        return 0;
    }
    int is_loop_hdr_clone = (ctx->kind == MJ_PEA_KIND_INST &&
                             ctx->loop_hdr_bid >= 0 &&
                             bid == ctx->loop_hdr_bid &&
                             ctx->entered_loop_hdr &&
                             !b->is_cold && !b->has_viter_divert);
    if (!is_loop_hdr_clone &&
        ctx->dt->loop_id_of_hdr != NULL && ctx->dt->loop_id_of_hdr[bid] >= 0) {
        return 0;
    }
    if (!is_loop_hdr_clone &&
        b->has_body_gate && (b->py_word < 0 || ctx->gate_host_bid < 0)) {
        return 0;
    }
    if (!is_loop_hdr_clone && !is_loop_prod_retire &&
        !b->is_cold && !parent_cloned &&
        mj_dom_dominates(ctx->dt, ctx->init_bid, (uint32_t)bid) &&
        !(b->py_word >= 0 && !b->no_ext_entry && ctx->dt->is_must_ext[bid]) &&
        !(ctx->dt->is_cold_rejoin[bid] &&
          !mj_pea_cold_rejoin_is_dead(ctx, (uint32_t)bid))) {
        return 1;
    }
    /* Never clone a block carrying a body gate unless it has a valid py_word
     * and gate_host_bid (or it is the enclosing loop header whose original
     * copy keeps its gate); mj_pea_verify_region further validates hosts. */
    if (!is_loop_hdr_clone &&
        b->has_body_gate && (b->py_word < 0 || ctx->gate_host_bid < 0)) {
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
    if (ctx->nclones < MJ_PEA_MAX_CLONES &&
        b->ir->nins <= max_clone &&
        ctx->clone_insns + b->ir->nins <= MJ_PEA_MAX_CLONE_INSNS) {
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
            uint32_t old_ctpl = e->ctpl_mask;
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
                e->cslot_mask != old_cslot || e->ctpl_mask != old_ctpl)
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
    for (int i = 0; i < MJ_PEA_MAX_ELEMS; i++) {
        rb->elem_k[i] = -1;
        rb->elem_dup_k[i] = -1;
    }
    if (need_clone) {
        ctx->nclones++;
        ctx->clone_insns += ctx->m->blocks[bid].ir->nins;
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
mj_pea_follow_succs(MJPeaCtx *ctx, MJPeaBlk *rb, const MJBlock *b,
                    uint32_t nins, const uint8_t *is_const,
                    const int64_t *cval, const MJPeaBlkState *out_st)
{
    /* Pending own.Dup SSA temps cannot cross CFG edges in MJPeaBlkState. */
    if (out_st->pending_dups != 0) {
        return 0;
    }
    MJPeaBlkState succ_st = *out_st;
    int32_t targets[2];
    int ntargets = 0;
    int allow_clone = 1;
    if (b->term == MJ_TERM_JUMP) {
        /* Loop backedges require a clean FRAME instance overwritten at init. */
        if (ctx->kind == MJ_PEA_KIND_INST && ctx->loop_hdr_bid >= 0 &&
            b->succ[0] == ctx->loop_hdr_bid) {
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
        targets[0] = b->succ[0];
        ntargets = 1;
    }
    else if (b->term == MJ_TERM_JUMP_WARM) {
        /* Lower JUMP_WARM on inst loop backedges to an eval-breaker guard. */
        if (ctx->kind != MJ_PEA_KIND_INST || ctx->loop_hdr_bid < 0 ||
            b->succ[0] != ctx->loop_hdr_bid ||
            out_st->loc_kind != MJ_PEA_LOC_FRAME ||
            out_st->loc_idx < 0 || out_st->loc_idx >= ctx->nfixed ||
            out_st->alias_live != 0 || out_st->cleared || out_st->departed ||
            b->ir->nins + 8 >= _PyJIT_MAX_INS ||
            b->nguards + 1 >= MJ_MAX_BLOCK_GUARDS ||
            (ctx->loop_local_slot >= 0 &&
             ctx->loop_local_slot != out_st->loc_idx) ||
            !mj_pea_inst_init_overwrites_cleanly(ctx, out_st->loc_idx)) {
            return 0;
        }
        ctx->loop_local_slot = out_st->loc_idx;
        ctx->entered_loop_hdr = 1;
        rb->is_jump_warm_backedge = 1;
        rb->jw_orig_succ = b->succ[0];
        rb->jw_word = b->u.jump_warm.word;
        rb->jw_target = b->u.jump_warm.target;
        rb->jw_site = b->u.jump_warm.site_idx;
        targets[0] = b->succ[0];
        ntargets = 1;
    }
    else if (b->term == MJ_TERM_BRANCH) {
        _PyJitRef cond = b->u.branch.cond;
        if (cond < nins && is_const[cond]) {
            targets[0] = cval[cond] ? b->succ[0] : b->succ[1];
            rb->const_branch_succ = targets[0];
            ntargets = 1;
        }
        else {
            int s0_cold = (b->succ[0] >= 0 && (uint32_t)b->succ[0] < ctx->m->nblocks &&
                           ctx->m->blocks[b->succ[0]].is_cold);
            int s1_cold = (b->succ[1] >= 0 && (uint32_t)b->succ[1] < ctx->m->nblocks &&
                           ctx->m->blocks[b->succ[1]].is_cold);
            if (s0_cold != s1_cold) {
                int cold_i = s0_cold ? 0 : 1;
                int hot_i = 1 - cold_i;
                const MJBlock *cb = &ctx->m->blocks[b->succ[cold_i]];
                if (b->is_cold &&
                    (cb->term == MJ_TERM_BRANCH || cb->term == MJ_TERM_JUMP)) {
                    /* Cold-internal diamond: keep both arms without cloning. */
                    targets[0] = b->succ[0];
                    targets[1] = b->succ[1];
                    ntargets = 2;
                    allow_clone = 0;
                }
                else {
                    /* Hot->cold split: materialize out_st on cold exit edge. */
                    if (out_st->departed || out_st->cleared) {
                        return 0;
                    }
                    int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(ctx->m, b->succ[cold_i]);
                    uint16_t gidx = s0_cold ? MJ_PEA_TERM_EXIT0 : MJ_PEA_TERM_EXIT;
                    if (ext_tgt < 0 ||
                        !mj_pea_record_exit_state(ctx, rb->bid, out_st, gidx, ext_tgt, 0)) {
                        return 0;
                    }
                    if (ctx->kind == MJ_PEA_KIND_TUPLE) {
                        rb->elem_guard_after |= (uint8_t)((1u << ctx->n) - 1u);
                    }
                    targets[0] = b->succ[hot_i];
                    ntargets = 1;
                }
            }
            else {
                /* Dual-hot/cold split: disallow tail cloning across arms. */
                targets[0] = b->succ[0];
                targets[1] = b->succ[1];
                ntargets = 2;
                allow_clone = 0;
            }
        }
    }
    else if (b->term == MJ_TERM_ALLOC_INIT) {
        /* Materialize out_st on succ[1]; invalidate result_slot ctpl for succ[0]. */
        if (out_st->departed || out_st->cleared || out_st->pending_dups != 0) {
            return 0;
        }
        int16_t rsl = b->u.alloc_init.result_slot;
        if ((out_st->loc_kind == MJ_PEA_LOC_TPL && out_st->loc_idx == rsl) ||
            mj_pea_find_any_tpl_alias(out_st, rsl) >= 0) {
            return 0;
        }
        int32_t ext_tgt = (ctx->kind == MJ_PEA_KIND_TUPLE)
            ? (mj_pea_cold_tgt_exits(ctx->m, b->succ[1]) ? b->succ[1] : -1)
            : mj_pea_resolve_cold_exit_tgt(ctx->m, b->succ[1]);
        if (ext_tgt < 0 ||
            !mj_pea_record_exit_state(ctx, rb->bid, out_st,
                                      MJ_PEA_TERM_EXIT, ext_tgt, 0)) {
            return 0;
        }
        if (ctx->kind == MJ_PEA_KIND_TUPLE) {
            rb->elem_guard_after |= (uint8_t)((1u << ctx->n) - 1u);
        }
        mj_pea_mark_tpl_written(ctx, &succ_st, rsl);
        targets[0] = b->succ[0];
        ntargets = 1;
        allow_clone = 0;
    }
    else if (b->term == MJ_TERM_CASES &&
             b->u.cases.call_op == _PyJIT_OP_fb_Tick &&
             b->u.cases.ncases == 2) {
        if (out_st->departed || out_st->cleared || out_st->pending_dups != 0) {
            return 0;
        }
        int32_t ext_tgt = (ctx->kind == MJ_PEA_KIND_TUPLE)
            ? (mj_pea_cold_tgt_exits(ctx->m, b->succ[1]) ? b->succ[1] : -1)
            : mj_pea_resolve_cold_exit_tgt(ctx->m, b->succ[1]);
        if (ext_tgt < 0 ||
            !mj_pea_record_exit_state(ctx, rb->bid, out_st,
                                      MJ_PEA_TERM_EXIT, ext_tgt, 0)) {
            return 0;
        }
        if (ctx->kind == MJ_PEA_KIND_TUPLE) {
            rb->elem_guard_after |= (uint8_t)((1u << ctx->n) - 1u);
        }
        targets[0] = b->succ[0];
        ntargets = 1;
        allow_clone = 0;
    }
    else if (b->term == MJ_TERM_CASES &&
             b->u.cases.call_op == _PyJIT_OP_obj_DictFirstProbe &&
             b->u.cases.ncases == 2 && !b->u.cases.drain_after) {
        if (out_st->departed || out_st->cleared || out_st->pending_dups != 0) {
            return 0;
        }
        int16_t psl = b->u.cases.payload_slot[0];
        if (psl >= 0 &&
            ((out_st->loc_kind == MJ_PEA_LOC_TPL && out_st->loc_idx == psl) ||
             mj_pea_find_any_tpl_alias(out_st, psl) >= 0)) {
            return 0;
        }
        if (b->succ[1] >= 0 && (uint32_t)b->succ[1] < ctx->m->nblocks &&
            !ctx->m->blocks[b->succ[1]].is_cold) {
            /* Hot miss path: keep both arms in-region without cloning. */
            targets[0] = b->succ[0];
            targets[1] = b->succ[1];
            ntargets = 2;
            allow_clone = 0;
        }
        else {
            int32_t ext_tgt = (ctx->kind == MJ_PEA_KIND_TUPLE)
                ? (mj_pea_cold_tgt_exits(ctx->m, b->succ[1]) ? b->succ[1] : -1)
                : mj_pea_resolve_cold_exit_tgt(ctx->m, b->succ[1]);
            if (ext_tgt < 0 ||
                !mj_pea_record_exit_state(ctx, rb->bid, out_st,
                                          MJ_PEA_TERM_EXIT, ext_tgt, 0)) {
                return 0;
            }
            if (ctx->kind == MJ_PEA_KIND_TUPLE) {
                rb->elem_guard_after |= (uint8_t)((1u << ctx->n) - 1u);
            }
            mj_pea_mark_tpl_written(ctx, &succ_st, psl);
            targets[0] = b->succ[0];
            ntargets = 1;
            allow_clone = 0;
        }
    }
    else if (b->term == MJ_TERM_CASES &&
             b->u.cases.ncases == 2 && !b->u.cases.drain_after &&
             (b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple ||
              b->u.cases.call_op == _PyJIT_OP_obj_BuildList ||
              b->u.cases.call_op == _PyJIT_OP_obj_CellGet ||
              b->u.cases.call_op == _PyJIT_OP_obj_MakeCell ||
              b->u.cases.call_op == _PyJIT_OP_obj_BuildMap)) {
        /* Non-draining CASES: ensure slots don't alias obj; materialize succ[1]. */
        if (out_st->departed || out_st->cleared || out_st->pending_dups != 0) {
            return 0;
        }
        int16_t psl = b->u.cases.payload_slot[0];
        int16_t ssl = b->u.cases.second_slot[0];
        if ((psl >= 0 &&
             ((out_st->loc_kind == MJ_PEA_LOC_TPL && out_st->loc_idx == psl) ||
              mj_pea_find_any_tpl_alias(out_st, psl) >= 0)) ||
            (ssl >= 0 &&
             ((out_st->loc_kind == MJ_PEA_LOC_TPL && out_st->loc_idx == ssl) ||
              mj_pea_find_any_tpl_alias(out_st, ssl) >= 0))) {
            return 0;
        }
        int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(ctx->m, b->succ[1]);
        if (ext_tgt < 0 ||
            !mj_pea_record_exit_state(ctx, rb->bid, out_st,
                                      MJ_PEA_TERM_EXIT, ext_tgt, 0)) {
            return 0;
        }
        if (ctx->kind == MJ_PEA_KIND_TUPLE) {
            rb->elem_guard_after |= (uint8_t)((1u << ctx->n) - 1u);
        }
        mj_pea_mark_tpl_written(ctx, &succ_st, psl);
        mj_pea_mark_tpl_written(ctx, &succ_st, ssl);
        targets[0] = b->succ[0];
        ntargets = 1;
        allow_clone = 0;
    }
    else {
        return 0;
    }
    /* Cold entry requires folded const branch or cold pred; obey allow_clone. */
    int allow_cold = (rb->const_branch_succ >= 0 || b->is_cold);
    for (int si = 0; si < ntargets; si++) {
        int need_clone = 0;
        if (!mj_pea_can_enter(ctx, targets[si], rb->need_clone,
                              allow_cold, &need_clone)) {
            return 0;
        }
        if (!allow_clone && !rb->need_clone && need_clone) {
            return 0;
        }
        if (!mj_pea_add_blk(ctx, (uint32_t)targets[si], 0, &succ_st, need_clone)) {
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
mj_pea_classify_guard_usage(const MJBlock *pb, const MJPeaBlk *rb, uint16_t g)
{
    const _PyJitIR *ir = pb->ir;
    uint32_t start_k = rb->start_k;
    uint32_t live_end = mj_pea_blk_live_end(rb, ir->nins);
    int used_in_guard = 0;
    int used_other = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->snap != g) {
            continue;
        }
        if (ins->op == _PyJIT_OP_trace_Guard && k >= start_k && k < live_end) {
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
mj_pea_block_may_reenter_ex(const MJBlock *b, int ignore_close)
{
    if (b->term == MJ_TERM_CASES) {
        const _PyJitOpInfo *cinfo = &_PyJit_Ops[b->u.cases.call_op];
        if (b->u.cases.drain_after ||
            (cinfo->effects & (_PyJIT_EFFECT_runs_python |
                               _PyJIT_EFFECT_polls |
                               _PyJIT_EFFECT_switches_frame)) != 0) {
            return 1;
        }
    }
    else if (b->term != MJ_TERM_JUMP && b->term != MJ_TERM_BRANCH) {
        return 1;
    }
    const _PyJitIR *ir = b->ir;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if ((info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame)) != 0) {
            return 1;
        }
        if (!ignore_close && ins->op == _PyJIT_OP_own_Close &&
            (ins->imm & _PyJIT_CLOSE_NODRAIN) == 0) {
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_block_may_reenter(const MJBlock *b)
{
    return mj_pea_block_may_reenter_ex(b, 0);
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
    uint32_t nb = m->nblocks;
    if (m->blocks[bid].py_word < 0) {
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
            if (p >= nb || m->blocks[p].is_cold) continue;
            int found = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                if (ctx->blks[j].bid == p) { found = 1; break; }
            }
            if (found) continue;
            if (m->blocks[p].py_word < 0 &&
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
        const MJBlock *cb = &m->blocks[cur];
        int32_t clh = (ctx->dt->loop_hdr != NULL) ? ctx->dt->loop_hdr[cur] : -1;
        if (clh != blh &&
            !(ctx->entered_loop_hdr && cur == ctx->loop_hdr_bid)) {
            break;
        }
        if (!cb->is_cold && cb->has_body_gate && cb->py_word >= 0 &&
            (!mj_pea_is_cloned_blk(ctx, (uint32_t)cur) ||
             (ctx->entered_loop_hdr && cur == ctx->loop_hdr_bid)) &&
            !mj_pea_block_may_reenter(cb))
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
        if (p >= nb || m->blocks[p].is_cold || p == (uint32_t)host) continue;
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
        const MJBlock *ub = &m->blocks[u];
        if (ub->is_cold ||
            !mj_dom_dominates(ctx->dt, (uint32_t)host, u) ||
            (ctx->dt->loop_hdr != NULL && ctx->dt->loop_hdr[u] != blh) ||
            ctx->dt->is_cold_rejoin[u] ||
            mj_pea_block_may_reenter_ex(
                ub, ctx->entered_loop_hdr && mj_pea_is_cloned_blk(ctx, u))) {
            return -1;
        }
        for (uint32_t pi = ctx->dt->pred_off[u];
             pi < ctx->dt->pred_off[u + 1]; pi++) {
            uint32_t p = ctx->dt->pred_edges[pi];
            if (p >= nb || m->blocks[p].is_cold || p == (uint32_t)host) continue;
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
mj_pea_spill_prop_term_edges(MJPeaSpillCtx *sc, const MJBlock *bb,
                             uint64_t cur, int32_t const_branch_succ)
{
    if (cur == 0) {
        return;
    }
    if (bb->term == MJ_TERM_BRANCH && const_branch_succ >= 0) {
        mj_pea_spill_prop(sc, const_branch_succ, cur);
    }
    else if (bb->term == MJ_TERM_CASES) {
        for (int ci = 0; ci < bb->u.cases.ncases; ci++) {
            uint64_t ecur = cur;
            int16_t ps = bb->u.cases.payload_slot[ci];
            int16_t ss = bb->u.cases.second_slot[ci];
            if (ps >= 0 && ps < 64) {
                ecur &= ~(1ULL << ps);
            }
            if (ss >= 0 && ss < 64) {
                ecur &= ~(1ULL << ss);
            }
            mj_pea_spill_prop(sc, bb->succ[ci], ecur);
        }
    }
    else if (bb->term == MJ_TERM_ALLOC_INIT) {
        uint64_t ecur0 = cur;
        int16_t rs = bb->u.alloc_init.result_slot;
        if (rs >= 0 && rs < 64) {
            ecur0 &= ~(1ULL << rs);
        }
        mj_pea_spill_prop(sc, bb->succ[0], ecur0);
        mj_pea_spill_prop(sc, bb->succ[1], cur);
    }
    else {
        int nsucc = _PyMethodOpt_BlockTermNSucc(bb);
        for (int si = 0; si < nsucc; si++) {
            mj_pea_spill_prop(sc, bb->succ[si], cur);
        }
    }
    int32_t aux[MJ_AUX_COUNT];
    (void)_PyMethodOpt_BlockAuxEdges(bb, aux);
    mj_pea_spill_prop(sc, aux[MJ_AUX_FAST_T2], cur);
    if (aux[MJ_AUX_RET1] >= 0) {
        uint64_t r1 = cur;
        if (bb->u.dispatch.ret_tpl0 >= 0 && bb->u.dispatch.ret_tpl0 < 64) {
            r1 &= ~(1ULL << bb->u.dispatch.ret_tpl0);
        }
        mj_pea_spill_prop(sc, aux[MJ_AUX_RET1], r1);
    }
    if (aux[MJ_AUX_RET2] >= 0 || aux[MJ_AUX_TAIL_T2] >= 0) {
        uint64_t r2 = cur;
        if (bb->u.dispatch.ret_tpl0 >= 0 && bb->u.dispatch.ret_tpl0 < 64) {
            r2 &= ~(1ULL << bb->u.dispatch.ret_tpl0);
        }
        if (bb->u.dispatch.ret_tpl1 >= 0 && bb->u.dispatch.ret_tpl1 < 64) {
            r2 &= ~(1ULL << bb->u.dispatch.ret_tpl1);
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
    uint32_t nb = m->nblocks;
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
        mj_pea_spill_prop_term_edges(&sc, &m->blocks[rb->bid],
                                     rb->dead_spill_tpls,
                                     rb->const_branch_succ);
    }
    while (sc.qcount > 0) {
        uint32_t bi = wq[sc.wqh];
        sc.wqh = (sc.wqh + 1u == nb) ? 0u : sc.wqh + 1u;
        sc.qcount--;
        in_q[bi] = 0;

        const MJBlock *bb = &m->blocks[bi];
        const _PyJitIR *bir = bb->ir;
        uint64_t cur = spill_in[bi];
        for (uint32_t k = 0; k < bir->nins && cur != 0; k++) {
            const _PyJitIns *ins = &bir->ins[k];
            if (ins->snap != _PyJIT_NO_SNAP) {
                mj_pea_spill_prop(&sc, bb->guard_targets[ins->snap], cur);
            }
            if (ins->op == _PyJIT_OP_trace_TplLoad &&
                ins->imm >= 0 && ins->imm < 64 &&
                (cur & (1ULL << ins->imm))) {
                return 0;
            }
            if (ins->op == _PyJIT_OP_trace_TplStore &&
                ins->imm >= 0 && ins->imm < 64) {
                cur &= ~(1ULL << ins->imm);
            }
        }
        if (cur == 0) {
            continue;
        }
        if ((bb->has_fast_ret >= 1 && bb->fast_ret_slot0 >= 0 &&
             bb->fast_ret_slot0 < 64 && (cur & (1ULL << bb->fast_ret_slot0))) ||
            (bb->has_fast_ret >= 2 && bb->fast_ret_slot1 >= 0 &&
             bb->fast_ret_slot1 < 64 && (cur & (1ULL << bb->fast_ret_slot1)))) {
            return 0;
        }
        if (bb->term == MJ_TERM_MATERIALIZE &&
            bb->u.materialize.desc != NULL) {
            const MJMatDesc *md = bb->u.materialize.desc;
            for (uint16_t ti = 0; ti < md->tpl_count; ti++) {
                int s = (int)md->tpl_base + (int)ti;
                if (s >= 0 && s < 64 && (cur & (1ULL << s))) {
                    return 0;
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
        mj_pea_spill_prop_term_edges(&sc, bb, cur, cbs);
    }
    return 1;
}

static int
mj_pea_verify_region(MJPeaCtx *ctx)
{
    const MJMethod *m = ctx->m;
    uint32_t nb = m->nblocks;
    if (ctx->nclones > 0) {
        for (int j = 0; j < ctx->nblks; j++) {
            const MJPeaBlk *rb = &ctx->blks[j];
            const MJBlock *pb = &m->blocks[rb->bid];
            for (int i = 0; i < ctx->nblks; i++) {
                if (!ctx->blks[i].need_clone) continue;
                int32_t target_bid = (int32_t)ctx->blks[i].bid;
                for (uint16_t g = 0; g < pb->nguards; g++) {
                    if (pb->guard_targets[g] != target_bid) continue;
                    if (mj_pea_classify_guard_usage(pb, rb, g) < 0) {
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
            const MJBlock *rblk = &m->blocks[ctx->blks[i].bid];
            if (ctx->blks[i].is_jump_warm_backedge) {
                njw++;
                continue;
            }
            if (ctx->blks[i].is_loop_retire) {
                /* prod_bid is MJ_TERM_ALLOC_INIT before rewrite; check IR only. */
                const _PyJitIR *pir = rblk->ir;
                for (uint32_t k = 0; k < pir->nins; k++) {
                    const _PyJitIns *ins = &pir->ins[k];
                    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                    if ((info->effects & (_PyJIT_EFFECT_runs_python |
                                          _PyJIT_EFFECT_polls |
                                          _PyJIT_EFFECT_switches_frame)) != 0 ||
                        (ins->op == _PyJIT_OP_own_Close &&
                         (ins->imm & _PyJIT_CLOSE_NODRAIN) == 0)) {
                        return 0;
                    }
                }
                continue;
            }
            if (mj_pea_block_may_reenter_ex(rblk, 1)) {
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
            if (!m->blocks[bid].has_body_gate) continue;
            if (ctx->entered_loop_hdr) {
                int reach = ((int32_t)bid == ctx->loop_hdr_bid ||
                             bid == ctx->prod_bid)
                    ? 0
                    : mj_pea_hot_reaches_avoid(m, (uint32_t)ctx->loop_hdr_bid,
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
            uint32_t p = ctx->dt->pred_edges[pi];
            if (m->blocks[p].is_cold && ctx->dt->is_cold_rejoin[bid]) continue;
            int found = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                if (ctx->blks[j].bid == p) { found = 1; break; }
            }
            if (!found) return 0;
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
            if (!ctx->blks[i].need_clone || !m->blocks[bid].has_body_gate) {
                continue;
            }
            int32_t cur_host = ctx->blks[i].clone_gate_host;
            if (cur_host >= 0 &&
                !mj_dom_dominates(ctx->dt, (uint32_t)cur_host, bid))
            {
                /* Force idom-based host lookup by temporarily checking idom. */
                MJPeaCtx tmp = *ctx;
                tmp.gate_host_bid = -1;
                int32_t idom_host = mj_pea_find_clone_gate_host(&tmp, bid);
                if (idom_host < 0) {
                    return 0;
                }
                ctx->blks[i].clone_gate_host = idom_host;
            }
        }
    }
    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaExit *ge = &ctx->exits[ei];
        if (ge->close_only || ge->exit_tgt < 0) continue;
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
    if (ctx->nexits > 0 || njw > 0 || has_any_cg) {
        uint32_t need = (uint32_t)ctx->n + (ctx->kind == MJ_PEA_KIND_LIST ? 2u : 1u);
        if (m->max_tpl_slots + need > MJ_EBB_MAX_TPL) return 0;
        for (int ei = 0; ei < ctx->nexits; ei++) {
            const MJPeaExit *ge = &ctx->exits[ei];
            if (ge->close_only || ge->loc_kind != MJ_PEA_LOC_TPL) continue;
            int ok_mat = (ge->exit_tgt >= 0 &&
                          m->blocks[ge->exit_tgt].term == MJ_TERM_MATERIALIZE);
            if (!ok_mat && ctx->kind == MJ_PEA_KIND_INST && ge->exit_tgt >= 0) {
                const MJBlock *eb = &m->blocks[ge->exit_tgt];
                if (eb->term == MJ_TERM_JUMP && eb->succ[0] >= 0 &&
                    m->blocks[eb->succ[0]].term == MJ_TERM_MATERIALIZE) {
                    ok_mat = 1;
                }
                else if (eb->is_cold && eb->term == MJ_TERM_CASES &&
                         eb->u.cases.ncases == 2 &&
                         eb->u.cases.call_op == _PyJIT_OP_call_CValue1) {
                    int32_t cur = eb->succ[1];
                    for (int hops = 0; hops < 4 && cur >= 0 &&
                         (uint32_t)cur < m->nblocks && m->blocks[cur].is_cold;
                         hops++) {
                        const MJBlock *cb = &m->blocks[cur];
                        if (cb->term == MJ_TERM_EXIT_RAISE ||
                            (cb->term == MJ_TERM_MATERIALIZE &&
                             (cb->u.materialize.desc->flags & MJ_MAT_F_RAISE))) {
                            ok_mat = 1;
                            break;
                        }
                        if (cb->term != MJ_TERM_JUMP) break;
                        cur = cb->succ[0];
                    }
                }
            }
            int ok_raise = (ctx->err_bid >= 0 &&
                            m->blocks[ctx->err_bid].term == MJ_TERM_EXIT_RAISE &&
                            m->blocks[ctx->err_bid].ir->nins == 0);
            int ok_mat_raise = 0;
            if (ctx->err_bid >= 0 &&
                m->blocks[ctx->err_bid].term == MJ_TERM_MATERIALIZE) {
                const MJMatDesc *md = m->blocks[ctx->err_bid].u.materialize.desc;
                if (ge->loc_idx >= md->tpl_base &&
                    ge->loc_idx < md->tpl_base + (int16_t)md->tpl_count) {
                    ok_mat_raise = 1;
                }
            }
            if (!ok_mat && !ok_raise && !ok_mat_raise) return 0;
        }
    }
    if (ctx->kind != MJ_PEA_KIND_INST && ctx->init_loc_kind == MJ_PEA_LOC_TPL) {
        int16_t vt = ctx->init_loc_idx;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!ctx->dt->reach[bi] || bi == ctx->prod_bid ||
                mj_pea_is_extra_excl(ctx, (int32_t)bi) ||
                m->blocks[bi].is_cold) {
                continue;
            }
            int in_reg = 0;
            for (int j = 0; j < ctx->nblks; j++) {
                if (ctx->blks[j].bid == bi) { in_reg = 1; break; }
            }
            if (in_reg) continue;
            const MJBlock *bb = &m->blocks[bi];
            const _PyJitIR *bir = bb->ir;
            int overwritten = 0;
            for (uint32_t k = 0; k < bir->nins; k++) {
                if (bir->ins[k].op == _PyJIT_OP_trace_TplStore &&
                    bir->ins[k].imm == vt) {
                    overwritten = 1;
                    break;
                }
                if (bir->ins[k].op == _PyJIT_OP_trace_TplLoad &&
                    bir->ins[k].imm == vt) {
                    return 0;
                }
            }
            if (!overwritten) {
                if ((bb->has_fast_ret >= 1 && bb->fast_ret_slot0 == vt) ||
                    (bb->has_fast_ret >= 2 && bb->fast_ret_slot1 == vt)) {
                    return 0;
                }
                if (bb->term == MJ_TERM_MATERIALIZE &&
                    bb->u.materialize.desc != NULL) {
                    const MJMatDesc *md = bb->u.materialize.desc;
                    if (vt >= md->tpl_base &&
                        vt < md->tpl_base + (int16_t)md->tpl_count) {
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
        if (m->blocks[orig_bids[i]].has_body_gate &&
            ctx->blks[i].clone_gate_host != (int32_t)orig_bids[i]) {
            MJBlock *ob = &m->blocks[orig_bids[i]];
            int32_t host = ctx->blks[i].clone_gate_host >= 0
                ? ctx->blks[i].clone_gate_host : ctx->gate_host_bid;
            assert(ob->py_word >= 0 && host >= 0);
            _PyMethodJit_HoistBodyGate(m, orig_bids[i], host);
            /* Disallow external entry into the uncloned original block (and
             * any DomOpt cold entry adapter targeting its word) so returning
             * from a cold call/interpreter can never bypass the hoisted gate
             * on host. */
            ob->no_ext_entry = 1;
            int32_t eb = m->winfo[ob->py_word].entry_block;
            if (eb >= 0) {
                m->blocks[eb].no_ext_entry = 1;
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
        MJBlock *pb = &m->blocks[rb->bid];
        int nsucc = (pb->term == MJ_TERM_CASES)
            ? pb->u.cases.ncases : MJ_MAX_CASES;
        for (int i = 0; i < ctx->nblks; i++) {
            if (clone_bids[i] < 0) continue;
            if (!rb->retired) {
                for (int si = 0; si < nsucc; si++) {
                    if (pb->succ[si] == (int32_t)orig_bids[i]) {
                        pb->succ[si] = clone_bids[i];
                    }
                }
            }
            for (uint16_t g = 0; g < pb->nguards; g++) {
                if (pb->guard_targets[g] == (int32_t)orig_bids[i] &&
                    mj_pea_classify_guard_usage(pb, rb, g) > 0) {
                    pb->guard_targets[g] = clone_bids[i];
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
            MJBlock *ob = &m->blocks[obid];
            if (ob->is_cold || ob->has_body_gate ||
                (ob->py_word >= 0 && !ob->no_ext_entry)) {
                continue;
            }
            int has_hot_pred = 0;
            for (uint32_t bi = 0; bi < m->nblocks && !has_hot_pred; bi++) {
                const MJBlock *pb = &m->blocks[bi];
                if (pb->is_cold || bi == obid) continue;
                int nsucc = (pb->term == MJ_TERM_CASES)
                    ? pb->u.cases.ncases : MJ_MAX_CASES;
                for (int si = 0; si < nsucc; si++) {
                    if (pb->succ[si] == (int32_t)obid) {
                        has_hot_pred = 1;
                        break;
                    }
                }
                for (uint16_t g = 0; g < pb->nguards && !has_hot_pred; g++) {
                    if (pb->guard_targets[g] == (int32_t)obid) {
                        has_hot_pred = 1;
                        break;
                    }
                }
            }
            if (!has_hot_pred) {
                ob->is_cold = 1;
                changed = 1;
            }
        }
    }
    return 0;
}

/* ---- Unified Instruction Stepping (Common + Per-Kind Object Rules) ---- */

/* Return: 1 handled, 0 not handled (fall through), -1 reject candidate. */
static int
mj_pea_step_frame_store(MJPeaStep *st, uint32_t k, int sl, _PyJitRef vr)
{
    MJPeaCtx *ctx = st->ctx;
    uint8_t vtg = (vr < k) ? st->tag[vr] : MJ_PEA_TAG_NONE;
    if (mj_pea_is_obj_tag(vtg)) {
        if (vtg != MJ_PEA_TAG_WORD || st->retired || sl >= MJ_DOM_MAX_SLOTS) {
            return -1;
        }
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
            if (st->bs.cleared || st->bs.loc_kind != MJ_PEA_LOC_TPL ||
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
    return 1;
}

static int
mj_pea_step_tpl_store(MJPeaStep *st, uint32_t k, int64_t imm, _PyJitRef vr)
{
    const _PyJitIR *ir = st->ir;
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
        for (uint32_t j = k + 1; dead_spill && j < ir->nins; j++) {
            const _PyJitIns *ji = &ir->ins[j];
            if (ji->snap != _PyJIT_NO_SNAP ||
                (ji->op == _PyJIT_OP_trace_TplLoad && ji->imm == imm)) {
                dead_spill = 0;
                break;
            }
            if (ji->op == _PyJIT_OP_trace_TplStore && ji->imm == imm) {
                overwritten_local = 1;
                break;
            }
        }
        if (dead_spill && !overwritten_local) {
            const MJBlock *bb = st->b;
            if ((bb->has_fast_ret >= 1 && bb->fast_ret_slot0 == imm) ||
                (bb->has_fast_ret >= 2 && bb->fast_ret_slot1 == imm)) {
                dead_spill = 0;
            }
            if (bb->term == MJ_TERM_MATERIALIZE &&
                bb->u.materialize.desc != NULL) {
                const MJMatDesc *md = bb->u.materialize.desc;
                if (imm >= md->tpl_base &&
                    imm < md->tpl_base + (int64_t)md->tpl_count) {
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
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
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
        return 1;
    }
    if (ins->op == _PyJIT_OP_trace_TplLoad) {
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
    if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
        ins->imm >= 0 && ins->imm < 64) {
        return mj_pea_step_tpl_store(st, k, ins->imm, a[0]);
    }
    return 0;
}

static int
mj_pea_tuple_step_obj(MJPeaStep *st, uint32_t k)
{
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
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
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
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
            tag[k] = mj_pea_tag_load((int)cval[a[1]]);
            return 1;
        }
        return -1;
    }
    if (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 && a[0] < k) {
        if (tag[a[0]] == MJ_PEA_TAG_AUX_OBJ && ins->imm >= 0 &&
            (ins->imm % 8) == 0 && ins->imm / 8 < st->ctx->n) {
            tag[k] = mj_pea_tag_load((int)(ins->imm / 8));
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
        tag[k] = mj_pea_tag_swap((int)cval[a[1]]);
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
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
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
    if (ins->op == _PyJIT_OP_obj_LoadField &&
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
            const _PyJitIns *ji = &st->ir->ins[j];
            if (ji->op == _PyJIT_OP_obj_InitField && ji->nargs == 2 &&
                _PyJitIR_Operands(st->ir, ji)[0] == (_PyJitRef)st->active_recipe_k) {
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
            if (st->ir->ins[disp_r].op == _PyJIT_OP_obj_LoadField &&
                st->ir->ins[disp_r].field == _PyJIT_FIELD_Type_basicsize) {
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
        if (disp_r < k && st->ir->ins[disp_r].op == _PyJIT_OP_arith_Sub &&
            st->ir->ins[disp_r].nargs == 2 && st->last_shape_guard_idx >= 0) {
            const _PyJitRef *sa = _PyJitIR_Operands(st->ir, &st->ir->ins[disp_r]);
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
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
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
            for (uint32_t j = k + 1; j < st->ir->nins; j++) {
                const _PyJitIns *ji = &st->ir->ins[j];
                if (ji->op == _PyJIT_OP_trace_TplStore &&
                    ji->imm == st->bs.loc_idx) {
                    break;
                }
                if (ji->op == _PyJIT_OP_trace_TplLoad &&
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
        if (st->retired ||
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
    if (st->tag[a[0]] == MJ_PEA_TAG_CONST_WORD0) {
        st->tag[k] = MJ_PEA_TAG_DROP;
        return 1;
    }

    if (ctx->kind == MJ_PEA_KIND_TUPLE) {
        if ((ins->imm & _PyJIT_CLOSE_NODRAIN) == 0) {
            uint64_t lmask = (ctx->nfixed >= MJ_DOM_MAX_SLOTS)
                ? ~0ULL : ((1ULL << ctx->nfixed) - 1ULL);
            st->bs.cslot_mask &= ~lmask;
        }
        if (st->retired || st->bs.departed ||
            st->bs.loc_kind == MJ_PEA_LOC_TPL ||
            st->bs.loc_idx >= ctx->nfixed || st->bs.cleared ||
            (ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) {
            return 1;
        }
        /* Tuple lives in a visible local frame slot across a draining close:
         * lower to deferred NODRAIN + drain guard (identical to LIST/INST). */
        uint32_t nw = 0;
        if (!mj_pea_find_close_next_word(ctx->m, st->b, k, &nw,
                                         &st->rb->branch_close_nw,
                                         st->record_exits)) {
            return 0;
        }
        if (nw != UINT32_MAX &&
            (st->bs.alias_live != 0 || st->bs.pending_dups != 0)) {
            return 0;
        }
        st->tag[k] = (nw == UINT32_MAX) ? MJ_PEA_TAG_CLOSE_DEFER
                                        : MJ_PEA_TAG_CLOSE_GUARD;
        if (nw != UINT32_MAX) {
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
    if ((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0 || st->bs.departed) return 1;
    uint32_t nw = 0;
    if (st->bs.cleared || !mj_pea_find_close_next_word(ctx->m, st->b, k, &nw,
                                                       &st->rb->branch_close_nw,
                                                       st->record_exits)) {
        return 0;
    }
    if (nw != UINT32_MAX &&
        (st->bs.alias_live != 0 || st->bs.pending_dups != 0)) {
        return 0;
    }
    st->tag[k] = (nw == UINT32_MAX) ? MJ_PEA_TAG_CLOSE_DEFER
                                    : MJ_PEA_TAG_CLOSE_GUARD;
    if (nw != UINT32_MAX) {
        if (st->has_close_guard &&
            (st->cg_loc_kind != st->bs.loc_kind ||
             st->cg_loc_idx != st->bs.loc_idx ||
             (ctx->kind == MJ_PEA_KIND_INST &&
              (st->cg_shape != st->bs.shape ||
               st->cg_filled != st->bs.filled ||
               st->cg_norder != st->bs.norder)))) {
            return 0;
        }
        st->has_close_guard = 1;
        st->cg_loc_kind = st->bs.loc_kind;
        st->cg_loc_idx = st->bs.loc_idx;
        st->cg_shape = st->bs.shape;
        st->cg_filled = st->bs.filled;
        st->cg_norder = st->bs.norder;
        st->rb->has_close_guard = 1;
    }
    st->cval[k] = (int64_t)nw;
    return 1;
}

static int
mj_pea_step_guard_or_other(MJPeaStep *st, uint32_t k)
{
    const _PyJitIR *ir = st->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    MJPeaCtx *ctx = st->ctx;

    for (int i = 0; i < ins->nargs; i++) {
        if (a[i] < k && mj_pea_is_obj_tag(st->tag[a[i]])) return 0;
    }
    if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
        _PyJitRef cond = a[0];
        if (cond < k && ((st->tag[cond] == MJ_PEA_TAG_CONST_BOOL && st->cval[cond] != 0) ||
                         (st->is_const[cond] && st->cval[cond] != 0))) {
            return 1;
        }
        if (st->retired) return 1;
        if (st->bs.pending_dups != 0) return 0;
        if (ins->snap == _PyJIT_NO_SNAP || ins->snap >= st->b->nguards) return 0;
        int32_t gt = st->b->guard_targets[ins->snap];
        if (gt >= 0 && (uint32_t)gt < ctx->m->nblocks &&
            !ctx->m->blocks[gt].is_cold) {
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
                return 1;
            }
            if (st->bs.departed || st->bs.cleared) {
                return 0;
            }
            int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(ctx->m, gt);
            if (ext_tgt < 0 ||
                (st->record_exits &&
                 !mj_pea_record_guard_exit(st, ins->snap, ext_tgt, 0))) {
                return 0;
            }
            st->rb->elem_guard_after |= st->elem_seen_mask;
            return 1;
        }
        if (ctx->kind == MJ_PEA_KIND_INST && cond < k &&
            ir->ins[cond].op == _PyJIT_OP_arith_Eq && ir->ins[cond].nargs == 2) {
            const _PyJitRef *ca = _PyJitIR_Operands(ir, &ir->ins[cond]);
            uint16_t want_field = ctx->is_slots_type
                ? _PyJIT_FIELD_Type_version : _PyJIT_FIELD_InlineValues_shape;
            int is_sh0 = (ca[0] < cond && ir->ins[ca[0]].op == _PyJIT_OP_obj_LoadField &&
                          ir->ins[ca[0]].field == want_field &&
                          st->tag[ca[0]] == MJ_PEA_TAG_CONST_I64);
            int is_sh1 = (ca[1] < cond && ir->ins[ca[1]].op == _PyJIT_OP_obj_LoadField &&
                          ir->ins[ca[1]].field == want_field &&
                          st->tag[ca[1]] == MJ_PEA_TAG_CONST_I64);
            if (is_sh0 || is_sh1) {
                st->last_shape_guard_idx = (int32_t)ins->snap;
            }
        }
        int retire_only = mj_pea_is_retire_only_block(ctx->m, gt, &st->bs);
        int32_t ext_tgt = retire_only ? gt
            : mj_pea_resolve_cold_exit_tgt(ctx->m, gt);
        if (!retire_only && (st->bs.departed || st->bs.cleared || ext_tgt < 0)) {
            return 0;
        }
        return !st->record_exits ||
               mj_pea_record_guard_exit(st, ins->snap, ext_tgt, (uint8_t)retire_only);
    }
    if (!st->retired && ins->snap != _PyJIT_NO_SNAP) {
        if (st->bs.pending_dups != 0) return 0;
        if (ctx->kind == MJ_PEA_KIND_TUPLE) {
            if (st->bs.departed || st->bs.cleared || ins->snap >= st->b->nguards) {
                return 0;
            }
            int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(
                ctx->m, st->b->guard_targets[ins->snap]);
            if (ext_tgt < 0 ||
                (st->record_exits &&
                 !mj_pea_record_guard_exit(st, ins->snap, ext_tgt, 0))) {
                return 0;
            }
            st->rb->elem_guard_after |= st->elem_seen_mask;
        }
        else {
            if (ins->snap >= st->b->nguards) return 0;
            int32_t ext_tgt = mj_pea_resolve_cold_exit_tgt(
                ctx->m, st->b->guard_targets[ins->snap]);
            if (st->bs.departed || st->bs.cleared || ext_tgt < 0) return 0;
            if (st->record_exits &&
                !mj_pea_record_guard_exit(st, ins->snap, ext_tgt, 0)) {
                return 0;
            }
        }
    }
    if (!st->retired) {
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        int obs_ok = mj_pea_is_frame_header_load(ir, ins) ||
                     ins->op == _PyJIT_OP_fb_RecordCallTarget ||
                     ins->op == _PyJIT_OP_fb_ExtensionApplies ||
                     ins->op == _PyJIT_OP_obj_AppendShapeSlot;
        if (info->reentry >= _PyJIT_REENTRY_FRAME ||
            (info->effects & (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame |
                              _PyJIT_EFFECT_allocates |
                              _PyJIT_EFFECT_raises)) != 0 ||
            (!obs_ok && _PyMethodJit_InsCanObserveFrameSlots(ir, ins))) {
            return 0;
        }
        if (ctx->kind == MJ_PEA_KIND_TUPLE &&
            _PyMethodJit_OpCanWriteFrameSlots(ins) &&
            ins->op != _PyJIT_OP_obj_AppendShapeSlot &&
            !mj_pea_is_safe_nonframe_raw_store(ir, ins, st->is_const)) {
            return 0;
        }
    }
    {
        int64_t folded = 0;
        if (mj_pea_fold_pure_const(ir, k, st->is_const, st->cval, &folded)) {
            st->is_const[k] = 1;
            st->cval[k] = folded;
        }
    }
    if (ctx->kind != MJ_PEA_KIND_INST &&
        _PyMethodJit_OpCanWriteFrameSlots(ins) &&
        !(ctx->kind == MJ_PEA_KIND_TUPLE &&
          mj_pea_is_safe_nonframe_raw_store(ir, ins, st->is_const))) {
        st->bs.cslot_mask = 0;
    }
    return 1;
}

static int
mj_pea_step_retire_frame(MJPeaStep *st, uint32_t k)
{
    const _PyJitIR *ir = st->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (st->retired || st->bs.cleared || st->bs.pending_dups != 0) {
        return 0;
    }
    int64_t limit = INT64_MAX;
    if (ins->op == _PyJIT_OP_own_RetireFixed) {
        if (ins->nargs != 4 || a[1] >= k || a[2] >= k ||
            ir->ins[a[1]].op != _PyJIT_OP_trace_Frame || !st->is_const[a[2]]) {
            return 0;
        }
        limit = st->cval[a[2]];
    }
    else {
        if (ins->nargs != 2 || a[1] >= k ||
            ir->ins[a[1]].op != _PyJIT_OP_trace_Frame) {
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
    const _PyJitIns *ins = &st->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(st->ir, ins);
    MJPeaCtx *ctx = st->ctx;

    if (ins->op == _PyJIT_OP_trace_Const) {
        st->is_const[k] = 1;
        st->cval[k] = ins->imm;
        return 1;
    }
    if (st->retired) {
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < k && mj_pea_is_obj_tag(st->tag[a[i]])) return 0;
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_frame_MarkDeparture) {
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

static int
mj_pea_classify_block(MJPeaCtx *ctx, MJPeaBlk *rb,
                      uint8_t *tag, uint8_t *is_const, int64_t *cval,
                      _PyJitRef *g_oref, int64_t *g_oval, int32_t *g_ogidx,
                      int record_exits)
{
    const MJBlock *b = &ctx->m->blocks[rb->bid];
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    int64_t afb_off_s[256];
    uint8_t has_afb_s[256];
    int8_t word_src_s[256];
    uint16_t word_gen_s[256];
    uint8_t dup_used_s[256];
    int64_t *afb_off = NULL;
    uint8_t *has_afb = NULL;
    int8_t *word_src = nins <= 256 ? word_src_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins);
    uint16_t *word_gen = nins <= 256 ? word_gen_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins * sizeof(uint16_t));
    uint8_t *dup_used = nins <= 256 ? dup_used_s
        : _PyJitZone_Alloc(&ctx->m->zone, nins);
    if (word_src == NULL || word_gen == NULL || dup_used == NULL) return 0;
    memset(word_src, -1, nins);
    memset(word_gen, 0, nins * sizeof(uint16_t));
    memset(dup_used, 0, nins);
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
    for (uint32_t k = 0; k < rb->start_k && k < nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_trace_Const) {
            is_const[k] = 1;
            cval[k] = ir->ins[k].imm;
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
        .ctx = ctx, .rb = rb, .b = b, .ir = ir,
        .tag = tag, .is_const = is_const, .cval = cval,
        .word_src = word_src, .word_gen = word_gen, .dup_used = dup_used,
        .afb_off = afb_off, .has_afb_off = has_afb,
        .guard_off_ref = g_oref, .guard_off_val = g_oval,
        .guard_off_gidx = g_ogidx, .record_exits = record_exits,
        .bs = rb->in, .sole_dup_ref = -1, .last_shape_guard_idx = -1,
        .active_recipe_k = -1, .recipe_off = -1, .recipe_shape_to = -1,
    };
    for (uint32_t k = rb->start_k; k < nins; k++) {
        if (!mj_pea_step_ins(&st, k)) {
            return 0;
        }
    }
    for (uint32_t k = 0; k < nins; k++) {
        if (mj_pea_is_obj_tag(tag[k]) && mj_ref_used_by_term(b, (_PyJitRef)k)) {
            return 0;
        }
    }
    rb->out = st.bs;
    rb->retired = st.retired;
    if (st.primary_in_ssa && !st.retired) {
        return 0;
    }
    if (st.has_close_guard &&
        (st.cg_loc_kind != rb->out.loc_kind ||
         st.cg_loc_idx != rb->out.loc_idx ||
         rb->out.alias_live != 0 || rb->out.pending_dups != 0 ||
         (ctx->kind == MJ_PEA_KIND_INST &&
          (st.cg_shape != rb->out.shape ||
           st.cg_filled != rb->out.filled || st.cg_norder != rb->out.norder)))) {
        return 0;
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
        return mj_pea_follow_succs(ctx, rb, b, nins, is_const, cval, &st.bs);
    }
    return 1;
}

/* ---- Unified Block Rebuilder (Tuple, List, Instance) ---- */

static int
mj_pea_inst_emit_off_guard(MJPeaCtx *ctx, MJBlock *b, uint32_t bid,
                           _PyJitIR *nir, _PyJitRef mapped_off,
                           int64_t expected_off, int32_t shape_guard_idx)
{
    if (shape_guard_idx < 0 || (uint16_t)shape_guard_idx >= b->nguards) {
        return -1;
    }
    int32_t tgt_bid = b->guard_targets[shape_guard_idx];
    int ng = _PyMethodJit_AddGuard(ctx->m, b, tgt_bid);
    if (ng < 0) return -1;
    int found = 0;
    for (int ei = 0; ei < ctx->nexits; ei++) {
        if (ctx->exits[ei].bid == bid &&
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
        .op = _PyJIT_OP_trace_Guard, .rep = _PyJIT_REP_NONE, .nargs = 1,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = (uint16_t)ng, .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitIR_Emit(nir, &gd, &eqr);
    return 0;
}

static int
mj_pea_rebuild_close_defer_or_guard(MJPeaCtx *ctx, MJPeaBlk *rb, MJBlock **pb,
                                    _PyJitIR *old_ir, _PyJitIR *nir,
                                    _PyJitRef *map, uint32_t old_n, uint32_t k,
                                    int is_guard, uint32_t next_w)
{
    MJMethod *m = ctx->m;
    const _PyJitIns *ins = &old_ir->ins[k];
    const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
    _PyJitRef nv = (oa[0] < old_n) ? map[oa[0]] : oa[0];
    _PyJitIns cp = *ins;
    cp.imm |= _PyJIT_CLOSE_NODRAIN;
    if (cp.keeper < old_n) cp.keeper = map[cp.keeper];
    map[k] = _PyJitIR_Emit(nir, &cp, &nv);
    if (!is_guard) return 0;

    int32_t dbid = mj_pea_make_drain_interpret_block(m, next_w);
    if (dbid < 0) return -1;
    *pb = &m->blocks[rb->bid];
    int ng = _PyMethodJit_AddGuard(m, *pb, dbid);
    if (ng < 0) return -1;
    MJPeaExit ex;
    memset(&ex, 0, sizeof(ex));
    ex.bid = rb->bid;
    ex.guard_idx = (uint16_t)ng;
    ex.exit_tgt = dbid;
    ex.loc_kind = rb->out.loc_kind;
    ex.loc_idx = rb->out.loc_idx;
    if (ctx->kind == MJ_PEA_KIND_INST) {
        ex.cur_shape = rb->out.shape;
        ex.filled_mask = rb->out.filled;
        ex.norder = rb->out.norder;
        memcpy(ex.order, rb->out.order, sizeof(ex.order));
    }
    if (!mj_pea_add_exit(ctx, &ex) ||
        mj_pea_emit_drain_guard(nir, (uint16_t)ng) < 0) {
        return -1;
    }
    return 0;
}

static void
mj_pea_emit_virtual_close(const MJPeaCtx *ctx, const MJPeaBlk *rb,
                          const MJBlock *b, _PyJitIR *nir,
                          const uint16_t *slot_tpl, uint8_t all_mask,
                          uint8_t transferred_mask, uint32_t k,
                          const _PyJitIns *ins, _PyJitRef *map)
{
    /* Virtual-object own.Close retires scalarized fields; tuples skip slots
     * already moved via transferred_mask, while lists and instances clear
     * their TplSlots so cold exits cannot double-close. Multi-slot draining
     * closes defer finalizer draining until all elements have been decref'd
     * in reverse order, matching container tp_dealloc semantics. */
    const MJMethod *m = ctx->m;
    uint8_t cmask = (ctx->kind == MJ_PEA_KIND_INST)
        ? rb->ret_filled_mask : (uint8_t)(all_mask & ~transferred_mask);
    int clear_tpl = (ctx->kind != MJ_PEA_KIND_TUPLE);
    int64_t cimm = (ins->imm & _PyJIT_CLOSE_NODRAIN);
    int ncloses = (ctx->kind == MJ_PEA_KIND_INST) ? 1 : 0;
    for (int i = 0; i < ctx->n; i++) {
        if (cmask & (1u << i)) {
            ncloses++;
        }
    }
    int defer_drain = (ncloses > 1 && (cimm & _PyJIT_CLOSE_NODRAIN) == 0);
    int64_t elem_cimm = defer_drain ? (cimm | _PyJIT_CLOSE_NODRAIN) : cimm;
    _PyJitRef last_close = _PyJIT_NO_REF;
    if (cmask != 0) {
        last_close = mj_pea_emit_retire_closes(
            nir, ctx->n, cmask, slot_tpl, elem_cimm, clear_tpl);
    }
    if (ctx->kind == MJ_PEA_KIND_INST) {
        _PyJitRef zr = mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0);
        _PyJitRef cr = mj_pea_emit_tpl_load(nir, ctx->cls_tpl);
        mj_pea_emit_tpl_store(nir, ctx->cls_tpl, zr);
        last_close = mj_pea_emit_close(nir, cr, elem_cimm);
    }
    if (ncloses == 1) {
        map[k] = last_close;
    }
    if (!defer_drain) {
        return;
    }
    uint32_t cw = UINT32_MAX;
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        if (b->close_ips[ci].ins_idx == (uint16_t)k) {
            cw = b->close_ips[ci].py_word;
            break;
        }
    }
    if (cw >= m->nwords && b->py_word >= 0) {
        cw = (uint32_t)b->py_word;
    }
    if (cw < m->nwords) {
        _PyJitIns fr_ins = {
            .op = _PyJIT_OP_trace_Frame, .rep = _PyJIT_REP_PTR,
            .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
        };
        _PyJitRef fr = _PyJitIR_Emit(nir, &fr_ins, NULL);
        _PyJitRef ip = mj_pea_emit_const(
            nir, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->words[cw]);
        _PyJitRef sa[2] = {fr, ip};
        _PyJitIns ip_st = {
            .op = _PyJIT_OP_obj_StoreField, .rep = _PyJIT_REP_NONE,
            .nargs = 2, .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
            .field = _PyJIT_FIELD_Frame_instr_ptr, .imm = -1,
        };
        (void)_PyJitIR_Emit(nir, &ip_st, sa);
    }
    _PyJitIns ts_ins = {
        .op = _PyJIT_OP_trace_Thread, .rep = _PyJIT_REP_PTR,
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

static void
mj_pea_emit_inst_loop_retire(const MJPeaCtx *ctx, const MJPeaBlk *rb,
                             _PyJitIR *nir, const uint16_t *slot_tpl)
{
    if (rb->ret_filled_mask != 0) {
        mj_pea_emit_retire_closes(nir, ctx->n, rb->ret_filled_mask,
                                  slot_tpl, _PyJIT_CLOSE_NODRAIN, 1);
    }
    _PyJitRef zr = mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0);
    _PyJitRef cr = mj_pea_emit_tpl_load(nir, ctx->cls_tpl);
    mj_pea_emit_tpl_store(nir, ctx->cls_tpl, zr);
    mj_pea_emit_close(nir, cr, _PyJIT_CLOSE_NODRAIN);
}

static int
mj_pea_rebuild_jump_warm_backedge(MJPeaCtx *ctx, const MJPeaBlk *rb)
{
    MJMethod *m = ctx->m;
    int32_t jw_succ = m->blocks[rb->bid].succ[0];
    int32_t cold_jw_bid = rb->jw_orig_bid;
    if (cold_jw_bid < 0) {
        cold_jw_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (cold_jw_bid < 0) {
            return -1;
        }
        _PyMethodOpt_BlockSetTermJumpWarm(
            m, cold_jw_bid, rb->jw_orig_succ,
            rb->jw_word, rb->jw_target, rb->jw_site);
    }
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, (int32_t)rb->bid, rb->jw_word,
                        MJ_FRAME_LIVE, NULL);
    _PyJitRef ts = _PyMethodJit_BeThread(&pbe);
    _PyJitRef eb = _PyMethodJit_BeLoadFieldCached(
        &pbe, ts, _PyJIT_FIELD_Thread_eval_breaker, _PyJIT_REP_I64, -1);
    _PyJitRef masked = _PyMethodJit_BeEmitBinop(
        &pbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, eb,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64,
                             (int64_t)_PY_EVAL_EVENTS_MASK));
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        &pbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, masked,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 0));
    uint16_t ng = m->blocks[rb->bid].nguards;
    if (_PyMethodJit_BeEmitGuard(&pbe, ok, cold_jw_bid) < 0) {
        return -1;
    }
    _PyMethodOpt_BlockSetTermJump(m, (int32_t)rb->bid, jw_succ);
    if (!mj_pea_record_exit_state(ctx, rb->bid, &rb->out, ng,
                                  cold_jw_bid, 0)) {
        return -1;
    }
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
    MJBlock *b = &m->blocks[rb->bid];
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (old_n == 0) {
        /* Empty-IR region blocks still require external-entry locking, loop
         * retirement closes, and JUMP_WARM poll lowering. */
        if (rb->bid != ctx->init_bid && b->py_word >= 0) {
            b->no_ext_entry = 1;
            int32_t eb = m->winfo[b->py_word].entry_block;
            if (eb >= 0) {
                m->blocks[eb].no_ext_entry = 1;
            }
            _PyMethodJit_HoistBodyGate(m, rb->bid, ctx->gate_host_bid);
        }
        if (rb->is_loop_retire && ctx->kind == MJ_PEA_KIND_INST) {
            _PyJitIR *rnir = _PyJitIR_New(&m->zone, 0);
            if (rnir == NULL) return -1;
            mj_pea_emit_inst_loop_retire(ctx, rb, rnir, slot_tpl);
            b->ir = rnir;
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
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *g_oref = NULL;
    int64_t *g_oval = NULL;
    int32_t *g_ogidx = NULL;
    if (ctx->kind == MJ_PEA_KIND_INST) {
        g_oref = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
        g_oval = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int64_t));
        g_ogidx = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(int32_t));
        if (g_oref == NULL || g_oval == NULL || g_ogidx == NULL) return -1;
    }
    if (tag == NULL || is_const == NULL || cval == NULL || map == NULL ||
        nir == NULL ||
        !mj_pea_classify_block(ctx, rb, tag, is_const, cval,
                               g_oref, g_oval, g_ogidx, 0)) {
        return -1;
    }
    if (!rb->retired && b->term == MJ_TERM_BRANCH) {
        _PyJitRef cond = b->u.branch.cond;
        int32_t expected_cbs = (cond < old_n && is_const[cond])
            ? (cval[cond] ? b->succ[0] : b->succ[1]) : -1;
        assert(rb->const_branch_succ == expected_cbs);
        if (rb->const_branch_succ >= 0 && rb->const_branch_succ != expected_cbs) {
            return -1;
        }
    }
    /* Seal non-init blocks against external interpreter entry so no path can
     * jump into scalarized code without passing through init_bid. */
    if (rb->bid != ctx->init_bid && b->py_word >= 0) {
        b->no_ext_entry = 1;
        int32_t eb = m->winfo[b->py_word].entry_block;
        if (eb >= 0) {
            m->blocks[eb].no_ext_entry = 1;
        }
        _PyMethodJit_HoistBodyGate(m, rb->bid, ctx->gate_host_bid);
    }

    uint8_t all_mask = (uint8_t)((1u << ctx->n) - 1u);
    for (uint32_t k = 0; k < old_n; k++) {
        map[k] = _PyJIT_NO_REF;
        const _PyJitIns *ins = &old_ir->ins[k];
        if (ctx->kind == MJ_PEA_KIND_INST && rb->bid == ctx->init_bid) {
            /* In init_bid, zero all scalar attribute TplSlots at allocation
             * time and stash the class reference in ctx->cls_tpl so both
             * retirement and cold materialization have a valid owner. */
            if ((int32_t)k == ctx->tw_k) {
                _PyJitRef zr = mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0);
                for (int i = 0; i < ctx->n; i++) {
                    mj_pea_emit_tpl_store(nir, slot_tpl[i], zr);
                }
                map[k] = zr;
                continue;
            }
            if ((int32_t)k == ctx->to_k) {
                map[k] = mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0);
                continue;
            }
            if ((int32_t)k == ctx->old_cls_close_k) {
                const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
                _PyJitRef cv = (oa[0] < old_n) ? map[oa[0]] : oa[0];
                mj_pea_emit_tpl_store(nir, ctx->cls_tpl, cv);
                continue;
            }
        }
        if (k < rb->start_k) {
            map[k] = mj_pea_copy_ins(old_ir, nir, map, old_n, k);
            continue;
        }
        if ((int32_t)k == rb->close_k) {
            mj_pea_emit_virtual_close(ctx, rb, b, nir, slot_tpl, all_mask,
                                      transferred_mask, k, ins, map);
            continue;
        }
        if (ctx->kind == MJ_PEA_KIND_INST &&
            g_oref[k] != _PyJIT_NO_REF && g_ogidx[k] >= 0) {
            /* Guard the dynamic AttrEntry_offset against the scalarized slot
             * offset before dropping the AddressAt that consumed it. */
            if (mj_pea_inst_emit_off_guard(ctx, b, rb->bid, nir, map[g_oref[k]],
                                           g_oval[k], g_ogidx[k]) < 0) {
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
            map[k] = mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0);
            continue;
        }
        if (tag[k] >= MJ_PEA_TAG_CONST_PTR && tag[k] <= MJ_PEA_TAG_CONST_BOOL) {
            uint8_t rep = (tag[k] == MJ_PEA_TAG_CONST_PTR)  ? _PyJIT_REP_PTR :
                          (tag[k] == MJ_PEA_TAG_CONST_SIZE) ? _PyJIT_REP_SIZE :
                          (tag[k] == MJ_PEA_TAG_CONST_I64)  ? _PyJIT_REP_I64 :
                                                              _PyJIT_REP_BOOL;
            map[k] = mj_pea_emit_const(nir, rep, cval[k]);
            continue;
        }
        int ai = -1;
        if (mj_pea_decode_load(tag[k], &ai)) {
            map[k] = mj_pea_emit_tpl_load(nir, slot_tpl[ai]);
            continue;
        }
        if (mj_pea_decode_init(tag[k], &ai)) {
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef nv = (oa[1] < old_n) ? map[oa[1]] : oa[1];
            mj_pea_emit_tpl_store(nir, slot_tpl[ai], nv);
            map[k] = mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0);
            continue;
        }
        if (mj_pea_decode_swap(tag[k], &ai)) {
            /* Load the displaced old attribute/element value into map[k]
             * before overwriting slot_tpl[ai] with the new value. */
            const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
            _PyJitRef vsrc = oa[ins->nargs - 1];
            _PyJitRef nv = (vsrc < old_n) ? map[vsrc] : vsrc;
            map[k] = mj_pea_emit_tpl_load(nir, slot_tpl[ai]);
            mj_pea_emit_tpl_store(nir, slot_tpl[ai], nv);
            continue;
        }
        if (tag[k] == MJ_PEA_TAG_CLOSE_DEFER ||
            tag[k] == MJ_PEA_TAG_CLOSE_GUARD) {
            if (mj_pea_rebuild_close_defer_or_guard(
                    ctx, rb, &b, old_ir, nir, map, old_n, k,
                    tag[k] == MJ_PEA_TAG_CLOSE_GUARD, (uint32_t)cval[k]) < 0) {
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
                    map[k] = map[rb->elem_k[ei]];
                    elided = 1;
                    break;
                }
            }
            if (elided) continue;
        }
        if (ins->op == _PyJIT_OP_trace_Guard && ins->nargs == 1) {
            _PyJitRef cond = _PyJitIR_Operands(old_ir, ins)[0];
            if (cond < k && ((tag[cond] == MJ_PEA_TAG_CONST_BOOL && cval[cond] != 0) ||
                             (is_const[cond] && cval[cond] != 0))) {
                continue;
            }
        }
        if ((int32_t)k == rb->retire_fixed_k) {
            /* Fixed-slot overwrite retires the scalarized object immediately
             * BEFORE instruction `k` executes using non-draining closes. */
            uint8_t cmask = (ctx->kind == MJ_PEA_KIND_INST)
                ? rb->ret_filled_mask : (uint8_t)(all_mask & ~transferred_mask);
            int clear_tpl = (ctx->kind != MJ_PEA_KIND_TUPLE);
            if (cmask != 0) {
                mj_pea_emit_retire_closes(nir, ctx->n, cmask, slot_tpl,
                                          _PyJIT_CLOSE_NODRAIN, clear_tpl);
            }
            if (ctx->kind == MJ_PEA_KIND_INST) {
                _PyJitRef zr = mj_pea_emit_const(nir, _PyJIT_REP_WORD, 0);
                _PyJitRef cr = mj_pea_emit_tpl_load(nir, ctx->cls_tpl);
                mj_pea_emit_tpl_store(nir, ctx->cls_tpl, zr);
                mj_pea_emit_close(nir, cr, _PyJIT_CLOSE_NODRAIN);
            }
        }
        map[k] = mj_pea_copy_ins(old_ir, nir, map, old_n, k);
    }
    if (rb->is_loop_retire && ctx->kind == MJ_PEA_KIND_INST) {
        mj_pea_emit_inst_loop_retire(ctx, rb, nir, slot_tpl);
    }
    if (mj_pea_finish_rebuild(b, old_ir, nir, map, old_n,
                              rb->const_branch_succ) < 0) {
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
    int32_t init_bid = P->succ[0];
    int16_t t_slot = P->u.cases.payload_slot[0];
    if (n < 1 || n > MJ_PEA_MAX_ELEMS || init_bid < 0 ||
        (uint32_t)init_bid == prod_bid || m->blocks[init_bid].is_cold ||
        t_slot < 0 || t_slot >= 64 || ctx->pred_count[init_bid] != 1 ||
        ctx->is_entry_blk[init_bid] ||
        m->max_tpl_slots + (uint32_t)n > MJ_EBB_MAX_TPL) {
        return 0;
    }

    const MJBlock *I = &m->blocks[init_bid];
    const _PyJitIR *ir = I->ir;
    int32_t tw_k = -1, to_k = -1, track_k = -1, pub_k = -1, dead_tpl_k = -1;
    int16_t dead_tpl_slot = -1;
    int dead_tpl_cleared = 0;
    int32_t init_k[MJ_PEA_MAX_ELEMS] = {-1, -1, -1, -1};
    uint8_t init_loc_kind = MJ_PEA_LOC_NONE;
    int16_t init_loc_idx = -1;
    uint64_t cslot_mask = 0;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
    memset(cslot_val, 0, sizeof(cslot_val));

    for (uint32_t k = 0; k < ir->nins && pub_k < 0; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (tw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) return 0;
        if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == t_slot) {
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
        if (_PyMethodJit_OpCanWriteFrameSlots(ins)) cslot_mask = 0;
    }
    if (tw_k < 0 || to_k < 0 || pub_k < 0) return 0;
    for (int i = 0; i < n; i++) {
        if (init_k[i] < 0) return 0;
    }
    if (mj_ref_used_by_term(I, (_PyJitRef)tw_k) ||
        mj_ref_used_by_term(I, (_PyJitRef)to_k)) {
        return 0;
    }

    ctx->prod_bid = prod_bid;
    ctx->init_bid = (uint32_t)init_bid;
    ctx->n_extra_excl = 0;
    ctx->err_bid = P->succ[1];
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
    if (mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word, &raise_tgt) < 0) {
        return -1;
    }
    int32_t oom_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (oom_bid < 0) return -1;
    MJBlockEmit obe;
    _PyMethodJit_BeInit(&obe, m, oom_bid, 0, MJ_FRAME_LIVE, NULL);
    _PyJitRef zero_w = _PyMethodJit_BeConst(&obe, _PyJIT_REP_WORD, 0);
    for (int i = 0; i < ctx->n; i++) {
        _PyJitRef ei = _PyMethodJit_BeLoadTpl(&obe, elem_tpl[i], _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&obe, elem_tpl[i], zero_w);
        _PyMethodJit_BeCloseEx(&obe, ei, 1);
    }
    m->blocks[oom_bid].term = MJ_TERM_JUMP;
    m->blocks[oom_bid].succ[0] = raise_tgt;
    if (m->failed) return -1;

    for (int ei = 0; ei < ctx->nexits; ei++) {
        const MJPeaExit *ge = &ctx->exits[ei];
        int32_t orig_tgt = (ge->exit_tgt >= 0) ? ge->exit_tgt
            : ((ge->guard_idx == MJ_PEA_TERM_EXIT0)
               ? m->blocks[ge->bid].succ[0]
               : (ge->guard_idx == MJ_PEA_TERM_EXIT)
               ? m->blocks[ge->bid].succ[1]
               : m->blocks[ge->bid].guard_targets[ge->guard_idx]);
        if (ge->close_only) {
            int32_t stub = mj_pea_emit_close_only_stub(
                m, ctx->n, (uint8_t)((1u << ctx->n) - 1u), elem_tpl, -1, orig_tgt);
            if (stub < 0) return -1;
            mj_pea_patch_exit_edge(m, ge, stub);
            continue;
        }
        int32_t alloc_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (alloc_bid < 0 || init_bid < 0) return -1;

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
        m->blocks[init_bid].term = MJ_TERM_JUMP;
        m->blocks[init_bid].succ[0] = orig_tgt;
        if (m->failed) return -1;
        mj_pea_patch_exit_edge(m, ge, alloc_bid);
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
    const MJBlock *ret_b = &ctx->m->blocks[rb->bid];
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
            mask |= (uint8_t)(1u << ei);
        }
    }
    return mask;
}

static void
mj_pea_tuple_rewrite_producer(MJPeaCtx *ctx, const uint16_t *elem_tpl)
{
    MJMethod *m = ctx->m;
    _PyMethodOpt_BlockSetTermJump(m, (int32_t)ctx->prod_bid,
                                  (int32_t)ctx->init_bid);

    _PyJitIR *iir = m->blocks[ctx->init_bid].ir;
    iir->ins[ctx->tw_k] = (_PyJitIns){
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    mj_erase_ins(iir, (uint32_t)ctx->to_k);
    if (ctx->track_k >= 0) mj_erase_ins(iir, (uint32_t)ctx->track_k);
    if (ctx->dead_tpl_store_k >= 0) mj_erase_ins(iir, (uint32_t)ctx->dead_tpl_store_k);
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL && ctx->nexits == 0) {
        mj_erase_ins(iir, (uint32_t)ctx->pub_k);
    }
    for (uint32_t k = 0; k < (uint32_t)ctx->pub_k; k++) {
        _PyJitIns *ins = &iir->ins[k];
        if (ins->op == _PyJIT_OP_obj_LoadField &&
            ins->field == _PyJIT_FIELD_Tuple_size && ins->nargs == 1 &&
            _PyJitIR_Operands(iir, ins)[0] == (_PyJitRef)ctx->to_k) {
            *ins = (_PyJitIns){
                .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_SIZE,
                .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT,
                .imm = (int64_t)ctx->n,
            };
        }
    }
    for (int i = 0; i < ctx->n; i++) {
        _PyJitIns *ins = &iir->ins[ctx->init_k[i]];
        _PyJitRef *a = &iir->operands[ins->args];
        a[0] = a[1];
        ins->op = _PyJIT_OP_trace_TplStore;
        ins->rep = _PyJIT_REP_NONE;
        ins->nargs = 1;
        ins->own = _PyJIT_OWN_NONE;
        ins->keeper = _PyJIT_NO_REF;
        ins->snap = _PyJIT_NO_SNAP;
        ins->field = _PyJIT_FIELD_COUNT;
        ins->imm = (int64_t)elem_tpl[i];
    }
}

/* ---- Adapter 2: List Parse + Cold Materialization + Producer Rewrite ---- */

static int
mj_pea_list_find_slot_stores(const _PyJitIR *ir, int32_t slot_k,
                             uint32_t end_k, int n, int32_t *store_k)
{
    for (int i = 0; i < MJ_PEA_MAX_ELEMS; i++) store_k[i] = -1;
    if (slot_k < 0 || (uint32_t)slot_k >= end_k ||
        ir->ins[slot_k].op != _PyJIT_OP_trace_Slot ||
        ir->ins[slot_k].imm != (int64_t)n * 8) {
        return 0;
    }
    int first_store = -1;
    for (uint32_t k = (uint32_t)slot_k + 1; k < end_k; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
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
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl) ||
            ins->op == _PyJIT_OP_own_Close || ins->op == _PyJIT_OP_own_Dup ||
            _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL ||
            (ins->op == _PyJIT_OP_trace_TplStore && ins->imm != ok_pslot)) {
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
    const MJBlock *P = &m->blocks[prod_bid];
    int32_t dag[MJ_PEA_MAX_EXTRA_EXCL];
    int ndag = 0;
    int32_t list_init_bid = (int32_t)prod_bid;
    int32_t empty_bid = -1;
    int reached_ok = 0;

    if (P->term == MJ_TERM_JUMP) {
        list_init_bid = P->succ[0];
        if (list_init_bid < 0 || (uint32_t)list_init_bid == prod_bid ||
            list_init_bid == ok_bid || m->blocks[list_init_bid].is_cold) {
            return 0;
        }
        for (uint16_t g = 0; g < P->nguards; g++) {
            int32_t gt = P->guard_targets[g];
            if (gt < 0 || gt == slow_bid || !m->blocks[gt].is_cold) continue;
            const MJBlock *eb = &m->blocks[gt];
            if (eb->term == MJ_TERM_JUMP && eb->succ[0] == list_init_bid) {
                int guards_ok = 1;
                for (uint16_t eg = 0; eg < eb->nguards; eg++) {
                    if (eb->guard_targets[eg] != slow_bid) { guards_ok = 0; break; }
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
    else if (P->term == MJ_TERM_BRANCH) {
        for (int si = 0; si < 2; si++) {
            int32_t s = P->succ[si];
            if (s < 0 || (uint32_t)s == prod_bid || s == slow_bid) return 0;
            if (s == ok_bid) {
                reached_ok = 1;
            }
            else if (!mj_pea_bid_in_list(dag, ndag, s)) {
                if (ndag >= MJ_PEA_MAX_EXTRA_EXCL) return 0;
                dag[ndag++] = s;
            }
        }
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
        const MJBlock *blk = &m->blocks[b];
        if (blk->nguards != 0 ||
            (blk->term != MJ_TERM_JUMP && blk->term != MJ_TERM_BRANCH) ||
            !mj_pea_list_ir_is_pure_init(blk->ir, ok_pslot)) {
            return 0;
        }
        int nsucc = (blk->term == MJ_TERM_JUMP) ? 1 : 2;
        for (int si = 0; si < nsucc; si++) {
            int32_t s = blk->succ[si];
            if (s < 0 || (uint32_t)s == prod_bid || s == slow_bid ||
                s == empty_bid) {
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
        const MJBlock *ub = &m->blocks[dag[u]];
        int nsucc = (ub->term == MJ_TERM_JUMP) ? 1 : 2;
        for (int si = 0; si < nsucc; si++) {
            int32_t s = ub->succ[si];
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
        if (!m->blocks[dag[i]].is_cold) {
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
    const MJBlock *P = &m->blocks[prod_bid];
    if (P->is_cold ||
        (P->term != MJ_TERM_JUMP && P->term != MJ_TERM_BRANCH)) {
        return 0;
    }
    int32_t slow_bid = -1;
    for (uint16_t g = 0; g < P->nguards; g++) {
        int32_t gt = P->guard_targets[g];
        if (gt < 0 || !m->blocks[gt].is_cold) continue;
        const MJBlock *sb = &m->blocks[gt];
        if (sb->term == MJ_TERM_CASES &&
            sb->u.cases.call_op == _PyJIT_OP_obj_BuildList &&
            sb->u.cases.ncases == 2 && sb->u.cases.call_nargs == 2 &&
            !sb->u.cases.drain_after) {
            slow_bid = gt;
            break;
        }
    }
    if (slow_bid < 0) return 0;
    const MJBlock *SB = &m->blocks[slow_bid];
    int32_t ok_bid = SB->succ[0];
    if (ok_bid < 0 || (uint32_t)ok_bid == prod_bid ||
        m->blocks[ok_bid].is_cold || ctx->is_entry_blk[ok_bid]) {
        return 0;
    }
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
                                      ctx->init_k)) {
        return 0;
    }
    int saw_ok_store = 0;
    for (uint32_t k = (uint32_t)tpl_k + 1; k < pir->nins; k++) {
        const _PyJitIns *ins = &pir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(pir, ins, &sl) ||
            ins->op == _PyJIT_OP_own_Close || ins->op == _PyJIT_OP_own_Dup ||
            _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL) {
            return 0;
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            int32_t gt = P->guard_targets[ins->snap];
            if (gt != slow_bid && (empty_bid < 0 || gt != empty_bid)) return 0;
        }
        if (ins->op == _PyJIT_OP_trace_TplStore) {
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
    ctx->err_bid = SB->succ[1];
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
    if (n < 1 || n > MJ_PEA_MAX_ELEMS || ok_bid < 0 ||
        (uint32_t)ok_bid == prod_bid || m->blocks[ok_bid].is_cold ||
        ok_pslot < 0 || ok_pslot >= 64 ||
        ctx->pred_count[ok_bid] != 1 || ctx->is_entry_blk[ok_bid] ||
        !mj_pea_list_find_slot_stores(P->ir, (int32_t)sref, P->ir->nins,
                                      (int)n, ctx->init_k)) {
        return 0;
    }
    ctx->prod_bid = prod_bid;
    ctx->n_extra_excl = 0;
    ctx->init_bid = (uint32_t)ok_bid;
    ctx->err_bid = P->succ[1];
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
    if (m->max_tpl_slots + (uint32_t)ctx->n + 2 > MJ_EBB_MAX_TPL) return 0;

    const MJBlock *I = &m->blocks[ctx->init_bid];
    const _PyJitIR *ir = I->ir;
    int32_t lw_k = -1, pub_k = -1;
    uint8_t loc_kind = MJ_PEA_LOC_NONE;
    int16_t loc_idx = -1;
    uint64_t cslot_mask = 0;
    int64_t cslot_val[MJ_DOM_MAX_SLOTS];
    memset(cslot_val, 0, sizeof(cslot_val));

    for (uint32_t k = 0; k < ir->nins && pub_k < 0; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        if (lw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) return 0;
        if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == ctx->res_slot) {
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
            if (lw_k >= 0 && a[j] == (_PyJitRef)lw_k) return 0;
        }
        if (_PyMethodJit_OpCanWriteFrameSlots(ins)) cslot_mask = 0;
    }
    if (lw_k < 0 || pub_k < 0) return 0;
    if (mj_ref_used_by_term(I, (_PyJitRef)lw_k)) return 0;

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
        int32_t orig_tgt = ge->exit_tgt;
        if (ge->close_only) {
            int32_t cbid = mj_pea_emit_close_only_stub(
                m, ctx->n, all_mask, elem_tpl, -1, orig_tgt);
            if (cbid < 0) return -1;
            mj_pea_patch_exit_edge(m, ge, cbid);
            continue;
        }
        if (raise_tgt < 0 &&
            mj_pea_make_raise_tgt(m, ctx->err_bid, ctx->raise_word, &raise_tgt) < 0) {
            return -1;
        }
        int32_t build_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t store_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (build_bid < 0 || store_bid < 0) return -1;

        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, build_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef slot = _PyMethodJit_BeEmitOp(
            &bbe, _PyJIT_OP_trace_Slot, _PyJIT_REP_PTR, 0,
            (int64_t)ctx->n * 8, NULL, 0);
        _PyJitRef z = _PyMethodJit_BeConst(&bbe, _PyJIT_REP_WORD, 0);
        for (int i = 0; i < ctx->n; i++) {
            _PyJitRef ev = _PyMethodJit_BeLoadTpl(&bbe, elem_tpl[i], _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(&bbe, elem_tpl[i], z);
            _PyMethodJit_BeStoreOwnedAtOff(&bbe, slot, (int64_t)i * 8, ev);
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
        mj_pea_emit_store_with_aliases(&sbe, ge, lw);
        m->blocks[store_bid].term = MJ_TERM_JUMP;
        m->blocks[store_bid].succ[0] = orig_tgt;
        if (m->failed) return -1;
        mj_pea_patch_exit_edge(m, ge, build_bid);
    }
    return 0;
}

static void
mj_pea_list_rewrite_producer(MJPeaCtx *ctx, const uint16_t *elem_tpl)
{
    MJMethod *m = ctx->m;
    MJBlock *P = &m->blocks[ctx->prod_bid];
    _PyJitIR *pir = P->ir;
    mj_erase_ins(pir, (uint32_t)ctx->slot_k);
    for (int i = 0; i < ctx->n; i++) {
        _PyJitIns *ins = &pir->ins[ctx->init_k[i]];
        _PyJitRef *a = &pir->operands[ins->args];
        a[0] = a[1];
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
    _PyMethodOpt_BlockSetTermJump(m, (int32_t)ctx->prod_bid,
                                  (int32_t)ctx->init_bid);

    MJBlock *I = &m->blocks[ctx->init_bid];
    I->ir->ins[ctx->tw_k] = (_PyJitIns){
        .op = _PyJIT_OP_trace_Const, .rep = _PyJIT_REP_WORD,
        .own = _PyJIT_OWN_NONE, .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP, .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    if (ctx->init_loc_kind == MJ_PEA_LOC_TPL) {
        mj_erase_ins(I->ir, (uint32_t)ctx->pub_k);
    }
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
    for (int hop = 0; hop < 8 && cur >= 0 && (uint32_t)cur < m->nblocks; hop++) {
        const _PyJitIR *ir = m->blocks[cur].ir;
        for (int32_t k = (int32_t)ir->nins - 1; k >= 0; k--) {
            const _PyJitIns *ins = &ir->ins[k];
            int sl = -1;
            _PyJitRef vr = _PyJIT_NO_REF;
            if (cls_loc_kind == MJ_PEA_LOC_FRAME &&
                mj_is_cur_frame_slot_store(ir, ins, &sl) && sl == cls_loc_idx) {
                vr = _PyJitIR_Operands(ir, ins)[1];
            }
            else if (cls_loc_kind == MJ_PEA_LOC_TPL &&
                     ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
                     ins->imm == cls_loc_idx) {
                vr = _PyJitIR_Operands(ir, ins)[0];
            }
            if (vr != _PyJIT_NO_REF) {
                if (vr < (uint32_t)k && ir->ins[vr].op == _PyJIT_OP_own_Dup &&
                    ir->ins[vr].nargs == 1) {
                    vr = _PyJitIR_Operands(ir, &ir->ins[vr])[0];
                }
                if (vr >= (uint32_t)k || ir->ins[vr].op != _PyJIT_OP_trace_Const) {
                    return NULL;
                }
                return mj_pea_type_from_const_word(ir->ins[vr].imm,
                                                   expected_tv, out_k,
                                                   out_is_slots);
            }
            if (cls_loc_kind == MJ_PEA_LOC_FRAME &&
                _PyMethodJit_OpCanWriteFrameSlots(ins)) {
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
mj_pea_find_enclosing_loop_hdr(const MJMethod *m, const MJDomTree *dt,
                               uint32_t prod_bid, uint32_t init_bid)
{
    int32_t best = -1;
    int32_t best_rpo = -1;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->is_cold || !dt->reach[bi]) {
            continue;
        }
        if (b->term != MJ_TERM_JUMP_WARM && b->term != MJ_TERM_JUMP) {
            continue;
        }
        int32_t h = b->succ[0];
        if (h < 0 || (uint32_t)h >= m->nblocks || m->blocks[h].is_cold) {
            continue;
        }
        /* For plain MJ_TERM_JUMP, require strict backedge via RPO; for
         * MJ_TERM_JUMP_WARM, it is by construction a loop backedge. */
        if (b->term == MJ_TERM_JUMP && dt->rpo_idx[h] >= dt->rpo_idx[bi]) {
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
    const MJBlock *P = &m->blocks[prod_bid];
    if (P->is_cold || P->term != MJ_TERM_ALLOC_INIT) return 0;
    int32_t init_bid = P->succ[0];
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
    _PyJitRef cls_w = _PyJitIR_Operands(pir, &pir->ins[cls_ref])[0];
    if (expected_tv == 0 || cls_w >= cls_ref) return 0;

    int k_slots = 0;
    uint8_t is_slots = 0;
    PyTypeObject *tp = NULL;
    uint8_t cls_loc_kind = MJ_PEA_LOC_NONE;
    int16_t cls_loc_idx = -1;
    int fn_slot = -1;
    if (mj_is_cur_frame_slot_load(pir, &pir->ins[cls_w], &fn_slot) &&
        fn_slot >= 0 && fn_slot < MJ_DOM_MAX_SLOTS) {
        cls_loc_kind = MJ_PEA_LOC_FRAME;
        cls_loc_idx = (int16_t)fn_slot;
        tp = mj_pea_resolve_const_type(m, ctx->dt, prod_bid, cls_loc_kind,
                                       cls_loc_idx, expected_tv, &k_slots,
                                       &is_slots);
    }
    else if (pir->ins[cls_w].op == _PyJIT_OP_trace_TplLoad &&
             pir->ins[cls_w].imm >= 0 && pir->ins[cls_w].imm < 64) {
        cls_loc_kind = MJ_PEA_LOC_TPL;
        cls_loc_idx = (int16_t)pir->ins[cls_w].imm;
        tp = mj_pea_resolve_const_type(m, ctx->dt, prod_bid, cls_loc_kind,
                                       cls_loc_idx, expected_tv, &k_slots,
                                       &is_slots);
    }
    else if (pir->ins[cls_w].op == _PyJIT_OP_trace_Const) {
        tp = mj_pea_type_from_const_word(pir->ins[cls_w].imm, expected_tv,
                                         &k_slots, &is_slots);
    }
    else if (pir->ins[cls_w].op == _PyJIT_OP_own_Dup && pir->ins[cls_w].nargs == 1) {
        _PyJitRef c0 = _PyJitIR_Operands(pir, &pir->ins[cls_w])[0];
        if (c0 < cls_w && pir->ins[c0].op == _PyJIT_OP_trace_Const) {
            tp = mj_pea_type_from_const_word(pir->ins[c0].imm, expected_tv,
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
    if (tp == NULL || m->max_tpl_slots + (uint32_t)k_slots + 3 > MJ_EBB_MAX_TPL) {
        return 0;
    }

    const _PyJitIR *iir = m->blocks[init_bid].ir;
    int32_t tw_k = -1, dup_k = -1, fn_pub_k = -1, vslot_k = -1, old_cls_close_k = -1;
    uint8_t init_loc_kind = MJ_PEA_LOC_NONE;
    int16_t init_loc_idx = -1, vslot_tpl = -1;
    for (uint32_t k = 0; k < iir->nins && (fn_pub_k < 0 || vslot_k < 0); k++) {
        const _PyJitIns *ins = &iir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(iir, ins);
        if (tw_k >= 0 && ins->snap != _PyJIT_NO_SNAP) return 0;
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
        if (dup_k >= 0 && ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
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
                ? (mj_is_cur_frame_slot_load(iir, &iir->ins[a[0]], &osl) &&
                   osl == init_loc_idx)
                : (iir->ins[a[0]].op == _PyJIT_OP_trace_TplLoad &&
                   iir->ins[a[0]].imm == init_loc_idx);
            if (is_cls_load) {
                old_cls_close_k = (int32_t)k;
                continue;
            }
        }
        if (tw_k >= 0 && ins->op == _PyJIT_OP_trace_TplStore && ins->nargs == 1 &&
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
    ctx->err_bid = P->succ[1];
    ctx->tp = tp;
    ctx->is_slots_type = is_slots;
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
mj_pea_inst_make_mat_oom_tgt(MJMethod *m, int32_t mat_bid, int k_slots,
                             const uint16_t *attr_tpl, uint16_t cls_tpl)
{
    int32_t cloned = mj_pea_clone_block(m, (uint32_t)mat_bid);
    if (cloned < 0) return -1;
    MJBlock *cb = &m->blocks[cloned];
    cb->is_cold = 1;
    const MJMatDesc *orig_md = cb->u.materialize.desc;
    MJMatDesc *oom_md = _PyJitZone_Alloc(&m->zone, sizeof(*oom_md));
    if (oom_md == NULL) { m->failed = 1; return -1; }
    *oom_md = *orig_md;
    oom_md->flags = (uint8_t)((orig_md->flags & ~MJ_MAT_F_MISS) | MJ_MAT_F_RAISE);
    oom_md->raise_entry = 0;
    cb->u.materialize.desc = oom_md;
    return mj_pea_emit_close_only_stub(
        m, k_slots, (uint8_t)((1u << k_slots) - 1u), attr_tpl,
        (int32_t)cls_tpl, cloned);
}

static int
mj_pea_exit_same_mat_stub(const MJPeaExit *a, const MJPeaExit *b)
{
    if (a->exit_tgt != b->exit_tgt || a->close_only != b->close_only ||
        a->loc_kind != b->loc_kind || a->loc_idx != b->loc_idx ||
        a->alias_live != b->alias_live || a->alias_owned != b->alias_owned ||
        a->cur_shape != b->cur_shape || a->filled_mask != b->filled_mask ||
        a->norder != b->norder)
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
                m, ctx->n, ge->filled_mask, attr_tpl,
                (int32_t)ctx->cls_tpl, orig_tgt);
            if (cbid < 0) return -1;
            stub_bid[ei] = cbid;
            mj_pea_patch_exit_edge(m, ge, cbid);
            continue;
        }
        int32_t mat_tgt = -1;
        int32_t oom_chain_tgt = -1;
        if (orig_tgt >= 0) {
            const MJBlock *ob = &m->blocks[orig_tgt];
            if (ob->term == MJ_TERM_MATERIALIZE) {
                mat_tgt = orig_tgt;
            }
            else if (ob->term == MJ_TERM_JUMP && ob->succ[0] >= 0 &&
                     m->blocks[ob->succ[0]].term == MJ_TERM_MATERIALIZE) {
                if (m->blocks[ob->succ[0]].u.materialize.desc->flags & MJ_MAT_F_RAISE) {
                    oom_chain_tgt = orig_tgt;
                }
                else {
                    mat_tgt = ob->succ[0];
                }
            }
            else if (ob->is_cold && ob->term == MJ_TERM_CASES &&
                     ob->u.cases.ncases == 2 &&
                     ob->u.cases.call_op == _PyJIT_OP_call_CValue1 &&
                     ob->succ[1] >= 0 && m->blocks[ob->succ[1]].is_cold) {
                int32_t cur = ob->succ[1];
                for (int hops = 0; hops < 4 && cur >= 0 &&
                     (uint32_t)cur < m->nblocks && m->blocks[cur].is_cold;
                     hops++) {
                    const MJBlock *cb = &m->blocks[cur];
                    if (cb->term == MJ_TERM_EXIT_RAISE ||
                        (cb->term == MJ_TERM_MATERIALIZE &&
                         (cb->u.materialize.desc->flags & MJ_MAT_F_RAISE))) {
                        oom_chain_tgt = ob->succ[1];
                        break;
                    }
                    if (cb->term != MJ_TERM_JUMP) break;
                    cur = cb->succ[0];
                }
            }
        }
        int32_t exit_oom = -1;
        if (oom_chain_tgt >= 0) {
            exit_oom = mj_pea_emit_close_only_stub(
                m, ctx->n, (uint8_t)((1u << ctx->n) - 1u), attr_tpl,
                (int32_t)ctx->cls_tpl, oom_chain_tgt);
            if (exit_oom < 0) return -1;
        }
        else if (mat_tgt >= 0) {
            exit_oom = mj_pea_inst_make_mat_oom_tgt(
                m, mat_tgt, ctx->n, attr_tpl, ctx->cls_tpl);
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
                    (int32_t)ctx->cls_tpl, raise_tgt);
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
        int32_t alloc_bid = _PyMethodJit_NewBlock(m, -1, 1);
        int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (alloc_bid < 0 || init_bid < 0) return -1;

        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, alloc_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef fn_c = _PyMethodJit_BeConst(
            &abe, _PyJIT_REP_PTR,
            (int64_t)(uintptr_t)(void (*)(void))(
                ctx->is_slots_type ? mj_pea_alloc_slots_instance
                                   : mj_pea_alloc_shaped_instance));
        _PyJitRef tp_c = _PyMethodJit_BeLoadTpl(&abe, ctx->cls_tpl, _PyJIT_REP_WORD);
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
        ab->succ[1] = exit_oom;

        MJBlockEmit ibe;
        _PyMethodJit_BeInit(&ibe, m, init_bid, 0, MJ_FRAME_LIVE, NULL);
        _PyJitRef ow = _PyMethodJit_BeLoadTpl(&ibe, mat_slot, _PyJIT_REP_WORD);
        _PyJitRef oo = _PyMethodJit_BeEmitUnary(
            &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, ow);
        _PyJitRef z = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_WORD, 0);
        int64_t mat_attr0 = ctx->is_slots_type
            ? (int64_t)sizeof(PyObject) : MJ_PEA_INST_ATTR0_OFF;
        for (int i = 0; i < ctx->n; i++) {
            if (!(ge->filled_mask & (1u << i))) continue;
            _PyJitRef av = _PyMethodJit_BeLoadTpl(&ibe, attr_tpl[i], _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreTpl(&ibe, attr_tpl[i], z);
            _PyMethodJit_BeStoreOwnedAtOff(
                &ibe, oo, mat_attr0 + (int64_t)i * MJ_PEA_INST_SLOT_STRIDE, av);
        }
        mj_pea_emit_store_with_aliases(&ibe, ge, ow);
        _PyJitRef cls_v = _PyMethodJit_BeLoadTpl(&ibe, ctx->cls_tpl, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreTpl(&ibe, ctx->cls_tpl, z);
        _PyMethodJit_BeCloseEx(&ibe, cls_v, 1);
        m->blocks[init_bid].term = MJ_TERM_JUMP;
        m->blocks[init_bid].succ[0] = orig_tgt;
        if (m->failed) return -1;
        stub_bid[ei] = alloc_bid;
        mj_pea_patch_exit_edge(m, ge, alloc_bid);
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
        slot_tpl[i] = (uint16_t)(m->max_tpl_slots++);
    }
    int has_any_cg = 0;
    for (int i = 0; i < ctx->nblks; i++) {
        if (ctx->blks[i].has_close_guard) {
            has_any_cg = 1;
            break;
        }
    }
    uint16_t mat_slot = (ctx->kind != MJ_PEA_KIND_TUPLE || ctx->nexits > 0 || has_any_cg)
        ? (uint16_t)(m->max_tpl_slots++) : 0;
    if (ctx->kind == MJ_PEA_KIND_INST) {
        ctx->cls_tpl = (uint16_t)(m->max_tpl_slots++);
    }
    uint8_t transferred_mask = (ctx->kind == MJ_PEA_KIND_TUPLE)
        ? mj_pea_tuple_transferred_mask(ctx) : 0;

    if (ctx->kind == MJ_PEA_KIND_TUPLE) {
        mj_pea_tuple_rewrite_producer(ctx, slot_tpl);
    }
    else if (ctx->kind == MJ_PEA_KIND_LIST) {
        mj_pea_list_rewrite_producer(ctx, slot_tpl);
    }
    else {
        _PyMethodOpt_BlockSetTermJump(m, (int32_t)ctx->prod_bid,
                                      (int32_t)ctx->init_bid);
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
    m->pea_tuples_sunk++;
    return 1;
}

static inline int
mj_pea_is_cand_block(const MJMethod *m, MJPeaKind kind, uint32_t bi)
{
    const MJBlock *b = &m->blocks[bi];
    if (b->is_cold) return 0;
    if (kind == MJ_PEA_KIND_TUPLE) {
        return b->term == MJ_TERM_CASES &&
               b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple;
    }
    if (kind == MJ_PEA_KIND_INST) {
        return b->term == MJ_TERM_ALLOC_INIT;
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
    return 0;
}

static int
mj_pea_has_cand(const MJMethod *m, MJPeaKind kind)
{
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (mj_pea_is_cand_block(m, kind, bi)) {
            return 1;
        }
    }
    return 0;
}

static int
mj_pea_try_sink_at(MJMethod *m, const MJDomTree *dt, int nfixed,
                   const uint32_t *pred_count, const uint8_t *is_entry_blk,
                   MJPeaKind kind, uint32_t bi)
{
    MJPeaCtx ctx;
    memset(&ctx, 0, offsetof(MJPeaCtx, blks));
    ctx.nblks = 0;
    ctx.nexits = 0;
    ctx.kind = kind;
    ctx.m = m;
    ctx.dt = dt;
    ctx.nfixed = nfixed;
    ctx.pred_count = pred_count;
    ctx.is_entry_blk = is_entry_blk;

    int parsed = (kind == MJ_PEA_KIND_TUPLE) ? mj_pea_tuple_parse_init(&ctx, bi)
               : (kind == MJ_PEA_KIND_LIST)  ? mj_pea_list_parse_init(&ctx, bi)
                                             : mj_pea_inst_parse_init(&ctx, bi);
    if (!parsed) return 0;

    uint32_t start_k = (kind == MJ_PEA_KIND_INST)
        ? (uint32_t)(ctx.pub_k > ctx.vslot_k ? ctx.pub_k : ctx.vslot_k) + 1u
        : (uint32_t)ctx.pub_k + 1u;
    MJPeaBlkState init_st;
    memset(&init_st, 0, sizeof(init_st));
    init_st.loc_kind = ctx.init_loc_kind;
    init_st.loc_idx = ctx.init_loc_idx;
    if (kind == MJ_PEA_KIND_INST) {
        init_st.alias_live = 1u;
        init_st.alias_owned = 1u;
        init_st.alias_kind[0] = MJ_PEA_LOC_TPL;
        init_st.alias_idx[0] = ctx.vslot_tpl;
    }
    else {
        init_st.cslot_mask = ctx.init_cslot_mask;
        memcpy(init_st.cslot_val, ctx.init_cslot_val, sizeof(init_st.cslot_val));
    }
    if (!mj_pea_add_blk(&ctx, ctx.init_bid, start_k, &init_st, 0)) return 0;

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
     * Previously recorded ctx.exits stay valid across revisits because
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
        for (int idx = 0; idx < ctx.nblks; idx++) {
            MJPeaBlk *rb = &ctx.blks[idx];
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
            uint32_t nins = m->blocks[rb->bid].ir->nins;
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
            if (!mj_pea_classify_block(&ctx, rb, tag, ic, cv,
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
    if (!mj_pea_verify_region(&ctx)) return 0;
    return mj_pea_commit(&ctx);
}

static int
mj_pea_run_pass(MJMethod *m, const MJDomTree *in_dt, int nfixed, MJPeaKind kind)
{
    int any_sunk = 0;
    for (int round = 0; round < 16; round++) {
        if (!mj_pea_has_cand(m, kind)) break;
        MJDomTree local_dt;
        const MJDomTree *dt = (round == 0 && in_dt != NULL &&
                               in_dt->loop_hdr != NULL &&
                               in_dt->idom[in_dt->root] >= 0) ? in_dt : NULL;
        if (dt == NULL) {
            if (_PyMethodOpt_DomBuild(m, &local_dt,
                                      MJ_DOM_F_LOOPS | MJ_DOM_F_IDOM) <= 0) {
                break;
            }
            dt = &local_dt;
        }
        uint32_t nb = m->nblocks;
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
            int r = mj_pea_try_sink_at(m, dt, nfixed, pred_count, is_entry_blk,
                                       kind, bi);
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

static void
mj_scan_tuple_ops(const MJMethod *m, MJPassCtx *ctx)
{
    int hp = 0, ha = 0, ht = 0;
    for (uint32_t bi = 0; bi < m->nblocks && !(hp && ha && ht); bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->is_cold) {
            continue;
        }
        if (!ha && b->term == MJ_TERM_CASES &&
            b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple) {
            ha = 1;
            hp = 1;
        }
        else if (!hp && b->term == MJ_TERM_ALLOC_INIT) {
            hp = 1;
        }
        else if (!hp && b->term == MJ_TERM_CASES &&
                 b->u.cases.call_op == _PyJIT_OP_obj_BuildList) {
            hp = 1;
        }
        else if (!hp && (b->term == MJ_TERM_BRANCH || b->term == MJ_TERM_JUMP) &&
                 b->nguards >= 2) {
            for (uint16_t g = 0; g < b->nguards; g++) {
                int32_t gt = b->guard_targets[g];
                if (gt >= 0 && m->blocks[gt].is_cold &&
                    m->blocks[gt].term == MJ_TERM_CASES &&
                    m->blocks[gt].u.cases.call_op == _PyJIT_OP_obj_BuildList) {
                    hp = 1;
                    break;
                }
            }
        }
        if (!ht) {
            const _PyJitIR *ir = b->ir;
            for (uint32_t k = 0; k < ir->nins; k++) {
                if (ir->ins[k].op == _PyJIT_OP_obj_TupleTrack) {
                    ht = 1;
                    break;
                }
            }
        }
    }
    ctx->tuple_scanned = 1;
    ctx->has_pea_cand = (uint8_t)hp;
    ctx->has_alloc_tuple = (uint8_t)ha;
    ctx->has_tuple_track = (uint8_t)ht;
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
        if (c1 == NULL || c2 == NULL) {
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
    const MJBlock *b = &m->blocks[bi];
    int32_t err_bid = b->succ[2];
    if (err_bid < 0 || (uint32_t)err_bid >= m->nblocks ||
        !m->blocks[err_bid].is_cold) {
        return 0;
    }
    const MJBlock *eb = &m->blocks[err_bid];
    if (eb->term == MJ_TERM_EXIT_RAISE && eb->u.exit_raise.word < m->nwords) {
        uint32_t w = eb->u.exit_raise.word;
        if (b->py_word == (int32_t)w) {
            *out_word = w;
            *out_slow_bid = -1;
            return 1;
        }
        /* Check every hot predecessor of `bi` is at the same py_word `w` with
         * no frame-slot writes or closes (e.g. FbHeader.counter tick block). */
        int found_hot_pred = 0;
        for (uint32_t pi = 0; pi < m->nblocks; pi++) {
            const MJBlock *pb = &m->blocks[pi];
            if (pb->is_cold) {
                continue;
            }
            int targets_bi = 0;
            int nsucc = _PyMethodOpt_BlockTermNSucc(pb);
            for (int si = 0; si < nsucc && !targets_bi; si++) {
                if (pb->succ[si] == (int32_t)bi) {
                    targets_bi = 1;
                }
            }
            for (uint16_t g = 0; g < pb->nguards && !targets_bi; g++) {
                if (pb->guard_targets[g] == (int32_t)bi) {
                    targets_bi = 1;
                }
            }
            if (!targets_bi) {
                continue;
            }
            found_hot_pred = 1;
            if (pb->py_word != (int32_t)w) {
                return 0;
            }
            const _PyJitIR *pir = pb->ir;
            for (uint32_t k = 0; k < pir->nins; k++) {
                const _PyJitIns *ins = &pir->ins[k];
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
    else if (eb->term == MJ_TERM_MATERIALIZE) {
        /* Inlined callee: reuse a compatible non-raise MJ_TERM_MATERIALIZE exit
         * from every hot predecessor's counter/guard cold path, verifying exact
         * frame-chain, resume_cw, ownership, and template-layout match. */
        const MJMatDesc *ref_md = eb->u.materialize.desc;
        if (ref_md == NULL) {
            return 0;
        }
        int found_hot_pred = 0;
        int32_t found_mat = -1;
        for (uint32_t pi = 0; pi < m->nblocks; pi++) {
            const MJBlock *pb = &m->blocks[pi];
            if (pb->is_cold) continue;
            int targets_bi = 0;
            int nsucc = _PyMethodOpt_BlockTermNSucc(pb);
            for (int si = 0; si < nsucc && !targets_bi; si++) {
                if (pb->succ[si] == (int32_t)bi) targets_bi = 1;
            }
            for (uint16_t g = 0; g < pb->nguards && !targets_bi; g++) {
                if (pb->guard_targets[g] == (int32_t)bi) targets_bi = 1;
            }
            if (!targets_bi) continue;
            found_hot_pred = 1;
            if (pb->nguards == 0) return 0;
            const _PyJitIR *pir = pb->ir;
            for (uint32_t k = 0; k < pir->nins; k++) {
                const _PyJitIns *ins = &pir->ins[k];
                int sl = -1;
                if (mj_is_cur_frame_slot_store(pir, ins, &sl) ||
                    ins->op == _PyJIT_OP_trace_TplStore ||
                    ins->op == _PyJIT_OP_own_Close ||
                    (_PyJit_Ops[ins->op].effects &
                     (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_raises |
                      _PyJIT_EFFECT_releases)) != 0)
                {
                    return 0;
                }
            }
            int32_t pred_mat = -1;
            for (uint16_t g = 0; g < pb->nguards; g++) {
                int32_t gt = pb->guard_targets[g];
                if (gt < 0 || (uint32_t)gt >= m->nblocks) continue;
                const MJBlock *gb = &m->blocks[gt];
                if (gb->is_cold && gb->term == MJ_TERM_MATERIALIZE &&
                    mj_pea_mat_desc_compatible_for_nonraise(
                        gb->u.materialize.desc, ref_md))
                {
                    pred_mat = gt;
                    break;
                }
                if (gb->is_cold && gb->term == MJ_TERM_JUMP && gb->nguards == 1) {
                    int32_t gt2 = gb->guard_targets[0];
                    if (gt2 >= 0 && (uint32_t)gt2 < m->nblocks &&
                        m->blocks[gt2].is_cold &&
                        m->blocks[gt2].term == MJ_TERM_MATERIALIZE &&
                        mj_pea_mat_desc_compatible_for_nonraise(
                            m->blocks[gt2].u.materialize.desc, ref_md))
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
            *out_word = (b->py_word >= 0) ? (uint32_t)b->py_word : 0u;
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
    /* Do not synthesize raw EXIT_INTERPRET slow-path guard edges when an
     * expanded virtual-iterator loop is active (V55/V59 require every exit
     * from a live viter region to materialize first). */
    for (int vid = 0; vid < m->nviter_loops; vid++) {
        if (m->viters[vid].expanded) {
            return 0;
        }
    }
    int changed = 0;
    uint32_t orig_nb = m->nblocks;
    for (uint32_t bi = 0; bi < orig_nb; bi++) {
        MJBlock *b = &m->blocks[bi];
        if (b->is_cold || b->term != MJ_TERM_CASES ||
            b->u.cases.call_op != _PyJIT_OP_arith_ValueCompareTruth ||
            b->u.cases.ncases != 3 || b->u.cases.call_nargs != 3 ||
            b->succ[0] < 0 || b->succ[1] < 0 || b->succ[2] < 0 ||
            b->ir->nins + 10 >= _PyJIT_MAX_INS ||
            b->nguards + 1 >= MJ_MAX_BLOCK_GUARDS) {
            continue;
        }
        const _PyJitIR *ir = b->ir;
        _PyJitRef rel_ref = b->u.cases.call_args[0];
        _PyJitRef a_ref = b->u.cases.call_args[1];
        _PyJitRef b_ref = b->u.cases.call_args[2];
        if (rel_ref >= ir->nins || a_ref >= ir->nins || b_ref >= ir->nins ||
            ir->ins[rel_ref].op != _PyJIT_OP_trace_Const) {
            continue;
        }
        int64_t rel_val = ir->ins[rel_ref].imm;
        if (rel_val < Py_LT || rel_val > Py_GE) {
            continue;
        }
        /* Skip if either operand is a constant non-numeric object (str/None/bool),
         * and require numeric evidence on at least one operand so polymorphic
         * custom-object TestBranch.Generic (e.g. k == i) stays in-unit. */
        int skip_non_num = 0;
        int has_num_hint = 0;
        _PyJitRef opds[2] = { a_ref, b_ref };
        for (int oi = 0; oi < 2; oi++) {
            const _PyJitIns *oins = &ir->ins[opds[oi]];
            if (oins->op == _PyJIT_OP_trace_Const) {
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
                    (b->always_float_slots & (UINT64_C(1) << osl)) != 0)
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
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if ((ins->op == _PyJIT_OP_obj_StoreField ||
                 ins->op == _PyJIT_OP_obj_InitField) &&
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
        int32_t s_yes = b->succ[0];
        int32_t s_no = b->succ[1];
        if (slow_bid < 0) {
            slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
            if (slow_bid < 0) {
                return -1;
            }
            m->blocks[slow_bid].term = MJ_TERM_EXIT_INTERPRET;
            m->blocks[slow_bid].u.exit.word = exit_word;
        }
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, (int32_t)bi, exit_word, MJ_FRAME_LIVE, NULL);
        _PyJitRef flt_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_val_FloatOperands, _PyJIT_REP_BOOL, a_ref, b_ref);
        _PyJitRef int_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, a_ref, b_ref);
        _PyJitRef num_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, flt_ok, int_ok);
        if (_PyMethodJit_BeEmitGuard(&be, num_ok, slow_bid) < 0) {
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
        b = &m->blocks[bi];
        b->term = MJ_TERM_BRANCH;
        b->u.branch.cond = cmp;
        b->succ[0] = swap_succ ? s_no : s_yes;
        b->succ[1] = swap_succ ? s_yes : s_no;
        for (int si = 2; si < MJ_MAX_CASES; si++) {
            b->succ[si] = -1;
        }
        changed = 1;
    }
    return changed;
}

int
_PyMethodPass_Pea(MJMethod *m, MJPassCtx *ctx)
{
    /* Scan for PEA candidates BEFORE paying for dominator/idom construction:
     * methods with zero alloc candidates skip domtree work altogether. */
    if (!ctx->tuple_scanned) {
        mj_scan_tuple_ops(m, ctx);
    }
    if (!ctx->has_pea_cand || m->code == NULL || m->nblocks < 2) {
        return 0;
    }
    int any_sunk = 0;
    int cmp_changed = mj_pea_lower_scalar_compare_cases(m);
    if (cmp_changed < 0) return -1;
    if (cmp_changed > 0) {
        any_sunk = 1;
    }
    static const MJPeaKind order[3] = {
        MJ_PEA_KIND_TUPLE, MJ_PEA_KIND_INST, MJ_PEA_KIND_LIST
    };
    const MJDomTree *cur_dt = NULL;
    if (!cmp_changed && (ctx->valid_an & MJ_AN_DOM)) {
        int any_kind_cand = 0;
        for (int i = 0; i < 3; i++) {
            if (mj_pea_has_cand(m, order[i])) {
                any_kind_cand = 1;
                break;
            }
        }
        if (any_kind_cand) {
            if (!(ctx->valid_an & MJ_AN_DOM_IDOM)) {
                if (_PyMethodOpt_DomComputeIdom(
                        &ctx->dt, ctx->dt.idom[ctx->dt.root] == -2))
                {
                    ctx->valid_an |= MJ_AN_DOM_IDOM;
                }
                else {
                    ctx->dt.idom[ctx->dt.root] = -1;
                    ctx->valid_an &= ~(uint16_t)(MJ_AN_DOM | MJ_AN_DOM_IDOM);
                }
            }
            if ((ctx->valid_an & (MJ_AN_DOM | MJ_AN_DOM_IDOM)) ==
                (MJ_AN_DOM | MJ_AN_DOM_IDOM))
            {
                cur_dt = &ctx->dt;
            }
        }
    }
    int nfixed = _PyCode_IRFixed(m->code);
    for (int i = 0; i < 3; i++) {
        int r = mj_pea_run_pass(m, cur_dt, nfixed, order[i]);
        if (r < 0) return -1;
        if (r > 0) {
            any_sunk = 1;
            cur_dt = NULL;
        }
    }
    return any_sunk ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
                    : MJ_PASS_UNCHANGED;
}

/* ---- Post-PEA inline lowering for escaping 2/3-tuple alloc & track ---- */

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
    if (n < 1 || n > 4) {
        return 0;
    }
    int32_t ok_bid = b->succ[0];
    int32_t err_bid = b->succ[1];
    int16_t ok_pslot = b->u.cases.payload_slot[0];
    int32_t py_word = b->py_word;
    uint32_t py_w = py_word >= 0 ? (uint32_t)py_word : 0;

    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || init_bid < 0) return -1;
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, py_w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&sbe);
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
    _PyMethodJit_BeInit(&be, m, (int32_t)bi, py_w, MJ_FRAME_LIVE, NULL);
    const _PyJitIR *bir = m->blocks[bi].ir;
    for (uint32_t k = 0; k < bir->nins; k++) {
        if (bir->ins[k].op == _PyJIT_OP_trace_Thread) {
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
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, py_w, MJ_FRAME_LIVE, &be, fl_off,
            (int)_Py_MIMALLOC_HEAP_GC, alloc_bytes, is_gc_pop,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, py_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tup = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    int64_t rc_full = mj_pack_refcnt_full(1, _Py_OBJ_HAVE_GC);
#ifdef _Py_NO_GC_HEAD
    static_assert(offsetof(PyObject, ob_gc_bits) == 5,
                  "post-PEA tuple alloc expects ob_gc_bits at byte 5");
    rc_full |= ((int64_t)_PyGC_BITS_UNCOUNTED << 40);
#endif
    _PyMethodJit_BeInitField(
        &ibe, tup, _PyJIT_FIELD_Object_refcnt_full, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeInitField(
        &ibe, tup, _PyJIT_FIELD_Object_type, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyTuple_Type));
    _PyMethodJit_BeInitField(
        &ibe, tup, _PyJIT_FIELD_Tuple_size, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, n));
    _PyMethodJit_BeStoreAtOff(
        &ibe, tup, (int64_t)offsetof(PyTupleObject, ob_hash),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1));
    MJBlock *ib = &m->blocks[init_bid];
    ib->term = MJ_TERM_JUMP;
    ib->succ[0] = ok_bid;
    ib->succ[1] = -1;
    return m->failed ? -1 : 1;
}

static int
mj_pea_split_close_ips(MJMethod *m, MJBlock *b, MJBlock *cont,
                       uint32_t k_track, uint32_t old_nins,
                       const _PyJitRef *map)
{
    if (b->nclose_ips == 0) return 0;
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
        if (cc == NULL) { m->failed = 1; return -1; }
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

enum {
    MJ_TTRACK_UNCOUNTED = 0,
    MJ_TTRACK_COUNTED_ATOMIC = 1,
    MJ_TTRACK_MUST_TRACK = 2,
    MJ_TTRACK_DYNAMIC = 3,
};

static int
mj_classify_tuple_track_item(const _PyJitIR *ir, _PyJitRef ref)
{
    const _PyJitIns *ins = &ir->ins[ref];
    if (_PyMethodOpt_InsResultIsUncounted(ins)) {
        return MJ_TTRACK_UNCOUNTED;
    }
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (ins->op == _PyJIT_OP_trace_Const && ins->rep == _PyJIT_REP_WORD) {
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
        be, o, _PyJIT_FIELD_Object_ob_flags, _PyJIT_REP_I64, -1);
}

static int
mj_emit_tuple_track_and_count_to(MJMethod *m, MJBlockEmit *be, uint32_t py_w,
                                 uint16_t tv_slot, int32_t cont_bid, _PyJitRef tv)
{
#ifdef _Py_NO_GC_HEAD
    static_assert(sizeof(((struct gc_generation *)0)->count) == 4 &&
                  sizeof(((struct gc_generation *)0)->threshold) == 4,
                  "inline tuple track expects 32-bit gen0 count/threshold");
    int32_t cold_track_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (cold_track_bid < 0) {
        return -1;
    }
    MJBlockEmit ctbe;
    _PyMethodJit_BeInit(&ctbe, m, cold_track_bid, py_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ctv = _PyMethodJit_BeLoadTpl(&ctbe, tv_slot, _PyJIT_REP_PTR);
    (void)_PyMethodJit_BeEmitOp(
        &ctbe, _PyJIT_OP_obj_TupleTrack, _PyJIT_REP_NONE, 0, 0, &ctv, 1);
    MJBlock *ctb = be_block(&ctbe);
    ctb->term = MJ_TERM_JUMP;
    ctb->succ[0] = cont_bid;
    ctb->succ[1] = -1;

    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_interp, _PyJIT_REP_PTR, -1);
    int64_t cnt_off = (int64_t)offsetof(
        PyInterpreterState, gc.generations[0].count);
    int64_t thr_off = (int64_t)offsetof(
        PyInterpreterState, gc.generations[0].threshold);
    _PyJitRef thr = _PyMethodJit_BeLoadU32At(be, interp, thr_off);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, thr,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)0x80000000u),
                     cold_track_bid) < 0) {
        return -1;
    }
    _PyJitRef cnt = _PyMethodJit_BeLoadU32At(be, interp, cnt_off);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, cnt, thr,
                     cold_track_bid) < 0) {
        return -1;
    }
    _PyJitRef cnt1 = be_arith_i64(
        be, _PyJIT_OP_arith_Add, cnt,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreU32At(be, interp, cnt_off, cnt1);
#else
    (void)m; (void)py_w;
#endif
    return _PyMethodSpecial_EmitGcTrackFreshTo(be, tv, tv_slot, cont_bid);
}

static int
mj_emit_tuple_track_checks(MJMethod *m, MJBlockEmit *be, uint32_t py_w,
                           uint16_t tv_slot, int32_t cont_bid, _PyJitRef tv,
                           const uint8_t *dyn_idx, const _PyJitRef *dyn_ref,
                           int ndyn, int const_has_counted, int const_must_track)
{
    if (const_must_track) {
        _PyMethodJit_BeStoreTpl(be, tv_slot, tv);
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
        _PyMethodOpt_BlockSetTermJump(m, be->bid, cont_bid);
        return m->failed ? -1 : 0;
    }

    int32_t track_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (track_bid < 0) return -1;
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, m, track_bid, py_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef stv_t = _PyMethodJit_BeLoadTpl(&tbe, tv_slot, _PyJIT_REP_PTR);
    if (mj_emit_tuple_track_and_count_to(m, &tbe, py_w, tv_slot, cont_bid, stv_t) < 0) {
        return -1;
    }

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    int32_t obj_chk_bid[4];
    for (int d = 0; d < ndyn; d++) {
        obj_chk_bid[d] = _PyMethodJit_NewBlock(m, -1, 1);
        if (obj_chk_bid[d] < 0) return -1;
    }

    /* Hot path in `be`: fast-path tuples whose dynamic items are all uncounted
     * (inline int51/float, None/True/False, immortals); on the first counted
     * object item `d`, jump directly to `obj_chk_bid[d]` where item `d` is
     * already known to be a valid non-NULL PyObject*. */
    _PyMethodJit_BeStoreTpl(be, tv_slot, tv);
    _PyJitRef owned_mask = _PyMethodJit_BeConst(
        be, _PyJIT_REP_I64, (int64_t)Py_OWNED_MASK);
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);
    for (int d = 0; d < ndyn; d++) {
        _PyJitRef bits = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, owned_mask, dyn_ref[d]);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, bits, zero,
                         obj_chk_bid[d]) < 0) {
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
    _PyMethodOpt_BlockSetTermJump(m, be->bid, cont_bid);

    /* Per-item counted-object check DAG: inspects each remaining item at most
     * once, leaving atomic objects (str/bytes/heap-int/object) untracked
     * without any C call, and tracking GC objects inline in `track_bid`. */
    for (int d = 0; d < ndyn; d++) {
        MJBlockEmit cbe;
        _PyMethodJit_BeInit(&cbe, m, obj_chk_bid[d], py_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef ctv = _PyMethodJit_BeLoadTpl(&cbe, tv_slot, _PyJIT_REP_PTR);
        _PyJitRef w_d = _PyMethodJit_BeLoadFieldCached(
            &cbe, ctv, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD,
            (int64_t)dyn_idx[d]);
        _PyJitRef fl_d = mj_pea_load_word_ob_flags(&cbe, w_d);
        _PyJitRef gc_d = be_arith_i64(
            &cbe, _PyJIT_OP_arith_And, fl_d,
            _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, (int64_t)_Py_OBJ_HAVE_GC));
        _PyJitRef czero = _PyMethodJit_BeConst(&cbe, _PyJIT_REP_I64, 0);
        if (be_guard_cmp(&cbe, _PyJIT_OP_arith_Eq, gc_d, czero, track_bid) < 0) {
            return -1;
        }
        if (d + 1 < ndyn) {
            _PyJitRef cmask = _PyMethodJit_BeConst(
                &cbe, _PyJIT_REP_I64, (int64_t)Py_OWNED_MASK);
            for (int j = d + 1; j < ndyn; j++) {
                _PyJitRef w_j = _PyMethodJit_BeLoadFieldCached(
                    &cbe, ctv, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD,
                    (int64_t)dyn_idx[j]);
                _PyJitRef bits_j = _PyMethodJit_BeEmitBinop(
                    &cbe, _PyJIT_OP_arith_And, _PyJIT_REP_I64, cmask, w_j);
                if (be_guard_cmp(&cbe, _PyJIT_OP_arith_Ne, bits_j, czero,
                                 obj_chk_bid[j]) < 0) {
                    return -1;
                }
            }
        }
        MJBlock *cb = be_block(&cbe);
        cb->term = MJ_TERM_JUMP;
        cb->succ[0] = cont_bid;
        cb->succ[1] = -1;
    }
#else
    _PyMethodJit_BeStoreTpl(be, tv_slot, tv);
    _PyJitRef bfalse = _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0);
    for (int d = 0; d < ndyn; d++) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, dyn_ref[d]);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, is_obj, bfalse, track_bid) < 0) {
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
    _PyMethodOpt_BlockSetTermJump(m, be->bid, cont_bid);
#endif
    return m->failed ? -1 : 0;
}

static int
lower_post_pea_tuple_track(MJMethod *m, uint32_t bi)
{
    MJBlock *b = &m->blocks[bi];
    if (b->is_cold || b->nguards >= MJ_MAX_BLOCK_GUARDS - 8) return 0;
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
    if (k_track < 0) return 0;
    _PyJitRef tv = _PyJitIR_Operands(ir, &ir->ins[k_track])[0];
    if (tv >= (uint32_t)k_track) return 0;

    _PyJitRef item_ref[_PyJIT_MAX_ARGS];
    for (int i = 0; i < _PyJIT_MAX_ARGS; i++) {
        item_ref[i] = _PyJIT_NO_REF;
    }
    uint32_t seen_mask = 0;
    for (uint32_t k = 0; k < (uint32_t)k_track; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        assert(ins->nargs <= _PyJIT_MAX_ARGS);
        if (ins->op == _PyJIT_OP_obj_InitField &&
            ins->field == _PyJIT_FIELD_Tuple_items && ins->nargs == 2) {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] == tv) {
                if (ins->imm < 0 || ins->imm >= 4 ||
                    a[1] >= (uint32_t)k_track ||
                    ir->ins[a[1]].rep != _PyJIT_REP_WORD) {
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
        int cls = mj_classify_tuple_track_item(ir, item_ref[k]);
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
        ir->ins[k_track].op = _PyJIT_OP_trace_Const;
        ir->ins[k_track].rep = _PyJIT_REP_I64;
        ir->ins[k_track].own = _PyJIT_OWN_NONE;
        ir->ins[k_track].nargs = 0;
        ir->ins[k_track].imm = 0;
        ir->ins[k_track].field = 0;
        ir->ins[k_track].keeper = _PyJIT_NO_REF;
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
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (a[i] < (uint32_t)k_track) live[a[i]] = 1;
        }
        if (ins->keeper != _PyJIT_NO_REF && ins->keeper < (uint32_t)k_track) {
            live[ins->keeper] = 1;
        }
    }
    mark_term_live_refs(b, (uint32_t)k_track, live);

    uint32_t nspills = 0;
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        spill_slot[r] = -1;
        if (!live[r] || _PyJitOp_IsBlockPrelude(ir->ins[r].op)) continue;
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
    uint32_t py_w = py_word >= 0 ? (uint32_t)py_word : 0;
    int32_t cont_bid = _PyMethodJit_NewBlock(m, py_word, 0);
    if (cont_bid < 0) return -1;

    b = &m->blocks[bi];
    ir = b->ir;
    MJBlock *cont = &m->blocks[cont_bid];
    cont->no_ext_entry = 1;

    uint16_t tv_slot = (uint16_t)(m->max_tpl_slots++);
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (!live[r] || _PyJitOp_IsBlockPrelude(ir->ins[r].op)) continue;
        spill_slot[r] = (int16_t)(m->max_tpl_slots++);
    }

    MJBlockEmit cbe;
    _PyMethodJit_BeInit(&cbe, m, cont_bid, py_w, MJ_FRAME_LIVE, NULL);
    for (uint32_t k = 0; k < old_nins; k++) map[k] = _PyJIT_NO_REF;
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (!live[r]) continue;
        const _PyJitIns *ri = &ir->ins[r];
        if (_PyJitOp_IsBlockPrelude(ri->op)) {
            map[r] = _PyJitIR_Emit(cont->ir, ri, NULL);
            if (map[r] == _PyJIT_NO_REF) { m->failed = 1; return -1; }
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
            if (ng < 0) return -1;
            ci.snap = (uint16_t)ng;
        }
        _PyJitRef nr = _PyJitIR_Emit(cont->ir, &ci, ci.nargs ? na : NULL);
        if (nr == _PyJIT_NO_REF) { m->failed = 1; return -1; }
        map[k] = nr;
    }
    cont->term = b->term;
    cont->u = b->u;
    for (int i = 0; i < MJ_MAX_CASES; i++) cont->succ[i] = b->succ[i];
    mj_pea_remap_term_refs(cont, map, old_nins);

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

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, (int32_t)bi, py_w, MJ_FRAME_LIVE, NULL);
    for (uint32_t r = 0; r < (uint32_t)k_track; r++) {
        if (spill_slot[r] >= 0) {
            _PyMethodJit_BeStoreTpl(&be, (uint16_t)spill_slot[r], (_PyJitRef)r);
        }
    }
    if (mj_emit_tuple_track_checks(m, &be, py_w, tv_slot, cont_bid, tv,
                                   dyn_idx, dyn_ref, ndyn,
                                   const_has_counted, const_must_track) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

int
_PyMethodPass_LowerTuple(MJMethod *m, MJPassCtx *ctx)
{
    if (!ctx->tuple_scanned) {
        mj_scan_tuple_ops(m, ctx);
    }
    if ((!ctx->has_alloc_tuple && !ctx->has_tuple_track) ||
        !mj_can_inline_freelist_alloc() || m->nblocks == 0) {
        return 0;
    }
    int changed = 0;
    uint32_t limit = m->nblocks * 8 + 128;
    for (uint32_t bi = 0; bi < m->nblocks && bi < limit; bi++) {
        int r1 = lower_post_pea_alloc_tuple(m, bi);
        if (r1 < 0) return -1;
        if (r1 > 0) changed = 1;
        int r2;
        while ((r2 = lower_post_pea_tuple_track(m, bi)) > 0) {
            changed = 1;
        }
        if (r2 < 0) return -1;
    }
    return changed ? (MJ_PASS_CHANGED_IR | MJ_PASS_CHANGED_CFG)
                   : MJ_PASS_UNCHANGED;
}

#endif  /* _PY_JIT_SUPPORTED */
