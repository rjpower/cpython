/*
 * Debug-only structural CFG and IR verifier for the Method JIT.
 * _PyMethodJit_VerifyIR, _PyMethodJit_VerifyRematSlotV54, and
 * _PyMethodJit_VerifySnapPlanV66 are called from jit.c after expansion,
 * pass.c after optimization passes, rc.c after remat edits, and codegen.c
 * before lowering and after snapshot planning.
 *
 * Validates CFG target/auxiliary edges, SSA ordering and reps, template-slot
 * bounds and definitions, virtual-iterator regions, guard-snapshot coupling,
 * 2D buffer-lease balance, must-raise exits, local SSA owner balance
 * (Rule V66), forward 1-bit `drain_pending` dataflow (Rule V67), and
 * forward 1-bit `observer_fence_pending` dataflow (Rule V68) without
 * mutating the MJMethod. Release builds compile to static inline no-op stubs
 * in internal.h and snap.h.
 */

#include "Python.h"
#include "jit_facts.h"
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_log.h"
#include "pycore_ceval.h"
#include "pycore_ceval_jit.h"
#include "pycore_interpframe.h"
#include "pycore_ir_outcomes.h"
#include "pycore_jit_memory.h"
#include "jit_method.h"
#include "pycore_pystate.h"

#include <stdarg.h>

#if defined(_PY_JIT_SUPPORTED) && (!defined(NDEBUG) || defined(Py_DEBUG))

#include "internal.h"
#include "opt.h"
#include "snap.h"
#define PYJIT_ALLOW_CFG_IMPL
#include "cfg_impl.h"
#undef PYJIT_ALLOW_CFG_IMPL

static const char *
mj_verify_stage_name(MJVerifyStage stage, const char *detail)
{
    if (stage == MJ_VERIFY_PASS && detail != NULL) {
        return detail;
    }
    switch (stage) {
        case MJ_VERIFY_EXPAND:      return "expand";
        case MJ_VERIFY_PASS:        return "pass";
        case MJ_VERIFY_RC:          return "rc";
        case MJ_VERIFY_OPT:          return "opt";
        case MJ_VERIFY_PRE_CODEGEN:  return "pre-codegen";
        case MJ_VERIFY_POST_CODEGEN: return "post-codegen";
        case MJ_VERIFY_GENERAL:      return "verify";
    }
    return "verify";
}

static void
mj_verify_fail(const PyCodeObject *code, MJVerifyStage stage,
               const char *detail, const char *fmt, ...)
{
    FILE *sink = _PyJitLog_Sink(_PyInterpreterState_GET());
    (void)fprintf(sink, "method-jit verify[%s] failed in ",
                  mj_verify_stage_name(stage, detail));
    (void)_PyJitLog_WriteCodeName(sink, code);
    (void)fputs(": ", sink);
    va_list ap;
    va_start(ap, fmt);
    (void)vfprintf(sink, fmt, ap);
    va_end(ap);
    (void)fputc('\n', sink);
    assert(0);
}

#define MJ_VERIFY_CHECK(cond, ...)                                           \
    do {                                                                     \
        if (!(cond)) {                                                       \
            mj_verify_fail(m->code, stage, detail, __VA_ARGS__);             \
        }                                                                    \
    } while (0)

static _PyJitRef
mj_verify_strip_dup(const _PyJitIR *ir, _PyJitRef r)
{
    uint32_t limit = ir->nins;
    while (r < limit && ir->ins[r].op == _PyJIT_OP_own_Dup &&
           ir->ins[r].nargs == 1)
    {
        _PyJitRef next = _PyJitIR_Operands(ir, &ir->ins[r])[0];
        if (next >= r) {
            break;
        }
        r = next;
    }
    return r;
}

static int
mj_verify_ref_matches_val(const _PyJitIR *ir, _PyJitRef ref, _PyJitRef limit,
                          _PyJitRef vref)
{
    if (ref == vref) {
        return 1;
    }
    if (ref < limit && ir->ins[ref].op == _PyJIT_OP_val_AsObject &&
        ir->ins[ref].nargs == 1)
    {
        ref = _PyJitIR_Operands(ir, &ir->ins[ref])[0];
        if (ref == vref) {
            return 1;
        }
    }
    return ref < limit && mj_verify_strip_dup(ir, ref) == vref;
}

static int
mj_verify_cond_proves_leaf(const _PyJitIR *ir, _PyJitRef cond,
                           _PyJitRef vref, int depth)
{
    if (depth > 8 || cond >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitOpInfo *cinfo = &_PyJit_Ops[ci->op];
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    for (int ti = 0; ti < cinfo->ntests; ti++) {
        if (cinfo->tests[ti].arg >= ci->nargs ||
            !mj_verify_ref_matches_val(ir, ca[cinfo->tests[ti].arg], cond, vref))
        {
            continue;
        }
        uint8_t tf = cinfo->tests[ti].fact;
        const void *ttp = (tf == _PyJIT_FACT_EXACT)
            ? cinfo->tests[ti].type
            : _PyJit_Facts[tf].type;
        if ((_PyJit_Facts[tf].implies & _PyJIT_FACTS_UNCOUNTED) != 0 ||
            mj_type_is_safe_leaf(ttp))
        {
            return 1;
        }
    }
    if (ci->op == _PyJIT_OP_arith_Or && ci->nargs == 2) {
        return ca[0] < cond && ca[1] < cond &&
               mj_verify_cond_proves_leaf(ir, ca[0], vref, depth + 1) &&
               mj_verify_cond_proves_leaf(ir, ca[1], vref, depth + 1);
    }
    if (ci->op == _PyJIT_OP_arith_And && ci->nargs == 2) {
        return (ca[0] < cond &&
                mj_verify_cond_proves_leaf(ir, ca[0], vref, depth + 1)) ||
               (ca[1] < cond &&
                mj_verify_cond_proves_leaf(ir, ca[1], vref, depth + 1));
    }
    if (ci->op != _PyJIT_OP_arith_Eq || ci->nargs != 2) {
        return 0;
    }
    for (int side = 0; side < 2; side++) {
        _PyJitRef lr = ca[side];
        _PyJitRef cr = ca[1 - side];
        if (lr >= cond || cr >= cond ||
            ir->ins[cr].op != _PyJIT_OP_core_Const)
        {
            continue;
        }
        int64_t cimm = ir->ins[cr].imm;
        if (lr == vref) {
            PyValueBorrow cv = { (uintptr_t)cimm };
            if (!PyValue_IsObject(cv)) {
                return 1;
            }
        }
        if (cimm == 0 && ir->ins[lr].op == _PyJIT_OP_val_IsObject &&
            ir->ins[lr].nargs == 1 &&
            _PyJitIR_Operands(ir, &ir->ins[lr])[0] == vref)
        {
            return 1;
        }
        if (ir->ins[lr].op == _PyJIT_OP_obj_LoadField &&
            ir->ins[lr].field == _PyJIT_FIELD_Object_type &&
            ir->ins[lr].nargs >= 1)
        {
            _PyJitRef ob = _PyJitIR_Operands(ir, &ir->ins[lr])[0];
            if (mj_verify_ref_matches_val(ir, ob, lr, vref) &&
                mj_type_is_safe_leaf((const void *)(uintptr_t)cimm))
            {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_verify_guard_proves_leaf(const _PyJitIR *ir, uint32_t j, _PyJitRef vref)
{
    const _PyJitIns *ji = &ir->ins[j];
    if (ji->op != _PyJIT_OP_core_Guard || ji->nargs < 1) {
        return 0;
    }
    _PyJitRef cond = _PyJitIR_Operands(ir, ji)[0];
    if (cond >= j) {
        return 0;
    }
    return mj_verify_cond_proves_leaf(ir, cond, vref, 0);
}

static int
mj_verify_ref_is_uncounted_or_leaf(const _PyJitIR *ir, uint32_t k,
                                   _PyJitRef vref)
{
    if (vref >= k) {
        return 0;
    }
    const _PyJitIns *src_ins = &ir->ins[vref];
    if (src_ins->own == _PyJIT_OWN_UNCOUNTED ||
        src_ins->op == _PyJIT_OP_core_Const ||
        src_ins->op == _PyJIT_OP_val_None ||
        (src_ins->op == _PyJIT_OP_thread_Load &&
         src_ins->field == _PyJIT_FIELD_Interp_common_consts))
    {
        return 1;
    }
    const _PyJitOpInfo *sinfo = &_PyJit_Ops[src_ins->op];
    for (int ei = 0; ei < sinfo->nensures; ei++) {
        if (sinfo->ensures[ei].subject != _PyJIT_FACT_RESULT) {
            continue;
        }
        uint8_t ef = sinfo->ensures[ei].fact;
        const void *etp = (ef == _PyJIT_FACT_EXACT)
            ? sinfo->ensures[ei].type
            : _PyJit_Facts[ef].type;
        if ((_PyJit_Facts[ef].implies & _PyJIT_FACTS_UNCOUNTED) != 0 ||
            mj_type_is_safe_leaf(etp))
        {
            return 1;
        }
    }
    if (src_ins->op == _PyJIT_OP_val_FromObject && src_ins->nargs == 1) {
        _PyJitRef pobj = _PyJitIR_Operands(ir, src_ins)[0];
        for (uint32_t j = 0; j < vref; j++) {
            const _PyJitIns *ji = &ir->ins[j];
            if (ji->op == _PyJIT_OP_obj_InitField &&
                ji->field == _PyJIT_FIELD_Object_type &&
                ji->nargs == 2)
            {
                const _PyJitRef *ja = _PyJitIR_Operands(ir, ji);
                if (ja[0] == pobj && ja[1] < j &&
                    ir->ins[ja[1]].op == _PyJIT_OP_core_Const &&
                    mj_type_is_safe_leaf(
                        (const void *)(uintptr_t)ir->ins[ja[1]].imm))
                {
                    return 1;
                }
            }
        }
    }
    for (uint32_t j = vref + 1; j < k; j++) {
        if (mj_verify_guard_proves_leaf(ir, j, vref)) {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    uint64_t slot[2]; /* Frame.slots[0..127] provably leaf/uncounted */
    uint64_t tpl[2];  /* tpl_slot[0..127] provably leaf/uncounted */
} MJVerifyLeafBits;

typedef struct {
    int               built; /* 0 = unbuilt, 1 = ready, -1 = OOM */
    uint32_t          nb;
    uint64_t          fixed_mask[2];
    uint64_t          tpl_alias_frame[2];
    uint8_t          *seen;
    MJVerifyLeafBits *in_bits;
} MJVerifyLeafCache;

static inline int
mj_leaf_bit_get(const uint64_t w[2], int idx)
{
    return idx >= 0 && idx < 128 &&
           (w[idx >> 6] & (UINT64_C(1) << (idx & 63))) != 0;
}

static inline void
mj_leaf_bit_set(uint64_t w[2], int idx)
{
    if (idx >= 0 && idx < 128) {
        w[idx >> 6] |= (UINT64_C(1) << (idx & 63));
    }
}

static inline void
mj_leaf_bit_clear(uint64_t w[2], int idx)
{
    if (idx >= 0 && idx < 128) {
        w[idx >> 6] &= ~(UINT64_C(1) << (idx & 63));
    }
}

static void
mj_verify_leaf_cache_free(MJVerifyLeafCache *lc)
{
    PyMem_RawFree(lc->seen);
    PyMem_RawFree(lc->in_bits);
    lc->seen = NULL;
    lc->in_bits = NULL;
}

static int mj_verify_ins_kills_slot_leaf(const MJVerifyLeafCache *lc,
                                         const _PyJitIR *ir,
                                         const _PyJitIns *ins, int is_temp);
static int mj_verify_leaf_cache_ensure(const MJMethod *m,
                                       MJVerifyLeafCache *lc);

static int
mj_verify_slot_addr_slots(const _PyJitIR *ir, uint32_t k, uint64_t out[2])
{
    out[0] = 0;
    out[1] = 0;
    for (uint32_t u = k + 1; u < ir->nins; u++) {
        const _PyJitIns *ui = &ir->ins[u];
        const _PyJitRef *ua = _PyJitIR_Operands(ir, ui);
        int uses_k = 0;
        for (uint8_t ai = 0; ai < ui->nargs; ai++) {
            if (ua[ai] == (_PyJitRef)k) {
                uses_k = 1;
                break;
            }
        }
        if (!uses_k) {
            continue;
        }
        if (ui->op == _PyJIT_OP_obj_AddressAt && ui->nargs == 2 &&
            ua[0] == (_PyJitRef)k && ua[1] < u &&
            ir->ins[ua[1]].op == _PyJIT_OP_core_Const &&
            ir->ins[ua[1]].imm >= 0 &&
            (ir->ins[ua[1]].imm % (int64_t)sizeof(PyValue)) == 0)
        {
            int64_t sl = ir->ins[ua[1]].imm / (int64_t)sizeof(PyValue);
            if (sl >= 0 && sl < 128) {
                mj_leaf_bit_set(out, (int)sl);
                continue;
            }
        }
        return 0;
    }
    return 1;
}

static int
mj_verify_slot_unchanged_between(const MJMethod *m, MJVerifyLeafCache *lc,
                                 const _PyJitIR *ir,
                                 uint32_t from, uint32_t to, int sl)
{
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : INT_MAX;
    int is_temp = (sl >= nfixed);
    for (uint32_t j = from + 1; j < to; j++) {
        const _PyJitIns *ji = &ir->ins[j];
        int wr_sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ji, &wr_sl)) {
            if (wr_sl == sl || wr_sl < 0) {
                return 0;
            }
            continue;
        }
        if (ji->op == _PyJIT_OP_frame_SlotAddr) {
            uint64_t smask[2];
            if (!mj_verify_slot_addr_slots(ir, j, smask) ||
                sl < 0 || sl >= 128 || mj_leaf_bit_get(smask, sl))
            {
                return 0;
            }
            continue;
        }
        if (ji->op == _PyJIT_OP_obj_AddressAt &&
            ji->field == _PyJIT_FIELD_Frame_slots &&
            (ji->imm == (int64_t)sl || ji->imm < 0))
        {
            return 0;
        }
        if (_PyJitOp_IsRawMem(ji->op) && _PyJitOp_IsStore(ji->op) &&
            mj_ins_may_write_frame_slots(ir, ji) &&
            lc != NULL && lc->built == 0)
        {
            (void)mj_verify_leaf_cache_ensure(m, lc);
        }
        if (ji->op == _PyJIT_OP_own_Close && ji->nargs >= 1) {
            _PyJitRef cv = _PyJitIR_Operands(ir, ji)[0];
            int csl = -1;
            if (cv < j &&
                mj_is_cur_frame_slot_load(ir, &ir->ins[cv], &csl) &&
                csl == sl)
            {
                return 0;
            }
        }
        if (mj_verify_ins_kills_slot_leaf(lc, ir, ji, is_temp)) {
            return 0;
        }
    }
    return 1;
}

static void mj_verify_collect_ext_entries(const MJMethod *m,
                                          uint8_t *is_ext_entry);

static int
mj_verify_op_result_is_leaf(uint16_t op)
{
    const _PyJitOpInfo *sinfo = &_PyJit_Ops[op];
    for (int ei = 0; ei < sinfo->nensures; ei++) {
        if (sinfo->ensures[ei].subject != _PyJIT_FACT_RESULT) {
            continue;
        }
        uint8_t ef = sinfo->ensures[ei].fact;
        const void *etp = (ef == _PyJIT_FACT_EXACT)
            ? sinfo->ensures[ei].type
            : _PyJit_Facts[ef].type;
        if ((_PyJit_Facts[ef].implies & _PyJIT_FACTS_UNCOUNTED) != 0 ||
            mj_type_is_safe_leaf(etp))
        {
            return 1;
        }
    }
    return 0;
}

/* Forward path-intersection worklist state for V63 slot/template leaf proofs. */
typedef struct {
    uint32_t          nb;
    uint8_t          *seen;
    MJVerifyLeafBits *in_bits;
    uint8_t          *in_q;
    uint32_t         *wq;
    uint32_t          wqh;
    uint32_t          wqt;
    uint32_t          qcount;
} MJVerifyLeafDF;

static void
mj_verify_leaf_meet(MJVerifyLeafDF *df, int32_t tgt, MJVerifyLeafBits edge_val)
{
    if (tgt < 0 || (uint32_t)tgt >= df->nb) {
        return;
    }
    uint32_t t = (uint32_t)tgt;
    int changed = 0;
    if (!df->seen[t]) {
        df->seen[t] = 1;
        df->in_bits[t] = edge_val;
        changed = 1;
    }
    else {
        MJVerifyLeafBits next = {
            .slot = {
                df->in_bits[t].slot[0] & edge_val.slot[0],
                df->in_bits[t].slot[1] & edge_val.slot[1],
            },
            .tpl = {
                df->in_bits[t].tpl[0] & edge_val.tpl[0],
                df->in_bits[t].tpl[1] & edge_val.tpl[1],
            },
        };
        if (next.slot[0] != df->in_bits[t].slot[0] ||
            next.slot[1] != df->in_bits[t].slot[1] ||
            next.tpl[0] != df->in_bits[t].tpl[0] ||
            next.tpl[1] != df->in_bits[t].tpl[1])
        {
            df->in_bits[t] = next;
            changed = 1;
        }
    }
    if (changed && !df->in_q[t]) {
        df->in_q[t] = 1;
        df->wq[df->wqt] = t;
        df->wqt = (df->wqt + 1u == df->nb) ? 0u : df->wqt + 1u;
        df->qcount++;
    }
}

/* Walk pointer arithmetic (obj.AddressAt, arith.Add/Sub with a single PTR
 * operand) from `p` to see if it derives from a trace.TplLoad.  Returns 1 and
 * writes `*out_tpl` (in [0, 128), or -1 if out of tracked range) when `p`
 * resolves to a TplLoad; returns 0 otherwise. */
static int
mj_verify_ptr_base_tpl(const _PyJitIR *ir, _PyJitRef p, int *out_tpl)
{
    for (int depth = 0; depth < 8 && p < ir->nins; depth++) {
        const _PyJitIns *pi = &ir->ins[p];
        if (pi->op == _PyJIT_OP_tpl_Load) {
            *out_tpl = (pi->imm >= 0 && pi->imm < 128) ? (int)pi->imm : -1;
            return 1;
        }
        if (pi->op == _PyJIT_OP_obj_AddressAt && pi->nargs >= 1) {
            p = _PyJitIR_Operands(ir, pi)[0];
            continue;
        }
        if ((pi->op == _PyJIT_OP_arith_Add || pi->op == _PyJIT_OP_arith_Sub) &&
            pi->nargs == 2)
        {
            const _PyJitRef *a = _PyJitIR_Operands(ir, pi);
            int p0 = (a[0] < p && ir->ins[a[0]].rep == _PyJIT_REP_PTR);
            int p1 = (a[1] < p && ir->ins[a[1]].rep == _PyJIT_REP_PTR);
            if (p0 && !p1) {
                p = a[0];
                continue;
            }
            if (p1 && !p0) {
                p = a[1];
                continue;
            }
        }
        break;
    }
    return 0;
}

/* Precompute which tpl_slots can transitively receive a pointer that aliases
 * Frame.slots (including multi-hop TplStore -> TplLoad -> AddressAt -> TplStore
 * chains such as LICM-hoisted BufferLeaseView.buf spilled into per-format store
 * blocks). */
static void
mj_verify_collect_tpl_frame_aliases(const MJMethod *m, uint64_t alias_mask[2])
{
    alias_mask[0] = 0;
    alias_mask[1] = 0;
    int changed = 1;
    while (changed) {
        changed = 0;
        for (uint32_t bi = 0; bi < m->cfg->nblocks; bi++) {
            const _PyJitIR *mir = m->cfg->blocks[bi].ir;
            if (mir == NULL) {
                continue;
            }
            for (uint32_t k = 0; k < mir->nins; k++) {
                const _PyJitIns *ti = &mir->ins[k];
                if (ti->op != _PyJIT_OP_tpl_Store ||
                    ti->imm < 0 || ti->imm >= 128)
                {
                    continue;
                }
                int dst = (int)ti->imm;
                if (mj_leaf_bit_get(alias_mask, dst)) {
                    continue;
                }
                int aliases = 0;
                if (ti->nargs < 1) {
                    aliases = 1;
                }
                else {
                    _PyJitRef v = _PyJitIR_Operands(mir, ti)[0];
                    int src_tpl = -1;
                    if (v < mir->nins &&
                        mj_verify_ptr_base_tpl(mir, v, &src_tpl))
                    {
                        if (src_tpl < 0 || mj_leaf_bit_get(alias_mask, src_tpl)) {
                            aliases = 1;
                        }
                    }
                    else if (v >= mir->nins ||
                             mir->ins[v].op == _PyJIT_OP_core_Frame ||
                             _PyJitIR_PtrMayAliasFrameSlots(mir, v))
                    {
                        aliases = 1;
                    }
                }
                if (aliases) {
                    mj_leaf_bit_set(alias_mask, dst);
                    changed = 1;
                }
            }
        }
    }
}

/* Refine mj_ins_may_write_frame_slots() by following a raw store's
 * base address through pointer arithmetic to a trace.TplLoad whose producers
 * are provably disjoint from Frame.slots (e.g. hoisted MemoryView.buf,
 * BufferLeaseView.buf, or freshly allocated tuple pointers). */
static int
mj_verify_raw_mem_may_write_frame_slots(const MJVerifyLeafCache *lc,
                                        const _PyJitIR *ir,
                                        const _PyJitIns *ins)
{
    if (!mj_ins_may_write_frame_slots(ir, ins)) {
        return 0;
    }
    if (lc == NULL || lc->built != 1 || ir == NULL || ins->nargs < 1) {
        return 1;
    }
    int src_tpl = -1;
    if (mj_verify_ptr_base_tpl(ir, _PyJitIR_Operands(ir, ins)[0], &src_tpl)) {
        return (src_tpl < 0) ? 1 : mj_leaf_bit_get(lc->tpl_alias_frame, src_tpl);
    }
    return 1;
}

static int
mj_verify_ins_kills_slot_leaf(const MJVerifyLeafCache *lc, const _PyJitIR *ir,
                              const _PyJitIns *ins, int is_temp)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op) &&
               mj_verify_raw_mem_may_write_frame_slots(lc, ir, ins);
    }
    if (!is_temp) {
        if (mj_ins_may_write_frame_slots(ir, ins)) {
            return 1;
        }
        return (_PyJit_Ops[op].effects &
                (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases)) != 0 &&
               !(op == _PyJIT_OP_own_Close &&
                 !_PyJitClose_MayInvokeDealloc(ins));
    }
    /* Temp slots (>= nfixed) are invisible to Python f_locals / __del__; only
     * direct Frame.slots writes or ops that explicitly write Frame.slots can
     * mutate them. */
    if (_PyJitOp_IsFieldOp(op)) {
        if (op != _PyJIT_OP_frame_WriteSlot) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins && _PyJit_Ops[ir->ins[base].op].new_frame != 0) {
                return 0;
            }
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->binds_args || info->dead_frame) {
        return 1;
    }
    return (info->effects & _PyJIT_EFFECT_writes) != 0 &&
           _PyJitOp_WritesField(op, _PyJIT_FIELD_Frame_slots);
}

static int
mj_verify_ins_is_direct_leaf(const _PyJitIR *ir, uint32_t j)
{
    const _PyJitIns *ins = &ir->ins[j];
    if (ins->own == _PyJIT_OWN_UNCOUNTED ||
        ins->op == _PyJIT_OP_core_Const ||
        ins->op == _PyJIT_OP_val_None ||
        (ins->op == _PyJIT_OP_thread_Load &&
         ins->field == _PyJIT_FIELD_Interp_common_consts) ||
        mj_verify_op_result_is_leaf(ins->op))
    {
        return 1;
    }
    if (ins->op == _PyJIT_OP_val_FromObject && ins->nargs == 1) {
        _PyJitRef pobj = _PyJitIR_Operands(ir, ins)[0];
        for (uint32_t i = 0; i < j; i++) {
            const _PyJitIns *ii = &ir->ins[i];
            if (ii->op != _PyJIT_OP_obj_InitField ||
                ii->field != _PyJIT_FIELD_Object_type || ii->nargs != 2)
            {
                continue;
            }
            const _PyJitRef *ia = _PyJitIR_Operands(ir, ii);
            if (ia[0] == pobj && ia[1] < i &&
                ir->ins[ia[1]].op == _PyJIT_OP_core_Const &&
                mj_type_is_safe_leaf(
                    (const void *)(uintptr_t)ir->ins[ia[1]].imm))
            {
                return 1;
            }
        }
    }
    return 0;
}

static void
mj_verify_propagate_term_leaf_bits(const MJMethod *m,
                                   const MJVerifyLeafCache *lc,
                                   const MJBlock *b, MJVerifyLeafBits cur,
                                   MJVerifyLeafDF *df)
{
    MJTermEffects te;
    mj_term_effects(m, jit_block_id((int32_t)b->id), &te);
    MJVerifyLeafBits base_cur = cur;
    if (b->term == MJ_TERM_CASES) {
        uint16_t cop = b->u.cases.call_op;
        _PyJitIns dummy = {.op = cop};
        if (mj_verify_ins_kills_slot_leaf(lc, NULL, &dummy, 1)) {
            base_cur.slot[0] = 0;
            base_cur.slot[1] = 0;
        }
        else if (mj_verify_ins_kills_slot_leaf(lc, NULL, &dummy, 0)) {
            base_cur.slot[0] &= ~lc->fixed_mask[0];
            base_cur.slot[1] &= ~lc->fixed_mask[1];
        }
    }
    else if (te.writes_all_slots) {
        base_cur.slot[0] = 0;
        base_cur.slot[1] = 0;
    }
    else if (te.writes_local_slots || b->term == MJ_TERM_EXIT_DISPATCH) {
        base_cur.slot[0] &= ~lc->fixed_mask[0];
        base_cur.slot[1] &= ~lc->fixed_mask[1];
    }

    int payload_leaf = (b->term == MJ_TERM_CASES)
        ? mj_verify_op_result_is_leaf(b->u.cases.call_op) : 0;
    int nsucc = mj_term_nsucc(m, jit_block_id((int32_t)b->id));
    for (int si = 0; si < nsucc; si++) {
        MJVerifyLeafBits ecur = base_cur;
        int16_t def_slots[2];
        int ndefs = _PyMethodEffects_TermEdgeTplDefSlots(m, jit_block_id((int32_t)b->id), si, def_slots);
        for (int di = 0; di < ndefs; di++) {
            if (b->term == MJ_TERM_CASES && si == 0 && di == 0 && payload_leaf &&
                def_slots[di] == b->u.cases.payload_slot[0])
            {
                mj_leaf_bit_set(ecur.tpl, def_slots[di]);
            }
            else {
                mj_leaf_bit_clear(ecur.tpl, def_slots[di]);
            }
        }
        mj_verify_leaf_meet(df, b->succ[si], ecur);
    }

    int32_t aux[MJ_AUX_COUNT];
    (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), aux);
    MJVerifyLeafBits call_cur = cur;
    call_cur.slot[0] &= ~lc->fixed_mask[0];
    call_cur.slot[1] &= ~lc->fixed_mask[1];
    mj_verify_leaf_meet(df, aux[MJ_AUX_FAST_T2], cur);
    if (aux[MJ_AUX_RET1] >= 0) {
        MJVerifyLeafBits r1 = call_cur;
        mj_leaf_bit_clear(r1.tpl, b->u.dispatch.ret_tpl0);
        mj_verify_leaf_meet(df, aux[MJ_AUX_RET1], r1);
    }
    if (aux[MJ_AUX_RET2] >= 0 || aux[MJ_AUX_TAIL_T2] >= 0) {
        MJVerifyLeafBits r2 = call_cur;
        mj_leaf_bit_clear(r2.tpl, b->u.dispatch.ret_tpl0);
        mj_leaf_bit_clear(r2.tpl, b->u.dispatch.ret_tpl1);
        mj_verify_leaf_meet(df, aux[MJ_AUX_RET2], r2);
        mj_verify_leaf_meet(df, aux[MJ_AUX_TAIL_T2], r2);
    }
    mj_verify_leaf_meet(df, aux[MJ_AUX_LEAF_FB], cur);
    mj_verify_leaf_meet(df, aux[MJ_AUX_DIVERT], cur);
}

typedef struct {
    uint16_t ref;
    int16_t  home; /* >=0: Frame.slots[home], <0: tpl_slot[-(home+1)] */
    uint16_t gen;
} MJVerifyLiveLoad;

static void
mj_verify_apply_guard_leaf(const _PyJitIR *ir, uint32_t j,
                           const MJVerifyLiveLoad *loads, int nloads,
                           const uint16_t slot_gen[128],
                           const uint16_t tpl_gen[128],
                           uint8_t *ref_leaf, MJVerifyLeafBits *cur)
{
    for (int li = 0; li < nloads; li++) {
        int16_t home = loads[li].home;
        uint16_t cur_g = (home >= 0) ? slot_gen[home] : tpl_gen[-(home + 1)];
        if (loads[li].gen != cur_g) {
            continue;
        }
        _PyJitRef ld = (_PyJitRef)loads[li].ref;
        if (!mj_verify_guard_proves_leaf(ir, j, ld)) {
            continue;
        }
        ref_leaf[ld] = 1;
        if (home >= 0) {
            mj_leaf_bit_set(cur->slot, home);
        }
        else {
            mj_leaf_bit_set(cur->tpl, -(home + 1));
        }
    }
}

static int
mj_verify_sim_block_leaf_bits(const MJMethod *m, const MJVerifyLeafCache *lc,
                              const MJBlock *b, uint32_t stop_k,
                              MJVerifyLeafBits in_cur, MJVerifyLeafDF *df,
                              MJVerifyLeafBits *out_cur)
{
    const _PyJitIR *ir = b->ir;
    MJVerifyLeafBits cur = in_cur;
    uint32_t limit = (ir != NULL) ? (stop_k < ir->nins ? stop_k : ir->nins) : 0;
    uint8_t leaf_stack[512];
    uint8_t *ref_leaf = (limit <= 512)
        ? leaf_stack : PyMem_RawMalloc((size_t)limit);
    if (limit > 0 && ref_leaf == NULL) {
        return -1;
    }
    uint16_t slot_gen[128];
    uint16_t tpl_gen[128];
    memset(slot_gen, 0, sizeof(slot_gen));
    memset(tpl_gen, 0, sizeof(tpl_gen));
    MJVerifyLiveLoad loads[64];
    int nloads = 0;

    for (uint32_t j = 0; j < limit; j++) {
        const _PyJitIns *ins = &ir->ins[j];
        if (df != NULL && ins->snap != _PyJIT_NO_SNAP) {
            mj_verify_leaf_meet(df, b->guard_targets[ins->snap], cur);
        }
        ref_leaf[j] = 0;
        int ksl = -1;
        if (mj_is_cur_frame_slot_load(ir, ins, &ksl)) {
            ref_leaf[j] = (uint8_t)mj_leaf_bit_get(cur.slot, ksl);
            if (ksl >= 0 && ksl < 128 && nloads < 64) {
                loads[nloads++] = (MJVerifyLiveLoad){
                    (uint16_t)j, (int16_t)ksl, slot_gen[ksl]
                };
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_tpl_Load) {
            int tsl = (int)ins->imm;
            ref_leaf[j] = (uint8_t)mj_leaf_bit_get(cur.tpl, tsl);
            if (tsl >= 0 && tsl < 128 && nloads < 64) {
                loads[nloads++] = (MJVerifyLiveLoad){
                    (uint16_t)j, (int16_t)(-(tsl + 1)), tpl_gen[tsl]
                };
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            _PyJitRef a0 = _PyJitIR_Operands(ir, ins)[0];
            if (a0 < j) {
                ref_leaf[j] = ref_leaf[a0];
            }
            continue;
        }
        if (mj_is_cur_frame_slot_store(ir, ins, &ksl)) {
            if (ksl >= 0 && ksl < 128) {
                slot_gen[ksl]++;
                int ok = 0;
                if (ins->nargs >= 2) {
                    _PyJitRef val = _PyJitIR_Operands(ir, ins)[1];
                    _PyJitRef vr = mj_verify_strip_dup(ir, val);
                    if (val < j &&
                        (ref_leaf[val] || ref_leaf[vr] ||
                         mj_verify_ref_is_uncounted_or_leaf(ir, j, val) ||
                         (vr != val &&
                          mj_verify_ref_is_uncounted_or_leaf(ir, j, vr))))
                    {
                        ok = 1;
                    }
                    else if (val < j && nloads < 64) {
                        loads[nloads++] = (MJVerifyLiveLoad){
                            (uint16_t)vr, (int16_t)ksl, slot_gen[ksl]
                        };
                    }
                }
                if (ok) {
                    mj_leaf_bit_set(cur.slot, ksl);
                }
                else {
                    mj_leaf_bit_clear(cur.slot, ksl);
                }
            }
            else if (ksl < 0) {
                cur.slot[0] = cur.slot[1] = 0;
                for (int s = 0; s < 128; s++) slot_gen[s]++;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_tpl_Store) {
            int tsl = (int)ins->imm;
            if (tsl >= 0 && tsl < 128) {
                tpl_gen[tsl]++;
                int ok = 0;
                if (ins->nargs >= 1) {
                    _PyJitRef val = _PyJitIR_Operands(ir, ins)[0];
                    _PyJitRef vr = mj_verify_strip_dup(ir, val);
                    if (val < j &&
                        (ref_leaf[val] || ref_leaf[vr] ||
                         mj_verify_ref_is_uncounted_or_leaf(ir, j, val) ||
                         (vr != val &&
                          mj_verify_ref_is_uncounted_or_leaf(ir, j, vr))))
                    {
                        ok = 1;
                    }
                    else if (val < j && nloads < 64) {
                        loads[nloads++] = (MJVerifyLiveLoad){
                            (uint16_t)vr, (int16_t)(-(tsl + 1)), tpl_gen[tsl]
                        };
                    }
                }
                if (ok) {
                    mj_leaf_bit_set(cur.tpl, tsl);
                }
                else {
                    mj_leaf_bit_clear(cur.tpl, tsl);
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr) {
            uint64_t smask[2];
            if (mj_verify_slot_addr_slots(ir, j, smask)) {
                cur.slot[0] &= ~smask[0];
                cur.slot[1] &= ~smask[1];
                for (int s = 0; s < 128; s++) {
                    if (mj_leaf_bit_get(smask, s)) {
                        slot_gen[s]++;
                    }
                }
            }
            else {
                cur.slot[0] = cur.slot[1] = 0;
                for (int s = 0; s < 128; s++) slot_gen[s]++;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots)
        {
            if (ins->imm >= 0 && ins->imm < 128) {
                mj_leaf_bit_clear(cur.slot, (int)ins->imm);
                slot_gen[ins->imm]++;
            }
            else {
                cur.slot[0] = cur.slot[1] = 0;
                for (int s = 0; s < 128; s++) slot_gen[s]++;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_core_Guard) {
            mj_verify_apply_guard_leaf(ir, j, loads, nloads,
                                       slot_gen, tpl_gen, ref_leaf, &cur);
            continue;
        }
        if (mj_verify_ins_is_direct_leaf(ir, j)) {
            ref_leaf[j] = 1;
        }
        if (mj_verify_ins_kills_slot_leaf(lc, ir, ins, 1)) {
            cur.slot[0] = cur.slot[1] = 0;
            for (int s = 0; s < 128; s++) slot_gen[s]++;
        }
        else if (mj_verify_ins_kills_slot_leaf(lc, ir, ins, 0)) {
            cur.slot[0] &= ~lc->fixed_mask[0];
            cur.slot[1] &= ~lc->fixed_mask[1];
            for (int s = 0; s < 128; s++) {
                if (mj_leaf_bit_get(lc->fixed_mask, s)) {
                    slot_gen[s]++;
                }
            }
        }
    }

    if (ref_leaf != leaf_stack) {
        PyMem_RawFree(ref_leaf);
    }
    if (df != NULL) {
        mj_verify_propagate_term_leaf_bits(m, lc, b, cur, df);
    }
    if (out_cur != NULL) {
        *out_cur = cur;
    }
    return 0;
}

/* Lazily build the CFG path-intersection leaf-evidence cache once per method
 * verification pass across all 128 frame slots and 128 template slots. */
static int
mj_verify_leaf_cache_ensure(const MJMethod *m, MJVerifyLeafCache *lc)
{
    if (lc->built != 0) {
        return lc->built;
    }
    uint32_t nb = m->cfg->nblocks;
    lc->nb = nb;
    int nfixed = (m->code != NULL) ? _PyCode_IRFixed(m->code) : 128;
    if (nfixed < 0) nfixed = 0;
    if (nfixed > 128) nfixed = 128;
    lc->fixed_mask[0] = (nfixed >= 64) ? ~UINT64_C(0)
                      : (nfixed > 0 ? ((UINT64_C(1) << nfixed) - 1u) : 0);
    lc->fixed_mask[1] = (nfixed >= 128) ? ~UINT64_C(0)
                      : (nfixed > 64 ? ((UINT64_C(1) << (nfixed - 64)) - 1u) : 0);
    mj_verify_collect_tpl_frame_aliases(m, lc->tpl_alias_frame);

    lc->seen = PyMem_RawCalloc(nb, 1);
    lc->in_bits = PyMem_RawCalloc(nb, sizeof(MJVerifyLeafBits));
    uint8_t *is_ext = PyMem_RawCalloc(nb, 1);
    uint8_t *in_q = PyMem_RawCalloc(nb, 1);
    uint32_t *wq = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (lc->seen == NULL || lc->in_bits == NULL || is_ext == NULL ||
        in_q == NULL || wq == NULL)
    {
        mj_verify_leaf_cache_free(lc);
        PyMem_RawFree(is_ext);
        PyMem_RawFree(in_q);
        PyMem_RawFree(wq);
        lc->built = -1;
        return -1;
    }
    /* Mark built=1 before running the worklist so raw-mem alias queries can
     * read lc->tpl_alias_frame immediately. */
    lc->built = 1;
    mj_verify_collect_ext_entries(m, is_ext);
    int32_t w0_entry = (m->nwords > 0 && m->winfo[0].lowered &&
                        m->winfo[0].entry_block >= 0)
        ? m->winfo[0].entry_block : -1;

    MJVerifyLeafDF df = {
        .nb = nb, .seen = lc->seen, .in_bits = lc->in_bits,
        .in_q = in_q, .wq = wq, .wqh = 0, .wqt = 0, .qcount = 0,
    };
    MJVerifyLeafBits empty = {{0, 0}, {0, 0}};
    MJVerifyLeafBits w0_init = {
        .slot = { ~lc->fixed_mask[0], ~lc->fixed_mask[1] },
        .tpl = { 0, 0 },
    };
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (is_ext[bi]) {
            mj_verify_leaf_meet(&df, (int32_t)bi,
                                ((int32_t)bi == w0_entry) ? w0_init : empty);
        }
    }
    while (df.qcount > 0) {
        uint32_t bi = df.wq[df.wqh];
        df.wqh = (df.wqh + 1u == nb) ? 0u : df.wqh + 1u;
        df.qcount--;
        df.in_q[bi] = 0;

        const MJBlock *mb = &m->cfg->blocks[bi];
        uint32_t nins = (mb->ir != NULL) ? mb->ir->nins : 0;
        if (mj_verify_sim_block_leaf_bits(
                m, lc, mb, nins, lc->in_bits[bi], &df, NULL) < 0)
        {
            mj_verify_leaf_cache_free(lc);
            PyMem_RawFree(is_ext);
            PyMem_RawFree(in_q);
            PyMem_RawFree(wq);
            lc->built = -1;
            return -1;
        }
    }

    PyMem_RawFree(is_ext);
    PyMem_RawFree(in_q);
    PyMem_RawFree(wq);
    return 1;
}

static int
mj_verify_slot_leaf_at(const MJMethod *m, MJVerifyLeafCache *lc,
                       const MJBlock *target_b, uint32_t target_k,
                       int is_tpl, int target_slot)
{
    if (target_slot < 0 || target_slot >= 128 || target_b == NULL ||
        target_b->id >= m->cfg->nblocks || lc == NULL)
    {
        return 0;
    }
    if (mj_verify_leaf_cache_ensure(m, lc) < 0) {
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return 1;
    }
    if (!lc->seen[target_b->id]) {
        return 0;
    }
    MJVerifyLeafBits cur;
    if (mj_verify_sim_block_leaf_bits(
            m, lc, target_b, target_k, lc->in_bits[target_b->id], NULL, &cur) < 0)
    {
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return 1;
    }
    return is_tpl ? mj_leaf_bit_get(cur.tpl, target_slot)
                  : mj_leaf_bit_get(cur.slot, target_slot);
}

/* Return 1 if `orig` is a borrowed AttrEntry.class_value load whose cache
 * entry stays live (no shape/type/Python mutation or deallocating release)
 * through instruction k. */
static int
mj_verify_attr_borrowed_live(const _PyJitIR *ir, _PyJitRef orig, uint32_t k)
{
    int is_attr_borrowed = 0;
    if (ir->ins[orig].op == _PyJIT_OP_cache_Load &&
        ir->ins[orig].field == _PyJIT_FIELD_AttrEntry_class_value)
    {
        is_attr_borrowed = 1;
    }
    else if (ir->ins[orig].op == _PyJIT_OP_mem_Load64 &&
             ir->ins[orig].nargs == 1 && ir->ins[orig].imm == 0)
    {
        _PyJitRef ap = _PyJitIR_Operands(ir, &ir->ins[orig])[0];
        if (ap < orig &&
            ir->ins[ap].op == _PyJIT_OP_cache_Load &&
            ir->ins[ap].field == _PyJIT_FIELD_AttrEntry_class_value)
        {
            is_attr_borrowed = 1;
        }
    }
    if (!is_attr_borrowed) {
        return 0;
    }
    for (uint32_t j = orig + 1; j < k; j++) {
        const _PyJitIns *ji = &ir->ins[j];
        if (ji->op == _PyJIT_OP_own_Close &&
            !_PyJitClose_MayInvokeDealloc(ji))
        {
            continue;
        }
        if ((_PyMethodOpt_InsHeapEffects(ji) &
             (MJ_HEAP_SHAPES | MJ_HEAP_PYTHON)) != 0 ||
            (_PyJit_Ops[ji->op].effects &
             (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases)) != 0)
        {
            return 0;
        }
    }
    return 1;
}

/* Return 1 if `src_sl` loaded at `vref` was written earlier in the same block
 * from own.Dup(AttrEntry.class_value) with no intervening write to `src_sl`,
 * close of the stored value, or attr-invalidating op through `close_k`. */
static int
mj_verify_slot_attr_borrowed(const _PyJitIR *ir, uint32_t vref,
                             int src_sl, uint32_t close_k)
{
    uint32_t store_j = UINT32_MAX;
    for (uint32_t j = vref; j-- > 0; ) {
        const _PyJitIns *ji = &ir->ins[j];
        int wsl = -1;
        if (mj_is_cur_frame_slot_store(ir, ji, &wsl)) {
            if (wsl != src_sl) {
                continue;
            }
            store_j = j;
            break;
        }
        if (ji->op == _PyJIT_OP_own_Close && !_PyJitClose_MayInvokeDealloc(ji)) {
            continue;
        }
        if (mj_is_frame_slot_addr_for(ji, src_sl) ||
            mj_ins_may_write_frame_slots(ir, ji))
        {
            return 0;
        }
    }
    if (store_j == UINT32_MAX) {
        return 0;
    }
    const _PyJitIns *st = &ir->ins[store_j];
    if (st->nargs < 2) {
        return 0;
    }
    _PyJitRef sval = _PyJitIR_Operands(ir, st)[1];
    if (sval >= store_j || ir->ins[sval].op != _PyJIT_OP_own_Dup ||
        ir->ins[sval].nargs != 1)
    {
        return 0;
    }
    for (uint32_t j = store_j + 1; j < vref; j++) {
        const _PyJitIns *ji = &ir->ins[j];
        if (ji->op == _PyJIT_OP_own_Close && ji->nargs >= 1) {
            _PyJitRef cv = _PyJitIR_Operands(ir, ji)[0];
            int csl = -1;
            if (cv == sval ||
                (cv > store_j && cv < j &&
                 mj_is_cur_frame_slot_load(ir, &ir->ins[cv], &csl) &&
                 csl == src_sl))
            {
                return 0;
            }
        }
    }
    _PyJitRef orig = _PyJitIR_Operands(ir, &ir->ins[sval])[0];
    return orig < sval && mj_verify_attr_borrowed_live(ir, orig, close_k);
}

/* Rule V63: non-circular proof that own.Close(vref, SAFE_DEALLOC) cannot
 * invoke a reentrant or deallocating tp_dealloc at instruction k. */
static int
mj_verify_safe_dealloc_operand(const MJMethod *m, MJVerifyLeafCache *lc,
                               const MJBlock *b, uint32_t k, _PyJitRef vref)
{
    const _PyJitIR *ir = b->ir;
    if (mj_verify_ref_is_uncounted_or_leaf(ir, k, vref)) {
        return 1;
    }
    /* Another live own.Dup of the same value (including through a Dup chain)
     * with no intervening close/releasing/python op guarantees refcnt >= 2. */
    _PyJitRef vroot = mj_verify_strip_dup(ir, vref);
    int dup_live = 0;
    for (uint32_t j = vref + 1; j < k; j++) {
        const _PyJitIns *ji = &ir->ins[j];
        if (ji->op == _PyJIT_OP_own_Dup && ji->nargs == 1 &&
            mj_verify_strip_dup(ir, _PyJitIR_Operands(ir, ji)[0]) == vroot)
        {
            dup_live = 1;
            continue;
        }
        if (ji->op == _PyJIT_OP_own_Close ||
            (_PyJit_Ops[ji->op].effects &
             (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases)) != 0)
        {
            dup_live = 0;
        }
    }
    if (dup_live) {
        return 1;
    }
    const _PyJitIns *src_ins = &ir->ins[vref];
    int src_sl = -1;
    if (src_ins->op == _PyJIT_OP_own_Dup && src_ins->nargs == 1) {
        _PyJitRef orig = _PyJitIR_Operands(ir, src_ins)[0];
        if (orig >= vref) {
            return 0;
        }
        if (mj_verify_ref_is_uncounted_or_leaf(ir, k, orig) ||
            (vroot != orig && mj_verify_ref_is_uncounted_or_leaf(ir, k, vroot)))
        {
            return 1;
        }
        int orig_sl = -1;
        if (mj_is_cur_frame_slot_load(ir, &ir->ins[vroot], &orig_sl)) {
            if (orig_sl >= 0 && orig_sl < 64 &&
                ((b->always_uncounted_slots | b->always_int_slots |
                  b->always_float_slots) & (UINT64_C(1) << orig_sl)) != 0)
            {
                return 1;
            }
            if (mj_verify_slot_unchanged_between(m, lc, ir, vroot, k, orig_sl)) {
                return 1;
            }
            if (mj_verify_slot_leaf_at(m, lc, b, vroot, 0, orig_sl)) {
                return 1;
            }
        }
        /* Check if a distinct alias of the same value was stored into a frame
         * slot that remains unchanged until k (surviving slot owner). */
        for (uint32_t st_k = vroot + 1; st_k < k; st_k++) {
            int dst_sl = -1;
            if (mj_is_cur_frame_slot_store(ir, &ir->ins[st_k], &dst_sl) &&
                ir->ins[st_k].nargs >= 2)
            {
                _PyJitRef sval = _PyJitIR_Operands(ir, &ir->ins[st_k])[1];
                if (sval != vref &&
                    mj_verify_strip_dup(ir, sval) == vroot &&
                    mj_verify_slot_unchanged_between(m, lc, ir, st_k, k, dst_sl))
                {
                    return 1;
                }
            }
        }
        if (mj_verify_attr_borrowed_live(ir, orig, k)) {
            return 1;
        }
        if (ir->ins[orig].op == _PyJIT_OP_tpl_Load &&
            mj_verify_slot_leaf_at(m, lc, b, orig, 1, (int)ir->ins[orig].imm))
        {
            return 1;
        }
        return 0;
    }
    if (mj_is_cur_frame_slot_load(ir, src_ins, &src_sl)) {
        if (src_sl >= 0 && src_sl < 64 &&
            ((b->always_uncounted_slots | b->always_int_slots |
              b->always_float_slots) & (UINT64_C(1) << src_sl)) != 0)
        {
            return 1;
        }
        if (mj_verify_slot_attr_borrowed(ir, vref, src_sl, k)) {
            return 1;
        }
        return mj_verify_slot_leaf_at(m, lc, b, vref, 0, src_sl);
    }
    if (src_ins->op == _PyJIT_OP_tpl_Load) {
        return mj_verify_slot_leaf_at(m, lc, b, vref, 1, (int)src_ins->imm);
    }
    return 0;
}

static void
mj_verify_block_ir(const MJMethod *m, MJVerifyLeafCache *lc,
                   const MJBlock *b, MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    uint32_t nb = m->cfg->nblocks;
    const _PyJitIR *ir = b->ir;

    /* Core block-local SSA structure, op validity, rep & operand def-before-use
     * (also enforces Rule 47 / V47 no own.Close of borrowed values and rejects
     * method-forbidden ops such as stray trace.Phi). */
    char vmsg[256] = "";
    if (_PyJitIR_VerifyBlockStruct(ir, _PyJIT_VERIFY_METHOD,
                                   vmsg, sizeof(vmsg)) < 0) {
        mj_verify_fail(m->code, stage, detail, "B%u: %s", bi, vmsg);
    }

    /* Method-JIT-specific guard snapshot, tpl-slot, load, and ownership checks. */
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);

        /* Rule V61: Canonical guard/snapshot bounds — every snap index must
         * lie in [0, b->nguards) with a valid target block, and every
         * _PyJIT_ASPECT_NEEDS_SNAP op must carry a valid snapshot. */
        if (_PyJitOp_NeedsSnap(ins->op)) {
            MJ_VERIFY_CHECK(ins->snap != _PyJIT_NO_SNAP,
                            "B%u %%%u (V61): %s requires a guard snapshot",
                            bi, k, _PyJit_Ops[ins->op].name);
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            MJ_VERIFY_CHECK(ins->snap < b->nguards && ins->snap < ir->nsnaps,
                            "B%u %%%u (V61): snap=%u out of bounds (nguards=%u, nsnaps=%u)",
                            bi, k, (unsigned)ins->snap,
                            (unsigned)b->nguards, ir->nsnaps);
            int32_t gt = b->guard_targets[ins->snap];
            MJ_VERIFY_CHECK((gt >= 0 && (uint32_t)gt < nb) ||
                            (mj_raw_is_exit(gt) &&
                             mj_raw_to_exit(gt).v < m->cfg->exits.n),
                            "B%u %%%u (V61): guard_targets[%u]=%d out of range [0,%u)",
                            bi, k, (unsigned)ins->snap, gt, nb);
        }

        /* Rule 40a: Template spill slot bounds */
        if (_PyJitOp_IsTplSlot(ins->op)) {
            MJ_VERIFY_CHECK(ins->imm >= 0 &&
                            (uint32_t)ins->imm < m->plan.max_tpl_slots &&
                            m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL,
                            "B%u %%%u: %s slot=%lld out of range [0,%u) (max %u)",
                            bi, k, _PyJit_Ops[ins->op].name,
                            (long long)ins->imm, m->plan.max_tpl_slots,
                            (unsigned)MJ_EBB_MAX_TPL);
        }

        /* Load op concrete result rep and valid base operand */
        if (_PyJitOp_IsLoad(ins->op)) {
            MJ_VERIFY_CHECK(ins->rep != _PyJIT_REP_NONE && ins->rep != _PyJIT_REP_ANY,
                            "B%u %%%u: load %s has invalid rep %u",
                            bi, k, _PyJit_Ops[ins->op].name, (unsigned)ins->rep);
            if (ins->nargs > 0) {
                MJ_VERIFY_CHECK(args[0] < k,
                                "B%u %%%u: load %s base %%%u not defined before use",
                                bi, k, _PyJit_Ops[ins->op].name, (unsigned)args[0]);
            }
        }

        /* Ownership tag and RC op invariants */
        MJ_VERIFY_CHECK(ins->own <= _PyJIT_OWN_UNCOUNTED,
                        "B%u %%%u: invalid ownership tag %u",
                        bi, k, (unsigned)ins->own);
        /* Rule 46 (V46): keeper liveness — must refer to an earlier live WORD
         * or PTR instruction (rejects erased trace.Const I64 0 placeholders). */
        if (ins->keeper != _PyJIT_NO_REF) {
            MJ_VERIFY_CHECK(ins->keeper < k &&
                            (ir->ins[ins->keeper].rep == _PyJIT_REP_WORD ||
                             ir->ins[ins->keeper].rep == _PyJIT_REP_PTR),
                            "B%u %%%u: invalid or erased keeper %%%u (op=%s, rep=%u)",
                            bi, k, (unsigned)ins->keeper,
                            ins->keeper < k ? _PyJit_Ops[ir->ins[ins->keeper].op].name : "?",
                            ins->keeper < k ? (unsigned)ir->ins[ins->keeper].rep : 0u);
        }
        if (_PyJitOp_IsRc(ins->op)) {
            MJ_VERIFY_CHECK(ins->nargs == 1 && args[0] < k &&
                            ir->ins[args[0]].rep == _PyJIT_REP_WORD,
                            "B%u %%%u: RC op %s operand %%%u invalid or non-WORD",
                            bi, k, _PyJit_Ops[ins->op].name,
                            ins->nargs > 0 ? (unsigned)args[0] : (unsigned)_PyJIT_NO_REF);
            if (ins->op == _PyJIT_OP_own_Dup) {
                MJ_VERIFY_CHECK(ins->rep == _PyJIT_REP_WORD,
                                "B%u %%%u: own.Dup has non-WORD rep %u",
                                bi, k, (unsigned)ins->rep);
            }
            else if (ins->op == _PyJIT_OP_own_Close) {
                MJ_VERIFY_CHECK(ins->rep == _PyJIT_REP_NONE,
                                "B%u %%%u: own.Close has non-NONE rep %u",
                                bi, k, (unsigned)ins->rep);
                int64_t cimm = ins->imm;
                int64_t ctype = _PyJitClose_TypeHint(cimm);
                int64_t valid_mask = (int64_t)_PyJIT_CLOSE_NODRAIN |
                                     ((int64_t)_PyJIT_CLOSE_TYPE_MASK << _PyJIT_CLOSE_TYPE_SHIFT) |
                                     (int64_t)_PyJIT_CLOSE_SAFE_DEALLOC;
                MJ_VERIFY_CHECK(cimm >= 0 && (cimm & ~valid_mask) == 0 &&
                                ctype <= _PyJIT_CLOSE_TYPE_UNICODE,
                                "B%u %%%u: own.Close has invalid imm %lld",
                                bi, k, (long long)cimm);
                /* Rule V58 & V63: _PyJIT_CLOSE_SAFE_DEALLOC must always imply
                 * _PyJIT_CLOSE_NODRAIN and an independently reconstructible
                 * non-deallocating operand proof.  Any own.Close without
                 * SAFE_DEALLOC (including plain NODRAIN) must be classified
                 * as a frame-slot and heap effect barrier. */
                if ((cimm & _PyJIT_CLOSE_SAFE_DEALLOC) != 0) {
                    MJ_VERIFY_CHECK((cimm & _PyJIT_CLOSE_NODRAIN) != 0,
                                    "B%u %%%u (V58): own.Close SAFE_DEALLOC without NODRAIN (imm=%lld)",
                                    bi, k, (long long)cimm);
                    const _PyJitIns *src_ins = &ir->ins[args[0]];
                    MJ_VERIFY_CHECK(
                        mj_verify_safe_dealloc_operand(m, lc, b, k, args[0]),
                        "B%u %%%u (V63): SAFE_DEALLOC own.Close operand %%%u (%s) lacks leaf/uncounted/refcnt proof",
                        bi, k, (unsigned)args[0], _PyJit_Ops[src_ins->op].name);
                }
                else {
                    MJ_VERIFY_CHECK(_PyJitClose_MayInvokeDealloc(ins) &&
                                    mj_ins_may_write_frame_slots(ir, ins) != 0 &&
                                    _PyMethodOpt_InsHeapEffects(ins) == MJ_HEAP_ALL,
                                    "B%u %%%u (V58): unsafe own.Close (imm=%lld) bypassed frame/heap effect barrier",
                                    bi, k, (long long)cimm);
                }
                /* Rule 41: blocks terminating in MJ_TERM_EXIT_RAISE run with an
                 * active exception and must never contain a draining own.Close
                 * (missing _PyJIT_CLOSE_NODRAIN). */
                if (b->term == MJ_TERM_EXIT_RAISE) {
                    MJ_VERIFY_CHECK(mj_ins_close_is_nodrain(ins),
                                    "B%u %%%u: draining own.Close (imm=%lld) in EXIT_RAISE block",
                                    bi, k, (long long)cimm);
                }
            }
            else if (ins->op == _PyJIT_OP_own_DrainFence) {
                MJ_VERIFY_CHECK(ins->rep == _PyJIT_REP_NONE,
                                "B%u %%%u: own.DrainFence has non-NONE rep %u",
                                bi, k, (unsigned)ins->rep);
                MJ_VERIFY_CHECK((ins->imm & ~(int64_t)_PyJIT_DRAIN_FENCE_SWITCH) == 0,
                                "B%u %%%u: own.DrainFence has invalid flags %lld",
                                bi, k, (long long)ins->imm);
            }
        }
    }

    /* Rule 40b: Block-level fast-return tpl_slot bounds */
    if (b->has_fast_ret >= 1) {
        MJ_VERIFY_CHECK(b->fast_ret_slot0 >= 0 &&
                        (uint32_t)b->fast_ret_slot0 < m->plan.max_tpl_slots &&
                        m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL,
                        "B%u fast_ret_slot0=%d out of range [0,%u)",
                        bi, (int)b->fast_ret_slot0, m->plan.max_tpl_slots);
    }
    if (b->has_fast_ret >= 2) {
        MJ_VERIFY_CHECK(b->fast_ret_slot1 >= 0 &&
                        (uint32_t)b->fast_ret_slot1 < m->plan.max_tpl_slots &&
                        m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL,
                        "B%u fast_ret_slot1=%d out of range [0,%u)",
                        bi, (int)b->fast_ret_slot1, m->plan.max_tpl_slots);
    }

    /* Shared JitLocTable and per-instruction provenance invariants */
    if (m->loctab != NULL) {
        MJ_VERIFY_CHECK(ir->loctab == m->loctab,
                        "B%u ir->loctab mismatch with method loctab", bi);
        for (uint32_t k = 0; k < ir->nins; k++) {
            JitLocId lid = (ir->locs != NULL) ? ir->locs[k] : JIT_LOC_NONE;
            uint32_t loc_count = _PyJitLocTable_Count(m->loctab);
            MJ_VERIFY_CHECK(lid != JIT_LOC_NONE && lid < loc_count,
                            "B%u %%%u has invalid JitLocId=%u (n=%u)",
                            bi, k, (unsigned)lid, (unsigned)loc_count);
            const JitLocEntry *le = _PyJitLocTable_Get(m->loctab, lid);
            if (le != NULL && le->kind == (uint8_t)JIT_LOC_CLOSE_TAIL) {
                uint32_t rcw = mj_loc_root_cw(m->loctab, lid);
                MJ_VERIFY_CHECK(rcw < m->nwords,
                                "B%u %%%u CLOSE_TAIL root_cw=%u >= nwords=%u",
                                bi, k, rcw, m->nwords);
                MJ_VERIFY_CHECK(le->aux == JIT_LOC_NO_AUX || le->aux < m->nwords,
                                "B%u %%%u CLOSE_TAIL aux=%u >= nwords=%u",
                                bi, k, le->aux, m->nwords);
            }
        }
        if (b->fast_drain_after) {
            MJ_VERIFY_CHECK(mj_block_drain_word(m, jit_block_id((int32_t)b->id)) < m->nwords,
                            "B%u fast_drain_after missing valid term_loc drain word",
                            bi);
        }
    }
}

static int
mj_verify_term(const MJMethod *m, const MJBlock *b,
               MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    uint32_t nins = b->ir->nins;
    switch (b->term) {
        case MJ_TERM_JUMP:
            return 1;
        case MJ_TERM_BRANCH:
            MJ_VERIFY_CHECK(b->u.branch.cond < nins,
                            "B%u BRANCH cond=%%%u >= nins=%u",
                            bi, (unsigned)b->u.branch.cond, nins);
            MJ_VERIFY_CHECK(_PyJitRep_Accepts(_PyJIT_REP_BOOL,
                                              b->ir->ins[b->u.branch.cond].rep),
                            "B%u BRANCH cond=%%%u has non-bool rep %u",
                            bi, (unsigned)b->u.branch.cond,
                            (unsigned)b->ir->ins[b->u.branch.cond].rep);
            return 2;
        case MJ_TERM_CASES: {
            MJ_VERIFY_CHECK(b->u.cases.ncases >= 1 &&
                            b->u.cases.ncases <= MJ_MAX_CASES,
                            "B%u CASES ncases=%u invalid",
                            bi, (unsigned)b->u.cases.ncases);
            MJ_VERIFY_CHECK(b->u.cases.call_op < _PyJIT_OP_COUNT &&
                            _PyJit_Ops[b->u.cases.call_op].lowering == _PyJIT_LOWER_CALL,
                            "B%u CASES call_op=%u is not LOWER_CALL",
                            bi, (unsigned)b->u.cases.call_op);
            const _PyJitOpInfo *cinfo = &_PyJit_Ops[b->u.cases.call_op];
            MJ_VERIFY_CHECK(cinfo->outcomes != NULL,
                            "B%u CASES %s has no outcomes",
                            bi, cinfo->name);
            MJ_VERIFY_CHECK(b->u.cases.ncases == cinfo->ncases,
                            "B%u CASES %s ncases=%u != expected %u",
                            bi, cinfo->name, (unsigned)b->u.cases.ncases,
                            (unsigned)cinfo->ncases);
            MJ_VERIFY_CHECK(b->u.cases.call_nargs == cinfo->nargs &&
                            b->u.cases.call_nargs <= _PyJIT_MAX_ARGS + 1,
                            "B%u CASES %s call_nargs=%u != expected %u",
                            bi, cinfo->name, (unsigned)b->u.cases.call_nargs,
                            (unsigned)cinfo->nargs);
            MJ_VERIFY_CHECK(cinfo->csig.nargs ==
                            b->u.cases.call_nargs +
                            (cinfo->out == _PyTRACE_OUT_AREA ? 1 : 0),
                            "B%u CASES %s csig.nargs=%u incompatible with call_nargs=%u",
                            bi, cinfo->name, (unsigned)cinfo->csig.nargs,
                            (unsigned)b->u.cases.call_nargs);
            for (int i = 0; i < b->u.cases.call_nargs; i++) {
                MJ_VERIFY_CHECK(b->u.cases.call_args[i] < nins,
                                "B%u CASES call_args[%d]=%%%u >= nins=%u",
                                bi, i, (unsigned)b->u.cases.call_args[i], nins);
                uint8_t want = i < cinfo->nargs ? cinfo->args[i] : _PyJIT_REP_PTR;
                uint8_t have = b->ir->ins[b->u.cases.call_args[i]].rep;
                MJ_VERIFY_CHECK(_PyJitRep_Accepts(want, have),
                                "B%u CASES %s arg[%d]=%%%u has rep %u, not %u",
                                bi, cinfo->name, i,
                                (unsigned)b->u.cases.call_args[i],
                                (unsigned)have, (unsigned)want);
            }
            MJ_VERIFY_CHECK(b->u.cases.call_out_slot == _PyJIT_NO_REF ||
                            (b->u.cases.call_out_slot < nins &&
                             b->ir->ins[b->u.cases.call_out_slot].rep == _PyJIT_REP_PTR),
                            "B%u CASES call_out_slot=%%%u invalid or non-PTR",
                            bi, (unsigned)b->u.cases.call_out_slot);
            if (b->u.cases.call_out_slot != _PyJIT_NO_REF) {
                MJ_VERIFY_CHECK(
                    cinfo->out == _PyTRACE_OUT_SLOT &&
                    b->u.cases.call_nargs > 0 &&
                    b->u.cases.call_args[b->u.cases.call_nargs - 1] == b->u.cases.call_out_slot,
                    "B%u (V53): CASES %s call_out_slot=%%%u incompatible with out=%u / call_nargs=%u",
                    bi, cinfo->name, (unsigned)b->u.cases.call_out_slot,
                    (unsigned)cinfo->out, (unsigned)b->u.cases.call_nargs);
            }
            for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                int16_t pslot = b->u.cases.payload_slot[ci];
                int16_t sslot = b->u.cases.second_slot[ci];
                MJ_VERIFY_CHECK(pslot == -1 ||
                                (pslot >= 0 &&
                                 pslot < (int)m->plan.max_tpl_slots &&
                                 m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL),
                                "B%u CASES payload_slot[%d]=%d out of range [0,%u)",
                                bi, ci, (int)pslot, m->plan.max_tpl_slots);
                MJ_VERIFY_CHECK(sslot == -1 ||
                                (sslot >= 0 &&
                                 sslot < (int)m->plan.max_tpl_slots &&
                                 m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL),
                                "B%u CASES second_slot[%d]=%d out of range [0,%u)",
                                bi, ci, (int)sslot, m->plan.max_tpl_slots);
                /* Rule V53: CASES result storage and calling-convention consistency. */
                MJ_VERIFY_CHECK(pslot < 0 || sslot < 0 || pslot != sslot,
                                "B%u (V53): CASES outcome %d aliases result slot %d",
                                bi, ci, (int)pslot);
                if (pslot >= 0) {
                    MJ_VERIFY_CHECK(
                        cinfo->outcomes != NULL &&
                        cinfo->outcomes[ci].payload != _PyTRACE_PART_NONE,
                        "B%u (V53): CASES %s outcome %d requests payload_slot=%d "
                        "without a defined payload part",
                        bi, cinfo->name, ci, (int)pslot);
                }
                if (sslot >= 0) {
                    MJ_VERIFY_CHECK(
                        cinfo->out == _PyTRACE_OUT_SLOT &&
                        b->u.cases.call_nargs > 0 &&
                        b->u.cases.call_out_slot != _PyJIT_NO_REF &&
                        b->u.cases.call_args[b->u.cases.call_nargs - 1] == b->u.cases.call_out_slot,
                        "B%u (V53): CASES %s outcome %d requests second_slot=%d "
                        "without compatible _PyTRACE_OUT_SLOT / call_out_slot",
                        bi, cinfo->name, ci, (int)sslot);
                }
            }
            return b->u.cases.ncases;
        }
        case MJ_TERM_JUMP_WARM:
            MJ_VERIFY_CHECK(b->u.jump_warm.word < m->nwords &&
                            b->u.jump_warm.target < m->nwords,
                            "B%u JUMP_WARM words (%u->%u) out of range [0,%u)",
                            bi, b->u.jump_warm.word, b->u.jump_warm.target,
                            m->nwords);
            MJ_VERIFY_CHECK(b->u.jump_warm.site_idx < m->plan.nsites,
                            "B%u JUMP_WARM site_idx=%u >= nsites=%u",
                            bi, b->u.jump_warm.site_idx, m->plan.nsites);
            return 1;
        case MJ_TERM_TAKE_ARGS:
            /* Rule 43: helper terminators must be lowered before codegen. */
            MJ_VERIFY_CHECK(stage != MJ_VERIFY_PRE_CODEGEN,
                            "B%u: unlowered MJ_TERM_TAKE_ARGS in pre-codegen", bi);
            MJ_VERIFY_CHECK(b->u.take_args.word < m->nwords,
                            "B%u TAKE_ARGS word=%u >= nwords=%u",
                            bi, b->u.take_args.word, m->nwords);
            MJ_VERIFY_CHECK(b->u.take_args.child < nins &&
                            b->u.take_args.dst_off < nins &&
                            b->u.take_args.first < nins &&
                            b->u.take_args.count < nins,
                            "B%u TAKE_ARGS refs out of range (nins=%u)", bi, nins);
            MJ_VERIFY_CHECK(b->ir->ins[b->u.take_args.child].rep == _PyJIT_REP_PTR &&
                            _PyJitRep_Accepts(_PyJIT_REP_I64,
                                              b->ir->ins[b->u.take_args.dst_off].rep) &&
                            _PyJitRep_Accepts(_PyJIT_REP_I64,
                                              b->ir->ins[b->u.take_args.first].rep) &&
                            _PyJitRep_Accepts(_PyJIT_REP_I64,
                                              b->ir->ins[b->u.take_args.count].rep),
                            "B%u TAKE_ARGS operand rep mismatch", bi);
            return 1;
        case MJ_TERM_SPEND_ARGS:
            MJ_VERIFY_CHECK(stage != MJ_VERIFY_PRE_CODEGEN,
                            "B%u: unlowered MJ_TERM_SPEND_ARGS in pre-codegen", bi);
            MJ_VERIFY_CHECK(b->u.spend_args.word < m->nwords,
                            "B%u SPEND_ARGS word=%u >= nwords=%u",
                            bi, b->u.spend_args.word, m->nwords);
            return 1;
        case MJ_TERM_ALLOC_INIT:
            MJ_VERIFY_CHECK(stage != MJ_VERIFY_PRE_CODEGEN,
                            "B%u: unlowered MJ_TERM_ALLOC_INIT in pre-codegen", bi);
            MJ_VERIFY_CHECK(b->u.alloc_init.word < m->nwords,
                            "B%u ALLOC_INIT word=%u >= nwords=%u",
                            bi, b->u.alloc_init.word, m->nwords);
            MJ_VERIFY_CHECK(b->u.alloc_init.cls < nins &&
                            b->ir->ins[b->u.alloc_init.cls].rep == _PyJIT_REP_PTR,
                            "B%u ALLOC_INIT tp=%%%u invalid or non-PTR",
                            bi, (unsigned)b->u.alloc_init.cls);
            MJ_VERIFY_CHECK(b->u.alloc_init.result_slot >= 0 &&
                            b->u.alloc_init.result_slot < (int)m->plan.max_tpl_slots &&
                            m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL,
                            "B%u ALLOC_INIT result_slot=%d out of range",
                            bi, (int)b->u.alloc_init.result_slot);
            return 2;
        case MJ_TERM_MATERIALIZE:
            MJ_VERIFY_CHECK(b->u.materialize.desc != NULL &&
                            b->u.materialize.desc->callee_exec != NULL,
                            "B%u MATERIALIZE missing desc", bi);
            MJ_VERIFY_CHECK(b->u.materialize.desc->call_w < m->nwords,
                            "B%u MATERIALIZE call_w=%u >= nwords=%u",
                            bi, b->u.materialize.desc->call_w, m->nwords);
            MJ_VERIFY_CHECK((uint32_t)b->u.materialize.desc->tpl_base +
                            b->u.materialize.desc->tpl_count <= m->plan.max_tpl_slots,
                            "B%u MATERIALIZE tpl range [%u,%u) exceeds max_tpl_slots=%u",
                            bi, (unsigned)b->u.materialize.desc->tpl_base,
                            (unsigned)b->u.materialize.desc->tpl_base +
                            b->u.materialize.desc->tpl_count,
                            m->plan.max_tpl_slots);
            {
                int extra_sl[MJ_MAT_MAX_POST_CLOSES + 1];
                int nextra = mj_mat_desc_extra_tpl_slots(
                    b->u.materialize.desc, extra_sl, MJ_MAT_MAX_POST_CLOSES + 1);
                for (int ei = 0; ei < nextra; ei++) {
                    MJ_VERIFY_CHECK(extra_sl[ei] >= 0 &&
                                    (uint32_t)extra_sl[ei] < m->plan.max_tpl_slots,
                                    "B%u MATERIALIZE extra_tpl=%d exceeds max_tpl_slots=%u",
                                    bi, extra_sl[ei], m->plan.max_tpl_slots);
                }
            }
            return 0;
        case MJ_TERM_GEN_SUSPEND:
            MJ_VERIFY_CHECK(b->u.gen_suspend.word < m->nwords,
                            "B%u GEN_SUSPEND word=%u >= nwords=%u",
                            bi, b->u.gen_suspend.word, m->nwords);
            MJ_VERIFY_CHECK(b->u.gen_suspend.value < nins &&
                            b->ir->ins[b->u.gen_suspend.value].rep == _PyJIT_REP_WORD,
                            "B%u GEN_SUSPEND val=%%%u invalid or non-WORD",
                            bi, (unsigned)b->u.gen_suspend.value);
            return 0;
        case MJ_TERM_GEN_RETURN:
            MJ_VERIFY_CHECK(b->u.gen_return.word < m->nwords,
                            "B%u GEN_RETURN word=%u >= nwords=%u",
                            bi, b->u.gen_return.word, m->nwords);
            MJ_VERIFY_CHECK(b->u.gen_return.value < nins &&
                            b->ir->ins[b->u.gen_return.value].rep == _PyJIT_REP_WORD,
                            "B%u GEN_RETURN val=%%%u invalid or non-WORD",
                            bi, (unsigned)b->u.gen_return.value);
            return 0;
        case MJ_TERM_EXIT_INTERPRET:
        case MJ_TERM_EXIT_MISS:
            MJ_VERIFY_CHECK(b->u.exit.word < m->nwords,
                            "B%u EXIT word=%u >= nwords=%u",
                            bi, b->u.exit.word, m->nwords);
            return 0;
        case MJ_TERM_EXIT_RAISE:
            MJ_VERIFY_CHECK(b->u.exit_raise.word < m->nwords,
                            "B%u EXIT_RAISE word=%u >= nwords=%u",
                            bi, b->u.exit_raise.word, m->nwords);
            return 0;
        case MJ_TERM_EXIT_REDIRECT:
            return 0;
        case MJ_TERM_EXIT_DISPATCH:
            MJ_VERIFY_CHECK(b->u.dispatch.frame < nins,
                            "B%u EXIT_DISPATCH frame=%%%u >= nins=%u",
                            bi, (unsigned)b->u.dispatch.frame, nins);
            MJ_VERIFY_CHECK(b->ir->ins[b->u.dispatch.frame].rep == _PyJIT_REP_PTR,
                            "B%u EXIT_DISPATCH frame=%%%u has rep %u, not PTR",
                            bi, (unsigned)b->u.dispatch.frame,
                            (unsigned)b->ir->ins[b->u.dispatch.frame].rep);
            MJ_VERIFY_CHECK(b->u.dispatch.pc == _PyJIT_NO_REF ||
                            (b->u.dispatch.pc < nins &&
                             (b->ir->ins[b->u.dispatch.pc].rep == _PyJIT_REP_PTR ||
                              (b->u.dispatch.leaf_call &&
                               b->ir->ins[b->u.dispatch.pc].rep == _PyJIT_REP_WORD))),
                            "B%u EXIT_DISPATCH pc=%%%u invalid or non-PTR",
                            bi, (unsigned)b->u.dispatch.pc);
            if (b->u.dispatch.fast_call || b->u.dispatch.leaf_call) {
                MJ_VERIFY_CHECK(b->u.dispatch.ret_tpl0 == -1 ||
                                (b->u.dispatch.ret_tpl0 >= 0 &&
                                 (uint32_t)b->u.dispatch.ret_tpl0 < m->plan.max_tpl_slots &&
                                 m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL),
                                "B%u EXIT_DISPATCH ret_tpl0=%d out of range [0,%u)",
                                bi, (int)b->u.dispatch.ret_tpl0, m->plan.max_tpl_slots);
                MJ_VERIFY_CHECK(b->u.dispatch.ret_tpl1 == -1 ||
                                (b->u.dispatch.ret_tpl1 >= 0 &&
                                 (uint32_t)b->u.dispatch.ret_tpl1 < m->plan.max_tpl_slots &&
                                 m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL),
                                "B%u EXIT_DISPATCH ret_tpl1=%d out of range [0,%u)",
                                bi, (int)b->u.dispatch.ret_tpl1, m->plan.max_tpl_slots);
            }
            if (b->u.dispatch.leaf_call) {
                int32_t aux[MJ_AUX_COUNT];
                (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), aux);
                MJ_VERIFY_CHECK(aux[MJ_AUX_LEAF_FB] >= 0 &&
                                (uint32_t)aux[MJ_AUX_LEAF_FB] < m->cfg->nblocks,
                                "B%u EXIT_DISPATCH leaf_fb=%d out of range [0,%u)",
                                bi, aux[MJ_AUX_LEAF_FB], m->cfg->nblocks);
            }
            return 0;
        case MJ_TERM_NONE:
            Py_UNREACHABLE();
    }
    Py_UNREACHABLE();
}

static void
mj_verify_collect_ext_entries(const MJMethod *m, uint8_t *is_ext_entry)
{
    mj_collect_ext_entries(m, is_ext_entry, m->cfg->nblocks);
}

static void
mj_verify_lease_edge(const MJMethod *m, MJVerifyStage stage, const char *detail,
                     const uint8_t *is_ext_entry, int8_t *lease_in,
                     uint32_t *wq, uint32_t *wqt,
                     uint32_t from_bi, const char *edge_kind,
                     int32_t tgt, int8_t st)
{
    if (mj_raw_is_exit(tgt)) {
        MJExitId eid = mj_raw_to_exit(tgt);
        MJ_VERIFY_CHECK(eid.v < m->cfg->exits.n,
                        "B%u %s -> E%u out of range", from_bi, edge_kind, eid.v);
        MJ_VERIFY_CHECK(st == 0,
                        "B%u %s -> E%u exits compiled code with active buffer lease",
                        from_bi, edge_kind, eid.v);
        return;
    }
    if (tgt < 0) {
        return;
    }
    MJ_VERIFY_CHECK((uint32_t)tgt < m->cfg->nblocks,
                    "B%u %s -> B%d out of range", from_bi, edge_kind, tgt);
    if (is_ext_entry[tgt]) {
        MJ_VERIFY_CHECK(st == 0,
                        "B%u %s -> B%d enters external entry with active buffer lease",
                        from_bi, edge_kind, tgt);
    }
    if (lease_in[tgt] < 0) {
        lease_in[tgt] = st;
        wq[(*wqt)++] = (uint32_t)tgt;
    }
    else {
        MJ_VERIFY_CHECK(lease_in[tgt] == st,
                        "B%u %s -> B%d buffer-lease merge conflict (have %d, existing %d)",
                        from_bi, edge_kind, tgt, (int)st, (int)lease_in[tgt]);
    }
}

/* Forward 2-state (0/1) buffer-lease balance dataflow verifier.
 * Proves across ALL CFG edges (succ[], guard_targets[], aux_edges) that:
 *   - Every external entry starts with lease == 0;
 *   - Acquire requires 0 (succ[0] -> 1, succ[1] -> 0); Release requires 1 -> 0;
 *   - No merge conflicts (0 vs 1);
 *   - No Python calls, polls, drains, frame switches, non-NODRAIN closes,
 *     JUMP_WARM polls, or exit terminators occur while lease == 1. */
static void
mj_verify_buffer_lease(const MJMethod *m, const uint8_t *is_ext_entry,
                       MJVerifyStage stage, const char *detail)
{
    uint32_t nb = m->cfg->nblocks;
    int8_t *lease_in = PyMem_RawMalloc((size_t)nb);
    uint32_t *wq = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (lease_in == NULL || wq == NULL) {
        PyMem_RawFree(lease_in);
        PyMem_RawFree(wq);
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return;
    }
    memset(lease_in, -1, (size_t)nb);
    uint32_t wqh = 0, wqt = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (is_ext_entry[bi]) {
            lease_in[bi] = 0;
            wq[wqt++] = bi;
        }
    }
    while (wqh < wqt) {
        uint32_t bi = wq[wqh++];
        const MJBlock *b = &m->cfg->blocks[bi];
        const _PyJitIR *ir = b->ir;
        int8_t st = lease_in[bi];
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->snap != _PyJIT_NO_SNAP) {
                mj_verify_lease_edge(m, stage, detail, is_ext_entry, lease_in, wq, &wqt,
                                     bi, "guard", b->guard_targets[ins->snap], st);
            }
            if (ins->op == _PyJIT_OP_obj_BufferLeaseRelease) {
                MJ_VERIFY_CHECK(st == 1,
                                "B%u %%%u: BufferLeaseRelease with lease=%d (expected 1)",
                                bi, k, (int)st);
                st = 0;
                continue;
            }
            if (st == 1) {
                if (ins->op == _PyJIT_OP_own_Close) {
                    MJ_VERIFY_CHECK(mj_ins_close_is_nodrain(ins),
                                    "B%u %%%u: draining own.Close while buffer lease active",
                                    bi, k);
                }
                else if (ins->op == _PyJIT_OP_own_DrainFence) {
                    /* Guard-exit drain fence: cold target seals lease via guard edge. */
                }
                else {
                    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                    MJ_VERIFY_CHECK(
                        (info->effects & (_PyJIT_EFFECT_runs_python |
                                          _PyJIT_EFFECT_polls |
                                          _PyJIT_EFFECT_switches_frame |
                                          _PyJIT_EFFECT_releases)) == 0 &&
                        !_PyJitOp_MayRunPython(info),
                        "B%u %%%u: %s forbidden while buffer lease active",
                        bi, k, info->name);
                }
            }
        }
        if (b->term == MJ_TERM_CASES &&
            b->u.cases.call_op == _PyJIT_OP_obj_BufferLeaseAcquire2D)
        {
            MJ_VERIFY_CHECK(st == 0,
                            "B%u: BufferLeaseAcquire2D while buffer lease already active",
                            bi);
            MJ_VERIFY_CHECK(b->u.cases.ncases == 2,
                            "B%u: BufferLeaseAcquire2D must have 2 cases", bi);
            mj_verify_lease_edge(m, stage, detail, is_ext_entry, lease_in, wq, &wqt,
                                 bi, "acquire.ok", b->succ[0], 1);
            mj_verify_lease_edge(m, stage, detail, is_ext_entry, lease_in, wq, &wqt,
                                 bi, "acquire.fail", b->succ[1], 0);
        }
        else if (b->term == MJ_TERM_CASES) {
            if (st == 1) {
                const _PyJitOpInfo *cinfo = &_PyJit_Ops[b->u.cases.call_op];
                MJ_VERIFY_CHECK(
                    !b->u.cases.drain_after &&
                    !_PyJitOp_MayRunPython(cinfo) &&
                    (cinfo->effects & (_PyJIT_EFFECT_runs_python |
                                       _PyJIT_EFFECT_polls |
                                       _PyJIT_EFFECT_switches_frame |
                                       _PyJIT_EFFECT_releases)) == 0,
                    "B%u: CASES %s forbidden while buffer lease active",
                    bi, cinfo->name);
            }
            for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                mj_verify_lease_edge(m, stage, detail, is_ext_entry, lease_in, wq, &wqt,
                                     bi, "cases", b->succ[ci], st);
            }
        }
        else if (b->term == MJ_TERM_JUMP || b->term == MJ_TERM_BRANCH) {
            int nsucc = _PyMethodCfg_TermNSucc(m, jit_block_id((int32_t)b->id));
            for (int si = 0; si < nsucc; si++) {
                mj_verify_lease_edge(m, stage, detail, is_ext_entry, lease_in, wq, &wqt,
                                     bi, "succ", b->succ[si], st);
            }
        }
        else if (b->term == MJ_TERM_JUMP_WARM || b->term == MJ_TERM_TAKE_ARGS ||
                 b->term == MJ_TERM_SPEND_ARGS || b->term == MJ_TERM_ALLOC_INIT)
        {
            MJ_VERIFY_CHECK(st == 0,
                            "B%u: terminator %d forbidden while buffer lease active",
                            bi, (int)b->term);
            int nsucc = _PyMethodCfg_TermNSucc(m, jit_block_id((int32_t)b->id));
            for (int si = 0; si < nsucc; si++) {
                mj_verify_lease_edge(m, stage, detail, is_ext_entry, lease_in, wq, &wqt,
                                     bi, "succ", b->succ[si], 0);
            }
        }
        else {
            MJ_VERIFY_CHECK(st == 0,
                            "B%u: exit terminator %d leaks active buffer lease",
                            bi, (int)b->term);
            int32_t extras[MJ_AUX_COUNT];
            (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), extras);
            for (int ei = 0; ei < MJ_AUX_COUNT; ei++) {
                mj_verify_lease_edge(m, stage, detail, is_ext_entry, lease_in, wq, &wqt,
                                     bi, "aux", extras[ei], 0);
            }
        }
    }
    if (m->cfg->regions.synced && stage != MJ_VERIFY_PRE_CODEGEN &&
        m->cfg->regions.block_cap >= nb)
    {
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (is_ext_entry[bi]) {
                MJ_VERIFY_CHECK(
                    m->cfg->regions.block_lease_mask[bi] == 0u,
                    "B%u (MJRegion): external entry must not have active lease_mask=0x%x",
                    bi, (unsigned)m->cfg->regions.block_lease_mask[bi]);
            }
            if (lease_in[bi] == 1) {
                MJ_VERIFY_CHECK(
                    m->cfg->regions.block_lease_mask[bi] != 0u ||
                    m->cfg->regions.block_is_lease_boundary[bi] != 0,
                    "B%u (MJRegion): active buffer lease block missing lease_mask/boundary",
                    bi);
            }
        }
    }
    PyMem_RawFree(lease_in);
    PyMem_RawFree(wq);
}

typedef struct {
    uint64_t w[2];
} MJVerifyTplBits;

static inline void
mj_tpl_bits_set(MJVerifyTplBits *b, int64_t slot)
{
    if (slot >= 0 && slot < 128) {
        b->w[slot >> 6] |= (UINT64_C(1) << (slot & 63));
    }
}

static inline int
mj_tpl_bits_has(MJVerifyTplBits b, int64_t slot)
{
    if (slot < 0) {
        return 0;
    }
    if (slot >= 128) {
        return 1;
    }
    return (b.w[slot >> 6] & (UINT64_C(1) << (slot & 63))) != 0;
}

typedef struct {
    uint32_t         nb;
    MJVerifyTplBits *def_in;
    uint8_t         *seen;
    uint8_t         *in_q;
    uint32_t        *wq;
    uint32_t         wqh;
    uint32_t         wqt;
    uint32_t         qcount;
} MJVerifyTplCtx;

static inline void
mj_verify_tpl_meet(MJVerifyTplCtx *ctx, int32_t tgt, MJVerifyTplBits val)
{
    if (tgt < 0 || (uint32_t)tgt >= ctx->nb) {
        return;
    }
    uint32_t u = (uint32_t)tgt;
    if (!ctx->seen[u]) {
        ctx->seen[u] = 1;
        ctx->def_in[u] = val;
        ctx->in_q[u] = 1;
        ctx->wq[ctx->wqt] = u;
        ctx->wqt = (ctx->wqt + 1u == ctx->nb) ? 0u : ctx->wqt + 1u;
        ctx->qcount++;
        return;
    }
    uint64_t n0 = ctx->def_in[u].w[0] & val.w[0];
    uint64_t n1 = ctx->def_in[u].w[1] & val.w[1];
    if (n0 != ctx->def_in[u].w[0] || n1 != ctx->def_in[u].w[1]) {
        ctx->def_in[u].w[0] = n0;
        ctx->def_in[u].w[1] = n1;
        if (!ctx->in_q[u]) {
            ctx->in_q[u] = 1;
            ctx->wq[ctx->wqt] = u;
            ctx->wqt = (ctx->wqt + 1u == ctx->nb) ? 0u : ctx->wqt + 1u;
            ctx->qcount++;
        }
    }
}

/* Forward definite-assignment dataflow verifier for tpl_slots.
 * Intersects defined tpl_slot bitsets across ALL CFG edges (succ[],
 * guard_targets[], aux_edges), starting empty (except epoch_tpl_slot_plus1)
 * at every external entry (!no_ext_entry), and asserts every trace.TplLoad
 * reads an initialized tpl_slot. */
static void
mj_verify_tpl_def(const MJMethod *m, const uint8_t *is_ext_entry,
                  MJVerifyStage stage, const char *detail)
{
    uint32_t nb = m->cfg->nblocks;
    MJVerifyTplBits *def_in = PyMem_RawCalloc(nb, sizeof(MJVerifyTplBits));
    uint8_t *seen = PyMem_RawCalloc(nb, 1);
    uint8_t *in_q = PyMem_RawCalloc(nb, 1);
    uint32_t *wq = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (def_in == NULL || seen == NULL || in_q == NULL || wq == NULL) {
        PyMem_RawFree(def_in);
        PyMem_RawFree(seen);
        PyMem_RawFree(in_q);
        PyMem_RawFree(wq);
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return;
    }
    MJVerifyTplBits ext_init = {{0, 0}};
    if (m->plan.epoch_tpl_slot_plus1 != 0) {
        mj_tpl_bits_set(&ext_init, (int64_t)(m->plan.epoch_tpl_slot_plus1 - 1u));
    }
    MJVerifyTplCtx ctx = {
        .nb = nb, .def_in = def_in, .seen = seen, .in_q = in_q,
        .wq = wq, .wqh = 0, .wqt = 0, .qcount = 0,
    };
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (is_ext_entry[bi]) {
            seen[bi] = 1;
            def_in[bi] = ext_init;
            in_q[bi] = 1;
            wq[ctx.wqt] = bi;
            ctx.wqt = (ctx.wqt + 1u == nb) ? 0u : ctx.wqt + 1u;
            ctx.qcount++;
        }
    }
    while (ctx.qcount > 0) {
        uint32_t bi = wq[ctx.wqh];
        ctx.wqh = (ctx.wqh + 1u == nb) ? 0u : ctx.wqh + 1u;
        ctx.qcount--;
        in_q[bi] = 0;

        const MJBlock *b = &m->cfg->blocks[bi];
        const _PyJitIR *ir = b->ir;
        MJVerifyTplBits cur = def_in[bi];
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->snap != _PyJIT_NO_SNAP) {
                mj_verify_tpl_meet(&ctx, b->guard_targets[ins->snap], cur);
            }
            if (ins->op == _PyJIT_OP_tpl_Store) {
                mj_tpl_bits_set(&cur, ins->imm);
            }
        }
        int nsucc = mj_term_nsucc(m, jit_block_id((int32_t)b->id));
        for (int si = 0; si < nsucc; si++) {
            MJVerifyTplBits ecur = cur;
            int16_t def_slots[2];
            int ndefs = _PyMethodEffects_TermEdgeTplDefSlots(m, jit_block_id((int32_t)b->id), si, def_slots);
            for (int di = 0; di < ndefs; di++) {
                mj_tpl_bits_set(&ecur, def_slots[di]);
            }
            mj_verify_tpl_meet(&ctx, b->succ[si], ecur);
        }
        int32_t aux[MJ_AUX_COUNT];
        (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), aux);
        mj_verify_tpl_meet(&ctx, aux[MJ_AUX_FAST_T2], cur);
        if (aux[MJ_AUX_RET1] >= 0) {
            MJVerifyTplBits r1 = cur;
            if (b->u.dispatch.ret_tpl0 >= 0) {
                mj_tpl_bits_set(&r1, b->u.dispatch.ret_tpl0);
            }
            mj_verify_tpl_meet(&ctx, aux[MJ_AUX_RET1], r1);
        }
        if (aux[MJ_AUX_RET2] >= 0 || aux[MJ_AUX_TAIL_T2] >= 0) {
            MJVerifyTplBits r2 = cur;
            if (b->u.dispatch.ret_tpl0 >= 0) {
                mj_tpl_bits_set(&r2, b->u.dispatch.ret_tpl0);
            }
            if (b->u.dispatch.ret_tpl1 >= 0) {
                mj_tpl_bits_set(&r2, b->u.dispatch.ret_tpl1);
            }
            mj_verify_tpl_meet(&ctx, aux[MJ_AUX_RET2], r2);
            mj_verify_tpl_meet(&ctx, aux[MJ_AUX_TAIL_T2], r2);
        }
        mj_verify_tpl_meet(&ctx, aux[MJ_AUX_LEAF_FB], cur);
        mj_verify_tpl_meet(&ctx, aux[MJ_AUX_DIVERT], cur);
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!seen[bi]) {
            continue;
        }
        const MJBlock *b = &m->cfg->blocks[bi];
        const _PyJitIR *ir = b->ir;
        MJVerifyTplBits cur = def_in[bi];
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_tpl_Load) {
                MJ_VERIFY_CHECK(
                    mj_tpl_bits_has(cur, ins->imm),
                    "B%u %%%u: trace.TplLoad(%lld) reads uninitialized tpl_slot",
                    bi, k, (long long)ins->imm);
            }
            else if (ins->op == _PyJIT_OP_tpl_Store) {
                mj_tpl_bits_set(&cur, ins->imm);
            }
        }
        /* Check implicit fast-return tpl_slot reads at block exit. */
        if (b->has_fast_ret >= 1) {
            MJ_VERIFY_CHECK(
                mj_tpl_bits_has(cur, b->fast_ret_slot0),
                "B%u (B23): fast_ret_slot0=%d reads uninitialized tpl_slot",
                bi, (int)b->fast_ret_slot0);
        }
        if (b->has_fast_ret >= 2) {
            MJ_VERIFY_CHECK(
                mj_tpl_bits_has(cur, b->fast_ret_slot1),
                "B%u (B23): fast_ret_slot1=%d reads uninitialized tpl_slot",
                bi, (int)b->fast_ret_slot1);
        }
        /* Check implicit pre-publish / post-close tpl_slot reads on MATERIALIZE. */
        if (b->term == MJ_TERM_MATERIALIZE) {
            int extra_sl[MJ_MAT_MAX_POST_CLOSES + 1];
            int nextra = mj_mat_desc_extra_tpl_slots(
                b->u.materialize.desc, extra_sl, MJ_MAT_MAX_POST_CLOSES + 1);
            for (int ei = 0; ei < nextra; ei++) {
                MJ_VERIFY_CHECK(
                    mj_tpl_bits_has(cur, extra_sl[ei]),
                    "B%u MATERIALIZE extra_tpl=%d reads uninitialized tpl_slot",
                    bi, extra_sl[ei]);
            }
        }
    }

    PyMem_RawFree(def_in);
    PyMem_RawFree(seen);
    PyMem_RawFree(in_q);
    PyMem_RawFree(wq);
}

/* Rule 42a, Rule 45 (V45), and Rule V50: prevalidate terminator cardinality
 * (CASES ncases <= MJ_MAX_CASES) and guard capacity BEFORE reading b->succ[]
 * or b->guard_targets[], verify aux edges and unused succ[nsucc..] == -1 on
 * every terminated block (including unreachable blocks), and check target
 * bounds in [0, m->cfg->nblocks). */
static void
mj_verify_block_targets(const MJMethod *m, const MJBlock *b,
                        MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    uint32_t nb = m->cfg->nblocks;
    /* Rule V50: prevalidate backing capacities and CASES ncases <= MJ_MAX_CASES
     * BEFORE reading b->succ[] or b->guard_targets[] (even on unreachable
     * malformed blocks). */
    MJ_VERIFY_CHECK(b->nguards <= b->guards_cap,
                    "B%u (V50): nguards=%u > guards_cap=%u",
                    bi, (unsigned)b->nguards, (unsigned)b->guards_cap);
    MJ_VERIFY_CHECK(b->ir == NULL || b->nguards == b->ir->nsnaps,
                    "B%u (V61): nguards=%u != ir->nsnaps=%u",
                    bi, (unsigned)b->nguards,
                    b->ir != NULL ? b->ir->nsnaps : 0u);
    if (b->term == MJ_TERM_CASES) {
        MJ_VERIFY_CHECK(b->u.cases.ncases <= MJ_MAX_CASES,
                        "B%u (V50): CASES ncases=%u > MJ_MAX_CASES=%u",
                        bi, (unsigned)b->u.cases.ncases, (unsigned)MJ_MAX_CASES);
    }
    int nsucc = _PyMethodCfg_TermNSucc(m, jit_block_id((int32_t)b->id));
    MJ_VERIFY_CHECK(nsucc >= 0 && nsucc <= MJ_MAX_CASES,
                    "B%u (V50): term nsucc=%d out of range [0,%u]",
                    bi, nsucc, (unsigned)MJ_MAX_CASES);
    const char *aux_err = NULL;
    MJ_VERIFY_CHECK(_PyMethodCfg_VerifyAuxEdges(m, jit_block_id((int32_t)b->id), &aux_err) == 0,
                    "B%u (V45): %s", bi, aux_err != NULL ? aux_err : "aux-edge invariant failed");
    for (uint16_t g = 0; g < b->nguards; g++) {
        int32_t tgt = b->guard_targets[g];
        MJ_VERIFY_CHECK((tgt >= 0 && (uint32_t)tgt < nb) ||
                        (mj_raw_is_exit(tgt) &&
                         mj_raw_to_exit(tgt).v < m->cfg->exits.n),
                        "B%u guard[%u]=%d out of range [0,%u)",
                        bi, (unsigned)g, tgt, nb);
    }
    for (int i = 0; i < nsucc; i++) {
        int32_t s = b->succ[i];
        int allow_exit = (b->term == MJ_TERM_JUMP ||
                          b->term == MJ_TERM_BRANCH ||
                          b->term == MJ_TERM_CASES);
        MJ_VERIFY_CHECK((s >= 0 && (uint32_t)s < nb) ||
                        (allow_exit && mj_raw_is_exit(s) &&
                         mj_raw_to_exit(s).v < m->cfg->exits.n),
                        "B%u succ[%d]=%d out of range [0,%u)", bi, i, s, nb);
    }
    int32_t extras[MJ_AUX_COUNT];
    (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), extras);
    for (int i = 0; i < MJ_AUX_COUNT; i++) {
        int32_t eb = extras[i];
        if (eb == -1) {
            continue;
        }
        MJ_VERIFY_CHECK(eb >= 0 && (uint32_t)eb < nb,
                        "B%u aux_edge[%d]=%d out of range [0,%u)",
                        bi, i, eb, nb);
    }
}

typedef struct {
    const MJMethod *m;
    const MJVirtualIterLoop *vl;
    int vid;
    uint32_t nb;
    uint8_t *seen;
    uint32_t *queue;
    uint32_t *qt;
    int32_t bad_from;
    int32_t bad_to;
    uint8_t bad_kind;
} MJVerifyViterCtx;

static void
mj_verify_viter_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJVerifyViterCtx *ctx = (MJVerifyViterCtx *)vctx;
    if (ctx->bad_from >= 0) {
        return;
    }
    int32_t tgt = edge->target;
    if (tgt < 0 || (uint32_t)tgt >= ctx->nb) {
        return;
    }
    if (tgt == ctx->vl->header_bid || tgt == ctx->vl->done_bid) {
        return;
    }
    const MJBlock *tb = &ctx->m->cfg->blocks[tgt];
    if (tb->viter_mat_id == ctx->vid) {
        return;
    }
    if (tb->term == MJ_TERM_EXIT_INTERPRET || tb->term == MJ_TERM_EXIT_MISS) {
        ctx->bad_to = tgt;
        ctx->bad_kind = edge->kind;
        return;
    }
    if (!ctx->seen[tgt]) {
        ctx->seen[tgt] = 1;
        ctx->queue[(*ctx->qt)++] = (uint32_t)tgt;
    }
}

static int
mj_verify_ref_only_closed(const MJBlock *b, uint32_t def_k)
{
    const _PyJitIR *ir = b->ir;
    int saw_close = 0;
    for (uint32_t j = def_k + 1; j < ir->nins; j++) {
        const _PyJitIns *u = &ir->ins[j];
        const _PyJitRef *ua = _PyJitIR_Operands(ir, u);
        for (int ai = 0; ai < u->nargs; ai++) {
            if (ua[ai] == (_PyJitRef)def_k) {
                if (u->op != _PyJIT_OP_own_Close) {
                    return 0;
                }
                saw_close = 1;
            }
        }
    }
    MJTermUseIter tit = {0};
#define MJ_TERM_EMIT_VAL(slot) (tit.refs[tit.count++] = (slot))
    MJ_TERM_VISIT_REFS(b, MJ_TERM_EMIT_VAL);
#undef MJ_TERM_EMIT_VAL
    _PyJitRef tr;
    while (mj_term_use_next(&tit, &tr)) {
        if (tr == (_PyJitRef)def_k) {
            return 0;
        }
    }
    return saw_close;
}

/* Check whether `def_k` in a viter materialization block is used solely as a
 * retained-result loop-target argument (dst0_slot / dst1_slot / item_slot) to
 * the materialization helper when a loop target aliases seq1/seq2/start. */
static int
mj_verify_mat_retained_item_load(const MJBlock *b, int vid,
                                 const MJVirtualIterLoop *vl,
                                 uint32_t def_k, int64_t slot)
{
    if (b->viter_mat_id != vid || b->term != MJ_TERM_CASES ||
        b->u.cases.call_op != _PyJIT_OP_call_CValue3 ||
        b->u.cases.call_nargs != 5)
    {
        return 0;
    }
    int allow_arg3 = 0;
    int allow_arg4 = 0;
    if (vl->kind == MJ_VITER_ZIP2) {
        if (vl->has_unpack2) {
            allow_arg3 = (vl->dst0_slot >= 0 && slot == vl->dst0_slot);
            allow_arg4 = (vl->dst1_slot >= 0 && slot == vl->dst1_slot);
        }
        else {
            allow_arg3 = (vl->item_slot >= 0 && slot == vl->item_slot);
        }
    }
    else if (vl->kind == MJ_VITER_ENUM) {
        allow_arg4 = (vl->has_unpack2 && vl->dst1_slot >= 0 && slot == vl->dst1_slot);
    }
    if (!allow_arg3 && !allow_arg4) {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    for (uint32_t j = def_k + 1; j < ir->nins; j++) {
        const _PyJitIns *u = &ir->ins[j];
        if (u->keeper == (_PyJitRef)def_k) {
            return 0;
        }
        const _PyJitRef *ua = _PyJitIR_Operands(ir, u);
        for (int ai = 0; ai < u->nargs; ai++) {
            if (ua[ai] == (_PyJitRef)def_k) {
                return 0;
            }
        }
    }
    int used_retained = 0;
    for (int ai = 0; ai < b->u.cases.call_nargs; ai++) {
        if (b->u.cases.call_args[ai] != (_PyJitRef)def_k) {
            continue;
        }
        if ((ai == 3 && allow_arg3) || (ai == 4 && allow_arg4)) {
            used_retained = 1;
        }
        else {
            return 0;
        }
    }
    return used_retained;
}

/* Check whether block `b` contains actual def-use guard chains verifying
 * `it_slot` holds an exact PyTuple_Type (out_type) and Tuple_size == 2 (out_size). */
static void
mj_verify_capture_pair_guards_in_block(const MJBlock *b, int16_t it_slot,
                                       int *out_type, int *out_size)
{
    const _PyJitIR *ir = b->ir;
    if (ir == NULL) {
        return;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *g = &ir->ins[k];
        if (g->op != _PyJIT_OP_core_Guard || g->nargs < 1 ||
            g->snap == _PyJIT_NO_SNAP || g->snap >= b->nguards ||
            b->guard_targets[g->snap] == -1)
        {
            continue;
        }
        _PyJitRef cond = _PyJitIR_Operands(ir, g)[0];
        if (cond >= k || ir->ins[cond].op != _PyJIT_OP_arith_Eq ||
            ir->ins[cond].nargs != 2)
        {
            continue;
        }
        const _PyJitRef *ca = _PyJitIR_Operands(ir, &ir->ins[cond]);
        for (int side = 0; side < 2; side++) {
            _PyJitRef lhs = ca[side];
            _PyJitRef rhs = ca[1 - side];
            if (lhs >= cond || rhs >= cond ||
                ir->ins[rhs].op != _PyJIT_OP_core_Const ||
                ir->ins[lhs].op != _PyJIT_OP_obj_LoadField ||
                ir->ins[lhs].nargs < 1)
            {
                continue;
            }
            _PyJitRef obj = _PyMethodOpt_DomUnwrapAsObj(
                ir, _PyJitIR_Operands(ir, &ir->ins[lhs])[0]);
            int sl = -1;
            if (obj >= lhs ||
                !mj_is_cur_frame_slot_load(ir, &ir->ins[obj], &sl) ||
                sl != (int)it_slot)
            {
                continue;
            }
            if (ir->ins[lhs].field == _PyJIT_FIELD_Object_type &&
                ir->ins[rhs].imm == (int64_t)(uintptr_t)&PyTuple_Type)
            {
                *out_type = 1;
            }
            else if (ir->ins[lhs].field == _PyJIT_FIELD_Tuple_size &&
                     ir->ins[rhs].imm == 2)
            {
                *out_size = 1;
            }
        }
    }
}

static void
mj_verify_viter_region_masks(const MJMethod *m, int vid,
                             const MJVirtualIterLoop *vl,
                             const uint32_t *queue, uint32_t qt,
                             MJVerifyStage stage, const char *detail)
{
    if (!m->cfg->regions.synced || stage == MJ_VERIFY_PRE_CODEGEN) {
        return;
    }
    uint32_t nb = m->cfg->nblocks;
    MJ_VERIFY_CHECK(m->cfg->regions.block_cap >= nb,
                    "viter[%d] (MJRegion): block_cap=%u < nblocks=%u",
                    vid, m->cfg->regions.block_cap, nb);
    if (m->cfg->regions.block_cap < nb) {
        return;
    }
    uint32_t vbit = 1u << vid;
    for (uint32_t qi = 0; qi < qt; qi++) {
        uint32_t bi = queue[qi];
        if (m->cfg->blocks[bi].term == MJ_TERM_EXIT_INTERPRET ||
            m->cfg->blocks[bi].term == MJ_TERM_EXIT_MISS)
        {
            continue;
        }
        MJ_VERIFY_CHECK(
            (m->cfg->regions.block_viter_mask[bi] & vbit) != 0u,
            "viter[%d] (MJRegion/V55): live block B%u missing viter_mask bit "
            "(have 0x%x)",
            vid, bi, (unsigned)m->cfg->regions.block_viter_mask[bi]);
    }
    int32_t bnds[4] = {
        vl->header_bid, vl->step_bid, vl->body_entry_bid, vl->done_bid
    };
    for (int bi = 0; bi < 4; bi++) {
        if (bnds[bi] >= 0 && (uint32_t)bnds[bi] < nb) {
            MJ_VERIFY_CHECK(
                m->cfg->regions.block_is_viter_boundary[bnds[bi]] != 0,
                "viter[%d] (MJRegion/V55): boundary block B%d missing "
                "viter_boundary flag",
                vid, bnds[bi]);
        }
    }
}

/* Rules V55, V56, V57, V59, V62:
 *   V55/V59: verify virtual-iterator exit completeness across ALL CFG edges
 *            (succ, guard, aux) from every reachable block in the live virtual
 *            region AND the post-tag-check header-step subgraph, including
 *            auxiliary/guard edges on EXIT_DISPATCH/EXIT_RAISE/EXIT_REDIRECT.
 *   V56:     verify immutable viter constructor inputs (ZIP2 seq1/seq2,
 *            ENUM dynamic start/seq1, ADJ_ZIP/SLICE seq1) are never reloaded
 *            from mutable Frame.slots in header-step or materialization blocks.
 *   V57:     verify cursor & diversion soundness: every body gate in a live
 *            virtual region (including header_bid) routes through
 *            has_viter_divert -> viter_mat_id == vid before any interpreter
 *            exit, and pair-captured viters guard exact PyTuple_Type +
 *            Tuple_size == 2 on it_slot via a real def-use guard chain.
 *   V62:     verify retained-result loop target immutability for MJ_VITER_ZIP2
 *            (dst0_slot, dst1_slot) and MJ_VITER_ENUM (dst1_slot). */
static void
mj_verify_viter_region_v55(const MJMethod *m, int vid,
                           const MJVirtualIterLoop *vl,
                           MJVerifyStage stage, const char *detail)
{
    uint32_t nb = m->cfg->nblocks;
    int uses_pair = (vl->kind == MJ_VITER_ZIP2 ||
                     (vl->kind == MJ_VITER_ENUM && !vl->has_const_start));

    /* V56: Immutable constructor inputs (seq1, ZIP2 seq2, ENUM dynamic start). */
    if (vl->kind == MJ_VITER_ZIP2) {
        MJ_VERIFY_CHECK(vl->owns_seq2_capture == 1,
                        "viter[%d] (V56): ZIP2 missing owns_seq2_capture", vid);
    }
    if (vl->kind == MJ_VITER_ENUM && !vl->has_const_start) {
        MJ_VERIFY_CHECK(vl->owns_start_capture == 1,
                        "viter[%d] (V56): dynamic-start ENUM missing owns_start_capture",
                        vid);
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->cfg->blocks[bi];
        if (b->viter_hdr_id != vid && b->viter_mat_id != vid) {
            continue;
        }
        const _PyJitIR *ir = b->ir;
        if (ir == NULL) {
            continue;
        }
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op != _PyJIT_OP_frame_LoadSlot)
            {
                continue;
            }
            if (vl->kind == MJ_VITER_ZIP2 && ins->imm == vl->seq2_slot &&
                vl->seq2_slot != vl->it_slot &&
                !mj_verify_ref_only_closed(b, k) &&
                !mj_verify_mat_retained_item_load(b, vid, vl, k, ins->imm))
            {
                mj_verify_fail(m->code, stage, detail,
                               "viter[%d] (V56): ZIP2 block B%u reloads mutable "
                               "seq2_slot=%d instead of captured pair in it_slot=%d",
                               vid, bi, (int)vl->seq2_slot, (int)vl->it_slot);
                return;
            }
            if (vl->kind == MJ_VITER_ENUM && !vl->has_const_start &&
                ins->imm == vl->start_slot && vl->start_slot != vl->it_slot &&
                !mj_verify_ref_only_closed(b, k) &&
                !mj_verify_mat_retained_item_load(b, vid, vl, k, ins->imm))
            {
                mj_verify_fail(m->code, stage, detail,
                               "viter[%d] (V56): ENUM block B%u reloads mutable "
                               "start_slot=%d instead of captured pair in it_slot=%d",
                               vid, bi, (int)vl->start_slot, (int)vl->it_slot);
                return;
            }
            if (vl->seq1_slot >= 0 && ins->imm == vl->seq1_slot &&
                vl->seq1_slot != vl->it_slot &&
                !mj_verify_ref_only_closed(b, k) &&
                !mj_verify_mat_retained_item_load(b, vid, vl, k, ins->imm))
            {
                mj_verify_fail(m->code, stage, detail,
                               "viter[%d] (V56): block B%u reloads mutable "
                               "seq1_slot=%d instead of captured it_slot=%d",
                               vid, bi, (int)vl->seq1_slot, (int)vl->it_slot);
                return;
            }
        }
    }

    /* V57a: Pair-captured viter headers must guard exact PyTuple_Type and
     * Tuple_size == 2 on it_slot via an actual def-use guard chain before
     * entering step_bid (also checks LICM preheader if hoisted post-expand). */
    if (uses_pair) {
        const MJBlock *hb = &m->cfg->blocks[vl->header_bid];
        int has_tuple_guard = 0;
        int has_size_guard = 0;
        mj_verify_capture_pair_guards_in_block(
            hb, vl->it_slot, &has_tuple_guard, &has_size_guard);
        if (stage > MJ_VERIFY_EXPAND && (!has_tuple_guard || !has_size_guard) &&
            vl->for_w < m->nwords)
        {
            int32_t eb = m->winfo[vl->for_w].entry_block;
            if (eb >= 0 && (uint32_t)eb < nb && eb != vl->header_bid) {
                mj_verify_capture_pair_guards_in_block(
                    &m->cfg->blocks[eb], vl->it_slot, &has_tuple_guard, &has_size_guard);
            }
        }
        MJ_VERIFY_CHECK(has_tuple_guard && has_size_guard,
                        "viter[%d] (V57): pair-captured header B%d missing "
                        "def-use PyTuple_Type/Tuple_size==2 guard chain on it_slot=%d "
                        "(type=%d size=%d)",
                        vid, vl->header_bid, (int)vl->it_slot,
                        has_tuple_guard, has_size_guard);
    }

    /* V62: Retained-result target immutability for ZIP2 and ENUM. */
    if (vl->has_unpack2 &&
        (vl->kind == MJ_VITER_ZIP2 || vl->kind == MJ_VITER_ENUM))
    {
        if (vl->kind == MJ_VITER_ZIP2) {
            MJ_VERIFY_CHECK(vl->dst0_slot != vl->dst1_slot,
                            "viter[%d] (V62): ZIP2 has duplicate unpack target slot=%d",
                            vid, (int)vl->dst0_slot);
        }
        for (uint32_t u = vl->body_start_w; u < vl->done_w && u < m->nwords; ) {
            uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
            if (ulen == 0) ulen = 1;
            uint16_t uh = m->winfo[u].handler;
            if (vl->dst1_slot >= 0) {
                unsigned int acc1 = _PyIR_HomeAccessAt(
                    &m->words[u], (int)uh, vl->dst1_slot);
                MJ_VERIFY_CHECK(
                    (acc1 & IR_ACCESS_WRITE) == 0,
                    "viter[%d] (V62): %s body word w%u mutates retained dst1_slot=%d",
                    vid, vl->kind == MJ_VITER_ENUM ? "ENUM" : "ZIP2",
                    u, (int)vl->dst1_slot);
            }
            if (vl->kind == MJ_VITER_ZIP2 && vl->dst0_slot >= 0) {
                unsigned int acc0 = _PyIR_HomeAccessAt(
                    &m->words[u], (int)uh, vl->dst0_slot);
                MJ_VERIFY_CHECK(
                    (acc0 & IR_ACCESS_WRITE) == 0,
                    "viter[%d] (V62): ZIP2 body word w%u mutates retained dst0_slot=%d",
                    vid, u, (int)vl->dst0_slot);
            }
            u += ulen;
        }
    }

    uint8_t *seen = PyMem_RawCalloc(nb, 1);
    uint32_t *queue = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (seen == NULL || queue == NULL) {
        PyMem_RawFree(seen);
        PyMem_RawFree(queue);
        return;
    }
    uint32_t qh = 0, qt = 0;
    if (vl->body_entry_bid != vl->header_bid &&
        vl->body_entry_bid != vl->done_bid &&
        m->cfg->blocks[vl->body_entry_bid].viter_mat_id != vid)
    {
        seen[vl->body_entry_bid] = 1;
        queue[qt++] = (uint32_t)vl->body_entry_bid;
    }
    /* V59: Also seed the post-tag-check header-step subgraph (vl->step_bid)
     * and check header_bid's own body gate if present (V57). */
    const MJBlock *hb = &m->cfg->blocks[vl->header_bid];
    if (vl->step_bid >= 0 && (uint32_t)vl->step_bid < nb &&
        vl->step_bid != vl->header_bid && vl->step_bid != vl->done_bid &&
        m->cfg->blocks[vl->step_bid].viter_mat_id != vid && !seen[vl->step_bid])
    {
        seen[vl->step_bid] = 1;
        queue[qt++] = (uint32_t)vl->step_bid;
    }
    if (hb->has_body_gate) {
        if (!hb->has_viter_divert || hb->viter_divert_bid < 0 ||
            (uint32_t)hb->viter_divert_bid >= nb)
        {
            PyMem_RawFree(seen);
            PyMem_RawFree(queue);
            mj_verify_fail(m->code, stage, detail,
                           "viter[%d] (V57): header block B%d has body gate "
                           "without viter materialization diversion",
                           vid, vl->header_bid);
            return;
        }
        int32_t hdb = hb->viter_divert_bid;
        if (m->cfg->blocks[hdb].viter_mat_id != vid && !seen[hdb]) {
            seen[hdb] = 1;
            queue[qt++] = (uint32_t)hdb;
        }
    }
    MJVerifyViterCtx vctx = {
        .m = m,
        .vl = vl,
        .vid = vid,
        .nb = nb,
        .seen = seen,
        .queue = queue,
        .qt = &qt,
        .bad_from = -1,
        .bad_to = -1,
        .bad_kind = 0,
    };
    while (qh < qt) {
        uint32_t bi = queue[qh++];
        const MJBlock *b = &m->cfg->blocks[bi];
        if (b->term == MJ_TERM_EXIT_INTERPRET ||
            b->term == MJ_TERM_EXIT_MISS)
        {
            continue;
        }
        if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords &&
            m->winfo[b->py_word].handler == ROP_HANDLER_IterClose_Retire &&
            (int)IR_A(m->words[b->py_word]) == vl->it_slot)
        {
            continue;
        }
        /* V57b: Every body gate inside a live virtual region must route
         * diversion through a viter materialization trampoline. */
        if (b->has_body_gate &&
            (!b->has_viter_divert || b->viter_divert_bid < 0 ||
             (uint32_t)b->viter_divert_bid >= nb))
        {
            PyMem_RawFree(seen);
            PyMem_RawFree(queue);
            mj_verify_fail(m->code, stage, detail,
                           "viter[%d] (V57): live virtual region block B%u has "
                           "body gate without viter materialization diversion",
                           vid, bi);
            return;
        }
        /* V59: Always traverse _PyMethodOpt_BlockForEachEdge including on
         * EXIT_DISPATCH, EXIT_RAISE, and EXIT_REDIRECT blocks. */
        _PyMethodCfg_ForEachEdge(m, jit_block_id((int32_t)b->id), mj_verify_viter_edge_cb, &vctx);
        if (vctx.bad_to >= 0) {
            vctx.bad_from = (int32_t)bi;
            break;
        }
    }
    if (vctx.bad_from >= 0) {
        int32_t bf = vctx.bad_from, bt = vctx.bad_to;
        uint8_t bk = vctx.bad_kind;
        PyMem_RawFree(seen);
        PyMem_RawFree(queue);
        mj_verify_fail(m->code, stage, detail,
                       "viter[%d] (V55/V59): live virtual region block B%d has "
                       "unmaterialized edge (kind=%u) to interpreter exit B%d",
                       vid, bf, (unsigned)bk, bt);
        return;
    }
    mj_verify_viter_region_masks(m, vid, vl, queue, qt, stage, detail);
    PyMem_RawFree(seen);
    PyMem_RawFree(queue);
}

static void
mj_verify_region_table(const MJMethod *m, MJVerifyStage stage,
                       const char *detail)
{
    if (stage == MJ_VERIFY_PASS || stage == MJ_VERIFY_OPT) {
        MJ_VERIFY_CHECK(m->cfg->regions.synced != 0,
                        "MJRegion: region table not synced at pass/opt verify");
    }
    if (!m->cfg->regions.synced || stage == MJ_VERIFY_PRE_CODEGEN) {
        return;
    }
    uint32_t nb = m->cfg->nblocks;
    const MJRegionTable *rt = &m->cfg->regions;
    MJ_VERIFY_CHECK(rt->viter_seal_pending == 0,
                    "MJRegion: unsealed pending viter exits at verify");
    MJ_VERIFY_CHECK(rt->lease_seal_pending == 0,
                    "MJRegion: unsealed pending lease exits at verify");
    MJ_VERIFY_CHECK(rt->block_cap >= nb,
                    "MJRegion: block_cap=%u < nblocks=%u",
                    rt->block_cap, nb);
    MJ_VERIFY_CHECK(rt->nregions <= MJ_REGION_TABLE_CAP,
                    "MJRegion: nregions=%u exceeds MJ_REGION_TABLE_CAP",
                    rt->nregions);
    for (uint32_t i = 0; i < rt->nregions && i < MJ_REGION_TABLE_CAP; i++) {
        const MJRegion *r = &rt->items[i];
        MJ_VERIFY_CHECK(r->entry_bid >= 0 && (uint32_t)r->entry_bid < nb,
                        "MJRegion[%u]: entry_bid=%d out of range [0,%u)",
                        i, r->entry_bid, nb);
        MJ_VERIFY_CHECK(r->done_bid == -1 ||
                        (r->done_bid >= 0 && (uint32_t)r->done_bid < nb),
                        "MJRegion[%u]: done_bid=%d out of range",
                        i, r->done_bid);
        MJ_VERIFY_CHECK(r->parent == -1 ||
                        (r->parent >= 0 && (uint32_t)r->parent < rt->nregions &&
                         (uint32_t)r->parent != i),
                        "MJRegion[%u]: invalid parent=%d (nregions=%u)",
                        i, (int)r->parent, rt->nregions);
        if (r->kind == MJ_REGION_VITER) {
            MJ_VERIFY_CHECK(r->data < (uint32_t)m->regions.nviter_loops &&
                            r->bit == (uint8_t)r->data,
                            "MJRegion[%u]: viter metadata mismatch (bit=%u data=%u)",
                            i, (unsigned)r->bit, r->data);
        }
    }
    for (int vid = 0; vid < m->regions.nviter_loops; vid++) {
        if (!m->regions.viters[vid].expanded || m->regions.viters[vid].body_entry_bid < 0) {
            continue;
        }
        int found = 0;
        for (uint32_t i = 0; i < rt->nregions && i < MJ_REGION_TABLE_CAP; i++) {
            if (rt->items[i].kind == MJ_REGION_VITER &&
                rt->items[i].bit == (uint8_t)vid)
            {
                found = 1;
                break;
            }
        }
        MJ_VERIFY_CHECK(found,
                        "MJRegion: expanded viter[%d] missing MJRegion descriptor",
                        vid);
    }
}

/* Rule V51 & V55: verify expanded virtual-iterator loops never transition from
 * their header, body_entry_bid, or any reachable block in the live virtual
 * region directly to an unlowered interpreter exit without materialization. */
static void
mj_verify_virtual_iters(const MJMethod *m, MJVerifyStage stage,
                        const char *detail)
{
    uint32_t nb = m->cfg->nblocks;
    for (int vid = 0; vid < m->regions.nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->regions.viters[vid];
        if (!vl->expanded) {
            continue;
        }
        MJ_VERIFY_CHECK(vl->header_bid >= 0 && (uint32_t)vl->header_bid < nb,
                        "viter[%d] (V51): header_bid=%d out of range [0,%u)",
                        vid, vl->header_bid, nb);
        MJ_VERIFY_CHECK(vl->body_entry_bid >= 0 && (uint32_t)vl->body_entry_bid < nb,
                        "viter[%d] (V51): body_entry_bid=%d out of range [0,%u)",
                        vid, vl->body_entry_bid, nb);
        MJTermKind body_term = m->cfg->blocks[vl->body_entry_bid].term;
        MJ_VERIFY_CHECK(body_term != MJ_TERM_EXIT_INTERPRET &&
                        body_term != MJ_TERM_EXIT_MISS,
                        "viter[%d] (V51): body_entry_bid=B%d is unmaterialized "
                        "interpreter exit (term=%d)",
                        vid, vl->body_entry_bid, (int)body_term);
        const MJBlock *hb = &m->cfg->blocks[vl->header_bid];
        int hnsucc = _PyMethodCfg_TermNSucc(m, jit_block_id((int32_t)hb->id));
        for (int si = 0; si < hnsucc; si++) {
            int32_t hs = hb->succ[si];
            if (hs < 0 || (uint32_t)hs >= nb || hs == vl->done_bid) {
                continue;
            }
            MJTermKind hst = m->cfg->blocks[hs].term;
            MJ_VERIFY_CHECK(hst != MJ_TERM_EXIT_INTERPRET &&
                            hst != MJ_TERM_EXIT_MISS,
                            "viter[%d] (V51): header B%d succ[%d]=B%d transitions "
                            "directly to interpreter exit without materialization",
                            vid, vl->header_bid, si, hs);
        }
        mj_verify_viter_region_v55(m, vid, vl, stage, detail);
    }
}

/* Rule 44 & Rule 48 (V48): backward fixed-point must_raise[] over reachable
 * blocks (including MJ_TERM_CASES).  Any block whose every exit (guards +
 * terminator successors) must reach MJ_TERM_EXIT_RAISE runs with an active
 * exception and must never contain a draining own.Close. */
static inline int
mj_verify_target_must_raise(const MJMethod *m, const uint8_t *must_raise,
                            int32_t raw)
{
    if (mj_raw_is_exit(raw)) {
        MJExitId eid = mj_raw_to_exit(raw);
        return eid.v < m->cfg->exits.n &&
               m->cfg->exits.items[eid.v].kind == MJ_EXIT_RAISE;
    }
    return raw >= 0 && (uint32_t)raw < m->cfg->nblocks && must_raise[raw];
}

static void
mj_verify_must_raise(const MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
                     MJVerifyStage stage, const char *detail)
{
    uint32_t nb = m->cfg->nblocks;
    assert(reach_nb == nb);
    (void)reach_nb;
    uint8_t *must_raise = PyMem_RawCalloc(nb, 1);
    if (must_raise == NULL) {
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return;
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reach[bi] && m->cfg->blocks[bi].term == MJ_TERM_EXIT_RAISE) {
            must_raise[bi] = 1;
        }
    }
    int mr_changed = 1;
    while (mr_changed) {
        mr_changed = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reach[bi] || must_raise[bi]) {
                continue;
            }
            const MJBlock *b = &m->cfg->blocks[bi];
            int term_raises = 0;
            if (b->term == MJ_TERM_JUMP &&
                mj_verify_target_must_raise(m, must_raise, b->succ[0])) {
                term_raises = 1;
            }
            else if (b->term == MJ_TERM_BRANCH &&
                     mj_verify_target_must_raise(m, must_raise, b->succ[0]) &&
                     mj_verify_target_must_raise(m, must_raise, b->succ[1])) {
                term_raises = 1;
            }
            else if (b->term == MJ_TERM_CASES && b->u.cases.ncases > 0) {
                int all_cases_raise = 1;
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    if (!mj_verify_target_must_raise(m, must_raise, b->succ[ci])) {
                        all_cases_raise = 0;
                        break;
                    }
                }
                term_raises = all_cases_raise;
            }
            if (!term_raises) {
                continue;
            }
            int guards_ok = 1;
            for (uint16_t g = 0; g < b->nguards; g++) {
                int32_t gt = b->guard_targets[g];
                if (!mj_verify_target_must_raise(m, must_raise, gt)) {
                    guards_ok = 0;
                    break;
                }
            }
            if (guards_ok) {
                must_raise[bi] = 1;
                mr_changed = 1;
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!must_raise[bi]) {
            continue;
        }
        const MJBlock *b = &m->cfg->blocks[bi];
        const _PyJitIR *ir = b->ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_own_Close) {
                MJ_VERIFY_CHECK(mj_ins_close_is_nodrain(ins),
                                "B%u %%%u: draining own.Close (imm=%lld) in must_raise block",
                                bi, k, (long long)ins->imm);
            }
        }
    }
    PyMem_RawFree(must_raise);
}

/* ---- Rule V67: Forward 1-bit `drain_pending` CFG dataflow verifier ---- */

static int
mj_verify_ref_is_pending_fin_mask(const _PyJitIR *ir, _PyJitRef r)
{
    if (r >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_thread_Load &&
        ins->field == _PyJIT_FIELD_Thread_eval_breaker)
    {
        return 1;
    }
    if (ins->op == _PyJIT_OP_arith_And && ins->nargs == 2) {
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        for (int side = 0; side < 2; side++) {
            _PyJitRef brk = a[side];
            _PyJitRef msk = a[1 - side];
            if (brk < r && msk < r &&
                ir->ins[brk].op == _PyJIT_OP_thread_Load &&
                ir->ins[brk].field == _PyJIT_FIELD_Thread_eval_breaker &&
                ir->ins[msk].op == _PyJIT_OP_core_Const &&
                (ir->ins[msk].imm & (int64_t)_PY_FINALIZERS_PENDING_BIT) != 0)
            {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_verify_ref_is_zero_const(const _PyJitIR *ir, _PyJitRef r)
{
    return r < ir->nins && ir->ins[r].op == _PyJIT_OP_core_Const &&
           ir->ins[r].imm == 0;
}

static int
mj_verify_cond_tests_finalizers_pending(const _PyJitIR *ir, _PyJitRef cond,
                                        int *out_true_means_clean, int depth)
{
    if (depth > 4 || cond >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
    if ((ci->op == _PyJIT_OP_arith_Eq || ci->op == _PyJIT_OP_arith_Ne) &&
        ci->nargs == 2)
    {
        for (int side = 0; side < 2; side++) {
            _PyJitRef lhs = ca[side];
            _PyJitRef rhs = ca[1 - side];
            if (lhs >= cond || rhs >= cond ||
                !mj_verify_ref_is_zero_const(ir, rhs))
            {
                continue;
            }
            if (mj_verify_ref_is_pending_fin_mask(ir, lhs)) {
                *out_true_means_clean = (ci->op == _PyJIT_OP_arith_Eq) ? 1 : 0;
                return 1;
            }
            if (ci->op == _PyJIT_OP_arith_Eq) {
                int sub_clean = 0;
                if (mj_verify_cond_tests_finalizers_pending(
                        ir, lhs, &sub_clean, depth + 1))
                {
                    *out_true_means_clean = !sub_clean;
                    return 1;
                }
            }
        }
        return 0;
    }
    if (ci->op == _PyJIT_OP_arith_And && ci->nargs == 2) {
        int sub_clean = 0;
        if ((ca[0] < cond &&
             mj_verify_cond_tests_finalizers_pending(
                 ir, ca[0], &sub_clean, depth + 1) && sub_clean) ||
            (ca[1] < cond &&
             mj_verify_cond_tests_finalizers_pending(
                 ir, ca[1], &sub_clean, depth + 1) && sub_clean))
        {
            *out_true_means_clean = 1;
            return 1;
        }
    }
    return 0;
}

/* Recognize a branchless _PyMethodInline_GuardNotDying refcnt guard:
 * core.Guard(arith.LtU(Const(>=1), mem.Load32(safe_obj, ob_refcnt)))
 * where safe_obj derives from val.AsObject(vref) (possibly masked with
 * &_Py_NoneStruct for uncounted values). */
static int
mj_verify_safe_obj_matches_val(const _PyJitIR *ir, _PyJitRef p,
                               _PyJitRef limit, _PyJitRef vref, int depth)
{
    if (depth > 4 || p >= limit) {
        return 0;
    }
    if (mj_verify_ref_matches_val(ir, p, limit, vref)) {
        return 1;
    }
    const _PyJitIns *pi = &ir->ins[p];
    if (pi->op == _PyJIT_OP_arith_Xor && pi->nargs == 2) {
        const _PyJitRef *pa = _PyJitIR_Operands(ir, pi);
        if (mj_verify_ref_matches_val(ir, pa[0], p, vref) ||
            mj_verify_ref_matches_val(ir, pa[1], p, vref))
        {
            return 1;
        }
    }
    return 0;
}

static int
mj_verify_guard_proves_not_dying(const _PyJitIR *ir, uint32_t j,
                                 _PyJitRef vref)
{
    const _PyJitIns *gi = &ir->ins[j];
    if (gi->op != _PyJIT_OP_core_Guard || gi->nargs < 1) {
        return 0;
    }
    _PyJitRef cond = _PyJitIR_Operands(ir, gi)[0];
    if (cond >= j || ir->ins[cond].op != _PyJIT_OP_arith_LtU ||
        ir->ins[cond].nargs != 2)
    {
        return 0;
    }
    const _PyJitRef *ca = _PyJitIR_Operands(ir, &ir->ins[cond]);
    _PyJitRef cmin = ca[0];
    _PyJitRef rc_ref = ca[1];
    if (cmin >= cond || rc_ref >= cond ||
        ir->ins[cmin].op != _PyJIT_OP_core_Const ||
        ir->ins[cmin].imm < 1)
    {
        return 0;
    }
    const _PyJitIns *rci = &ir->ins[rc_ref];
    if (rci->op != _PyJIT_OP_mem_Load32 || rci->nargs != 1 ||
        rci->imm != (int64_t)offsetof(PyObject, ob_refcnt))
    {
        return 0;
    }
    _PyJitRef obj_p = _PyJitIR_Operands(ir, rci)[0];
    return mj_verify_safe_obj_matches_val(ir, obj_p, rc_ref, vref, 0);
}

static int
mj_verify_close_guarded_not_dying(const _PyJitIR *ir, uint32_t k,
                                  _PyJitRef vref)
{
    int guarded = 0;
    for (uint32_t j = 0; j < k; j++) {
        const _PyJitIns *ji = &ir->ins[j];
        if (mj_verify_guard_proves_not_dying(ir, j, vref)) {
            guarded = 1;
            continue;
        }
        if (!guarded) {
            continue;
        }
        if (ji->op == _PyJIT_OP_own_Close) {
            if (!_PyJitClose_MayInvokeDealloc(ji)) {
                continue;
            }
            const _PyJitRef *ja = _PyJitIR_Operands(ir, ji);
            /* Another non-dying close of a distinct value cannot decrement
             * vref's refcount (a non-dying container never tp_deallocs). */
            if (ji->nargs == 1 && ja[0] != vref &&
                mj_verify_close_guarded_not_dying(ir, j, ja[0]))
            {
                continue;
            }
            guarded = 0;
        }
        else if (ji->op != _PyJIT_OP_own_DrainFence &&
                 ((_PyJit_Ops[ji->op].effects &
                   (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases)) != 0 ||
                  _PyJitOp_MayRunPython(&_PyJit_Ops[ji->op])))
        {
            guarded = 0;
        }
    }
    return guarded;
}

static int
mj_verify_close_is_finalizer_free(const MJMethod *m, MJVerifyLeafCache *lc,
                                  const MJBlock *b, uint32_t k, _PyJitRef vref)
{
    const _PyJitIns *ins = &b->ir->ins[k];
    if (!_PyJitClose_MayInvokeDealloc(ins)) {
        return 1;
    }
    if (mj_verify_safe_dealloc_operand(m, lc, b, k, vref)) {
        return 1;
    }
    return mj_verify_close_guarded_not_dying(b->ir, k, vref);
}

static int
mj_verify_cases_is_pea_pure_alloc(const MJBlock *b, int16_t *out_cls_tpl)
{
    if (out_cls_tpl != NULL) {
        *out_cls_tpl = -1;
    }
    if (b->term != MJ_TERM_CASES ||
        b->u.cases.call_op != _PyJIT_OP_call_CValue1 ||
        b->u.cases.call_nargs < 2 || b->u.cases.ncases < 1)
    {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    _PyJitRef fn_ref = b->u.cases.call_args[0];
    if (fn_ref >= ir->nins || ir->ins[fn_ref].op != _PyJIT_OP_core_Const ||
        !_PyMethodPea_IsPureAllocFn((const void *)(uintptr_t)ir->ins[fn_ref].imm))
    {
        return 0;
    }
    if (out_cls_tpl != NULL) {
        _PyJitRef tp_ref = b->u.cases.call_args[1];
        if (tp_ref < ir->nins && ir->ins[tp_ref].op == _PyJIT_OP_tpl_Load &&
            ir->ins[tp_ref].imm >= 0 && ir->ins[tp_ref].imm <= INT16_MAX)
        {
            *out_cls_tpl = (int16_t)ir->ins[tp_ref].imm;
        }
    }
    return 1;
}

typedef struct {
    int8_t kind;     /* -2 = bottom/mixed, -1 = unvisited, 0 = tpl_slot, 1 = frame_slot */
    int8_t duped;    /* 0 = alias in cls_tpl only, 1 = extra strong ref held (refcnt >= 2) */
    int16_t slot;    /* tpl_slot (kind==0) or frame_slot (kind==1) holding old_cls */
    int16_t cls_tpl; /* tpl_slot carrying cls_ptr across EmitAllocSlotsInit (-1 if none) */
} MJVerifyAllocCls;

static inline MJVerifyAllocCls
mj_verify_alloc_cls_bottom(void)
{
    return (MJVerifyAllocCls){-2, 0, -1, -1};
}

static inline int
mj_verify_alloc_cls_eq(MJVerifyAllocCls a, MJVerifyAllocCls b)
{
    return a.kind == b.kind && a.duped == b.duped &&
           a.slot == b.slot && a.cls_tpl == b.cls_tpl;
}

static _PyJitRef
mj_verify_unwrap_dup(const _PyJitIR *ir, _PyJitRef ref)
{
    for (int hop = 0; hop < 4 && ref < ir->nins; hop++) {
        if (ir->ins[ref].op == _PyJIT_OP_own_Dup && ir->ins[ref].nargs == 1) {
            ref = _PyJitIR_Operands(ir, &ir->ins[ref])[0];
        }
        else {
            break;
        }
    }
    return ref;
}

static int
mj_verify_frame_slot_untouched_after(const _PyJitIR *ir, uint32_t after_k,
                                     int64_t slot)
{
    for (uint32_t k = after_k + 1u; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (ins->op == _PyJIT_OP_frame_WriteSlot) {
            if (ins->nargs != 2 || ins->imm < 0 || ins->imm == slot) {
                return 0;
            }
        }
        if ((info->effects & _PyJIT_EFFECT_runs_python) != 0 ||
            _PyJitOp_MayRunPython(info))
        {
            return 0;
        }
    }
    return 1;
}

static int
mj_verify_tpl_slot_untouched_after(const _PyJitIR *ir, uint32_t after_k,
                                   int64_t slot)
{
    for (uint32_t k = after_k + 1u; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->imm == slot) {
            return 0;
        }
    }
    return 1;
}

/* Trace a class pointer `cls_ref` (typically `val.AsObject(fn_word)`) back to
 * the frame slot or tpl slot that still holds the same value at the end of
 * `ir`. Used by V67 to recognize the non-dying `own.Close` of `old_cls` right
 * after `MJ_TERM_ALLOC_INIT` (or its lowered `call.AllocInit` /
 * `_PyMethodSpecial_EmitAllocSlotsInit` sequences). */
static int
mj_verify_trace_cls_slot(const _PyJitIR *ir, _PyJitRef cls_ref,
                         int prefer_frame_slot, int skip_tpl_slot,
                         MJVerifyAllocCls *out)
{
    if (cls_ref >= ir->nins) {
        return 0;
    }
    _PyJitRef src = cls_ref;
    if (ir->ins[src].op == _PyJIT_OP_val_AsObject && ir->ins[src].nargs == 1) {
        src = _PyJitIR_Operands(ir, &ir->ins[src])[0];
    }
    if (src >= ir->nins) {
        return 0;
    }
    _PyJitRef src_root = mj_verify_unwrap_dup(ir, src);

    if (prefer_frame_slot >= 0 && prefer_frame_slot <= INT16_MAX) {
        for (uint32_t k = ir->nins; k-- > 0;) {
            const _PyJitIns *ins = &ir->ins[k];
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (ins->op == _PyJIT_OP_frame_WriteSlot) {
                if (ins->nargs != 2 || ins->imm < 0) {
                    break;
                }
                if (ins->imm == (int64_t)prefer_frame_slot) {
                    _PyJitRef v = _PyJitIR_Operands(ir, ins)[1];
                    if (v == src || mj_verify_unwrap_dup(ir, v) == src_root) {
                        *out = (MJVerifyAllocCls){1, 0, (int16_t)prefer_frame_slot, -1};
                        return 1;
                    }
                    break;
                }
            }
            if (ins->op == _PyJIT_OP_frame_LoadSlot && ins->nargs == 1 &&
                ins->imm == (int64_t)prefer_frame_slot &&
                (k == src || k == src_root))
            {
                *out = (MJVerifyAllocCls){1, 0, (int16_t)prefer_frame_slot, -1};
                return 1;
            }
            if ((info->effects & _PyJIT_EFFECT_runs_python) != 0 ||
                _PyJitOp_MayRunPython(info))
            {
                break;
            }
        }
    }

    if (ir->ins[src].op == _PyJIT_OP_frame_LoadSlot &&
        ir->ins[src].nargs == 1 &&
        ir->ins[src].imm >= 0 && ir->ins[src].imm <= INT16_MAX &&
        mj_verify_frame_slot_untouched_after(ir, src, ir->ins[src].imm))
    {
        *out = (MJVerifyAllocCls){1, 0, (int16_t)ir->ins[src].imm, -1};
        return 1;
    }
    if (ir->ins[src].op == _PyJIT_OP_tpl_Load &&
        ir->ins[src].imm >= 0 && ir->ins[src].imm <= INT16_MAX &&
        ir->ins[src].imm != (int64_t)skip_tpl_slot &&
        mj_verify_tpl_slot_untouched_after(ir, src, ir->ins[src].imm))
    {
        *out = (MJVerifyAllocCls){0, 0, (int16_t)ir->ins[src].imm, -1};
        return 1;
    }

    int saw_python = 0;
    int saw_indexed_write = 0;
    for (uint32_t k = ir->nins; k-- > 0;) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            ins->imm >= 0 && ins->imm <= INT16_MAX &&
            ins->imm != (int64_t)skip_tpl_slot)
        {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if ((v == src || mj_verify_unwrap_dup(ir, v) == src_root) &&
                mj_verify_tpl_slot_untouched_after(ir, k, ins->imm))
            {
                *out = (MJVerifyAllocCls){0, 0, (int16_t)ins->imm, -1};
                return 1;
            }
        }
        if (!saw_python && !saw_indexed_write &&
            ins->op == _PyJIT_OP_frame_WriteSlot)
        {
            if (ins->nargs != 2 || ins->imm < 0) {
                saw_indexed_write = 1;
            }
            else if (ins->imm <= INT16_MAX) {
                _PyJitRef v = _PyJitIR_Operands(ir, ins)[1];
                if ((v == src || mj_verify_unwrap_dup(ir, v) == src_root) &&
                    mj_verify_frame_slot_untouched_after(ir, k, ins->imm))
                {
                    *out = (MJVerifyAllocCls){1, 0, (int16_t)ins->imm, -1};
                    return 1;
                }
            }
        }
        if ((info->effects & _PyJIT_EFFECT_runs_python) != 0 ||
            _PyJitOp_MayRunPython(info))
        {
            saw_python = 1;
        }
    }
    return 0;
}

static void
mj_verify_alloc_cls_meet(MJVerifyAllocCls *alloc_cls_in, uint32_t u,
                         MJVerifyAllocCls val, uint32_t nb,
                         uint8_t *in_q, uint32_t *wq,
                         uint32_t *wqt, uint32_t *qcount)
{
    if (alloc_cls_in[u].kind == -2) {
        return;
    }
    int changed = 0;
    if (alloc_cls_in[u].kind == -1) {
        alloc_cls_in[u] = val;
        changed = 1;
    }
    else if (!mj_verify_alloc_cls_eq(alloc_cls_in[u], val)) {
        alloc_cls_in[u] = mj_verify_alloc_cls_bottom();
        changed = 1;
    }
    if (changed && !in_q[u]) {
        in_q[u] = 1;
        wq[*wqt] = u;
        *wqt = (*wqt + 1u == nb) ? 0u : *wqt + 1u;
        (*qcount)++;
    }
}

static int
mj_verify_block_keeps_alloc_cls(const _PyJitIR *ir, MJVerifyAllocCls in,
                                MJVerifyAllocCls *out)
{
    MJVerifyAllocCls cur = in;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (cur.duped == 0 && cur.cls_tpl >= 0) {
            if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
                _PyJitRef a = _PyJitIR_Operands(ir, ins)[0];
                if (a < k && ir->ins[a].op == _PyJIT_OP_val_FromObject &&
                    ir->ins[a].nargs == 1)
                {
                    a = _PyJitIR_Operands(ir, &ir->ins[a])[0];
                }
                if (a < k && ir->ins[a].op == _PyJIT_OP_tpl_Load &&
                    ir->ins[a].imm == (int64_t)cur.cls_tpl)
                {
                    cur.duped = 1;
                    cur.cls_tpl = -1;
                    continue;
                }
            }
            if (ins->op == _PyJIT_OP_tpl_Store &&
                ins->imm == (int64_t)cur.cls_tpl)
            {
                return 0;
            }
        }
        if (cur.kind == 0 && ins->op == _PyJIT_OP_tpl_Store &&
            ins->imm == (int64_t)cur.slot)
        {
            return 0;
        }
        if (cur.kind == 1 && ins->op == _PyJIT_OP_frame_WriteSlot &&
            (ins->nargs != 2 || ins->imm < 0 || ins->imm == (int64_t)cur.slot))
        {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close ||
            ins->op == _PyJIT_OP_own_CloseCompletedReceiver ||
            (info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_releases)) != 0 ||
            _PyJitOp_MayRunPython(info))
        {
            return 0;
        }
    }
    *out = cur;
    return 1;
}

static inline int
mj_verify_alloc_cls_written_at(MJVerifyAllocCls cls, const _PyJitIns *ins)
{
    if (cls.kind == 0) {
        return ins->op == _PyJIT_OP_tpl_Store && ins->imm == (int64_t)cls.slot;
    }
    if (cls.kind == 1) {
        return ins->op == _PyJIT_OP_frame_WriteSlot &&
               (ins->nargs != 2 || ins->imm < 0 || ins->imm == (int64_t)cls.slot);
    }
    return 0;
}

static inline int
mj_verify_matches_live_alloc_cls(MJVerifyAllocCls cls, const _PyJitIR *ir,
                                 uint32_t k, _PyJitRef arg,
                                 uint32_t pa_cls_store_k)
{
    if (cls.kind < 0 || arg >= k || arg >= pa_cls_store_k) {
        return 0;
    }
    if (cls.kind == 0) {
        return ir->ins[arg].op == _PyJIT_OP_tpl_Load &&
               ir->ins[arg].imm == (int64_t)cls.slot;
    }
    return ir->ins[arg].op == _PyJIT_OP_frame_LoadSlot &&
           ir->ins[arg].nargs == 1 &&
           ir->ins[arg].imm == (int64_t)cls.slot;
}

static int
mj_verify_find_branch_cls_store(const MJMethod *m, const MJBlock *b,
                                MJVerifyAllocCls *out)
{
    const _PyJitIR *ir = b->ir;
    int prefer = (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords)
                     ? (int)IR_B(m->words[(uint32_t)b->py_word])
                     : -1;
    for (uint32_t k = ir->nins; k-- > 0;) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs == 1 &&
            ins->imm >= 0 && ins->imm <= INT16_MAX)
        {
            _PyJitRef v = _PyJitIR_Operands(ir, ins)[0];
            if (v < k && ir->ins[v].op == _PyJIT_OP_val_AsObject &&
                mj_verify_tpl_slot_untouched_after(ir, k, ins->imm))
            {
                MJVerifyAllocCls traced;
                if (mj_verify_trace_cls_slot(ir, v, prefer, (int)ins->imm,
                                             &traced))
                {
                    traced.duped = 0;
                    traced.cls_tpl = (int16_t)ins->imm;
                    *out = traced;
                    return 1;
                }
            }
        }
        if ((info->effects & _PyJIT_EFFECT_runs_python) != 0 ||
            _PyJitOp_MayRunPython(info))
        {
            break;
        }
    }
    return 0;
}

static int
mj_verify_cases_word_fn_slot(const MJMethod *m, const MJBlock *b)
{
    if (b->u.cases.call_nargs < 4 || m->words == NULL) {
        return -1;
    }
    const _PyJitIR *ir = b->ir;
    _PyJitRef wref = b->u.cases.call_args[3];
    if (wref >= ir->nins || ir->ins[wref].op != _PyJIT_OP_core_Const) {
        return -1;
    }
    uintptr_t p = (uintptr_t)ir->ins[wref].imm;
    uintptr_t base = (uintptr_t)m->words;
    uintptr_t end = base + (uintptr_t)m->nwords * sizeof(_PyIRWord);
    if (p < base || p >= end || ((p - base) % sizeof(_PyIRWord)) != 0) {
        return -1;
    }
    uint32_t wi = (uint32_t)((p - base) / sizeof(_PyIRWord));
    return (int)IR_B(m->words[wi]);
}

static void
mj_verify_alloc_cls_transfer(const MJMethod *m, const MJBlock *b,
                             MJVerifyAllocCls in_c,
                             MJVerifyAllocCls *out_succ0,
                             MJVerifyAllocCls *out_other)
{
    MJVerifyAllocCls cls_bot = mj_verify_alloc_cls_bottom();
    *out_succ0 = cls_bot;
    *out_other = cls_bot;
    const _PyJitIR *ir = b->ir;
    int16_t pa_tpl = -1;
    if (mj_verify_cases_is_pea_pure_alloc(b, &pa_tpl)) {
        if (pa_tpl >= 0) {
            *out_succ0 = (MJVerifyAllocCls){0, 1, pa_tpl, -1};
        }
        return;
    }
    if (b->term == MJ_TERM_ALLOC_INIT) {
        int prefer = (b->u.alloc_init.word < m->nwords)
                         ? (int)IR_B(m->words[b->u.alloc_init.word])
                         : -1;
        MJVerifyAllocCls traced;
        if (mj_verify_trace_cls_slot(ir, b->u.alloc_init.cls, prefer, -1,
                                     &traced))
        {
            traced.duped = 1;
            traced.cls_tpl = -1;
            *out_succ0 = traced;
        }
        return;
    }
    if (b->term == MJ_TERM_CASES &&
        b->u.cases.call_op == _PyJIT_OP_call_AllocInit &&
        b->u.cases.call_nargs >= 3)
    {
        _PyJitRef cls_ref = b->u.cases.call_args[2];
        MJVerifyAllocCls kept;
        if (in_c.kind >= 0 && in_c.duped == 0 && in_c.cls_tpl >= 0 &&
            cls_ref < ir->nins &&
            ir->ins[cls_ref].op == _PyJIT_OP_tpl_Load &&
            ir->ins[cls_ref].imm == (int64_t)in_c.cls_tpl &&
            mj_verify_block_keeps_alloc_cls(ir, in_c, &kept))
        {
            kept.duped = 1;
            kept.cls_tpl = -1;
            *out_succ0 = kept;
            return;
        }
        MJVerifyAllocCls traced;
        int prefer = mj_verify_cases_word_fn_slot(m, b);
        if (mj_verify_trace_cls_slot(ir, cls_ref, prefer, -1, &traced)) {
            traced.duped = 1;
            traced.cls_tpl = -1;
            *out_succ0 = traced;
        }
        return;
    }
    if (b->term == MJ_TERM_BRANCH || b->term == MJ_TERM_JUMP) {
        MJVerifyAllocCls kept;
        if (in_c.kind >= 0 &&
            mj_verify_block_keeps_alloc_cls(ir, in_c, &kept) &&
            kept.duped == 1)
        {
            *out_succ0 = kept;
            *out_other = kept;
            return;
        }
        if (b->term == MJ_TERM_BRANCH) {
            MJVerifyAllocCls aliased;
            if (mj_verify_find_branch_cls_store(m, b, &aliased)) {
                *out_succ0 = aliased;
                *out_other = aliased;
            }
        }
    }
}

static void
mj_verify_compute_alloc_cls_in(const MJMethod *m, const uint8_t *reach,
                               const uint8_t *is_ext_entry, uint32_t nb,
                               MJVerifyAllocCls *alloc_cls_in,
                               uint8_t *in_q, uint32_t *wq)
{
    MJVerifyAllocCls cls_bot = mj_verify_alloc_cls_bottom();
    MJVerifyAllocCls cls_top = {-1, 0, -1, -1};
    uint32_t wqh = 0, wqt = 0, qcount = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (is_ext_entry[bi]) {
            alloc_cls_in[bi] = cls_bot;
            in_q[bi] = 1;
            wq[wqt] = bi;
            wqt = (wqt + 1u == nb) ? 0u : wqt + 1u;
            qcount++;
        }
        else {
            alloc_cls_in[bi] = cls_top;
        }
    }
    while (qcount > 0) {
        uint32_t bi = wq[wqh];
        wqh = (wqh + 1u == nb) ? 0u : wqh + 1u;
        qcount--;
        in_q[bi] = 0;
        if (!reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->cfg->blocks[bi];
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t gt = b->guard_targets[g];
            if (gt >= 0 && (uint32_t)gt < nb) {
                mj_verify_alloc_cls_meet(alloc_cls_in, (uint32_t)gt, cls_bot,
                                         nb, in_q, wq, &wqt, &qcount);
            }
        }
        int32_t extras[MJ_AUX_COUNT];
        (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), extras);
        for (int ei = 0; ei < MJ_AUX_COUNT; ei++) {
            if (extras[ei] >= 0 && (uint32_t)extras[ei] < nb) {
                mj_verify_alloc_cls_meet(alloc_cls_in, (uint32_t)extras[ei],
                                         cls_bot, nb, in_q, wq, &wqt, &qcount);
            }
        }
        MJVerifyAllocCls succ0_val, succ_other_val;
        mj_verify_alloc_cls_transfer(m, b, alloc_cls_in[bi],
                                     &succ0_val, &succ_other_val);
        int nsucc = _PyMethodCfg_TermNSucc(m, jit_block_id((int32_t)b->id));
        for (int si = 0; si < nsucc; si++) {
            int32_t tgt = b->succ[si];
            if (tgt >= 0 && (uint32_t)tgt < nb) {
                mj_verify_alloc_cls_meet(
                    alloc_cls_in, (uint32_t)tgt,
                    (si == 0) ? succ0_val : succ_other_val,
                    nb, in_q, wq, &wqt, &qcount);
            }
        }
    }
}

typedef struct {
    const MJMethod *m;
    MJVerifyLeafCache *lc;
    const uint8_t *is_ext_entry;
    const MJVerifyAllocCls *alloc_cls_in;
    MJVerifyStage stage;
    const char *detail;
    uint32_t nb;
    int8_t *drain_in;
    uint32_t *pend_bi;
    uint32_t *pend_k;
    uint8_t *in_q;
    uint32_t *wq;
    uint32_t wqh;
    uint32_t wqt;
    uint32_t qcount;
    int check_mode; /* 0 = fixpoint, 1 = verify assertions, 2 = collect st==1 edges */
    uint32_t *edge_targets;
    uint32_t edge_cap;
    uint32_t nedge_targets;
} MJVerifyDrainCtx;

static void
mj_verify_drain_edge(MJVerifyDrainCtx *ctx, uint32_t from_bi,
                     const char *edge_kind, int32_t tgt, int8_t st,
                     uint32_t src_bi, uint32_t src_k)
{
    const MJMethod *m = ctx->m;
    MJVerifyStage stage = ctx->stage;
    const char *detail = ctx->detail;
    if (mj_raw_is_exit(tgt)) {
        MJExitId eid = mj_raw_to_exit(tgt);
        MJ_VERIFY_CHECK(eid.v < m->cfg->exits.n,
                        "B%u %s -> E%u (V67): exit id out of range [0,%u)",
                        from_bi, edge_kind, eid.v, m->cfg->exits.n);
        if (ctx->check_mode == 1 && st == 1) {
            const MJExitAction *act = &m->cfg->exits.items[eid.v];
            MJ_VERIFY_CHECK(
                act->kind == MJ_EXIT_RAISE,
                "B%u %s -> E%u (V67): exit kind %u reached with drain_pending=1 (from B%u %%%u)",
                from_bi, edge_kind, eid.v, (unsigned)act->kind, src_bi, src_k);
        }
        return;
    }
    if (tgt < 0) {
        return;
    }
    MJ_VERIFY_CHECK((uint32_t)tgt < ctx->nb,
                    "B%u %s -> B%d (V67): target out of range",
                    from_bi, edge_kind, tgt);
    uint32_t u = (uint32_t)tgt;
    if (ctx->check_mode == 2) {
        if (st == 1 && ctx->nedge_targets < ctx->edge_cap) {
            ctx->edge_targets[ctx->nedge_targets++] = u;
        }
        return;
    }
    if (ctx->check_mode == 1) {
        if (st == 1) {
            MJ_VERIFY_CHECK(
                !ctx->is_ext_entry[u],
                "B%u %s -> B%u (V67): enters external entry with drain_pending=1 (from B%u %%%u)",
                from_bi, edge_kind, u, src_bi, src_k);
        }
        return;
    }
    /* Fixpoint mode: forward may-be-pending (OR join). */
    int changed = 0;
    if (ctx->drain_in[u] < 0) {
        ctx->drain_in[u] = st;
        if (st == 1) {
            ctx->pend_bi[u] = src_bi;
            ctx->pend_k[u] = src_k;
        }
        changed = 1;
    }
    else if (st == 1 && ctx->drain_in[u] == 0) {
        ctx->drain_in[u] = 1;
        ctx->pend_bi[u] = src_bi;
        ctx->pend_k[u] = src_k;
        changed = 1;
    }
    if (changed && !ctx->in_q[u]) {
        ctx->in_q[u] = 1;
        ctx->wq[ctx->wqt] = u;
        ctx->wqt = (ctx->wqt + 1u == ctx->nb) ? 0u : ctx->wqt + 1u;
        ctx->qcount++;
    }
}

static void
mj_verify_drain_sim_block(MJVerifyDrainCtx *ctx, uint32_t bi)
{
    const MJMethod *m = ctx->m;
    MJVerifyStage stage = ctx->stage;
    const char *detail = ctx->detail;
    const MJBlock *b = &m->cfg->blocks[bi];
    const _PyJitIR *ir = b->ir;
    int8_t st = ctx->drain_in[bi];
    if (st < 0) {
        return;
    }
    uint32_t src_bi = ctx->pend_bi[bi];
    uint32_t src_k = ctx->pend_k[bi];
    MJVerifyAllocCls live_pa_cls = ctx->alloc_cls_in[bi];
    if (live_pa_cls.kind < 0 || !live_pa_cls.duped) {
        live_pa_cls = mj_verify_alloc_cls_bottom();
    }
    uint32_t pa_cls_store_k = UINT32_MAX;

    if (ctx->check_mode == 1 && st == 1) {
        MJ_VERIFY_CHECK(
            !b->has_body_gate,
            "B%u (V67): body-gate diversion entry reached with drain_pending=1 (from B%u %%%u)",
            bi, src_bi, src_k);
    }

    /* Fast-tuple2 return exits check _PY_FINALIZERS_PENDING_BIT in
     * _PyMethodTarget_EmitFastReturn before running any block IR (and emit no
     * body IR). */
    if (b->has_fast_ret == 2) {
        st = 0;
    }

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];

        if (ins->snap != _PyJIT_NO_SNAP) {
            if (ins->op == _PyJIT_OP_own_DrainFence) {
                /* Guard-taken (cold) edge keeps st (cold target must drain!);
                 * hot fallthrough proves finalizers empty and clears st. */
                mj_verify_drain_edge(ctx, bi, "guard",
                                     b->guard_targets[ins->snap], st,
                                     src_bi, src_k);
                st = 0;
                continue;
            }
            int true_means_clean = 0;
            int is_drain_guard = (ins->op == _PyJIT_OP_core_Guard &&
                                  ins->nargs >= 1 &&
                                  mj_verify_cond_tests_finalizers_pending(
                                      ir, args[0], &true_means_clean, 0));
            /* Guard-taken (cold) edge keeps st (so drain-guard targets must
             * actually drain!). */
            mj_verify_drain_edge(ctx, bi, "guard",
                                 b->guard_targets[ins->snap], st,
                                 src_bi, src_k);
            if (is_drain_guard && true_means_clean) {
                st = 0;
                continue;
            }
        }

        if (pa_cls_store_k == UINT32_MAX &&
            mj_verify_alloc_cls_written_at(live_pa_cls, ins))
        {
            pa_cls_store_k = k;
        }

        if (ins->op == _PyJIT_OP_frame_DrainFinalizers) {
            st = 0;
            live_pa_cls = mj_verify_alloc_cls_bottom();
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            if (mj_ins_close_is_nodrain(ins)) {
                if (ins->nargs == 1 &&
                    mj_verify_matches_live_alloc_cls(
                        live_pa_cls, ir, k, args[0], pa_cls_store_k))
                {
                    /* Freshly allocated heap instance holds a strong Py_INCREF
                     * in ob_type, so the class refcnt is >= 2. */
                    live_pa_cls = mj_verify_alloc_cls_bottom();
                    continue;
                }
                if ((st == 0 || live_pa_cls.kind >= 0) && ins->nargs == 1 &&
                    !mj_verify_close_is_finalizer_free(m, ctx->lc, b, k, args[0]))
                {
                    if (st == 0) {
                        st = 1;
                        src_bi = bi;
                        src_k = k;
                    }
                    live_pa_cls = mj_verify_alloc_cls_bottom();
                }
            }
            else {
                live_pa_cls = mj_verify_alloc_cls_bottom();
                if (ctx->check_mode == 1) {
                    MJ_VERIFY_CHECK(
                        st == 0,
                        "B%u %%%u (V67): draining own.Close while drain_pending=1 (from B%u %%%u)",
                        bi, k, src_bi, src_k);
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_CloseCompletedReceiver) {
            live_pa_cls = mj_verify_alloc_cls_bottom();
            if (st == 0) {
                st = 1;
                src_bi = bi;
                src_k = k;
            }
            continue;
        }
        if (live_pa_cls.kind >= 0 &&
            ((info->effects & (_PyJIT_EFFECT_runs_python |
                               _PyJIT_EFFECT_releases)) != 0 ||
             _PyJitOp_MayRunPython(info)))
        {
            live_pa_cls = mj_verify_alloc_cls_bottom();
        }
        if (st == 1 && ctx->check_mode == 1) {
            MJ_VERIFY_CHECK(
                !_PyJitOp_MayRunPython(info) &&
                (info->effects & (_PyJIT_EFFECT_runs_python |
                                  _PyJIT_EFFECT_polls)) == 0,
                "B%u %%%u (V67): reentrant op %s (reentry=%u) while drain_pending=1 (from B%u %%%u)",
                bi, k, info->name, (unsigned)info->reentry, src_bi, src_k);
        }
    }

    switch (b->term) {
        case MJ_TERM_JUMP: {
            int8_t edge_st = b->fast_drain_after ? 0 : st;
            mj_verify_drain_edge(ctx, bi, "jump", b->succ[0], edge_st,
                                 src_bi, src_k);
            break;
        }
        case MJ_TERM_BRANCH: {
            int true_means_clean = 0;
            if (mj_verify_cond_tests_finalizers_pending(
                    ir, b->u.branch.cond, &true_means_clean, 0))
            {
                mj_verify_drain_edge(ctx, bi, "branch.t", b->succ[0],
                                     true_means_clean ? 0 : st, src_bi, src_k);
                mj_verify_drain_edge(ctx, bi, "branch.f", b->succ[1],
                                     true_means_clean ? st : 0, src_bi, src_k);
            }
            else {
                mj_verify_drain_edge(ctx, bi, "branch.t", b->succ[0], st,
                                     src_bi, src_k);
                mj_verify_drain_edge(ctx, bi, "branch.f", b->succ[1], st,
                                     src_bi, src_k);
            }
            break;
        }
        case MJ_TERM_CASES: {
            if (st == 1 && ctx->check_mode == 1 &&
                !mj_verify_cases_is_pea_pure_alloc(b, NULL))
            {
                const _PyJitOpInfo *cinfo = &_PyJit_Ops[b->u.cases.call_op];
                MJ_VERIFY_CHECK(
                    !_PyJitOp_MayRunPython(cinfo) &&
                    (cinfo->effects & (_PyJIT_EFFECT_runs_python |
                                       _PyJIT_EFFECT_polls)) == 0,
                    "B%u (V67): CASES %s (reentry=%u) while drain_pending=1 (from B%u %%%u)",
                    bi, cinfo->name, (unsigned)cinfo->reentry, src_bi, src_k);
            }
            int8_t edge_st = b->u.cases.drain_after ? 0 : st;
            for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                mj_verify_drain_edge(ctx, bi, "cases", b->succ[ci], edge_st,
                                     src_bi, src_k);
            }
            break;
        }
        case MJ_TERM_JUMP_WARM:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
        case MJ_TERM_ALLOC_INIT: {
            if (ctx->check_mode == 1) {
                MJ_VERIFY_CHECK(
                    st == 0,
                    "B%u (V67): terminator %s forbidden while drain_pending=1 (from B%u %%%u)",
                    bi, mj_term_spec(b->term)->name, src_bi, src_k);
            }
            int nsucc = _PyMethodCfg_TermNSucc(m, jit_block_id((int32_t)b->id));
            for (int si = 0; si < nsucc; si++) {
                mj_verify_drain_edge(ctx, bi, "succ", b->succ[si], 0, 0, 0);
            }
            break;
        }
        case MJ_TERM_EXIT_RAISE:
        case MJ_TERM_GEN_RETURN:
            /* _PyEval_ProcessError and _PyMethodJit_GenReturn unconditionally
             * call _PyFinalizerQueue_DrainPending(). */
            break;
        case MJ_TERM_GEN_SUSPEND:
            if (ctx->check_mode == 1 &&
                b->u.gen_suspend.state == MJ_GEN_DIRECT_CRETURN)
            {
                MJ_VERIFY_CHECK(
                    st == 0,
                    "B%u (V67): direct GEN_SUSPEND return with drain_pending=1 (from B%u %%%u)",
                    bi, src_bi, src_k);
            }
            break;
        case MJ_TERM_MATERIALIZE: {
            if (ctx->check_mode == 1) {
                const MJMatDesc *md = b->u.materialize.desc;
                int mat_drains = (md != NULL &&
                                  (md->flags & (MJ_MAT_F_DRAIN | MJ_MAT_F_RAISE)) != 0);
                MJ_VERIFY_CHECK(
                    st == 0 || mat_drains,
                    "B%u (V67): MATERIALIZE without DRAIN/RAISE while drain_pending=1 (from B%u %%%u)",
                    bi, src_bi, src_k);
            }
            break;
        }
        case MJ_TERM_EXIT_INTERPRET:
        case MJ_TERM_EXIT_MISS:
        case MJ_TERM_EXIT_REDIRECT:
        case MJ_TERM_EXIT_DISPATCH: {
            if (ctx->check_mode == 1) {
                MJ_VERIFY_CHECK(
                    st == 0,
                    "B%u (V67): exit terminator %s reached with drain_pending=1 (from B%u %%%u)",
                    bi, mj_term_spec(b->term)->name, src_bi, src_k);
            }
            int32_t extras[MJ_AUX_COUNT];
            (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), extras);
            for (int ei = 0; ei < MJ_AUX_COUNT; ei++) {
                mj_verify_drain_edge(ctx, bi, "aux", extras[ei], 0, 0, 0);
            }
            break;
        }
        case MJ_TERM_NONE:
            Py_UNREACHABLE();
    }
}

/* Rule V67 (forward 1-bit `drain_pending` CFG dataflow verifier):
 * Proves across ALL reachable CFG edges (succ[], guard_targets[], aux_edges)
 * that any potentially-deallocating `_PyJIT_CLOSE_NODRAIN` close (or
 * `own.CloseCompletedReceiver`) is drained via `frame.DrainFinalizers`, a
 * `_PY_FINALIZERS_PENDING_BIT` guard/branch, `fast_drain_after`, `drain_after`,
 * `MJ_TERM_EXIT_RAISE`, `MJ_TERM_GEN_RETURN`, non-direct `MJ_TERM_GEN_SUSPEND`,
 * or `MJ_TERM_MATERIALIZE` with `MJ_MAT_F_DRAIN | MJ_MAT_F_RAISE` before:
 *   - any Python-reentrant op (`reentry >= _PyJIT_REENTRY_DRAINS`),
 *   - any draining `own.Close`,
 *   - any normal return / dispatch / interpret / miss / redirect exit,
 *   - any external entry / body-gate diversion, or
 *   - any loop backedge carrying `drain_pending == 1`. */
static void
mj_verify_drain_pending(const MJMethod *m, MJVerifyLeafCache *lc,
                        const uint8_t *reach, uint32_t reach_nb,
                        const uint8_t *is_ext_entry,
                        MJVerifyStage stage, const char *detail)
{
    uint32_t nb = m->cfg->nblocks;
    assert(reach_nb == nb);
    (void)reach_nb;
    int8_t *drain_in = PyMem_RawMalloc((size_t)nb);
    MJVerifyAllocCls *alloc_cls_in = PyMem_RawMalloc((size_t)nb * sizeof(MJVerifyAllocCls));
    uint32_t *pend_bi = PyMem_RawCalloc(nb, sizeof(uint32_t));
    uint32_t *pend_k = PyMem_RawCalloc(nb, sizeof(uint32_t));
    uint8_t *in_q = PyMem_RawCalloc(nb, 1);
    uint32_t *wq = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (drain_in == NULL || alloc_cls_in == NULL ||
        pend_bi == NULL || pend_k == NULL || in_q == NULL || wq == NULL)
    {
        PyMem_RawFree(drain_in);
        PyMem_RawFree(alloc_cls_in);
        PyMem_RawFree(pend_bi);
        PyMem_RawFree(pend_k);
        PyMem_RawFree(in_q);
        PyMem_RawFree(wq);
        return;
    }
    memset(drain_in, -1, (size_t)nb);
    mj_verify_compute_alloc_cls_in(m, reach, is_ext_entry, nb,
                                   alloc_cls_in, in_q, wq);

    MJVerifyDrainCtx ctx = {
        .m = m, .lc = lc, .is_ext_entry = is_ext_entry,
        .alloc_cls_in = alloc_cls_in,
        .stage = stage, .detail = detail, .nb = nb,
        .drain_in = drain_in, .pend_bi = pend_bi, .pend_k = pend_k,
        .in_q = in_q, .wq = wq,
        .wqh = 0, .wqt = 0, .qcount = 0, .check_mode = 0,
    };
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (is_ext_entry[bi]) {
            drain_in[bi] = 0;
            in_q[bi] = 1;
            wq[ctx.wqt] = bi;
            ctx.wqt = (ctx.wqt + 1u == nb) ? 0u : ctx.wqt + 1u;
            ctx.qcount++;
        }
    }

    /* 1. Forward may-be-pending fixpoint. */
    while (ctx.qcount > 0) {
        uint32_t bi = wq[ctx.wqh];
        ctx.wqh = (ctx.wqh + 1u == nb) ? 0u : ctx.wqh + 1u;
        ctx.qcount--;
        in_q[bi] = 0;
        mj_verify_drain_sim_block(&ctx, bi);
    }

    /* 2. Check all per-block invariants at converged state. */
    ctx.check_mode = 1;
    int any_pending_in = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (drain_in[bi] < 0) {
            continue;
        }
        if (drain_in[bi] == 1) {
            any_pending_in = 1;
        }
        mj_verify_drain_sim_block(&ctx, bi);
    }

    /* 3. Verify the subgraph of `drain_pending == 1` edges is acyclic (no loop
     * backedge carries drain_pending == 1 without draining). */
    if (any_pending_in) {
        uint8_t *color = PyMem_RawCalloc(nb, 1); /* 0=white, 1=gray, 2=black */
        uint32_t *stk_b = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
        uint32_t *stk_i = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
        uint32_t *adj_off = PyMem_RawMalloc(((size_t)nb + 1u) * sizeof(uint32_t));
        uint32_t edge_cap = nb * 4u + 64u;
        uint32_t *adj_tgt = PyMem_RawMalloc((size_t)edge_cap * sizeof(uint32_t));
        if (color != NULL && stk_b != NULL && stk_i != NULL &&
            adj_off != NULL && adj_tgt != NULL)
        {
            ctx.check_mode = 2;
            ctx.edge_targets = adj_tgt;
            ctx.edge_cap = edge_cap;
            ctx.nedge_targets = 0;
            for (uint32_t bi = 0; bi < nb; bi++) {
                adj_off[bi] = ctx.nedge_targets;
                if (drain_in[bi] >= 0) {
                    mj_verify_drain_sim_block(&ctx, bi);
                }
            }
            adj_off[nb] = ctx.nedge_targets;
            for (uint32_t start = 0; start < nb; start++) {
                if (color[start] != 0 || adj_off[start] == adj_off[start + 1u]) {
                    continue;
                }
                uint32_t sp = 0;
                color[start] = 1;
                stk_b[sp] = start;
                stk_i[sp] = adj_off[start];
                sp++;
                while (sp > 0) {
                    uint32_t u = stk_b[sp - 1u];
                    uint32_t ei = stk_i[sp - 1u];
                    if (ei < adj_off[u + 1u]) {
                        stk_i[sp - 1u] = ei + 1u;
                        uint32_t v = adj_tgt[ei];
                        MJ_VERIFY_CHECK(
                            color[v] != 1,
                            "B%u -> B%u (V67): loop backedge propagates drain_pending=1 without draining",
                            u, v);
                        if (color[v] == 0) {
                            color[v] = 1;
                            stk_b[sp] = v;
                            stk_i[sp] = adj_off[v];
                            sp++;
                        }
                    }
                    else {
                        color[u] = 2;
                        sp--;
                    }
                }
            }
        }
        PyMem_RawFree(color);
        PyMem_RawFree(stk_b);
        PyMem_RawFree(stk_i);
        PyMem_RawFree(adj_off);
        PyMem_RawFree(adj_tgt);
    }

    PyMem_RawFree(drain_in);
    PyMem_RawFree(alloc_cls_in);
    PyMem_RawFree(pend_bi);
    PyMem_RawFree(pend_k);
    PyMem_RawFree(in_q);
    PyMem_RawFree(wq);
}

typedef struct {
    const MJMethod *m;
    const uint8_t *is_ext_entry;
    MJVerifyStage stage;
    const char *detail;
    uint32_t nb;
    int8_t *obs_in;
    uint32_t *src_bi;
    uint32_t *src_w;
    uint8_t *in_q;
    uint32_t *wq;
    uint32_t wqh;
    uint32_t wqt;
    uint32_t qcount;
    int check_mode; /* 0 = fixpoint, 1 = verify assertions, 2 = collect st==1 edges */
    uint32_t *edge_targets;
    uint32_t edge_cap;
    uint32_t nedge_targets;
} MJVerifyObsCtx;

static uint32_t
mj_verify_term_word_v68(const MJMethod *m, const MJBlock *b)
{
    const _PyJitIR *ir = b->ir;
    if (m->loctab != NULL && ir != NULL && ir->locs != NULL && ir->nins > 0) {
        for (uint32_t k = ir->nins; k-- > 0; ) {
            JitLocId lid = ir->locs[k];
            if (lid != JIT_LOC_NONE) {
                uint32_t cw = mj_loc_root_cw(m->loctab, lid);
                if (cw < m->nwords) {
                    return cw;
                }
            }
        }
    }
    if (m->loctab != NULL && b->term_loc != JIT_LOC_NONE) {
        const JitLocEntry *e = _PyJitLocTable_Get(m->loctab, b->term_loc);
        if (e != NULL && e->cw < m->nwords) {
            return e->cw;
        }
    }
    if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
        return (uint32_t)b->py_word;
    }
    return UINT32_MAX;
}

static int
mj_verify_term_exits_frame_v68(const MJBlock *b)
{
    switch (b->term) {
        case MJ_TERM_EXIT_INTERPRET:
        case MJ_TERM_EXIT_MISS:
        case MJ_TERM_EXIT_RAISE:
        case MJ_TERM_EXIT_REDIRECT:
        case MJ_TERM_MATERIALIZE:
        case MJ_TERM_GEN_SUSPEND:
        case MJ_TERM_GEN_RETURN:
        case MJ_TERM_EXIT_DISPATCH:
            return 1;
        default:
            return 0;
    }
}

/* Return 1 when a drain_after MJ_TERM_CASES block invokes a self-diverting
 * multi-word runtime helper (e.g. _PyMethodRuntime_UnpackCompactRun*) AND
 * its normal continuation actually guards into MJ_TERM_EXIT_REDIRECT. */
static int
mj_verify_cases_self_diverts_v68(const MJMethod *m, const MJBlock *b)
{
    if (b->term != MJ_TERM_CASES ||
        b->u.cases.call_op != _PyJIT_OP_call_CValue1 ||
        b->u.cases.call_nargs < 1 || b->u.cases.ncases != 2)
    {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    _PyJitRef fn_ref = b->u.cases.call_args[0];
    if (fn_ref >= ir->nins || ir->ins[fn_ref].op != _PyJIT_OP_core_Const ||
        !_PyMethodRuntime_IsSelfDivertingCallFn(
            (const void *)(uintptr_t)ir->ins[fn_ref].imm))
    {
        return 0;
    }
    int32_t ok_bid = b->succ[0];
    if (ok_bid < 0 || (uint32_t)ok_bid >= m->cfg->nblocks) {
        return 0;
    }
    const MJBlock *okb = &m->cfg->blocks[ok_bid];
    for (uint16_t g = 0; g < okb->nguards; g++) {
        int32_t gt = okb->guard_targets[g];
        if ((gt >= 0 && (uint32_t)gt < m->cfg->nblocks &&
             m->cfg->blocks[gt].term == MJ_TERM_EXIT_REDIRECT) ||
            (mj_raw_is_exit(gt) &&
             mj_raw_to_exit(gt).v < m->cfg->exits.n &&
             m->cfg->exits.items[mj_raw_to_exit(gt).v].kind == MJ_EXIT_REDIRECT))
        {
            return 1;
        }
    }
    return 0;
}

static void
mj_verify_obs_edge(MJVerifyObsCtx *ctx, uint32_t from_bi,
                   const char *edge_kind, int32_t tgt, int8_t st,
                   uint32_t src_bi, uint32_t src_w)
{
    const MJMethod *m = ctx->m;
    MJVerifyStage stage = ctx->stage;
    const char *detail = ctx->detail;
    if (mj_raw_is_exit(tgt)) {
        MJExitId eid = mj_raw_to_exit(tgt);
        MJ_VERIFY_CHECK(eid.v < m->cfg->exits.n,
                        "B%u %s -> E%u (V68): exit id out of range [0,%u)",
                        from_bi, edge_kind, eid.v, m->cfg->exits.n);
        return;
    }
    if (tgt < 0) {
        return;
    }
    MJ_VERIFY_CHECK((uint32_t)tgt < ctx->nb,
                    "B%u %s -> B%d (V68): target out of range",
                    from_bi, edge_kind, tgt);
    uint32_t u = (uint32_t)tgt;
    if (ctx->check_mode == 2) {
        if (st == 1 && ctx->nedge_targets < ctx->edge_cap) {
            ctx->edge_targets[ctx->nedge_targets++] = u;
        }
        return;
    }
    if (ctx->check_mode == 1) {
        if (st == 1) {
            const MJBlock *tb = &m->cfg->blocks[u];
            if (!mj_verify_term_exits_frame_v68(tb)) {
                MJ_VERIFY_CHECK(
                    !ctx->is_ext_entry[u],
                    "B%u %s -> B%u (V68): enters external entry with "
                    "observer_fence_pending=1 (from B%u w%u)",
                    from_bi, edge_kind, u, src_bi, src_w);
                MJ_VERIFY_CHECK(
                    tb->py_word < 0,
                    "B%u %s -> B%u (V68): enters Python word w%d with "
                    "observer_fence_pending=1 (from B%u w%u)",
                    from_bi, edge_kind, u, tb->py_word, src_bi, src_w);
            }
        }
        return;
    }
    int changed = 0;
    if (ctx->obs_in[u] < 0) {
        ctx->obs_in[u] = st;
        if (st == 1) {
            ctx->src_bi[u] = src_bi;
            ctx->src_w[u] = src_w;
        }
        changed = 1;
    }
    else if (st == 1 && ctx->obs_in[u] == 0) {
        ctx->obs_in[u] = 1;
        ctx->src_bi[u] = src_bi;
        ctx->src_w[u] = src_w;
        changed = 1;
    }
    if (changed && !ctx->in_q[u]) {
        ctx->in_q[u] = 1;
        ctx->wq[ctx->wqt] = u;
        ctx->wqt = (ctx->wqt + 1u == ctx->nb) ? 0u : ctx->wqt + 1u;
        ctx->qcount++;
    }
}

static void
mj_verify_obs_sim_block(MJVerifyObsCtx *ctx, uint32_t bi)
{
    const MJMethod *m = ctx->m;
    MJVerifyStage stage = ctx->stage;
    const char *detail = ctx->detail;
    const MJBlock *b = &m->cfg->blocks[bi];
    const _PyJitIR *ir = b->ir;
    int8_t st = ctx->obs_in[bi];
    if (st < 0) {
        return;
    }
    uint32_t src_bi = ctx->src_bi[bi];
    uint32_t src_w = ctx->src_w[bi];

    if (b->has_fast_ret != 0) {
        st = 0;
    }

    int exits_frame = mj_verify_term_exits_frame_v68(b);

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (st == 1 && ctx->check_mode == 1 && !exits_frame &&
            src_w < m->nwords && m->loctab != NULL && ir->locs != NULL &&
            ins->op != _PyJIT_OP_core_Const &&
            ins->op != _PyJIT_OP_core_Frame &&
            ins->op != _PyJIT_OP_core_Thread)
        {
            JitLocId lid = ir->locs[k];
            if (lid != JIT_LOC_NONE) {
                uint32_t cw = mj_loc_root_cw(m->loctab, lid);
                MJ_VERIFY_CHECK(
                    cw >= m->nwords || cw == src_w,
                    "B%u %%%u (V68): executes %s from word w%u with "
                    "observer_fence_pending=1 (from B%u w%u)",
                    bi, k, _PyJit_Ops[ins->op].name, cw, src_bi, src_w);
            }
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            if (ins->op == _PyJIT_OP_own_DrainFence &&
                (ins->imm & _PyJIT_DRAIN_FENCE_SWITCH) != 0)
            {
                /* Cold guard target keeps st (must divert/exit); hot
                 * fallthrough proves eval_breaker switch+finalizers clean. */
                mj_verify_obs_edge(ctx, bi, "guard",
                                   b->guard_targets[ins->snap], st,
                                   src_bi, src_w);
                st = 0;
                continue;
            }
            mj_verify_obs_edge(ctx, bi, "guard",
                               b->guard_targets[ins->snap], st,
                               src_bi, src_w);
        }
    }

    switch (b->term) {
        case MJ_TERM_JUMP: {
            int8_t edge_st = (b->fast_drain_after || b->has_fast_ret != 0)
                ? 0 : st;
            mj_verify_obs_edge(ctx, bi, "jump", b->succ[0], edge_st,
                               src_bi, src_w);
            break;
        }
        case MJ_TERM_BRANCH: {
            mj_verify_obs_edge(ctx, bi, "branch.t", b->succ[0], st,
                               src_bi, src_w);
            mj_verify_obs_edge(ctx, bi, "branch.f", b->succ[1], st,
                               src_bi, src_w);
            break;
        }
        case MJ_TERM_CASES: {
            if (b->u.cases.call_op == _PyJIT_OP_frame_EndPoll) {
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    mj_verify_obs_edge(ctx, bi, "cases", b->succ[ci], 0, 0, 0);
                }
            }
            else if (b->u.cases.drain_after != 0) {
                if (mj_verify_cases_self_diverts_v68(m, b)) {
                    for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                        mj_verify_obs_edge(ctx, bi, "cases", b->succ[ci], 0, 0, 0);
                    }
                }
                else {
                    uint32_t bw = mj_verify_term_word_v68(m, b);
                    for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                        mj_verify_obs_edge(ctx, bi, "cases", b->succ[ci], 1,
                                           bi, bw);
                    }
                }
            }
            else {
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    mj_verify_obs_edge(ctx, bi, "cases", b->succ[ci], st,
                                       src_bi, src_w);
                }
            }
            break;
        }
        case MJ_TERM_JUMP_WARM: {
            if (ctx->check_mode == 1) {
                MJ_VERIFY_CHECK(
                    st == 0,
                    "B%u (V68): JUMP_WARM reached with "
                    "observer_fence_pending=1 (from B%u w%u)",
                    bi, src_bi, src_w);
            }
            mj_verify_obs_edge(ctx, bi, "succ", b->succ[0], 0, 0, 0);
            break;
        }
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
        case MJ_TERM_ALLOC_INIT: {
            int nsucc = _PyMethodCfg_TermNSucc(m, jit_block_id((int32_t)b->id));
            for (int si = 0; si < nsucc; si++) {
                mj_verify_obs_edge(ctx, bi, "succ", b->succ[si], st,
                                   src_bi, src_w);
            }
            break;
        }
        case MJ_TERM_EXIT_INTERPRET:
        case MJ_TERM_EXIT_MISS:
        case MJ_TERM_EXIT_RAISE:
        case MJ_TERM_EXIT_REDIRECT:
        case MJ_TERM_MATERIALIZE:
        case MJ_TERM_GEN_SUSPEND:
        case MJ_TERM_GEN_RETURN:
        case MJ_TERM_EXIT_DISPATCH: {
            int32_t extras[MJ_AUX_COUNT];
            (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), extras);
            for (int ei = 0; ei < MJ_AUX_COUNT; ei++) {
                mj_verify_obs_edge(ctx, bi, "aux", extras[ei], 0, 0, 0);
            }
            break;
        }
        case MJ_TERM_NONE:
            Py_UNREACHABLE();
    }
}

/* Rule V68 (forward 1-bit `observer_fence_pending` CFG dataflow verifier):
 * Proves across ALL reachable CFG edges (succ[], guard_targets[], aux_edges)
 * that after any Python-reentrant `MJ_TERM_CASES` with `drain_after == 1`
 * (other than `frame.EndPoll` or a verified self-diverting helper such as
 * `UnpackCompactRun`), every normal path passes through an observer-diversion
 * check (`fast_drain_after`, `frame.EndPoll`, `own.DrainFence(SWITCH)`,
 * `has_fast_ret`, or a frame-exiting terminator) before:
 *   - entering any Python word entry block (`py_word >= 0`) or external entry,
 *   - executing a non-constant instruction belonging to a different Python word,
 *   - reaching `MJ_TERM_JUMP_WARM`, or
 *   - traversing a loop backedge with `observer_fence_pending == 1`. */
static void
mj_verify_observer_fence_v68(const MJMethod *m, const uint8_t *reach,
                             uint32_t reach_nb, const uint8_t *is_ext_entry,
                             MJVerifyStage stage, const char *detail)
{
    uint32_t nb = m->cfg->nblocks;
    assert(reach_nb == nb);
    (void)reach;
    (void)reach_nb;
    int8_t *obs_in = PyMem_RawMalloc((size_t)nb);
    uint32_t *src_bi = PyMem_RawCalloc(nb, sizeof(uint32_t));
    uint32_t *src_w = PyMem_RawCalloc(nb, sizeof(uint32_t));
    uint8_t *in_q = PyMem_RawCalloc(nb, 1);
    uint32_t *wq = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (obs_in == NULL || src_bi == NULL || src_w == NULL ||
        in_q == NULL || wq == NULL)
    {
        PyMem_RawFree(obs_in);
        PyMem_RawFree(src_bi);
        PyMem_RawFree(src_w);
        PyMem_RawFree(in_q);
        PyMem_RawFree(wq);
        return;
    }
    memset(obs_in, -1, (size_t)nb);

    MJVerifyObsCtx ctx = {
        .m = m, .is_ext_entry = is_ext_entry,
        .stage = stage, .detail = detail, .nb = nb,
        .obs_in = obs_in, .src_bi = src_bi, .src_w = src_w,
        .in_q = in_q, .wq = wq,
        .wqh = 0, .wqt = 0, .qcount = 0, .check_mode = 0,
    };
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (is_ext_entry[bi]) {
            obs_in[bi] = 0;
            in_q[bi] = 1;
            wq[ctx.wqt] = bi;
            ctx.wqt = (ctx.wqt + 1u == nb) ? 0u : ctx.wqt + 1u;
            ctx.qcount++;
        }
    }

    /* 1. Forward may-be-pending fixpoint. */
    while (ctx.qcount > 0) {
        uint32_t bi = wq[ctx.wqh];
        ctx.wqh = (ctx.wqh + 1u == nb) ? 0u : ctx.wqh + 1u;
        ctx.qcount--;
        in_q[bi] = 0;
        mj_verify_obs_sim_block(&ctx, bi);
    }

    /* 2. Check all per-block invariants at converged state. */
    ctx.check_mode = 1;
    int any_pending_in = 0;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (obs_in[bi] < 0) {
            continue;
        }
        if (obs_in[bi] == 1) {
            any_pending_in = 1;
        }
        mj_verify_obs_sim_block(&ctx, bi);
    }

    /* 3. Verify the subgraph of `observer_fence_pending == 1` edges is acyclic. */
    if (any_pending_in) {
        uint8_t *color = PyMem_RawCalloc(nb, 1);
        uint32_t *stk_b = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
        uint32_t *stk_i = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
        uint32_t *adj_off = PyMem_RawMalloc(((size_t)nb + 1u) * sizeof(uint32_t));
        uint32_t edge_cap = nb * 4u + 64u;
        uint32_t *adj_tgt = PyMem_RawMalloc((size_t)edge_cap * sizeof(uint32_t));
        if (color != NULL && stk_b != NULL && stk_i != NULL &&
            adj_off != NULL && adj_tgt != NULL)
        {
            ctx.check_mode = 2;
            ctx.edge_targets = adj_tgt;
            ctx.edge_cap = edge_cap;
            ctx.nedge_targets = 0;
            for (uint32_t bi = 0; bi < nb; bi++) {
                adj_off[bi] = ctx.nedge_targets;
                if (obs_in[bi] >= 0) {
                    mj_verify_obs_sim_block(&ctx, bi);
                }
            }
            adj_off[nb] = ctx.nedge_targets;
            for (uint32_t start = 0; start < nb; start++) {
                if (color[start] != 0 || adj_off[start] == adj_off[start + 1u]) {
                    continue;
                }
                uint32_t sp = 0;
                color[start] = 1;
                stk_b[sp] = start;
                stk_i[sp] = adj_off[start];
                sp++;
                while (sp > 0) {
                    uint32_t u = stk_b[sp - 1u];
                    uint32_t ei = stk_i[sp - 1u];
                    if (ei < adj_off[u + 1u]) {
                        stk_i[sp - 1u] = ei + 1u;
                        uint32_t v = adj_tgt[ei];
                        MJ_VERIFY_CHECK(
                            color[v] != 1,
                            "B%u -> B%u (V68): loop backedge propagates "
                            "observer_fence_pending=1 without observer check",
                            u, v);
                        if (color[v] == 0) {
                            color[v] = 1;
                            stk_b[sp] = v;
                            stk_i[sp] = adj_off[v];
                            sp++;
                        }
                    }
                    else {
                        color[u] = 2;
                        sp--;
                    }
                }
            }
        }
        PyMem_RawFree(color);
        PyMem_RawFree(stk_b);
        PyMem_RawFree(stk_i);
        PyMem_RawFree(adj_off);
        PyMem_RawFree(adj_tgt);
    }

    PyMem_RawFree(obs_in);
    PyMem_RawFree(src_bi);
    PyMem_RawFree(src_w);
    PyMem_RawFree(in_q);
    PyMem_RawFree(wq);
}

static int
mj_verify_is_commit_op(const MJBlock *b, const _PyJitIns *ins)
{
    switch (ins->op) {
        case _PyJIT_OP_frame_PushProperty:
        case _PyJIT_OP_frame_PushGetattribute:
        case _PyJIT_OP_call_PushInit:
        case _PyJIT_OP_call_PushPolyExact:
        case _PyJIT_OP_call_PushPolyBoundExact:
            return 1;
        case _PyJIT_OP_thread_Write:
            return ins->field == _PyJIT_FIELD_Thread_current_frame &&
                   b->term == MJ_TERM_EXIT_DISPATCH &&
                   b->u.dispatch.entry_zero != 0;
        default:
            return 0;
    }
}

static int32_t
mj_verify_pic_key_load_idx(const _PyJitIR *ir, _PyJitRef cond)
{
    if (cond >= ir->nins) {
        return -1;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    if ((ci->op != _PyJIT_OP_arith_Eq && ci->op != _PyJIT_OP_arith_Ne) ||
        ci->nargs != 2) {
        return -1;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ci);
    for (int i = 0; i < 2; i++) {
        if (a[i] < ir->nins) {
            const _PyJitIns *li = &ir->ins[a[i]];
            if (li->op == _PyJIT_OP_obj_LoadField &&
                (li->field == _PyJIT_FIELD_Type_version ||
                 li->field == _PyJIT_FIELD_Function_version ||
                 li->field == _PyJIT_FIELD_Object_type ||
                 li->field == _PyJIT_FIELD_DictKeys_version))
            {
                return (int32_t)a[i];
            }
        }
    }
    return -1;
}

static int
mj_verify_block_writes_ip(const MJBlock *b)
{
    const _PyJitIR *ir = b->ir;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if ((ins->op == _PyJIT_OP_frame_InitHdr ||
             ins->op == _PyJIT_OP_frame_WriteHdr) &&
            ins->field == _PyJIT_FIELD_Frame_instr_ptr &&
            ins->nargs == 2)
        {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] < ir->nins && ir->ins[a[0]].op == _PyJIT_OP_core_Frame) {
                return 1;
            }
        }
    }
    return 0;
}

static int
mj_verify_ip_published_at(const MJMethod *m, const uint8_t *reach,
                          uint32_t nb, uint32_t bi, int depth)
{
    const MJBlock *b = &m->cfg->blocks[bi];
    if (mj_verify_block_writes_ip(b)) {
        return 1;
    }
    if (b->py_word >= 0 || depth <= 0) {
        return 0;
    }
    int npred = 0;
    for (uint32_t pi = 0; pi < nb; pi++) {
        if (!reach[pi] || pi == bi) {
            continue;
        }
        const MJBlock *p = &m->cfg->blocks[pi];
        int is_pred = 0;
        int nsucc = mj_term_nsucc(m, jit_block_id((int32_t)pi));
        for (int si = 0; si < nsucc; si++) {
            if (p->succ[si] == (int32_t)bi) {
                is_pred = 1;
                break;
            }
        }
        if (!is_pred) {
            for (uint32_t gi = 0; gi < p->nguards; gi++) {
                if (p->guard_targets[gi] == (int32_t)bi) {
                    is_pred = 1;
                    break;
                }
            }
        }
        if (is_pred) {
            npred++;
            if (!mj_verify_ip_published_at(m, reach, nb, pi, depth - 1)) {
                return 0;
            }
        }
    }
    return npred > 0;
}

/* Check whether a direct_callee fast_call block proves the exact callee's
 * words pointer via a constant dp->pc or a dominating child Frame.instr_ptr
 * initialization to core.Const(direct_callee->words) with no dynamic push
 * helper. */
static int
mj_verify_block_proves_direct_callee(const MJMethod *m, const uint8_t *reach,
                                     uint32_t nb, uint32_t bi,
                                     int64_t want_words, int depth)
{
    const MJBlock *b = &m->cfg->blocks[bi];
    const _PyJitIR *ir = b->ir;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if ((ins->op == _PyJIT_OP_frame_InitHdr ||
             ins->op == _PyJIT_OP_frame_WriteHdr) &&
            ins->field == _PyJIT_FIELD_Frame_instr_ptr &&
            ins->nargs == 2)
        {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] < ir->nins && ir->ins[a[0]].op != _PyJIT_OP_core_Frame &&
                a[1] < ir->nins && ir->ins[a[1]].op == _PyJIT_OP_core_Const &&
                ir->ins[a[1]].imm == want_words)
            {
                return 1;
            }
        }
    }
    if (b->py_word >= 0 || depth <= 0) {
        return 0;
    }
    int npred = 0;
    uint32_t sole_pred = 0;
    for (uint32_t pi = 0; pi < nb; pi++) {
        if (!reach[pi] || pi == bi) {
            continue;
        }
        const MJBlock *p = &m->cfg->blocks[pi];
        int is_pred = 0;
        int nsucc = mj_term_nsucc(m, jit_block_id((int32_t)pi));
        for (int si = 0; si < nsucc; si++) {
            if (p->succ[si] == (int32_t)bi) {
                is_pred = 1;
                break;
            }
        }
        if (!is_pred) {
            for (uint32_t gi = 0; gi < p->nguards; gi++) {
                if (p->guard_targets[gi] == (int32_t)bi) {
                    is_pred = 1;
                    break;
                }
            }
        }
        if (is_pred) {
            npred++;
            sole_pred = pi;
            if (npred > 1) {
                return 0;
            }
        }
    }
    if (npred != 1) {
        return 0;
    }
    return mj_verify_block_proves_direct_callee(m, reach, nb, sole_pred,
                                                want_words, depth - 1);
}

/* Rule V69 (Pre-Call Publication & Bailout Contract):
 * Every MJ_TERM_EXIT_DISPATCH with fast_call == 1 must:
 *  - enter at word 0 (entry_zero == 1, !leaf_call) with valid MJFastCallPostKind;
 *  - publish caller Frame.instr_ptr and Frame.return_pc before the call
 *    (IR_COMPLETE_HEAD iff MJ_FC_POST_INIT or MJ_FC_POST_PROPERTY);
 *  - keep bail_return_slot valid (discard slot for INIT/PROPERTY, dst_slot else);
 *  - keep INIT aux_slot == temp fn_slot (self) and direct_ret1 == 0;
 *  - keep PROPERTY aux_slot == UINT16_MAX or IR_B(call_w);
 *  - when direct_callee != NULL, prove exact callee identity in the IR
 *    (constant dp->pc or dominating child Frame.instr_ptr == direct_callee->words)
 *    and require a stable (non-unpinned-FAST) live _PyCodeExec;
 *  - no baked child Frame.instr_ptr = core.Const(callee_exec->words) in any
 *    reachable block may reference an unstable (unpinned FAST_LOWERED) exec;
 *  - at MJ_VERIFY_PRE_CODEGEN, have valid ret1_bid/ret2_bid/tail_t2_bid and
 *    OwnerIsNone check on INIT ret1_bid. */
static void
mj_verify_fast_call_contract_v69(const MJMethod *m, const uint8_t *reach,
                                 uint32_t nb, MJVerifyStage stage,
                                 const char *detail)
{
    int nslots = _PyCode_IR(m->code)->nslots;
    uint16_t discard_slot = (uint16_t)_PyFrame_DiscardSlotForCodeObject(m->code);
    int64_t complete_addr = (int64_t)(uintptr_t)IR_COMPLETE_HEAD;

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->cfg->blocks[bi];
        /* Assert no baked child Frame.instr_ptr = Const(callee_exec->words)
         * references an unstable (e.g. unpinned FAST_LOWERED) _PyCodeExec. */
        const _PyJitIR *bir = b->ir;
        for (uint32_t k = 0; k < bir->nins; k++) {
            const _PyJitIns *ins = &bir->ins[k];
            if ((ins->op == _PyJIT_OP_frame_InitHdr ||
                 ins->op == _PyJIT_OP_frame_WriteHdr) &&
                ins->field == _PyJIT_FIELD_Frame_instr_ptr &&
                ins->nargs == 2)
            {
                const _PyJitRef *a = _PyJitIR_Operands(bir, ins);
                if (a[0] < bir->nins &&
                    bir->ins[a[0]].op != _PyJIT_OP_core_Frame &&
                    a[1] < bir->nins &&
                    bir->ins[a[1]].op == _PyJIT_OP_core_Const &&
                    bir->ins[a[1]].imm != 0 &&
                    bir->ins[a[1]].imm != complete_addr)
                {
                    const _PyCodeExec *baked =
                        ((const _PyCodeExec *)(uintptr_t)bir->ins[a[1]].imm) - 1;
                    MJ_VERIFY_CHECK(
                        mj_callee_exec_is_stable(baked),
                        "B%u (V69): baked child Frame.instr_ptr references unstable _PyCodeExec",
                        bi);
                }
            }
        }
        if (b->term != MJ_TERM_EXIT_DISPATCH || !b->u.dispatch.fast_call) {
            continue;
        }
        const MJTermDispatch *dp = &b->u.dispatch;
        MJ_VERIFY_CHECK(
            dp->entry_zero == 1 && !dp->leaf_call,
            "B%u (V69): fast_call requires entry_zero=1 and leaf_call=0", bi);
        MJ_VERIFY_CHECK(
            dp->post_kind <= MJ_FC_POST_PROPERTY,
            "B%u (V69): invalid MJFastCallPostKind=%u", bi, (unsigned)dp->post_kind);
        MJ_VERIFY_CHECK(
            dp->call_w < m->nwords && dp->ret_w < m->nwords,
            "B%u (V69): fast_call words out of range (call_w=%u ret_w=%u nwords=%u)",
            bi, dp->call_w, dp->ret_w, m->nwords);
        MJ_VERIFY_CHECK(
            (int)dp->dst_slot < nslots,
            "B%u (V69): fast_call dst_slot=%u >= nslots=%d",
            bi, (unsigned)dp->dst_slot, nslots);

        int is_complete = (dp->post_kind == MJ_FC_POST_INIT ||
                           dp->post_kind == MJ_FC_POST_PROPERTY);
        if (is_complete) {
            MJ_VERIFY_CHECK(
                dp->bail_return_slot == discard_slot,
                "B%u (V69): post_kind=%u requires bail_return_slot=%u, got %u",
                bi, (unsigned)dp->post_kind, (unsigned)discard_slot,
                (unsigned)dp->bail_return_slot);
        }
        else {
            MJ_VERIFY_CHECK(
                dp->bail_return_slot == dp->dst_slot,
                "B%u (V69): post_kind=%u requires bail_return_slot==dst_slot (%u != %u)",
                bi, (unsigned)dp->post_kind, (unsigned)dp->bail_return_slot,
                (unsigned)dp->dst_slot);
        }

        if (dp->post_kind == MJ_FC_POST_INIT) {
            _PyIRWord cw = m->words[dp->call_w];
            MJ_VERIFY_CHECK(
                (cw & IR_F_LOCAL_B) == 0 &&
                (int)dp->aux_slot < nslots &&
                dp->aux_slot == (uint16_t)IR_B(cw) &&
                dp->direct_ret1 == 0,
                "B%u (V69): MJ_FC_POST_INIT invalid self aux_slot=%u or direct_ret1=%u",
                bi, (unsigned)dp->aux_slot, (unsigned)dp->direct_ret1);
        }
        else if (dp->post_kind == MJ_FC_POST_PROPERTY) {
            _PyIRWord cw = m->words[dp->call_w];
            MJ_VERIFY_CHECK(
                dp->aux_slot == UINT16_MAX ||
                ((int)dp->aux_slot < nslots && dp->aux_slot == (uint16_t)IR_B(cw)),
                "B%u (V69): MJ_FC_POST_PROPERTY invalid recv aux_slot=%u",
                bi, (unsigned)dp->aux_slot);
        }
        else if (dp->post_kind == MJ_FC_POST_UNPACK2) {
            MJ_VERIFY_CHECK(
                dp->after_unpack_w < m->nwords &&
                dp->unpack_slot0 != dp->unpack_slot1,
                "B%u (V69): MJ_FC_POST_UNPACK2 invalid unpack targets", bi);
        }

        /* Verify caller Frame.instr_ptr and Frame.return_pc publication. */
        const _PyJitIR *ir = b->ir;
        if (dp->direct_callee != NULL) {
            MJ_VERIFY_CHECK(
                mj_callee_exec_is_stable(dp->direct_callee),
                "B%u (V69): fast_call direct_callee lacks valid stable live _co_exec",
                bi);
            int64_t want_words = (int64_t)(uintptr_t)dp->direct_callee->words;
            int pc_proves = (dp->pc != _PyJIT_NO_REF &&
                             dp->pc < ir->nins &&
                             ir->ins[dp->pc].op == _PyJIT_OP_core_Const &&
                             ir->ins[dp->pc].imm == want_words);
            int child_proves = pc_proves ||
                mj_verify_block_proves_direct_callee(m, reach, nb, bi,
                                                     want_words, 4);
            MJ_VERIFY_CHECK(
                child_proves,
                "B%u (V69): fast_call direct_callee set without identity-proven callee words in IR",
                bi);
        }
        int has_ip = mj_verify_ip_published_at(m, reach, nb, bi, 4);
        int has_ret_pc = 0;
        int ret_pc_is_complete = 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if ((ins->op == _PyJIT_OP_frame_InitHdr ||
                 ins->op == _PyJIT_OP_frame_WriteHdr) &&
                ins->field == _PyJIT_FIELD_Frame_return_pc &&
                ins->nargs == 2)
            {
                const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
                if (a[0] < ir->nins && ir->ins[a[0]].op == _PyJIT_OP_core_Frame) {
                    has_ret_pc = 1;
                    ret_pc_is_complete = (a[1] < ir->nins &&
                                          ir->ins[a[1]].op == _PyJIT_OP_core_Const &&
                                          ir->ins[a[1]].imm == complete_addr);
                }
            }
        }
        MJ_VERIFY_CHECK(
            has_ip && has_ret_pc,
            "B%u (V69): fast_call missing pre-call Frame.instr_ptr=%d or Frame.return_pc=%d publication",
            bi, has_ip, has_ret_pc);
        MJ_VERIFY_CHECK(
            is_complete == ret_pc_is_complete,
            "B%u (V69): fast_call Frame.return_pc==IR_COMPLETE_HEAD (%d) mismatches post_kind=%u",
            bi, ret_pc_is_complete, (unsigned)dp->post_kind);

        if (stage == MJ_VERIFY_PRE_CODEGEN && !b->is_cold) {
            MJ_VERIFY_CHECK(
                dp->ret1_bid >= 0 && (uint32_t)dp->ret1_bid < nb,
                "B%u (V69): fast_call missing valid ret1_bid=%d at pre-codegen",
                bi, dp->ret1_bid);
            if (dp->post_kind == MJ_FC_POST_INIT) {
                const MJBlock *rb = &m->cfg->blocks[dp->ret1_bid];
                int has_none_chk = 0;
                for (uint32_t k = 0; k < rb->ir->nins; k++) {
                    if (rb->ir->ins[k].op == _PyJIT_OP_val_OwnerIsNone) {
                        has_none_chk = 1;
                        break;
                    }
                }
                MJ_VERIFY_CHECK(
                    has_none_chk && rb->nguards >= 1,
                    "B%u (V69): MJ_FC_POST_INIT ret1_bid=B%d lacks OwnerIsNone guard",
                    bi, dp->ret1_bid);
            }
            if (dp->post_kind == MJ_FC_POST_UNPACK2 && dp->ret2_bid >= 0) {
                MJ_VERIFY_CHECK(
                    (uint32_t)dp->ret2_bid < nb,
                    "B%u (V69): MJ_FC_POST_UNPACK2 ret2_bid=%d out of range",
                    bi, dp->ret2_bid);
            }
            if (dp->post_kind == MJ_FC_POST_TAIL_T2 && dp->tail_t2_bid >= 0) {
                MJ_VERIFY_CHECK(
                    (uint32_t)dp->tail_t2_bid < nb,
                    "B%u (V69): MJ_FC_POST_TAIL_T2 tail_t2_bid=%d out of range",
                    bi, dp->tail_t2_bid);
            }
        }
    }
}

/* Rule V70 (PIC Guard-Before-Effect & Commit Monotonicity):
 * 1. Every PIC dispatch header (branch on Type.version / Function.version /
 *    Object.type / DictKeys.version) must execute zero irreversible call/frame
 *    commit ops or deallocating closes before the guard branch.
 * 2. In every reachable block, once an irreversible call-commit op executes
 *    (frame.Allocate, PushProperty, PushInit, PushPoly*, Thread.current_frame),
 *    no speculative guard (other than post-commit own.DrainFence) may execute. */
static void
mj_verify_pic_guard_before_effect_v70(const MJMethod *m, const uint8_t *reach,
                                      uint32_t nb, MJVerifyStage stage,
                                      const char *detail)
{
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->cfg->blocks[bi];
        const _PyJitIR *ir = b->ir;
        int32_t pic_key_k = -1;
        if (b->term == MJ_TERM_BRANCH &&
            b->succ[0] >= 0 && b->succ[1] >= 0 &&
            m->cfg->blocks[b->succ[0]].py_word == -1 &&
            m->cfg->blocks[b->succ[1]].py_word == -1)
        {
            pic_key_k = mj_verify_pic_key_load_idx(ir, b->u.branch.cond);
        }
        int is_pic_hdr = (pic_key_k >= 0);
        JitLocId pic_loc = (is_pic_hdr && ir->locs != NULL &&
                            b->u.branch.cond < ir->nins)
            ? ir->locs[b->u.branch.cond] : JIT_LOC_NONE;
        int committed = 0;
        uint32_t commit_k = 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            int in_pic_word = is_pic_hdr &&
                (pic_loc == JIT_LOC_NONE || ir->locs == NULL ||
                 ir->locs[k] == pic_loc);
            if (mj_verify_is_commit_op(b, ins)) {
                MJ_VERIFY_CHECK(
                    !in_pic_word,
                    "B%u %%%u (V70): PIC guard header executes commit op %s before dispatch",
                    bi, k, _PyJit_Ops[ins->op].name);
                if (!committed) {
                    committed = 1;
                    commit_k = k;
                }
            }
            if (in_pic_word &&
                ins->op == _PyJIT_OP_own_Close &&
                _PyJitClose_MayInvokeDealloc(ins))
            {
                MJ_VERIFY_CHECK(
                    0,
                    "B%u %%%u (V70): PIC guard header executes deallocating own.Close before dispatch",
                    bi, k);
            }
            if (committed && ins->snap != _PyJIT_NO_SNAP &&
                ins->op != _PyJIT_OP_own_DrainFence)
            {
                MJ_VERIFY_CHECK(
                    0,
                    "B%u %%%u (V70): speculative guard %s after irreversible commit %%%u",
                    bi, k, _PyJit_Ops[ins->op].name, commit_k);
            }
        }
    }
}

static void
mj_verify_run_dataflow_checks(const MJMethod *m, MJVerifyLeafCache *lc,
                              const uint8_t *reach, uint32_t nb,
                              int has_lease, int has_nodrain_close,
                              int has_drain_cases, int has_tpl_load,
                              MJVerifyStage stage, const char *detail)
{
    if (!has_lease && !has_nodrain_close && !has_drain_cases &&
        !(has_tpl_load && m->plan.max_tpl_slots > 0))
    {
        return;
    }
    uint8_t *is_ext_entry = PyMem_RawCalloc(nb, 1);
    if (is_ext_entry == NULL) {
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return;
    }
    mj_verify_collect_ext_entries(m, is_ext_entry);
    if (has_lease) {
        mj_verify_buffer_lease(m, is_ext_entry, stage, detail);
    }
    if (has_nodrain_close) {
        mj_verify_drain_pending(m, lc, reach, nb, is_ext_entry, stage, detail);
    }
    if (has_drain_cases) {
        mj_verify_observer_fence_v68(m, reach, nb, is_ext_entry, stage, detail);
    }
    if (has_tpl_load && m->plan.max_tpl_slots > 0) {
        mj_verify_tpl_def(m, is_ext_entry, stage, detail);
    }
    PyMem_RawFree(is_ext_entry);
}

static void mj_verify_guard_and_owner_balance_v66(
    const MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
    MJVerifyStage stage, const char *detail);

/* Verify that every reachable MJ_TERM_MATERIALIZE block records a consistent
 * depth-0 borrowed_param_mask for its (call_w, root_exec, tpl_base) frame and
 * (at expansion time, before dom_opt elides uncounted dups) materializes a
 * tpl_Load -> own_Dup -> tpl_Store sequence for every borrowed parameter. */
static const _PyCodeExec *
mj_verify_mat_root_exec(const MJMatDesc *md)
{
    if (md == NULL) {
        return NULL;
    }
    if ((md->flags & MJ_MAT_F_CHAIN) != 0) {
        const MJMatChain *ch = (const MJMatChain *)(const void *)md->callee_exec;
        if (ch == NULL) {
            return NULL;
        }
        return ch->outer_exec != NULL ? ch->outer_exec : ch->inner_exec;
    }
    return md->callee_exec;
}

static int
mj_verify_block_dups_borrowed_slot(const _PyJitIR *ir, int64_t tsl)
{
    if (ir == NULL) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *st = &sp.ins[k];
        if (st->op != _PyJIT_OP_tpl_Store || st->imm != tsl || st->nargs < 1) {
            continue;
        }
        _PyJitRef dv = _PyJitSpan_Operands(sp, st)[0];
        if (dv >= k || sp.ins[dv].op != _PyJIT_OP_own_Dup ||
            sp.ins[dv].nargs < 1)
        {
            continue;
        }
        _PyJitRef lv = _PyJitSpan_Operands(sp, &sp.ins[dv])[0];
        if (lv < dv && sp.ins[lv].op == _PyJIT_OP_tpl_Load &&
            sp.ins[lv].imm == tsl)
        {
            return 1;
        }
    }
    return 0;
}

static void
mj_verify_mat_borrowed_params(const MJMethod *m, const uint8_t *reach,
                              uint32_t reach_nb, MJVerifyStage stage,
                              const char *detail)
{
    uint32_t limit = m->cfg->nblocks < reach_nb ? m->cfg->nblocks : reach_nb;
    for (uint32_t bi = 0; bi < limit; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->cfg->blocks[bi];
        if (b->term != MJ_TERM_MATERIALIZE) {
            continue;
        }
        const MJMatDesc *md = b->u.materialize.desc;
        if (md == NULL) {
            continue;
        }
        if (stage == MJ_VERIFY_EXPAND && b->mat_borrowed_param_mask != 0) {
            for (uint32_t rest = b->mat_borrowed_param_mask;
                 rest != 0; rest &= rest - 1u)
            {
                int s = __builtin_ctz(rest);
                int64_t tsl = (int64_t)md->tpl_base + 2 + s;
                MJ_VERIFY_CHECK(
                    mj_verify_block_dups_borrowed_slot(b->ir, tsl),
                    "B%u: MATERIALIZE missing own.Dup for borrowed param %d (tpl #%lld)",
                    bi, s, (long long)tsl);
            }
        }
        const _PyCodeExec *rex = mj_verify_mat_root_exec(md);
        if (rex == NULL) {
            continue;
        }
        for (uint32_t bj = bi + 1; bj < limit; bj++) {
            if (!reach[bj]) {
                continue;
            }
            const MJBlock *b2 = &m->cfg->blocks[bj];
            if (b2->term != MJ_TERM_MATERIALIZE) {
                continue;
            }
            const MJMatDesc *md2 = b2->u.materialize.desc;
            if (md2 == NULL) {
                continue;
            }
            if (md2->call_w == md->call_w &&
                md2->tpl_base == md->tpl_base &&
                mj_verify_mat_root_exec(md2) == rex)
            {
                MJ_VERIFY_CHECK(
                    b->mat_borrowed_param_mask == b2->mat_borrowed_param_mask,
                    "B%u vs B%u: mismatched mat_borrowed_param_mask (0x%x vs 0x%x) for call_w=%u tpl_base=%u",
                    bi, bj, b->mat_borrowed_param_mask,
                    b2->mat_borrowed_param_mask, md->call_w,
                    (unsigned)md->tpl_base);
            }
        }
    }
}

void
_PyMethodJit_VerifyIR(const MJMethod *m, MJVerifyStage stage,
                      const char *detail)
{
    assert(m != NULL);
    uint32_t nb = m->cfg->nblocks;
    MJ_VERIFY_CHECK(nb > 0 && m->cfg->blocks != NULL, "no blocks allocated");
    MJ_VERIFY_CHECK(m->winfo != NULL, "missing winfo table");
    /* Rule 40c: Method-wide tpl_slot upper bound */
    MJ_VERIFY_CHECK(m->plan.max_tpl_slots <= MJ_EBB_MAX_TPL,
                    "max_tpl_slots=%u exceeds MJ_EBB_MAX_TPL=%u",
                    m->plan.max_tpl_slots, (unsigned)MJ_EBB_MAX_TPL);
    if (m->plan.epoch_tpl_slot_plus1 != 0) {
        MJ_VERIFY_CHECK((uint32_t)(m->plan.epoch_tpl_slot_plus1 - 1u) < m->plan.max_tpl_slots,
                        "epoch_tpl_slot=%u out of range [0,%u)",
                        (unsigned)(m->plan.epoch_tpl_slot_plus1 - 1u),
                        m->plan.max_tpl_slots);
    }

    uint8_t *reach = PyMem_RawCalloc(nb, 1);
    uint32_t *q = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (reach == NULL || q == NULL) {
        PyMem_RawFree(reach);
        PyMem_RawFree(q);
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return;
    }

    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        if (m->winfo[w].miss_block >= 0) {
            MJ_VERIFY_CHECK((uint32_t)m->winfo[w].miss_block < nb,
                            "w%u miss_block=%d out of range [0,%u)",
                            w, m->winfo[w].miss_block, nb);
        }
        if (m->winfo[w].interpret_block >= 0) {
            MJ_VERIFY_CHECK((uint32_t)m->winfo[w].interpret_block < nb,
                            "w%u interpret_block=%d out of range [0,%u)",
                            w, m->winfo[w].interpret_block, nb);
        }
        if (m->winfo[w].lowered) {
            if (m->winfo[w].ebb_head == w) {
                int32_t eb = m->winfo[w].entry_block;
                MJ_VERIFY_CHECK(eb >= 0 && (uint32_t)eb < nb,
                                "lowered EBB head w%u has invalid entry_block=%d (nblocks=%u)",
                                w, eb, nb);
                MJEntryKind ek = _PyMethodCfg_EntryKind(m, jit_block_id(eb));
                int is_ext = mj_word_is_ext_entry(m, w);
                MJ_VERIFY_CHECK((ek != MJ_ENTRY_INTERNAL) == (is_ext != 0),
                                "w%u entry B%d entry_kind=%d disagrees with word_is_ext_entry=%d",
                                w, eb, (int)ek, is_ext);
                if (ek == MJ_ENTRY_GUARDED_EXTERNAL) {
                    const MJBlock *gb = &m->cfg->blocks[eb];
                    MJ_VERIFY_CHECK(gb->term == MJ_TERM_JUMP &&
                                    gb->succ[0] >= 0 && (uint32_t)gb->succ[0] < nb &&
                                    m->cfg->blocks[gb->succ[0]].no_ext_entry,
                                    "guarded external entry B%d for w%u must jump to sealed target",
                                    eb, w);
                }
                if (ek != MJ_ENTRY_INTERNAL && !reach[eb]) {
                    reach[eb] = 1;
                    q[qt++] = (uint32_t)eb;
                }
            }
            else {
                MJ_VERIFY_CHECK(m->winfo[w].entry_block == -1,
                                "merged EBB word w%u must not own entry_block=%d",
                                w, m->winfo[w].entry_block);
            }
        }
    }

    int has_lease = 0;
    int has_tpl_load = 0;
    int has_nodrain_close = 0;
    int has_drain_cases = 0;
    MJVerifyLeafCache leaf_cache = {0};
    while (qh < qt) {
        uint32_t bi = q[qh++];
        const MJBlock *b = &m->cfg->blocks[bi];
        MJ_VERIFY_CHECK(b->id == bi, "B%u has mismatched id=%u", bi, b->id);
        MJ_VERIFY_CHECK(b->ir != NULL, "B%u has NULL ir", bi);
        MJ_VERIFY_CHECK(b->term != MJ_TERM_NONE, "B%u has MJ_TERM_NONE", bi);
        MJ_VERIFY_CHECK(b->py_word == -1 || (uint32_t)b->py_word < m->nwords,
                        "B%u py_word=%d out of range [0,%u)",
                        bi, b->py_word, m->nwords);
        if (b->has_body_gate) {
            MJ_VERIFY_CHECK(b->py_word >= 0 && (uint32_t)b->py_word < m->nwords,
                            "B%u has_body_gate without valid py_word=%d",
                            bi, b->py_word);
        }
        MJ_VERIFY_CHECK(b->nguards == b->ir->nsnaps,
                        "B%u nguards=%u != ir->nsnaps=%u",
                        bi, (unsigned)b->nguards, b->ir->nsnaps);
        MJ_VERIFY_CHECK(b->nguards <= b->guards_cap,
                        "B%u nguards=%u > guards_cap=%u",
                        bi, (unsigned)b->nguards, (unsigned)b->guards_cap);

        mj_verify_block_ir(m, &leaf_cache, b, stage, detail);

        if (b->term == MJ_TERM_CASES &&
            b->u.cases.call_op == _PyJIT_OP_obj_BufferLeaseAcquire2D)
        {
            has_lease = 1;
        }
        if (b->term == MJ_TERM_CASES &&
            b->u.cases.drain_after != 0 &&
            b->u.cases.call_op != _PyJIT_OP_frame_EndPoll)
        {
            has_drain_cases = 1;
        }
        if (b->has_fast_ret >= 1) {
            has_tpl_load = 1;
        }
        if (b->term == MJ_TERM_MATERIALIZE) {
            int extra_sl[MJ_MAT_MAX_POST_CLOSES + 1];
            if (mj_mat_desc_extra_tpl_slots(
                    b->u.materialize.desc, extra_sl, MJ_MAT_MAX_POST_CLOSES + 1) > 0)
            {
                has_tpl_load = 1;
            }
        }
        for (uint32_t k = 0; k < b->ir->nins; k++) {
            uint16_t op = b->ir->ins[k].op;
            if (op == _PyJIT_OP_core_Const) {
                uint16_t cf = b->ir->ins[k].field;
                MJ_VERIFY_CHECK(cf == (uint16_t)MJ_CONST_IMMEDIATE ||
                                cf == (uint16_t)MJ_CONST_IMMORTAL ||
                                cf == (uint16_t)MJ_CONST_PINNED ||
                                cf == _PyJIT_FIELD_COUNT,
                                "B%u %%%u invalid MJConstOrigin field=%u",
                                bi, k, (unsigned)cf);
                MJConstOrigin orig = mj_const_origin(&b->ir->ins[k]);
                if (orig == MJ_CONST_IMMORTAL &&
                    b->ir->ins[k].rep == _PyJIT_REP_WORD)
                {
                    PyValueBorrow cv = {(uintptr_t)b->ir->ins[k].imm};
                    MJ_VERIFY_CHECK(
                        !PyValue_IsNull(cv) && PyValue_IsPointerSpace(cv) &&
                        !PyValue_IsMalformed(cv) &&
                        _Py_IsImmortal(PyValue_AsKnownObjectBorrow(cv)),
                        "B%u %%%u MJ_CONST_IMMORTAL is not an immortal PyObject",
                        bi, k);
                }
            }
            if (op == _PyJIT_OP_obj_BufferLeaseRelease) {
                has_lease = 1;
            }
            else if (op == _PyJIT_OP_tpl_Load) {
                has_tpl_load = 1;
            }
            else if (op == _PyJIT_OP_own_Close) {
                if (mj_ins_close_is_nodrain(&b->ir->ins[k]) &&
                    _PyJitClose_MayInvokeDealloc(&b->ir->ins[k]))
                {
                    has_nodrain_close = 1;
                }
            }
            else if (op == _PyJIT_OP_own_CloseCompletedReceiver) {
                has_nodrain_close = 1;
            }
        }

        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t tgt = b->guard_targets[g];
            if (mj_raw_is_exit(tgt)) {
                MJ_VERIFY_CHECK(mj_raw_to_exit(tgt).v < m->cfg->exits.n,
                                "B%u guard[%u]=%d exit out of range [0,%u)",
                                bi, (unsigned)g, tgt, m->cfg->exits.n);
                continue;
            }
            MJ_VERIFY_CHECK(tgt >= 0 && (uint32_t)tgt < nb,
                            "B%u guard[%u]=%d out of range [0,%u)",
                            bi, (unsigned)g, tgt, nb);
            if (!reach[tgt]) {
                reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
        }

        int nsucc = mj_verify_term(m, b, stage, detail);
        int allow_exit = (b->term == MJ_TERM_JUMP ||
                          b->term == MJ_TERM_BRANCH ||
                          b->term == MJ_TERM_CASES);
        for (int i = 0; i < nsucc; i++) {
            int32_t s = b->succ[i];
            if (allow_exit && mj_raw_is_exit(s)) {
                MJ_VERIFY_CHECK(mj_raw_to_exit(s).v < m->cfg->exits.n,
                                "B%u succ[%d]=%d exit out of range [0,%u)",
                                bi, i, s, m->cfg->exits.n);
                continue;
            }
            MJ_VERIFY_CHECK(s >= 0 && (uint32_t)s < nb,
                            "B%u succ[%d]=%d out of range [0,%u)", bi, i, s, nb);
            if (!reach[s]) {
                reach[s] = 1;
                q[qt++] = (uint32_t)s;
            }
        }

        int32_t extras[MJ_AUX_COUNT];
        (void)_PyMethodCfg_AuxEdges(m, jit_block_id((int32_t)b->id), extras);
        for (int i = 0; i < MJ_AUX_COUNT; i++) {
            int32_t eb = extras[i];
            if (eb == -1) {
                continue;
            }
            MJ_VERIFY_CHECK(eb >= 0 && (uint32_t)eb < nb,
                            "B%u aux_edge[%d]=%d out of range [0,%u)",
                            bi, i, eb, nb);
            if (!reach[eb]) {
                reach[eb] = 1;
                q[qt++] = (uint32_t)eb;
            }
        }
    }

    /* Rule 42b & Rule V50: verify CFG target bounds and V45/V50 invariants
     * across every terminated block in m->cfg->blocks (including unreachable blocks). */
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->cfg->blocks[bi];
        if (b->term != MJ_TERM_NONE) {
            mj_verify_block_targets(m, b, stage, detail);
        }
    }

    /* Rule V51 & MJRegion: virtual-iterator and explicit region invariants. */
    mj_verify_region_table(m, stage, detail);
    if (m->regions.nviter_loops > 0) {
        mj_verify_virtual_iters(m, stage, detail);
    }

    /* Rule V61 (strict guard-coupling) & Rule V66 (local SSA owner balance)
     * across all reachable blocks. */
    mj_verify_guard_and_owner_balance_v66(m, reach, nb, stage, detail);
    mj_verify_mat_borrowed_params(m, reach, nb, stage, detail);

    mj_verify_must_raise(m, reach, nb, stage, detail);
    mj_verify_fast_call_contract_v69(m, reach, nb, stage, detail);
    mj_verify_pic_guard_before_effect_v70(m, reach, nb, stage, detail);

    mj_verify_run_dataflow_checks(m, &leaf_cache, reach, nb,
                                  has_lease, has_nodrain_close,
                                  has_drain_cases, has_tpl_load,
                                  stage, detail);

    mj_verify_leaf_cache_free(&leaf_cache);
    PyMem_RawFree(reach);
    PyMem_RawFree(q);
}

/* Rule V54: validate that a proposed MJ_FIXUP_REMAT_SLOT regional rewrite
 * keeps source frame slot `rslot` strictly invariant across the producer
 * block tail and every block in the region up to its retirement `clr_k`:
 * no store/alias of `rslot`, no own.Close (including _PyJIT_CLOSE_NODRAIN),
 * and no release/frame-mutating/frame-observing op may intervene. */
static void
mj_verify_v54_scan_range(const MJMethod *m, uint32_t bi, uint32_t start_k,
                         uint32_t end_k, int16_t rslot, int check_term)
{
    MJVerifyStage stage = MJ_VERIFY_RC;
    const char *detail = "V54";
    const MJBlock *b = &m->cfg->blocks[bi];
    const _PyJitIR *ir = b->ir;
    for (uint32_t k = start_k; k < end_k; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        int sl = -1;
        if (mj_is_cur_frame_slot_store(ir, ins, &sl)) {
            MJ_VERIFY_CHECK(
                sl != rslot,
                "B%u %%%u (V54): rematerialized slot %d overwritten",
                bi, k, (int)rslot);
            continue;
        }
        if (mj_is_cur_frame_slot_load(ir, ins, &sl)) {
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_SlotAddr) {
            uint64_t smask[2];
            int safe_addr = mj_verify_slot_addr_slots(ir, k, smask) &&
                            rslot >= 0 && rslot < 128 &&
                            !mj_leaf_bit_get(smask, (int)rslot);
            MJ_VERIFY_CHECK(
                safe_addr,
                "B%u %%%u (V54): rematerialized slot %d aliased by frame.SlotAddr",
                bi, k, (int)rslot);
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_AddressAt &&
            ins->field == _PyJIT_FIELD_Frame_slots)
        {
            MJ_VERIFY_CHECK(
                ins->imm >= 0 && ins->imm != rslot,
                "B%u %%%u (V54): rematerialized slot %d aliased by AddressAt(%lld)",
                bi, k, (int)rslot, (long long)ins->imm);
            continue;
        }
        MJ_VERIFY_CHECK(
            ins->op != _PyJIT_OP_own_Close,
            "B%u %%%u (V54): rematerialized slot %d crosses own.Close (flags=0x%llx)",
            bi, k, (int)rslot, (unsigned long long)ins->imm);
        MJ_VERIFY_CHECK(
            !_PyJitOp_MayRelease(ins->op),
            "B%u %%%u (V54): rematerialized slot %d crosses release op %s",
            bi, k, (int)rslot, _PyJit_Ops[ins->op].name);
        MJ_VERIFY_CHECK(
            !mj_ins_may_write_frame_slots(ir, ins),
            "B%u %%%u (V54): rematerialized slot %d crosses frame-writing op %s",
            bi, k, (int)rslot, _PyJit_Ops[ins->op].name);
        MJ_VERIFY_CHECK(
            !mj_ins_may_read_frame_slots(ir, ins),
            "B%u %%%u (V54): rematerialized slot %d crosses frame-observing op %s",
            bi, k, (int)rslot, _PyJit_Ops[ins->op].name);
    }
    if (check_term && b->term == MJ_TERM_CASES) {
        const _PyJitOpInfo *ci = &_PyJit_Ops[b->u.cases.call_op];
        MJ_VERIFY_CHECK(
            !ci->frame_args && !ci->binds_args && !ci->dead_frame &&
            !_PyJitOp_MayRelease(b->u.cases.call_op) &&
            !_PyJitOp_WritesField(b->u.cases.call_op, _PyJIT_FIELD_Frame_slots),
            "B%u (V54): rematerialized slot %d crosses unsafe CASES %s",
            bi, (int)rslot, ci->name);
    }
}

void
_PyMethodJit_VerifyRematSlotV54(const MJMethod *m, uint32_t dom_bid,
                                uint32_t st_k, int16_t rslot,
                                const uint32_t *bids, const int32_t *clr_ks,
                                int nblks)
{
    MJVerifyStage stage = MJ_VERIFY_RC;
    const char *detail = "V54";
    MJ_VERIFY_CHECK(rslot >= 0 && dom_bid < m->cfg->nblocks,
                    "B%u (V54): invalid remat slot %d", dom_bid, (int)rslot);
    const MJBlock *dom = &m->cfg->blocks[dom_bid];
    MJ_VERIFY_CHECK(st_k < dom->ir->nins,
                    "B%u (V54): st_k=%u >= nins=%u", dom_bid, st_k, dom->ir->nins);
    mj_verify_v54_scan_range(m, dom_bid, st_k + 1, dom->ir->nins, rslot, 1);
    for (int i = 0; i < nblks; i++) {
        uint32_t bi = bids[i];
        MJ_VERIFY_CHECK(bi < m->cfg->nblocks,
                        "B%u (V54): region block out of range", bi);
        const MJBlock *b = &m->cfg->blocks[bi];
        uint32_t end_k = (clr_ks[i] >= 0) ? (uint32_t)clr_ks[i] : b->ir->nins;
        mj_verify_v54_scan_range(m, bi, 0, end_k, rslot, clr_ks[i] < 0);
    }
}

/* Rule V61 (strict 1-to-1 guard/snapshot coupling): every guard index gi in
 * [0, b->nguards) is referenced by at most one instruction in b->ir->ins[],
 * and its _PyJitSnap home slice lies in [0, ir->nhomes]. */
static void
mj_verify_block_guard_coupling_v61(const MJMethod *m, const MJBlock *b,
                                   MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    const _PyJitIR *ir = b->ir;
    if (b->nguards == 0) {
        return;
    }
    MJ_VERIFY_CHECK(b->nguards == ir->nsnaps,
                    "B%u (V61): nguards=%u != ir->nsnaps=%u",
                    bi, (unsigned)b->nguards, ir->nsnaps);
    MJ_VERIFY_CHECK(b->nguards <= MJ_MAX_BLOCK_GUARDS,
                    "B%u (V61): nguards=%u > MJ_MAX_BLOCK_GUARDS=%u",
                    bi, (unsigned)b->nguards, (unsigned)MJ_MAX_BLOCK_GUARDS);
    uint8_t seen_guard[MJ_MAX_BLOCK_GUARDS];
    memset(seen_guard, 0, b->nguards);
    for (uint16_t g = 0; g < b->nguards; g++) {
        const _PyJitSnap *s = _PyMethodCfg_GuardSnap(m, jit_block_id((int32_t)b->id), g);
        MJ_VERIFY_CHECK(s->nhomes == 0 ||
                        (s->homes <= ir->nhomes &&
                         s->nhomes <= ir->nhomes - s->homes),
                        "B%u (V61): snap[%u] homes [%u..%u) out of range (nhomes=%u)",
                        bi, (unsigned)g, s->homes, s->homes + s->nhomes,
                        ir->nhomes);
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t s = ir->ins[k].snap;
        if (s != _PyJIT_NO_SNAP) {
            MJ_VERIFY_CHECK(s < b->nguards,
                            "B%u %%%u (V61): snap=%u >= nguards=%u",
                            bi, k, (unsigned)s, (unsigned)b->nguards);
            MJ_VERIFY_CHECK(!seen_guard[s],
                            "B%u %%%u (V61): duplicate guard snap=%u",
                            bi, k, (unsigned)s);
            seen_guard[s] = 1;
        }
    }
}

static int
mj_v66_is_uncounted_at(const MJBlock *b, uint32_t k, uint32_t at,
                       _PyJitFacts **facts_p, int *facts_ready)
{
    const _PyJitIR *ir = b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    if (_PyMethodOpt_InsResultIsUncounted(ins)) {
        return 1;
    }
    if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
        _PyJitRef src = _PyJitIR_Operands(ir, ins)[0];
        if (src < k) {
            if (_PyMethodOpt_InsResultIsUncounted(&ir->ins[src])) {
                return 1;
            }
            int sl = -1;
            if (mj_is_cur_frame_slot_load(ir, &ir->ins[src], &sl) &&
                sl >= 0 && sl < 64 &&
                ((b->always_uncounted_slots | b->always_int_slots |
                  b->always_float_slots) & (UINT64_C(1) << sl)) != 0)
            {
                return 1;
            }
        }
    }
    if (!*facts_ready) {
        _PyJitFacts *f = _PyJitFacts_BuildNew(ir);
        *facts_p = f;
        *facts_ready = (f != NULL) ? 1 : -1;
        if (*facts_ready == 1 &&
            (b->always_int_slots | b->always_float_slots |
             b->always_uncounted_slots) != 0)
        {
            for (uint32_t fk = 0; fk < ir->nins; fk++) {
                int fsl = -1;
                if (mj_is_cur_frame_slot_load(ir, &ir->ins[fk], &fsl) &&
                    fsl >= 0 && fsl < 64)
                {
                    if (b->always_int_slots & (UINT64_C(1) << fsl)) {
                        _PyJitFacts_SeedFact(f, (_PyJitRef)fk,
                                             _PyJIT_FACT_INLINE_INT);
                    }
                    else if (b->always_float_slots & (UINT64_C(1) << fsl)) {
                        _PyJitFacts_SeedFact(f, (_PyJitRef)fk,
                                             _PyJIT_FACT_INLINE_FLOAT);
                    }
                }
            }
        }
    }
    if (*facts_ready < 0) {
        return -1;
    }
    if (*facts_ready == 1) {
        const _PyJitFacts *facts = *facts_p;
        if (_PyJitFacts_Uncounted(facts, (_PyJitRef)k, at)) {
            return 1;
        }
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            _PyJitRef src = _PyJitIR_Operands(ir, ins)[0];
            if (src < k && _PyJitFacts_Uncounted(facts, src, at)) {
                return 1;
            }
        }
    }
    return 0;
}

/* Returns 1 if `o` may be consumed at `at`, 0 if double-consume, or -1 if
 * verification cannot complete due to fact-table OOM. */
static int
mj_v66_can_consume(const MJBlock *b, _PyJitRef o, uint32_t at,
                   const uint8_t *state, _PyJitFacts **facts_p,
                   int *facts_ready)
{
    if (state[o] == 1 || state[o] == 4) {
        return 1;
    }
    /* After a mid-block guard proves `o` uncounted (e.g. inline int), elide_rc
     * may elide a subsequent own.Dup(o) and reuse `o` directly even though `o`
     * was already transferred while potentially counted before the guard. */
    if (state[o] == 3) {
        return mj_v66_is_uncounted_at(b, o, at, facts_p, facts_ready);
    }
    return 0;
}

/* Verify ownership obligations at guard instruction `k`'s departure without
 * conflating snapshot captures with fallthrough ownership state.  Counts
 * unique RESTORE_STORE ownership transfers per owned SSA temp so duplicate
 * owning homes and dropped deferred stores are both caught.  Returns 0
 * normally, or -1 if fact-table OOM prevents completing the check. */
static int
mj_v66_check_guard_departure(const MJMethod *m, const MJBlock *b, uint32_t k,
                             uint16_t snap_idx, const _PyJitRef *owner_of,
                             const uint8_t *state, uint8_t *snap_transfers,
                             _PyJitFacts **v66_facts, int *v66_facts_ready,
                             MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    const _PyJitIR *ir = b->ir;
    if (snap_idx >= ir->nsnaps) {
        return 0;
    }
    const _PyJitSnap *sn = &ir->snaps[snap_idx];
    uint32_t first = sn->homes;
    uint32_t end = first + sn->nhomes;
    if (end > ir->nhomes) {
        end = ir->nhomes;
    }
    for (uint32_t h = first; h < end; h++) {
        const _PyJitHome *hm = &ir->homes[h];
        _PyJitRef r = hm->value;
        if (r < k && owner_of[r] != _PyJIT_NO_REF) {
            _PyJitRef o = owner_of[r];
            MJ_VERIFY_CHECK(state[o] != 2,
                            "B%u %%%u (V66): guard snap %u home uses closed owned SSA temp %%%u",
                            bi, k, (unsigned)snap_idx, (unsigned)o);
            if (hm->restore == _PyJIT_RESTORE_STORE &&
                snap_transfers[o] < UINT8_MAX)
            {
                snap_transfers[o]++;
            }
        }
    }
    int rc = 0;
    for (uint32_t o = 0; o < k; o++) {
        uint8_t ntr = snap_transfers[o];
        if (ntr == 0) {
            if (state[o] != 1) {
                continue;
            }
            int unc = mj_v66_is_uncounted_at(b, o, k, v66_facts, v66_facts_ready);
            if (unc < 0) {
                rc = -1;
                break;
            }
            MJ_VERIFY_CHECK(unc != 0,
                            "B%u %%%u (V66): guard snap %u departs with leaked owned SSA temp %%%u (%s)",
                            bi, k, (unsigned)snap_idx, (unsigned)o,
                            _PyJit_Ops[ir->ins[o].op].name);
        }
        else if (ntr > 1 || state[o] == 3) {
            int unc = mj_v66_is_uncounted_at(b, o, k, v66_facts, v66_facts_ready);
            if (unc < 0) {
                rc = -1;
                break;
            }
            MJ_VERIFY_CHECK(unc != 0,
                            "B%u %%%u (V66): guard snap %u transfers owned SSA temp %%%u (%s) %u times (state=%u)",
                            bi, k, (unsigned)snap_idx, (unsigned)o,
                            _PyJit_Ops[ir->ins[o].op].name,
                            (unsigned)ntr, (unsigned)state[o]);
        }
    }
    for (uint32_t h = first; h < end; h++) {
        _PyJitRef r = ir->homes[h].value;
        if (r < k && owner_of[r] != _PyJIT_NO_REF) {
            snap_transfers[owner_of[r]] = 0;
        }
    }
    return rc;
}

static void
mj_v66_check_term_snaps_and_leaks(const MJMethod *m, const MJBlock *b,
                                  const _PyJitRef *owner_of, uint8_t *state,
                                  _PyJitFacts **v66_facts, int *v66_facts_ready,
                                  MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;

    /* 4. Account for terminator uses & ownership transfers. */
    MJTermUseIter tit = {0};
#define MJ_TERM_EMIT_VAL(slot) (tit.refs[tit.count++] = (slot))
    MJ_TERM_VISIT_REFS(b, MJ_TERM_EMIT_VAL);
#undef MJ_TERM_EMIT_VAL
    _PyJitRef r;
    while (mj_term_use_next(&tit, &r)) {
        if (r < nins && owner_of[r] != _PyJIT_NO_REF) {
            _PyJitRef o = owner_of[r];
            MJ_VERIFY_CHECK(state[o] != 2,
                            "B%u (V66/B3): terminator uses closed owned SSA temp %%%u",
                            bi, (unsigned)o);
        }
    }
    if (b->term == MJ_TERM_CASES) {
        uint8_t sp = _PyJit_Ops[b->u.cases.call_op].spends;
        if (sp != 0) {
            for (int i = 0; i < b->u.cases.call_nargs; i++) {
                if ((sp & (1u << i)) != 0) {
                    _PyJitRef r = b->u.cases.call_args[i];
                    if (r < nins && owner_of[r] != _PyJIT_NO_REF) {
                        _PyJitRef o = owner_of[r];
                        int cc = mj_v66_can_consume(b, o, nins, state,
                                                    v66_facts, v66_facts_ready);
                        if (cc < 0) {
                            return;
                        }
                        MJ_VERIFY_CHECK(cc > 0,
                                        "B%u (V66/B3): double-consume (CASES %s arg %d) of owned SSA temp %%%u (state=%u)",
                                        bi, _PyJit_Ops[b->u.cases.call_op].name,
                                        i, (unsigned)o, (unsigned)state[o]);
                        state[o] = 3;
                    }
                }
            }
        }
    }
    else if (b->term == MJ_TERM_GEN_SUSPEND) {
        _PyJitRef r = b->u.gen_suspend.value;
        if (r < nins && owner_of[r] != _PyJIT_NO_REF) {
            _PyJitRef o = owner_of[r];
            int cc = mj_v66_can_consume(b, o, nins, state,
                                        v66_facts, v66_facts_ready);
            if (cc < 0) {
                return;
            }
            MJ_VERIFY_CHECK(cc > 0,
                            "B%u (V66/B3): double-consume (GEN_SUSPEND) of owned SSA temp %%%u (state=%u)",
                            bi, (unsigned)o, (unsigned)state[o]);
            state[o] = 3;
        }
    }
    else if (b->term == MJ_TERM_GEN_RETURN) {
        _PyJitRef r = b->u.gen_return.value;
        if (r < nins && owner_of[r] != _PyJIT_NO_REF) {
            _PyJitRef o = owner_of[r];
            int cc = mj_v66_can_consume(b, o, nins, state,
                                        v66_facts, v66_facts_ready);
            if (cc < 0) {
                return;
            }
            MJ_VERIFY_CHECK(cc > 0,
                            "B%u (V66/B3): double-consume (GEN_RETURN) of owned SSA temp %%%u (state=%u)",
                            bi, (unsigned)o, (unsigned)state[o]);
            state[o] = 3;
        }
    }

    /* 5. Verify zero leaked counted owned SSA temps at fallthrough block end. */
    for (uint32_t k = 0; k < nins; k++) {
        if (state[k] == 1) {
            int unc = mj_v66_is_uncounted_at(b, k, nins, v66_facts, v66_facts_ready);
            if (unc < 0) {
                return;
            }
            MJ_VERIFY_CHECK(unc != 0,
                            "B%u %%%u (V66/B3): leaked owned SSA temp (%s) without close/store/transfer",
                            bi, k, _PyJit_Ops[ir->ins[k].op].name);
        }
    }
}

/* Step 2 of V66: account for ownership consumption and slot-transfer reclaims
 * at instruction `k`.  Returns 0 normally, or -1 on fact-table OOM. */
static int
mj_v66_step_consume(const MJMethod *m, const MJBlock *b, uint32_t k,
                    const _PyJitRef *owner_of, uint8_t *state,
                    _PyJitRef *slot_owner, _PyJitFacts **v66_facts,
                    int *v66_facts_ready, MJVerifyStage stage,
                    const char *detail)
{
    uint32_t bi = b->id;
    const _PyJitIR *ir = b->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];

    int cur_sl = -1;
    if (mj_is_cur_frame_slot_store(ir, ins, &cur_sl)) {
        _PyJitRef val = args[1];
        _PyJitRef o = (val < k) ? owner_of[val] : _PyJIT_NO_REF;
        _PyJitRef old_o = (cur_sl >= 0 && cur_sl < MJ_DEAD_STORE_SLOTS)
            ? slot_owner[cur_sl] : _PyJIT_NO_REF;
        if (old_o != _PyJIT_NO_REF && old_o != o && state[old_o] == 3) {
            state[old_o] = 1;
        }
        if (o != _PyJIT_NO_REF && o != old_o) {
            int cc = mj_v66_can_consume(b, o, k, state, v66_facts, v66_facts_ready);
            if (cc < 0) {
                return -1;
            }
            MJ_VERIFY_CHECK(cc > 0,
                            "B%u %%%u (V66/B3): double-consume (Frame.slots[%d]) of owned SSA temp %%%u (state=%u)",
                            bi, k, cur_sl, (unsigned)o, (unsigned)state[o]);
            state[o] = 3;
        }
        if (cur_sl >= 0 && cur_sl < MJ_DEAD_STORE_SLOTS) {
            slot_owner[cur_sl] = o;
        }
        return 0;
    }
    if (mj_is_cur_frame_slot_load(ir, ins, &cur_sl)) {
        if (cur_sl >= 0 && cur_sl < MJ_DEAD_STORE_SLOTS) {
            slot_owner[cur_sl] = _PyJIT_NO_REF;
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_frame_SlotAddr) {
        for (int s = 0; s < MJ_DEAD_STORE_SLOTS; s++) {
            slot_owner[s] = _PyJIT_NO_REF;
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt &&
        ins->field == _PyJIT_FIELD_Frame_slots)
    {
        if (ins->imm >= 0 && ins->imm < MJ_DEAD_STORE_SLOTS) {
            slot_owner[ins->imm] = _PyJIT_NO_REF;
        }
        else {
            for (int s = 0; s < MJ_DEAD_STORE_SLOTS; s++) {
                slot_owner[s] = _PyJIT_NO_REF;
            }
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1 && args[0] < k) {
        _PyJitRef o = owner_of[args[0]];
        if (o != _PyJIT_NO_REF) {
            MJ_VERIFY_CHECK(state[o] == 1 || state[o] == 4,
                            "B%u %%%u (V66/B3): double-consume (own.Close) of owned SSA temp %%%u (state=%u)",
                            bi, k, (unsigned)o, (unsigned)state[o]);
            state[o] = 2;
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_tpl_Store && ins->nargs >= 1 && args[0] < k) {
        _PyJitRef o = owner_of[args[0]];
        if (o != _PyJIT_NO_REF && state[o] == 1) {
            state[o] = 4;
        }
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op) &&
        ins->field < _PyJIT_FIELD_COUNT &&
        (_PyJit_Fields[ins->field].owned ||
         ins->field == _PyJIT_FIELD_Object_type) &&
        ins->nargs >= 2 && args[ins->nargs - 1] < k)
    {
        _PyJitRef o = owner_of[args[ins->nargs - 1]];
        if (o != _PyJIT_NO_REF) {
            int cc = mj_v66_can_consume(b, o, k, state, v66_facts, v66_facts_ready);
            if (cc < 0) {
                return -1;
            }
            MJ_VERIFY_CHECK(cc > 0,
                            "B%u %%%u (V66/B3): double-consume (store %s) of owned SSA temp %%%u (state=%u)",
                            bi, k, _PyJit_Fields[ins->field].name,
                            (unsigned)o, (unsigned)state[o]);
            state[o] = 3;
        }
        return 0;
    }
    if (ins->op == _PyJIT_OP_mem_Store64 && ins->nargs >= 2 &&
        args[1] < k && _PyJitIR_Spends(ir, k, 1))
    {
        _PyJitRef o = owner_of[args[1]];
        if (o != _PyJIT_NO_REF) {
            int cc = mj_v66_can_consume(b, o, k, state, v66_facts, v66_facts_ready);
            if (cc < 0) {
                return -1;
            }
            MJ_VERIFY_CHECK(cc > 0,
                            "B%u %%%u (V66/B3): double-consume (mem.Store64) of owned SSA temp %%%u (state=%u)",
                            bi, k, (unsigned)o, (unsigned)state[o]);
            state[o] = 3;
        }
        return 0;
    }
    if (info->spends != 0) {
        for (int i = 0; i < ins->nargs; i++) {
            if ((info->spends & (1u << i)) != 0 && args[i] < k) {
                _PyJitRef o = owner_of[args[i]];
                if (o != _PyJIT_NO_REF) {
                    int cc = mj_v66_can_consume(b, o, k, state,
                                                v66_facts, v66_facts_ready);
                    if (cc < 0) {
                        return -1;
                    }
                    MJ_VERIFY_CHECK(cc > 0,
                                    "B%u %%%u (V66/B3): double-consume (%s arg %d) of owned SSA temp %%%u (state=%u)",
                                    bi, k, info->name, i,
                                    (unsigned)o, (unsigned)state[o]);
                    state[o] = 3;
                }
            }
        }
    }
    if (mj_ins_may_write_frame_slots(ir, ins)) {
        for (int s = 0; s < MJ_DEAD_STORE_SLOTS; s++) {
            slot_owner[s] = _PyJIT_NO_REF;
        }
    }
    return 0;
}

/* Rule V66 (Method-JIT local SSA owner-balance verifier):
 * Every owned SSA temp (rep == WORD && own == _PyJIT_OWN_OWNED, e.g., own.Dup)
 * produced in a block is consumed exactly once (closed via own.Close, stored
 * into an owned field / Frame.slots / trace.TplStore / owning mem.Store64, or
 * spent by a consuming C call / terminator), and balanced at every guard
 * departure via that guard's snapshot, with zero double-consumes, zero
 * use-after-close (including via val.AsObject / val.FromObject aliases), and
 * zero leaked owned SSA temps. */
static void
mj_verify_block_owner_balance_v66(const MJMethod *m, const MJBlock *b,
                                  const MJSnapBlockPlan *bp,
                                  MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;
    if (nins == 0) {
        return;
    }

    int has_owned = 0;
    for (uint32_t k = 0; k < nins; k++) {
        if (ir->ins[k].rep == _PyJIT_REP_WORD &&
            ir->ins[k].own == _PyJIT_OWN_OWNED)
        {
            has_owned = 1;
            break;
        }
    }
    if (!has_owned) {
        return;
    }

    _PyJitRef owner_stack[512];
    uint8_t state_stack[512];
    uint8_t xfer_stack[512];
    _PyJitRef *owner_of = (nins <= 512)
        ? owner_stack
        : PyMem_RawMalloc((size_t)nins * sizeof(_PyJitRef));
    uint8_t *state = (nins <= 512)
        ? state_stack
        : PyMem_RawMalloc((size_t)nins);
    uint8_t *snap_transfers = (nins <= 512)
        ? xfer_stack
        : PyMem_RawMalloc((size_t)nins);
    if (owner_of == NULL || state == NULL || snap_transfers == NULL) {
        if (owner_of != owner_stack) {
            PyMem_RawFree(owner_of);
        }
        if (state != state_stack) {
            PyMem_RawFree(state);
        }
        if (snap_transfers != xfer_stack) {
            PyMem_RawFree(snap_transfers);
        }
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return;
    }
    for (uint32_t k = 0; k < nins; k++) {
        owner_of[k] = _PyJIT_NO_REF;
        state[k] = 0;
        snap_transfers[k] = 0;
    }

    _PyJitRef slot_owner[MJ_DEAD_STORE_SLOTS];
    for (int s = 0; s < MJ_DEAD_STORE_SLOTS; s++) {
        slot_owner[s] = _PyJIT_NO_REF;
    }
    _PyJitFacts *v66_facts = NULL;
    int v66_facts_ready = 0;

    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];

        if (bp != NULL && mj_store_decision_is_skipped(mj_block_store_decision(bp, k))) {
            MJ_VERIFY_CHECK(ins->snap == _PyJIT_NO_SNAP,
                            "B%u %%%u (V66): skipped instruction must not carry a guard snapshot",
                            bi, k);
            continue;
        }

        for (int i = 0; i < ins->nargs; i++) {
            _PyJitRef r = args[i];
            if (r < k && owner_of[r] != _PyJIT_NO_REF) {
                _PyJitRef o = owner_of[r];
                MJ_VERIFY_CHECK(state[o] != 2,
                                "B%u %%%u (V66/B3): %s arg %d uses closed owned SSA temp %%%u",
                                bi, k, info->name, i, (unsigned)o);
            }
        }
        if (ins->keeper != _PyJIT_NO_REF && ins->keeper < k &&
            owner_of[ins->keeper] != _PyJIT_NO_REF)
        {
            _PyJitRef o = owner_of[ins->keeper];
            MJ_VERIFY_CHECK(state[o] != 2,
                            "B%u %%%u (V66/B3): %s keeper uses closed owned SSA temp %%%u",
                            bi, k, info->name, (unsigned)o);
        }
        if (ins->snap != _PyJIT_NO_SNAP &&
            mj_v66_check_guard_departure(m, b, k, ins->snap, owner_of, state,
                                         snap_transfers, &v66_facts,
                                         &v66_facts_ready, stage, detail) < 0)
        {
            goto cleanup;
        }
        if (mj_v66_step_consume(m, b, k, owner_of, state, slot_owner,
                                &v66_facts, &v66_facts_ready, stage,
                                detail) < 0)
        {
            goto cleanup;
        }
        if (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_OWNED) {
            owner_of[k] = (_PyJitRef)k;
            state[k] = 1;
        }
        else if ((ins->op == _PyJIT_OP_val_AsObject ||
                  ins->op == _PyJIT_OP_val_FromObject) &&
                 ins->nargs == 1 && args[0] < k)
        {
            owner_of[k] = owner_of[args[0]];
        }
    }

    mj_v66_check_term_snaps_and_leaks(m, b, owner_of, state,
                                      &v66_facts, &v66_facts_ready,
                                      stage, detail);

cleanup:
    if (owner_of != owner_stack) {
        PyMem_RawFree(owner_of);
    }
    if (state != state_stack) {
        PyMem_RawFree(state);
    }
    if (snap_transfers != xfer_stack) {
        PyMem_RawFree(snap_transfers);
    }
}

static void
mj_verify_guard_and_owner_balance_v66(const MJMethod *m, const uint8_t *reach,
                                      uint32_t reach_nb, MJVerifyStage stage,
                                      const char *detail)
{
    uint32_t limit = m->cfg->nblocks < reach_nb ? m->cfg->nblocks : reach_nb;
    for (uint32_t bi = 0; bi < limit; bi++) {
        if (reach[bi]) {
            mj_verify_block_guard_coupling_v61(m, &m->cfg->blocks[bi], stage, detail);
            mj_verify_block_owner_balance_v66(m, &m->cfg->blocks[bi], NULL,
                                              stage, detail);
        }
    }
}

void
_PyMethodJit_VerifySnapPlanV66(const MJMethod *m, const uint8_t *reachable,
                               const MJSnapPlan *plan)
{
    if (m == NULL || reachable == NULL || plan == NULL ||
        plan->blocks == NULL || m->cfg->nblocks == 0)
    {
        return;
    }
    uint32_t limit = m->cfg->nblocks < plan->nblocks ? m->cfg->nblocks : plan->nblocks;
    for (uint32_t bi = 0; bi < limit; bi++) {
        if (!reachable[bi]) {
            continue;
        }
        const MJSnapBlockPlan *bp = &plan->blocks[bi];
        if (bp->nskipped == 0 && !bp->has_snaps) {
            continue;
        }
        mj_verify_block_guard_coupling_v61(m, &m->cfg->blocks[bi],
                                           MJ_VERIFY_PRE_CODEGEN, "snap-plan");
        mj_verify_block_owner_balance_v66(m, &m->cfg->blocks[bi], bp,
                                          MJ_VERIFY_PRE_CODEGEN, "snap-plan");
    }
}

static int
mj_v81_target_reaches_interpret_word(const MJMethod *m, MJTarget gt,
                                     uint32_t word)
{
    if (mj_target_is_exit(gt)) {
        const MJExitAction *act = _PyMethodCfg_ExitAction(m, mj_target_exit(gt));
        return act->kind == MJ_EXIT_INTERPRET && act->word == word;
    }
    if (!mj_target_is_block(gt)) {
        return 0;
    }
    JitBlockId bid = mj_target_block(gt);
    uint32_t nb = m->cfg->nblocks;
    for (int hop = 0; hop < 4; hop++) {
        if (!jit_block_is_valid(bid) || (uint32_t)bid.v >= nb) {
            return 0;
        }
        MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
        if (tk == MJ_TERM_EXIT_INTERPRET) {
            return _PyMethodCfg_TermExit(m, bid)->word == word;
        }
        if (tk == MJ_TERM_JUMP && _PyMethodCfg_NumGuards(m, bid) == 0) {
            bid = _PyMethodCfg_Succ(m, bid, 0);
            continue;
        }
        return 0;
    }
    return 0;
}

static int
mj_v80_entry_is_uncond_bail(const MJMethod *m, JitBlockId bid)
{
    uint32_t nb = m->cfg->nblocks;
    for (int hop = 0; hop < 4; hop++) {
        if (!jit_block_is_valid(bid) || (uint32_t)bid.v >= nb) {
            return 0;
        }
        if (_PyMethodCfg_NumGuards(m, bid) != 0) {
            return 0;
        }
        const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bid);
        for (uint32_t k = 0; k < ir->nins; k++) {
            uint16_t op = ir->ins[k].op;
            if (op != _PyJIT_OP_core_Const &&
                op != _PyJIT_OP_core_Frame &&
                op != _PyJIT_OP_core_Thread)
            {
                return 0;
            }
        }
        MJTermKind tk = _PyMethodCfg_TermKind(m, bid);
        if (tk == MJ_TERM_EXIT_INTERPRET) {
            return 1;
        }
        if (tk == MJ_TERM_JUMP) {
            bid = _PyMethodCfg_Succ(m, bid, 0);
            continue;
        }
        return 0;
    }
    return 0;
}

/* Post-codegen unit contract verifier (Rules V80, V81, and E6):
 * Called at the end of mj_emit_place_and_attach() in asserts builds to verify
 * that the placed unit's entries[], rejoin_bits, Jump.Warm headers/adapters,
 * and external-entry carry invariants agree with the authoritative
 * MJWordEntryPlan table. */
void
_PyMethodJit_VerifyPublishedUnit(const MJMethod *m,
                                 const MJWordEntryPlan *entry_plan,
                                 const uint8_t *reachable,
                                 const uint8_t *block_carry_in,
                                 const int32_t *block_hot_word,
                                 int32_t w0_entry_block)
{
    if (m == NULL || m->unit == NULL || m->unit->entries == NULL ||
        m->unit->method_meta == NULL || entry_plan == NULL ||
        reachable == NULL)
    {
        return;
    }
    MJVerifyStage stage = MJ_VERIFY_POST_CODEGEN;
    const char *detail = "unit-contracts";
    const _PyJitUnit *unit = m->unit;
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    uint32_t nb = m->cfg->nblocks;

    MJ_VERIFY_CHECK(unit->nwords == m->nwords,
                    "V80: unit->nwords=%u != m->nwords=%u",
                    unit->nwords, m->nwords);

    /* V80 (CanRejoin <-> Entry Table Exactness) + E6 (External Entry Zero-Carry-In) */
    for (uint32_t w = 0; w < unit->nwords; w++) {
        const MJWordEntryPlan *wp = &entry_plan[w];
        const void *addr = unit->entries[w];
        int can_rejoin = _PyJitUnit_CanRejoin(unit, w);

        if (!m->winfo[w].is_head) {
            MJ_VERIFY_CHECK(!wp->want_ext_entry && !wp->can_rejoin && !can_rejoin,
                            "V80: non-head word %u has ext/rejoin set", w);
            MJ_VERIFY_CHECK(unit->arms[w] == 0,
                            "V80: non-head word %u has arms=%u",
                            w, (unsigned)unit->arms[w]);
            MJ_VERIFY_CHECK(addr == (const void *)_PyEval_JitBadEntry,
                            "V80: non-head word %u entry=%p != JitBadEntry",
                            w, addr);
            continue;
        }

        int in_hot = (unit->code.start != NULL &&
                      (const uint8_t *)addr >= unit->code.start &&
                      (const uint8_t *)addr < unit->code.start + unit->code.size);
        int in_cold = (unit->cold_code.start != NULL &&
                       (const uint8_t *)addr >= unit->cold_code.start &&
                       (const uint8_t *)addr < unit->cold_code.start + unit->cold_code.size);
        int in_rx = in_hot || in_cold;
        int is_diverted = _PyJit_IsDiverted(unit, w);
        int is_return = (_PyIR_HandlerFamily[m->winfo[w].handler] == IR_FAMILY_Return);

        MJ_VERIFY_CHECK(wp->can_rejoin == (uint8_t)can_rejoin,
                        "V80: word %u plan can_rejoin=%u != unit CanRejoin=%d",
                        w, (unsigned)wp->can_rejoin, can_rejoin);

        if (wp->want_ext_entry) {
            MJ_VERIFY_CHECK(m->winfo[w].lowered && unit->arms[w] != 0,
                            "V80: word %u want_ext_entry but lowered=%u arms=%u",
                            w, (unsigned)m->winfo[w].lowered,
                            (unsigned)unit->arms[w]);
            MJ_VERIFY_CHECK(wp->entry_bid >= 0 && (uint32_t)wp->entry_bid < nb &&
                            reachable[wp->entry_bid],
                            "V80: word %u want_ext_entry with invalid/unreachable B%d",
                            w, wp->entry_bid);
            JitBlockId ebid = jit_block_id(wp->entry_bid);
            MJ_VERIFY_CHECK(!_PyMethodCfg_NoExtEntry(m, ebid),
                            "V80: word %u want_ext_entry on NoExtEntry B%d",
                            w, wp->entry_bid);
            MJ_VERIFY_CHECK(!wp->is_uncond_bail && !mj_v80_entry_is_uncond_bail(m, ebid),
                            "V80/L1: word %u compiled external entry B%d unconditionally "
                            "bails to _PyEval_JitInterpret",
                            w, wp->entry_bid);
            MJ_VERIFY_CHECK(in_rx,
                            "V80: word %u want_ext_entry addr=%p outside unit RX pools",
                            w, addr);
            MJ_VERIFY_CHECK(addr != meta->shared_interpret_stub,
                            "V80: word %u want_ext_entry points to shared_interpret_stub",
                            w);
            MJ_VERIFY_CHECK(!is_diverted,
                            "V80: word %u newly placed unit entry is diverted", w);

            /* E6: External entry must have zero register carries on entry. */
            if (block_carry_in != NULL) {
                uint8_t ckind = block_carry_in[wp->entry_bid];
                MJ_VERIFY_CHECK(ckind != (uint8_t)MJ_CARRY_IN_UNIFORM,
                                "E6: external entry word %u targets B%d with uniform carry-in",
                                w, wp->entry_bid);
                if (ckind == (uint8_t)MJ_CARRY_IN_SPLIT) {
                    MJ_VERIFY_CHECK(
                        (block_hot_word == NULL || block_hot_word[wp->entry_bid] < 0) &&
                        wp->entry_bid != w0_entry_block &&
                        (wp->entry_reasons &
                         (MJ_ENTRY_FUNC | MJ_ENTRY_CALL_CONT |
                          MJ_ENTRY_GEN_RESUME)) == 0,
                        "E6: hot/inline external entry word %u targets split-carry B%d",
                        w, wp->entry_bid);
                }
            }
        }
        else {
            MJ_VERIFY_CHECK(!can_rejoin,
                            "V80: word %u !want_ext_entry but CanRejoin==1", w);
            MJ_VERIFY_CHECK(addr == (const void *)_PyEval_JitInterpret ||
                            (meta->shared_interpret_stub != NULL &&
                             addr == meta->shared_interpret_stub),
                            "V80: word %u !want_ext_entry has non-interpret entry=%p",
                            w, addr);
        }

        int expect_rejoin =
            (unit->arms[w] != 0 &&
             in_rx &&
             addr != meta->shared_interpret_stub &&
             !is_diverted &&
             !is_return &&
             !wp->is_guarded_adapter &&
             !wp->is_uncond_bail);
        MJ_VERIFY_CHECK(can_rejoin == expect_rejoin,
                        "V80: word %u CanRejoin=%d != expected=%d "
                        "(arms=%u in_rx=%d shared_stub=%d diverted=%d ret=%d "
                        "guarded_jw=%d uncond_bail=%d)",
                        w, can_rejoin, expect_rejoin,
                        (unsigned)unit->arms[w], in_rx,
                        addr == meta->shared_interpret_stub, is_diverted,
                        is_return, (int)wp->is_guarded_adapter,
                        (int)wp->is_uncond_bail);
    }

    /* V81: Loop Header Enterability & Guarded Jump.Warm Anti-Livelock */
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].handler != ROP_HANDLER_Jump_Warm)
        {
            continue;
        }
        int tgt = _PyIR_StaticTarget(m->words, w);
        if (tgt >= 0 && (uint32_t)tgt < m->nwords &&
            m->winfo[tgt].is_head && m->winfo[tgt].lowered)
        {
            uint32_t hdr = (uint32_t)tgt;
            int32_t hdr_eb = m->winfo[hdr].entry_block;
            if (hdr_eb >= 0 && (uint32_t)hdr_eb < nb && reachable[hdr_eb]) {
                JitBlockId hdr_id = jit_block_id(hdr_eb);
                /* Inner loops nested inside a live virtual-iterator or 2D
                 * buffer-lease region are intentionally sealed NoExtEntry by
                 * V55/V59 (outer virtual state is unmaterialized) and cannot
                 * have an external entry (V80). */
                if (_PyMethodCfg_BlockViterMask(m, hdr_id) == 0 &&
                    _PyMethodCfg_BlockLeaseMask(m, hdr_id) == 0)
                {
                    const MJWordEntryPlan *hwp = &entry_plan[hdr];
                    MJ_VERIFY_CHECK(hwp->want_ext_entry,
                                    "V81: Jump.Warm word %u targets lowered header word %u "
                                    "(B%d) without valid compiled external entry "
                                    "(no_ext=%d uncond_bail=%u reasons=0x%x)",
                                    w, hdr, hdr_eb,
                                    _PyMethodCfg_NoExtEntry(m, hdr_id),
                                    (unsigned)hwp->is_uncond_bail,
                                    (unsigned)hwp->entry_reasons);
                    MJ_VERIFY_CHECK(hwp->can_rejoin || hwp->is_guarded_adapter,
                                    "V81: Jump.Warm header word %u is neither rejoinable "
                                    "nor a guarded adapter",
                                    hdr);
                }
            }
        }

        /* Anti-livelock: no guarded adapter on Jump.Warm word w may bail back
         * to MJ_EXIT_INTERPRET(w). */
        int32_t eb = m->winfo[w].entry_block;
        if (eb >= 0 && (uint32_t)eb < nb && reachable[eb]) {
            JitBlockId ebid = jit_block_id(eb);
            uint16_t ng = _PyMethodCfg_NumGuards(m, ebid);
            if (_PyMethodCfg_IsCold(m, ebid) && ng > 0) {
                for (uint16_t g = 0; g < ng; g++) {
                    MJTarget gt = _PyMethodCfg_GuardTargetEx(m, ebid, g);
                    MJ_VERIFY_CHECK(!mj_v81_target_reaches_interpret_word(m, gt, w),
                                    "V81: guarded Jump.Warm adapter B%d on word %u "
                                    "guard %u bails to MJ_EXIT_INTERPRET(%u) (livelock)",
                                    eb, w, (unsigned)g, w);
                }
            }
        }
    }
}

#undef MJ_VERIFY_CHECK
#endif  /* _PY_JIT_SUPPORTED && (!NDEBUG || Py_DEBUG) */
