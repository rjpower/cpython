/* Private cross-TU definitions for the method-JIT expander subsystem
 * (Python/method_ebb.c, Python/method_special_containers.c,
 * Python/method_special_calls.c, Python/method_tpl_analyze.c,
 * Python/method_expand.c). */

#ifndef Py_METHOD_EXPAND_INTERNAL_H
#define Py_METHOD_EXPAND_INTERNAL_H

#include "pycore_attr_recipe.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_jit_config.h"
#include "pycore_runtime.h"
#include "jit_ir.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_template.h"
#include "internal.h"

#define MJ_REF_RECIPE _PyJIT_REF_RECIPE_BASE
static_assert(MJ_REF_RECIPE >= _PyJIT_MAX_INS,
              "MJ_REF_RECIPE must not overlap SSA instruction refs");
static_assert(MJ_REF_RECIPE + MAX_RECIPES <= _PyJIT_REF_VFRAME_BASE,
              "MJ_REF_RECIPE range must stay disjoint from vframe sentinels");

/* ---- Word-level template expansion state ------------------------------- */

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
    const _PyTraceTpl *tpl;
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t is_return_arm;
    uint8_t had_effect;
    uint8_t force_cold;
    int32_t entry_bid;
    int32_t raw_miss_bid;  /* >= 0 when expanding a cold generic miss fallback */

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
    int16_t val_slot[_PyTRACE_TPL_MAX_VALUES];
    uint8_t val_rep[_PyTRACE_TPL_MAX_VALUES];
    /* Template-level SCCP constant state: 0=undef, 1=const, 2=varying */
    uint8_t val_cstate[_PyTRACE_TPL_MAX_VALUES];
    int64_t val_cval[_PyTRACE_TPL_MAX_VALUES];
    /* Block-local SSA ref for each template value (reset per template block) */
    _PyJitRef cur_val[_PyTRACE_TPL_MAX_VALUES];
    /* Which template value is a compile-time recipe (-1 or 0..nrecipes-1) */
    int8_t val_recipe[_PyTRACE_TPL_MAX_VALUES];

    MJRecipe recipes[MAX_RECIPES];
    int nrecipes;

    /* Pending old owners from PUBLISH_ITEMS / TAKE_HOMES for CLOSE_ITEMS */
    int16_t items_old_slot[MAX_PENDING];
    int nitems_old;

    uint16_t next_slot;

    /* Defer fb.RecordCallTarget past fb.Tick so a due tick that exits to
     * _PyEval_JitInterpret / _PyEval_JitMiss does not double-count the call. */
    uint8_t defer_record_call;
    uint8_t pending_record_call;
    int16_t record_fn_slot;
    int16_t record_fb_slot;
} WordCtx;

/* ---- Shared inline helpers --------------------------------------------- */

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
wc_edge_active(const WordCtx *wc, int bi, const _PyTraceTplOp *op, int ei)
{
    if (op->code == _PyTRACE_TPL_BRANCH && wc->tb_branch_const[bi] >= 0 &&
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

/* Inline _PyThreadState_PushFrameUncheckedFrom(tstate, nslots, skip_slots)
 * when frame.Space has already verified headroom and nslots is small. */
static inline _PyJitRef
be_emit_inline_frame_allocate(MJBlockEmit *be, _PyJitRef tstate,
                              int nslots, int skip_slots)
{
    static_assert(offsetof(_PyInterpreterFrame, slots) == 64,
                  "inline frame.Allocate assumes 64-byte frame header");
    static_assert(sizeof(PyValue) == 8,
                  "inline frame.Allocate assumes 8-byte PyValue");
    _PyJitRef child = _PyMethodJit_BeLoadAtOff(
        be, tstate, (int64_t)offsetof(PyThreadState, datastack_top),
        _PyJIT_REP_PTR);
    int64_t bytes = (int64_t)offsetof(_PyInterpreterFrame, slots) +
                    (int64_t)nslots * (int64_t)sizeof(PyValue);
    _PyJitRef next_top = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, child,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, bytes));
    _PyMethodJit_BeInitField(be, tstate, _PyJIT_FIELD_Thread_datastack_top,
                             -1, next_top);
    if (skip_slots < nslots) {
        _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        for (int s = skip_slots; s < nslots; s++) {
            int64_t off = (int64_t)offsetof(_PyInterpreterFrame, slots) +
                          (int64_t)s * (int64_t)sizeof(PyValue);
            _PyMethodJit_BeStoreAtOff(be, child, off, zword);
        }
    }
    return child;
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

/* Compact typed IR-builder helpers shared by method_expand.c and
 * method_special.c to keep inline fast paths concise and readable. */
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
 *   slot1   = (slot0 * 5 + perturb + 1) & (size - 1)
 * arith.Shr (SAR) matches unsigned shift in bits [0..58]; mask <= 0xFFFF. */
static inline _PyJitRef
be_dict_probe1_slot(MJBlockEmit *be, _PyJitRef slot0, _PyJitRef hash,
                    _PyJitRef size)
{
    _PyJitRef perturb = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, hash,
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
 * popped from a freelist (zero finalized bit). */
#ifdef _Py_NO_GC_HEAD
static inline void
be_emit_gc_card_page_and_bit(MJBlockEmit *be, _PyJitRef obj_ptr,
                             _PyJitRef *out_page, _PyJitRef *out_card_bit)
{
    static_assert(sizeof(((mi_slice_t *)0)->slice_offset) == 4,
                  "inline GC card mark assumes 32-bit mi_slice_t.slice_offset");
    static_assert(sizeof(((mi_page_t *)0)->py_gen0_cards) == 8,
                  "inline GC card mark assumes 64-bit mi_page_t.py_gen0_cards");
    static_assert(sizeof(((PyObject *)0)->ob_gc_bits) == 1,
                  "inline GC card mark assumes 1-byte PyObject.ob_gc_bits");
    static_assert(MI_SMALL_PAGE_SIZE == 65536,
                  "inline GC card mark assumes 64 KiB MI_SMALL_PAGE_SIZE");
    /* Mirror _PyObject_GC_TRACK's mimalloc 1 KiB gen0 card calculation:
     *   seg    = (op - 1) & ~MI_SEGMENT_MASK
     *   diff   = op - seg
     *   slice0 = &seg->slices[diff >> MI_SEGMENT_SLICE_SHIFT]
     *   page   = (uint8_t *)slice0 - slice0->slice_offset
     *   bit    = 1ULL << ((diff >> (MI_SMALL_PAGE_SHIFT - 6)) & 63) */
    _PyJitRef op_m1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR, obj_ptr,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyJitRef seg = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_PTR, op_m1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)(~MI_SEGMENT_MASK)));
    _PyJitRef diff = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR, obj_ptr, seg);
    _PyJitRef idx = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, diff,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)MI_SEGMENT_SLICE_SHIFT));
    _PyJitRef slice_off;
    if ((sizeof(mi_slice_t) & (sizeof(mi_slice_t) - 1)) == 0) {
        slice_off = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Shl, _PyJIT_REP_PTR, idx,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 (int64_t)__builtin_ctz((unsigned)sizeof(mi_slice_t))));
    }
    else {
        slice_off = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Mul, _PyJIT_REP_PTR, idx,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(mi_slice_t)));
    }
    _PyJitRef slices_base = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, seg,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)offsetof(mi_segment_t, slices)));
    _PyJitRef slice0 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, slices_base, slice_off);
    _PyJitRef page_off = _PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Load32, _PyJIT_REP_I64, 0,
        (int64_t)offsetof(mi_slice_t, slice_offset), &slice0, 1);
    *out_page = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR, slice0, page_off);
    _PyJitRef card_sh = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, diff,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)(MI_SMALL_PAGE_SHIFT - 6)));
    _PyJitRef card_idx = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_PTR, card_sh,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 63));
    *out_card_bit = be_arith_i64(
        be, _PyJIT_OP_arith_Shl,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1), card_idx);
}
#endif

static inline void
be_emit_gc_track_fresh(MJBlockEmit *be, _PyJitRef obj_ptr)
{
#ifdef _Py_NO_GC_HEAD
    _PyJitRef track_args[2] = {
        obj_ptr,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyGC_BITS_TRACKED),
    };
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE, 0,
        (int64_t)offsetof(PyObject, ob_gc_bits), track_args, 2);
    _PyJitRef page = _PyJIT_NO_REF;
    _PyJitRef card_bit = _PyJIT_NO_REF;
    be_emit_gc_card_page_and_bit(be, obj_ptr, &page, &card_bit);
    int64_t cards_off = (int64_t)offsetof(mi_page_t, py_gen0_cards);
    _PyJitRef cards = _PyMethodJit_BeLoadAtOff(be, page, cards_off, _PyJIT_REP_I64);
    _PyJitRef cards_new = be_arith_i64(be, _PyJIT_OP_arith_Or, cards, card_bit);
    _PyMethodJit_BeStoreAtOff(be, page, cards_off, cards_new);
#else
    _PyJitRef gc = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj_ptr,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -(int64_t)sizeof(PyGC_Head)));
    _PyJitRef interp = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, interp), _PyJIT_REP_PTR);
    _PyJitRef gen0 = _PyMethodJit_BeLoadAtOff(
        be, interp, (int64_t)offsetof(PyInterpreterState, gc.generation0),
        _PyJIT_REP_PTR);
    _PyJitRef last = _PyMethodJit_BeLoadAtOff(
        be, gen0, (int64_t)offsetof(PyGC_Head, _gc_prev), _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(
        be, last, (int64_t)offsetof(PyGC_Head, _gc_next), gc);
    _PyMethodJit_BeStoreAtOff(
        be, gc, (int64_t)offsetof(PyGC_Head, _gc_prev), last);
    _PyMethodJit_BeStoreAtOff(
        be, gc, (int64_t)offsetof(PyGC_Head, _gc_next), gen0);
    _PyMethodJit_BeStoreAtOff(
        be, gen0, (int64_t)offsetof(PyGC_Head, _gc_prev), gc);
    int64_t hs_off = (int64_t)offsetof(PyInterpreterState, gc.heap_size);
    _PyJitRef hs = _PyMethodJit_BeLoadAtOff(be, interp, hs_off, _PyJIT_REP_I64);
    _PyJitRef hs1 = be_arith_i64(be, _PyJIT_OP_arith_Add, hs,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, interp, hs_off, hs1);
#endif
}

/* Inline _PyObject_GC_TRACK for a fresh freelist-popped container already
 * stored in obj_tpl_slot, terminating be to next_bid. Under _Py_NO_GC_HEAD,
 * emits a test-before-store guard so hot allocations whose 1 KiB card bit is
 * already set never dirty page->py_gen0_cards. */
static inline int
be_emit_gc_track_fresh_to(MJBlockEmit *be, _PyJitRef obj_ptr,
                          uint16_t obj_tpl_slot, int32_t next_bid)
{
#ifdef _Py_NO_GC_HEAD
    _PyJitRef track_args[2] = {
        obj_ptr,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyGC_BITS_TRACKED),
    };
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE, 0,
        (int64_t)offsetof(PyObject, ob_gc_bits), track_args, 2);
    _PyJitRef page = _PyJIT_NO_REF;
    _PyJitRef card_bit = _PyJIT_NO_REF;
    be_emit_gc_card_page_and_bit(be, obj_ptr, &page, &card_bit);
    int64_t cards_off = (int64_t)offsetof(mi_page_t, py_gen0_cards);
    _PyJitRef cards = _PyMethodJit_BeLoadAtOff(be, page, cards_off, _PyJIT_REP_I64);
    _PyJitRef already = be_arith_i64(be, _PyJIT_OP_arith_And, cards, card_bit);
    _PyJitRef is_set = be_cmp_bool(be, _PyJIT_OP_arith_Ne, already,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));

    MJMethod *m = be->m;
    int32_t mark_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (mark_bid < 0) {
        return -1;
    }
    MJBlockEmit mbe;
    _PyMethodJit_BeInit(&mbe, m, mark_bid, be->py_word, be->frame_phase, NULL);
    _PyJitRef mobj = _PyMethodJit_BeLoadTpl(&mbe, obj_tpl_slot, _PyJIT_REP_PTR);
    _PyJitRef mpage = _PyJIT_NO_REF;
    _PyJitRef mbit = _PyJIT_NO_REF;
    be_emit_gc_card_page_and_bit(&mbe, mobj, &mpage, &mbit);
    _PyJitRef mcards = _PyMethodJit_BeLoadAtOff(&mbe, mpage, cards_off, _PyJIT_REP_I64);
    _PyJitRef mnew = be_arith_i64(&mbe, _PyJIT_OP_arith_Or, mcards, mbit);
    _PyMethodJit_BeStoreAtOff(&mbe, mpage, cards_off, mnew);
    be_block(&mbe)->term = MJ_TERM_JUMP;
    be_block(&mbe)->succ[0] = next_bid;

    MJBlock *b = be_block(be);
    b->term = MJ_TERM_BRANCH;
    b->u.branch.cond = is_set;
    b->succ[0] = next_bid;
    b->succ[1] = mark_bid;
    return m->failed ? -1 : 0;
#else
    (void)obj_tpl_slot;
    be_emit_gc_track_fresh(be, obj_ptr);
    MJBlock *b = be_block(be);
    b->term = MJ_TERM_JUMP;
    b->succ[0] = next_bid;
    return be->m->failed ? -1 : 0;
#endif
}

/* Inline pop from tstate->freelists at byte offset fl_offset (shared by
 * method_special.c and method_pea.c). Guards non-empty freelist and disabled
 * ref tracer, jumping to slow_bid on miss. */
static inline _PyJitRef
be_emit_freelist_pop(MJBlockEmit *be, size_t fl_offset, int32_t slow_bid)
{
    static_assert(offsetof(PyObject, ob_refcnt_full) == 0,
                  "freelist pop expects ob_refcnt_full at offset 0");
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "freelist pop expects ob_refcnt at offset 0");
    static_assert(offsetof(PyObject, ob_flags) == 6,
                  "freelist pop expects ob_flags at offset 6");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt_full) == 8,
                  "freelist pop expects 8-byte ob_refcnt_full");
    static_assert(sizeof(((struct _Py_freelist *)0)->size) == 8,
                  "freelist pop expects 8-byte _Py_freelist.size");
    _PyJitRef fls = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, freelists), _PyJIT_REP_PTR);
    int64_t head_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, freelist));
    int64_t size_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, size));
    _PyJitRef head = _PyMethodJit_BeLoadAtOff(be, fls, head_off, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, head,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef tracer_addr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    _PyJitRef tracer = _PyMethodJit_BeLoadAtOff(be, tracer_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tracer,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef next = _PyMethodJit_BeLoadAtOff(be, head, 0, _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(be, fls, head_off, next);
    _PyJitRef sz = _PyMethodJit_BeLoadAtOff(be, fls, size_off, _PyJIT_REP_I64);
    _PyJitRef sz1 = be_arith_i64(be, _PyJIT_OP_arith_Sub, sz,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, fls, size_off, sz1);
    be_emit_inc_reftotal(be);
    return head;
}

/* Canonical AttrRecipe field order shared by method_expand.c and method_inline.c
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

/* ---- Python/method_ebb.c: MJEbbState CSE/fact engine & block emitter --- */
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

/* ---- Unified site descriptor for method_expand.c and method_inline_vframe.c */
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

/* ---- Python/method_special.c: hand-lowered MJSpecialHandler arms ------- */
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
extern int _PyMethodJit_TryInlineDirectOp(MJBlockEmit *be, uint16_t op,
                                          const _PyJitRef *args, int nargs,
                                          _PyJitRef *out_res);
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

/* ---- Python/method_tpl_analyze.c: SCCP/liveness/tail-dup analyzer ------ */
extern int _PyMethodJit_TplOpActiveEdges(const _PyTraceTplOp *op);
extern int _PyMethodJit_WcIsInlineEdge(const WordCtx *wc, int bi,
                                       const _PyTraceTplOp *op, int ei);
extern int _PyMethodJit_WcAnalyzeTemplate(WordCtx *wc);

/* ---- Python/method_expand.c: core template expansion ------------------- */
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
#endif  /* !Py_METHOD_EXPAND_INTERNAL_H */
