/*
 * Owns assert-mode CFG-SSA, template-slot, virtual-iterator, guard-coupling, and ownership verification for the method JIT.
 * Layer 1 — debug-gated structural verifier invoked after expansion, each pipeline pass, and before codegen.
 * Invariant — every reachable block, guard edge, viter region, and owned SSA ref is checked without mutating the IR.
 * Excludes the release-build no-op stub, which lives in Python/jit/method/internal.h.
 */

#include "Python.h"
#include "jit_facts.h"
#include "jit_ir.h"
#include "jit_log.h"
#include "pycore_ir_outcomes.h"
#include "pycore_jit_memory.h"
#include "jit_method.h"
#include "pycore_pystate.h"

#include <stdarg.h>

#if defined(_PY_JIT_SUPPORTED) && (!defined(NDEBUG) || defined(Py_DEBUG))

#include "internal.h"
#include "opt.h"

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
        case MJ_VERIFY_OPT:         return "opt";
        case MJ_VERIFY_PRE_CODEGEN: return "pre-codegen";
        case MJ_VERIFY_GENERAL:     return "verify";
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

static int
mj_verify_is_safe_leaf_type(const void *tp)
{
    return tp == (const void *)&PyUnicode_Type ||
           tp == (const void *)&PyBytes_Type ||
           tp == (const void *)&PyLong_Type ||
           tp == (const void *)&PyFloat_Type ||
           tp == (const void *)&PyBool_Type ||
           tp == (const void *)&_PyNone_Type ||
           tp == (const void *)&PyRange_Type ||
           tp == (const void *)&PyRangeIter_Type;
}

static int
mj_verify_ref_matches_val(const _PyJitIR *ir, _PyJitRef ref, _PyJitRef limit,
                          _PyJitRef vref)
{
    if (ref == vref) {
        return 1;
    }
    return ref < limit &&
           ir->ins[ref].op == _PyJIT_OP_val_AsObject &&
           ir->ins[ref].nargs == 1 &&
           _PyJitIR_Operands(ir, &ir->ins[ref])[0] == vref;
}

static int
mj_verify_guard_proves_leaf(const _PyJitIR *ir, uint32_t j, _PyJitRef vref)
{
    const _PyJitIns *ji = &ir->ins[j];
    if (ji->op != _PyJIT_OP_trace_Guard || ji->nargs < 1) {
        return 0;
    }
    _PyJitRef cond = _PyJitIR_Operands(ir, ji)[0];
    if (cond >= j) {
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
            mj_verify_is_safe_leaf_type(ttp))
        {
            return 1;
        }
    }
    if (ci->op != _PyJIT_OP_arith_Eq || ci->nargs != 2) {
        return 0;
    }
    for (int side = 0; side < 2; side++) {
        _PyJitRef lr = ca[side];
        _PyJitRef cr = ca[1 - side];
        if (lr >= cond || cr >= cond ||
            ir->ins[cr].op != _PyJIT_OP_trace_Const ||
            ir->ins[lr].op != _PyJIT_OP_obj_LoadField ||
            ir->ins[lr].field != _PyJIT_FIELD_Object_type ||
            ir->ins[lr].nargs < 1)
        {
            continue;
        }
        _PyJitRef ob = _PyJitIR_Operands(ir, &ir->ins[lr])[0];
        if (mj_verify_ref_matches_val(ir, ob, lr, vref) &&
            mj_verify_is_safe_leaf_type((const void *)(uintptr_t)ir->ins[cr].imm))
        {
            return 1;
        }
    }
    return 0;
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
        src_ins->op == _PyJIT_OP_trace_Const ||
        src_ins->op == _PyJIT_OP_val_None)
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
            mj_verify_is_safe_leaf_type(etp))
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
                    ir->ins[ja[1]].op == _PyJIT_OP_trace_Const &&
                    mj_verify_is_safe_leaf_type(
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
mj_verify_slot_unchanged_between(const MJMethod *m, const _PyJitIR *ir,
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
        if (ji->op == _PyJIT_OP_obj_AddressAt &&
            ji->field == _PyJIT_FIELD_Frame_slots &&
            (ji->imm == (int64_t)sl || ji->imm < 0))
        {
            return 0;
        }
        if (_PyMethodEffects_InsMayWriteFrameSlots(ir, ji)) {
            return 0;
        }
        /* Temp slots (>= nfixed) are invisible to Python f_locals / __del__,
         * so own.Close and runs_python/releases ops cannot mutate them unless
         * they explicitly write Frame.slots. */
        if (!is_temp &&
            (_PyJit_Ops[ji->op].effects &
             (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_releases)) != 0 &&
            !(ji->op == _PyJIT_OP_own_Close && !_PyJitClose_MayInvokeDealloc(ji)))
        {
            return 0;
        }
    }
    return 1;
}

static int
mj_verify_slot_has_leaf_evidence(const MJMethod *m, int sl)
{
    if (sl < 0) {
        return 0;
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *mb = &m->blocks[bi];
        if (sl < 64 &&
            ((mb->always_uncounted_slots | mb->always_int_slots |
              mb->always_float_slots) & (UINT64_C(1) << sl)) != 0)
        {
            return 1;
        }
        const _PyJitIR *mir = mb->ir;
        if (mir == NULL) {
            continue;
        }
        for (uint32_t k = 0; k < mir->nins; k++) {
            const _PyJitIns *ins = &mir->ins[k];
            int ksl = -1;
            if (mj_is_cur_frame_slot_store(mir, ins, &ksl) && ksl == sl &&
                ins->nargs >= 2)
            {
                _PyJitRef val = _PyJitIR_Operands(mir, ins)[1];
                if (mj_verify_ref_is_uncounted_or_leaf(mir, k, val)) {
                    return 1;
                }
            }
            if (mj_is_cur_frame_slot_load(mir, ins, &ksl) && ksl == sl) {
                for (uint32_t j = k + 1; j < mir->nins; j++) {
                    if (mj_verify_guard_proves_leaf(mir, j, (_PyJitRef)k)) {
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

static int
mj_verify_tpl_has_leaf_evidence(const MJMethod *m, int tpl_slot)
{
    if (tpl_slot < 0) {
        return 0;
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *mb = &m->blocks[bi];
        const _PyJitIR *mir = mb->ir;
        if (mir == NULL) {
            continue;
        }
        for (uint32_t k = 0; k < mir->nins; k++) {
            const _PyJitIns *ins = &mir->ins[k];
            if (ins->op == _PyJIT_OP_trace_TplStore && ins->imm == tpl_slot &&
                ins->nargs >= 1)
            {
                _PyJitRef val = _PyJitIR_Operands(mir, ins)[0];
                if (mj_verify_ref_is_uncounted_or_leaf(mir, k, val)) {
                    return 1;
                }
            }
            if (ins->op == _PyJIT_OP_trace_TplLoad && ins->imm == tpl_slot) {
                for (uint32_t j = k + 1; j < mir->nins; j++) {
                    if (mj_verify_guard_proves_leaf(mir, j, (_PyJitRef)k)) {
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

/* Rule V63: non-circular proof that own.Close(vref, SAFE_DEALLOC) cannot
 * invoke a reentrant or deallocating tp_dealloc at instruction k. */
static int
mj_verify_safe_dealloc_operand(const MJMethod *m, const MJBlock *b,
                               uint32_t k, _PyJitRef vref)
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
            if (mj_verify_slot_unchanged_between(m, ir, vroot, k, orig_sl)) {
                return 1;
            }
            if (mj_verify_slot_has_leaf_evidence(m, orig_sl)) {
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
                    mj_verify_slot_unchanged_between(m, ir, st_k, k, dst_sl))
                {
                    return 1;
                }
            }
        }
        /* Borrowed AttrEntry.class_value (loaded directly or via mem.Load64
         * of the inline slot address) stays live while no shape/type/Python
         * mutation or potentially deallocating release occurs before k. */
        int is_attr_borrowed = 0;
        if (ir->ins[orig].op == _PyJIT_OP_obj_LoadField &&
            ir->ins[orig].field == _PyJIT_FIELD_AttrEntry_class_value)
        {
            is_attr_borrowed = 1;
        }
        else if (ir->ins[orig].op == _PyJIT_OP_mem_Load64 &&
                 ir->ins[orig].nargs == 1 && ir->ins[orig].imm == 0)
        {
            _PyJitRef ap = _PyJitIR_Operands(ir, &ir->ins[orig])[0];
            if (ap < orig &&
                ir->ins[ap].op == _PyJIT_OP_obj_LoadField &&
                ir->ins[ap].field == _PyJIT_FIELD_AttrEntry_class_value)
            {
                is_attr_borrowed = 1;
            }
        }
        if (is_attr_borrowed) {
            int attr_live = 1;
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
                    attr_live = 0;
                    break;
                }
            }
            if (attr_live) {
                return 1;
            }
        }
        if (ir->ins[orig].op == _PyJIT_OP_trace_TplLoad &&
            mj_verify_tpl_has_leaf_evidence(m, (int)ir->ins[orig].imm))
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
        return mj_verify_slot_has_leaf_evidence(m, src_sl);
    }
    if (src_ins->op == _PyJIT_OP_trace_TplLoad) {
        return mj_verify_tpl_has_leaf_evidence(m, (int)src_ins->imm);
    }
    return 0;
}

static void
mj_verify_block_ir(const MJMethod *m, const MJBlock *b,
                   MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    uint32_t nb = m->nblocks;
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
            MJ_VERIFY_CHECK(gt >= 0 && (uint32_t)gt < nb,
                            "B%u %%%u (V61): guard_targets[%u]=%d out of range [0,%u)",
                            bi, k, (unsigned)ins->snap, gt, nb);
        }

        /* Rule 40a: Template spill slot bounds */
        if (_PyJitOp_IsTplSlot(ins->op)) {
            MJ_VERIFY_CHECK(ins->imm >= 0 &&
                            (uint32_t)ins->imm < m->max_tpl_slots &&
                            m->max_tpl_slots <= MJ_EBB_MAX_TPL,
                            "B%u %%%u: %s slot=%lld out of range [0,%u) (max %u)",
                            bi, k, _PyJit_Ops[ins->op].name,
                            (long long)ins->imm, m->max_tpl_slots,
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
                        mj_verify_safe_dealloc_operand(m, b, k, args[0]),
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
                    MJ_VERIFY_CHECK((cimm & _PyJIT_CLOSE_NODRAIN) != 0,
                                    "B%u %%%u: draining own.Close (imm=%lld) in EXIT_RAISE block",
                                    bi, k, (long long)cimm);
                }
            }
        }
    }

    /* Rule 40b: Block-level fast-return tpl_slot bounds */
    if (b->has_fast_ret >= 1) {
        MJ_VERIFY_CHECK(b->fast_ret_slot0 >= 0 &&
                        (uint32_t)b->fast_ret_slot0 < m->max_tpl_slots &&
                        m->max_tpl_slots <= MJ_EBB_MAX_TPL,
                        "B%u fast_ret_slot0=%d out of range [0,%u)",
                        bi, (int)b->fast_ret_slot0, m->max_tpl_slots);
    }
    if (b->has_fast_ret >= 2) {
        MJ_VERIFY_CHECK(b->fast_ret_slot1 >= 0 &&
                        (uint32_t)b->fast_ret_slot1 < m->max_tpl_slots &&
                        m->max_tpl_slots <= MJ_EBB_MAX_TPL,
                        "B%u fast_ret_slot1=%d out of range [0,%u)",
                        bi, (int)b->fast_ret_slot1, m->max_tpl_slots);
    }

    /* Lazy close-IP side table bounds */
    MJ_VERIFY_CHECK(b->nclose_ips <= b->close_ips_cap,
                    "B%u nclose_ips=%u > close_ips_cap=%u",
                    bi, (unsigned)b->nclose_ips, (unsigned)b->close_ips_cap);
    for (uint16_t ci = 0; ci < b->nclose_ips; ci++) {
        MJ_VERIFY_CHECK(b->close_ips[ci].py_word < m->nwords,
                        "B%u close_ips[%u].py_word=%u >= nwords=%u",
                        bi, (unsigned)ci, b->close_ips[ci].py_word, m->nwords);
        MJ_VERIFY_CHECK(b->close_ips[ci].ins_idx < ir->nins,
                        "B%u close_ips[%u].ins_idx=%u >= nins=%u",
                        bi, (unsigned)ci, (unsigned)b->close_ips[ci].ins_idx, ir->nins);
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
                                 pslot < (int)m->max_tpl_slots &&
                                 m->max_tpl_slots <= MJ_EBB_MAX_TPL),
                                "B%u CASES payload_slot[%d]=%d out of range [0,%u)",
                                bi, ci, (int)pslot, m->max_tpl_slots);
                MJ_VERIFY_CHECK(sslot == -1 ||
                                (sslot >= 0 &&
                                 sslot < (int)m->max_tpl_slots &&
                                 m->max_tpl_slots <= MJ_EBB_MAX_TPL),
                                "B%u CASES second_slot[%d]=%d out of range [0,%u)",
                                bi, ci, (int)sslot, m->max_tpl_slots);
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
            MJ_VERIFY_CHECK(b->u.jump_warm.site_idx < m->nsites,
                            "B%u JUMP_WARM site_idx=%u >= nsites=%u",
                            bi, b->u.jump_warm.site_idx, m->nsites);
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
                            b->u.alloc_init.result_slot < (int)m->max_tpl_slots &&
                            m->max_tpl_slots <= MJ_EBB_MAX_TPL,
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
                            b->u.materialize.desc->tpl_count <= m->max_tpl_slots,
                            "B%u MATERIALIZE tpl range [%u,%u) exceeds max_tpl_slots=%u",
                            bi, (unsigned)b->u.materialize.desc->tpl_base,
                            (unsigned)b->u.materialize.desc->tpl_base +
                            b->u.materialize.desc->tpl_count,
                            m->max_tpl_slots);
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
                                 (uint32_t)b->u.dispatch.ret_tpl0 < m->max_tpl_slots &&
                                 m->max_tpl_slots <= MJ_EBB_MAX_TPL),
                                "B%u EXIT_DISPATCH ret_tpl0=%d out of range [0,%u)",
                                bi, (int)b->u.dispatch.ret_tpl0, m->max_tpl_slots);
                MJ_VERIFY_CHECK(b->u.dispatch.ret_tpl1 == -1 ||
                                (b->u.dispatch.ret_tpl1 >= 0 &&
                                 (uint32_t)b->u.dispatch.ret_tpl1 < m->max_tpl_slots &&
                                 m->max_tpl_slots <= MJ_EBB_MAX_TPL),
                                "B%u EXIT_DISPATCH ret_tpl1=%d out of range [0,%u)",
                                bi, (int)b->u.dispatch.ret_tpl1, m->max_tpl_slots);
            }
            if (b->u.dispatch.leaf_call) {
                int32_t aux[MJ_AUX_COUNT];
                (void)_PyMethodOpt_BlockAuxEdges(b, aux);
                MJ_VERIFY_CHECK(aux[MJ_AUX_LEAF_FB] >= 0 &&
                                (uint32_t)aux[MJ_AUX_LEAF_FB] < m->nblocks,
                                "B%u EXIT_DISPATCH leaf_fb=%d out of range [0,%u)",
                                bi, aux[MJ_AUX_LEAF_FB], m->nblocks);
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
    uint32_t nb = m->nblocks;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].ebb_head != w)
        {
            continue;
        }
        int32_t eb = m->winfo[w].entry_block;
        if (eb >= 0 && (uint32_t)eb < nb &&
            (w == 0 || !m->blocks[eb].no_ext_entry))
        {
            is_ext_entry[eb] = 1;
        }
    }
}

static void
mj_verify_lease_edge(const MJMethod *m, MJVerifyStage stage, const char *detail,
                     const uint8_t *is_ext_entry, int8_t *lease_in,
                     uint32_t *wq, uint32_t *wqt,
                     uint32_t from_bi, const char *edge_kind,
                     int32_t tgt, int8_t st)
{
    if (tgt < 0) {
        return;
    }
    MJ_VERIFY_CHECK((uint32_t)tgt < m->nblocks,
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
    uint32_t nb = m->nblocks;
    int8_t *lease_in = PyMem_RawMalloc((size_t)nb);
    uint32_t *wq = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (lease_in == NULL || wq == NULL) {
        PyMem_RawFree(lease_in);
        PyMem_RawFree(wq);
        mj_verify_fail(m->code, stage, detail,
                       "verify skipped (OOM in buffer_lease)");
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
        const MJBlock *b = &m->blocks[bi];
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
                    MJ_VERIFY_CHECK((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0,
                                    "B%u %%%u: draining own.Close while buffer lease active",
                                    bi, k);
                }
                else {
                    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                    MJ_VERIFY_CHECK(
                        (info->effects & (_PyJIT_EFFECT_runs_python |
                                          _PyJIT_EFFECT_polls |
                                          _PyJIT_EFFECT_switches_frame |
                                          _PyJIT_EFFECT_releases)) == 0 &&
                        info->reentry < _PyJIT_REENTRY_DRAINS,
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
                    cinfo->reentry < _PyJIT_REENTRY_DRAINS &&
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
            int nsucc = _PyMethodOpt_BlockTermNSucc(b);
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
            int nsucc = _PyMethodOpt_BlockTermNSucc(b);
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
            (void)_PyMethodOpt_BlockAuxEdges(b, extras);
            for (int ei = 0; ei < MJ_AUX_COUNT; ei++) {
                mj_verify_lease_edge(m, stage, detail, is_ext_entry, lease_in, wq, &wqt,
                                     bi, "aux", extras[ei], 0);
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
    uint32_t nb = m->nblocks;
    MJVerifyTplBits *def_in = PyMem_RawCalloc(nb, sizeof(MJVerifyTplBits));
    uint8_t *seen = PyMem_RawCalloc(nb, 1);
    uint8_t *in_q = PyMem_RawCalloc(nb, 1);
    uint32_t *wq = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (def_in == NULL || seen == NULL || in_q == NULL || wq == NULL) {
        PyMem_RawFree(def_in);
        PyMem_RawFree(seen);
        PyMem_RawFree(in_q);
        PyMem_RawFree(wq);
        mj_verify_fail(m->code, stage, detail,
                       "verify skipped (OOM in tpl_def)");
        return;
    }
    MJVerifyTplBits ext_init = {{0, 0}};
    if (m->epoch_tpl_slot_plus1 != 0) {
        mj_tpl_bits_set(&ext_init, (int64_t)(m->epoch_tpl_slot_plus1 - 1u));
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

        const MJBlock *b = &m->blocks[bi];
        const _PyJitIR *ir = b->ir;
        MJVerifyTplBits cur = def_in[bi];
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->snap != _PyJIT_NO_SNAP) {
                mj_verify_tpl_meet(&ctx, b->guard_targets[ins->snap], cur);
            }
            if (ins->op == _PyJIT_OP_trace_TplStore) {
                mj_tpl_bits_set(&cur, ins->imm);
            }
        }
        if (b->term == MJ_TERM_CASES) {
            for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                MJVerifyTplBits ecur = cur;
                if (b->u.cases.payload_slot[ci] >= 0) {
                    mj_tpl_bits_set(&ecur, b->u.cases.payload_slot[ci]);
                }
                if (b->u.cases.second_slot[ci] >= 0) {
                    mj_tpl_bits_set(&ecur, b->u.cases.second_slot[ci]);
                }
                mj_verify_tpl_meet(&ctx, b->succ[ci], ecur);
            }
        }
        else if (b->term == MJ_TERM_ALLOC_INIT) {
            MJVerifyTplBits ecur0 = cur;
            mj_tpl_bits_set(&ecur0, b->u.alloc_init.result_slot);
            mj_verify_tpl_meet(&ctx, b->succ[0], ecur0);
            mj_verify_tpl_meet(&ctx, b->succ[1], cur);
        }
        else {
            int nsucc = _PyMethodOpt_BlockTermNSucc(b);
            for (int si = 0; si < nsucc; si++) {
                mj_verify_tpl_meet(&ctx, b->succ[si], cur);
            }
        }
        int32_t aux[MJ_AUX_COUNT];
        (void)_PyMethodOpt_BlockAuxEdges(b, aux);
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
        const MJBlock *b = &m->blocks[bi];
        const _PyJitIR *ir = b->ir;
        MJVerifyTplBits cur = def_in[bi];
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_trace_TplLoad) {
                MJ_VERIFY_CHECK(
                    mj_tpl_bits_has(cur, ins->imm),
                    "B%u %%%u: trace.TplLoad(%lld) reads uninitialized tpl_slot",
                    bi, k, (long long)ins->imm);
            }
            else if (ins->op == _PyJIT_OP_trace_TplStore) {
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
 * bounds in [0, m->nblocks). */
static void
mj_verify_block_targets(const MJMethod *m, const MJBlock *b,
                        MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    uint32_t nb = m->nblocks;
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
    int nsucc = _PyMethodOpt_BlockTermNSucc(b);
    MJ_VERIFY_CHECK(nsucc >= 0 && nsucc <= MJ_MAX_CASES,
                    "B%u (V50): term nsucc=%d out of range [0,%u]",
                    bi, nsucc, (unsigned)MJ_MAX_CASES);
    const char *aux_err = NULL;
    MJ_VERIFY_CHECK(_PyMethodOpt_BlockVerifyAuxEdges(b, &aux_err) == 0,
                    "B%u (V45): %s", bi, aux_err != NULL ? aux_err : "aux-edge invariant failed");
    for (uint16_t g = 0; g < b->nguards; g++) {
        int32_t tgt = b->guard_targets[g];
        MJ_VERIFY_CHECK(tgt >= 0 && (uint32_t)tgt < nb,
                        "B%u guard[%u]=%d out of range [0,%u)",
                        bi, (unsigned)g, tgt, nb);
    }
    for (int i = 0; i < nsucc; i++) {
        int32_t s = b->succ[i];
        MJ_VERIFY_CHECK(s >= 0 && (uint32_t)s < nb,
                        "B%u succ[%d]=%d out of range [0,%u)", bi, i, s, nb);
    }
    int32_t extras[MJ_AUX_COUNT];
    (void)_PyMethodOpt_BlockAuxEdges(b, extras);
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
    const MJBlock *tb = &ctx->m->blocks[tgt];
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
    _PyJitRef *trefs[_PyJIT_MAX_ARGS + 2];
    int nt = mj_block_term_refs((MJBlock *)b, trefs);
    for (int ti = 0; ti < nt; ti++) {
        if (*trefs[ti] == (_PyJitRef)def_k) {
            return 0;
        }
    }
    return saw_close;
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
        if (g->op != _PyJIT_OP_trace_Guard || g->nargs < 1 ||
            g->snap == _PyJIT_NO_SNAP || g->snap >= b->nguards ||
            b->guard_targets[g->snap] < 0)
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
                ir->ins[rhs].op != _PyJIT_OP_trace_Const ||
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
    uint32_t nb = m->nblocks;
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
        const MJBlock *b = &m->blocks[bi];
        if (b->viter_hdr_id != vid && b->viter_mat_id != vid) {
            continue;
        }
        const _PyJitIR *ir = b->ir;
        if (ir == NULL) {
            continue;
        }
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op != _PyJIT_OP_obj_LoadField ||
                ins->field != _PyJIT_FIELD_Frame_slots)
            {
                continue;
            }
            if (vl->kind == MJ_VITER_ZIP2 && ins->imm == vl->seq2_slot &&
                vl->seq2_slot != vl->it_slot &&
                !mj_verify_ref_only_closed(b, k))
            {
                mj_verify_fail(m->code, stage, detail,
                               "viter[%d] (V56): ZIP2 block B%u reloads mutable "
                               "seq2_slot=%d instead of captured pair in it_slot=%d",
                               vid, bi, (int)vl->seq2_slot, (int)vl->it_slot);
                return;
            }
            if (vl->kind == MJ_VITER_ENUM && !vl->has_const_start &&
                ins->imm == vl->start_slot && vl->start_slot != vl->it_slot &&
                !mj_verify_ref_only_closed(b, k))
            {
                mj_verify_fail(m->code, stage, detail,
                               "viter[%d] (V56): ENUM block B%u reloads mutable "
                               "start_slot=%d instead of captured pair in it_slot=%d",
                               vid, bi, (int)vl->start_slot, (int)vl->it_slot);
                return;
            }
            if (vl->seq1_slot >= 0 && ins->imm == vl->seq1_slot &&
                vl->seq1_slot != vl->it_slot &&
                !mj_verify_ref_only_closed(b, k))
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
        const MJBlock *hb = &m->blocks[vl->header_bid];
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
                    &m->blocks[eb], vl->it_slot, &has_tuple_guard, &has_size_guard);
            }
        }
        MJ_VERIFY_CHECK(has_tuple_guard && has_size_guard,
                        "viter[%d] (V57/P2-10): pair-captured header B%d missing "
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
        m->blocks[vl->body_entry_bid].viter_mat_id != vid)
    {
        seen[vl->body_entry_bid] = 1;
        queue[qt++] = (uint32_t)vl->body_entry_bid;
    }
    /* V59: Also seed the post-tag-check header-step subgraph (vl->step_bid)
     * and check header_bid's own body gate if present (V57). */
    const MJBlock *hb = &m->blocks[vl->header_bid];
    if (vl->step_bid >= 0 && (uint32_t)vl->step_bid < nb &&
        vl->step_bid != vl->header_bid && vl->step_bid != vl->done_bid &&
        m->blocks[vl->step_bid].viter_mat_id != vid && !seen[vl->step_bid])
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
        if (m->blocks[hdb].viter_mat_id != vid && !seen[hdb]) {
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
        const MJBlock *b = &m->blocks[bi];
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
        _PyMethodOpt_BlockForEachEdge(b, mj_verify_viter_edge_cb, &vctx);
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
    PyMem_RawFree(seen);
    PyMem_RawFree(queue);
}

/* Rule V51 & V55: verify expanded virtual-iterator loops never transition from
 * their header, body_entry_bid, or any reachable block in the live virtual
 * region directly to an unlowered interpreter exit without materialization. */
static void
mj_verify_virtual_iters(const MJMethod *m, MJVerifyStage stage,
                        const char *detail)
{
    uint32_t nb = m->nblocks;
    for (int vid = 0; vid < m->nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->viters[vid];
        if (!vl->expanded) {
            continue;
        }
        MJ_VERIFY_CHECK(vl->header_bid >= 0 && (uint32_t)vl->header_bid < nb,
                        "viter[%d] (V51): header_bid=%d out of range [0,%u)",
                        vid, vl->header_bid, nb);
        MJ_VERIFY_CHECK(vl->body_entry_bid >= 0 && (uint32_t)vl->body_entry_bid < nb,
                        "viter[%d] (V51): body_entry_bid=%d out of range [0,%u)",
                        vid, vl->body_entry_bid, nb);
        MJTermKind body_term = m->blocks[vl->body_entry_bid].term;
        MJ_VERIFY_CHECK(body_term != MJ_TERM_EXIT_INTERPRET &&
                        body_term != MJ_TERM_EXIT_MISS,
                        "viter[%d] (V51): body_entry_bid=B%d is unmaterialized "
                        "interpreter exit (term=%d)",
                        vid, vl->body_entry_bid, (int)body_term);
        const MJBlock *hb = &m->blocks[vl->header_bid];
        int hnsucc = _PyMethodOpt_BlockTermNSucc(hb);
        for (int si = 0; si < hnsucc; si++) {
            int32_t hs = hb->succ[si];
            if (hs < 0 || (uint32_t)hs >= nb || hs == vl->done_bid) {
                continue;
            }
            MJTermKind hst = m->blocks[hs].term;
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
static void
mj_verify_must_raise(const MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
                     MJVerifyStage stage, const char *detail)
{
    uint32_t nb = m->nblocks;
    assert(reach_nb == nb);
    (void)reach_nb;
    uint8_t *must_raise = PyMem_RawCalloc(nb, 1);
    if (must_raise == NULL) {
        mj_verify_fail(m->code, stage, detail,
                       "verify skipped (OOM in must_raise)");
        return;
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reach[bi] && m->blocks[bi].term == MJ_TERM_EXIT_RAISE) {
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
            const MJBlock *b = &m->blocks[bi];
            int term_raises = 0;
            if (b->term == MJ_TERM_JUMP && b->succ[0] >= 0 &&
                must_raise[b->succ[0]]) {
                term_raises = 1;
            }
            else if (b->term == MJ_TERM_BRANCH &&
                     b->succ[0] >= 0 && b->succ[1] >= 0 &&
                     must_raise[b->succ[0]] && must_raise[b->succ[1]]) {
                term_raises = 1;
            }
            else if (b->term == MJ_TERM_CASES && b->u.cases.ncases > 0) {
                int all_cases_raise = 1;
                for (int ci = 0; ci < b->u.cases.ncases; ci++) {
                    if (b->succ[ci] < 0 || !must_raise[b->succ[ci]]) {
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
                if (gt < 0 || !must_raise[gt]) {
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
        const MJBlock *b = &m->blocks[bi];
        const _PyJitIR *ir = b->ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            if (ins->op == _PyJIT_OP_own_Close) {
                MJ_VERIFY_CHECK((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0,
                                "B%u %%%u: draining own.Close (imm=%lld) in must_raise block",
                                bi, k, (long long)ins->imm);
            }
        }
    }
    PyMem_RawFree(must_raise);
}

static void mj_verify_guard_and_owner_balance_v66(
    const MJMethod *m, const uint8_t *reach, uint32_t reach_nb,
    MJVerifyStage stage, const char *detail);

void
_PyMethodJit_VerifyIR(const MJMethod *m, MJVerifyStage stage,
                      const char *detail)
{
    assert(m != NULL);
    uint32_t nb = m->nblocks;
    MJ_VERIFY_CHECK(nb > 0 && m->blocks != NULL, "no blocks allocated");
    MJ_VERIFY_CHECK(m->winfo != NULL, "missing winfo table");
    /* Rule 40c: Method-wide tpl_slot upper bound */
    MJ_VERIFY_CHECK(m->max_tpl_slots <= MJ_EBB_MAX_TPL,
                    "max_tpl_slots=%u exceeds MJ_EBB_MAX_TPL=%u",
                    m->max_tpl_slots, (unsigned)MJ_EBB_MAX_TPL);
    if (m->epoch_tpl_slot_plus1 != 0) {
        MJ_VERIFY_CHECK((uint32_t)(m->epoch_tpl_slot_plus1 - 1u) < m->max_tpl_slots,
                        "epoch_tpl_slot=%u out of range [0,%u)",
                        (unsigned)(m->epoch_tpl_slot_plus1 - 1u),
                        m->max_tpl_slots);
    }

    uint8_t *reach = PyMem_RawCalloc(nb, 1);
    uint32_t *q = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (reach == NULL || q == NULL) {
        PyMem_RawFree(reach);
        PyMem_RawFree(q);
        mj_verify_fail(m->code, stage, detail,
                       "verify skipped (OOM in reachability)");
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
                if (!reach[eb]) {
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
    while (qh < qt) {
        uint32_t bi = q[qh++];
        const MJBlock *b = &m->blocks[bi];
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

        mj_verify_block_ir(m, b, stage, detail);

        if (b->term == MJ_TERM_CASES &&
            b->u.cases.call_op == _PyJIT_OP_obj_BufferLeaseAcquire2D)
        {
            has_lease = 1;
        }
        if (b->has_fast_ret >= 1) {
            has_tpl_load = 1;
        }
        for (uint32_t k = 0; k < b->ir->nins; k++) {
            uint16_t op = b->ir->ins[k].op;
            if (op == _PyJIT_OP_obj_BufferLeaseRelease) {
                has_lease = 1;
            }
            else if (op == _PyJIT_OP_trace_TplLoad) {
                has_tpl_load = 1;
            }
        }

        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t tgt = b->guard_targets[g];
            MJ_VERIFY_CHECK(tgt >= 0 && (uint32_t)tgt < nb,
                            "B%u guard[%u]=%d out of range [0,%u)",
                            bi, (unsigned)g, tgt, nb);
            if (!reach[tgt]) {
                reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
        }

        int nsucc = mj_verify_term(m, b, stage, detail);
        for (int i = 0; i < nsucc; i++) {
            int32_t s = b->succ[i];
            MJ_VERIFY_CHECK(s >= 0 && (uint32_t)s < nb,
                            "B%u succ[%d]=%d out of range [0,%u)", bi, i, s, nb);
            if (!reach[s]) {
                reach[s] = 1;
                q[qt++] = (uint32_t)s;
            }
        }

        int32_t extras[MJ_AUX_COUNT];
        (void)_PyMethodOpt_BlockAuxEdges(b, extras);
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
     * across every terminated block in m->blocks (including unreachable blocks). */
    for (uint32_t bi = 0; bi < nb; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->term != MJ_TERM_NONE) {
            mj_verify_block_targets(m, b, stage, detail);
        }
    }

    /* Rule V51: virtual-iterator header/body materialization invariant. */
    if (m->nviter_loops > 0) {
        mj_verify_virtual_iters(m, stage, detail);
    }

    /* Rule V61 (strict guard-coupling) & Rule V66 (B3 local SSA owner balance)
     * across all reachable blocks. */
    mj_verify_guard_and_owner_balance_v66(m, reach, nb, stage, detail);

    mj_verify_must_raise(m, reach, nb, stage, detail);

    if (has_lease || (has_tpl_load && m->max_tpl_slots > 0)) {
        uint8_t *is_ext_entry = PyMem_RawCalloc(nb, 1);
        if (is_ext_entry == NULL) {
            PyMem_RawFree(reach);
            PyMem_RawFree(q);
            mj_verify_fail(m->code, stage, detail,
                           "verify skipped (OOM in is_ext_entry)");
            return;
        }
        mj_verify_collect_ext_entries(m, is_ext_entry);
        if (has_lease) {
            mj_verify_buffer_lease(m, is_ext_entry, stage, detail);
        }
        if (has_tpl_load && m->max_tpl_slots > 0) {
            mj_verify_tpl_def(m, is_ext_entry, stage, detail);
        }
        PyMem_RawFree(is_ext_entry);
    }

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
    const MJBlock *b = &m->blocks[bi];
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
    MJ_VERIFY_CHECK(rslot >= 0 && dom_bid < m->nblocks,
                    "B%u (V54): invalid remat slot %d", dom_bid, (int)rslot);
    const MJBlock *dom = &m->blocks[dom_bid];
    MJ_VERIFY_CHECK(st_k < dom->ir->nins,
                    "B%u (V54): st_k=%u >= nins=%u", dom_bid, st_k, dom->ir->nins);
    mj_verify_v54_scan_range(m, dom_bid, st_k + 1, dom->ir->nins, rslot, 1);
    for (int i = 0; i < nblks; i++) {
        uint32_t bi = bids[i];
        MJ_VERIFY_CHECK(bi < m->nblocks,
                        "B%u (V54): region block out of range", bi);
        const MJBlock *b = &m->blocks[bi];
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
        const _PyJitSnap *s = _PyMethodJit_GuardSnap(b, g);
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
                       _PyJitFacts *facts, int *facts_ready)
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
        *facts_ready = (_PyJitFacts_Build(facts, ir) == 0) ? 1 : -1;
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
                        _PyJitFacts_SeedFact(facts, (_PyJitRef)fk,
                                             _PyJIT_FACT_INLINE_INT);
                    }
                    else if (b->always_float_slots & (UINT64_C(1) << fsl)) {
                        _PyJitFacts_SeedFact(facts, (_PyJitRef)fk,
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
                   const uint8_t *state, _PyJitFacts *facts,
                   int *facts_ready)
{
    if (state[o] == 1 || state[o] == 4) {
        return 1;
    }
    /* After a mid-block guard proves `o` uncounted (e.g. inline int), elide_rc
     * may elide a subsequent own.Dup(o) and reuse `o` directly even though `o`
     * was already transferred while potentially counted before the guard. */
    if (state[o] == 3) {
        return mj_v66_is_uncounted_at(b, o, at, facts, facts_ready);
    }
    return 0;
}

static int
mj_v66_snap_captures_owner(const _PyJitIR *ir, const _PyJitSnap *sn,
                           uint32_t k, const _PyJitRef *owner_of, _PyJitRef o)
{
    uint32_t first = sn->homes;
    uint32_t end = first + sn->nhomes;
    if (end > ir->nhomes) {
        end = ir->nhomes;
    }
    for (uint32_t h = first; h < end; h++) {
        _PyJitRef r = ir->homes[h].value;
        if (r < k && owner_of[r] == o) {
            return 1;
        }
    }
    return 0;
}

/* Verify ownership obligations at guard instruction `k`'s departure without
 * conflating snapshot captures with fallthrough ownership state.  Returns 0
 * normally, or -1 if fact-table OOM prevents completing the check. */
static int
mj_v66_check_guard_departure(const MJMethod *m, const MJBlock *b, uint32_t k,
                             uint16_t snap_idx, const _PyJitRef *owner_of,
                             const uint8_t *state, _PyJitFacts *v66_facts,
                             int *v66_facts_ready, MJVerifyStage stage,
                             const char *detail)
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
        _PyJitRef r = ir->homes[h].value;
        if (r < k && owner_of[r] != _PyJIT_NO_REF) {
            _PyJitRef o = owner_of[r];
            MJ_VERIFY_CHECK(state[o] != 2,
                            "B%u %%%u (V66/B3): guard snap %u home uses closed owned SSA temp %%%u",
                            bi, k, (unsigned)snap_idx, (unsigned)o);
        }
    }
    for (uint32_t o = 0; o < k; o++) {
        if (state[o] != 1) {
            continue;
        }
        if (mj_v66_snap_captures_owner(ir, sn, k, owner_of, (_PyJitRef)o)) {
            continue;
        }
        int unc = mj_v66_is_uncounted_at(b, o, k, v66_facts, v66_facts_ready);
        if (unc < 0) {
            return -1;
        }
        MJ_VERIFY_CHECK(unc != 0,
                        "B%u %%%u (V66/B3): guard snap %u departs with leaked owned SSA temp %%%u (%s)",
                        bi, k, (unsigned)snap_idx, (unsigned)o,
                        _PyJit_Ops[ir->ins[o].op].name);
    }
    return 0;
}

static void
mj_v66_check_term_snaps_and_leaks(const MJMethod *m, const MJBlock *b,
                                  const _PyJitRef *owner_of, uint8_t *state,
                                  _PyJitFacts *v66_facts, int *v66_facts_ready,
                                  MJVerifyStage stage, const char *detail)
{
    uint32_t bi = b->id;
    const _PyJitIR *ir = b->ir;
    uint32_t nins = ir->nins;

    /* 4. Account for terminator uses & ownership transfers. */
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs((MJBlock *)b, trefs);
    for (int i = 0; i < nt; i++) {
        _PyJitRef r = *trefs[i];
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
                    _PyJitRef *slot_owner, _PyJitFacts *v66_facts,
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
    if (ins->op == _PyJIT_OP_trace_TplStore && ins->nargs >= 1 && args[0] < k) {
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
    if (_PyMethodEffects_InsMayWriteFrameSlots(ir, ins)) {
        for (int s = 0; s < MJ_DEAD_STORE_SLOTS; s++) {
            slot_owner[s] = _PyJIT_NO_REF;
        }
    }
    return 0;
}

/* Rule V66 (B3 Method-JIT local SSA owner-balance verifier):
 * Every owned SSA temp (rep == WORD && own == _PyJIT_OWN_OWNED, e.g., own.Dup)
 * produced in a block is consumed exactly once (closed via own.Close, stored
 * into an owned field / Frame.slots / trace.TplStore / owning mem.Store64, or
 * spent by a consuming C call / terminator), and balanced at every guard
 * departure via that guard's snapshot, with zero double-consumes, zero
 * use-after-close (including via val.AsObject / val.FromObject aliases), and
 * zero leaked owned SSA temps. */
static void
mj_verify_block_owner_balance_v66(const MJMethod *m, const MJBlock *b,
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
    _PyJitRef *owner_of = (nins <= 512)
        ? owner_stack
        : PyMem_RawMalloc((size_t)nins * sizeof(_PyJitRef));
    uint8_t *state = (nins <= 512)
        ? state_stack
        : PyMem_RawMalloc((size_t)nins);
    if (owner_of == NULL || state == NULL) {
        if (owner_of != owner_stack) {
            PyMem_RawFree(owner_of);
        }
        if (state != state_stack) {
            PyMem_RawFree(state);
        }
        /* Allocation failure is resource exhaustion, not invalid IR. */
        return;
    }
    for (uint32_t k = 0; k < nins; k++) {
        owner_of[k] = _PyJIT_NO_REF;
        state[k] = 0;
    }

    _PyJitRef slot_owner[MJ_DEAD_STORE_SLOTS];
    for (int s = 0; s < MJ_DEAD_STORE_SLOTS; s++) {
        slot_owner[s] = _PyJIT_NO_REF;
    }
    _PyJitFacts v66_facts;
    int v66_facts_ready = 0;

    for (uint32_t k = 0; k < nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];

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
                                         &v66_facts, &v66_facts_ready, stage,
                                         detail) < 0)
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
}

static void
mj_verify_guard_and_owner_balance_v66(const MJMethod *m, const uint8_t *reach,
                                      uint32_t reach_nb, MJVerifyStage stage,
                                      const char *detail)
{
    uint32_t limit = m->nblocks < reach_nb ? m->nblocks : reach_nb;
    for (uint32_t bi = 0; bi < limit; bi++) {
        if (reach[bi]) {
            mj_verify_block_guard_coupling_v61(m, &m->blocks[bi], stage, detail);
            mj_verify_block_owner_balance_v66(m, &m->blocks[bi], stage, detail);
        }
    }
}

#undef MJ_VERIFY_CHECK
#endif  /* _PY_JIT_SUPPORTED && (!NDEBUG || Py_DEBUG) */
