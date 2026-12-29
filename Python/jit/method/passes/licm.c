/*
 * Dominator-driven loop-invariant code motion for the Method JIT.
 * _PyMethodPass_DomOpt (opt.c) invokes _PyMethodOpt_DomLicm after building
 * MJDomTree and propagating forward MJDomFacts to hoist invariant guards,
 * multi-load field/global chains, and pure 2D MemoryView buffer leases into a
 * hot preheader block.
 *
 * Loops are scanned innermost-first and claimed once so inner 2D buffer
 * loops hoist before enclosing loops. Hoisted guards route failures to cold
 * exits, and hoisted 2D buffer leases place matching releases on every loop
 * exit and eval-breaker poll (bailing out if Python execution or aliasing
 * stores intervene). Dominator/loop detection and scalar fact transfer live
 * in dom.c and opt.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_interpframe.h"
#include "jit_facts.h"              // _PyJIT_FACT_*
#include "jit_method.h"
#include "pycore_object.h"          // _Py_IsImmortal(), _PyRop_ActiveBufferLease
#include "jit_intrinsic_emit.h"
#include "jit_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"
#include "cfg_iter.h"

typedef enum {
    MJ_LICM_NODE_FRAME  = 0,
    MJ_LICM_NODE_THREAD = 1,
    MJ_LICM_NODE_CONST  = 2,
    MJ_LICM_NODE_SLOT   = 3,
    MJ_LICM_NODE_FIELD  = 4,
    MJ_LICM_NODE_OP     = 5,
} MJLicmNodeKind;

typedef struct {
    uint8_t  kind;
    uint8_t  rep;
    uint8_t  nargs;
    uint8_t  worth_hoist;
    int8_t   need_num_slot;     /* >= 0 if val.AsDouble relies on cand_num_slots */
    uint16_t op;                /* _PyJIT_OP_* for FIELD/OP */
    uint16_t field;             /* _PyJIT_FIELD_* for FIELD, else _PyJIT_FIELD_COUNT */
    int16_t  slot;              /* frame slot for SLOT, else -1 */
    int16_t  arg[2];            /* child node indices, or -1 */
    int64_t  imm;               /* const imm or field index */
    int16_t  chain_idx;         /* >= 0 if promoted to chains[], else -1 */
} MJLicmNode;

typedef struct {
    MJLicmNode nodes[MJ_LICM_MAX_NODES];
    int        nnodes;
    uint64_t   used_num_slots;  /* slots needing INLINE_NUMBER guard in preheader */
} MJLicmDag;

typedef struct {
    int16_t  node_idx;
    uint8_t  rep;
    uint16_t tpl_slot;
} MJLicmChain;

typedef struct {
    uint32_t bid;
    uint32_t ins_k;
    int chain_idx;
} MJLicmUse;

typedef struct {
    int16_t slot;               /* >= 0 for invariant slot; -1 for active buffer lease */
    uint16_t base_field;        /* _PyJIT_FIELD_COUNT for 1-hop, else 1st-hop field */
    uint16_t field;
    uint16_t cmp_op;            /* _PyJIT_OP_arith_{Eq,Ne,LtU} */
    uint8_t field_rep;
    uint64_t mask;              /* 0 = unmasked, nonzero = (val & mask) */
    uint64_t imm;
} MJLicmFieldGuard;

#define MJ_LICM_HEAP_ITER   ((uint8_t)(1u << 7))

static inline int
mj_licm_is_iter_cursor_field(uint16_t field)
{
    return field == _PyJIT_FIELD_RangeIter_start ||
           field == _PyJIT_FIELD_RangeIter_len ||
           field == _PyJIT_FIELD_ListIter_index ||
           field == _PyJIT_FIELD_TupleIter_index ||
           field == _PyJIT_FIELD_Enumerate_index;
}

/* Metadata-driven invariance predicate backed by _PyJit_Fields[] and lmh. */
static inline int
mj_licm_field_is_invariant(uint16_t field, int64_t imm, uint8_t lmh)
{
    if (field >= _PyJIT_FIELD_COUNT) {
        return 0;
    }
    const _PyJitFieldInfo *fi = &_PyJit_Fields[field];
    if (_PyJitField_IsImmutable(field)) {
        return 1;
    }
    if (fi->is_init && fi->shape == _PyJIT_SHAPE_INLINE && imm >= 0) {
        return 1;
    }
    if (mj_licm_is_iter_cursor_field(field) && (lmh & MJ_LICM_HEAP_ITER) != 0) {
        return 0;
    }
    if (fi->heap_class != _PyJIT_HEAP_NONE && (lmh & fi->heap_class) == 0) {
        if (fi->shape == _PyJIT_SHAPE_SCALAR && !fi->owned) {
            return 1;
        }
        if (fi->shape == _PyJIT_SHAPE_POINTED && imm < 0) {
            return 1;
        }
    }
    return 0;
}

static inline int
mj_licm_is_lease_field(uint16_t field)
{
    static_assert(_PyJIT_FIELD_BufferLeaseView_fmt_code -
                  _PyJIT_FIELD_BufferLeaseView_buf == 5,
                  "BufferLeaseView invariant fields must remain contiguous");
    return field >= _PyJIT_FIELD_BufferLeaseView_buf &&
           field <= _PyJIT_FIELD_BufferLeaseView_fmt_code;
}

/* Verify that slot `sl` is proven (in non-NULL hf or hoist_f) to hold a
 * non-NULL PyObject* whose C layout safely owns `field` before emitting a
 * speculative preheader load. */
static int
mj_licm_slot_proves_field_layout(const MJDomFacts *hf, const MJDomFacts *hoist_f,
                                 int sl, uint16_t field)
{
    if (sl < 0 || sl >= MJ_DOM_MAX_SLOTS) {
        return 0;
    }
    uint64_t bit = 1ULL << sl;
    uint64_t non_obj = 0;
    uint64_t obj_bits = 0;
    const MJSlotObjFact *hso = NULL;
    const MJSlotObjFact *lso = NULL;
    if (hf != NULL) {
        non_obj |= hf->slot_is_int | hf->slot_is_float |
                   hf->slot_is_tagged_index;
        obj_bits |= hf->slot_is_obj;
        hso = _PyMethodOpt_DomFindObjConst(hf, sl);
    }
    if (hoist_f != NULL) {
        non_obj |= hoist_f->slot_is_int | hoist_f->slot_is_float |
                   hoist_f->slot_is_tagged_index;
        obj_bits |= hoist_f->slot_is_obj;
        lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
    }
    if ((non_obj & bit) != 0) {
        return 0;
    }
    const void *exact_tp = (hso != NULL && hso->exact_tp != NULL)
        ? hso->exact_tp
        : ((lso != NULL) ? lso->exact_tp : NULL);
    int is_obj = ((obj_bits & bit) != 0) ||
                 (exact_tp != NULL) ||
                 (hso != NULL && (hso->type_ver != 0 || hso->shape != 0)) ||
                 (lso != NULL && (lso->type_ver != 0 || lso->shape != 0));
    if (!is_obj) {
        return 0;
    }
    return _PyJitField_OwnerMatchesType(field, exact_tp);
}

/* Verify that a 2-hop pointer chain (base_field -> field) dereferences a
 * guaranteed non-NULL sub-object pointer whose C struct owns `field`. */
static int
mj_licm_two_hop_layout_valid(uint16_t base_field, uint16_t field)
{
    if (base_field == _PyJIT_FIELD_Dict_keys) {
        switch (field) {
            case _PyJIT_FIELD_DictKeys_kind:
            case _PyJIT_FIELD_DictKeys_log2_size:
            case _PyJIT_FIELD_DictKeys_index_bytes:
            case _PyJIT_FIELD_DictKeys_version:
            case _PyJIT_FIELD_DictKeys_usable:
            case _PyJIT_FIELD_DictKeys_nentries:
                return 1;
            default:
                return 0;
        }
    }
    if (base_field == _PyJIT_FIELD_Object_type) {
        switch (field) {
            case _PyJIT_FIELD_Type_version:
            case _PyJIT_FIELD_Type_flags:
            case _PyJIT_FIELD_Type_basicsize:
            case _PyJIT_FIELD_Type_as_mapping:
            case _PyJIT_FIELD_Type_vectorcall:
            case _PyJIT_FIELD_Type_attr_flags:
            case _PyJIT_FIELD_Type_primary_depth:
            case _PyJIT_FIELD_Type_mro_in_primary:
            case _PyJIT_FIELD_Type_hash:
            case _PyJIT_FIELD_Type_prop_bloom:
            case _PyJIT_FIELD_Type_value_getattro:
            case _PyJIT_FIELD_Type_value_setattro:
            case _PyJIT_FIELD_Type_value_iternext:
            case _PyJIT_FIELD_Type_iteritem:
                return 1;
            default:
                return 0;
        }
    }
    return 0;
}

static int
mj_licm_slot_not_written_before(const _PyJitIR *ir, int sl, uint32_t limit_k)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t k = 0; k < limit_k; k++) {
        int ws = -1;
        if (mj_is_cur_frame_slot_store(ir, &sp.ins[k], &ws)) {
            if (ws == sl) {
                return 0;
            }
            continue;
        }
        if (mj_ins_may_write_frame_slots(ir, &sp.ins[k])) {
            return 0;
        }
    }
    return 1;
}

static int
mj_licm_op_result_is_safe_leaf(uint16_t op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    for (int ei = 0; ei < info->nensures; ei++) {
        if (info->ensures[ei].subject != _PyJIT_FACT_RESULT) {
            continue;
        }
        uint8_t ef = info->ensures[ei].fact;
        const void *etp = (ef == _PyJIT_FACT_EXACT)
            ? info->ensures[ei].type
            : _PyJit_Facts[ef].type;
        if ((_PyJit_Facts[ef].implies & _PyJIT_FACTS_UNCOUNTED) != 0 ||
            mj_type_is_safe_leaf(etp))
        {
            return 1;
        }
    }
    return 0;
}

static _PyJitRef
mj_licm_strip_dup(JitInsSpan sp, _PyJitRef r)
{
    for (int depth = 0; depth < 8 && r < sp.n; depth++) {
        if (sp.ins[r].op == _PyJIT_OP_own_Dup && sp.ins[r].nargs == 1) {
            r = _PyJitSpan_Operands(sp, &sp.ins[r])[0];
            continue;
        }
        break;
    }
    return r;
}

static int
mj_licm_slot_unchanged_between(const _PyJitIR *ir, uint32_t from, uint32_t to,
                               int sl)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t j = from + 1; j < to; j++) {
        const _PyJitIns *ji = &sp.ins[j];
        int wsl = -1;
        if (mj_is_cur_frame_slot_store(ir, ji, &wsl)) {
            if (wsl == sl || wsl < 0) {
                return 0;
            }
            continue;
        }
        if (ji->op == _PyJIT_OP_own_Close) {
            if (ji->nargs >= 1) {
                _PyJitRef cv = _PyJitSpan_Operands(sp, ji)[0];
                int csl = -1;
                if (cv < j &&
                    mj_is_cur_frame_slot_load(ir, &sp.ins[cv], &csl) &&
                    csl == sl)
                {
                    return 0;
                }
            }
            if (!_PyJitClose_MayInvokeDealloc(ji)) {
                continue;
            }
            return 0;
        }
        if (mj_is_frame_slot_addr_for(ji, sl) ||
            mj_ins_may_write_frame_slots(ir, ji))
        {
            return 0;
        }
    }
    return 1;
}

/* True if value `r` in `ir` is guaranteed to be a leaf value whose own.Close
 * can never run Python code, __del__, weakref callbacks, or finalizer draining
 * (NULL, inline int/float, tagged index, constant word, op ensuring a safe
 * leaf type, freshly initialized safe-leaf object, or slot proven uncounted or
 * exact safe leaf in blk_in_f). */
static int
mj_licm_val_is_leaf_non_reentrant(const _PyJitIR *ir, _PyJitRef r,
                                  const MJDomFacts *blk_in_f,
                                  uint64_t leaf_tpl_mask)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (r >= sp.n) {
        return 0;
    }
    const _PyJitIns *def = &sp.ins[r];
    if (_PyMethodOpt_InsResultIsUncounted(def) ||
        def->op == _PyJIT_OP_arith_BoxFloat ||
        def->op == _PyJIT_OP_core_Const ||
        def->op == _PyJIT_OP_val_None ||
        mj_licm_op_result_is_safe_leaf(def->op))
    {
        return 1;
    }
    if (def->op == _PyJIT_OP_val_FromObject && def->nargs == 1) {
        _PyJitRef pobj = _PyJitSpan_Operands(sp, def)[0];
        for (uint32_t j = 0; j < r; j++) {
            const _PyJitIns *ji = &sp.ins[j];
            if (ji->op == _PyJIT_OP_obj_InitField &&
                ji->field == _PyJIT_FIELD_Object_type && ji->nargs == 2)
            {
                const _PyJitRef *ja = _PyJitSpan_Operands(sp, ji);
                if (ja[0] == pobj && ja[1] < j &&
                    sp.ins[ja[1]].op == _PyJIT_OP_core_Const &&
                    mj_type_is_safe_leaf(
                        (const void *)(uintptr_t)sp.ins[ja[1]].imm))
                {
                    return 1;
                }
            }
        }
    }
    if (def->op == _PyJIT_OP_tpl_Load && def->imm >= 0 && def->imm < 64 &&
        (leaf_tpl_mask & (1ULL << def->imm)) != 0)
    {
        return 1;
    }
    if (def->op == _PyJIT_OP_own_Dup && def->nargs == 1) {
        _PyJitRef inner = _PyJitSpan_Operands(sp, def)[0];
        return mj_licm_val_is_leaf_non_reentrant(ir, inner, blk_in_f,
                                                 leaf_tpl_mask);
    }
    int sl = -1;
    if (blk_in_f != NULL &&
        mj_is_cur_frame_slot_load(ir, def, &sl) &&
        sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
        mj_licm_slot_not_written_before(ir, sl, (uint32_t)r))
    {
        uint64_t bit = 1ULL << sl;
        if ((blk_in_f->slot_is_uncounted & bit) != 0) {
            return 1;
        }
        if ((blk_in_f->slot_epoch_tentative & bit) == 0) {
            const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(blk_in_f, sl);
            if (so != NULL && mj_type_is_safe_leaf(so->exact_tp)) {
                return 1;
            }
        }
    }
    return 0;
}

/* True if `r` produces a value compatible with
 * `_PyMethodJit_BeEmitSlotNoObjectCloseGuard` (NULL, uncounted/inline scalar,
 * None, bool, or cold BoxI64/BoxFloat overflow).  Used by
 * `mj_licm_scan_block_leaf_slots` so slots that hold counted heap objects in
 * the loop body (e.g. baked class-attr constants or str/bytes/range values)
 * are never placed in `noobj_guard_slots`, avoiding deterministic preheader
 * deopts on OSR re-entry mid-loop. */
static int
mj_licm_val_compatible_with_noobj_guard(const _PyJitIR *ir, _PyJitRef r,
                                        const MJDomFacts *blk_in_f,
                                        uint64_t box_i64_tpl_mask)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (r >= sp.n) {
        return 0;
    }
    const _PyJitIns *def = &sp.ins[r];
    if (_PyMethodOpt_InsResultIsUncounted(def) ||
        def->op == _PyJIT_OP_val_None ||
        def->op == _PyJIT_OP_arith_BoxFloat)
    {
        return 1;
    }
    if (def->op == _PyJIT_OP_core_Const) {
        if (def->rep != _PyJIT_REP_WORD) {
            return 1;
        }
        PyValueBorrow cv = {(uintptr_t)def->imm};
        if (PyValue_IsNull(cv) || !PyValue_IsObject(cv)) {
            return 1;
        }
        PyObject *obj = PyValue_AsKnownObjectBorrow(cv);
        return Py_IsNone(obj) || PyBool_Check(obj);
    }
    if (def->op == _PyJIT_OP_tpl_Load && def->imm >= 0 && def->imm < 64 &&
        (box_i64_tpl_mask & (1ULL << def->imm)) != 0)
    {
        return 1;
    }
    if (def->op == _PyJIT_OP_own_Dup && def->nargs == 1) {
        _PyJitRef inner = _PyJitSpan_Operands(sp, def)[0];
        return mj_licm_val_compatible_with_noobj_guard(
            ir, inner, blk_in_f, box_i64_tpl_mask);
    }
    int sl = -1;
    if (blk_in_f != NULL &&
        mj_is_cur_frame_slot_load(ir, def, &sl) &&
        sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
        mj_licm_slot_not_written_before(ir, sl, (uint32_t)r))
    {
        if ((blk_in_f->slot_is_uncounted & (1ULL << sl)) != 0) {
            return 1;
        }
    }
    return 0;
}

/* True if own.Close at ins[k] closes a value proven non-reentrant: already
 * SAFE_DEALLOC, directly uncounted/safe-leaf, loaded from a slot in
 * `leaf_close_slots`, proven exact safe-leaf by an earlier guard, or proven
 * non-last owner (refcnt >= 2 via own.Dup of an unchanged live slot or
 * surviving slot alias). */
static int
mj_licm_close_is_non_reentrant(const _PyJitIR *ir, uint32_t k,
                               const MJDomFacts *blk_in_f,
                               uint64_t leaf_close_slots,
                               uint64_t leaf_tpl_mask,
                               const void **out_exact_tp)
{
    if (out_exact_tp != NULL) {
        *out_exact_tp = NULL;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op != _PyJIT_OP_own_Close) {
        return 0;
    }
    if (!_PyJitClose_MayInvokeDealloc(ins)) {
        return 1;
    }
    if (ins->nargs < 1) {
        return 0;
    }
    _PyJitRef r = _PyJitSpan_Operands(sp, ins)[0];
    if (r >= k) {
        return 0;
    }
    if (mj_licm_val_is_leaf_non_reentrant(ir, r, blk_in_f, leaf_tpl_mask)) {
        if (out_exact_tp != NULL && blk_in_f != NULL) {
            _PyJitRef vroot = mj_licm_strip_dup(sp, r);
            int sl = -1;
            if (vroot < k && mj_is_cur_frame_slot_load(ir, &sp.ins[vroot], &sl) &&
                sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
                (blk_in_f->slot_epoch_tentative & (1ULL << sl)) == 0)
            {
                const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(blk_in_f, sl);
                if (so != NULL && mj_type_is_safe_leaf(so->exact_tp)) {
                    *out_exact_tp = so->exact_tp;
                }
            }
        }
        return 1;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, &sp.ins[r], &sl) &&
        sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
        (leaf_close_slots & (1ULL << sl)) != 0)
    {
        return 1;
    }
    /* Non-last owner (refcnt >= 2): r is own.Dup(...) and either its stripped
     * slot source or a distinct alias stored in a frame slot remains unchanged
     * through k. */
    if (sp.ins[r].op == _PyJIT_OP_own_Dup && sp.ins[r].nargs == 1) {
        _PyJitRef vroot = mj_licm_strip_dup(sp, r);
        int orig_sl = -1;
        if (vroot < k && mj_is_cur_frame_slot_load(ir, &sp.ins[vroot], &orig_sl) &&
            orig_sl >= 0 && mj_licm_slot_unchanged_between(ir, vroot, k, orig_sl))
        {
            return 1;
        }
        for (uint32_t st_k = vroot + 1; st_k < k; st_k++) {
            int dst_sl = -1;
            if (mj_is_cur_frame_slot_store(ir, &sp.ins[st_k], &dst_sl) &&
                dst_sl >= 0 && sp.ins[st_k].nargs >= 2)
            {
                _PyJitRef sval = _PyJitSpan_Operands(sp, &sp.ins[st_k])[1];
                if (sval != r && mj_licm_strip_dup(sp, sval) == vroot &&
                    mj_licm_slot_unchanged_between(ir, st_k, k, dst_sl))
                {
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Collect all cold blocks that can reach a hot interior block (x != h) of L
 * (e.g. ForIter.Range's BoxI64 overflow block B28->B30->B5).  Cold blocks that
 * target only h are external cold predecessors of h and are redirected through
 * the preheader instead of included in the loop interior.  Returns number of
 * cold blocks collected in cold_wk[], or -1 if overflow. */
typedef struct {
    const MJMethod *m;
    const uint8_t *in_loop;
    uint32_t nb;
    uint32_t hdr;
    uint32_t *cold_wk;
    int max_cold;
    uint8_t *in_cold_loop;
    int ncold;
} MJLicmColdCollectCtx;

static JitDataflowStep
mj_licm_collect_cold_sweep(void *ctx_p, uint32_t iter)
{
    (void)iter;
    MJLicmColdCollectCtx *c = (MJLicmColdCollectCtx *)ctx_p;
    int changed = 0;
    for (uint32_t cb = 0; cb < c->nb; cb++) {
        JitBlockId cbid = jit_block_id((int32_t)cb);
        if (!_PyMethodCfg_IsCold(c->m, cbid) || c->in_cold_loop[cb]) {
            continue;
        }
        int hits = 0;
        MJEdgeIter eit = mj_edge_iter_init(c->m, cbid);
        int32_t t;
        while (mj_edge_next(&eit, &t, NULL)) {
            if ((uint32_t)t < c->nb &&
                (((uint32_t)t != c->hdr && c->in_loop[t]) ||
                 c->in_cold_loop[t]))
            {
                hits = 1;
                break;
            }
        }
        if (hits) {
            if (c->ncold >= c->max_cold) {
                return JIT_DF_ABORT;
            }
            c->in_cold_loop[cb] = 1;
            c->cold_wk[c->ncold++] = cb;
            changed = 1;
        }
    }
    return changed ? JIT_DF_CHANGED : JIT_DF_CONVERGED;
}

static int
mj_licm_collect_loop_cold_blocks(const MJMethod *m, const MJDomTree *dt,
                                 const uint8_t *in_loop, uint32_t nb,
                                 const uint32_t *loop_wk, uint32_t lqt,
                                 uint32_t *cold_wk, int max_cold,
                                 uint8_t *in_cold_loop)
{
    memset(in_cold_loop, 0, (size_t)nb);
    /* Reverse BFS from hot interior (x != h) cold_rejoin blocks in L through
     * cold predecessors (loop_wk[0] is the loop header h). */
    uint32_t hdr = (lqt > 0) ? loop_wk[0] : UINT32_MAX;
    uint8_t any_cr = 0;
    for (uint32_t i = 1; i < lqt; i++) {
        if (dt->is_cold_rejoin[loop_wk[i]]) {
            any_cr = 1;
            break;
        }
    }
    if (!any_cr) {
        return 0;
    }
    MJLicmColdCollectCtx sctx = {
        .m = m,
        .in_loop = in_loop,
        .nb = nb,
        .hdr = hdr,
        .cold_wk = cold_wk,
        .max_cold = max_cold,
        .in_cold_loop = in_cold_loop,
        .ncold = 0,
    };
    JitDataflowSpec spec = {
        .sweep = mj_licm_collect_cold_sweep,
        .ctx = &sctx,
        .max_iters = (uint32_t)(max_cold > 0 ? max_cold + 1 : 1),
    };
    if (!_PyJitDataflow_Solve(&spec, NULL).converged) {
        return -1;
    }
    return sctx.ncold;
}

/* True if `r` in block `bi` is a buffer-data or fresh-allocation pointer
 * (derived from MemoryView.buf, BufferLeaseView.buf, ByteArray.start,
 * FreeList.freelist, MiPage.free, or a tpl slot whose producers across `m`
 * all derive from such pointers), which can never alias Frame.slots[] or
 * pre-existing live container metadata fields. */
static int
mj_licm_ptr_is_buffer_data(const MJMethod *m, const MJDomTree *dt,
                           uint32_t bi, _PyJitRef r, int depth)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (r >= sp.n || depth > 5) {
        return 0;
    }
    const _PyJitIns *ins = &sp.ins[r];
    if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs == 1) {
        return ins->field == _PyJIT_FIELD_MemoryView_buf ||
               ins->field == _PyJIT_FIELD_BufferLeaseView_buf ||
               ins->field == _PyJIT_FIELD_ByteArray_start ||
               ins->field == _PyJIT_FIELD_FreeList_freelist ||
               ins->field == _PyJIT_FIELD_MiPage_free;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt && ins->nargs >= 1) {
        return mj_licm_ptr_is_buffer_data(m, dt, bi,
                                          _PyJitSpan_Operands(sp, ins)[0],
                                          depth + 1);
    }
    if (ins->op == _PyJIT_OP_tpl_Load && ins->imm >= 0 && dt != NULL) {
        int64_t tsl = ins->imm;
        int32_t cur = dt->idom[bi];
        for (int hops = 0; hops < 4 && cur >= 0 && (uint32_t)cur < dt->nb; hops++) {
            const _PyJitIR *cir = _PyMethodCfg_BlockIR(m, jit_block_id(cur));
            JitInsSpan csp = _PyJitIR_Span(cir);
            for (int32_t k = (int32_t)csp.n - 1; k >= 0; k--) {
                if (csp.ins[k].op == _PyJIT_OP_tpl_Store &&
                    csp.ins[k].imm == tsl && csp.ins[k].nargs >= 1)
                {
                    return mj_licm_ptr_is_buffer_data(
                        m, dt, (uint32_t)cur,
                        _PyJitSpan_Operands(csp, &csp.ins[k])[0], depth + 1);
                }
            }
            cur = dt->idom[cur];
        }
        /* Diamond producer fallback (e.g. inline freelist vs mimalloc alloc
         * merging before string payload init): walk backward up to 16
         * predecessors and verify every reaching definition of `tsl` is a
         * buffer or fresh-allocation pointer. */
        uint32_t nb = _PyMethodCfg_NumBlocks(m);
        uint32_t q[16];
        uint32_t vis[16];
        int qh = 0, qt = 0, nvis = 0;
        q[qt++] = bi;
        vis[nvis++] = bi;
        int found = 0;
        while (qh < qt) {
            uint32_t u = q[qh++];
            int npreds = 0;
            for (uint32_t pb = 0; pb < nb; pb++) {
                JitBlockId p_id = jit_block_id((int32_t)pb);
                if (!mj_block_targets(m, p_id, (int32_t)u, MJ_EDGE_ALL)) {
                    continue;
                }
                npreds++;
                const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, p_id);
                if (pir == NULL) {
                    return 0;
                }
                if (_PyMethodCfg_TermKind(m, p_id) == MJ_TERM_CASES) {
                    const MJTermCases *cases = _PyMethodCfg_TermCases(m, p_id);
                    int nsucc = mj_term_nsucc(m, p_id);
                    for (int si = 0; si < nsucc; si++) {
                        if (_PyMethodCfg_Succ(m, p_id, si).v == (int32_t)u &&
                            cases->payload_slot[si] == tsl)
                        {
                            return 0;
                        }
                    }
                }
                JitInsSpan psp = _PyJitIR_Span(pir);
                int def_k = -1;
                for (int32_t k = (int32_t)psp.n - 1; k >= 0; k--) {
                    if (psp.ins[k].op == _PyJIT_OP_tpl_Store &&
                        psp.ins[k].imm == tsl)
                    {
                        def_k = (int)k;
                        break;
                    }
                }
                if (def_k >= 0) {
                    if (psp.ins[def_k].nargs < 1 ||
                        !mj_licm_ptr_is_buffer_data(
                            m, dt, pb,
                            _PyJitSpan_Operands(psp, &psp.ins[def_k])[0],
                            depth + 1))
                    {
                        return 0;
                    }
                    found = 1;
                    continue;
                }
                if (_PyMethodCfg_EntryKind(m, p_id) != MJ_ENTRY_INTERNAL) {
                    return 0;
                }
                int seen = 0;
                for (int vi = 0; vi < nvis; vi++) {
                    if (vis[vi] == pb) {
                        seen = 1;
                        break;
                    }
                }
                if (!seen) {
                    if (nvis >= 16 || qt >= 16) {
                        return 0;
                    }
                    vis[nvis++] = pb;
                    q[qt++] = pb;
                }
            }
            if (npreds == 0) {
                return 0;
            }
        }
        return found;
    }
    return 0;
}

/* Return the bitmask of tpl slots guaranteed to hold a leaf non-reentrant
 * value (exact PyLong from arith.BoxI64 or an uncounted value written by
 * trace.TplStore) on entry to block `bi` along every incoming CFG edge. */
static uint64_t
mj_licm_block_leaf_tpl(const MJMethod *m, const MJDomTree *dt,
                       uint32_t nb, uint32_t h, uint32_t bi,
                       int noobj_only)
{
    if (bi == h || (!_PyMethodCfg_IsCold(m, jit_block_id((int32_t)bi)) &&
                    (dt->is_must_ext[bi] || dt->is_jw_hdr[bi])))
    {
        return 0;
    }
    uint64_t mask = ~0ULL;
    int npreds = 0;
    for (uint32_t p = 0; p < nb; p++) {
        JitBlockId p_id = jit_block_id((int32_t)p);
        MJEdgeIter eit = mj_edge_iter_init(m, p_id);
        int32_t dst;
        int is_guard;
        while (mj_edge_next(&eit, &dst, &is_guard)) {
            if (dst != (int32_t)bi) {
                continue;
            }
            if (is_guard || eit.kind != MJ_EDGE_SUCC) {
                return 0;
            }
            uint16_t s = eit.idx;
            npreds++;
            uint64_t emask = 0;
            const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, p_id);
            JitInsSpan psp = _PyJitIR_Span(pir);
            for (uint32_t k = 0; k < psp.n; k++) {
                const _PyJitIns *ins = &psp.ins[k];
                if (ins->op == _PyJIT_OP_tpl_Store &&
                    ins->imm >= 0 && ins->imm < 64 && ins->nargs >= 1)
                {
                    _PyJitRef v = _PyJitSpan_Operands(psp, ins)[0];
                    int ok = v < k && (noobj_only
                        ? mj_licm_val_compatible_with_noobj_guard(pir, v, NULL, 0ULL)
                        : mj_licm_val_is_leaf_non_reentrant(pir, v, NULL, 0ULL));
                    if (ok) {
                        emask |= (1ULL << ins->imm);
                    }
                    else {
                        emask &= ~(1ULL << ins->imm);
                    }
                }
            }
            if (_PyMethodCfg_TermKind(m, p_id) == MJ_TERM_CASES) {
                const MJTermCases *cases = _PyMethodCfg_TermCases(m, p_id);
                if (cases->payload_slot[s] >= 0 && cases->payload_slot[s] < 64) {
                    int safe_res = noobj_only
                        ? (cases->call_op == _PyJIT_OP_arith_BoxI64)
                        : mj_licm_op_result_is_safe_leaf(cases->call_op);
                    if (s == 0 && safe_res) {
                        emask |= (1ULL << cases->payload_slot[0]);
                    }
                    else {
                        emask &= ~(1ULL << cases->payload_slot[s]);
                    }
                }
            }
            mask &= emask;
            if (mask == 0) {
                return 0;
            }
        }
    }
    return (npreds > 0) ? mask : 0;
}

/* Scan one block of loop L for non-leaf slot stores, escaping slot addresses,
 * and non-NODRAIN slot closes (helper for mj_licm_refine_loop_effects). */
static void
mj_licm_scan_block_leaf_slots(const _PyJitIR *ir, const MJDomFacts *bf,
                              uint64_t blk_box_i64_tpl, int iter,
                              uint64_t *non_leaf_written,
                              uint64_t *closed_slots)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            if (sl < 0 || sl >= MJ_DOM_MAX_SLOTS || ins->nargs < 2 ||
                (*non_leaf_written & (1ULL << sl)))
            {
                continue;
            }
            _PyJitRef val = _PyJitSpan_Operands(sp, ins)[1];
            if (mj_licm_val_compatible_with_noobj_guard(ir, val, bf,
                                                        blk_box_i64_tpl))
            {
                continue;
            }
            /* Allow copies of another slot that is itself leaf-only
             * (e.g. LocalRead.Bound temp = i). */
            _PyJitRef src = val;
            if (src < k && sp.ins[src].op == _PyJIT_OP_own_Dup &&
                sp.ins[src].nargs == 1)
            {
                src = _PyJitSpan_Operands(sp, &sp.ins[src])[0];
            }
            int src_sl = -1;
            if (!(src < k &&
                  mj_is_cur_frame_slot_load(ir, &sp.ins[src], &src_sl) &&
                  src_sl >= 0 && src_sl < MJ_DOM_MAX_SLOTS &&
                  !(*non_leaf_written & (1ULL << src_sl))))
            {
                *non_leaf_written |= (1ULL << sl);
            }
            continue;
        }
        if (iter > 0) {
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr) {
            *non_leaf_written = ~0ULL;
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots)
        {
            if (ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
                *non_leaf_written |= (1ULL << ins->imm);
            }
            else {
                *non_leaf_written = ~0ULL;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close &&
            _PyJitClose_MayInvokeDealloc(ins) && ins->nargs >= 1)
        {
            _PyJitRef r = _PyJitSpan_Operands(sp, ins)[0];
            if (r < k && mj_is_cur_frame_slot_load(ir, &sp.ins[r], &sl) &&
                sl >= 0 && sl < MJ_DOM_MAX_SLOTS)
            {
                *closed_slots |= (1ULL << sl);
            }
        }
    }
}

typedef struct {
    const MJMethod *m;
    const MJDomTree *dt;
    const MJDomFacts *in_f;
    uint32_t nb;
    const uint32_t *loop_wk;
    uint32_t lqt;
    const uint32_t *cold_wk;
    uint32_t total_blks;
    uint32_t h;
    uint64_t non_leaf_written;
    uint64_t closed_slots;
} MJLicmLeafScanCtx;

static JitDataflowStep
mj_licm_leaf_scan_sweep(void *ctx_p, uint32_t iter)
{
    MJLicmLeafScanCtx *c = (MJLicmLeafScanCtx *)ctx_p;
    uint64_t prev_nlw = c->non_leaf_written;
    for (uint32_t idx = 0; idx < c->total_blks; idx++) {
        uint32_t bi = (idx < c->lqt) ? c->loop_wk[idx] : c->cold_wk[idx - c->lqt];
        const MJDomFacts *bf = (idx < c->lqt) ? &c->in_f[bi] : NULL;
        uint64_t blk_box_i64_tpl =
            mj_licm_block_leaf_tpl(c->m, c->dt, c->nb, c->h, bi, 1);
        mj_licm_scan_block_leaf_slots(
            _PyMethodCfg_BlockIR(c->m, jit_block_id((int32_t)bi)), bf,
            blk_box_i64_tpl, (int)iter, &c->non_leaf_written, &c->closed_slots);
    }
    return (iter > 0u && c->non_leaf_written == prev_nlw)
        ? JIT_DF_CONVERGED : JIT_DF_CHANGED;
}

typedef struct {
    const MJMethod *m;
    const uint32_t *loop_wk;
    uint32_t lqt;
    const uint32_t *cold_wk;
    uint32_t total_blks;
    uint64_t need_guard_set;
} MJLicmGuardClosureCtx;

static JitDataflowStep
mj_licm_guard_closure_sweep(void *ctx_p, uint32_t iter)
{
    (void)iter;
    MJLicmGuardClosureCtx *c = (MJLicmGuardClosureCtx *)ctx_p;
    uint64_t prev = c->need_guard_set;
    for (uint32_t idx = 0; idx < c->total_blks; idx++) {
        uint32_t bi = (idx < c->lqt) ? c->loop_wk[idx] : c->cold_wk[idx - c->lqt];
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(c->m, jit_block_id((int32_t)bi));
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            int sl = -1;
            if (!mj_is_cur_frame_slot_store(ir, ins, &sl) ||
                sl < 0 || sl >= MJ_DOM_MAX_SLOTS ||
                !(c->need_guard_set & (1ULL << sl)) || ins->nargs < 2)
            {
                continue;
            }
            _PyJitRef src = _PyJitSpan_Operands(sp, ins)[1];
            if (src < k && sp.ins[src].op == _PyJIT_OP_own_Dup &&
                sp.ins[src].nargs == 1)
            {
                src = _PyJitSpan_Operands(sp, &sp.ins[src])[0];
            }
            int src_sl = -1;
            if (src < k &&
                mj_is_cur_frame_slot_load(ir, &sp.ins[src], &src_sl))
            {
                if (src_sl >= 0 && src_sl < MJ_DOM_MAX_SLOTS) {
                    c->need_guard_set |= (1ULL << src_sl);
                }
                else {
                    return JIT_DF_ABORT;
                }
            }
        }
    }
    return (c->need_guard_set == prev) ? JIT_DF_CONVERGED : JIT_DF_CHANGED;
}

/* Refine dt->loop_writes_slot[lid] and dt->loop_may_mutate_heap[lid] using
 * converged in_f[bi] facts, leaf-only slot close proofs (requiring a preheader
 * no-object-close guard on *out_noobj_guard_slots), and iterator-cursor field
 * separation so pure loops (e.g. for i in range(n): ...) accurately expose
 * loop-invariant container/buffer fields and slots. */
static void
mj_licm_refine_loop_effects(const MJMethod *m, const MJDomTree *dt,
                            const MJDomFacts *in_f, const uint8_t *in_loop,
                            uint32_t nb, const uint32_t *loop_wk, uint32_t lqt,
                            int16_t lid, uint32_t h, int loop_can_tpl,
                            const uint32_t *cold_wk, int ncold,
                            MJSlotSet *out_lws, uint8_t *out_lmh,
                            uint64_t *out_leaf_close_slots,
                            uint64_t *out_noobj_guard_slots)
{
    MJSlotSet raw_lws = dt->loop_writes_slot[lid];
    uint8_t raw_lmh = dt->loop_may_mutate_heap[lid];
    *out_lws = raw_lws;
    *out_lmh = raw_lmh;
    *out_leaf_close_slots = 0;
    *out_noobj_guard_slots = 0;
    if (loop_wk == NULL || lqt == 0 || in_f == NULL || in_loop == NULL || ncold < 0) {
        return;
    }

    /* Find slots that ONLY ever receive leaf non-reentrant values (or copies
     * of other leaf-only slots) across all blocks of L (hot + cold rejoins)
     * and have at least one non-NODRAIN close.  Any slot already known at loop
     * header `h` to hold a counted heap object cannot pass a preheader
     * no-object-close guard, so seed `non_leaf_written` with those slots.
     * Iterate to explicit fixpoint convergence via _PyJitDataflow_Solve and
     * fail closed if unconverged. */
    uint32_t total_blks = lqt + (uint32_t)ncold;
    MJLicmLeafScanCtx leaf_ctx = {
        .m = m,
        .dt = dt,
        .in_f = in_f,
        .nb = nb,
        .loop_wk = loop_wk,
        .lqt = lqt,
        .cold_wk = cold_wk,
        .total_blks = total_blks,
        .h = h,
        .non_leaf_written = in_f[h].slot_is_obj & ~in_f[h].slot_is_uncounted,
        .closed_slots = 0,
    };
    JitDataflowSpec leaf_spec = {
        .sweep = mj_licm_leaf_scan_sweep,
        .ctx = &leaf_ctx,
        .max_iters = (uint32_t)MJ_DOM_MAX_SLOTS + 1u,
    };
    bool nlw_converged = _PyJitDataflow_Solve(&leaf_spec, NULL).converged;
    uint64_t non_leaf_written = leaf_ctx.non_leaf_written;
    uint64_t closed_slots = leaf_ctx.closed_slots;

    /* Every slot copied into a leaf_close slot must also be guarded at preheader
     * entry (collect complete transitive closure of copy sources). */
    uint64_t leaf_close_slots = (loop_can_tpl && nlw_converged)
        ? (closed_slots & ~non_leaf_written) : 0ULL;
    uint64_t need_guard_set = leaf_close_slots;
    bool ng_converged = (need_guard_set == 0);
    if (need_guard_set != 0) {
        MJLicmGuardClosureCtx ng_ctx = {
            .m = m,
            .loop_wk = loop_wk,
            .lqt = lqt,
            .cold_wk = cold_wk,
            .total_blks = total_blks,
            .need_guard_set = need_guard_set,
        };
        JitDataflowSpec ng_spec = {
            .sweep = mj_licm_guard_closure_sweep,
            .ctx = &ng_ctx,
            .max_iters = (uint32_t)MJ_DOM_MAX_SLOTS + 1u,
        };
        ng_converged = _PyJitDataflow_Solve(&ng_spec, NULL).converged;
        need_guard_set = ng_ctx.need_guard_set;
    }
    if (!nlw_converged || !ng_converged) {
        leaf_close_slots = 0;
        need_guard_set = 0;
    }
    /* Guard every slot in `need_guard_set` at preheader entry: when `h` is an
     * external entry (so the preheader becomes the word's new external entry)
     * or when `in_f[h].slot_is_uncounted` reflects branch-edge facts, omitting
     * the preheader guard would let external entry reach a SAFE_DEALLOC close
     * with an unguarded counted object and violate V63's independent proof.
     * Post-LICM dom_opt folds any genuinely redundant preheader guard. */
    uint64_t need_guard = need_guard_set;
#if !defined(NDEBUG) || defined(Py_DEBUG)
    /* V63: confirm transitive copy-source closure of leaf_close_slots is
     * complete and every non-uncounted source is guarded. */
    if (leaf_close_slots != 0) {
        assert((leaf_close_slots & non_leaf_written) == 0);
        assert((leaf_close_slots & ~need_guard_set) == 0);
        assert(((need_guard_set & ~in_f[h].slot_is_uncounted) & ~need_guard) == 0);
        for (uint32_t idx = 0; idx < total_blks; idx++) {
            uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
            const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
            JitInsSpan sp = _PyJitIR_Span(ir);
            for (uint32_t k = 0; k < sp.n; k++) {
                const _PyJitIns *ins = &sp.ins[k];
                int sl = -1;
                if (!mj_is_cur_frame_slot_store(ir, ins, &sl) ||
                    sl < 0 || sl >= MJ_DOM_MAX_SLOTS ||
                    !(need_guard_set & (1ULL << sl)) || ins->nargs < 2)
                {
                    continue;
                }
                _PyJitRef src = _PyJitSpan_Operands(sp, ins)[1];
                if (src < k && sp.ins[src].op == _PyJIT_OP_own_Dup &&
                    sp.ins[src].nargs == 1)
                {
                    src = _PyJitSpan_Operands(sp, &sp.ins[src])[0];
                }
                int src_sl = -1;
                if (src < k &&
                    mj_is_cur_frame_slot_load(ir, &sp.ins[src], &src_sl))
                {
                    assert(src_sl >= 0 && src_sl < MJ_DOM_MAX_SLOTS);
                    assert((need_guard_set & (1ULL << src_sl)) != 0);
                }
            }
        }
    }
#endif

    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DEAD_STORE_SLOTS;
    MJSlotSet local_set = mj_slotset_from_nfixed(nfixed);
    MJSlotSet ws = mj_slotset_empty();
    uint8_t mh = 0;
    for (uint32_t idx = 0; idx < total_blks; idx++) {
        uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        const MJDomFacts *bf = (idx < lqt) ? &in_f[bi] : NULL;
        uint64_t blk_leaf_tpl = mj_licm_block_leaf_tpl(m, dt, nb, h, bi, 0);
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                /* MJSlotSet tracks slots 0..127 and saturates conservatively for >=128. */
                mj_slotset_add(&ws, jit_slot_from_int(sl));
                continue;
            }
            if (ins->op == _PyJIT_OP_frame_SlotAddr) {
                ws = mj_slotset_all();
                continue;
            }
            if (ins->op == _PyJIT_OP_obj_AddressAt &&
                ins->field == _PyJIT_FIELD_Frame_slots)
            {
                mj_slotset_add_i64(&ws, ins->imm);
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close &&
                mj_licm_close_is_non_reentrant(ir, k, bf, leaf_close_slots,
                                               blk_leaf_tpl, NULL))
            {
                continue;
            }
            if (_PyJitOp_IsRawMem(ins->op) && _PyJitOp_IsStore(ins->op) &&
                ins->nargs >= 1 &&
                mj_licm_ptr_is_buffer_data(
                    m, dt, bi, _PyJitSpan_Operands(sp, ins)[0], 0))
            {
                /* Buffer element store cannot alias Frame.slots[] or container
                 * struct metadata fields (only raw payload bytes). */
                continue;
            }
            if (!mj_slotset_is_all(&ws) && mj_ins_may_write_frame_slots(ir, ins)) {
                const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                if (info->binds_args || info->dead_frame ||
                    _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                    _PyJitOp_IsRawMem(ins->op))
                {
                    ws = mj_slotset_all();
                }
                else {
                    mj_slotset_union(&ws, &local_set);
                }
            }
            if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
                mj_licm_is_iter_cursor_field(ins->field))
            {
                mh |= MJ_LICM_HEAP_ITER;
                continue;
            }
            mh |= _PyMethodOpt_InsHeapEffects(ins);
        }
        MJTermEffects te;
        mj_term_effects(m, bid, &te);
        if (!te.leaves_frame) {
            if (!mj_slotset_is_all(&ws)) {
                if (te.writes_all_slots) {
                    ws = mj_slotset_all();
                }
                else if (te.writes_local_slots) {
                    mj_slotset_union(&ws, &local_set);
                }
            }
            mh |= te.heap_effects;
        }
    }
    /* If any remaining instruction can write local_set / run Python, cancel
     * leaf_close_slots (cannot assume slots remain leaf across Python calls). */
    if ((mh & MJ_HEAP_PYTHON) != 0) {
        *out_lws = raw_lws;
        *out_lmh = raw_lmh;
        *out_leaf_close_slots = 0;
        *out_noobj_guard_slots = 0;
        return;
    }
    mj_slotset_intersect(&ws, &raw_lws);
    *out_lws = ws;
    *out_lmh = mh;
    *out_leaf_close_slots = leaf_close_slots;
    *out_noobj_guard_slots = need_guard;
}

static void
mj_licm_mark_leaf_closes_nodrain(MJMethod *m, const MJDomTree *dt,
                                 const MJDomFacts *in_f, uint32_t nb,
                                 uint32_t h, const uint32_t *loop_wk,
                                 uint32_t lqt, const uint32_t *cold_wk,
                                 int ncold, uint64_t leaf_close_slots)
{
    uint32_t total = lqt + (uint32_t)(ncold > 0 ? ncold : 0);
    for (uint32_t idx = 0; idx < total; idx++) {
        uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
        JitBlockId bid = jit_block_id((int32_t)bi);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        (void)in_f;
        uint64_t blk_leaf_tpl = mj_licm_block_leaf_tpl(m, dt, nb, h, bi, 0);
        JitRewriter *rw = NULL;
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op != _PyJIT_OP_own_Close ||
                !_PyJitClose_MayInvokeDealloc(ins) || ins->nargs < 1)
            {
                continue;
            }
            _PyJitRef r = _PyJitSpan_Operands(sp, ins)[0];
            if (r >= k) {
                continue;
            }
            int mark = 0;
            uint8_t thint = 0;
            int sl = -1;
            if (mj_is_cur_frame_slot_load(ir, &sp.ins[r], &sl) &&
                sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
                (leaf_close_slots & (1ULL << sl)) != 0)
            {
                mark = 1;
            }
            else {
                const void *exact_tp = NULL;
                /* Only use block-local, template-slot, preheader-guarded, and
                 * non-last-owner proofs here (never in_f, which can carry
                 * branch-edge or multi-path facts beyond verifier V63). */
                if (mj_licm_close_is_non_reentrant(ir, k, NULL, leaf_close_slots,
                                                   blk_leaf_tpl, &exact_tp))
                {
                    mark = 1;
                    if (exact_tp == (const void *)&PyUnicode_Type) {
                        thint = _PyJIT_CLOSE_TYPE_UNICODE;
                    }
                }
            }
            if (mark) {
                if (rw == NULL) {
                    rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                    if (rw == NULL) {
                        m->failed = 1;
                        return;
                    }
                }
                if (thint != 0) {
                    (void)mj_rw_set_close_type_hint(rw, k, thint, 1);
                }
                else {
                    (void)mj_rw_set_close_safe_dealloc(rw, k);
                }
            }
        }
        if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
            m->failed = 1;
            return;
        }
    }
}

static int
mj_licm_ref_is_inv_slot(const _PyJitIR *ir, _PyJitRef r, uint64_t loop_writes,
                        int *out_sl)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (r >= sp.n) {
        return 0;
    }
    int sl = -1;
    if (!mj_is_cur_frame_slot_load(ir, &sp.ins[r], &sl) ||
        sl < 0 || sl >= MJ_DOM_MAX_SLOTS || (loop_writes & (1ULL << sl))) {
        return 0;
    }
    if (!mj_licm_slot_not_written_before(ir, sl, (uint32_t)r)) {
        return 0;
    }
    *out_sl = sl;
    return 1;
}

#ifndef Py_GIL_DISABLED
static inline int
mj_licm_ref_is_active_lease_ptr(const _PyJitIR *ir, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    return r < sp.n &&
           sp.ins[r].op == _PyJIT_OP_core_Const &&
           (uintptr_t)sp.ins[r].imm == (uintptr_t)&_PyRop_ActiveBufferLease;
}
#endif

static int
mj_licm_find_fguard(const MJLicmFieldGuard *fguards, int nfguards,
                    int16_t slot, uint16_t base_field, uint16_t field,
                    uint16_t cmp_op, uint64_t mask, uint64_t imm)
{
    for (int i = 0; i < nfguards; i++) {
        if (fguards[i].slot == slot &&
            fguards[i].base_field == base_field &&
            fguards[i].field == field &&
            fguards[i].cmp_op == cmp_op &&
            fguards[i].mask == mask &&
            fguards[i].imm == imm)
        {
            return i;
        }
    }
    return -1;
}

static int
mj_licm_tuple_index_proven_inbounds(const MJLicmFieldGuard *fguards,
                                    int nfguards, int sl, int64_t imm)
{
    if (imm < 0) {
        return 0;
    }
    for (int i = 0; i < nfguards; i++) {
        if (fguards[i].slot == (int16_t)sl &&
            fguards[i].base_field == _PyJIT_FIELD_COUNT &&
            fguards[i].field == _PyJIT_FIELD_Tuple_size &&
            fguards[i].mask == 0 &&
            fguards[i].cmp_op == _PyJIT_OP_arith_Eq &&
            (int64_t)fguards[i].imm > imm)
        {
            return 1;
        }
    }
    return 0;
}

static void
mj_licm_record_test_guard(const _PyJitIR *ir, const _PyJitIns *ci,
                          const _PyJitOpInfo *info, uint64_t lws,
                          uint64_t latch_int, uint64_t latch_flt,
                          uint8_t lmh, uint64_t scalar_mask, uint64_t obj_mask,
                          const MJDomFacts *hf, MJDomFacts *hoist_f)
{
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    for (int ti = 0; ti < info->ntests; ti++) {
        if (info->tests[ti].arg >= ci->nargs) {
            continue;
        }
        _PyJitRef r = ca[info->tests[ti].arg];
        uint8_t f = info->tests[ti].fact;
        int sl = -1;
        if (f == _PyJIT_FACT_INLINE_INT) {
            uint64_t eff_lws = lws & ~latch_int;
            if (!mj_licm_ref_is_inv_slot(ir, r, eff_lws, &sl)) {
                continue;
            }
            uint64_t bit = 1ULL << sl;
            if (!(hf->slot_is_int & bit) && !(obj_mask & bit) &&
                !(hoist_f->slot_is_float & bit))
            {
                hoist_f->slot_is_int |= bit;
                hoist_f->slot_is_uncounted |= bit;
            }
            continue;
        }
        if (f == _PyJIT_FACT_INLINE_FLOAT) {
            uint64_t eff_lws = lws & ~latch_flt;
            if (!mj_licm_ref_is_inv_slot(ir, r, eff_lws, &sl)) {
                continue;
            }
            uint64_t bit = 1ULL << sl;
            if (!(hf->slot_is_float & bit) && !(obj_mask & bit) &&
                !(hoist_f->slot_is_int & bit))
            {
                hoist_f->slot_is_float |= bit;
                hoist_f->slot_is_uncounted |= bit;
            }
            continue;
        }
        if (!mj_licm_ref_is_inv_slot(ir, r, lws, &sl)) {
            continue;
        }
        uint64_t bit = 1ULL << sl;
        if ((scalar_mask & bit) != 0) {
            continue;
        }
        if (f == _PyJIT_FACT_OBJECT && !(hf->slot_is_obj & bit)) {
            hoist_f->slot_is_obj |= bit;
        }
        else if (f == _PyJIT_FACT_EXACT && info->tests[ti].type != NULL) {
            const PyTypeObject *tp = (const PyTypeObject *)info->tests[ti].type;
            const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
            const MJSlotObjFact *lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
            if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
                (_PyJitType_HasImmutableClass(tp) || !(lmh & MJ_HEAP_PYTHON)) &&
                (hso == NULL || hso->exact_tp == NULL) &&
                (lso == NULL || lso->exact_tp == NULL))
            {
                hoist_f->slot_is_obj |= bit;
                MJSlotObjFact *so = _PyMethodOpt_DomFindObj(hoist_f, sl, 1);
                if (so != NULL) {
                    so->exact_tp = tp;
                }
            }
        }
    }
}

static void
mj_licm_record_field_const_guard(const _PyJitIR *ir, const MJGuardFact *gf,
                                 uint64_t lws, uint8_t lmh, int allow_fguards,
                                 int hoist_lease, const MJDomFacts *hf,
                                 const MJDomFacts *hoist_f,
                                 MJLicmFieldGuard *fguards, int *nfguards)
{
    if (!allow_fguards || *nfguards >= MJ_LICM_MAX_FGUARDS) {
        return;
    }
#ifndef Py_GIL_DISABLED
    if (hoist_lease && gf->base_field == _PyJIT_FIELD_COUNT &&
        mj_licm_is_lease_field(gf->field) &&
        mj_licm_ref_is_active_lease_ptr(ir, gf->val_ref))
    {
        if (mj_licm_find_fguard(fguards, *nfguards, -1, _PyJIT_FIELD_COUNT,
                                gf->field, gf->cmp_op, gf->mask, gf->uval) < 0)
        {
            fguards[(*nfguards)++] = (MJLicmFieldGuard){
                .slot = -1,
                .base_field = _PyJIT_FIELD_COUNT,
                .field = gf->field,
                .cmp_op = gf->cmp_op,
                .field_rep = gf->field_rep,
                .mask = gf->mask,
                .imm = gf->uval,
            };
        }
        return;
    }
#else
    (void)hoist_lease;
#endif
    if (!mj_licm_field_is_invariant(gf->field, -1, lmh)) {
        return;
    }
    int sl = -1;
    if (!mj_licm_ref_is_inv_slot(ir, gf->val_ref, lws, &sl)) {
        return;
    }
    if (gf->base_field == _PyJIT_FIELD_COUNT) {
        if (!mj_licm_slot_proves_field_layout(hf, hoist_f, sl, gf->field)) {
            return;
        }
    }
    else {
        if (!mj_licm_field_is_invariant(gf->base_field, -1, lmh) ||
            !mj_licm_slot_proves_field_layout(hf, hoist_f, sl, gf->base_field) ||
            !mj_licm_two_hop_layout_valid(gf->base_field, gf->field))
        {
            return;
        }
    }
    if (mj_licm_find_fguard(fguards, *nfguards, (int16_t)sl, gf->base_field,
                            gf->field, gf->cmp_op, gf->mask, gf->uval) < 0)
    {
        fguards[(*nfguards)++] = (MJLicmFieldGuard){
            .slot = (int16_t)sl,
            .base_field = gf->base_field,
            .field = gf->field,
            .cmp_op = gf->cmp_op,
            .field_rep = gf->field_rep,
            .mask = gf->mask,
            .imm = gf->uval,
        };
    }
}

static void
mj_licm_record_guard(const MJMethod *m, JitBlockId bid, uint32_t guard_k,
                     uint64_t lws, uint64_t latch_int, uint64_t latch_flt,
                     uint8_t lmh, int allow_fguards, int hoist_lease,
                     const MJDomFacts *hf, MJDomFacts *hoist_f,
                     uint64_t *cand_num_slots,
                     MJLicmFieldGuard *fguards, int *nfguards)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint16_t snap = sp.ins[guard_k].snap;
    if (snap == _PyJIT_NO_SNAP || snap >= _PyMethodCfg_NumGuards(m, bid)) {
        return;
    }
    MJTarget gt = _PyMethodCfg_GuardTargetEx(m, bid, snap);
    if (!mj_target_is_valid(gt) ||
        (mj_target_is_block(gt) && !_PyMethodCfg_IsCold(m, mj_target_block(gt))))
    {
        /* Never hoist a hot dispatch branch (e.g. u8->u16 dict or format
         * switch) to a preheader interpreter bailout. */
        return;
    }
    _PyJitRef cond = _PyJitSpan_Operands(sp, &sp.ins[guard_k])[0];
    if (cond >= guard_k) {
        return;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    uint64_t scalar_mask = hf->slot_is_int | hf->slot_is_float |
                           hf->slot_is_tagged_index |
                           hoist_f->slot_is_int | hoist_f->slot_is_float |
                           hoist_f->slot_is_tagged_index;
    uint64_t obj_mask = hf->slot_is_obj | hoist_f->slot_is_obj;
    if (info->tests_decide && info->ntests > 0) {
        mj_licm_record_test_guard(ir, ci, info, lws, latch_int, latch_flt, lmh,
                                  scalar_mask, obj_mask, hf, hoist_f);
        return;
    }
    if (ci->op == _PyJIT_OP_val_FloatOperands && ci->nargs == 2 &&
        cand_num_slots != NULL)
    {
        const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
        uint64_t known_num = hf->slot_is_int | hf->slot_is_float |
                             hoist_f->slot_is_int | hoist_f->slot_is_float;
        for (int ai = 0; ai < 2; ai++) {
            int sl = -1;
            if (mj_licm_ref_is_inv_slot(ir, ca[ai], lws, &sl)) {
                uint64_t bit = 1ULL << sl;
                if ((obj_mask & bit) == 0 && (known_num & bit) == 0 &&
                    ((hf->slot_is_tagged_index | hoist_f->slot_is_tagged_index) & bit) == 0)
                {
                    *cand_num_slots |= bit;
                }
            }
        }
        return;
    }
    MJGuardFact gf;
    if (!_PyMethodOpt_ParseGuardFact(m, ir, cond, &gf)) {
        return;
    }
    switch (gf.kind) {
        case MJ_GFACT_GLOBALS_VALID:
            if (!(lmh & (MJ_HEAP_CONTAINERS | MJ_HEAP_PYTHON)) &&
                !hf->globals_valid_ok)
            {
                hoist_f->globals_valid_ok = 1;
            }
            return;
        case MJ_GFACT_BUILTINS_VALID:
            if (!(lmh & (MJ_HEAP_CONTAINERS | MJ_HEAP_PYTHON)) &&
                !hf->builtins_valid_ok)
            {
                hoist_f->builtins_valid_ok = 1;
            }
            return;
        case MJ_GFACT_GLOBALS_DICT:
            if (!hf->globals_checked) {
                hoist_f->globals_checked = 1;
            }
            return;
        case MJ_GFACT_BUILTINS_DICT:
            if (!hf->builtins_checked) {
                hoist_f->builtins_checked = 1;
            }
            return;
        case MJ_GFACT_EXACT_TYPE: {
            const PyTypeObject *tp = (const PyTypeObject *)(uintptr_t)gf.uval;
            int sl = -1;
            if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
                (!_PyJitType_HasImmutableClass(tp) && (lmh & MJ_HEAP_PYTHON)) ||
                !mj_licm_ref_is_inv_slot(ir, gf.val_ref, lws, &sl))
            {
                return;
            }
            uint64_t bit = 1ULL << sl;
            if ((scalar_mask & bit) != 0) {
                return;
            }
            const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
            const MJSlotObjFact *lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
            if ((hso == NULL || hso->exact_tp == NULL) &&
                (lso == NULL || lso->exact_tp == NULL))
            {
                hoist_f->slot_is_obj |= bit;
                MJSlotObjFact *so = _PyMethodOpt_DomFindObj(hoist_f, sl, 1);
                if (so != NULL) {
                    so->exact_tp = tp;
                }
            }
            return;
        }
        case MJ_GFACT_TYPE_VERSION: {
            int sl = -1;
            if ((lmh & MJ_HEAP_PYTHON) ||
                !mj_licm_ref_is_inv_slot(ir, gf.val_ref, lws, &sl))
            {
                return;
            }
            uint64_t bit = 1ULL << sl;
            if ((scalar_mask & bit) != 0) {
                return;
            }
            const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
            const MJSlotObjFact *lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
            if ((hso == NULL || hso->type_ver == 0) &&
                (lso == NULL || lso->type_ver == 0))
            {
                hoist_f->slot_is_obj |= bit;
                MJSlotObjFact *so = _PyMethodOpt_DomFindObj(hoist_f, sl, 1);
                if (so != NULL) {
                    so->type_ver = (uint32_t)gf.uval;
                }
            }
            return;
        }
        case MJ_GFACT_SHAPE: {
            int sl = -1;
            if ((lmh & (MJ_HEAP_SHAPES | MJ_HEAP_PYTHON)) ||
                !mj_licm_ref_is_inv_slot(ir, gf.val_ref, lws, &sl))
            {
                return;
            }
            uint64_t bit = 1ULL << sl;
            if ((scalar_mask & bit) != 0) {
                return;
            }
            const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
            const MJSlotObjFact *lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
            int have_tp = (hso != NULL && (hso->exact_tp != NULL || hso->type_ver != 0)) ||
                          (lso != NULL && (lso->exact_tp != NULL || lso->type_ver != 0));
            if (have_tp && (hso == NULL || hso->shape == 0) &&
                (lso == NULL || lso->shape == 0))
            {
                MJSlotObjFact *so = _PyMethodOpt_DomFindObj(hoist_f, sl, 1);
                if (so != NULL) {
                    so->shape = gf.uval;
                    if (so->exact_tp == NULL && so->type_ver == 0 && hso != NULL) {
                        so->exact_tp = hso->exact_tp;
                        so->type_ver = hso->type_ver;
                    }
                }
            }
            return;
        }
        case MJ_GFACT_FIELD_CONST:
            mj_licm_record_field_const_guard(ir, &gf, lws, lmh, allow_fguards,
                                             hoist_lease, hf, hoist_f,
                                             fguards, nfguards);
            return;
        default:
            return;
    }
}

static int16_t
mj_licm_dag_intern(MJLicmDag *dag, const MJLicmNode *cand, int allow_add)
{
    MJLicmNode n = *cand;
    if (n.kind == MJ_LICM_NODE_OP && n.nargs == 2 &&
        (_PyJit_Ops[n.op].aspects & _PyJIT_ASPECT_COMMUTATIVE) != 0 &&
        n.arg[0] > n.arg[1])
    {
        int16_t tmp = n.arg[0];
        n.arg[0] = n.arg[1];
        n.arg[1] = tmp;
    }
    for (int i = 0; i < dag->nnodes; i++) {
        const MJLicmNode *e = &dag->nodes[i];
        if (e->kind == n.kind && e->rep == n.rep && e->nargs == n.nargs &&
            e->op == n.op && e->field == n.field && e->slot == n.slot &&
            e->arg[0] == n.arg[0] && e->arg[1] == n.arg[1] &&
            e->imm == n.imm)
        {
            return (int16_t)i;
        }
    }
    if (!allow_add || dag->nnodes >= MJ_LICM_MAX_NODES) {
        return -1;
    }
    n.chain_idx = -1;
    int idx = dag->nnodes++;
    dag->nodes[idx] = n;
    return (int16_t)idx;
}

static inline int
mj_licm_rep_hoistable(uint8_t rep)
{
    return rep == _PyJIT_REP_WORD || rep == _PyJIT_REP_PTR ||
           rep == _PyJIT_REP_I64 || rep == _PyJIT_REP_SIZE ||
           rep == _PyJIT_REP_SCALED || rep == _PyJIT_REP_F64;
}

static int
mj_licm_node_unwrap_slot(const MJLicmDag *dag, int16_t ni)
{
    if (ni < 0) {
        return -1;
    }
    const MJLicmNode *n = &dag->nodes[ni];
    if (n->kind == MJ_LICM_NODE_SLOT) {
        return n->slot;
    }
    if (n->kind == MJ_LICM_NODE_OP && n->op == _PyJIT_OP_val_AsObject &&
        n->nargs == 1 && n->arg[0] >= 0 &&
        dag->nodes[n->arg[0]].kind == MJ_LICM_NODE_SLOT)
    {
        return dag->nodes[n->arg[0]].slot;
    }
    return -1;
}

static int
mj_licm_node_satisfies_fact(const MJLicmDag *dag, int16_t ni, uint8_t fact,
                            const MJDomFacts *hf, const MJDomFacts *hoist_f,
                            uint64_t cand_num_slots, int8_t *out_need_num)
{
    if (ni < 0) {
        return 0;
    }
    const MJLicmNode *n = &dag->nodes[ni];
    uint64_t known_int = (hf != NULL ? hf->slot_is_int : 0) |
                         (hoist_f != NULL ? hoist_f->slot_is_int : 0);
    uint64_t known_flt = (hf != NULL ? hf->slot_is_float : 0) |
                         (hoist_f != NULL ? hoist_f->slot_is_float : 0);
    uint64_t known_obj = (hf != NULL ? hf->slot_is_obj : 0) |
                         (hoist_f != NULL ? hoist_f->slot_is_obj : 0);
    uint64_t known_idx = (hf != NULL ? hf->slot_is_tagged_index : 0) |
                         (hoist_f != NULL ? hoist_f->slot_is_tagged_index : 0);

    switch (fact) {
        case _PyJIT_FACT_INLINE_INT:
            if (n->kind == MJ_LICM_NODE_SLOT) {
                return (known_int & (1ULL << n->slot)) != 0;
            }
            if (n->kind == MJ_LICM_NODE_CONST && n->rep == _PyJIT_REP_WORD) {
                return (_PyMethodOpt_DomImmediateWordFacts(n->imm, NULL) &
                        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) != 0;
            }
            if (n->kind == MJ_LICM_NODE_OP &&
                (n->op == _PyJIT_OP_val_FromInlineInt ||
                 n->op == _PyJIT_OP_val_FromIntScaled))
            {
                return 1;
            }
            return 0;

        case _PyJIT_FACT_INLINE_FLOAT:
            if (n->kind == MJ_LICM_NODE_SLOT) {
                return (known_flt & (1ULL << n->slot)) != 0;
            }
            if (n->kind == MJ_LICM_NODE_CONST && n->rep == _PyJIT_REP_WORD) {
                return (_PyMethodOpt_DomImmediateWordFacts(n->imm, NULL) &
                        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) != 0;
            }
            if (n->kind == MJ_LICM_NODE_OP && n->op == _PyJIT_OP_val_DoubleWord) {
                return 1;
            }
            return 0;

        case _PyJIT_FACT_INLINE_NUMBER:
            if (mj_licm_node_satisfies_fact(dag, ni, _PyJIT_FACT_INLINE_INT,
                                            hf, hoist_f, cand_num_slots, NULL) ||
                mj_licm_node_satisfies_fact(dag, ni, _PyJIT_FACT_INLINE_FLOAT,
                                            hf, hoist_f, cand_num_slots, NULL))
            {
                return 1;
            }
            if (n->kind == MJ_LICM_NODE_SLOT &&
                (cand_num_slots & (1ULL << n->slot)) != 0)
            {
                if (out_need_num != NULL) {
                    *out_need_num = (int8_t)n->slot;
                }
                return 1;
            }
            return 0;

        case _PyJIT_FACT_OBJECT:
            if (n->kind == MJ_LICM_NODE_SLOT) {
                if ((known_obj & (1ULL << n->slot)) != 0) {
                    return 1;
                }
                const MJSlotObjFact *hso = (hf != NULL)
                    ? _PyMethodOpt_DomFindObjConst(hf, n->slot) : NULL;
                const MJSlotObjFact *lso = (hoist_f != NULL)
                    ? _PyMethodOpt_DomFindObjConst(hoist_f, n->slot) : NULL;
                return (hso != NULL && (hso->exact_tp != NULL || hso->type_ver != 0 || hso->shape != 0)) ||
                       (lso != NULL && (lso->exact_tp != NULL || lso->type_ver != 0 || lso->shape != 0));
            }
            if (n->kind == MJ_LICM_NODE_CONST && n->rep == _PyJIT_REP_WORD) {
                return (_PyMethodOpt_DomImmediateWordFacts(n->imm, NULL) &
                        _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT)) != 0;
            }
            return 0;

        case _PyJIT_FACT_TAGGED_INDEX:
            if (n->kind == MJ_LICM_NODE_SLOT) {
                return (known_idx & (1ULL << n->slot)) != 0;
            }
            if (n->kind == MJ_LICM_NODE_OP && n->op == _PyJIT_OP_val_TagIndex) {
                return 1;
            }
            return 0;

        case _PyJIT_FACT_NOT_NAN:
            if (n->kind == MJ_LICM_NODE_OP &&
                (n->op == _PyJIT_OP_val_AsDouble ||
                 n->op == _PyJIT_OP_arith_IntToDouble))
            {
                return 1;
            }
            return 0;

        default:
            return 0;
    }
}

static int
mj_licm_pure_op_worth_hoist(const MJLicmDag *dag, uint16_t op, uint8_t rep,
                            const int16_t *args, int nargs)
{
    if (rep == _PyJIT_REP_F64) {
        return 1;
    }
    switch (op) {
        case _PyJIT_OP_obj_AddressAt:
        case _PyJIT_OP_arith_Mul:
        case _PyJIT_OP_arith_FoldFromEnd:
            return 1;
        case _PyJIT_OP_val_AsObject:
        case _PyJIT_OP_val_IntIndex:
        case _PyJIT_OP_val_IntScaled:
        case _PyJIT_OP_val_UntagIndex:
        case _PyJIT_OP_val_MaybeBorrow:
            /* Cheap 1-cycle tag strips: keep as subexpressions, do not burn a
             * stack tpl slot on them standalone. */
            return 0;
        default:
            break;
    }
    for (int i = 0; i < nargs; i++) {
        uint8_t ck = dag->nodes[args[i]].kind;
        if (ck == MJ_LICM_NODE_FIELD || ck == MJ_LICM_NODE_OP) {
            return 1;
        }
    }
    return 0;
}

static void
mj_licm_collect_used_num_slots(MJLicmDag *dag, int16_t ni)
{
    if (ni < 0) {
        return;
    }
    const MJLicmNode *n = &dag->nodes[ni];
    if (n->need_num_slot >= 0 && n->need_num_slot < 64) {
        dag->used_num_slots |= (1ULL << n->need_num_slot);
    }
    for (int i = 0; i < n->nargs; i++) {
        mj_licm_collect_used_num_slots(dag, n->arg[i]);
    }
}

static int16_t
mj_licm_classify_field_load(const _PyJitIR *ir, uint32_t k,
                            const int16_t *node_of_ref,
                            uint8_t lmh, int hoist_lease, int discover_new,
                            const MJDomFacts *hf, const MJDomFacts *hoist_f,
                            const MJLicmFieldGuard *fguards, int nfguards,
                            MJLicmDag *dag)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    if (ins->op == _PyJIT_OP_frame_LoadHdr &&
        ins->field == _PyJIT_FIELD_Frame_funcobj && ins->nargs == 1)
    {
        _PyJitRef fr = _PyJitSpan_Operands(sp, ins)[0];
        if (fr < k && node_of_ref[fr] >= 0 &&
            dag->nodes[node_of_ref[fr]].kind == MJ_LICM_NODE_FRAME)
        {
            MJLicmNode nd = {
                .kind = MJ_LICM_NODE_FIELD, .rep = ins->rep,
                .nargs = 1, .worth_hoist = 0, .need_num_slot = -1,
                .op = ins->op, .field = ins->field, .slot = -1,
                .arg = {node_of_ref[fr], -1}, .imm = ins->imm,
                .chain_idx = -1,
            };
            return mj_licm_dag_intern(dag, &nd, discover_new);
        }
        return -1;
    }
    if (ins->op != _PyJIT_OP_obj_LoadField || ins->nargs != 1 ||
        !mj_licm_rep_hoistable(ins->rep))
    {
        return -1;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
    if (base >= k || node_of_ref[base] < 0) {
        return -1;
    }
    int16_t bni = node_of_ref[base];
    const MJLicmNode *bn = &dag->nodes[bni];
    int match = 0;

    if ((ins->field == _PyJIT_FIELD_Function_globals ||
         ins->field == _PyJIT_FIELD_Function_builtins) &&
        bn->kind == MJ_LICM_NODE_FIELD &&
        bn->field == _PyJIT_FIELD_Frame_funcobj)
    {
        match = 1;
    }
#ifndef Py_GIL_DISABLED
    else if (hoist_lease && ins->imm < 0 &&
             mj_licm_is_lease_field(ins->field) &&
             mj_licm_ref_is_active_lease_ptr(ir, base))
    {
        match = 1;
    }
#endif
    else if (mj_licm_field_is_invariant(ins->field, ins->imm, lmh)) {
        int bsl = mj_licm_node_unwrap_slot(dag, bni);
        if (ins->field != _PyJIT_FIELD_Object_type && bsl >= 0) {
            if (mj_licm_slot_proves_field_layout(hf, hoist_f, bsl, ins->field) &&
                (_PyJit_Fields[ins->field].shape != _PyJIT_SHAPE_INLINE ||
                 mj_licm_tuple_index_proven_inbounds(fguards, nfguards, bsl, ins->imm)))
            {
                match = 1;
            }
        }
        else if (ins->imm < 0 && bn->kind == MJ_LICM_NODE_FIELD &&
                 bn->op == _PyJIT_OP_obj_LoadField && bn->imm < 0 &&
                 mj_licm_field_is_invariant(bn->field, -1, lmh) &&
                 mj_licm_two_hop_layout_valid(bn->field, ins->field))
        {
            int b2sl = mj_licm_node_unwrap_slot(dag, bn->arg[0]);
            if (b2sl >= 0 &&
                mj_licm_slot_proves_field_layout(hf, hoist_f, b2sl, bn->field))
            {
                match = 1;
            }
        }
    }
#ifdef Py_GIL_DISABLED
    (void)hoist_lease;
#endif
    if (!match) {
        return -1;
    }
    MJLicmNode nd = {
        .kind = MJ_LICM_NODE_FIELD, .rep = ins->rep,
        .nargs = 1, .worth_hoist = 1, .need_num_slot = -1,
        .op = ins->op, .field = ins->field, .slot = -1,
        .arg = {bni, -1}, .imm = ins->imm, .chain_idx = -1,
    };
    return mj_licm_dag_intern(dag, &nd, discover_new);
}

static int16_t
mj_licm_classify_pure_op(const _PyJitIR *ir, uint32_t k,
                         const int16_t *node_of_ref, int discover_new,
                         const MJDomFacts *hf, const MJDomFacts *hoist_f,
                         uint64_t cand_num_slots, MJLicmDag *dag)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitIns *ins = &sp.ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->lowering != _PyJIT_LOWER_MACHINE || !info->pure ||
        info->effects != 0 || info->ncases != 1 || info->nwitness != 0 ||
        ins->nargs < 1 || ins->nargs > 2 ||
        ins->op == _PyJIT_OP_frame_SlotAddr ||
        ins->op == _PyJIT_OP_core_Slot ||
        ins->op == _PyJIT_OP_core_CStackOk ||
        !mj_licm_rep_hoistable(ins->rep))
    {
        return -1;
    }
    const _PyJitRef *pa = _PyJitSpan_Operands(sp, ins);
    int16_t cargs[2] = {-1, -1};
    for (int ai = 0; ai < ins->nargs; ai++) {
        if (pa[ai] >= k || node_of_ref[pa[ai]] < 0) {
            return -1;
        }
        cargs[ai] = node_of_ref[pa[ai]];
    }
    int8_t need_num = -1;
    for (int ri = 0; ri < info->nrequires; ri++) {
        if (info->requires[ri].home ||
            info->requires[ri].arg >= ins->nargs ||
            !mj_licm_node_satisfies_fact(dag, cargs[info->requires[ri].arg],
                                         info->requires[ri].fact,
                                         hf, hoist_f, cand_num_slots,
                                         &need_num))
        {
            return -1;
        }
    }
    MJLicmNode nd = {
        .kind = MJ_LICM_NODE_OP,
        .rep = ins->rep,
        .nargs = (uint8_t)ins->nargs,
        .worth_hoist = (uint8_t)mj_licm_pure_op_worth_hoist(
            dag, ins->op, ins->rep, cargs, ins->nargs),
        .need_num_slot = need_num,
        .op = ins->op,
        .field = _PyJIT_FIELD_COUNT,
        .slot = -1,
        .arg = {cargs[0], cargs[1]},
        .imm = ins->imm,
        .chain_idx = -1,
    };
    return mj_licm_dag_intern(dag, &nd, discover_new);
}

static void
mj_licm_scan_block_chains(MJMethod *m, uint32_t bi, uint64_t lws,
                          uint8_t lmh, int hoist_lease, int discover_new,
                          const MJDomFacts *hf, const MJDomFacts *hoist_f,
                          uint64_t cand_num_slots,
                          const MJLicmFieldGuard *fguards, int nfguards,
                          MJLicmDag *dag,
                          MJLicmChain *chains, int *nchains,
                          MJLicmUse *cuses, int *ncuses)
{
    JitBlockId bid = jit_block_id((int32_t)bi);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nins = sp.n;
    if (nins == 0) {
        return;
    }
    int16_t node_stack[256];
    uint8_t uext_stack[256];
    int16_t *node_of_ref = (nins <= 256) ? node_stack
        : _PyJitZone_Alloc(&m->zone, (size_t)nins * sizeof(int16_t));
    uint8_t *used_ext = (nins <= 256) ? uext_stack
        : _PyJitZone_Alloc(&m->zone, (size_t)nins);
    if (node_of_ref == NULL || used_ext == NULL) {
        return;
    }
    memset(used_ext, 0, (size_t)nins);

    MJSlotSet blk_written = mj_slotset_empty();

    for (uint32_t k = 0; k < nins; k++) {
        node_of_ref[k] = -1;
        const _PyJitIns *ins = &sp.ins[k];
        int ws = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &ws)) {
            mj_slotset_add(&blk_written, jit_slot_from_int(ws));
            continue;
        }
        if (mj_ins_may_write_frame_slots(ir, ins)) {
            blk_written = mj_slotset_all();
            continue;
        }
        if (ins->own != _PyJIT_OWN_NONE || ins->snap != _PyJIT_NO_SNAP) {
            continue;
        }
        if (_PyJitOp_IsBlockPrelude(ins->op) && ins->rep != _PyJIT_REP_NONE) {
            MJLicmNode nd = {
                .kind = (ins->op == _PyJIT_OP_core_Const) ? MJ_LICM_NODE_CONST
                      : (ins->op == _PyJIT_OP_core_Frame) ? MJ_LICM_NODE_FRAME
                      : MJ_LICM_NODE_THREAD,
                .rep = ins->rep,
                .nargs = 0, .worth_hoist = 0, .need_num_slot = -1,
                .op = ins->op, .field = _PyJIT_FIELD_COUNT, .slot = -1,
                .arg = {-1, -1},
                .imm = (ins->op == _PyJIT_OP_core_Const) ? ins->imm : 0,
                .chain_idx = -1,
            };
            node_of_ref[k] = mj_licm_dag_intern(dag, &nd, discover_new);
            continue;
        }
        int sl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
                (lws & (1ULL << sl)) == 0 &&
                !mj_slotset_contains(&blk_written, jit_slot_from_int(sl)))
            {
                MJLicmNode nd = {
                    .kind = MJ_LICM_NODE_SLOT, .rep = _PyJIT_REP_WORD,
                    .nargs = 0, .worth_hoist = 0, .need_num_slot = -1,
                    .op = _PyJIT_OP_frame_LoadSlot,
                    .field = _PyJIT_FIELD_COUNT, .slot = (int16_t)sl,
                    .arg = {-1, -1}, .imm = 0, .chain_idx = -1,
                };
                node_of_ref[k] = mj_licm_dag_intern(dag, &nd, discover_new);
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_LoadHdr || ins->op == _PyJIT_OP_obj_LoadField) {
            node_of_ref[k] = mj_licm_classify_field_load(
                ir, k, node_of_ref, lmh, hoist_lease, discover_new,
                hf, hoist_f, fguards, nfguards, dag);
            continue;
        }
        node_of_ref[k] = mj_licm_classify_pure_op(
            ir, k, node_of_ref, discover_new, hf, hoist_f, cand_num_slots, dag);
    }

    /* Mark operands used by non-hoisted instructions or block terminators so
     * only maximal hoistable roots consume tpl slots. */
    for (uint32_t u = 0; u < nins; u++) {
        int16_t uni = node_of_ref[u];
        int u_is_hoistable = (uni >= 0) &&
            (discover_new ? dag->nodes[uni].worth_hoist
                          : (dag->nodes[uni].chain_idx >= 0));
        if (u_is_hoistable) {
            continue;
        }
        const _PyJitIns *uins = &sp.ins[u];
        const _PyJitRef *ua = _PyJitSpan_Operands(sp, uins);
        for (int j = 0; j < uins->nargs; j++) {
            if (ua[j] < nins) {
                used_ext[ua[j]] = 1;
            }
        }
    }
    MJTermUseIter tit = mj_term_uses(m, bid);
    _PyJitRef tr;
    while (mj_term_use_next(&tit, &tr)) {
        if (tr < nins) {
            used_ext[tr] = 1;
        }
    }

    for (uint32_t k = 0; k < nins; k++) {
        int16_t ni = node_of_ref[k];
        if (ni < 0 || !used_ext[k]) {
            continue;
        }
        MJLicmNode *nd = &dag->nodes[ni];
        if (!nd->worth_hoist) {
            continue;
        }
        int cidx = nd->chain_idx;
        if (cidx < 0) {
            if (!discover_new ||
                *nchains >= MJ_LICM_MAX_CHAINS ||
                m->plan.max_tpl_slots + (uint32_t)(*nchains) + 4u > MJ_EBB_MAX_TPL)
            {
                continue;
            }
            cidx = (*nchains)++;
            chains[cidx] = (MJLicmChain){
                .node_idx = ni,
                .rep = nd->rep,
                .tpl_slot = 0,
            };
            nd->chain_idx = (int16_t)cidx;
            mj_licm_collect_used_num_slots(dag, ni);
        }
        if (*ncuses < MJ_LICM_MAX_USES) {
            cuses[(*ncuses)++] = (MJLicmUse){bi, k, cidx};
        }
    }
}

static int
mj_licm_emit_field_guard(MJBlockEmit *be, const MJLicmFieldGuard *fg,
                         int32_t bail_bid)
{
    _PyJitRef base;
    if (fg->slot < 0) {
#ifndef Py_GIL_DISABLED
        base = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyRop_ActiveBufferLease);
#else
        return -1;
#endif
    }
    else {
        _PyJitRef lv = _PyMethodJit_BeLoadHome(be, fg->slot);
        base = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, lv);
        if (fg->base_field != _PyJIT_FIELD_COUNT) {
            base = _PyMethodJit_BeLoadFieldCached(
                be, base, jit_field_from_raw((uint16_t)(fg->base_field)), _PyJIT_REP_PTR, -1);
        }
    }
    uint8_t rep = fg->field_rep;
    if (rep == _PyJIT_REP_NONE || rep == _PyJIT_REP_ANY) {
        rep = _PyJit_Fields[fg->field].rep;
    }
    _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
        be, base, jit_field_from_raw((uint16_t)(fg->field)), rep, -1);
    if (fg->mask != 0) {
        _PyJitRef mconst = _PyMethodJit_BeConst(
            be, _PyJIT_REP_I64, (int64_t)fg->mask);
        val = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, val, mconst);
        rep = _PyJIT_REP_I64;
    }
    uint8_t crep = (rep == _PyJIT_REP_PTR) ? _PyJIT_REP_PTR : _PyJIT_REP_I64;
    _PyJitRef want = _PyMethodJit_BeConst(be, crep, (int64_t)fg->imm);
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, fg->cmp_op, _PyJIT_REP_BOOL, val, want);
    return _PyMethodJit_BeEmitGuard(be, ok, bail_bid);
}

static void
mj_licm_erase_hoisted_fguards(MJMethod *m, const uint32_t *loop_wk,
                              uint32_t lqt, uint64_t lws,
                              const MJLicmFieldGuard *fguards, int nfguards)
{
    if (nfguards == 0) {
        return;
    }
    for (uint32_t li = 0; li < lqt; li++) {
        JitBlockId bid = jit_block_id((int32_t)loop_wk[li]);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        JitRewriter *rw = NULL;
        int erased_any = 0;
        for (uint32_t k = 0; k < sp.n; k++) {
            if (sp.ins[k].op != _PyJIT_OP_core_Guard || sp.ins[k].nargs != 1) {
                continue;
            }
            _PyJitRef cond = _PyJitSpan_Operands(sp, &sp.ins[k])[0];
            MJGuardFact gf;
            if (!_PyMethodOpt_ParseGuardFact(m, ir, cond, &gf) ||
                gf.kind != MJ_GFACT_FIELD_CONST)
            {
                continue;
            }
            int16_t match_sl = -2;
#ifndef Py_GIL_DISABLED
            if (gf.base_field == _PyJIT_FIELD_COUNT &&
                mj_licm_is_lease_field(gf.field) &&
                mj_licm_ref_is_active_lease_ptr(ir, gf.val_ref))
            {
                match_sl = -1;
            }
#endif
            if (match_sl == -2) {
                int sl = -1;
                if (!mj_licm_ref_is_inv_slot(ir, gf.val_ref, lws, &sl)) {
                    continue;
                }
                match_sl = (int16_t)sl;
            }
            if (mj_licm_find_fguard(fguards, nfguards, match_sl,
                                    gf.base_field, gf.field, gf.cmp_op,
                                    gf.mask, gf.uval) >= 0)
            {
                if (rw == NULL) {
                    rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                    if (rw == NULL) {
                        m->failed = 1;
                        return;
                    }
                }
                _PyJitRw_Erase(rw, k);
                erased_any = 1;
            }
        }
        if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
            m->failed = 1;
            return;
        }
        if (erased_any) {
            _PyMethodOpt_CompactBlockGuards(m, bid);
            _PyMethodOpt_DceBlock(m, bid);
        }
    }
}

#ifndef Py_GIL_DISABLED
static inline int
mj_licm_is_exit_term(MJTermKind term)
{
    return (mj_term_spec(term)->effects & MJ_TE_PURE_EXIT) != 0;
}

static int
mj_licm_is_pure_release_block(const MJMethod *m, const uint8_t *in_loop,
                              uint32_t nb, int32_t bid)
{
    if (bid < 0 || (uint32_t)bid >= _PyMethodCfg_NumBlocks(m)) {
        return 0;
    }
    JitBlockId id = jit_block_id(bid);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, id);
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (_PyMethodCfg_TermKind(m, id) != MJ_TERM_JUMP ||
        _PyMethodCfg_NumGuards(m, id) != 0 || sp.n != 1 ||
        sp.ins[0].op != _PyJIT_OP_obj_BufferLeaseRelease)
    {
        return 0;
    }
    int32_t s = _PyMethodCfg_Succ(m, id, 0).v;
    if (s >= 0 && (uint32_t)s < nb && in_loop[s]) {
        return 0;
    }
    return 1;
}

typedef struct {
    int32_t orig[64];
    int32_t tramp[64];
    int count;
} MJLicmLeaseTrampCache;

static int32_t
mj_licm_emit_lease_release_block(MJMethod *m, int32_t target_bid, uint8_t is_cold,
                                 uint32_t viter_mask)
{
    JitBlockId rbid = _PyMethodCfg_AddBlockInRegion(m, -1, is_cold, viter_mask, 0u);
    if (!jit_block_is_valid(rbid)) {
        return -1;
    }
    _PyMethodCfg_MarkLeaseBoundary(m, rbid);
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, rbid.v, (uint32_t)-1, MJ_FRAME_LIVE, NULL);
    (void)_PyMethodJit_BeEmitOp(
        &rbe, _PyJIT_OP_obj_BufferLeaseRelease, _PyJIT_REP_NONE, 0, 0, NULL, 0);
    _PyMethodCfg_SetJumpTarget(m, rbid, mj_target_from_raw(target_bid));
    return m->failed ? -1 : rbid.v;
}

static int32_t
mj_licm_get_lease_release_tramp(MJMethod *m, MJLicmLeaseTrampCache *cache,
                                int32_t orig_tgt, uint32_t viter_mask)
{
    for (int i = 0; i < cache->count; i++) {
        if (cache->orig[i] == orig_tgt) {
            return cache->tramp[i];
        }
    }
    int32_t tbid = mj_licm_emit_lease_release_block(m, orig_tgt, 1, viter_mask);
    if (tbid < 0) {
        return -1;
    }
    if (cache->count < 64) {
        cache->orig[cache->count] = orig_tgt;
        cache->tramp[cache->count] = tbid;
        cache->count++;
    }
    return tbid;
}

static int
mj_licm_block_targets_hdr(const MJMethod *m, JitBlockId bid, int32_t hdr)
{
    return mj_block_targets(m, bid, hdr, MJ_EDGE_ALL);
}

/* Detect whether natural loop L (together with any non-reentrant cold rejoin
 * blocks like ForIter.Range's BoxI64) contains a hoistable 2D buffer lease on
 * a single loop-invariant slot with zero reentrant/Python/call effects.
 * Returns 1 and sets *out_slot if sound to hoist, else 0. */
static int
mj_licm_detect_loop_lease(const MJMethod *m,
                          const uint32_t *loop_wk, uint32_t lqt,
                          const uint32_t *cold_wk, int ncold,
                          const uint32_t *dom_blks, int ndom_blks,
                          uint64_t lws, uint8_t lmh, uint64_t leaf_close_slots,
                          const MJDomFacts *hf, int *out_slot)
{
    if ((lmh & MJ_HEAP_PYTHON) != 0 || ncold < 0) {
        return 0;
    }
    int32_t hdr = (lqt > 0) ? (int32_t)loop_wk[0] : -1;
    int lease_slot = -1;
    int has_dom_acq = 0;
    int has_rel = 0;
    uint32_t total = lqt + (uint32_t)ncold;
    for (uint32_t idx = 0; idx < total; idx++) {
        uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
        JitBlockId bid = jit_block_id((int32_t)bi);
        if (idx >= lqt && hdr >= 0 && mj_licm_block_targets_hdr(m, bid, hdr)) {
            /* Do not include a cold interior block that also branches back to
             * header h, since cold-edge redirection to ph_bid would re-enter
             * BufferLeaseAcquire2D while the lease is still held. */
            return 0;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        for (uint32_t k = 0; k < sp.n; k++) {
            const _PyJitIns *ins = &sp.ins[k];
            if (ins->op == _PyJIT_OP_obj_BufferLeaseRelease) {
                has_rel = 1;
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close) {
                if (!_PyJitClose_MayInvokeDealloc(ins)) {
                    continue;
                }
                int sl = -1;
                if (ins->nargs >= 1) {
                    _PyJitRef r = _PyJitSpan_Operands(sp, ins)[0];
                    if (r < k && mj_is_cur_frame_slot_load(ir, &sp.ins[r], &sl) &&
                        sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
                        (leaf_close_slots & (1ULL << sl)) != 0)
                    {
                        continue;
                    }
                }
                return 0;
            }
            if (ins->op == _PyJIT_OP_own_DrainFence) {
                continue;
            }
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (info->lowering == _PyJIT_LOWER_CALL ||
                (info->effects & (_PyJIT_EFFECT_runs_python |
                                  _PyJIT_EFFECT_polls |
                                  _PyJIT_EFFECT_switches_frame |
                                  _PyJIT_EFFECT_releases)) != 0 ||
                _PyJitOp_MayRunPython(info))
            {
                return 0;
            }
        }
        switch (_PyMethodCfg_TermKind(m, bid)) {
            case MJ_TERM_JUMP:
            case MJ_TERM_BRANCH:
                break;
            case MJ_TERM_JUMP_WARM:
                /* Poll-release rewrite redirects JUMP_WARM to ph_bid (which
                 * re-enters hdr), so only backedges targeting hdr are valid. */
                if (_PyMethodCfg_Succ(m, bid, 0).v != hdr) {
                    return 0;
                }
                break;
            case MJ_TERM_CASES: {
                const MJTermCases *cases = _PyMethodCfg_TermCases(m, bid);
                if (cases->call_op == _PyJIT_OP_arith_BoxI64) {
                    break;
                }
                if (idx >= lqt ||
                    cases->call_op != _PyJIT_OP_obj_BufferLeaseAcquire2D ||
                    cases->call_nargs != 1 || cases->ncases != 2)
                {
                    return 0;
                }
                int sl = -1;
                if (!mj_licm_ref_is_inv_slot(ir, cases->call_args[0], lws, &sl)) {
                    return 0;
                }
                if (lease_slot >= 0 && lease_slot != sl) {
                    return 0;
                }
                lease_slot = sl;
                int dom_all = 0;
                for (int di = 0; di < ndom_blks; di++) {
                    if (dom_blks[di] == bi) {
                        dom_all = 1;
                        break;
                    }
                }
                if (dom_all) {
                    has_dom_acq = 1;
                }
                break;
            }
            default:
                return 0;
        }
    }
    if (lease_slot < 0 || !has_dom_acq || !has_rel) {
        return 0;
    }
    uint64_t bit = 1ULL << lease_slot;
    if (hf != NULL &&
        ((hf->slot_is_int | hf->slot_is_float | hf->slot_is_tagged_index) & bit))
    {
        return 0;
    }
    *out_slot = lease_slot;
    return 1;
}

static int
mj_licm_rewrite_loop_for_lease(MJMethod *m, const uint8_t *in_lease,
                               uint32_t nb, const uint32_t *loop_wk,
                               uint32_t lqt, const uint32_t *cold_wk,
                               int ncold, int32_t ph_bid)
{
    MJLicmLeaseTrampCache cache = { .count = 0 };
    uint32_t hdr_vm = (lqt > 0)
        ? _PyMethodCfg_BlockViterMask(m, jit_block_id((int32_t)loop_wk[0])) : 0u;
    uint32_t total = lqt + (uint32_t)(ncold > 0 ? ncold : 0);
    for (uint32_t idx = 0; idx < total; idx++) {
        uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
        JitBlockId bid = jit_block_id((int32_t)bi);
        uint32_t bi_vm = _PyMethodCfg_BlockViterMask(m, bid);
        /* 1. Convert in-loop BufferLeaseAcquire2D to direct jump to acquired
         *    path and erase in-loop BufferLeaseRelease instructions. */
        int erased_rel = 0;
        {
            const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
            JitInsSpan sp = _PyJitIR_Span(ir);
            JitRewriter *rw = NULL;
            for (uint32_t k = 0; k < sp.n; k++) {
                if (sp.ins[k].op == _PyJIT_OP_obj_BufferLeaseRelease) {
                    if (rw == NULL) {
                        rw = _PyMethodCfg_BeginRewrite(m, bid, JIT_RW_EDIT);
                        if (rw == NULL) {
                            return -1;
                        }
                    }
                    _PyJitRw_Erase(rw, k);
                    erased_rel = 1;
                }
            }
            if (rw != NULL && (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR)) {
                return -1;
            }
            if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_CASES &&
                _PyMethodCfg_TermCases(m, bid)->call_op ==
                    _PyJIT_OP_obj_BufferLeaseAcquire2D)
            {
                JitBlockId acq_ok = _PyMethodCfg_Succ(m, bid, 0);
                _PyMethodCfg_SetJump(m, bid, acq_ok);
                erased_rel = 1;
            }
            if (erased_rel) {
                _PyMethodOpt_DceBlock(m, bid);
            }
        }

        /* 2. Rewrite JUMP_WARM backedges to check eval_breaker inline and jump
         *    to a cold release + JUMP_WARM(-> ph_bid) trampoline only on poll.
         *    Keeps site_idx emitted while guaranteeing the lease is released
         *    before any signal/GIL poll, trace handoff, or interpreter exit. */
        int32_t rel_jw_bid = -1;
        if (_PyMethodCfg_TermKind(m, bid) == MJ_TERM_JUMP_WARM) {
            const MJTermJumpWarm *jw = _PyMethodCfg_TermJumpWarm(m, bid);
            uint32_t jw_word = jw->word;
            uint32_t jw_target = jw->target;
            uint32_t jw_site = jw->site_idx;
            JitBlockId jw_succ = _PyMethodCfg_Succ(m, bid, 0);
            assert(lqt > 0 && jw_succ.v == (int32_t)loop_wk[0]);
            JitBlockId rjw = _PyMethodCfg_AddBlockInRegion(m, -1, 1, bi_vm, 0u);
            if (!jit_block_is_valid(rjw)) {
                return -1;
            }
            rel_jw_bid = rjw.v;
            _PyMethodCfg_MarkLeaseBoundary(m, rjw);
            {
                MJBlockEmit rbe;
                _PyMethodJit_BeInit(&rbe, m, rel_jw_bid, (uint32_t)-1,
                                    MJ_FRAME_LIVE, NULL);
                (void)_PyMethodJit_BeEmitOp(
                    &rbe, _PyJIT_OP_obj_BufferLeaseRelease,
                    _PyJIT_REP_NONE, 0, 0, NULL, 0);
                _PyMethodCfg_SetJumpWarm(
                    m, rjw, jit_block_id(ph_bid), jw_word, jw_target, jw_site);
            }
            MJBlockEmit pbe;
            _PyMethodJit_BeInit(&pbe, m, (int32_t)bi, jw_word,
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
            if (_PyMethodJit_BeEmitGuard(&pbe, ok, rel_jw_bid) < 0) {
                return -1;
            }
            _PyMethodCfg_SetJump(m, bid, jw_succ);
        }

        /* 3. Patch every guard exit edge leaving the lease region to release once. */
        uint16_t ng = _PyMethodCfg_NumGuards(m, bid);
        for (uint16_t g = 0; g < ng; g++) {
            int32_t tgt = _PyMethodCfg_GuardTargetEx(m, bid, g).raw;
            if (tgt == rel_jw_bid) {
                continue;
            }
            int stays = (tgt >= 0 && (uint32_t)tgt < nb && in_lease[tgt]);
            if (!stays && !mj_licm_is_pure_release_block(m, in_lease, nb, tgt)) {
                int32_t tbid = mj_licm_get_lease_release_tramp(
                    m, &cache, tgt, bi_vm | hdr_vm);
                if (tbid < 0) {
                    return -1;
                }
                _PyMethodCfg_SetGuardTarget(m, bid, g, jit_block_id(tbid));
            }
        }

        /* 4. Patch direct exit terminators or successor edges leaving the lease region. */
        if (mj_licm_is_exit_term(_PyMethodCfg_TermKind(m, bid))) {
            JitBlockId ebid = _PyMethodCfg_AddBlockInRegion(
                m, -1, 1, bi_vm | hdr_vm, 0u);
            if (!jit_block_is_valid(ebid)) {
                return -1;
            }
            _PyMethodCfg_CopyTerm(m, ebid, bid);
            int32_t tbid = mj_licm_get_lease_release_tramp(
                m, &cache, ebid.v, bi_vm | hdr_vm);
            if (tbid < 0) {
                return -1;
            }
            _PyMethodCfg_SetJump(m, bid, jit_block_id(tbid));
            continue;
        }
        MJSuccIter sit = mj_succ_iter_init(m, bid);
        int32_t tgt;
        while (mj_succ_next(&sit, &tgt)) {
            if (tgt == rel_jw_bid) {
                continue;
            }
            int stays = ((uint32_t)tgt < nb && in_lease[tgt]);
            if (!stays && !mj_licm_is_pure_release_block(m, in_lease, nb, tgt)) {
                int32_t tbid = mj_licm_get_lease_release_tramp(
                    m, &cache, tgt, bi_vm | hdr_vm);
                if (tbid < 0) {
                    return -1;
                }
                _PyMethodCfg_SetSucc(m, bid, sit.idx, jit_block_id(tbid));
            }
        }
    }
    return m->failed ? -1 : 0;
}
#endif  /* !Py_GIL_DISABLED */

void
_PyMethodOpt_RedirectColdEdgesTo(MJMethod *m, uint32_t nb_scan,
                          int32_t old_tgt, int32_t new_tgt)
{
    for (uint32_t cb = 0; cb < nb_scan; cb++) {
        JitBlockId cbid = jit_block_id((int32_t)cb);
        if (!_PyMethodCfg_IsCold(m, cbid) || (int32_t)cb == new_tgt) {
            continue;
        }
        (void)_PyMethodCfg_RedirectEdge(m, cbid, jit_block_id(old_tgt),
                                        jit_block_id(new_tgt));
    }
}

typedef struct {
    uint32_t nb;
    uint32_t h;
    uint32_t latches[32];
    uint32_t pres[32];
    int nlatches;
    int npres;
    uint8_t *in_loop;
    uint32_t *loop_wk;
    uint32_t lqt;
    int loop_can_tpl;
    uint32_t dom_blks[MJ_LICM_MAX_DOM_BLKS];
    int ndom_blks;
    uint32_t cold_wk[64];
    int ncold;
} MJLicmLoopInfo;

static int
mj_licm_collect_loop_blocks(MJMethod *m, const MJDomTree *dt, uint32_t h,
                            MJLicmLoopInfo *li)
{
    uint32_t nb = dt->nb;
    *li = (MJLicmLoopInfo){ .nb = nb, .h = h, .loop_can_tpl = 1 };
    for (uint32_t pi = dt->pred_off[h]; pi < dt->pred_off[h + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root || p >= nb) {
            return 0;
        }
        if (mj_dom_dominates(dt, h, p)) {
            if (li->nlatches >= 32) {
                return 0;
            }
            li->latches[li->nlatches++] = p;
        }
        else {
            if (li->npres >= 32) {
                return 0;
            }
            li->pres[li->npres++] = p;
        }
    }
    if (li->nlatches == 0 || li->npres == 0) {
        return 0;
    }

    /* Collect exact natural-loop membership via reverse BFS from latches
     * (dt->loop_hdr only records the innermost loop header, so outer loops
     * must check nested inner loops too).  Hoisted tpl slots / field guards /
     * leases are only sound if no interior block can be externally entered or
     * leave the C frame. */
    li->in_loop = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    li->loop_wk = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (li->in_loop == NULL || li->loop_wk == NULL) {
        li->in_loop = NULL;
        li->loop_can_tpl = 0;
    }
    else {
        memset(li->in_loop, 0, (size_t)nb);
        li->in_loop[h] = 1;
        li->loop_wk[li->lqt++] = h;
        for (int i = 0; i < li->nlatches; i++) {
            uint32_t lat = li->latches[i];
            if (lat < nb && !li->in_loop[lat]) {
                li->in_loop[lat] = 1;
                li->loop_wk[li->lqt++] = lat;
            }
        }
        for (uint32_t lqh = 1; lqh < li->lqt; lqh++) {
            uint32_t x = li->loop_wk[lqh];
            for (uint32_t pi = dt->pred_off[x]; pi < dt->pred_off[x + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (p < nb && !li->in_loop[p] && mj_dom_dominates(dt, h, p)) {
                    li->in_loop[p] = 1;
                    li->loop_wk[li->lqt++] = p;
                }
            }
        }
        for (uint32_t i = 0; i < li->lqt; i++) {
            uint32_t bi = li->loop_wk[i];
            MJTermKind bterm = _PyMethodCfg_TermKind(m, jit_block_id((int32_t)bi));
            if (dt->is_must_ext[bi] ||
                (bi != h && (dt->is_jw_hdr[bi] || dt->loop_id_of_hdr[bi] >= 0)) ||
                bterm == MJ_TERM_EXIT_DISPATCH ||
                bterm == MJ_TERM_GEN_SUSPEND ||
                bterm == MJ_TERM_GEN_RETURN)
            {
                li->loop_can_tpl = 0;
                break;
            }
        }
    }

    /* Collect hot loop blocks that execute unconditionally on every iteration
     * (dominate every latch of L) in RPO order, starting with h. */
    li->dom_blks[li->ndom_blks++] = h;
    if (li->in_loop != NULL) {
        MJRpoIter rit = mj_rpo_iter_init(dt);
        uint32_t bi;
        while (li->ndom_blks < MJ_LICM_MAX_DOM_BLKS && mj_rpo_next(&rit, &bi)) {
            if (bi == h || !li->in_loop[bi] || dt->is_must_ext[bi]) {
                continue;
            }
            int dom_all = 1;
            for (int i = 0; i < li->nlatches; i++) {
                if (!mj_dom_dominates(dt, bi, li->latches[i])) {
                    dom_all = 0;
                    break;
                }
            }
            if (dom_all) {
                li->dom_blks[li->ndom_blks++] = bi;
            }
        }
    }

    uint8_t *in_cold_loop = (li->in_loop != NULL)
        ? _PyJitZone_Alloc(&m->zone, (size_t)nb) : NULL;
    if (li->in_loop != NULL && in_cold_loop != NULL) {
        li->ncold = mj_licm_collect_loop_cold_blocks(
            m, dt, li->in_loop, nb, li->loop_wk, li->lqt,
            li->cold_wk, 64, in_cold_loop);
    }
    else {
        li->ncold = -1;
    }
    return 1;
}

static void
mj_licm_scan_loop_chains(MJMethod *m, const MJLicmLoopInfo *li,
                         uint64_t lws, uint8_t lmh, int hoist_lease,
                         const MJDomFacts *hf, const MJDomFacts *hoist_f,
                         uint64_t cand_num_slots,
                         const MJLicmFieldGuard *fguards, int nfguards,
                         MJLicmDag *dag,
                         MJLicmChain *chains, int *nchains,
                         MJLicmUse *cuses, int *ncuses)
{
    if (!li->loop_can_tpl || m->plan.max_tpl_slots >= 60) {
        return;
    }
    /* Pass 1: discover invariant expressions in unconditional per-iteration blocks. */
    for (int di = 0; di < li->ndom_blks; di++) {
        mj_licm_scan_block_chains(m, li->dom_blks[di], lws, lmh, hoist_lease, 1,
                                  hf, hoist_f, cand_num_slots, fguards, nfguards,
                                  dag, chains, nchains, cuses, ncuses);
    }
    /* Pass 2: collect matching uses in remaining hot blocks of L without
     * introducing speculative expressions from conditional branches. */
    if (*nchains > 0 && li->in_loop != NULL) {
        for (uint32_t i = 0; i < li->lqt; i++) {
            uint32_t bi = li->loop_wk[i];
            int is_dom = 0;
            for (int di = 0; di < li->ndom_blks; di++) {
                if (li->dom_blks[di] == bi) {
                    is_dom = 1;
                    break;
                }
            }
            if (!is_dom) {
                mj_licm_scan_block_chains(m, bi, lws, lmh, hoist_lease, 0,
                                          hf, hoist_f, cand_num_slots, fguards, nfguards,
                                          dag, chains, nchains, cuses, ncuses);
            }
        }
    }
}

typedef struct {
    int16_t mv_slot;
    uint8_t fmt_kind;       /* 1='d'(8), 2='q'|'l'(8), 3='i'(4), 4='B'(1) */
    uint8_t elem_size;      /* 8, 8, 4, 1 */
    uint8_t guard_writable; /* 1 if any dom_blks access writes to this mv */
    uint8_t contig_guard;   /* 1 if guarding strides[1] == elem_size in ph */
    uint8_t need_full_meta; /* 1 if any matched use lacks a hoisted row_ptr */
    int16_t sh1_tpl;
    int16_t s1_tpl;
    int16_t buf_tpl;
    int16_t sh0_tpl;
    int16_t s0_tpl;
} MJLicmMv2d;

typedef struct {
    int16_t mv_idx;
    int16_t row_slot;
    int16_t row_ptr_tpl;
    int8_t  is_const_row;
    int64_t const_row_idx;
} MJLicmMv2dRow;

typedef struct {
    uint32_t  bid;
    int16_t   mv_idx;
    int16_t   row_idx;
    uint8_t   is_write;
    uint32_t  g_isobj;
    uint32_t  g_type;
    uint32_t  g_flags;
    uint32_t  g_mbuf_null;
    uint32_t  g_mbuf_flags;
    uint32_t  g_ro;
    uint32_t  g_ndim;
    uint32_t  g_suboff;
    uint32_t  g_fmt_null;
    uint32_t  g_fmt0;
    uint32_t  g_fmt1;
    uint32_t  g_sh_null;
    uint32_t  g_st_null;
    uint32_t  g_fmt_char;
    uint32_t  g_itemsize;
    uint32_t  g_lt0;
    uint32_t  both_int_k;
    _PyJitRef k1_ref;
    _PyJitRef i1_ref;
    uint32_t  buf_k;
    uint32_t  sh0_k;
    uint32_t  sh1_k;
    uint32_t  s0_k;
    uint32_t  s1_k;
    uint32_t  m1_k;
    uint32_t  off_k;
    uint32_t  addr_k;
} MJLicmMv2dUse;

typedef struct {
    MJLicmMv2d    mvs[MJ_LICM_MAX_MV2D];
    MJLicmMv2dRow rows[MJ_LICM_MAX_MV2D_ROWS];
    MJLicmMv2dUse uses[MJ_LICM_MAX_MV2D_USES];
    int           nmvs;
    int           nrows;
    int           nuses;
} MJLicmMv2dPlan;

static int
mj_licm_ins_is_const_i64(const _PyJitIR *ir, _PyJitRef r, int64_t want)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    return r < sp.n && sp.ins[r].op == _PyJIT_OP_core_Const &&
           sp.ins[r].imm == want;
}

static int
mj_licm_cmp_ref_const(const _PyJitIR *ir, _PyJitRef cmp_r, uint16_t op,
                      _PyJitRef want_ref, int64_t want_imm)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (cmp_r >= sp.n || sp.ins[cmp_r].op != op || sp.ins[cmp_r].nargs != 2) {
        return 0;
    }
    const _PyJitRef *a = _PyJitSpan_Operands(sp, &sp.ins[cmp_r]);
    return (a[0] == want_ref && mj_licm_ins_is_const_i64(ir, a[1], want_imm)) ||
           (a[1] == want_ref && mj_licm_ins_is_const_i64(ir, a[0], want_imm));
}

/* Resolve row index ref `k0_ref` in block `bi` to a loop-invariant Frame.slots
 * index, either directly or via a 1-hop copy from a unique hot in-loop JUMP
 * predecessor (e.g. LocalRead.Bound_TL temp = prev_r). */
static int
mj_licm_resolve_inv_row_slot(const MJMethod *m, const MJLicmLoopInfo *li,
                             uint64_t lws, uint32_t bi, _PyJitRef k0_ref)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
    JitInsSpan sp = _PyJitIR_Span(ir);
    int sl = -1;
    if (mj_licm_ref_is_inv_slot(ir, k0_ref, lws, &sl)) {
        return sl;
    }
    if (bi == li->h || k0_ref >= sp.n ||
        !mj_is_cur_frame_slot_load(ir, &sp.ins[k0_ref], &sl) ||
        sl < 0 || !mj_licm_slot_not_written_before(ir, sl, (uint32_t)k0_ref))
    {
        return -1;
    }
    int32_t unique_pred = -1;
    for (uint32_t p = 0; p < li->nb; p++) {
        MJEdgeIter eit = mj_edge_iter_init(m, jit_block_id((int32_t)p));
        int32_t dst;
        int is_guard;
        while (mj_edge_next(&eit, &dst, &is_guard)) {
            if (dst != (int32_t)bi) {
                continue;
            }
            if (is_guard || eit.kind != MJ_EDGE_SUCC || unique_pred >= 0) {
                return -1;
            }
            unique_pred = (int32_t)p;
        }
    }
    if (unique_pred < 0 || !li->in_loop[unique_pred] ||
        _PyMethodCfg_IsCold(m, jit_block_id(unique_pred)) ||
        _PyMethodCfg_TermKind(m, jit_block_id(unique_pred)) != MJ_TERM_JUMP)
    {
        return -1;
    }
    const _PyJitIR *pir = _PyMethodCfg_BlockIR(m, jit_block_id(unique_pred));
    JitInsSpan psp = _PyJitIR_Span(pir);
    for (uint32_t k = psp.n; k > 0; k--) {
        uint32_t idx = k - 1;
        const _PyJitIns *pins = &psp.ins[idx];
        int wsl = -1;
        if (mj_is_cur_frame_slot_store(pir, pins, &wsl)) {
            if (wsl != sl) {
                continue;
            }
            if (pins->nargs < 2) {
                return -1;
            }
            _PyJitRef src = _PyJitSpan_Operands(psp, pins)[1];
            if (src < idx && psp.ins[src].op == _PyJIT_OP_own_Dup &&
                psp.ins[src].nargs == 1)
            {
                src = _PyJitSpan_Operands(psp, &psp.ins[src])[0];
            }
            int inv_sl = -1;
            if (mj_licm_ref_is_inv_slot(pir, src, lws, &inv_sl)) {
                return inv_sl;
            }
            return -1;
        }
        if (mj_ins_may_write_frame_slots(pir, pins)) {
            return -1;
        }
    }
    return -1;
}

typedef struct {
    uint32_t  addr_k;
    uint32_t  buf_k;
    uint32_t  off_k;
    uint32_t  m1_k;
    uint32_t  s0_k;
    uint32_t  s1_k;
    _PyJitRef mv_obj;
    _PyJitRef mv_val;
    _PyJitRef strides_ref;
    _PyJitRef i0_ref;
    _PyJitRef i1_ref;
    _PyJitRef k0_ref;
    _PyJitRef k1_ref;
    int       mv_slot;
} MJLicmMv2dAddr;

/* Match Mul(val.IntIndex(k), mem.Load64(strides_ptr, dim*8)) on MemoryView
 * `mv_obj` and return dim (0 or 1), or -1 if not a matching stride product. */
static int
mj_licm_mv2d_match_stride_mul(const _PyJitIR *ir, uint32_t mk, _PyJitRef mv_obj,
                              uint32_t *out_s_k, _PyJitRef *out_i_ref,
                              _PyJitRef *out_strides_ref)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    const _PyJitRef *ops = _PyJitSpan_Operands(sp, &sp.ins[mk]);
    for (int ord = 0; ord < 2; ord++) {
        _PyJitRef ix = ops[ord];
        _PyJitRef st = ops[1 - ord];
        if (ix >= mk || st >= mk ||
            sp.ins[ix].op != _PyJIT_OP_val_IntIndex || sp.ins[ix].nargs != 1 ||
            sp.ins[st].op != _PyJIT_OP_mem_Load64 || sp.ins[st].nargs != 1)
        {
            continue;
        }
        int64_t dim_off = sp.ins[st].imm;
        if (dim_off != 0 && dim_off != 8) {
            continue;
        }
        _PyJitRef stp = _PyJitSpan_Operands(sp, &sp.ins[st])[0];
        if (stp >= st ||
            sp.ins[stp].op != _PyJIT_OP_obj_LoadField ||
            sp.ins[stp].field != _PyJIT_FIELD_MemoryView_strides ||
            sp.ins[stp].nargs != 1 ||
            _PyJitSpan_Operands(sp, &sp.ins[stp])[0] != mv_obj)
        {
            continue;
        }
        *out_s_k = st;
        *out_i_ref = ix;
        *out_strides_ref = stp;
        return (dim_off == 0) ? 0 : 1;
    }
    return -1;
}

/* Locate a unique 2D MemoryView address calculation in block `bi`:
 *   addr = AddressAt(buf, Add(Mul(i0, s0), Mul(i1, s1))) */
static int
mj_licm_mv2d_find_addr(const MJMethod *m, const MJLicmLoopInfo *li,
                       uint64_t lws, uint32_t bi, const uint8_t *use_cnt,
                       MJLicmMv2dAddr *out)
{
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, jit_block_id((int32_t)bi));
    JitInsSpan sp = _PyJitIR_Span(ir);
    out->addr_k = UINT32_MAX;
    for (uint32_t k = 0; k < sp.n; k++) {
        if (sp.ins[k].op != _PyJIT_OP_obj_AddressAt || sp.ins[k].nargs != 2) {
            continue;
        }
        const _PyJitRef *ao = _PyJitSpan_Operands(sp, &sp.ins[k]);
        if (ao[0] >= k || ao[1] >= k) {
            continue;
        }
        const _PyJitIns *bi_ins = &sp.ins[ao[0]];
        const _PyJitIns *oi_ins = &sp.ins[ao[1]];
        if (bi_ins->op != _PyJIT_OP_obj_LoadField ||
            bi_ins->field != _PyJIT_FIELD_MemoryView_buf ||
            bi_ins->nargs != 1 ||
            oi_ins->op != _PyJIT_OP_arith_Add || oi_ins->nargs != 2)
        {
            continue;
        }
        _PyJitRef mo = _PyJitSpan_Operands(sp, bi_ins)[0];
        if (mo >= ao[0] || sp.ins[mo].op != _PyJIT_OP_val_AsObject ||
            sp.ins[mo].nargs != 1)
        {
            continue;
        }
        _PyJitRef mv = _PyJitSpan_Operands(sp, &sp.ins[mo])[0];
        int sl = mj_licm_resolve_inv_row_slot(m, li, lws, bi, mv);
        if (sl < 0) {
            continue;
        }
        const _PyJitRef *add_o = _PyJitSpan_Operands(sp, oi_ins);
        if (add_o[0] >= ao[1] || add_o[1] >= ao[1] ||
            sp.ins[add_o[0]].op != _PyJIT_OP_arith_Mul ||
            sp.ins[add_o[1]].op != _PyJIT_OP_arith_Mul)
        {
            continue;
        }
        uint32_t ps0 = UINT32_MAX, ps1 = UINT32_MAX, pm1 = UINT32_MAX;
        _PyJitRef pi0 = _PyJIT_NO_REF, pi1 = _PyJIT_NO_REF;
        _PyJitRef st0 = _PyJIT_NO_REF, st1 = _PyJIT_NO_REF;
        for (int side = 0; side < 2; side++) {
            uint32_t sk = UINT32_MAX;
            _PyJitRef ir_ref = _PyJIT_NO_REF, st_ref = _PyJIT_NO_REF;
            int dim = mj_licm_mv2d_match_stride_mul(
                ir, add_o[side], mo, &sk, &ir_ref, &st_ref);
            if (dim == 0 && ps0 == UINT32_MAX) {
                ps0 = sk; pi0 = ir_ref; st0 = st_ref;
            }
            else if (dim == 1 && ps1 == UINT32_MAX) {
                pm1 = add_o[side]; ps1 = sk; pi1 = ir_ref; st1 = st_ref;
            }
        }
        if (ps0 == UINT32_MAX || ps1 == UINT32_MAX || st0 != st1) {
            continue;
        }
        if (out->addr_k != UINT32_MAX) {
            /* Multiple 2D accesses in one block: skip conservatively. */
            return 0;
        }
        out->addr_k = k;
        out->buf_k = ao[0];
        out->off_k = ao[1];
        out->m1_k = pm1;
        out->s0_k = ps0;
        out->s1_k = ps1;
        out->i0_ref = pi0;
        out->i1_ref = pi1;
        out->k0_ref = _PyJitSpan_Operands(sp, &sp.ins[pi0])[0];
        out->k1_ref = _PyJitSpan_Operands(sp, &sp.ins[pi1])[0];
        out->mv_obj = mo;
        out->mv_val = mv;
        out->strides_ref = st0;
        out->mv_slot = sl;
    }
    return out->addr_k != UINT32_MAX &&
           use_cnt[out->off_k] == 1 && use_cnt[out->m1_k] == 1 &&
           use_cnt[out->s1_k] == 1 && use_cnt[out->buf_k] == 1 &&
           use_cnt[out->s0_k] == 1;
}

static void
mj_licm_mv2d_resolve_row(const MJMethod *m, const MJLicmLoopInfo *li,
                         uint64_t lws, uint32_t bi,
                         const _PyJitIR *ir, _PyJitRef k0_ref,
                         int *out_row_slot, int *out_has_const_row,
                         int64_t *out_const_row)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    int rsl = mj_licm_resolve_inv_row_slot(m, li, lws, bi, k0_ref);
    *out_row_slot = rsl;
    *out_has_const_row = 0;
    *out_const_row = 0;
    if (rsl < 0 && k0_ref < sp.n &&
        sp.ins[k0_ref].op == _PyJIT_OP_core_Const &&
        sp.ins[k0_ref].rep == _PyJIT_REP_WORD)
    {
        int64_t iv = 0;
        if (_PyValue_TryDecodeInlineIntBits((uintptr_t)sp.ins[k0_ref].imm, &iv) &&
            iv >= 0)
        {
            *out_has_const_row = 1;
            *out_const_row = iv;
        }
    }
}

static int
mj_licm_cmp_flag_zero(const _PyJitIR *ir, _PyJitRef cond,
                      _PyJitRef flags_ref, int64_t mask)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (cond >= sp.n || sp.ins[cond].op != _PyJIT_OP_arith_Eq ||
        sp.ins[cond].nargs != 2)
    {
        return 0;
    }
    const _PyJitRef *ops = _PyJitSpan_Operands(sp, &sp.ins[cond]);
    return mj_licm_ins_is_const_i64(ir, ops[1], 0) &&
           ops[0] < cond &&
           sp.ins[ops[0]].op == _PyJIT_OP_arith_And &&
           mj_licm_cmp_ref_const(ir, ops[0], _PyJIT_OP_arith_And,
                                 flags_ref, mask);
}

typedef struct {
    _PyJitRef type_ref;
    _PyJitRef flags_ref;
    _PyJitRef mbuf_ref;
    _PyJitRef mbuf_flags_ref;
    _PyJitRef ro_ref;
    _PyJitRef ndim_ref;
    _PyJitRef suboff_ref;
    _PyJitRef fmt_ref;
    _PyJitRef itemsize_ref;
    _PyJitRef shape_ref;
    _PyJitRef c0_ref;
    _PyJitRef c1_ref;
} MJLicmMv2dMeta;

static int
mj_licm_mv2d_find_meta(const _PyJitIR *ir, _PyJitRef mv_obj,
                       MJLicmMv2dMeta *meta)
{
    *meta = (MJLicmMv2dMeta){
        .type_ref = _PyJIT_NO_REF,
        .flags_ref = _PyJIT_NO_REF,
        .mbuf_ref = _PyJIT_NO_REF,
        .mbuf_flags_ref = _PyJIT_NO_REF,
        .ro_ref = _PyJIT_NO_REF,
        .ndim_ref = _PyJIT_NO_REF,
        .suboff_ref = _PyJIT_NO_REF,
        .fmt_ref = _PyJIT_NO_REF,
        .itemsize_ref = _PyJIT_NO_REF,
        .shape_ref = _PyJIT_NO_REF,
        .c0_ref = _PyJIT_NO_REF,
        .c1_ref = _PyJIT_NO_REF,
    };
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs == 1 &&
            _PyJitSpan_Operands(sp, ins)[0] == mv_obj)
        {
            switch (ins->field) {
                case _PyJIT_FIELD_Object_type:           meta->type_ref = k; break;
                case _PyJIT_FIELD_MemoryView_flags:      meta->flags_ref = k; break;
                case _PyJIT_FIELD_MemoryView_mbuf:       meta->mbuf_ref = k; break;
                case _PyJIT_FIELD_MemoryView_readonly:   meta->ro_ref = k; break;
                case _PyJIT_FIELD_MemoryView_ndim:       meta->ndim_ref = k; break;
                case _PyJIT_FIELD_MemoryView_suboffsets: meta->suboff_ref = k; break;
                case _PyJIT_FIELD_MemoryView_format:     meta->fmt_ref = k; break;
                case _PyJIT_FIELD_MemoryView_itemsize:   meta->itemsize_ref = k; break;
                case _PyJIT_FIELD_MemoryView_shape:      meta->shape_ref = k; break;
                default: break;
            }
        }
        else if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs == 1 &&
                 meta->mbuf_ref != _PyJIT_NO_REF &&
                 _PyJitSpan_Operands(sp, ins)[0] == meta->mbuf_ref &&
                 ins->field == _PyJIT_FIELD_ManagedBuffer_flags)
        {
            meta->mbuf_flags_ref = k;
        }
        else if (ins->op == _PyJIT_OP_mem_Load8 && ins->nargs == 1 &&
                 meta->fmt_ref != _PyJIT_NO_REF &&
                 _PyJitSpan_Operands(sp, ins)[0] == meta->fmt_ref)
        {
            if (ins->imm == 0) {
                meta->c0_ref = k;
            }
            else if (ins->imm == 1) {
                meta->c1_ref = k;
            }
        }
    }
    return meta->flags_ref != _PyJIT_NO_REF &&
           meta->mbuf_ref != _PyJIT_NO_REF &&
           meta->mbuf_flags_ref != _PyJIT_NO_REF &&
           meta->ndim_ref != _PyJIT_NO_REF &&
           meta->suboff_ref != _PyJIT_NO_REF &&
           meta->fmt_ref != _PyJIT_NO_REF &&
           meta->itemsize_ref != _PyJIT_NO_REF &&
           meta->shape_ref != _PyJIT_NO_REF &&
           meta->c0_ref != _PyJIT_NO_REF &&
           meta->c1_ref != _PyJIT_NO_REF;
}

static int
mj_licm_match_mv2d_block(const MJMethod *m, const MJLicmLoopInfo *li,
                         uint64_t lws, uint32_t bi,
                         int *out_mv_slot, uint8_t *out_fmt_kind,
                         uint8_t *out_elem_size, int *out_row_slot,
                         int *out_has_const_row, int64_t *out_const_row,
                         MJLicmMv2dUse *out_use)
{
    JitBlockId bid = jit_block_id((int32_t)bi);
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    MJTermKind bterm = _PyMethodCfg_TermKind(m, bid);
    if (_PyMethodCfg_IsCold(m, bid) ||
        (bterm != MJ_TERM_JUMP && bterm != MJ_TERM_BRANCH) ||
        sp.n < 24 || sp.n > 512)
    {
        return 0;
    }

    /* Count intra-block SSA uses so in-place rewrites are provably local. */
    uint8_t use_cnt[512];
    memset(use_cnt, 0, sp.n);
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitRef *ops = _PyJitSpan_Operands(sp, &sp.ins[k]);
        for (uint8_t j = 0; j < sp.ins[k].nargs; j++) {
            if (ops[j] < sp.n && use_cnt[ops[j]] < 255) {
                use_cnt[ops[j]]++;
            }
        }
    }

    MJLicmMv2dAddr addr = {0};
    if (!mj_licm_mv2d_find_addr(m, li, lws, bi, use_cnt, &addr)) {
        return 0;
    }
    _PyJitRef mv_obj = addr.mv_obj, mv_val = addr.mv_val;
    _PyJitRef strides_ref = addr.strides_ref;
    _PyJitRef i0_ref = addr.i0_ref, i1_ref = addr.i1_ref;
    _PyJitRef k0_ref = addr.k0_ref, k1_ref = addr.k1_ref;
    uint32_t addr_k = addr.addr_k, buf_k = addr.buf_k, off_k = addr.off_k;
    uint32_t m1_k = addr.m1_k, s0_k = addr.s0_k, s1_k = addr.s1_k;
    int mv_slot = addr.mv_slot;

    MJLicmMv2dMeta meta;
    if (!mj_licm_mv2d_find_meta(ir, mv_obj, &meta)) {
        return 0;
    }
    _PyJitRef type_ref = meta.type_ref;
    _PyJitRef flags_ref = meta.flags_ref;
    _PyJitRef mbuf_ref = meta.mbuf_ref;
    _PyJitRef mbuf_flags_ref = meta.mbuf_flags_ref;
    _PyJitRef ro_ref = meta.ro_ref;
    _PyJitRef ndim_ref = meta.ndim_ref;
    _PyJitRef suboff_ref = meta.suboff_ref;
    _PyJitRef fmt_ref = meta.fmt_ref;
    _PyJitRef itemsize_ref = meta.itemsize_ref;
    _PyJitRef shape_ref = meta.shape_ref;
    _PyJitRef c0_ref = meta.c0_ref;
    _PyJitRef c1_ref = meta.c1_ref;

    MJLicmMv2dUse u = {
        .bid = bi,
        .mv_idx = -1,
        .row_idx = -1,
        .is_write = 0,
        .g_isobj = UINT32_MAX,
        .g_type = UINT32_MAX,
        .g_flags = UINT32_MAX,
        .g_mbuf_null = UINT32_MAX,
        .g_mbuf_flags = UINT32_MAX,
        .g_ro = UINT32_MAX,
        .g_ndim = UINT32_MAX,
        .g_suboff = UINT32_MAX,
        .g_fmt_null = UINT32_MAX,
        .g_fmt0 = UINT32_MAX,
        .g_fmt1 = UINT32_MAX,
        .g_sh_null = UINT32_MAX,
        .g_st_null = UINT32_MAX,
        .g_fmt_char = UINT32_MAX,
        .g_itemsize = UINT32_MAX,
        .g_lt0 = UINT32_MAX,
        .both_int_k = UINT32_MAX,
        .k1_ref = k1_ref,
        .i1_ref = i1_ref,
        .buf_k = buf_k,
        .sh0_k = UINT32_MAX,
        .sh1_k = UINT32_MAX,
        .s0_k = s0_k,
        .s1_k = s1_k,
        .m1_k = m1_k,
        .off_k = off_k,
        .addr_k = addr_k,
    };
    uint32_t g_both = UINT32_MAX, g_lt1 = UINT32_MAX;
    uint8_t fmt_kind = 0, elem_size = 0;

    for (uint32_t k = 0; k < sp.n; k++) {
        if (sp.ins[k].op != _PyJIT_OP_core_Guard || sp.ins[k].nargs != 1) {
            continue;
        }
        _PyJitRef cond = _PyJitSpan_Operands(sp, &sp.ins[k])[0];
        if (cond >= k) {
            continue;
        }
        const _PyJitIns *ci = &sp.ins[cond];
        if (ci->op == _PyJIT_OP_val_IsObject && ci->nargs == 1 &&
            _PyJitSpan_Operands(sp, ci)[0] == mv_val)
        {
            u.g_isobj = k;
        }
        else if (type_ref != _PyJIT_NO_REF &&
                 mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq, type_ref,
                                       (int64_t)(uintptr_t)&PyMemoryView_Type))
        {
            u.g_type = k;
        }
        else if (mj_licm_cmp_flag_zero(ir, cond, flags_ref,
                                       _Py_MEMORYVIEW_RELEASED))
        {
            u.g_flags = k;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Ne, mbuf_ref, 0)) {
            u.g_mbuf_null = k;
        }
        else if (mj_licm_cmp_flag_zero(ir, cond, mbuf_flags_ref,
                                       _Py_MANAGED_BUFFER_RELEASED))
        {
            u.g_mbuf_flags = k;
        }
        else if (ro_ref != _PyJIT_NO_REF &&
                 mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq, ro_ref, 0))
        {
            u.g_ro = k;
            u.is_write = 1;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq, ndim_ref, 2)) {
            u.g_ndim = k;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq, suboff_ref, 0)) {
            u.g_suboff = k;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Ne, fmt_ref, 0)) {
            u.g_fmt_null = k;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Ne, c0_ref, 0)) {
            u.g_fmt0 = k;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq, c1_ref, 0)) {
            u.g_fmt1 = k;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Ne, shape_ref, 0)) {
            u.g_sh_null = k;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Ne, strides_ref, 0)) {
            u.g_st_null = k;
        }
        else if (ci->op == _PyJIT_OP_val_BothInlineInt && ci->nargs == 2) {
            const _PyJitRef *bo = _PyJitIR_Operands(ir, ci);
            if ((bo[0] == k0_ref && bo[1] == k1_ref) ||
                (bo[0] == k1_ref && bo[1] == k0_ref))
            {
                u.both_int_k = cond;
                g_both = k;
            }
        }
        else if (ci->op == _PyJIT_OP_arith_LtU && ci->nargs == 2) {
            const _PyJitRef *lo = _PyJitSpan_Operands(sp, ci);
            if (lo[1] < cond && sp.ins[lo[1]].op == _PyJIT_OP_mem_Load64 &&
                sp.ins[lo[1]].nargs == 1 &&
                _PyJitSpan_Operands(sp, &sp.ins[lo[1]])[0] == shape_ref)
            {
                if (lo[0] == i0_ref && sp.ins[lo[1]].imm == 0) {
                    u.sh0_k = lo[1];
                    u.g_lt0 = k;
                }
                else if (lo[0] == i1_ref && sp.ins[lo[1]].imm == 8) {
                    u.sh1_k = lo[1];
                    g_lt1 = k;
                }
            }
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq, c0_ref, 'd')) {
            u.g_fmt_char = k;
            fmt_kind = 1;
            elem_size = 8;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq, c0_ref, 'i')) {
            u.g_fmt_char = k;
            fmt_kind = 3;
            elem_size = 4;
        }
        else if (mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq, c0_ref, 'B')) {
            u.g_fmt_char = k;
            fmt_kind = 4;
            elem_size = 1;
        }
        else if (ci->op == _PyJIT_OP_arith_Or && ci->nargs == 2) {
            const _PyJitRef *oo = _PyJitIR_Operands(ir, ci);
            if ((mj_licm_cmp_ref_const(ir, oo[0], _PyJIT_OP_arith_Eq, c0_ref, 'q') &&
                 mj_licm_cmp_ref_const(ir, oo[1], _PyJIT_OP_arith_Eq, c0_ref, 'l')) ||
                (mj_licm_cmp_ref_const(ir, oo[0], _PyJIT_OP_arith_Eq, c0_ref, 'l') &&
                 mj_licm_cmp_ref_const(ir, oo[1], _PyJIT_OP_arith_Eq, c0_ref, 'q')))
            {
                u.g_fmt_char = k;
                fmt_kind = 2;
                elem_size = 8;
            }
        }
        else if (elem_size != 0 &&
                 mj_licm_cmp_ref_const(ir, cond, _PyJIT_OP_arith_Eq,
                                       itemsize_ref, (int64_t)elem_size))
        {
            u.g_itemsize = k;
        }
    }

    if (u.g_flags == UINT32_MAX || u.g_mbuf_null == UINT32_MAX ||
        u.g_mbuf_flags == UINT32_MAX || u.g_ndim == UINT32_MAX ||
        u.g_suboff == UINT32_MAX || u.g_fmt_null == UINT32_MAX ||
        u.g_fmt0 == UINT32_MAX || u.g_fmt1 == UINT32_MAX ||
        u.g_sh_null == UINT32_MAX || u.g_st_null == UINT32_MAX ||
        u.g_fmt_char == UINT32_MAX || u.g_itemsize == UINT32_MAX ||
        g_both == UINT32_MAX || u.g_lt0 == UINT32_MAX || g_lt1 == UINT32_MAX ||
        u.sh0_k == UINT32_MAX || u.sh1_k == UINT32_MAX ||
        use_cnt[u.both_int_k] != 1 || use_cnt[u.sh0_k] != 1 || use_cnt[u.sh1_k] != 1)
    {
        return 0;
    }

    *out_mv_slot = mv_slot;
    *out_fmt_kind = fmt_kind;
    *out_elem_size = elem_size;
    mj_licm_mv2d_resolve_row(m, li, lws, bi, ir, k0_ref,
                             out_row_slot, out_has_const_row, out_const_row);
    *out_use = u;
    return 1;
}

static int
mj_licm_mv2d_find_or_add_row(MJLicmMv2dPlan *plan, int mi, int row_slot,
                             int has_const_row, int64_t const_row, int allow_add)
{
    if (row_slot < 0 && !has_const_row) {
        return -1;
    }
    for (int r = 0; r < plan->nrows; r++) {
        if (plan->rows[r].mv_idx != mi) {
            continue;
        }
        if (has_const_row) {
            if (plan->rows[r].is_const_row && plan->rows[r].const_row_idx == const_row) {
                return r;
            }
        }
        else if (!plan->rows[r].is_const_row && plan->rows[r].row_slot == row_slot) {
            return r;
        }
    }
    if (!allow_add || plan->nrows >= MJ_LICM_MAX_MV2D_ROWS) {
        return -1;
    }
    int ri = plan->nrows++;
    plan->rows[ri] = (MJLicmMv2dRow){
        .mv_idx = (int16_t)mi,
        .row_slot = (int16_t)row_slot,
        .row_ptr_tpl = -1,
        .is_const_row = (int8_t)has_const_row,
        .const_row_idx = const_row,
    };
    return ri;
}

static void
mj_licm_scan_mv2d(const MJMethod *m, const MJLicmLoopInfo *li,
                  const MJDomFacts *hf, uint64_t lws, uint8_t lmh,
                  int hoist_lease, MJLicmMv2dPlan *plan)
{
    *plan = (MJLicmMv2dPlan){0};
    if (!li->loop_can_tpl || li->in_loop == NULL || hoist_lease ||
        (lmh & MJ_HEAP_PYTHON) != 0 || m->plan.max_tpl_slots >= MJ_EBB_MAX_TPL - 6)
    {
        return;
    }

    /* Pass 1: discover 2D MemoryViews and invariant row pointers in dom_blks. */
    for (int di = 0; di < li->ndom_blks; di++) {
        uint32_t bi = li->dom_blks[di];
        int mv_slot = -1, row_slot = -1, has_const_row = 0;
        int64_t const_row = 0;
        uint8_t fmt_kind = 0, elem_size = 0;
        MJLicmMv2dUse u;
        if (!mj_licm_match_mv2d_block(m, li, lws, bi, &mv_slot, &fmt_kind,
                                      &elem_size, &row_slot, &has_const_row,
                                      &const_row, &u))
        {
            continue;
        }
        int mi = -1;
        for (int i = 0; i < plan->nmvs; i++) {
            if (plan->mvs[i].mv_slot == mv_slot) {
                if (plan->mvs[i].fmt_kind == fmt_kind &&
                    plan->mvs[i].elem_size == elem_size)
                {
                    mi = i;
                }
                break;
            }
        }
        if (mi < 0) {
            if (plan->nmvs >= MJ_LICM_MAX_MV2D) {
                continue;
            }
            mi = plan->nmvs++;
            uint8_t contig = (mv_slot >= 0 && mv_slot < 64 &&
                              m->plan.mv2d_contig_hint[mv_slot] == 1) ? 1 : 0;
            plan->mvs[mi] = (MJLicmMv2d){
                .mv_slot = (int16_t)mv_slot,
                .fmt_kind = fmt_kind,
                .elem_size = elem_size,
                .guard_writable = u.is_write,
                .contig_guard = contig,
                .need_full_meta = 0,
                .sh1_tpl = -1,
                .s1_tpl = -1,
                .buf_tpl = -1,
                .sh0_tpl = -1,
                .s0_tpl = -1,
            };
        }
        else if (u.is_write) {
            plan->mvs[mi].guard_writable = 1;
        }
        int ri = mj_licm_mv2d_find_or_add_row(plan, mi, row_slot,
                                              has_const_row, const_row, 1);
        if (ri < 0) {
            plan->mvs[mi].need_full_meta = 1;
        }
        if (plan->nuses < MJ_LICM_MAX_MV2D_USES) {
            u.mv_idx = (int16_t)mi;
            u.row_idx = (int16_t)ri;
            plan->uses[plan->nuses++] = u;
        }
    }

    /* Pass 2: match remaining hot blocks in loop_wk for already-hoisted mvs,
     * AND discover read-only 2D MemoryViews accessed inside conditional loop
     * branches when compile-time hints or header facts confirm a 2D view. */
    for (uint32_t idx = 0; idx < li->lqt; idx++) {
        uint32_t bi = li->loop_wk[idx];
        int is_dom = 0;
        for (int di = 0; di < li->ndom_blks; di++) {
            if (li->dom_blks[di] == bi) {
                is_dom = 1;
                break;
            }
        }
        if (is_dom) {
            continue;
        }
        int mv_slot = -1, row_slot = -1, has_const_row = 0;
        int64_t const_row = 0;
        uint8_t fmt_kind = 0, elem_size = 0;
        MJLicmMv2dUse u;
        if (!mj_licm_match_mv2d_block(m, li, lws, bi, &mv_slot, &fmt_kind,
                                      &elem_size, &row_slot, &has_const_row,
                                      &const_row, &u))
        {
            continue;
        }
        int mi = -1;
        int slot_conflict = 0;
        for (int i = 0; i < plan->nmvs; i++) {
            if (plan->mvs[i].mv_slot == mv_slot) {
                if (plan->mvs[i].fmt_kind == fmt_kind &&
                    plan->mvs[i].elem_size == elem_size)
                {
                    mi = i;
                }
                else {
                    slot_conflict = 1;
                }
                break;
            }
        }
        if (mi < 0 && !slot_conflict && !u.is_write &&
            plan->nmvs < MJ_LICM_MAX_MV2D && mv_slot >= 0 && mv_slot < 64 &&
            (m->plan.mv2d_fmt_hint[mv_slot] != 0 ||
             (hf != NULL && mj_licm_slot_proves_field_layout(
                  hf, NULL, mv_slot, _PyJIT_FIELD_MemoryView_buf))))
        {
            mi = plan->nmvs++;
            uint8_t contig = (m->plan.mv2d_contig_hint[mv_slot] == 1) ? 1 : 0;
            plan->mvs[mi] = (MJLicmMv2d){
                .mv_slot = (int16_t)mv_slot,
                .fmt_kind = fmt_kind,
                .elem_size = elem_size,
                .guard_writable = 0,
                .contig_guard = contig,
                .need_full_meta = 0,
                .sh1_tpl = -1,
                .s1_tpl = -1,
                .buf_tpl = -1,
                .sh0_tpl = -1,
                .s0_tpl = -1,
            };
        }
        if (mi < 0) {
            continue;
        }
        int allow_row = has_const_row ||
            (row_slot >= 0 && row_slot < 64 && hf != NULL &&
             (hf->slot_is_int & (1ULL << row_slot)) != 0);
        int ri = mj_licm_mv2d_find_or_add_row(plan, mi, row_slot,
                                              has_const_row, const_row, allow_row);
        if (ri < 0) {
            plan->mvs[mi].need_full_meta = 1;
        }
        if (plan->nuses < MJ_LICM_MAX_MV2D_USES) {
            u.mv_idx = (int16_t)mi;
            u.row_idx = (int16_t)ri;
            plan->uses[plan->nuses++] = u;
        }
    }
    if (plan->nmvs == 0) {
        return;
    }

    /* Enforce tpl slot headroom before committing, trimming the last MV if
     * needed rather than dropping all hoisted views. */
    while (plan->nmvs > 0) {
        uint32_t need_tpl = 0;
        for (int i = 0; i < plan->nmvs; i++) {
            need_tpl += 1u; /* sh1_tpl */
            if (!plan->mvs[i].contig_guard) {
                need_tpl += 1u; /* s1_tpl */
            }
            if (plan->mvs[i].need_full_meta) {
                need_tpl += 3u; /* buf_tpl, sh0_tpl, s0_tpl */
            }
        }
        need_tpl += (uint32_t)plan->nrows;
        if (m->plan.max_tpl_slots + need_tpl + 4u <= MJ_EBB_MAX_TPL) {
            break;
        }
        int drop_mi = --plan->nmvs;
        int out_u = 0;
        for (int ui = 0; ui < plan->nuses; ui++) {
            if (plan->uses[ui].mv_idx != drop_mi) {
                plan->uses[out_u++] = plan->uses[ui];
            }
        }
        plan->nuses = out_u;
        int out_r = 0;
        int16_t row_remap[MJ_LICM_MAX_MV2D_ROWS];
        for (int ri = 0; ri < plan->nrows; ri++) {
            if (plan->rows[ri].mv_idx != drop_mi) {
                row_remap[ri] = (int16_t)out_r;
                plan->rows[out_r++] = plan->rows[ri];
            }
            else {
                row_remap[ri] = -1;
            }
        }
        plan->nrows = out_r;
        for (int ui = 0; ui < plan->nuses; ui++) {
            if (plan->uses[ui].row_idx >= 0) {
                plan->uses[ui].row_idx = row_remap[plan->uses[ui].row_idx];
            }
        }
    }
    if (plan->nmvs == 0) {
        *plan = (MJLicmMv2dPlan){0};
    }
}

typedef struct {
    MJBlockEmit *be;
    int32_t bail_bid;
} MJLicmGuardSinkCtx;

static _PyJitRef
mj_licm_sink_emit_op(void *ctx, uint16_t op, uint8_t rep, uint16_t field,
                     int64_t imm, const _PyJitRef *args, int nargs)
{
    MJLicmGuardSinkCtx *sc = (MJLicmGuardSinkCtx *)ctx;
    return _PyMethodJit_BeEmitOp(sc->be, op, rep, field, imm, args, nargs);
}

static _PyJitRef
mj_licm_sink_emit_const(void *ctx, uint8_t rep, int64_t val)
{
    MJLicmGuardSinkCtx *sc = (MJLicmGuardSinkCtx *)ctx;
    return _PyMethodJit_BeConst(sc->be, rep, val);
}

static int
mj_licm_sink_emit_guard(void *ctx, _PyJitRef cond)
{
    MJLicmGuardSinkCtx *sc = (MJLicmGuardSinkCtx *)ctx;
    return _PyMethodJit_BeEmitGuard(sc->be, cond, sc->bail_bid);
}

/* Guard that a potentially-NULL frame slot holds a present heap object. */
static int
mj_licm_guard_present_object(MJBlockEmit *be, _PyJitRef v, int32_t bail_bid)
{
    MJLicmGuardSinkCtx sc = { .be = be, .bail_bid = bail_bid };
    _PyJitEmitSink sink = {
        .ctx = &sc,
        .emit_op = mj_licm_sink_emit_op,
        .emit_const = mj_licm_sink_emit_const,
        .emit_guard = mj_licm_sink_emit_guard,
    };
    return _PyJitEmit_GuardObject(&sink, v, NULL);
}

static int
mj_licm_emit_mv2d_preheader(MJMethod *m, MJBlockEmit *be,
                            const MJDomFacts *hf, const MJDomFacts *hoist_f,
                            MJLicmMv2dPlan *plan, int32_t bail_bid)
{
    for (int mi = 0; mi < plan->nmvs; mi++) {
        MJLicmMv2d *mv = &plan->mvs[mi];
        _PyJitRef mv_val = _PyMethodJit_BeLoadHome(be, mv->mv_slot);
        int known_mv =
            mj_licm_slot_proves_field_layout(hf, hoist_f, mv->mv_slot,
                                             _PyJIT_FIELD_MemoryView_buf);
        if (!known_mv &&
            mj_licm_guard_present_object(be, mv_val, bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef mv_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, mv_val);
        if (!known_mv) {
            _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
                be, mv_obj, JIT_FIELD(Object_type), _PyJIT_REP_PTR, -1);
            _PyJitRef want_tp = _PyMethodJit_BeConst(
                be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyMemoryView_Type);
            _PyJitRef tp_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp, want_tp);
            if (_PyMethodJit_BeEmitGuard(be, tp_ok, bail_bid) < 0) {
                return -1;
            }
        }
        _PyJitRef zero_i = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);
        _PyJitRef zero_p = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0);

        /* Released check: (flags & _Py_MEMORYVIEW_RELEASED) == 0 and
         * mbuf != NULL && (mbuf->flags & _Py_MANAGED_BUFFER_RELEASED) == 0
         * (matching BASE_INACCESSIBLE() in Objects/memoryobject.c). */
        _PyJitRef flags = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_flags), _PyJIT_REP_I64, -1);
        _PyJitRef rel_m = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, flags,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, _Py_MEMORYVIEW_RELEASED));
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, rel_m, zero_i),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef mbuf = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_mbuf), _PyJIT_REP_PTR, -1);
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, mbuf, zero_p),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef mbuf_flags = _PyMethodJit_BeLoadFieldCached(
            be, mbuf, JIT_FIELD(ManagedBuffer_flags), _PyJIT_REP_I64, -1);
        _PyJitRef mbuf_rel = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, mbuf_flags,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 _Py_MANAGED_BUFFER_RELEASED));
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                        mbuf_rel, zero_i),
                bail_bid) < 0)
        {
            return -1;
        }
        if (mv->guard_writable) {
            _PyJitRef ro = _PyMethodJit_BeLoadFieldCached(
                be, mv_obj, JIT_FIELD(MemoryView_readonly), _PyJIT_REP_I64, -1);
            if (_PyMethodJit_BeEmitGuard(
                    be, _PyMethodJit_BeEmitBinop(
                            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ro, zero_i),
                    bail_bid) < 0)
            {
                return -1;
            }
        }
        _PyJitRef ndim = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_ndim), _PyJIT_REP_I64, -1);
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ndim,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2)),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef suboff = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_suboffsets), _PyJIT_REP_PTR, -1);
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, suboff, zero_p),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef fmt = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_format), _PyJIT_REP_PTR, -1);
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, fmt, zero_p),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef c0 = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, 0, 0, &fmt, 1);
        /* Guard format[0] against the expected nonzero format character before
         * reading format[1] so a 1-byte NUL-terminated empty format never
         * causes an out-of-bounds read. */
        _PyJitRef fmt_ok;
        if (mv->fmt_kind == 2) {
            _PyJitRef is_q = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, c0,
                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)'q'));
            _PyJitRef is_l = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, c0,
                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)'l'));
            fmt_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_q, is_l);
        }
        else {
            int64_t ch = (mv->fmt_kind == 1) ? 'd' :
                         (mv->fmt_kind == 3) ? 'i' : 'B';
            fmt_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, c0,
                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, ch));
        }
        if (_PyMethodJit_BeEmitGuard(be, fmt_ok, bail_bid) < 0) {
            return -1;
        }
        _PyJitRef c1 = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, 0, 1, &fmt, 1);
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, c1, zero_i),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef itemsize = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_itemsize), _PyJIT_REP_I64, -1);
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, itemsize,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                             (int64_t)mv->elem_size)),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef shape = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_shape), _PyJIT_REP_PTR, -1);
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, shape, zero_p),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef strides = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_strides), _PyJIT_REP_PTR, -1);
        if (_PyMethodJit_BeEmitGuard(
                be, _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, strides, zero_p),
                bail_bid) < 0)
        {
            return -1;
        }
        _PyJitRef buf = _PyMethodJit_BeLoadFieldCached(
            be, mv_obj, JIT_FIELD(MemoryView_buf), _PyJIT_REP_PTR, -1);
        _PyJitRef sh0 = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load64, _PyJIT_REP_I64, 0, 0, &shape, 1);
        _PyJitRef sh1 = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load64, _PyJIT_REP_I64, 0, 8, &shape, 1);
        _PyJitRef s0 = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load64, _PyJIT_REP_I64, 0, 0, &strides, 1);
        _PyJitRef s1 = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load64, _PyJIT_REP_I64, 0, 8, &strides, 1);

        mv->sh1_tpl = (int16_t)m->plan.max_tpl_slots++;
        m->plan.cache_tpl_mask |= (1ULL << (uint32_t)mv->sh1_tpl);
        _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)mv->sh1_tpl), sh1);
        if (mv->contig_guard) {
            _PyJitRef c_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, s1,
                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mv->elem_size));
            if (_PyMethodJit_BeEmitGuard(be, c_ok, bail_bid) < 0) {
                return -1;
            }
        }
        else {
            mv->s1_tpl = (int16_t)m->plan.max_tpl_slots++;
            m->plan.cache_tpl_mask |= (1ULL << (uint32_t)mv->s1_tpl);
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)mv->s1_tpl), s1);
        }
        if (mv->need_full_meta) {
            mv->buf_tpl = (int16_t)m->plan.max_tpl_slots++;
            m->plan.cache_tpl_mask |= (1ULL << (uint32_t)mv->buf_tpl);
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)mv->buf_tpl), buf);
            mv->sh0_tpl = (int16_t)m->plan.max_tpl_slots++;
            m->plan.cache_tpl_mask |= (1ULL << (uint32_t)mv->sh0_tpl);
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)mv->sh0_tpl), sh0);
            mv->s0_tpl = (int16_t)m->plan.max_tpl_slots++;
            m->plan.cache_tpl_mask |= (1ULL << (uint32_t)mv->s0_tpl);
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)mv->s0_tpl), s0);
        }

        /* Hoist row bounds check and row base pointer for each invariant row. */
        for (int ri = 0; ri < plan->nrows; ri++) {
            if (plan->rows[ri].mv_idx != mi) {
                continue;
            }
            MJLicmMv2dRow *row = &plan->rows[ri];
            _PyJitRef ridx;
            if (row->is_const_row) {
                ridx = _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, row->const_row_idx);
            }
            else {
                _PyJitRef rv = _PyMethodJit_BeLoadHome(be, row->row_slot);
                _PyJitRef is_i = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, rv, rv);
                if (_PyMethodJit_BeEmitGuard(be, is_i, bail_bid) < 0) {
                    return -1;
                }
                ridx = _PyMethodJit_BeEmitUnary(
                    be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, rv);
            }
            _PyJitRef r_ok = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL, ridx, sh0);
            if (_PyMethodJit_BeEmitGuard(be, r_ok, bail_bid) < 0) {
                return -1;
            }
            _PyJitRef roff = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Mul, _PyJIT_REP_I64, ridx, s0);
            _PyJitRef rptr = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, buf, roff);
            row->row_ptr_tpl = (int16_t)m->plan.max_tpl_slots++;
            m->plan.cache_tpl_mask |= (1ULL << (uint32_t)row->row_ptr_tpl);
            _PyMethodJit_BeStoreTpl(be, jit_tpl_slot((uint16_t)row->row_ptr_tpl), rptr);
        }
    }
    return m->failed ? -1 : 0;
}

static void
mj_licm_rewrite_mv2d(MJMethod *m, const MJLicmMv2dPlan *plan)
{
    for (int ui = 0; ui < plan->nuses; ui++) {
        const MJLicmMv2dUse *u = &plan->uses[ui];
        const MJLicmMv2d *mv = &plan->mvs[u->mv_idx];
        JitBlockId ubid = jit_block_id((int32_t)u->bid);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, ubid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, ubid, JIT_RW_EDIT);
        if (rw == NULL) {
            m->failed = 1;
            return;
        }

        /* 1. Erase hoisted metadata guards. */
        if (u->g_isobj != UINT32_MAX) { _PyJitRw_Erase(rw, u->g_isobj); }
        if (u->g_type != UINT32_MAX)  { _PyJitRw_Erase(rw, u->g_type); }
        _PyJitRw_Erase(rw, u->g_flags);
        _PyJitRw_Erase(rw, u->g_mbuf_null);
        _PyJitRw_Erase(rw, u->g_mbuf_flags);
        if (u->g_ro != UINT32_MAX && mv->guard_writable) {
            _PyJitRw_Erase(rw, u->g_ro);
        }
        _PyJitRw_Erase(rw, u->g_ndim);
        _PyJitRw_Erase(rw, u->g_suboff);
        _PyJitRw_Erase(rw, u->g_fmt_null);
        _PyJitRw_Erase(rw, u->g_fmt0);
        _PyJitRw_Erase(rw, u->g_fmt1);
        _PyJitRw_Erase(rw, u->g_sh_null);
        _PyJitRw_Erase(rw, u->g_st_null);
        _PyJitRw_Erase(rw, u->g_fmt_char);
        _PyJitRw_Erase(rw, u->g_itemsize);

        /* 2. Replace shape[1] load with TplLoad(sh1_tpl). */
        _PyJitIns sh1_repl = {
            .op = _PyJIT_OP_tpl_Load,
            .rep = _PyJIT_REP_I64,
            .nargs = 0,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
            .imm = (int64_t)mv->sh1_tpl,
        };
        _PyJitRw_ReplaceIns(rw, u->sh1_k, &sh1_repl, NULL);

        /* 3. Replace col stride multiply with shift (if contiguous) or hoisted s1. */
        _PyJitRef col_off_ref = u->m1_k;
        if (mv->contig_guard) {
            if (mv->elem_size == 1) {
                col_off_ref = u->i1_ref;
            }
            else {
                int64_t shift = (mv->elem_size == 8) ? 3 : 2;
                _PyJitIns s1_repl = {
                    .op = _PyJIT_OP_core_Const,
                    .rep = _PyJIT_REP_I64,
                    .nargs = 0,
                    .own = _PyJIT_OWN_NONE,
                    .keeper = _PyJIT_NO_REF,
                    .snap = _PyJIT_NO_SNAP,
                    .imm = shift,
                };
                _PyJitRw_ReplaceIns(rw, u->s1_k, &s1_repl, NULL);
                _PyJitIns m1_repl = sp.ins[u->m1_k];
                m1_repl.op = _PyJIT_OP_arith_Shl;
                _PyJitRef m1_args[2] = { u->i1_ref, u->s1_k };
                _PyJitRw_ReplaceIns(rw, u->m1_k, &m1_repl, m1_args);
            }
        }
        else {
            _PyJitIns s1_repl = {
                .op = _PyJIT_OP_tpl_Load,
                .rep = _PyJIT_REP_I64,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .imm = (int64_t)mv->s1_tpl,
            };
            _PyJitRw_ReplaceIns(rw, u->s1_k, &s1_repl, NULL);
        }

        /* 4. Replace row address calculation with hoisted row_ptr or hoisted meta. */
        if (u->row_idx >= 0) {
            const MJLicmMv2dRow *row = &plan->rows[u->row_idx];
            _PyJitRw_Erase(rw, u->g_lt0);
            _PyJitIns b_repl = sp.ins[u->both_int_k];
            _PyJitRef b_args[2] = { u->k1_ref, u->k1_ref };
            _PyJitRw_ReplaceIns(rw, u->both_int_k, &b_repl, b_args);
            _PyJitIns off_repl = {
                .op = _PyJIT_OP_tpl_Load,
                .rep = _PyJIT_REP_PTR,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .imm = (int64_t)row->row_ptr_tpl,
            };
            _PyJitRw_ReplaceIns(rw, u->off_k, &off_repl, NULL);
            _PyJitIns a_repl = sp.ins[u->addr_k];
            _PyJitRef a_args[2] = { u->off_k, col_off_ref };
            _PyJitRw_ReplaceIns(rw, u->addr_k, &a_repl, a_args);
        }
        else {
            _PyJitIns buf_repl = {
                .op = _PyJIT_OP_tpl_Load,
                .rep = _PyJIT_REP_PTR,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .imm = (int64_t)mv->buf_tpl,
            };
            _PyJitRw_ReplaceIns(rw, u->buf_k, &buf_repl, NULL);
            _PyJitIns sh0_repl = {
                .op = _PyJIT_OP_tpl_Load,
                .rep = _PyJIT_REP_I64,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .imm = (int64_t)mv->sh0_tpl,
            };
            _PyJitRw_ReplaceIns(rw, u->sh0_k, &sh0_repl, NULL);
            _PyJitIns s0_repl = {
                .op = _PyJIT_OP_tpl_Load,
                .rep = _PyJIT_REP_I64,
                .nargs = 0,
                .own = _PyJIT_OWN_NONE,
                .keeper = _PyJIT_NO_REF,
                .snap = _PyJIT_NO_SNAP,
                .imm = (int64_t)mv->s0_tpl,
            };
            _PyJitRw_ReplaceIns(rw, u->s0_k, &s0_repl, NULL);
            if (col_off_ref != u->m1_k) {
                JitInsSpan sp_cur = _PyJitIR_Span(ir);
                const _PyJitRef *o_ops = _PyJitSpan_Operands(sp_cur, &sp_cur.ins[u->off_k]);
                _PyJitRef o_args[2] = { o_ops[0], o_ops[1] };
                if (o_args[0] == u->m1_k) {
                    o_args[0] = col_off_ref;
                }
                else if (o_args[1] == u->m1_k) {
                    o_args[1] = col_off_ref;
                }
                _PyJitIns o_repl = sp_cur.ins[u->off_k];
                _PyJitRw_ReplaceIns(rw, u->off_k, &o_repl, o_args);
            }
        }

        if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
            m->failed = 1;
            return;
        }
        _PyMethodOpt_CompactBlockGuards(m, ubid);
        _PyMethodOpt_DceBlock(m, ubid);
        _PyMethodCfg_OrAnnotFlags(m, ubid, MJ_ANNOT_F_MV2D_HOISTED);
    }
}

static _PyJitRef
mj_licm_emit_dag_node(MJBlockEmit *be, const MJLicmDag *dag, int16_t ni,
                      _PyJitRef *emitted, const _PyJitRef *num_guarded_ref)
{
    if (emitted[ni] != _PyJIT_NO_REF) {
        return emitted[ni];
    }
    const MJLicmNode *n = &dag->nodes[ni];
    _PyJitRef out = _PyJIT_NO_REF;
    switch (n->kind) {
        case MJ_LICM_NODE_FRAME:
            out = _PyMethodJit_BeFrame(be);
            break;
        case MJ_LICM_NODE_THREAD:
            out = _PyMethodJit_BeThread(be);
            break;
        case MJ_LICM_NODE_CONST:
            out = _PyMethodJit_BeConst(be, n->rep, n->imm);
            break;
        case MJ_LICM_NODE_SLOT:
            if (n->slot >= 0 && n->slot < 64 &&
                num_guarded_ref[n->slot] != _PyJIT_NO_REF)
            {
                out = num_guarded_ref[n->slot];
            }
            else {
                out = _PyMethodJit_BeLoadHome(be, n->slot);
            }
            break;
        case MJ_LICM_NODE_FIELD: {
            _PyJitRef base = mj_licm_emit_dag_node(
                be, dag, n->arg[0], emitted, num_guarded_ref);
            out = _PyMethodJit_BeLoadFieldCached(
                be, base, jit_field_from_raw((uint16_t)(n->field)), n->rep, n->imm);
            break;
        }
        case MJ_LICM_NODE_OP: {
            JitArgBuf args;
            assert(n->nargs <= _PyJIT_MAX_ARGS + 2);
            for (int i = 0; i < n->nargs; i++) {
                args.v[i] = mj_licm_emit_dag_node(
                    be, dag, n->arg[i], emitted, num_guarded_ref);
            }
            out = _PyMethodJit_BeEmitOp(
                be, n->op, n->rep, _PyJIT_FIELD_COUNT, n->imm, args.v, n->nargs);
            break;
        }
    }
    emitted[ni] = out;
    return out;
}

/* Return the bail target for any guard emitted inside `chain_bid` (after
 * BufferLeaseAcquire2D when `hoist_lease != 0`).  Lazily creates a single
 * shared BufferLeaseRelease trampoline so no post-acquire preheader guard can
 * ever bail straight to `bail_bid` and leak `_PyRop_ActiveBufferLease`. */
static int32_t
mj_licm_post_lease_bail(MJMethod *m, int hoist_lease, int32_t bail_bid,
                        uint32_t seal_vm, int32_t *post_bail)
{
#ifndef Py_GIL_DISABLED
    if (hoist_lease) {
        if (*post_bail < 0) {
            *post_bail = mj_licm_emit_lease_release_block(
                m, bail_bid, 1, seal_vm);
        }
        return *post_bail;
    }
#else
    (void)m;
    (void)hoist_lease;
    (void)seal_vm;
    (void)post_bail;
#endif
    return bail_bid;
}

static int
mj_licm_fguard_covered_by_mv2d(const MJLicmFieldGuard *fg, const MJLicmMv2d *mv)
{
    if (fg->slot != mv->mv_slot || fg->base_field != _PyJIT_FIELD_COUNT) {
        return 0;
    }
    switch (fg->field) {
        case _PyJIT_FIELD_MemoryView_flags:
            return fg->cmp_op == _PyJIT_OP_arith_Eq &&
                   fg->mask == (uint64_t)_Py_MEMORYVIEW_RELEASED &&
                   fg->imm == 0;
        case _PyJIT_FIELD_MemoryView_mbuf:
        case _PyJIT_FIELD_MemoryView_format:
        case _PyJIT_FIELD_MemoryView_shape:
        case _PyJIT_FIELD_MemoryView_strides:
            return fg->cmp_op == _PyJIT_OP_arith_Ne &&
                   fg->mask == 0 && fg->imm == 0;
        case _PyJIT_FIELD_MemoryView_readonly:
            return mv->guard_writable &&
                   fg->cmp_op == _PyJIT_OP_arith_Eq &&
                   fg->mask == 0 && fg->imm == 0;
        case _PyJIT_FIELD_MemoryView_ndim:
            return fg->cmp_op == _PyJIT_OP_arith_Eq &&
                   fg->mask == 0 && fg->imm == 2;
        case _PyJIT_FIELD_MemoryView_suboffsets:
            return fg->cmp_op == _PyJIT_OP_arith_Eq &&
                   fg->mask == 0 && fg->imm == 0;
        case _PyJIT_FIELD_MemoryView_itemsize:
            return fg->cmp_op == _PyJIT_OP_arith_Eq &&
                   fg->mask == 0 && fg->imm == (uint64_t)mv->elem_size;
        default:
            return 0;
    }
}

static int
mj_licm_emit_preheader(MJMethod *m, const MJLicmLoopInfo *li, uint64_t lws,
                       uint8_t lmh, uint64_t noobj_guard_slots,
                       int hoist_lease, int lease_slot,
                       const MJDomFacts *hf, const MJDomFacts *hoist_f,
                       uint64_t cand_num_slots,
                       const MJLicmFieldGuard *fguards, int nfguards,
                       MJLicmMv2dPlan *mv2d,
                       int scanned_chains, MJLicmDag *dag,
                       MJLicmChain *chains, int *nchains,
                       MJLicmUse *cuses, int *ncuses, int32_t *out_ph_bid)
{
    uint32_t h = li->h;
    JitBlockId h_id = jit_block_id((int32_t)h);
    uint32_t h_pw = (uint32_t)_PyMethodCfg_PyWord(m, h_id);
    JitBlockId interp_bid = _PyMethodCfg_GetInterpretBlock(m, h_pw);
    uint32_t ph_vm = _PyMethodCfg_BlockViterMask(m, h_id);
    uint32_t ph_lm = _PyMethodCfg_BlockLeaseMask(m, h_id);
    uint32_t seal_vm = ph_vm | _PyMethodCfg_HeaderOwnViterMask(m, h_id);
    JitBlockId ph_id = _PyMethodCfg_AddBlockInRegion(m, -1, 0, ph_vm, ph_lm);
    if (!jit_block_is_valid(interp_bid) || !jit_block_is_valid(ph_id)) {
        return -1;
    }
    JitBlockId bail_id = _PyMethodCfg_SealExitForMasks(m, interp_bid, seal_vm, ph_lm);
    if (!jit_block_is_valid(bail_id)) {
        return -1;
    }
    int32_t ph_bid = ph_id.v;
    int32_t bail_bid = bail_id.v;
    JitBlockId chain_id = ph_id;
    int32_t chain_bid = ph_bid;
#ifndef Py_GIL_DISABLED
    if (hoist_lease) {
        chain_id = _PyMethodCfg_AddBlockInRegion(m, -1, 0, ph_vm, ph_lm);
        if (!jit_block_is_valid(chain_id)) {
            return -1;
        }
        chain_bid = chain_id.v;
    }
#endif

    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ph_bid, h_pw, MJ_FRAME_LIVE, NULL);
    if (!_PyMethodOpt_DomFactsEmpty(hoist_f) &&
        _PyMethodOpt_DomEmitFactGuards(&pbe, hoist_f, bail_bid) < 0)
    {
        return -1;
    }
    /* Guard leaf-close slots hold NULL or inline scalar at preheader entry so
     * in-loop closes on those slots can never trigger __del__ / f_locals. */
    uint64_t gm = noobj_guard_slots;
    while (gm != 0) {
        int gsl = __builtin_ctzll(gm);
        gm &= gm - 1;
        if (_PyMethodJit_BeEmitSlotNoObjectCloseGuard(&pbe, gsl, bail_bid) < 0) {
            return -1;
        }
    }
    /* Emit non-lease field guards before acquiring lease (on failure, lease is
     * not held so bailing straight to bail_bid is balanced). */
    for (int fi = 0; fi < nfguards; fi++) {
        if (fguards[fi].slot < 0) {
            continue;
        }
        int covered_by_mv2d = 0;
        for (int mi = 0; mi < mv2d->nmvs; mi++) {
            if (mj_licm_fguard_covered_by_mv2d(&fguards[fi], &mv2d->mvs[mi])) {
                covered_by_mv2d = 1;
                break;
            }
        }
        if (covered_by_mv2d) {
            continue;
        }
        if (mj_licm_emit_field_guard(&pbe, &fguards[fi], bail_bid) < 0) {
            return -1;
        }
    }

    MJBlockEmit *cbe_ptr = &pbe;
    MJBlockEmit post_be;
    int32_t post_bail = -1;
#ifndef Py_GIL_DISABLED
    if (hoist_lease) {
        _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&pbe, lease_slot);
        _PyMethodCfg_SetCases2(
            m, ph_id, _PyJIT_OP_obj_BufferLeaseAcquire2D,
            obj_v, chain_id, bail_id);

        _PyMethodJit_BeInit(&post_be, m, chain_bid, h_pw, MJ_FRAME_LIVE, NULL);
        for (int fi = 0; fi < nfguards; fi++) {
            if (fguards[fi].slot < 0) {
                int32_t gb = mj_licm_post_lease_bail(
                    m, 1, bail_bid, seal_vm, &post_bail);
                if (gb < 0 ||
                    mj_licm_emit_field_guard(&post_be, &fguards[fi], gb) < 0)
                {
                    return -1;
                }
            }
        }
        cbe_ptr = &post_be;
    }
#else
    (void)lease_slot;
#endif

    /* Emit hoisted 2D MemoryView guards/row pointers and rewrite matched loop
     * blocks before fguard erasure and chain discovery so instruction indices
     * stay exact and eliminated MemoryView loads consume zero extra tpl slots. */
    if (mv2d->nmvs > 0) {
        int32_t mv2d_bail = mj_licm_post_lease_bail(
            m, hoist_lease, bail_bid, seal_vm, &post_bail);
        if (mv2d_bail < 0 ||
            mj_licm_emit_mv2d_preheader(m, cbe_ptr, hf, hoist_f,
                                        mv2d, mv2d_bail) < 0)
        {
            return -1;
        }
        mj_licm_rewrite_mv2d(m, mv2d);
    }

    /* Erase hoisted field guards and DCE dead guard-only loads BEFORE scanning
     * chains so guard-only loads (e.g. Dict.values, DictKeys.kind,
     * MemoryView.ndim) do not consume tpl slots. */
    if (nfguards > 0 && li->in_loop != NULL) {
        mj_licm_erase_hoisted_fguards(m, li->loop_wk, li->lqt, lws, fguards, nfguards);
    }
    if (!scanned_chains) {
        mj_licm_scan_loop_chains(m, li, lws, lmh, hoist_lease, hf, hoist_f,
                                 cand_num_slots, fguards, nfguards, dag,
                                 chains, nchains, cuses, ncuses);
    }

    _PyJitRef num_guarded_ref[64];
    for (int i = 0; i < 64; i++) {
        num_guarded_ref[i] = _PyJIT_NO_REF;
    }
    if (dag->used_num_slots != 0) {
        int32_t num_bail = mj_licm_post_lease_bail(
            m, hoist_lease, bail_bid, seal_vm, &post_bail);
        if (num_bail < 0) {
            return -1;
        }
        _PyJitRef zero_f = _PyMethodJit_BeConst(
            cbe_ptr, _PyJIT_REP_WORD,
            (int64_t)_PyValue_Word(PyValue_FromDoubleNotNaN(0.0)));
        uint64_t nm = dag->used_num_slots;
        while (nm != 0) {
            int nsl = __builtin_ctzll(nm);
            nm &= nm - 1ULL;
            _PyJitRef lv = _PyMethodJit_BeLoadHome(cbe_ptr, nsl);
            _PyJitRef is_num = _PyMethodJit_BeEmitBinop(
                cbe_ptr, _PyJIT_OP_val_FloatOperands, _PyJIT_REP_BOOL,
                lv, zero_f);
            if (_PyMethodJit_BeEmitGuard(cbe_ptr, is_num, num_bail) < 0) {
                return -1;
            }
            num_guarded_ref[nsl] = lv;
        }
    }

    _PyJitRef emitted[MJ_LICM_MAX_NODES];
    for (int i = 0; i < dag->nnodes; i++) {
        emitted[i] = _PyJIT_NO_REF;
    }
    for (int ci = 0; ci < *nchains; ci++) {
        uint16_t tsl = (uint16_t)m->plan.max_tpl_slots++;
        chains[ci].tpl_slot = tsl;
        _PyJitRef val = mj_licm_emit_dag_node(
            cbe_ptr, dag, chains[ci].node_idx, emitted, num_guarded_ref);
        assert(_PyJitIR_Span(_PyMethodCfg_BlockIR(m, jit_block_id(cbe_ptr->bid))).ins[val].own !=
               _PyJIT_OWN_OWNED);
        m->plan.cache_tpl_mask |= (1ULL << (uint32_t)tsl);
        _PyMethodJit_BeStoreTpl(cbe_ptr, jit_tpl_slot((uint16_t)(tsl)), val);
    }
    if (m->failed) {
        return -1;
    }
#if !defined(Py_GIL_DISABLED) && !defined(NDEBUG)
    if (hoist_lease) {
        uint16_t cng = _PyMethodCfg_NumGuards(m, chain_id);
        for (uint16_t gi = 0; gi < cng; gi++) {
            assert(post_bail >= 0 &&
                   _PyMethodCfg_GuardTarget(m, chain_id, gi).v == post_bail);
        }
    }
#endif
    _PyMethodCfg_SetJump(m, chain_id, h_id);
    *out_ph_bid = ph_bid;
    return 0;
}

static int
mj_licm_rewrite_and_wire_loop(MJMethod *m, const MJDomTree *dt,
                              const MJDomFacts *in_f, const MJLicmLoopInfo *li,
                              int32_t ph_bid, int hoist_lease,
                              uint64_t leaf_close_slots,
                              const MJLicmChain *chains, int nchains,
                              const MJLicmUse *cuses, int ncuses,
                              int nfguards, int nmv2d,
                              int32_t *licm_ph_of_hdr)
{
    uint32_t h = li->h;
    JitBlockId h_id = jit_block_id((int32_t)h);
    JitBlockId ph_id = jit_block_id(ph_bid);
    for (int ui = 0; ui < ncuses; ui++) {
        JitBlockId ubid = jit_block_id((int32_t)cuses[ui].bid);
        const MJLicmChain *ch = &chains[cuses[ui].chain_idx];
        JitRewriter *rw = _PyMethodCfg_BeginRewrite(m, ubid, JIT_RW_EDIT);
        if (rw == NULL) {
            return -1;
        }
        _PyJitIns repl = {
            .op = _PyJIT_OP_tpl_Load,
            .rep = ch->rep,
            .nargs = 0,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
            .imm = (int64_t)ch->tpl_slot,
        };
        _PyJitRw_ReplaceIns(rw, cuses[ui].ins_k, &repl, NULL);
        if (_PyJitRw_Commit(rw) & JIT_CHANGE_ERROR) {
            return -1;
        }
    }

    if (li->in_loop != NULL) {
        mj_licm_mark_leaf_closes_nodrain(m, dt, in_f, li->nb, li->h,
                                         li->loop_wk, li->lqt,
                                         li->cold_wk, li->ncold,
                                         leaf_close_slots);
    }

#ifndef Py_GIL_DISABLED
    if (hoist_lease) {
        for (int ci = 0; ci < li->ncold; ci++) {
            li->in_loop[li->cold_wk[ci]] = 1;
        }
        if (mj_licm_rewrite_loop_for_lease(m, li->in_loop, li->nb,
                                           li->loop_wk, li->lqt,
                                           li->cold_wk, li->ncold, ph_bid) < 0)
        {
            return -1;
        }
    }
#endif

    for (int pi = 0; pi < li->npres; pi++) {
        (void)_PyMethodCfg_RedirectEdge(m, jit_block_id((int32_t)li->pres[pi]),
                                        h_id, ph_id);
    }
    /* Redirect any cold predecessors (e.g. Resume.Poll slow path or cold miss
     * blocks targeting h) through PH so hoisted guards, tpl loads, and leases
     * always run before entering h. */
    _PyMethodOpt_RedirectColdEdgesTo(m, li->nb, (int32_t)h, ph_bid);
    (void)_PyMethodCfg_MarkNoExtEntry(m, h_id);
    if (nchains > 0 || nfguards > 0 || nmv2d > 0 ||
        hoist_lease || leaf_close_slots != 0)
    {
        /* Every interior block of a loop with hoisted tpl slots, erased field
         * guards, or an active buffer lease must refuse direct external entry
         * so control cannot bypass ph_bid. */
        for (uint32_t i = 0; i < li->lqt; i++) {
            (void)_PyMethodCfg_MarkNoExtEntry(m, jit_block_id((int32_t)li->loop_wk[i]));
        }
    }
    /* Reroute every lowered word entry pointing at `h` (both `h->py_word` and
     * any empty-jump word threaded onto `h` by mj_thread_empty_jumps) so no
     * external entry can remain on `h` bypassing `ph_bid`. */
    (void)_PyMethodCfg_RedirectEntries(m, h_id, ph_id);
    if (hoist_lease && _PyMethodCfg_SyncRegions(m) < 0) {
        return -1;
    }
    if (_PyMethodCfg_SealPending(m) < 0) {
        return -1;
    }
    if (licm_ph_of_hdr != NULL) {
        licm_ph_of_hdr[h] = ph_bid;
    }
    return 1;
}

/* Guard against reusing the pre-mutation frozen dominator tree across
 * overlapping or already-rewired sibling loops when prior hoists appended
 * preheaders/trampolines (>= dt->nb). */
static int
mj_licm_loop_is_disjoint(const MJMethod *m, const MJDomTree *dt,
                         const MJLicmLoopInfo *li, const uint8_t *claimed)
{
    uint32_t nb = dt->nb;
    if (claimed == NULL) {
        return 1;
    }
    if (li->h >= nb || claimed[li->h]) {
        return 0;
    }
    for (uint32_t i = 0; i < li->lqt; i++) {
        uint32_t bi = li->loop_wk[i];
        if (bi >= nb || claimed[bi]) {
            return 0;
        }
        if (_PyMethodCfg_NumBlocks(m) > nb) {
            MJEdgeIter eit = mj_edge_iter_init(m, jit_block_id((int32_t)bi));
            int32_t dst;
            while (mj_edge_next(&eit, &dst, NULL)) {
                if ((uint32_t)dst >= nb) {
                    return 0;
                }
            }
        }
    }
    for (int i = 0; i < li->npres; i++) {
        uint32_t p = li->pres[i];
        if (p >= nb || claimed[p]) {
            return 0;
        }
        if (_PyMethodCfg_NumBlocks(m) > nb) {
            int saw_want_tgt = 0;
            MJEdgeIter eit = mj_edge_iter_init(m, jit_block_id((int32_t)p));
            int32_t dst;
            while (mj_edge_next(&eit, &dst, NULL)) {
                if ((uint32_t)dst >= nb) {
                    return 0;
                }
                if (dst == (int32_t)li->h) {
                    saw_want_tgt = 1;
                }
            }
            if (!saw_want_tgt) {
                return 0;
            }
        }
    }
    for (int i = 0; i < li->ncold; i++) {
        uint32_t cb = li->cold_wk[i];
        if (cb >= nb || claimed[cb]) {
            return 0;
        }
    }
    return 1;
}

static int
mj_licm_hoist_loop(MJMethod *m, const MJDomTree *dt, const MJDomFacts *in_f,
                   const MJDomFacts *out_f, MJLicmLoopInfo *li_p,
                   int16_t lid, int32_t *licm_ph_of_hdr, uint8_t *claimed)
{
    MJLicmLoopInfo li = *li_p;
    uint32_t h = li.h;
    if (!mj_licm_loop_is_disjoint(m, dt, &li, claimed)) {
        return 0;
    }

    uint64_t latch_int = ~0ULL;
    uint64_t latch_flt = ~0ULL;
    for (int i = 0; i < li.nlatches; i++) {
        latch_int &= out_f[li.latches[i]].slot_is_int;
        latch_flt &= out_f[li.latches[i]].slot_is_float;
    }

    MJSlotSet lws_set = dt->loop_writes_slot[lid];
    uint8_t lmh = dt->loop_may_mutate_heap[lid];
    uint64_t leaf_close_slots = 0;
    uint64_t noobj_guard_slots = 0;
    mj_licm_refine_loop_effects(m, dt, in_f, li.in_loop, li.nb,
                                li.loop_wk, li.lqt, lid, h, li.loop_can_tpl,
                                li.cold_wk, li.ncold, &lws_set, &lmh,
                                &leaf_close_slots, &noobj_guard_slots);
    uint64_t lws = mj_slotset_lo_mask(&lws_set);
    MJDomFacts hf_proven = in_f[h];
    if (hf_proven.slot_epoch_tentative != 0) {
        uint64_t keep = ~hf_proven.slot_epoch_tentative;
        hf_proven.slot_is_obj &= keep;
        uint8_t out_n = 0;
        for (uint8_t i = 0; i < hf_proven.nobj; i++) {
            if (hf_proven.obj[i].slot >= 0 &&
                hf_proven.obj[i].slot < MJ_DOM_MAX_SLOTS &&
                (keep & (1ULL << hf_proven.obj[i].slot)))
            {
                hf_proven.obj[out_n++] = hf_proven.obj[i];
            }
        }
        hf_proven.nobj = out_n;
        hf_proven.slot_epoch_tentative = 0;
    }
    const MJDomFacts *hf = &hf_proven;

    int hoist_lease = 0;
    int lease_slot = -1;
#ifndef Py_GIL_DISABLED
    if (li.loop_can_tpl && li.in_loop != NULL && li.ncold >= 0) {
        hoist_lease = mj_licm_detect_loop_lease(
            m, li.loop_wk, li.lqt, li.cold_wk, li.ncold,
            li.dom_blks, li.ndom_blks, lws, lmh, leaf_close_slots, hf,
            &lease_slot);
    }
#endif

    MJDomFacts hoist_f = {0};
    uint64_t cand_num_slots = 0;
    MJLicmFieldGuard fguards[MJ_LICM_MAX_FGUARDS];
    int nfguards = 0;
    for (int di = 0; di < li.ndom_blks; di++) {
        JitBlockId dbid = jit_block_id((int32_t)li.dom_blks[di]);
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, dbid);
        JitInsSpan sp = _PyJitIR_Span(ir);
        uint64_t li_mask = (li.dom_blks[di] == h) ? latch_int : 0;
        uint64_t lf_mask = (li.dom_blks[di] == h) ? latch_flt : 0;
        for (uint32_t k = 0; k < sp.n; k++) {
            if (sp.ins[k].op == _PyJIT_OP_core_Guard && sp.ins[k].nargs == 1) {
                mj_licm_record_guard(m, dbid, k, lws, li_mask, lf_mask, lmh,
                                     li.loop_can_tpl, hoist_lease, hf, &hoist_f,
                                     &cand_num_slots, fguards, &nfguards);
            }
        }
    }
    _PyMethodOpt_DomFilterGuardableFacts(&hoist_f);

    /* Ensure the lease slot is guaranteed to be an object in ph_bid before
     * calling BufferLeaseAcquire2D. */
    if (hoist_lease && lease_slot >= 0) {
        uint64_t lbit = 1ULL << lease_slot;
        if (!(hf->slot_is_obj & lbit)) {
            hoist_f.slot_is_obj |= lbit;
        }
    }

    MJLicmMv2dPlan mv2d;
    mj_licm_scan_mv2d(m, &li, hf, lws, lmh, hoist_lease, &mv2d);

    MJLicmDag dag = {0};
    MJLicmChain chains[MJ_LICM_MAX_CHAINS];
    MJLicmUse cuses[MJ_LICM_MAX_USES];
    int nchains = 0, ncuses = 0;
    int scanned_chains = 0;
    if (_PyMethodOpt_DomFactsEmpty(&hoist_f) && nfguards == 0 &&
        !hoist_lease && mv2d.nmvs == 0)
    {
        mj_licm_scan_loop_chains(m, &li, lws, lmh, hoist_lease, hf, &hoist_f,
                                 cand_num_slots, fguards, nfguards, &dag,
                                 chains, &nchains, cuses, &ncuses);
        scanned_chains = 1;
        if (nchains == 0) {
            return 0;
        }
    }

    int32_t ph_bid = -1;
    if (mj_licm_emit_preheader(m, &li, lws, lmh, noobj_guard_slots,
                               hoist_lease, lease_slot, hf, &hoist_f,
                               cand_num_slots, fguards, nfguards, &mv2d,
                               scanned_chains, &dag, chains, &nchains,
                               cuses, &ncuses, &ph_bid) < 0)
    {
        return -1;
    }
    int rc = mj_licm_rewrite_and_wire_loop(m, dt, in_f, &li, ph_bid, hoist_lease,
                                           leaf_close_slots, chains, nchains,
                                           cuses, ncuses, nfguards, mv2d.nmvs,
                                           licm_ph_of_hdr);
    if (rc > 0 && claimed != NULL) {
        for (uint32_t i = 0; i < li.lqt; i++) {
            if (li.loop_wk[i] < dt->nb) {
                claimed[li.loop_wk[i]] = 1;
            }
        }
        for (int i = 0; i < li.npres; i++) {
            if (li.pres[i] < dt->nb) {
                claimed[li.pres[i]] = 1;
            }
        }
        for (int i = 0; i < li.ncold; i++) {
            if (li.cold_wk[i] < dt->nb) {
                claimed[li.cold_wk[i]] = 1;
            }
        }
    }
    return rc;
}

/* Dominator-based LICM: for each natural loop with hot non-backedge entry,
 * hoist loop-invariant guards, multi-load field chains, and pure 2D buffer
 * leases into a hot preheader block PH.  Returns 1 if any loop was transformed. */
int
_PyMethodOpt_DomLicm(MJMethod *m, const MJDomTree *dt, const MJDomFacts *in_f,
            const MJDomFacts *out_f, int32_t *licm_ph_of_hdr)
{
    if (dt->nloops == 0) {
        return 0;
    }
    uint8_t claimed_s[256];
    uint8_t *claimed = dt->nb <= 256 ? claimed_s
        : _PyJitZone_Alloc(&m->zone, (size_t)dt->nb);
    if (claimed == NULL) {
        return -1;
    }
    memset(claimed, 0, (size_t)dt->nb);
    /* Pre-collect loop structure and latch-dominating blocks for all eligible
     * headers while dt is fresh (before any preheader insertion mutates the
     * CFG), keeping innermost loop headers first (reverse block order). */
    MJLicmLoopInfo *plans = _PyJitZone_ReserveArray(
        &m->zone, dt->nloops, sizeof(MJLicmLoopInfo));
    int16_t *plan_lids = _PyJitZone_ReserveArray(
        &m->zone, dt->nloops, sizeof(int16_t));
    if (plans == NULL || plan_lids == NULL) {
        return -1;
    }
    uint32_t nplans = 0;
    for (uint32_t hi = dt->nb; hi-- > 0 && nplans < dt->nloops; ) {
        uint32_t h = hi;
        int16_t lid = dt->loop_id_of_hdr[h];
        JitBlockId h_id = jit_block_id((int32_t)h);
        if (lid < 0 || _PyMethodCfg_PyWord(m, h_id) < 0 ||
            _PyMethodCfg_IsCold(m, h_id) || dt->is_must_ext[h])
        {
            continue;
        }
        if (mj_licm_collect_loop_blocks(m, dt, h, &plans[nplans])) {
            plan_lids[nplans++] = lid;
        }
    }
    int hoisted_any = 0;
    for (uint32_t pi = 0; pi < nplans; pi++) {
        if (!mj_work(m, (uint64_t)dt->nb + 1u)) {
            return MJ_PASS_BUDGET;
        }
        int r = mj_licm_hoist_loop(m, dt, in_f, out_f, &plans[pi],
                                   plan_lids[pi], licm_ph_of_hdr, claimed);
        if (r < 0) {
            return r;
        }
        if (m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
        if (r > 0) {
            hoisted_any = 1;
        }
    }
    return hoisted_any;
}


#endif  /* _PY_JIT_SUPPORTED */
