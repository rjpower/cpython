/* Private cross-TU definitions for the method-JIT expander subsystem
 * (Python/method_ebb.c, Python/method_special.c, Python/method_tpl_analyze.c,
 * Python/method_expand.c). */

#ifndef Py_METHOD_EXPAND_INTERNAL_H
#define Py_METHOD_EXPAND_INTERNAL_H

#include "pycore_attr_recipe.h"
#include "pycore_interpframe.h"
#include "pycore_jit_ir.h"
#include "pycore_trace.h"

#ifdef _PY_JIT_SUPPORTED

#include "trace_template.h"
#include "method_jit_internal.h"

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
be_init_debug_frame_fields(MJBlockEmit *be, _PyJitRef child)
{
#ifdef Py_DEBUG
    _PyJitRef args[2] = {child, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0)};
    (void)_PyMethodJit_BeEmitOp(be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE, 0,
                                (int64_t)offsetof(_PyInterpreterFrame, lltrace), args, 2);
#else
    (void)be;
    (void)child;
#endif
}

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
    return be_arith_i64(be, _PyJIT_OP_arith_And, hash, mask);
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

/* ---- Python/method_special.c: hand-lowered MJSpecialHandler arms ------- */
extern int _PyMethodJit_ExpandSpecial(MJMethod *m, uint32_t w,
                                      MJSpecialHandler kind);
extern int _PyMethodJit_ExpandCallPolyExactAt(MJMethod *m, uint32_t w,
                                              int32_t entry_bid,
                                              uint8_t force_cold);
extern int _PyMethodJit_ExpandGenericFallback(MJMethod *m, uint32_t w,
                                              int generic, int32_t entry_bid,
                                              int32_t raw_miss_bid);
extern int _PyMethodJit_TryInlineDictFirstProbe(MJMethod *m, uint32_t w,
                                                MJBlockEmit *be,
                                                const _PyJitRef *args,
                                                int32_t hit_bid,
                                                int16_t hit_pslot,
                                                int32_t absent_bid);
extern int _PyMethodJit_TryInlineDictContains(MJMethod *m, uint32_t w,
                                              MJBlockEmit *be,
                                              const _PyJitRef *args,
                                              int32_t yes_bid, int32_t no_bid,
                                              int32_t err_bid);
extern int _PyMethodJit_TryInlineListAppendMethod(MJMethod *m, uint32_t w,
                                                  MJBlockEmit *be,
                                                  const _PyJitRef *args,
                                                  const _PyFbHeader *fh,
                                                  int32_t ok_bid,
                                                  int16_t ok_pslot,
                                                  int32_t miss_bid);
extern int _PyMethodJit_TryInlineListAppend(MJMethod *m, uint32_t w,
                                            uint16_t *next_slot,
                                            MJBlockEmit *be,
                                            const _PyJitRef *args,
                                            int32_t ok_bid, int32_t err_bid);
extern int _PyMethodJit_TryInlineCheckPredicate(MJMethod *m, uint32_t w,
                                                MJBlockEmit *be, uint16_t op,
                                                const _PyJitRef *args,
                                                int nargs);
extern _PyJitRef _PyMethodJit_EmitInlineAsciiChar(MJBlockEmit *be,
                                                  _PyJitRef str_v,
                                                  _PyJitRef idx_v);
extern int _PyMethodJit_EmitInlineUnicodeAsciiChar(MJMethod *m, uint32_t w,
                                                   MJBlockEmit *be,
                                                   const _PyJitRef *args,
                                                   int16_t res_slot,
                                                   int32_t cont_bid);
extern int _PyMethodJit_EmitInlineEqualStrings(MJMethod *m, uint32_t w,
                                               MJBlockEmit *be,
                                               const _PyJitRef *args,
                                               int is_eq, int16_t res_slot,
                                               int32_t cont_bid);
extern int _PyMethodJit_TryInlineGetMethodL1(MJMethod *m, uint32_t w,
                                             uint16_t *next_slot,
                                             MJBlockEmit *be,
                                             const _PyJitRef *args,
                                             const _PyFbHeader *fh,
                                             int32_t ok_bid, int16_t ok_pslot,
                                             int16_t ok_sslot, int32_t err_bid,
                                             int16_t err_pslot,
                                             int16_t err_sslot);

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
