/*
 * Declarative Method-JIT lowering dispatch tables and shared expansion
 * utilities (feedback counter ticking and baked-hint guards).
 *
 * Instantiates _PyMethodJit_SpecialDescs[] from lower/handlers.def and drives
 * _PyMethodJit_TryInlineCasesOp() from lower/operations.def, preserving exact
 * dict-before-buffer precedence and baseline-tier filtering across all domain
 * lowering modules under Python/jit/method/lower/.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_backoff.h"
#include "pycore_feedback.h"
#include "pycore_ir.h"
#include "pycore_object.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

/* ---- Shared feedback counter tick and baked-hint resolution helpers ---- */

/* Inline _PyFb_TickQuiet(fb): fast-path decrement when counter >= (1 << BACKOFF_BITS)
 * (value >= 1), else check cold whether counter == UNREACHABLE_BACKOFF (7, quiet
 * without storing) or < UNREACHABLE_BACKOFF (0..6, jump to due_bid). Prevents
 * wrapping UNREACHABLE_BACKOFF to 0xFFFF. */
int
_PyMethodLower_EmitFbTick(MJBlockEmit *be, _PyFbHeader *fb, int32_t due_bid)
{
    if (fb == NULL || fb == _PyIR_FbEntry(be->m->words, IR_FB_SHARED) ||
        backoff_counter_is_unreachable(fb->counter) ||
        mj_should_elide_opt_feedback(be->m)) {
        return 0;
    }
    static_assert(sizeof(fb->counter.value_and_backoff) == 2,
                  "fb.Tick inline assumes 16-bit backoff counter");
    MJMethod *m = be->m;
    uint32_t w = be->py_word;
    MJFramePhase phase = be->frame_phase;
    uint8_t is_cold = (uint8_t)_PyMethodCfg_IsCold(m, jit_block_id(be->bid));
    int32_t low_bid = _PyMethodCfg_AddBlock(m, -1, 1).v;
    int32_t cont_bid = _PyMethodCfg_AddBlock(m, -1, is_cold).v;
    if (low_bid < 0 || cont_bid < 0) {
        return -1;
    }
    _PyJitRef fb_ptr = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)fb);
    _PyJitRef cur = _PyMethodJit_BeLoadFieldCached(
        be, fb_ptr, JIT_FIELD(FbHeader_counter), _PyJIT_REP_I64, -1);
    _PyJitRef dec_ok = mj_emit_node(
                           be,
                           _PyJitB_arith_Le(_PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS), cur),
                           _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, dec_ok, low_bid) < 0) {
        return -1;
    }
    _PyJitRef next = mj_emit_node(
                         be,
                         _PyJitB_arith_Sub(cur, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS)),
                         _PyJIT_REP_I64);
    be_store_field(be, fb_ptr, JIT_FIELD(FbHeader_counter), -1, next);
    _PyMethodCfg_SetJump(m, jit_block_id(be->bid), jit_block_id(cont_bid));

    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, m, low_bid, w, phase, NULL);
    _PyJitRef l_fb = _PyMethodJit_BeConst(&lbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)fb);
    _PyJitRef l_cur = _PyMethodJit_BeLoadFieldCached(
        &lbe, l_fb, JIT_FIELD(FbHeader_counter), _PyJIT_REP_I64, -1);
    _PyJitRef is_unreach = mj_emit_node(
                               &lbe,
                               _PyJitB_arith_Eq(l_cur, _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, UNREACHABLE_BACKOFF)),
                               _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(&lbe, is_unreach, due_bid) < 0) {
        return -1;
    }
    _PyMethodCfg_SetJump(m, jit_block_id(lbe.bid), jit_block_id(cont_bid));

    _PyMethodJit_BeInit(be, m, cont_bid, w, phase, NULL);
    return m->failed ? -1 : 0;
}

/* Resolve an SSA ref (or its outer frame slot's baked-global hint) to a
 * compile-time constant PyValue word.  When resolved via a baked-global hint,
 * *out_from_hint is set to 1 so callers emit a runtime identity guard (or
 * builtin/globals dict-version guard) before assuming the value. */
int
_PyMethodSpecial_ResolveConstOrHintWord(const MJInlineSite *site,
                                        const MJBlockEmit *be,
                                        _PyJitRef ref, int slot,
                                        int64_t *out_word,
                                        int *out_from_hint,
                                        int *out_hint_builtin)
{
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (ref < sp.n && sp.ins[ref].op == _PyJIT_OP_core_Const &&
        sp.ins[ref].rep == _PyJIT_REP_WORD) {
        *out_word = sp.ins[ref].imm;
        *out_from_hint = 0;
        *out_hint_builtin = 0;
        return 1;
    }
    if (site->ic != NULL) {
        if (_PyMethodInline_ConstWord(site->ic, slot, out_word)) {
            *out_from_hint = 0;
            *out_hint_builtin = 0;
            return 1;
        }
        return 0;
    }
    if (be->ebb != NULL && slot >= 0 && slot < MJ_EBB_MAX_SLOTS &&
        (be->ebb->baked_hint_mask & (UINT64_C(1) << slot))) {
        *out_word = be->ebb->baked_hint_val[slot];
        *out_from_hint = 1;
        *out_hint_builtin = be->ebb->baked_hint_builtin[slot];
        return 1;
    }
    return 0;
}

int
_PyMethodSpecial_EmitBakedHintGuard(MJBlockEmit *be, _PyJitRef val_ref,
                                    int64_t hint_word, int is_builtin,
                                    int need_cell_guard, int32_t fallback_bid)
{
    MJMethod *m = be->m;
    if (need_cell_guard) {
        MJDictCell *cell = is_builtin ? m->plan.builtins_cell : m->plan.globals_cell;
        if (cell == NULL) {
            return -1;
        }
        _PyJitRef vptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&cell->valid);
        _PyJitRef vbyte = _PyMethodJit_BeLoadU8At(be, vptr, 0);
        _PyJitRef vok = mj_emit_node(
                            be,
                            _PyJitB_arith_Ne(vbyte, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0)),
                            _PyJIT_REP_BOOL);
        if (_PyMethodJit_BeEmitGuard(be, vok, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef eq = mj_emit_node(
                       be,
                       _PyJitB_arith_Eq(val_ref, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, hint_word)),
                       _PyJIT_REP_BOOL);
    return _PyMethodJit_BeEmitGuard(be, eq, fallback_bid);
}

/* ---- Declarative template-op cases dispatch (lower/operations.def) ---- */

typedef enum {
    MJ_LOWER_TIER_ANY = 0,
    MJ_LOWER_TIER_OPT = 1,
} MJLowerTierReq;

typedef struct {
    const MJInlineSite *site;
    uint16_t *next_slot;
    MJBlockEmit *be;
    uint16_t call_op;
    const _PyJitRef *args;
    int nargs;
    int ncases;
    const _PyFbHeader *fh;
    const int32_t *succ;
    const int16_t *pslot;
    const int16_t *sslot;
} MJLowerCasesCtx;

typedef int (*MJLowerCasesFn)(const MJLowerCasesCtx *ctx);

static int
case_alloc_tuple(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineAllocTuple(
        c->site, c->be, c->args, c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_build_list(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineBuildList(
        c->site, c->next_slot, c->be, c->args,
        c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_build_map(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineBuildMapEmpty(
        c->site, c->be, c->args, c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_concat_text(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineConcatText(
        c->site, c->next_slot, c->be, c->args,
        c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_frozenset_contains(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineFrozensetContains(
        c->site, c->next_slot, c->be, c->call_op, c->args,
        c->fh, c->succ[0], c->succ[1], c->succ[2]);
}

static int
case_dict_first_probe(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineDictFirstProbe(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_dict_contains(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineDictContains(
        c->site, c->be, c->args, c->fh,
        c->succ[0], c->succ[1], c->succ[2]);
}

static int
case_dict_store(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineDictStore(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->succ[1]);
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
static int
case_dict_put(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineDictPut(
        c->site, c->next_slot, c->be, c->args, c->succ[0], c->succ[1]);
}

static int
case_set_add(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineSetAdd(
        c->site, c->next_slot, c->be, c->args, c->succ[0], c->succ[1]);
}

static int
case_set_add_call(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineSetAddCall(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1]);
}
#endif

static int
case_alloc_set_empty(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineAllocSetEmpty(
        c->site, c->be, c->call_op, c->args,
        c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_dict_subscript_try(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineDictSubscriptTry(
        c->site, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_buffer_getitem(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineBufferGetitem(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_buffer_setitem(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineBufferSetitem(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->succ[1]);
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
static int
case_dict_items_step(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineDictItemsStep(
        c->site, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1], c->pslot[1], c->succ[2]);
}

static int
case_dict_slot_step(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineDictSlotStep(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1], c->pslot[1], c->succ[2]);
}
#endif

static int
case_slot_truth_deque(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineSlotTruthDeque(
        c->site, c->next_slot, c->be, c->args, c->fh, c->succ);
}

static int
case_push_init(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlinePushInit(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1], c->pslot[1]);
}

static int
case_builtin_intrinsic(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryDispatchBuiltinIntrinsic(
        c->site, c->next_slot, c->be, c->call_op, c->args,
        c->nargs, c->ncases, c->fh, c->succ, c->pslot);
}

static int
case_call_native(const MJLowerCasesCtx *c)
{
    return _PyMethodLower_TryInlineCallNative(
        c->site, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1], c->pslot[1]);
}

static int
case_getattr_l1(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineGetattrL1(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1], c->pslot[1], c->sslot[1]);
}

static int
case_getmethod_l1(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineGetmethodL1(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->sslot[0],
        c->succ[1], c->pslot[1], c->sslot[1]);
}

static int
case_setattr_l1(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineSetattrL1(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->sslot[0],
        c->succ[1], c->pslot[1], c->sslot[1]);
}

static int
case_store_hinted(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineStoreHinted(
        c->site, c->next_slot, c->be, c->args, c->fh,
        c->succ[0], c->pslot[0], c->succ[1]);
}

static int
case_super_lookup_method(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineSuperLookup(
        c->site, c->next_slot, c->be, c->call_op, c->args, 1,
        c->succ[0], c->pslot[0], c->sslot[0],
        c->succ[1], c->pslot[1], c->sslot[1]);
}

static int
case_super_lookup_attr(const MJLowerCasesCtx *c)
{
    return _PyMethodSpecial_TryInlineSuperLookup(
        c->site, c->next_slot, c->be, c->call_op, c->args, 0,
        c->succ[0], c->pslot[0], c->sslot[0],
        c->succ[1], c->pslot[1], c->sslot[1]);
}

#define MJ_LOWER_OP_ANY UINT16_MAX

typedef struct {
    uint16_t call_op;  /* MJ_LOWER_OP_ANY for wildcard dispatchers */
    uint8_t ncases;
    uint8_t nargs;
    uint8_t tier_req;
    MJLowerCasesFn fn;
} MJLowerCasesRow;

static const MJLowerCasesRow mj_lower_cases_rows[] = {
#define MJ_LOWER_CASE_OP(op, nc, na, tier, adapter) \
    { (uint16_t)(op), (uint8_t)(nc), (uint8_t)(na), (uint8_t)(tier), (adapter) },
#define MJ_LOWER_CASE_DISPATCH(tier, adapter) \
    { MJ_LOWER_OP_ANY, 0u, 0u, (uint8_t)(tier), (adapter) },
#include "operations.def"
#undef MJ_LOWER_CASE_OP
#undef MJ_LOWER_CASE_DISPATCH
};

int
_PyMethodJit_TryInlineCasesOp(const MJInlineSite *site, uint16_t *next_slot,
                              MJBlockEmit *be, uint16_t call_op,
                              const _PyJitRef *args, int nargs, int ncases,
                              const _PyFbHeader *fh, const int32_t *succ,
                              const int16_t *pslot, const int16_t *sslot)
{
    MJLowerCasesCtx ctx = {
        .site = site,
        .next_slot = next_slot,
        .be = be,
        .call_op = call_op,
        .args = args,
        .nargs = nargs,
        .ncases = ncases,
        .fh = fh,
        .succ = succ,
        .pslot = pslot,
        .sslot = sslot,
    };
    int is_baseline = (site->m->tier == MJ_TIER_BASELINE);
    size_t nrows = Py_ARRAY_LENGTH(mj_lower_cases_rows);
    for (size_t i = 0; i < nrows; i++) {
        const MJLowerCasesRow *r = &mj_lower_cases_rows[i];
        if (r->tier_req == MJ_LOWER_TIER_OPT && is_baseline) {
            continue;
        }
        if (r->call_op != MJ_LOWER_OP_ANY &&
            (r->call_op != call_op ||
             (int)r->ncases != ncases ||
             (int)r->nargs != nargs))
        {
            continue;
        }
        int rc = r->fn(&ctx);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/* ---- Declarative whole-handler dispatch (lower/handlers.def) ---- */

static int
expand_call_poly_exact(MJMethod *m, uint32_t w)
{
    int inl = _PyMethodJit_TryInlineCallPoly(m, w);
    if (inl != 0) {
        return inl < 0 ? -1 : 0;
    }
    return _PyMethodJit_ExpandCallPolyExactAt(
        m, w, m->winfo[w].entry_block, 0);
}

static int
expand_unpack_tuple(MJMethod *m, uint32_t w)
{
    return _PyMethodSpecial_ExpandUnpackSeq(m, w, 0);
}

static int
expand_unpack_list(MJMethod *m, uint32_t w)
{
    return _PyMethodSpecial_ExpandUnpackSeq(m, w, 1);
}

static int
expand_binary_generic_fb(MJMethod *m, uint32_t w, int32_t entry_bid,
                         uint8_t force_cold, int32_t due_bid)
{
    return _PyMethodSpecial_ExpandBinaryGeneric(
        m, w, 0, entry_bid, force_cold, due_bid);
}

static int
expand_add_generic_fb(MJMethod *m, uint32_t w, int32_t entry_bid,
                      uint8_t force_cold, int32_t due_bid)
{
    return _PyMethodSpecial_ExpandBinaryGeneric(
        m, w, 1, entry_bid, force_cold, due_bid);
}

static int
expand_special_generic_entry(MJMethod *m, uint32_t w, MJSpecialHandler kind)
{
    int32_t due_bid = _PyMethodCfg_GetInterpretBlock(m, w).v;
    if (due_bid < 0) {
        return -1;
    }
    return _PyMethodJit_SpecialDescs[kind].expand_generic(
        m, w, m->winfo[w].entry_block, 0, due_bid);
}

static int
expand_unpack_generic_entry(MJMethod *m, uint32_t w)
{
    return expand_special_generic_entry(m, w, MJ_SPECIAL_UNPACK_GENERIC);
}

static int
expand_binary_generic_entry(MJMethod *m, uint32_t w)
{
    return expand_special_generic_entry(m, w, MJ_SPECIAL_BINARY_GENERIC);
}

static int
expand_add_generic_entry(MJMethod *m, uint32_t w)
{
    return expand_special_generic_entry(m, w, MJ_SPECIAL_ADD_GENERIC);
}

static int
expand_send_generic_entry(MJMethod *m, uint32_t w)
{
    return expand_special_generic_entry(m, w, MJ_SPECIAL_SEND_GENERIC);
}

const MJSpecialDesc _PyMethodJit_SpecialDescs[MJ_SPECIAL_COUNT] = {
#define MJ_LOWER_HANDLER(kind, h0, h1, chk, has_gen, gen_extra, exp_fn, gen_fn) \
    [(kind)] = {                                                                 \
        {(h0), (h1)}, (chk), (has_gen), (gen_extra), (exp_fn), (gen_fn),         \
    },
#include "handlers.def"
#undef MJ_LOWER_HANDLER
};

int
_PyMethodJit_ExpandSpecial(MJMethod *m, uint32_t w, MJSpecialHandler kind)
{
    assert(kind > MJ_SPECIAL_NONE && kind < MJ_SPECIAL_COUNT);
    const MJSpecialDesc *d = &_PyMethodJit_SpecialDescs[kind];
    assert(d->expand != NULL);
    return d->expand(m, w);
}

#endif  /* _PY_JIT_SUPPORTED */
