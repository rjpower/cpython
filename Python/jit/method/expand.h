/*
 * Template expansion context (WordCtx), compile-time recipe tracking
 * (MJRecipe), and shared emitter helpers connecting expand.c, ebb.c,
 * tpl_analyze.c, and the hand-written specializers (special_*.c).
 *
 * During template expansion, frame-slot writes update Frame.slots[s] eagerly
 * so guard misses and exceptions see canonical frame memory without cross-
 * block shadow state. Small-callee virtual-frame expansion lives in inline.h.
 */

#ifndef Py_JIT_METHOD_EXPAND_H
#define Py_JIT_METHOD_EXPAND_H

#include "pycore_attr_recipe.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_jit_config.h"
#include "jit_ir.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_template.h"
#include "internal.h"

extern int _PyMethodInline_SnapshotFbField(const _PyFbHeader *fb,
                                           uint16_t field, int handler,
                                           int64_t *out_val);

#define MJ_REF_RECIPE _PyJIT_REF_RECIPE_BASE
static_assert(MJ_REF_RECIPE >= _PyJIT_MAX_INS,
              "MJ_REF_RECIPE must not overlap SSA instruction refs");
static_assert(MJ_REF_RECIPE + MAX_RECIPES <= _PyJIT_REF_VFRAME_BASE,
              "MJ_REF_RECIPE range must stay disjoint from vframe sentinels");

/* ---- Word-level template expansion state ---- */

typedef struct {
    uint16_t field[MAX_RECIPE_FIELDS];
    int16_t tpl_slot[MAX_RECIPE_FIELDS];  // -1 until lazily flushed cross-block
    _PyJitRef cur_ref[MAX_RECIPE_FIELDS];
    int32_t cur_bid;
    uint8_t flushed;
    uint8_t rep[MAX_RECIPE_FIELDS];
    int n;
} MJRecipe;

typedef struct {
    MJMethod *m;
    uint32_t w;
    uint32_t wlen;
    const _PyJitTpl *tpl;
    int64_t consts[_PyJIT_TPL_NCONSTS];
    uint64_t opd[_PyJIT_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyJIT_TPL_MAX_OPERANDS];
    uint8_t is_return_arm;
    uint8_t had_effect;
    uint8_t has_drain_cases;
    uint8_t has_end_poll;
    uint8_t force_cold;
    int32_t entry_bid;
    int32_t raw_miss_bid;  /* >= 0 when expanding a cold generic miss fallback */
    int32_t exit_bids[MJ_MAX_TPL_BLOCKS];
    uint32_t exit_words[MJ_MAX_TPL_BLOCKS];
    int nexit_bids;

    /* Per-template-block state */
    int32_t tb_block[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_reach[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_cold[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_pure_miss[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_retired[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_ip_published[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_inline[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_taildup[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_no_standalone[MJ_MAX_TPL_BLOCKS];
    uint16_t tb_preds[MJ_MAX_TPL_BLOCKS];
    int16_t tb_inline_next[MJ_MAX_TPL_BLOCKS];
    int16_t tb_root[MJ_MAX_TPL_BLOCKS];
    int8_t tb_branch_const[MJ_MAX_TPL_BLOCKS]; /* -1: dynamic, 0/1: constant taken edge */

    /* Cross-block template value slots: -1 if local to one block, else 0.. */
    int16_t val_slot[_PyJIT_TPL_MAX_VALUES];
    uint8_t val_rep[_PyJIT_TPL_MAX_VALUES];
    /* Template-level SCCP constant state: 0=undef, 1=const, 2=varying */
    uint8_t val_cstate[_PyJIT_TPL_MAX_VALUES];
    int64_t val_cval[_PyJIT_TPL_MAX_VALUES];
    /* Block-local SSA ref for each template value (reset per template block) */
    _PyJitRef cur_val[_PyJIT_TPL_MAX_VALUES];
    /* Which template value is a compile-time recipe (-1 or 0..nrecipes-1) */
    int8_t val_recipe[_PyJIT_TPL_MAX_VALUES];

    MJRecipe recipes[MAX_RECIPES];
    int nrecipes;

    /* Pending owners from TAKE_HOMES for CLOSE_ITEMS */
    int16_t items_old_slot[MAX_PENDING];
    int nitems_old;

    uint16_t next_slot;

    /* Defer fb.RecordCallTarget past fb.Tick so a due tick that exits to
     * _PyEval_JitInterpret / _PyEval_JitMiss does not double-count the call. */
    uint8_t defer_record_call;
    uint8_t pending_record_call;
    int16_t record_fn_slot;
    int16_t record_fb_slot;

    /* Compile-time pinned feedback for bound .rop templates (_PyJit_BoundTemplates) */
    const void *baked_bound_def;
    const void *baked_binding;
} WordCtx;

/* ---- Shared inline helpers ---- */

static inline MJBlock *
be_block(MJBlockEmit *be)
{
    return &be->m->blocks[be->bid];
}

static inline void
mj_frame_mark_retired(MJBlockEmit *be)
{
    assert(be->frame_phase != MJ_FRAME_RETIRED);
    be->frame_phase = MJ_FRAME_RETIRED;
}

static inline int16_t
alloc_tpl_slot(WordCtx *wc)
{
    int16_t s = (int16_t)wc->next_slot++;
    if (wc->next_slot > wc->m->max_tpl_slots) {
        wc->m->max_tpl_slots = wc->next_slot;
    }
    return s;
}

static inline int
wc_span_slot(const WordCtx *wc, int i, int j)
{
    return tpl_span_slot(wc->tpl, wc->opd, &wc->m->words[wc->w], i, j);
}

static inline int
wc_edge_active(const WordCtx *wc, int bi, const _PyJitTplOp *op, int ei)
{
    if (op->code == _PyJIT_TPL_BRANCH && wc->tb_branch_const[bi] >= 0 &&
        ei != wc->tb_branch_const[bi]) {
        return 0;
    }
    return 1;
}

/* Build-mode-specific inline helpers isolated as clean stubs. */
static inline void
be_debug_clear_retiring_slot(MJBlockEmit *be, int slot)
{
#ifndef NDEBUG
    _PyMethodJit_BeStoreHome(be, slot, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
#else
    (void)be;
    (void)slot;
#endif
}

static inline void
be_debug_clear_retired_consts(MJBlockEmit *be, int nlocals, int nconst,
                              int discard, int skip_discard)
{
#ifndef NDEBUG
    if (nconst > 0) {
        _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        for (int ci = 0; ci < nconst; ci++) {
            _PyMethodJit_BeStoreHome(be, nlocals + ci, zword);
        }
        if (skip_discard) {
            _PyMethodJit_BeStoreHome(be, discard, zword);
        }
    }
#else
    (void)be;
    (void)nlocals;
    (void)nconst;
    (void)discard;
    (void)skip_discard;
#endif
}

static inline int
op_splits_push_head(uint16_t op)
{
#ifdef Py_STATS
    return op == _PyJIT_OP_frame_PushHead;
#else
    (void)op;
    return 0;
#endif
}

/* Pack frame.Allocate zeroing hint into ins->imm:
 *   bits [0..15]:  leading caller-written prefix [0 .. skip)
 *   bits [16..31]: Start.Frame-overwritten hole start (freevars + consts)
 *   bits [32..47]: Start.Frame-overwritten hole end   (const_first + nconst)
 * Hot blocks with constant nslots are lowered inline by the backend
 * (x86_64/method.c:lower_inline_frame_allocate), skipping both ranges. */
static inline int64_t
mj_pack_frame_alloc_hint(int nslots, int skip_slots, const _PyCodeExec *exec)
{
    int skip = (skip_slots > 0 && skip_slots <= nslots) ? skip_slots : 0;
    int hole_start = 0;
    int hole_end = 0;
    if (exec != NULL && exec->code != NULL && exec->nwords > 0 &&
        _PyIR_IsStartWord(exec->words[0]) &&
        (exec->code->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) == 0)
    {
        int nfree = exec->code->co_nfreevars;
        int nconst = (int)exec->nconst;
        int cfirst = (int)exec->const_first;
        int nlocals = exec->code->co_nlocalsplus;
        if ((nconst > 0 || nfree > 0) &&
            (nconst == 0 || cfirst == nlocals))
        {
            int hs = nlocals - nfree;
            int he = nlocals + nconst;
            if (hs >= 0 && he > hs && he <= nslots) {
                hole_start = hs;
                hole_end = he;
            }
        }
    }
    return (int64_t)(uint16_t)skip |
           ((int64_t)(uint16_t)hole_start << 16) |
           ((int64_t)(uint16_t)hole_end << 32);
}

static inline _PyJitRef
be_emit_frame_allocate_hint(MJBlockEmit *be, _PyJitRef tstate,
                            int nslots, int64_t hint)
{
    _PyJitRef alloc_args[2] = {
        tstate,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)nslots),
    };
    return _PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_frame_Allocate, _PyJIT_REP_PTR, 0, hint, alloc_args, 2);
}

static inline _PyJitRef
be_emit_frame_allocate(MJBlockEmit *be, _PyJitRef tstate,
                       int nslots, int skip_slots, const _PyCodeExec *exec)
{
    int64_t hint = mj_pack_frame_alloc_hint(nslots, skip_slots, exec);
    return be_emit_frame_allocate_hint(be, tstate, nslots, hint);
}

static inline int
mj_baked_callee_scalar(const _PyFbCallee *ce, uint16_t field, int64_t *out)
{
    switch (field) {
        case _PyJIT_FIELD_Callee_nslots:
            *out = (int64_t)ce->nslots;
            return 1;
        case _PyJIT_FIELD_Callee_first:
            *out = (int64_t)ce->first;
            return 1;
        case _PyJIT_FIELD_Callee_operands:
            *out = (int64_t)ce->operands;
            return 1;
        case _PyJIT_FIELD_Callee_self_present:
            *out = (int64_t)ce->self_present;
            return 1;
        default:
            return 0;
    }
}

/* Compact typed IR-builder helpers shared by expand.c and
 * special_*.c to keep inline fast paths concise and readable. */
static inline _PyJitRef
be_arith_i64(MJBlockEmit *be, uint16_t op, _PyJitRef a, _PyJitRef b)
{
    return _PyMethodJit_BeEmitBinop(be, op, _PyJIT_REP_I64, a, b);
}

static inline _PyJitRef
be_cmp_bool(MJBlockEmit *be, uint16_t op, _PyJitRef a, _PyJitRef b)
{
    return _PyMethodJit_BeEmitBinop(be, op, _PyJIT_REP_BOOL, a, b);
}

static inline int
be_guard_cmp(MJBlockEmit *be, uint16_t op, _PyJitRef a, _PyJitRef b,
             int32_t fail_bid)
{
    _PyJitRef cond = be_cmp_bool(be, op, a, b);
    return _PyMethodJit_BeEmitGuard(be, cond, fail_bid);
}

static inline _PyJitRef
be_pow2_mask_slot(MJBlockEmit *be, _PyJitRef log2, _PyJitRef hash,
                  _PyJitRef *out_size)
{
    _PyJitRef one = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1);
    _PyJitRef size = be_arith_i64(be, _PyJIT_OP_arith_Shl, one, log2);
    _PyJitRef mask = be_arith_i64(be, _PyJIT_OP_arith_Sub, size, one);
    *out_size = size;
    return be_arith_i64(be, _PyJIT_OP_arith_And, mask, hash);
}

/* Second open-addressing dict probe slot matching Objects/dictobject.c:
 *   perturb = (size_t)hash >> PERTURB_SHIFT (5)
 *   slot1   = (slot0 * 5 + perturb + 1) & (size - 1) */
static inline _PyJitRef
be_dict_probe1_slot(MJBlockEmit *be, _PyJitRef slot0, _PyJitRef hash,
                    _PyJitRef size)
{
    _PyJitRef perturb = be_arith_i64(
        be, _PyJIT_OP_arith_ShrU, hash,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 5));
    _PyJitRef s5 = be_arith_i64(
        be, _PyJIT_OP_arith_Mul, slot0,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 5));
    _PyJitRef s5p = be_arith_i64(be, _PyJIT_OP_arith_Add, s5, perturb);
    _PyJitRef one = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1);
    _PyJitRef j1 = be_arith_i64(be, _PyJIT_OP_arith_Add, s5p, one);
    _PyJitRef mask = be_arith_i64(be, _PyJIT_OP_arith_Sub, size, one);
    return be_arith_i64(be, _PyJIT_OP_arith_And, j1, mask);
}

static inline int
mj_has_compact_ascii_layout(void)
{
#ifdef _Py_COMPACT_ASCII_OBJECT
    return 1;
#else
    return 0;
#endif
}

static inline int
mj_can_inline_freelist_alloc(void)
{
#if !defined(Py_TRACE_REFS) && !defined(Py_STATS)
    return 1;
#else
    return 0;
#endif
}

static inline int
mj_can_inline_typecache_l1(void)
{
#ifndef Py_STATS
    return 1;
#else
    return 0;
#endif
}

/* Pack (ob_refcnt, ob_flags) into a single 64-bit store to ob_refcnt_full. */
static inline int64_t
mj_pack_refcnt_full(uint32_t rc, uint16_t flags)
{
#ifdef WORDS_BIGENDIAN
#  error "mj_pack_refcnt_full assumes little-endian PyObject header layout"
#endif
    static_assert(offsetof(PyObject, ob_refcnt_full) == 0,
                  "mj_pack_refcnt_full expects ob_refcnt_full at offset 0");
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "mj_pack_refcnt_full expects ob_refcnt at offset 0");
    static_assert(offsetof(PyObject, ob_flags) == 6,
                  "mj_pack_refcnt_full expects ob_flags at offset 6");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt_full) == 8,
                  "mj_pack_refcnt_full expects 8-byte ob_refcnt_full");
    return (int64_t)((uint64_t)rc | ((uint64_t)flags << 48));
}

static inline void
be_emit_inc_reftotal(MJBlockEmit *be)
{
#ifdef Py_REF_DEBUG
    _PyJitRef interp = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, interp), _PyJIT_REP_PTR);
    int64_t off = (int64_t)offsetof(PyInterpreterState, object_state.reftotal);
    _PyJitRef tot = _PyMethodJit_BeLoadAtOff(be, interp, off, _PyJIT_REP_I64);
    _PyJitRef next = be_arith_i64(be, _PyJIT_OP_arith_Add, tot,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, interp, off, next);
#else
    (void)be;
#endif
}

/* Inline _PyObject_GC_TRACK for a fresh, untracked exact builtin container
 * popped from a freelist (implemented in special_alloc.c so mimalloc page/card
 * internals have a single JIT owner). */
extern void _PyMethodSpecial_EmitGcTrackFresh(MJBlockEmit *be,
                                              _PyJitRef obj_ptr);
extern int _PyMethodSpecial_EmitGcTrackFreshTo(MJBlockEmit *be,
                                               _PyJitRef obj_ptr,
                                               uint16_t obj_tpl_slot,
                                               int32_t next_bid);

/* Canonical AttrRecipe field order shared across template recipe expansion
 * (first 5 fields for shape/instance probes, all 6 for poly-method probes). */
static const uint16_t _PyMethodJit_AttrRecipeFields[6] = {
    _PyJIT_FIELD_AttrRecipe_type_version,
    _PyJIT_FIELD_AttrRecipe_aux,
    _PyJIT_FIELD_AttrRecipe_offset,
    _PyJIT_FIELD_AttrRecipe_read_kind,
    _PyJIT_FIELD_AttrRecipe_values_layout,
    _PyJIT_FIELD_AttrRecipe_class_value,
};

static inline void
_PyMethodJit_PackAttrRecipeFields(uint16_t *dst_fields, _PyJitRef *dst_refs,
                                  uint8_t *dst_reps, int *dst_n,
                                  const _PyJitRef *vals, int nfields)
{
    assert(nfields >= 1 && nfields <= 6);
    for (int fi = 0; fi < nfields; fi++) {
        uint16_t fid = _PyMethodJit_AttrRecipeFields[fi];
        dst_fields[fi] = fid;
        dst_refs[fi] = vals[fi];
        dst_reps[fi] = _PyJit_Fields[fid].rep;
    }
    *dst_n = nfields;
}

/* ---- MJEbbState CSE/fact engine and block emitter (ebb.c) ---- */
extern void _PyMethodJit_EbbClearTpl(MJEbbState *ebb);
extern void _PyMethodJit_BePublishIp(MJBlockEmit *be);
extern void _PyMethodJit_BeCloseEx(MJBlockEmit *be, _PyJitRef v, int nodrain);
extern _PyJitRef _PyMethodJit_BeLoadU32At(MJBlockEmit *be, _PyJitRef base_ptr,
                                          int64_t byte_off);
extern _PyJitRef _PyMethodJit_BeLoadU16At(MJBlockEmit *be, _PyJitRef base_ptr,
                                          int64_t byte_off);
extern _PyJitRef _PyMethodJit_BeLoadU8At(MJBlockEmit *be, _PyJitRef base_ptr,
                                         int64_t byte_off);
extern void _PyMethodJit_BeStoreU32At(MJBlockEmit *be, _PyJitRef base_ptr,
                                      int64_t byte_off, _PyJitRef val);
extern int _PyMethodJit_BeEmitFinalizerDrainCheck(MJBlockEmit *be, uint32_t ret_w);
extern int _PyMethodSpecial_EmitFreelistOrMiHeapPop(MJMethod *m,
                                                    uint32_t py_word,
                                                    MJFramePhase phase,
                                                    MJBlockEmit *be,
                                                    size_t fl_offset,
                                                    int heap_id,
                                                    size_t alloc_bytes,
                                                    int is_gc,
                                                    int16_t obj_slot,
                                                    int32_t init_bid,
                                                    int32_t slow_bid);
#if SIZEOF_VOID_P > 4 && defined(_Py_COMPACT_ASCII_OBJECT) && !defined(WORDS_BIGENDIAN)
extern int _PyMethodSpecial_EmitSetAsciiBitmapFastpath(MJMethod *m,
                                                       uint32_t py_word,
                                                       MJFramePhase phase,
                                                       uint16_t *next_slot,
                                                       MJBlockEmit *be,
                                                       _PyJitRef so,
                                                       _PyJitRef ko,
                                                       int32_t yes_bid,
                                                       int32_t no_bid,
                                                       int32_t probe0_bid);
#endif

/* Isolate _Py_COMPACT_ASCII_OBJECT layout check behind inline helpers. */
static inline int
be_guard_compact_ascii(MJBlockEmit *be, _PyJitRef str_obj, int32_t fail_bid)
{
#ifdef _Py_COMPACT_ASCII_OBJECT
    _PyJitRef flags = _PyMethodJit_BeLoadU16At(
        be, str_obj, (int64_t)offsetof(PyASCIIObject, ob_base.ob_flags));
    _PyJitRef want = _PyMethodJit_BeConst(
        be, _PyJIT_REP_I64, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    _PyJitRef masked = be_arith_i64(be, _PyJIT_OP_arith_And, flags, want);
    return be_guard_cmp(be, _PyJIT_OP_arith_Eq, masked, want, fail_bid);
#else
    (void)be; (void)str_obj; (void)fail_bid;
    return -1;
#endif
}

static inline int
be_guard_compact_ucs4(MJBlockEmit *be, _PyJitRef str_obj, int32_t fail_bid)
{
#ifdef _Py_COMPACT_ASCII_OBJECT
    const uint16_t mask = (uint16_t)(
        _PyUnicode_STATE_COMPACT_BIT |
        _PyUnicode_STATE_ASCII_BIT |
        (0x7u << _PyUnicode_STATE_KIND_SHIFT));
    const uint16_t want = (uint16_t)(
        _PyUnicode_STATE_COMPACT_BIT |
        ((unsigned int)PyUnicode_4BYTE_KIND << _PyUnicode_STATE_KIND_SHIFT));
    _PyJitRef flags = _PyMethodJit_BeLoadU16At(
        be, str_obj, (int64_t)offsetof(PyASCIIObject, ob_base.ob_flags));
    _PyJitRef masked = be_arith_i64(
        be, _PyJIT_OP_arith_And, flags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask));
    return be_guard_cmp(
        be, _PyJIT_OP_arith_Eq, masked,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)want), fail_bid);
#else
    (void)be; (void)str_obj; (void)fail_bid;
    return -1;
#endif
}

static inline int
be_guard_both_compact_ascii(MJBlockEmit *be, _PyJitRef s1, _PyJitRef s2,
                            int32_t fail_bid)
{
#ifdef _Py_COMPACT_ASCII_OBJECT
    _PyJitRef f1 = _PyMethodJit_BeLoadU16At(
        be, s1, (int64_t)offsetof(PyASCIIObject, ob_base.ob_flags));
    _PyJitRef f2 = _PyMethodJit_BeLoadU16At(
        be, s2, (int64_t)offsetof(PyASCIIObject, ob_base.ob_flags));
    _PyJitRef both = be_arith_i64(be, _PyJIT_OP_arith_And, f1, f2);
    _PyJitRef want = _PyMethodJit_BeConst(
        be, _PyJIT_REP_I64, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    _PyJitRef masked = be_arith_i64(be, _PyJIT_OP_arith_And, both, want);
    return be_guard_cmp(be, _PyJIT_OP_arith_Eq, masked, want, fail_bid);
#else
    (void)be; (void)s1; (void)s2; (void)fail_bid;
    return -1;
#endif
}

/* ---- Unified site descriptor for expand.c and inline_vframe.c ---- */
struct MJInlineCtx;

typedef struct {
    MJMethod *m;
    const _PyIRWord *words;
    uint32_t word_idx;
    uint32_t py_word;
    uint16_t handler;
    const struct MJInlineCtx *ic;  /* NULL: caller frame; non-NULL: Mode-1 vframe */
} MJInlineSite;

static inline MJInlineSite
mj_site_outer(MJMethod *m, uint32_t w)
{
    return (MJInlineSite){
        .m = m,
        .words = m->words,
        .word_idx = w,
        .py_word = w,
        .handler = m->winfo[w].handler,
        .ic = NULL,
    };
}

extern _PyJitRef _PyMethodInline_LoadVSlotFresh(const struct MJInlineCtx *ic,
                                                MJBlockEmit *be, int slot);
extern int _PyMethodInline_ConstWord(const struct MJInlineCtx *ic, int slot,
                                     int64_t *out_word);

/* ---- Hand-lowered MJSpecialHandler arms (special_*.c) ---- */
extern int _PyMethodJit_ExpandSpecial(MJMethod *m, uint32_t w,
                                      MJSpecialHandler kind);
extern int _PyMethodJit_ExpandCallPolyExactAt(MJMethod *m, uint32_t w,
                                              int32_t entry_bid,
                                              uint8_t force_cold);
extern int _PyMethodJit_ExpandGenericFallback(MJMethod *m, uint32_t w,
                                              int generic, int32_t entry_bid,
                                              int32_t raw_miss_bid);
extern int _PyMethodJit_TryInlineCheckPredicateAt(MJMethod *m, MJBlockEmit *be,
                                                  uint16_t op,
                                                  const _PyJitRef *args,
                                                  int nargs, int32_t miss_bid);
extern int _PyMethodJit_TryInlineCheckPredicate(MJMethod *m, uint32_t w,
                                                MJBlockEmit *be, uint16_t op,
                                                const _PyJitRef *args,
                                                int nargs);
extern int _PyMethodJit_CanInlineSplitStrOp(const MJInlineSite *site,
                                            const MJBlockEmit *be, uint16_t op,
                                            const _PyJitRef *args, int nargs,
                                            uint8_t *out_res_rep);
extern int _PyMethodJit_EmitInlineSplitStrOp(const MJInlineSite *site,
                                             uint16_t *next_slot,
                                             MJBlockEmit *be, uint16_t op,
                                             const _PyJitRef *args, int nargs,
                                             int16_t res_slot, int32_t cont_bid);
extern int _PyMethodJit_TryInlineCasesOp(const MJInlineSite *site,
                                         uint16_t *next_slot, MJBlockEmit *be,
                                         uint16_t call_op,
                                         const _PyJitRef *args, int nargs,
                                         int ncases, const _PyFbHeader *fh,
                                         const int32_t *succ,
                                         const int16_t *pslot,
                                         const int16_t *sslot);
extern int _PyMethodSpecial_CanInlineBuiltinWord(const MJMethod *m,
                                                 const _PyCodeExec *exec,
                                                 uint32_t w, int handler);
extern int _PyMethodSpecial_ExpandFusedBufferSet2D(MJMethod *m, uint32_t build_w);
extern int _PyMethodSpecial_ExpandUnaryNegFast(MJMethod *m, uint32_t w,
                                               int32_t entry_bid,
                                               MJBlockEmit *ebb_be);
#ifndef Py_GIL_DISABLED
extern int _PyMethodSpecial_ExpandFusedBufferGet2D(MJMethod *m, uint32_t build_w);
extern int _PyMethodSpecial_ExpandBufferLeaseWindow(MJMethod *m, uint32_t start_w);
#endif

/* ---- Template SCCP, liveness, and tail-duplication analyzer (tpl_analyze.c) ---- */
extern int _PyMethodJit_TplOpActiveEdges(const _PyJitTplOp *op);
extern int _PyMethodJit_WcIsInlineEdge(const WordCtx *wc, int bi,
                                       const _PyJitTplOp *op, int ei);
extern int _PyMethodJit_WcAnalyzeTemplate(WordCtx *wc);

/* ---- Core template expansion (expand.c) ---- */
extern void _PyMethodJit_WcDecodeOperands(WordCtx *wc);
extern int _PyMethodJit_NeedsIpBeforeCall(int op);
extern int _PyMethodJit_BeEmitInlineShapeGuard(MJBlockEmit *be, _PyJitRef o_ref,
                                               _PyJitRef tp, _PyJitRef want_shape,
                                               int32_t bail_bid);
extern int _PyMethodJit_BeEmitPolySnapShapeProbe(MJBlockEmit *be, _PyJitRef o_ref,
                                                 const _PyFbPolySnap *ps,
                                                 int32_t bail_bid,
                                                 _PyJitRef *out_ver,
                                                 _PyJitRef *out_want_shape,
                                                 _PyJitRef *out_slot_off);
extern int _PyMethodJit_BeEmitPolySnapProbe(MJBlockEmit *be, _PyJitRef o_ref,
                                            _PyFbPolyKind pkind,
                                            const _PyFbPolySnap *ps,
                                            int32_t bail_bid,
                                            uint16_t *dst_fields,
                                            _PyJitRef *dst_refs,
                                            uint8_t *dst_reps, int *dst_n);
extern int _PyMethodJit_PrepareBakedGlobal(MJMethod *m, PyCodeObject *code,
                                           const _PyIRWord *words, uint32_t w,
                                           int handler, int *out_is_builtin,
                                           int *out_is_temp, PyValue *out_val);
extern int _PyMethodJit_EmitBakedGlobalGuards(MJBlockEmit *be, int is_builtin,
                                              _PyJitRef func_ref,
                                              int32_t miss_bid);

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_EXPAND_H */
