/* Loop-invariant code motion (LICM) for the method JIT
 * (Python/jit/method/passes/licm.c):
 *   - Hoists loop-invariant guards (including metadata-driven
 *     MJ_GFACT_FIELD_CONST guards) and multi-load field chains into a hot
 *     preheader block with cold-edge redirection.
 *   - Hoists natural-loop 2D Py_buffer leases (BufferLeaseAcquire2D /
 *     BufferLeaseRelease) across pure non-reentrant loops with balanced
 *     release on every loop exit and eval-breaker poll edge. */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_interpframe.h"
#include "jit_facts.h"              // _PyTRACE_FACT_*
#include "jit_method.h"
#include "pycore_object.h"          // _Py_IsImmortal(), _PyRop_ActiveBufferLease
#include "jit_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "opt.h"

#define MJ_LICM_LOCAL_MAX_CHAINS  12
#define MJ_LICM_LOCAL_MAX_USES    256
#define MJ_LICM_MAX_FGUARDS       16
#define MJ_LICM_MAX_DOM_BLKS      64

typedef enum {
    MJ_LICM_CHAIN_FUNC_GLOBALS = 0,
    MJ_LICM_CHAIN_OBJ_FIELD    = 1,
    MJ_LICM_CHAIN_OBJ_FIELD2   = 2,
    MJ_LICM_CHAIN_LEASE_FIELD  = 3,
} MJLicmChainKind;

typedef struct {
    uint8_t kind;
    int16_t slot;
    uint16_t base_field;        /* _PyJIT_FIELD_COUNT unless OBJ_FIELD2 */
    uint16_t field;
    int64_t imm;
    uint8_t rep;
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
    switch (field) {
        case _PyJIT_FIELD_BufferLeaseView_buf:
        case _PyJIT_FIELD_BufferLeaseView_shape0:
        case _PyJIT_FIELD_BufferLeaseView_shape1:
        case _PyJIT_FIELD_BufferLeaseView_stride0:
        case _PyJIT_FIELD_BufferLeaseView_stride1:
        case _PyJIT_FIELD_BufferLeaseView_fmt_code:
            return 1;
        default:
            return 0;
    }
}

/* Verify that slot `sl` is proven (in hf or hoist_f) to hold a non-NULL
 * PyObject* whose C layout safely owns `field` before emitting a speculative
 * preheader load. */
static int
mj_licm_slot_proves_field_layout(const MJDomFacts *hf, const MJDomFacts *hoist_f,
                                 int sl, uint16_t field)
{
    if (sl < 0 || sl >= MJ_DOM_MAX_SLOTS) {
        return 0;
    }
    uint64_t bit = 1ULL << sl;
    uint64_t non_obj = hf->slot_is_int | hf->slot_is_float |
                       hf->slot_is_tagged_index |
                       hoist_f->slot_is_int | hoist_f->slot_is_float |
                       hoist_f->slot_is_tagged_index;
    if ((non_obj & bit) != 0) {
        return 0;
    }
    const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
    const MJSlotObjFact *lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
    const void *exact_tp = (hso != NULL && hso->exact_tp != NULL)
        ? hso->exact_tp
        : ((lso != NULL) ? lso->exact_tp : NULL);
    int is_obj = (((hf->slot_is_obj | hoist_f->slot_is_obj) & bit) != 0) ||
                 (exact_tp != NULL) ||
                 (hso != NULL && (hso->type_ver != 0 || hso->shape != 0)) ||
                 (lso != NULL && (lso->type_ver != 0 || lso->shape != 0));
    if (!is_obj) {
        return 0;
    }
    switch (field) {
        case _PyJIT_FIELD_Object_type:
            return 1;
        case _PyJIT_FIELD_Tuple_size:
        case _PyJIT_FIELD_Tuple_items:
            return exact_tp == (const void *)&PyTuple_Type;
        case _PyJIT_FIELD_List_size:
        case _PyJIT_FIELD_List_items:
        case _PyJIT_FIELD_List_allocated:
            return exact_tp == (const void *)&PyList_Type;
        case _PyJIT_FIELD_Dict_used:
        case _PyJIT_FIELD_Dict_keys:
        case _PyJIT_FIELD_Dict_values:
        case _PyJIT_FIELD_Dict_watcher_tag:
            return exact_tp == (const void *)&PyDict_Type ||
                   exact_tp == (const void *)&PyFrozenDict_Type;
        case _PyJIT_FIELD_Set_flags:
        case _PyJIT_FIELD_Set_fill:
        case _PyJIT_FIELD_Set_used:
        case _PyJIT_FIELD_Set_mask:
        case _PyJIT_FIELD_Set_table:
        case _PyJIT_FIELD_Set_hash:
        case _PyJIT_FIELD_Set_finger:
            return exact_tp == (const void *)&PySet_Type ||
                   exact_tp == (const void *)&PyFrozenSet_Type;
        case _PyJIT_FIELD_Unicode_flags:
        case _PyJIT_FIELD_Unicode_length:
            return exact_tp == (const void *)&PyUnicode_Type;
        case _PyJIT_FIELD_Bytes_size:
            return exact_tp == (const void *)&PyBytes_Type;
        case _PyJIT_FIELD_ByteArray_size:
        case _PyJIT_FIELD_ByteArray_start:
            return exact_tp == (const void *)&PyByteArray_Type;
        case _PyJIT_FIELD_Long_lv_tag:
            return exact_tp == (const void *)&PyLong_Type;
        case _PyJIT_FIELD_Float_fval:
            return exact_tp == (const void *)&PyFloat_Type;
        case _PyJIT_FIELD_MemoryView_flags:
        case _PyJIT_FIELD_MemoryView_readonly:
        case _PyJIT_FIELD_MemoryView_ndim:
        case _PyJIT_FIELD_MemoryView_itemsize:
        case _PyJIT_FIELD_MemoryView_suboffsets:
        case _PyJIT_FIELD_MemoryView_format:
        case _PyJIT_FIELD_MemoryView_shape:
        case _PyJIT_FIELD_MemoryView_strides:
        case _PyJIT_FIELD_MemoryView_buf:
            return exact_tp == (const void *)&PyMemoryView_Type;
        case _PyJIT_FIELD_Module_dict:
            return exact_tp == (const void *)&PyModule_Type;
        case _PyJIT_FIELD_Function_globals:
        case _PyJIT_FIELD_Function_builtins:
            return exact_tp == (const void *)&PyFunction_Type;
        case _PyJIT_FIELD_RangeIter_step:
            return exact_tp == (const void *)&PyRangeIter_Type;
        case _PyJIT_FIELD_VarObject_size:
            return exact_tp != NULL &&
                   ((const PyTypeObject *)exact_tp)->tp_itemsize != 0;
        default:
            return 0;
    }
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
    for (uint32_t k = 0; k < limit_k; k++) {
        int ws = -1;
        if (mj_is_cur_frame_slot_store(ir, &ir->ins[k], &ws)) {
            if (ws == sl) {
                return 0;
            }
            continue;
        }
        if (_PyMethodOpt_InsCanWriteFrameSlots(ir, &ir->ins[k])) {
            return 0;
        }
    }
    return 1;
}

/* True if value `r` in `ir` is guaranteed to be a leaf value whose own.Close
 * can never run Python code, __del__, or finalizer draining (NULL, inline int,
 * inline float, tagged index, immortal const, or exact PyLong from BoxI64). */
static int
mj_licm_val_is_leaf_non_reentrant(const _PyJitIR *ir, _PyJitRef r,
                                  const MJDomFacts *blk_in_f,
                                  uint64_t box_i64_tpl_mask)
{
    if (r >= ir->nins) {
        return 0;
    }
    const _PyJitIns *def = &ir->ins[r];
    if (def->op == _PyJIT_OP_trace_Const) {
        PyValueBorrow v = { (uintptr_t)def->imm };
        return PyValue_IsNull(v) || !PyValue_RefcountOnObject(v);
    }
    if (def->op == _PyJIT_OP_val_FromInlineInt ||
        def->op == _PyJIT_OP_val_FromIntScaled ||
        def->op == _PyJIT_OP_val_TagIndex ||
        def->op == _PyJIT_OP_val_FloatWord)
    {
        return 1;
    }
    if (def->op == _PyJIT_OP_trace_TplLoad && def->imm >= 0 && def->imm < 64 &&
        (box_i64_tpl_mask & (1ULL << def->imm)) != 0)
    {
        return 1;
    }
    if (def->op == _PyJIT_OP_own_Dup && def->nargs == 1) {
        _PyJitRef inner = _PyJitIR_Operands(ir, def)[0];
        return mj_licm_val_is_leaf_non_reentrant(ir, inner, blk_in_f,
                                                 box_i64_tpl_mask);
    }
    int sl = -1;
    if (blk_in_f != NULL &&
        mj_is_cur_frame_slot_load(ir, def, &sl) &&
        sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
        (blk_in_f->slot_is_uncounted & (1ULL << sl)) != 0 &&
        mj_licm_slot_not_written_before(ir, sl, (uint32_t)r))
    {
        return 1;
    }
    return 0;
}

/* True if own.Close at ins[k] closes a value proven non-reentrant (either
 * already NODRAIN, directly uncounted/leaf, or loaded from a slot in
 * `leaf_close_slots` that was not overwritten with a non-leaf earlier). */
static int
mj_licm_close_is_non_reentrant(const _PyJitIR *ir, uint32_t k,
                               const MJDomFacts *blk_in_f,
                               uint64_t leaf_close_slots,
                               uint64_t box_i64_tpl_mask)
{
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op != _PyJIT_OP_own_Close) {
        return 0;
    }
    if ((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) {
        return 1;
    }
    if (ins->nargs < 1) {
        return 0;
    }
    _PyJitRef r = _PyJitIR_Operands(ir, ins)[0];
    if (r >= k) {
        return 0;
    }
    if (mj_licm_val_is_leaf_non_reentrant(ir, r, blk_in_f, box_i64_tpl_mask)) {
        return 1;
    }
    int sl = -1;
    if (mj_is_cur_frame_slot_load(ir, &ir->ins[r], &sl) &&
        sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
        (leaf_close_slots & (1ULL << sl)) != 0)
    {
        return 1;
    }
    return 0;
}

/* Collect all cold blocks that can reach a hot interior block of L (e.g.
 * ForIter.Range's BoxI64 overflow block B28->B30->B5).  Returns number of
 * cold blocks collected in cold_wk[], or -1 if an external/unsafe cold path
 * exists. */
static int
mj_licm_collect_loop_cold_blocks(const MJMethod *m, const MJDomTree *dt,
                                 const uint8_t *in_loop, uint32_t nb,
                                 const uint32_t *loop_wk, uint32_t lqt,
                                 uint32_t *cold_wk, int max_cold,
                                 uint8_t *in_cold_loop)
{
    int ncold = 0;
    memset(in_cold_loop, 0, (size_t)nb);
    /* Reverse BFS from hot cold_rejoin blocks in L through cold predecessors. */
    uint8_t any_cr = 0;
    for (uint32_t i = 0; i < lqt; i++) {
        if (dt->is_cold_rejoin[loop_wk[i]]) {
            any_cr = 1;
            break;
        }
    }
    if (!any_cr) {
        return 0;
    }
    /* Scan all cold blocks to find edges targeting in_loop blocks or other
     * collected cold blocks (fixed point; loops have very few cold rejoins). */
    int changed = 1;
    while (changed) {
        changed = 0;
        for (uint32_t cb = 0; cb < nb; cb++) {
            if (!m->blocks[cb].is_cold || in_cold_loop[cb]) {
                continue;
            }
            const MJBlock *b = &m->blocks[cb];
            int hits = 0;
            int nsucc = (b->term == MJ_TERM_CASES) ? (int)b->u.cases.ncases
                      : (b->term == MJ_TERM_BRANCH || b->term == MJ_TERM_ALLOC_INIT ? 2
                      : (b->term == MJ_TERM_JUMP || b->term == MJ_TERM_JUMP_WARM ||
                         b->term == MJ_TERM_TAKE_ARGS || b->term == MJ_TERM_SPEND_ARGS ? 1 : 0));
            for (int s = 0; s < nsucc; s++) {
                int32_t t = b->succ[s];
                if (t >= 0 && (uint32_t)t < nb && (in_loop[t] || in_cold_loop[t])) {
                    hits = 1;
                    break;
                }
            }
            if (!hits) {
                for (uint16_t g = 0; g < b->nguards; g++) {
                    int32_t t = b->guard_targets[g];
                    if (t >= 0 && (uint32_t)t < nb && (in_loop[t] || in_cold_loop[t])) {
                        hits = 1;
                        break;
                    }
                }
            }
            if (hits) {
                if (ncold >= max_cold) {
                    return -1;
                }
                in_cold_loop[cb] = 1;
                cold_wk[ncold++] = cb;
                changed = 1;
            }
        }
    }
    return ncold;
}

/* True if `r` in block `bi` is a buffer-data pointer (derived from
 * MemoryView.buf, BufferLeaseView.buf, ByteArray.start, or a tpl slot whose
 * dominating TplStore in idom[bi].. stores such an address), which can never
 * alias the current interpreter frame's slots[]. */
static int
mj_licm_ptr_is_buffer_data(const MJMethod *m, const MJDomTree *dt,
                           uint32_t bi, _PyJitRef r, int depth)
{
    const _PyJitIR *ir = m->blocks[bi].ir;
    if (r >= ir->nins || depth > 5) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_obj_LoadField && ins->nargs == 1) {
        return ins->field == _PyJIT_FIELD_MemoryView_buf ||
               ins->field == _PyJIT_FIELD_BufferLeaseView_buf ||
               ins->field == _PyJIT_FIELD_ByteArray_start;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt && ins->nargs >= 1) {
        return mj_licm_ptr_is_buffer_data(m, dt, bi,
                                          _PyJitIR_Operands(ir, ins)[0],
                                          depth + 1);
    }
    if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm >= 0 && dt != NULL) {
        int64_t tsl = ins->imm;
        int32_t cur = dt->idom[bi];
        for (int hops = 0; hops < 4 && cur >= 0 && (uint32_t)cur < dt->nb; hops++) {
            const _PyJitIR *cir = m->blocks[cur].ir;
            for (int32_t k = (int32_t)cir->nins - 1; k >= 0; k--) {
                if (cir->ins[k].op == _PyJIT_OP_trace_TplStore &&
                    cir->ins[k].imm == tsl && cir->ins[k].nargs >= 1)
                {
                    return mj_licm_ptr_is_buffer_data(
                        m, dt, (uint32_t)cur,
                        _PyJitIR_Operands(cir, &cir->ins[k])[0], depth + 1);
                }
            }
            cur = dt->idom[cur];
        }
    }
    return 0;
}

/* Return the bitmask of tpl slots guaranteed to hold an exact PyLong produced
 * by arith.BoxI64 on entry to cold block `bi` (every CFG edge into `bi` must
 * come from succ[0] of MJ_TERM_CASES(arith.BoxI64) with payload_slot[0]). */
static uint64_t
mj_licm_block_box_i64_tpl(const MJMethod *m, uint32_t nb, uint32_t bi)
{
    if (!m->blocks[bi].is_cold) {
        return 0;
    }
    uint64_t mask = ~0ULL;
    int npreds = 0;
    for (uint32_t p = 0; p < nb; p++) {
        const MJBlock *pb = &m->blocks[p];
        int nsucc = (pb->term == MJ_TERM_CASES) ? (int)pb->u.cases.ncases
                  : (pb->term == MJ_TERM_BRANCH || pb->term == MJ_TERM_ALLOC_INIT ? 2
                  : (pb->term == MJ_TERM_JUMP || pb->term == MJ_TERM_JUMP_WARM ||
                     pb->term == MJ_TERM_TAKE_ARGS || pb->term == MJ_TERM_SPEND_ARGS ? 1 : 0));
        for (int s = 0; s < nsucc; s++) {
            if (pb->succ[s] == (int32_t)bi) {
                npreds++;
                if (pb->term == MJ_TERM_CASES && s == 0 &&
                    pb->u.cases.call_op == _PyJIT_OP_arith_BoxI64 &&
                    pb->u.cases.payload_slot[0] >= 0 &&
                    pb->u.cases.payload_slot[0] < 64)
                {
                    mask &= (1ULL << pb->u.cases.payload_slot[0]);
                }
                else {
                    return 0;
                }
            }
        }
        for (uint16_t g = 0; g < pb->nguards; g++) {
            if (pb->guard_targets[g] == (int32_t)bi) {
                return 0;
            }
        }
    }
    return (npreds > 0) ? mask : 0;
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
                            uint64_t *out_lws, uint8_t *out_lmh,
                            uint64_t *out_leaf_close_slots,
                            uint64_t *out_noobj_guard_slots)
{
    uint64_t raw_lws = dt->loop_writes_slot[lid];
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
     * and have at least one non-NODRAIN close. */
    uint64_t closed_slots = 0;
    uint64_t non_leaf_written = 0;
    uint32_t total_blks = lqt + (uint32_t)ncold;
    for (int iter = 0; iter < 4; iter++) {
        uint64_t prev_nlw = non_leaf_written;
        for (uint32_t idx = 0; idx < total_blks; idx++) {
            uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
            const MJBlock *b = &m->blocks[bi];
            const _PyJitIR *ir = b->ir;
            const MJDomFacts *bf = (idx < lqt) ? &in_f[bi] : NULL;
            uint64_t blk_box_i64_tpl = mj_licm_block_box_i64_tpl(m, nb, bi);
            for (uint32_t k = 0; k < ir->nins; k++) {
                const _PyJitIns *ins = &ir->ins[k];
                int sl = -1;
                if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                    if (sl >= 0 && sl < MJ_DOM_MAX_SLOTS && ins->nargs >= 2 &&
                        !(non_leaf_written & (1ULL << sl)))
                    {
                        _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
                        if (!mj_licm_val_is_leaf_non_reentrant(
                                ir, val, bf, blk_box_i64_tpl))
                        {
                            /* Allow copies of another slot that is itself
                             * leaf-only (e.g. LocalRead.Bound temp = i). */
                            _PyJitRef src = val;
                            if (src < k && ir->ins[src].op == _PyJIT_OP_own_Dup &&
                                ir->ins[src].nargs == 1)
                            {
                                src = _PyJitIR_Operands(ir, &ir->ins[src])[0];
                            }
                            int src_sl = -1;
                            if (!(src < k &&
                                  mj_is_cur_frame_slot_load(ir, &ir->ins[src], &src_sl) &&
                                  src_sl >= 0 && src_sl < MJ_DOM_MAX_SLOTS &&
                                  !(non_leaf_written & (1ULL << src_sl))))
                            {
                                non_leaf_written |= (1ULL << sl);
                            }
                        }
                    }
                    continue;
                }
                if (iter > 0) {
                    continue;
                }
                if (ins->op == _PyJIT_OP_obj_AddressAt &&
                    ins->field == _PyJIT_FIELD_Frame_slots)
                {
                    if (ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
                        non_leaf_written |= (1ULL << ins->imm);
                    }
                    else {
                        non_leaf_written = ~0ULL;
                    }
                    continue;
                }
                if (ins->op == _PyJIT_OP_own_Close &&
                    (ins->imm & _PyJIT_CLOSE_NODRAIN) == 0 && ins->nargs >= 1)
                {
                    _PyJitRef r = _PyJitIR_Operands(ir, ins)[0];
                    if (r < k && mj_is_cur_frame_slot_load(ir, &ir->ins[r], &sl) &&
                        sl >= 0 && sl < MJ_DOM_MAX_SLOTS)
                    {
                        closed_slots |= (1ULL << sl);
                    }
                }
            }
        }
        if (iter > 0 && non_leaf_written == prev_nlw) {
            break;
        }
    }
    /* Every slot copied into a leaf_close slot must also be guarded at preheader
     * entry (collect closure of source slots of copies into leaf_close_slots). */
    uint64_t leaf_close_slots = loop_can_tpl ? (closed_slots & ~non_leaf_written) : 0ULL;
    uint64_t need_guard_set = leaf_close_slots;
    if (need_guard_set != 0) {
        for (int iter = 0; iter < 4; iter++) {
            uint64_t prev = need_guard_set;
            for (uint32_t idx = 0; idx < total_blks; idx++) {
                uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
                const _PyJitIR *ir = m->blocks[bi].ir;
                for (uint32_t k = 0; k < ir->nins; k++) {
                    const _PyJitIns *ins = &ir->ins[k];
                    int sl = -1;
                    if (!mj_is_cur_frame_slot_store(ir, ins, &sl) ||
                        sl < 0 || sl >= MJ_DOM_MAX_SLOTS ||
                        !(need_guard_set & (1ULL << sl)) || ins->nargs < 2)
                    {
                        continue;
                    }
                    _PyJitRef src = _PyJitIR_Operands(ir, ins)[1];
                    if (src < k && ir->ins[src].op == _PyJIT_OP_own_Dup &&
                        ir->ins[src].nargs == 1)
                    {
                        src = _PyJitIR_Operands(ir, &ir->ins[src])[0];
                    }
                    int src_sl = -1;
                    if (src < k &&
                        mj_is_cur_frame_slot_load(ir, &ir->ins[src], &src_sl) &&
                        src_sl >= 0 && src_sl < MJ_DOM_MAX_SLOTS)
                    {
                        need_guard_set |= (1ULL << src_sl);
                    }
                }
            }
            if (need_guard_set == prev) {
                break;
            }
        }
    }
    uint64_t need_guard = need_guard_set & ~in_f[h].slot_is_uncounted;

    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : MJ_DOM_MAX_SLOTS;
    uint64_t local_mask = (nfixed >= MJ_DOM_MAX_SLOTS) ? ~0ULL
                        : (nfixed <= 0 ? 0ULL : ((1ULL << nfixed) - 1ULL));
    uint64_t ws = 0;
    uint8_t mh = 0;
    for (uint32_t idx = 0; idx < total_blks; idx++) {
        uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
        const MJBlock *b = &m->blocks[bi];
        const _PyJitIR *ir = b->ir;
        const MJDomFacts *bf = (idx < lqt) ? &in_f[bi] : NULL;
        uint64_t blk_box_i64_tpl = mj_licm_block_box_i64_tpl(m, nb, bi);
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            int sl = -1;
            if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
                if (sl < MJ_DOM_MAX_SLOTS) {
                    ws |= (1ULL << sl);
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_obj_AddressAt &&
                ins->field == _PyJIT_FIELD_Frame_slots)
            {
                if (ins->imm >= 0 && ins->imm < MJ_DOM_MAX_SLOTS) {
                    ws |= (1ULL << ins->imm);
                }
                else {
                    ws = ~0ULL;
                }
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close &&
                mj_licm_close_is_non_reentrant(ir, k, bf, leaf_close_slots,
                                               blk_box_i64_tpl))
            {
                continue;
            }
            if (_PyJitOp_IsRawMem(ins->op) && _PyJitOp_IsStore(ins->op) &&
                ins->nargs >= 1 &&
                mj_licm_ptr_is_buffer_data(
                    m, dt, bi, _PyJitIR_Operands(ir, ins)[0], 0))
            {
                /* Buffer element store cannot alias Frame.slots[] or container
                 * struct metadata fields (only raw payload bytes). */
                continue;
            }
            if (ws != ~0ULL && _PyMethodOpt_InsCanWriteFrameSlots(ir, ins)) {
                const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                ws |= (info->binds_args || info->dead_frame ||
                       _PyJitOp_WritesField(ins->op, _PyJIT_FIELD_Frame_slots) ||
                       _PyJitOp_IsRawMem(ins->op))
                    ? ~0ULL : local_mask;
            }
            if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
                mj_licm_is_iter_cursor_field(ins->field))
            {
                mh |= MJ_LICM_HEAP_ITER;
                continue;
            }
            mh |= _PyMethodOpt_InsHeapEffects(ins);
        }
        if (b->term == MJ_TERM_CASES) {
            if (ws != ~0ULL &&
                (b->u.cases.drain_after || mj_call_may_write_slots(b->u.cases.call_op)))
            {
                const _PyJitOpInfo *ci = &_PyJit_Ops[b->u.cases.call_op];
                ws |= (ci->binds_args || ci->dead_frame ||
                       _PyJitOp_WritesField(b->u.cases.call_op,
                                            _PyJIT_FIELD_Frame_slots))
                    ? ~0ULL : local_mask;
            }
            mh |= b->u.cases.drain_after
                ? MJ_HEAP_ALL
                : _PyMethodOpt_CallHeapEffects(b->u.cases.call_op);
        }
        else if (b->term == MJ_TERM_SPEND_ARGS || b->term == MJ_TERM_ALLOC_INIT) {
            ws = ~0ULL;
            mh = MJ_HEAP_ALL;
        }
    }
    /* If any remaining instruction can write local_mask / run Python, cancel
     * leaf_close_slots (cannot assume slots remain leaf across Python calls). */
    if ((mh & MJ_HEAP_PYTHON) != 0) {
        *out_lws = raw_lws;
        *out_lmh = raw_lmh;
        *out_leaf_close_slots = 0;
        *out_noobj_guard_slots = 0;
        return;
    }
    *out_lws = ws & raw_lws;
    *out_lmh = mh;
    *out_leaf_close_slots = leaf_close_slots;
    *out_noobj_guard_slots = need_guard;
}

static int
mj_licm_emit_noobj_close_guard(MJBlockEmit *be, int slot, int32_t bail_bid)
{
    _PyJitRef v = _PyMethodJit_BeLoadHome(be, slot);
    _PyJitRef is_zero = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, v,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
    _PyJitRef not_obj = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, is_obj,
        _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
    _PyJitRef safe = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_zero, not_obj);
    return _PyMethodJit_BeEmitGuard(be, safe, bail_bid);
}

static void
mj_licm_mark_leaf_closes_nodrain(MJMethod *m, const uint32_t *loop_wk,
                                 uint32_t lqt, const uint32_t *cold_wk,
                                 int ncold, uint64_t leaf_close_slots)
{
    if (leaf_close_slots == 0) {
        return;
    }
    uint32_t total = lqt + (uint32_t)(ncold > 0 ? ncold : 0);
    for (uint32_t idx = 0; idx < total; idx++) {
        uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
        _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            _PyJitIns *ins = &ir->ins[k];
            if (ins->op != _PyJIT_OP_own_Close ||
                (ins->imm & _PyJIT_CLOSE_NODRAIN) != 0 || ins->nargs < 1)
            {
                continue;
            }
            _PyJitRef r = _PyJitIR_Operands(ir, ins)[0];
            int sl = -1;
            if (r < k && mj_is_cur_frame_slot_load(ir, &ir->ins[r], &sl) &&
                sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
                (leaf_close_slots & (1ULL << sl)) != 0)
            {
                ins->imm |= _PyJIT_CLOSE_NODRAIN;
            }
        }
    }
}

static int
mj_licm_ref_is_inv_slot(const _PyJitIR *ir, _PyJitRef r, uint64_t loop_writes,
                        int *out_sl)
{
    if (r >= ir->nins) {
        return 0;
    }
    int sl = -1;
    if (!mj_is_cur_frame_slot_load(ir, &ir->ins[r], &sl) ||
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
    return r < ir->nins &&
           ir->ins[r].op == _PyJIT_OP_trace_Const &&
           (uintptr_t)ir->ins[r].imm == (uintptr_t)&_PyRop_ActiveBufferLease;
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
mj_licm_record_guard(const MJMethod *m, const MJBlock *b, uint32_t guard_k,
                     uint64_t lws, uint64_t latch_int, uint64_t latch_flt,
                     uint8_t lmh, int allow_fguards, int hoist_lease,
                     const MJDomFacts *hf, MJDomFacts *hoist_f,
                     MJLicmFieldGuard *fguards, int *nfguards)
{
    const _PyJitIR *ir = b->ir;
    uint16_t snap = ir->ins[guard_k].snap;
    if (snap == _PyJIT_NO_SNAP || snap >= b->nguards) {
        return;
    }
    int32_t gt = b->guard_targets[snap];
    if (gt < 0 || !m->blocks[gt].is_cold) {
        /* Never hoist a hot dispatch branch (e.g. u8->u16 dict or format
         * switch) to a preheader interpreter bailout. */
        return;
    }
    _PyJitRef cond = _PyJitIR_Operands(ir, &ir->ins[guard_k])[0];
    if (cond >= guard_k) {
        return;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    uint64_t scalar_mask = hf->slot_is_int | hf->slot_is_float |
                           hf->slot_is_tagged_index |
                           hoist_f->slot_is_int | hoist_f->slot_is_float |
                           hoist_f->slot_is_tagged_index;
    uint64_t obj_mask = hf->slot_is_obj | hoist_f->slot_is_obj;
    if (info->tests_decide && info->ntests > 0) {
        for (int ti = 0; ti < info->ntests; ti++) {
            if (info->tests[ti].arg >= ci->nargs) {
                continue;
            }
            _PyJitRef r = ca[info->tests[ti].arg];
            uint8_t f = info->tests[ti].fact;
            int sl = -1;
            if (f == _PyTRACE_FACT_INLINE_INT) {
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
            if (f == _PyTRACE_FACT_INLINE_FLOAT) {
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
            if (f == _PyTRACE_FACT_OBJECT && !(hf->slot_is_obj & bit)) {
                hoist_f->slot_is_obj |= bit;
            }
            else if (f == _PyTRACE_FACT_EXACT && info->tests[ti].type != NULL) {
                const PyTypeObject *tp = (const PyTypeObject *)info->tests[ti].type;
                const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
                const MJSlotObjFact *lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
                if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
                    (_PyMethodOpt_TypeIsImmutableClass(tp) || !(lmh & MJ_HEAP_PYTHON)) &&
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
                (!_PyMethodOpt_TypeIsImmutableClass(tp) && (lmh & MJ_HEAP_PYTHON)) ||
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
        case MJ_GFACT_FIELD_CONST: {
            if (!allow_fguards || *nfguards >= MJ_LICM_MAX_FGUARDS) {
                return;
            }
#ifndef Py_GIL_DISABLED
            if (hoist_lease && gf.base_field == _PyJIT_FIELD_COUNT &&
                mj_licm_is_lease_field(gf.field) &&
                mj_licm_ref_is_active_lease_ptr(ir, gf.val_ref))
            {
                if (mj_licm_find_fguard(fguards, *nfguards, -1,
                                        _PyJIT_FIELD_COUNT, gf.field,
                                        gf.cmp_op, gf.mask, gf.uval) < 0)
                {
                    fguards[(*nfguards)++] = (MJLicmFieldGuard){
                        .slot = -1,
                        .base_field = _PyJIT_FIELD_COUNT,
                        .field = gf.field,
                        .cmp_op = gf.cmp_op,
                        .field_rep = gf.field_rep,
                        .mask = gf.mask,
                        .imm = gf.uval,
                    };
                }
                return;
            }
#else
            (void)hoist_lease;
#endif
            if (!mj_licm_field_is_invariant(gf.field, -1, lmh)) {
                return;
            }
            int sl = -1;
            if (!mj_licm_ref_is_inv_slot(ir, gf.val_ref, lws, &sl)) {
                return;
            }
            if (gf.base_field == _PyJIT_FIELD_COUNT) {
                if (!mj_licm_slot_proves_field_layout(hf, hoist_f, sl, gf.field)) {
                    return;
                }
            }
            else {
                if (!mj_licm_field_is_invariant(gf.base_field, -1, lmh) ||
                    !mj_licm_slot_proves_field_layout(hf, hoist_f, sl, gf.base_field) ||
                    !mj_licm_two_hop_layout_valid(gf.base_field, gf.field))
                {
                    return;
                }
            }
            if (mj_licm_find_fguard(fguards, *nfguards, (int16_t)sl,
                                    gf.base_field, gf.field, gf.cmp_op,
                                    gf.mask, gf.uval) < 0)
            {
                fguards[(*nfguards)++] = (MJLicmFieldGuard){
                    .slot = (int16_t)sl,
                    .base_field = gf.base_field,
                    .field = gf.field,
                    .cmp_op = gf.cmp_op,
                    .field_rep = gf.field_rep,
                    .mask = gf.mask,
                    .imm = gf.uval,
                };
            }
            return;
        }
        default:
            return;
    }
}

static void
mj_licm_scan_block_chains(const MJMethod *m, uint32_t bi, uint64_t lws,
                          uint8_t lmh, int hoist_lease, int discover_new,
                          const MJDomFacts *hf, const MJDomFacts *hoist_f,
                          const MJLicmFieldGuard *fguards, int nfguards,
                          MJLicmChain *chains, int *nchains,
                          MJLicmUse *cuses, int *ncuses)
{
    const _PyJitIR *ir = m->blocks[bi].ir;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op != _PyJIT_OP_obj_LoadField || ins->nargs != 1) {
            continue;
        }
        _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
        if (base >= k) {
            continue;
        }
        uint8_t ckind = 0;
        int16_t cslot = -1;
        uint16_t cbase_field = _PyJIT_FIELD_COUNT;
        int match = 0;

        if ((ins->field == _PyJIT_FIELD_Function_globals ||
             ins->field == _PyJIT_FIELD_Function_builtins) &&
            ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
            ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
            ir->ins[base].nargs == 1)
        {
            _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
            if (fr < base && ir->ins[fr].op == _PyJIT_OP_trace_Frame) {
                ckind = MJ_LICM_CHAIN_FUNC_GLOBALS;
                match = 1;
            }
        }
#ifndef Py_GIL_DISABLED
        else if (hoist_lease && ins->imm < 0 &&
                 mj_licm_is_lease_field(ins->field) &&
                 mj_licm_ref_is_active_lease_ptr(ir, base))
        {
            ckind = MJ_LICM_CHAIN_LEASE_FIELD;
            cslot = -1;
            match = 1;
        }
#endif
        else if (mj_licm_field_is_invariant(ins->field, ins->imm, lmh)) {
            int sl = -1;
            if (ins->field != _PyJIT_FIELD_Object_type &&
                mj_licm_ref_is_inv_slot(
                    ir, _PyMethodOpt_DomUnwrapAsObj(ir, base), lws, &sl))
            {
                if (mj_licm_slot_proves_field_layout(hf, hoist_f, sl, ins->field)) {
                    /* Inline constant-indexed Tuple.items[c] requires proven
                     * Tuple.size > c before preheader emission. */
                    if (_PyJit_Fields[ins->field].shape != _PyJIT_SHAPE_INLINE ||
                        mj_licm_tuple_index_proven_inbounds(
                            fguards, nfguards, sl, ins->imm))
                    {
                        ckind = MJ_LICM_CHAIN_OBJ_FIELD;
                        cslot = (int16_t)sl;
                        match = 1;
                    }
                }
            }
            else if (ins->imm < 0 &&
                     ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
                     ir->ins[base].nargs == 1 && ir->ins[base].imm < 0)
            {
                uint16_t bf = ir->ins[base].field;
                _PyJitRef b2 = _PyJitIR_Operands(ir, &ir->ins[base])[0];
                if (b2 < base &&
                    mj_licm_field_is_invariant(bf, -1, lmh) &&
                    mj_licm_two_hop_layout_valid(bf, ins->field) &&
                    mj_licm_ref_is_inv_slot(
                        ir, _PyMethodOpt_DomUnwrapAsObj(ir, b2), lws, &sl) &&
                    mj_licm_slot_proves_field_layout(hf, hoist_f, sl, bf))
                {
                    ckind = MJ_LICM_CHAIN_OBJ_FIELD2;
                    cslot = (int16_t)sl;
                    cbase_field = bf;
                    match = 1;
                }
            }
        }
#ifdef Py_GIL_DISABLED
        (void)hoist_lease;
#endif
        if (!match) {
            continue;
        }
        int cidx = -1;
        for (int ci = 0; ci < *nchains; ci++) {
            if (chains[ci].kind == ckind && chains[ci].slot == cslot &&
                chains[ci].base_field == cbase_field &&
                chains[ci].field == ins->field &&
                chains[ci].imm == ins->imm &&
                chains[ci].rep == ins->rep)
            {
                cidx = ci;
                break;
            }
        }
        if (cidx < 0) {
            if (!discover_new ||
                *nchains >= MJ_LICM_LOCAL_MAX_CHAINS ||
                m->max_tpl_slots + (uint32_t)(*nchains) >= MJ_EBB_MAX_TPL)
            {
                continue;
            }
            cidx = (*nchains)++;
            chains[cidx] = (MJLicmChain){
                .kind = ckind,
                .slot = cslot,
                .base_field = cbase_field,
                .field = ins->field,
                .imm = ins->imm,
                .rep = ins->rep,
                .tpl_slot = 0,
            };
        }
        if (*ncuses < MJ_LICM_LOCAL_MAX_USES) {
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
                be, base, fg->base_field, _PyJIT_REP_PTR, -1);
        }
    }
    uint8_t rep = fg->field_rep;
    if (rep == _PyJIT_REP_NONE || rep == _PyJIT_REP_ANY) {
        rep = _PyJit_Fields[fg->field].rep;
    }
    _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
        be, base, fg->field, rep, -1);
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
        MJBlock *b = &m->blocks[loop_wk[li]];
        _PyJitIR *ir = b->ir;
        int erased_any = 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op != _PyJIT_OP_trace_Guard || ir->ins[k].nargs != 1) {
                continue;
            }
            _PyJitRef cond = _PyJitIR_Operands(ir, &ir->ins[k])[0];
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
                mj_erase_ins(ir, k);
                erased_any = 1;
            }
        }
        if (erased_any) {
            _PyMethodOpt_CompactBlockGuards(b);
            _PyMethodOpt_DceBlock(&m->zone, b);
        }
    }
}

#ifndef Py_GIL_DISABLED
static inline int
mj_licm_is_exit_term(MJTermKind term)
{
    return term == MJ_TERM_EXIT_INTERPRET ||
           term == MJ_TERM_EXIT_MISS ||
           term == MJ_TERM_EXIT_RAISE ||
           term == MJ_TERM_EXIT_REDIRECT;
}

static inline int
mj_licm_term_nsucc(const MJBlock *b)
{
    switch (b->term) {
        case MJ_TERM_JUMP:
        case MJ_TERM_JUMP_WARM:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
            return 1;
        case MJ_TERM_BRANCH:
        case MJ_TERM_ALLOC_INIT:
            return 2;
        case MJ_TERM_CASES:
            return (int)b->u.cases.ncases;
        default:
            return 0;
    }
}

static int
mj_licm_is_pure_release_block(const MJMethod *m, const uint8_t *in_loop,
                              uint32_t nb, int32_t bid)
{
    if (bid < 0 || (uint32_t)bid >= m->nblocks) {
        return 0;
    }
    const MJBlock *b = &m->blocks[bid];
    if (b->term != MJ_TERM_JUMP || b->nguards != 0 || b->ir->nins != 1 ||
        b->ir->ins[0].op != _PyJIT_OP_obj_BufferLeaseRelease)
    {
        return 0;
    }
    int32_t s = b->succ[0];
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
mj_licm_emit_lease_release_block(MJMethod *m, int32_t target_bid, uint8_t is_cold)
{
    int32_t rbid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (rbid < 0) {
        return -1;
    }
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, rbid, (uint32_t)-1, MJ_FRAME_LIVE, NULL);
    (void)_PyMethodJit_BeEmitOp(
        &rbe, _PyJIT_OP_obj_BufferLeaseRelease, _PyJIT_REP_NONE, 0, 0, NULL, 0);
    m->blocks[rbid].term = MJ_TERM_JUMP;
    m->blocks[rbid].succ[0] = target_bid;
    return m->failed ? -1 : rbid;
}

static int32_t
mj_licm_get_lease_release_tramp(MJMethod *m, MJLicmLeaseTrampCache *cache,
                                int32_t orig_tgt)
{
    for (int i = 0; i < cache->count; i++) {
        if (cache->orig[i] == orig_tgt) {
            return cache->tramp[i];
        }
    }
    int32_t tbid = mj_licm_emit_lease_release_block(m, orig_tgt, 1);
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

/* Detect whether natural loop L (together with any non-reentrant cold rejoin
 * blocks like ForIter.Range's BoxI64) contains a hoistable 2D buffer lease on
 * a single loop-invariant slot with zero reentrant/Python/call effects.
 * Returns 1 and sets *out_slot if sound to hoist, else 0. */
static int
mj_licm_detect_loop_lease(const MJMethod *m, const MJDomTree *dt,
                          const uint32_t *loop_wk, uint32_t lqt,
                          const uint32_t *cold_wk, int ncold,
                          const uint32_t *latches, int nlatches,
                          uint64_t lws, uint8_t lmh, uint64_t leaf_close_slots,
                          const MJDomFacts *hf, int *out_slot)
{
    if ((lmh & MJ_HEAP_PYTHON) != 0 || ncold < 0) {
        return 0;
    }
    int lease_slot = -1;
    int has_dom_acq = 0;
    int has_rel = 0;
    uint32_t total = lqt + (uint32_t)ncold;
    for (uint32_t idx = 0; idx < total; idx++) {
        uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
        const MJBlock *b = &m->blocks[bi];
        const _PyJitIR *ir = b->ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_obj_BufferLeaseRelease) {
                has_rel = 1;
                continue;
            }
            if (ins->op == _PyJIT_OP_own_Close) {
                if ((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) {
                    continue;
                }
                int sl = -1;
                if (ins->nargs >= 1) {
                    _PyJitRef r = _PyJitIR_Operands(ir, ins)[0];
                    if (r < k && mj_is_cur_frame_slot_load(ir, &ir->ins[r], &sl) &&
                        sl >= 0 && sl < MJ_DOM_MAX_SLOTS &&
                        (leaf_close_slots & (1ULL << sl)) != 0)
                    {
                        continue;
                    }
                }
                return 0;
            }
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (info->lowering == _PyJIT_LOWER_CALL ||
                (info->effects & (_PyJIT_EFFECT_runs_python |
                                  _PyJIT_EFFECT_polls |
                                  _PyJIT_EFFECT_switches_frame |
                                  _PyJIT_EFFECT_releases)) != 0 ||
                info->reentry >= _PyJIT_REENTRY_DRAINS)
            {
                return 0;
            }
        }
        switch (b->term) {
            case MJ_TERM_JUMP:
            case MJ_TERM_BRANCH:
            case MJ_TERM_JUMP_WARM:
                break;
            case MJ_TERM_CASES: {
                if (b->u.cases.call_op == _PyJIT_OP_arith_BoxI64) {
                    break;
                }
                if (idx >= lqt ||
                    b->u.cases.call_op != _PyJIT_OP_obj_BufferLeaseAcquire2D ||
                    b->u.cases.call_nargs != 1 || b->u.cases.ncases != 2)
                {
                    return 0;
                }
                int sl = -1;
                if (!mj_licm_ref_is_inv_slot(ir, b->u.cases.call_args[0], lws, &sl)) {
                    return 0;
                }
                if (lease_slot >= 0 && lease_slot != sl) {
                    return 0;
                }
                lease_slot = sl;
                int dom_all = 1;
                for (int li = 0; li < nlatches; li++) {
                    if (!mj_dom_dominates(dt, bi, latches[li])) {
                        dom_all = 0;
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
    if ((hf->slot_is_int | hf->slot_is_float | hf->slot_is_tagged_index) & bit) {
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
    uint32_t total = lqt + (uint32_t)(ncold > 0 ? ncold : 0);
    for (uint32_t idx = 0; idx < total; idx++) {
        uint32_t bi = (idx < lqt) ? loop_wk[idx] : cold_wk[idx - lqt];
        /* 1. Convert in-loop BufferLeaseAcquire2D to direct jump to acquired
         *    path and erase in-loop BufferLeaseRelease instructions. */
        int erased_rel = 0;
        {
            MJBlock *b = &m->blocks[bi];
            _PyJitIR *ir = b->ir;
            for (uint32_t k = 0; k < ir->nins; k++) {
                if (ir->ins[k].op == _PyJIT_OP_obj_BufferLeaseRelease) {
                    mj_erase_ins(ir, k);
                    erased_rel = 1;
                }
            }
            if (b->term == MJ_TERM_CASES &&
                b->u.cases.call_op == _PyJIT_OP_obj_BufferLeaseAcquire2D)
            {
                int32_t acq_ok = b->succ[0];
                b->term = MJ_TERM_JUMP;
                b->succ[0] = acq_ok;
                erased_rel = 1;
            }
            if (erased_rel) {
                _PyMethodOpt_DceBlock(&m->zone, b);
            }
        }

        /* 2. Rewrite JUMP_WARM backedges to check eval_breaker inline and jump
         *    to a cold release + JUMP_WARM(-> ph_bid) trampoline only on poll.
         *    Keeps site_idx emitted while guaranteeing the lease is released
         *    before any signal/GIL poll, trace handoff, or interpreter exit. */
        int32_t rel_jw_bid = -1;
        if (m->blocks[bi].term == MJ_TERM_JUMP_WARM) {
            uint32_t jw_word = m->blocks[bi].u.jump_warm.word;
            uint32_t jw_target = m->blocks[bi].u.jump_warm.target;
            uint32_t jw_site = m->blocks[bi].u.jump_warm.site_idx;
            int32_t jw_succ = m->blocks[bi].succ[0];
            rel_jw_bid = _PyMethodJit_NewBlock(m, -1, 1);
            if (rel_jw_bid < 0) {
                return -1;
            }
            {
                MJBlockEmit rbe;
                _PyMethodJit_BeInit(&rbe, m, rel_jw_bid, (uint32_t)-1,
                                    MJ_FRAME_LIVE, NULL);
                (void)_PyMethodJit_BeEmitOp(
                    &rbe, _PyJIT_OP_obj_BufferLeaseRelease,
                    _PyJIT_REP_NONE, 0, 0, NULL, 0);
                MJBlock *rb = &m->blocks[rel_jw_bid];
                rb->term = MJ_TERM_JUMP_WARM;
                rb->succ[0] = ph_bid;
                rb->u.jump_warm.word = jw_word;
                rb->u.jump_warm.target = jw_target;
                rb->u.jump_warm.site_idx = jw_site;
            }
            MJBlockEmit pbe;
            _PyMethodJit_BeInit(&pbe, m, (int32_t)bi, jw_word,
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
            if (_PyMethodJit_BeEmitGuard(&pbe, ok, rel_jw_bid) < 0) {
                return -1;
            }
            m->blocks[bi].term = MJ_TERM_JUMP;
            m->blocks[bi].succ[0] = jw_succ;
        }

        /* 3. Patch every guard exit edge leaving the lease region to release once. */
        uint16_t ng = m->blocks[bi].nguards;
        for (uint16_t g = 0; g < ng; g++) {
            int32_t tgt = m->blocks[bi].guard_targets[g];
            if (tgt == rel_jw_bid) {
                continue;
            }
            int stays = (tgt >= 0 && (uint32_t)tgt < nb && in_lease[tgt]);
            if (!stays && !mj_licm_is_pure_release_block(m, in_lease, nb, tgt)) {
                int32_t tbid = mj_licm_get_lease_release_tramp(m, &cache, tgt);
                if (tbid < 0) {
                    return -1;
                }
                m->blocks[bi].guard_targets[g] = tbid;
            }
        }

        /* 4. Patch direct exit terminators or successor edges leaving the lease region. */
        if (mj_licm_is_exit_term(m->blocks[bi].term)) {
            int32_t ebid = _PyMethodJit_NewBlock(m, -1, 1);
            if (ebid < 0) {
                return -1;
            }
            m->blocks[ebid].term = m->blocks[bi].term;
            m->blocks[ebid].u = m->blocks[bi].u;
            int32_t tbid = mj_licm_get_lease_release_tramp(m, &cache, ebid);
            if (tbid < 0) {
                return -1;
            }
            m->blocks[bi].term = MJ_TERM_JUMP;
            m->blocks[bi].succ[0] = tbid;
            continue;
        }
        int nsucc = mj_licm_term_nsucc(&m->blocks[bi]);
        for (int s = 0; s < nsucc; s++) {
            int32_t tgt = m->blocks[bi].succ[s];
            if (tgt < 0 || tgt == rel_jw_bid) {
                continue;
            }
            int stays = ((uint32_t)tgt < nb && in_lease[tgt]);
            if (!stays && !mj_licm_is_pure_release_block(m, in_lease, nb, tgt)) {
                int32_t tbid = mj_licm_get_lease_release_tramp(m, &cache, tgt);
                if (tbid < 0) {
                    return -1;
                }
                m->blocks[bi].succ[s] = tbid;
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
        if (!m->blocks[cb].is_cold || (int32_t)cb == new_tgt) {
            continue;
        }
        MJBlock *b = &m->blocks[cb];
        int nsucc = (b->term == MJ_TERM_CASES) ? b->u.cases.ncases : MJ_MAX_CASES;
        for (int si = 0; si < nsucc; si++) {
            if (b->succ[si] == old_tgt) {
                b->succ[si] = new_tgt;
            }
        }
    }
}

static int
mj_licm_hoist_loop(MJMethod *m, const MJDomTree *dt, const MJDomFacts *in_f,
                   const MJDomFacts *out_f, uint32_t h, int16_t lid,
                   int32_t *licm_ph_of_hdr)
{
    uint32_t nb = dt->nb;
    uint32_t latches[32], pres[32];
    int nlatches = 0, npres = 0;
    for (uint32_t pi = dt->pred_off[h]; pi < dt->pred_off[h + 1]; pi++) {
        uint32_t p = dt->pred_edges[pi];
        if (p == dt->root || p >= nb) {
            return 0;
        }
        if (mj_dom_dominates(dt, h, p)) {
            if (nlatches >= 32) {
                return 0;
            }
            latches[nlatches++] = p;
        }
        else {
            if (npres >= 32) {
                return 0;
            }
            pres[npres++] = p;
        }
    }
    if (nlatches == 0 || npres == 0) {
        return 0;
    }

    uint64_t latch_int = ~0ULL;
    uint64_t latch_flt = ~0ULL;
    for (int li = 0; li < nlatches; li++) {
        latch_int &= out_f[latches[li]].slot_is_int;
        latch_flt &= out_f[latches[li]].slot_is_float;
    }

    /* Collect exact natural-loop membership via reverse BFS from latches
     * (dt->loop_hdr only records the innermost loop header, so outer loops
     * must check nested inner loops too).  Hoisted tpl slots / field guards /
     * leases are only sound if no interior block can be externally entered or
     * leave the C frame. */
    uint8_t *in_loop = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *loop_wk = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint32_t lqt = 0;
    int loop_can_tpl = 1;
    if (in_loop == NULL || loop_wk == NULL) {
        loop_can_tpl = 0;
    }
    else {
        memset(in_loop, 0, (size_t)nb);
        in_loop[h] = 1;
        loop_wk[lqt++] = h;
        for (int li = 0; li < nlatches; li++) {
            uint32_t lat = latches[li];
            if (lat < nb && !in_loop[lat]) {
                in_loop[lat] = 1;
                loop_wk[lqt++] = lat;
            }
        }
        for (uint32_t lqh = 1; lqh < lqt; lqh++) {
            uint32_t x = loop_wk[lqh];
            for (uint32_t pi = dt->pred_off[x]; pi < dt->pred_off[x + 1]; pi++) {
                uint32_t p = dt->pred_edges[pi];
                if (p < nb && !in_loop[p] && mj_dom_dominates(dt, h, p)) {
                    in_loop[p] = 1;
                    loop_wk[lqt++] = p;
                }
            }
        }
        for (uint32_t i = 0; i < lqt; i++) {
            uint32_t bi = loop_wk[i];
            if (dt->is_must_ext[bi] ||
                (bi != h && (dt->is_jw_hdr[bi] || dt->loop_id_of_hdr[bi] >= 0)) ||
                m->blocks[bi].term == MJ_TERM_EXIT_DISPATCH ||
                m->blocks[bi].term == MJ_TERM_GEN_SUSPEND ||
                m->blocks[bi].term == MJ_TERM_GEN_RETURN)
            {
                loop_can_tpl = 0;
                break;
            }
        }
    }

    /* Collect hot loop blocks that execute unconditionally on every iteration
     * (dominate every latch of L) in RPO order, starting with h.  Only h may
     * hoist latch_int/latch_flt induction-variable guards; blocks after h only
     * hoist strictly loop-invariant (not in lws) facts, guards, and loads. */
    uint32_t dom_blks[MJ_LICM_MAX_DOM_BLKS];
    int ndom_blks = 0;
    dom_blks[ndom_blks++] = h;
    if (in_loop != NULL) {
        for (uint32_t ri = 1; ri < dt->nrpo && ndom_blks < MJ_LICM_MAX_DOM_BLKS; ri++) {
            uint32_t bi = dt->rpo_order[ri];
            if (bi == h || !in_loop[bi] || dt->is_must_ext[bi]) {
                continue;
            }
            int dom_all = 1;
            for (int li = 0; li < nlatches; li++) {
                if (!mj_dom_dominates(dt, bi, latches[li])) {
                    dom_all = 0;
                    break;
                }
            }
            if (dom_all) {
                dom_blks[ndom_blks++] = bi;
            }
        }
    }

    uint32_t cold_wk[64];
    int ncold = 0;
    uint8_t *in_cold_loop = (in_loop != NULL) ? _PyJitZone_Alloc(&m->zone, (size_t)nb) : NULL;
    if (in_loop != NULL && in_cold_loop != NULL) {
        ncold = mj_licm_collect_loop_cold_blocks(
            m, dt, in_loop, nb, loop_wk, lqt, cold_wk, 64, in_cold_loop);
    }
    else {
        ncold = -1;
    }

    uint64_t lws = dt->loop_writes_slot[lid];
    uint8_t lmh = dt->loop_may_mutate_heap[lid];
    uint64_t leaf_close_slots = 0;
    uint64_t noobj_guard_slots = 0;
    mj_licm_refine_loop_effects(m, dt, in_f, in_loop, nb, loop_wk, lqt,
                                lid, h, loop_can_tpl, cold_wk, ncold,
                                &lws, &lmh, &leaf_close_slots, &noobj_guard_slots);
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
    if (loop_can_tpl && in_loop != NULL && ncold >= 0) {
        hoist_lease = mj_licm_detect_loop_lease(
            m, dt, loop_wk, lqt, cold_wk, ncold, latches, nlatches,
            lws, lmh, leaf_close_slots, hf, &lease_slot);
    }
#endif

    MJDomFacts hoist_f = {0};
    MJLicmFieldGuard fguards[MJ_LICM_MAX_FGUARDS];
    int nfguards = 0;
    for (int di = 0; di < ndom_blks; di++) {
        const MJBlock *db = &m->blocks[dom_blks[di]];
        const _PyJitIR *ir = db->ir;
        uint64_t li_mask = (dom_blks[di] == h) ? latch_int : 0;
        uint64_t lf_mask = (dom_blks[di] == h) ? latch_flt : 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_trace_Guard && ir->ins[k].nargs == 1) {
                mj_licm_record_guard(m, db, k, lws, li_mask, lf_mask, lmh,
                                     loop_can_tpl, hoist_lease, hf, &hoist_f,
                                     fguards, &nfguards);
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

    MJLicmChain chains[MJ_LICM_LOCAL_MAX_CHAINS];
    MJLicmUse cuses[MJ_LICM_LOCAL_MAX_USES];
    int nchains = 0, ncuses = 0;
    int scanned_chains = 0;
    if (_PyMethodOpt_DomFactsEmpty(&hoist_f) && nfguards == 0 && !hoist_lease) {
        if (loop_can_tpl && m->max_tpl_slots < 60) {
            for (int di = 0; di < ndom_blks; di++) {
                mj_licm_scan_block_chains(m, dom_blks[di], lws, lmh, hoist_lease, 1,
                                          hf, &hoist_f, fguards, nfguards,
                                          chains, &nchains, cuses, &ncuses);
            }
            if (nchains > 0 && in_loop != NULL) {
                for (uint32_t i = 0; i < lqt; i++) {
                    uint32_t bi = loop_wk[i];
                    int is_dom = 0;
                    for (int di = 0; di < ndom_blks; di++) {
                        if (dom_blks[di] == bi) {
                            is_dom = 1;
                            break;
                        }
                    }
                    if (!is_dom) {
                        mj_licm_scan_block_chains(m, bi, lws, lmh, hoist_lease, 0,
                                                  hf, &hoist_f, fguards, nfguards,
                                                  chains, &nchains, cuses, &ncuses);
                    }
                }
            }
        }
        scanned_chains = 1;
        if (nchains == 0) {
            return 0;
        }
    }

    int32_t interp_bid = _PyMethodJit_GetInterpretBlock(m, (uint32_t)m->blocks[h].py_word);
    int32_t ph_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (interp_bid < 0 || ph_bid < 0) {
        return -1;
    }
    int32_t chain_bid = ph_bid;
#ifndef Py_GIL_DISABLED
    if (hoist_lease) {
        chain_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (chain_bid < 0) {
            return -1;
        }
    }
#endif

    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ph_bid, (uint32_t)m->blocks[h].py_word,
                        MJ_FRAME_LIVE, NULL);
    if (!_PyMethodOpt_DomFactsEmpty(&hoist_f) &&
        _PyMethodOpt_DomEmitFactGuards(&pbe, &hoist_f, interp_bid) < 0)
    {
        return -1;
    }
    /* Guard leaf-close slots hold NULL or inline scalar at preheader entry so
     * in-loop closes on those slots can never trigger __del__ / f_locals. */
    if (noobj_guard_slots != 0) {
        uint64_t gm = noobj_guard_slots;
        while (gm != 0) {
            int gsl = __builtin_ctzll(gm);
            gm &= gm - 1;
            if (mj_licm_emit_noobj_close_guard(&pbe, gsl, interp_bid) < 0) {
                return -1;
            }
        }
    }
    /* Emit non-lease field guards before acquiring lease (on failure, lease is
     * not held so bailing straight to interp_bid is balanced). */
    for (int fi = 0; fi < nfguards; fi++) {
        if (fguards[fi].slot >= 0 &&
            mj_licm_emit_field_guard(&pbe, &fguards[fi], interp_bid) < 0)
        {
            return -1;
        }
    }

    MJBlockEmit *cbe_ptr = &pbe;
    MJBlockEmit post_be;
#ifndef Py_GIL_DISABLED
    if (hoist_lease) {
        _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&pbe, lease_slot);
        MJBlock *pb = &m->blocks[ph_bid];
        pb->term = MJ_TERM_CASES;
        pb->u.cases.call_op = _PyJIT_OP_obj_BufferLeaseAcquire2D;
        pb->u.cases.call_nargs = 1;
        pb->u.cases.ncases = 2;
        pb->u.cases.drain_after = 0;
        pb->u.cases.call_out_slot = _PyJIT_NO_REF;
        pb->u.cases.call_args[0] = obj_v;
        pb->succ[0] = chain_bid;
        pb->succ[1] = interp_bid;
        pb->u.cases.payload_slot[0] = -1;
        pb->u.cases.payload_slot[1] = -1;
        pb->u.cases.second_slot[0] = -1;
        pb->u.cases.second_slot[1] = -1;

        _PyMethodJit_BeInit(&post_be, m, chain_bid, (uint32_t)m->blocks[h].py_word,
                            MJ_FRAME_LIVE, NULL);
        int32_t post_bail = -1;
        for (int fi = 0; fi < nfguards; fi++) {
            if (fguards[fi].slot < 0) {
                if (post_bail < 0) {
                    post_bail = mj_licm_emit_lease_release_block(m, interp_bid, 1);
                    if (post_bail < 0) {
                        return -1;
                    }
                }
                if (mj_licm_emit_field_guard(&post_be, &fguards[fi], post_bail) < 0) {
                    return -1;
                }
            }
        }
        cbe_ptr = &post_be;
    }
#endif

    /* Erase hoisted field guards and DCE dead guard-only loads BEFORE scanning
     * chains so guard-only loads (e.g. Dict.values, DictKeys.kind,
     * MemoryView.ndim) do not consume tpl slots. */
    if (nfguards > 0 && in_loop != NULL) {
        mj_licm_erase_hoisted_fguards(m, loop_wk, lqt, lws, fguards, nfguards);
    }

    if (!scanned_chains && loop_can_tpl && m->max_tpl_slots < 60) {
        /* Pass 1: discover chains in unconditional per-iteration blocks. */
        for (int di = 0; di < ndom_blks; di++) {
            mj_licm_scan_block_chains(m, dom_blks[di], lws, lmh, hoist_lease, 1,
                                      hf, &hoist_f, fguards, nfguards,
                                      chains, &nchains, cuses, &ncuses);
        }
        /* Pass 2: collect matching uses in remaining hot blocks of L without
         * introducing speculative chains from conditional branches. */
        if (nchains > 0 && in_loop != NULL) {
            for (uint32_t i = 0; i < lqt; i++) {
                uint32_t bi = loop_wk[i];
                int is_dom = 0;
                for (int di = 0; di < ndom_blks; di++) {
                    if (dom_blks[di] == bi) {
                        is_dom = 1;
                        break;
                    }
                }
                if (!is_dom) {
                    mj_licm_scan_block_chains(m, bi, lws, lmh, hoist_lease, 0,
                                              hf, &hoist_f, fguards, nfguards,
                                              chains, &nchains, cuses, &ncuses);
                }
            }
        }
    }

    for (int ci = 0; ci < nchains; ci++) {
        uint16_t tsl = (uint16_t)m->max_tpl_slots++;
        chains[ci].tpl_slot = tsl;
        _PyJitRef val;
        if (chains[ci].kind == MJ_LICM_CHAIN_FUNC_GLOBALS) {
            _PyJitRef fr = _PyMethodJit_BeFrame(cbe_ptr);
            _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
                cbe_ptr, fr, _PyJIT_FIELD_Frame_funcobj, _PyJIT_REP_PTR, -1);
            val = _PyMethodJit_BeLoadFieldCached(
                cbe_ptr, fn, chains[ci].field, chains[ci].rep, -1);
        }
        else if (chains[ci].kind == MJ_LICM_CHAIN_LEASE_FIELD) {
#ifndef Py_GIL_DISABLED
            _PyJitRef lptr = _PyMethodJit_BeConst(
                cbe_ptr, _PyJIT_REP_PTR,
                (int64_t)(uintptr_t)&_PyRop_ActiveBufferLease);
            val = _PyMethodJit_BeLoadFieldCached(
                cbe_ptr, lptr, chains[ci].field, chains[ci].rep, -1);
#else
            return -1;
#endif
        }
        else if (chains[ci].kind == MJ_LICM_CHAIN_OBJ_FIELD2) {
            _PyJitRef lv = _PyMethodJit_BeLoadHome(cbe_ptr, chains[ci].slot);
            _PyJitRef obj = _PyMethodJit_BeEmitUnary(
                cbe_ptr, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, lv);
            _PyJitRef mid = _PyMethodJit_BeLoadFieldCached(
                cbe_ptr, obj, chains[ci].base_field, _PyJIT_REP_PTR, -1);
            val = _PyMethodJit_BeLoadFieldCached(
                cbe_ptr, mid, chains[ci].field, chains[ci].rep, chains[ci].imm);
        }
        else {
            _PyJitRef lv = _PyMethodJit_BeLoadHome(cbe_ptr, chains[ci].slot);
            _PyJitRef obj = _PyMethodJit_BeEmitUnary(
                cbe_ptr, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, lv);
            val = _PyMethodJit_BeLoadFieldCached(
                cbe_ptr, obj, chains[ci].field, chains[ci].rep, chains[ci].imm);
        }
        _PyMethodJit_BeStoreTpl(cbe_ptr, tsl, val);
    }
    if (m->failed) {
        return -1;
    }
    m->blocks[chain_bid].term = MJ_TERM_JUMP;
    m->blocks[chain_bid].succ[0] = (int32_t)h;

    for (int ui = 0; ui < ncuses; ui++) {
        MJBlock *ub = &m->blocks[cuses[ui].bid];
        _PyJitIns *uins = &ub->ir->ins[cuses[ui].ins_k];
        const MJLicmChain *ch = &chains[cuses[ui].chain_idx];
        *uins = (_PyJitIns){
            .op = _PyJIT_OP_trace_TplLoad,
            .rep = ch->rep,
            .nargs = 0,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
            .imm = (int64_t)ch->tpl_slot,
        };
    }

    if (leaf_close_slots != 0 && in_loop != NULL) {
        mj_licm_mark_leaf_closes_nodrain(m, loop_wk, lqt, cold_wk, ncold,
                                         leaf_close_slots);
    }

#ifndef Py_GIL_DISABLED
    if (hoist_lease) {
        for (int ci = 0; ci < ncold; ci++) {
            in_loop[cold_wk[ci]] = 1;
        }
        if (mj_licm_rewrite_loop_for_lease(m, in_loop, nb, loop_wk, lqt,
                                           cold_wk, ncold, ph_bid) < 0)
        {
            return -1;
        }
    }
#endif

    for (int pi = 0; pi < npres; pi++) {
        MJBlock *pb = &m->blocks[pres[pi]];
        int nsucc = (pb->term == MJ_TERM_CASES) ? pb->u.cases.ncases : MJ_MAX_CASES;
        for (int si = 0; si < nsucc; si++) {
            if (pb->succ[si] == (int32_t)h) {
                pb->succ[si] = ph_bid;
            }
        }
    }
    /* Redirect any cold predecessors (e.g. Resume.Poll slow path or cold miss
     * blocks targeting h) through PH so hoisted guards, tpl loads, and leases
     * always run before entering h. */
    _PyMethodOpt_RedirectColdEdgesTo(m, nb, (int32_t)h, ph_bid);
    m->blocks[h].no_ext_entry = 1;
    if (nchains > 0 || nfguards > 0 || hoist_lease || leaf_close_slots != 0) {
        /* Every interior block of a loop with hoisted tpl slots, erased field
         * guards, or an active buffer lease must refuse direct external entry
         * so control cannot bypass ph_bid. */
        for (uint32_t i = 0; i < lqt; i++) {
            m->blocks[loop_wk[i]].no_ext_entry = 1;
        }
    }
    if (m->blocks[h].py_word >= 0 &&
        m->winfo[m->blocks[h].py_word].entry_block == (int32_t)h)
    {
        m->winfo[m->blocks[h].py_word].entry_block = ph_bid;
    }
    if (licm_ph_of_hdr != NULL) {
        licm_ph_of_hdr[h] = ph_bid;
    }
    return 1;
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
    int hoisted_any = 0;
    for (uint32_t h = 0; h < dt->nb; h++) {
        int16_t lid = dt->loop_id_of_hdr[h];
        if (lid < 0 || m->blocks[h].py_word < 0 ||
            m->blocks[h].is_cold || dt->is_must_ext[h])
        {
            continue;
        }
        int r = mj_licm_hoist_loop(m, dt, in_f, out_f, h, lid, licm_ph_of_hdr);
        if (r < 0) {
            return -1;
        }
        if (r > 0) {
            hoisted_any = 1;
        }
    }
    return hoisted_any;
}


#endif  /* _PY_JIT_SUPPORTED */
