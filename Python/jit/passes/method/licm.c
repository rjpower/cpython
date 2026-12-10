/* Loop-invariant code motion (LICM) for the method JIT
 * (Python/jit/passes/method/licm.c):
 *   - Hoists unconditionally-executed loop-invariant guards and multi-load
 *     chains into a hot preheader block with cold-edge redirection. */

#include "Python.h"
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_interpframe.h"
#include "pycore_jit_pass.h"        // _PyJitFacts, _PyJitFold_EvalPureOp()
#include "pycore_method_jit.h"
#include "pycore_object.h"          // _Py_IsImmortal()
#include "pycore_trace.h"
#include "pycore_jit_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "method_opt_internal.h"

typedef enum {
    MJ_LICM_CHAIN_FUNC_GLOBALS = 0,
    MJ_LICM_CHAIN_OBJ_FIELD    = 1,
} MJLicmChainKind;

typedef struct {
    uint8_t kind;
    int16_t slot;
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

#define MJ_LICM_MAX_CHAINS 4
#define MJ_LICM_MAX_USES   16

static int
mj_licm_slot_not_written_before(const _PyJitIR *ir, int sl, uint32_t limit_k)
{
    for (uint32_t k = 0; k < limit_k; k++) {
        int ws = -1;
        if (mj_is_cur_frame_slot_store(ir, &ir->ins[k], &ws) && ws == sl) {
            return 0;
        }
        if (_PyMethodJit_OpCanWriteFrameSlots(&ir->ins[k])) {
            return 0;
        }
    }
    return 1;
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

static void
mj_licm_record_guard(const MJMethod *m, const _PyJitIR *ir, uint32_t guard_k,
                     uint64_t lws, uint64_t latch_int, uint64_t latch_flt,
                     uint8_t lmh, const MJDomFacts *hf, MJDomFacts *hoist_f)
{
    _PyJitRef cond = _PyJitIR_Operands(ir, &ir->ins[guard_k])[0];
    if (cond >= guard_k) {
        return;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ci->op];
    const _PyJitRef *ca = _PyJitIR_Operands(ir, ci);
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
                if (!(hf->slot_is_int & bit)) {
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
                if (!(hf->slot_is_float & bit)) {
                    hoist_f->slot_is_float |= bit;
                    hoist_f->slot_is_uncounted |= bit;
                }
                continue;
            }
            if (!mj_licm_ref_is_inv_slot(ir, r, lws, &sl)) {
                continue;
            }
            uint64_t bit = 1ULL << sl;
            if (f == _PyTRACE_FACT_OBJECT && !(hf->slot_is_obj & bit)) {
                hoist_f->slot_is_obj |= bit;
            }
            else if (f == _PyTRACE_FACT_EXACT && info->tests[ti].type != NULL) {
                const PyTypeObject *tp = (const PyTypeObject *)info->tests[ti].type;
                const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
                if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
                    (hso == NULL || hso->exact_tp != tp)) {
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
    _PyJitRef lhs = _PyJIT_NO_REF;
    int64_t imm = 0;
    if (ci->op == _PyJIT_OP_arith_Ne && !lmh &&
        _PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm) && imm == 0 &&
        ir->ins[lhs].op == _PyJIT_OP_mem_Load8 &&
        ir->ins[lhs].imm == 0 && ir->ins[lhs].nargs == 1) {
        _PyJitRef ptr = _PyJitIR_Operands(ir, &ir->ins[lhs])[0];
        if (ptr >= lhs || ir->ins[ptr].op != _PyJIT_OP_trace_Const) {
            return;
        }
        uintptr_t addr = (uintptr_t)ir->ins[ptr].imm;
        if (m->globals_cell != NULL &&
            addr == (uintptr_t)&m->globals_cell->valid && !hf->globals_valid_ok) {
            hoist_f->globals_valid_ok = 1;
        }
        else if (m->builtins_cell != NULL &&
                 addr == (uintptr_t)&m->builtins_cell->valid && !hf->builtins_valid_ok) {
            hoist_f->builtins_valid_ok = 1;
        }
        return;
    }
    if (ci->op != _PyJIT_OP_arith_Eq ||
        !_PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm)) {
        return;
    }
    const _PyJitIns *li = &ir->ins[lhs];
    int is_tv_mem = (li->op == _PyJIT_OP_mem_Load32 && li->nargs == 1 &&
                     li->imm == (int64_t)offsetof(PyTypeObject, tp_version_tag));
    if (!is_tv_mem && (li->op != _PyJIT_OP_obj_LoadField || li->nargs != 1)) {
        return;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, li)[0];
    if (base >= lhs) {
        return;
    }
    if (is_tv_mem) {
        if (!lmh && imm > 0 && imm <= UINT32_MAX &&
            ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
            ir->ins[base].field == _PyJIT_FIELD_Object_type &&
            ir->ins[base].nargs == 1) {
            _PyJitRef obj_r = _PyJitIR_Operands(ir, &ir->ins[base])[0];
            int sl = -1;
            if (mj_licm_ref_is_inv_slot(ir, _PyMethodOpt_DomUnwrapAsObj(ir, obj_r), lws, &sl)) {
                const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
                if (hso == NULL || hso->type_ver != (uint32_t)imm) {
                    hoist_f->slot_is_obj |= (1ULL << sl);
                    MJSlotObjFact *so = _PyMethodOpt_DomFindObj(hoist_f, sl, 1);
                    if (so != NULL) {
                        so->type_ver = (uint32_t)imm;
                    }
                }
            }
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_Function_globals &&
        m->compile_globals != NULL &&
        (uintptr_t)imm == (uintptr_t)m->compile_globals &&
        ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
        ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
        ir->ins[base].nargs == 1 && !hf->globals_checked) {
        _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        if (fr < base && ir->ins[fr].op == _PyJIT_OP_trace_Frame) {
            hoist_f->globals_checked = 1;
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_Function_builtins &&
        m->compile_builtins != NULL &&
        (uintptr_t)imm == (uintptr_t)m->compile_builtins &&
        ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
        ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
        ir->ins[base].nargs == 1 && !hf->builtins_checked) {
        _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        if (fr < base && ir->ins[fr].op == _PyJIT_OP_trace_Frame) {
            hoist_f->builtins_checked = 1;
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_Object_type && imm != 0) {
        const PyTypeObject *tp = (const PyTypeObject *)(uintptr_t)imm;
        int sl = -1;
        if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
            !mj_licm_ref_is_inv_slot(ir, _PyMethodOpt_DomUnwrapAsObj(ir, base), lws, &sl)) {
            return;
        }
        const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
        if (hso == NULL || hso->exact_tp != tp) {
            hoist_f->slot_is_obj |= (1ULL << sl);
            MJSlotObjFact *so = _PyMethodOpt_DomFindObj(hoist_f, sl, 1);
            if (so != NULL) {
                so->exact_tp = tp;
            }
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_Type_version && !lmh &&
        imm > 0 && imm <= UINT32_MAX &&
        ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
        ir->ins[base].field == _PyJIT_FIELD_Object_type &&
        ir->ins[base].nargs == 1) {
        _PyJitRef obj_r = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        int sl = -1;
        if (!mj_licm_ref_is_inv_slot(ir, _PyMethodOpt_DomUnwrapAsObj(ir, obj_r), lws, &sl)) {
            return;
        }
        const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
        if (hso == NULL || hso->type_ver != (uint32_t)imm) {
            hoist_f->slot_is_obj |= (1ULL << sl);
            MJSlotObjFact *so = _PyMethodOpt_DomFindObj(hoist_f, sl, 1);
            if (so != NULL) {
                so->type_ver = (uint32_t)imm;
            }
        }
        return;
    }
    if (li->field == _PyJIT_FIELD_InlineValues_shape && !lmh &&
        imm != 0 && ir->ins[base].op == _PyJIT_OP_obj_AddressAt &&
        ir->ins[base].nargs >= 1) {
        _PyJitRef obj_r = _PyJitIR_Operands(ir, &ir->ins[base])[0];
        int sl = -1;
        if (!mj_licm_ref_is_inv_slot(ir, _PyMethodOpt_DomUnwrapAsObj(ir, obj_r), lws, &sl)) {
            return;
        }
        const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
        const MJSlotObjFact *lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
        int have_tp = (hso != NULL && (hso->exact_tp != NULL || hso->type_ver != 0)) ||
                      (lso != NULL && (lso->exact_tp != NULL || lso->type_ver != 0));
        if (have_tp && (hso == NULL || hso->shape != (uint64_t)imm)) {
            MJSlotObjFact *so = _PyMethodOpt_DomFindObj(hoist_f, sl, 1);
            if (so != NULL) {
                so->shape = (uint64_t)imm;
                if (so->exact_tp == NULL && so->type_ver == 0 && hso != NULL) {
                    so->exact_tp = hso->exact_tp;
                    so->type_ver = hso->type_ver;
                }
            }
        }
    }
}

static void
mj_licm_scan_block_chains(const MJMethod *m, uint32_t bi, uint64_t lws,
                          uint8_t lmh, const MJDomFacts *hf,
                          const MJDomFacts *hoist_f, MJLicmChain *chains,
                          int *nchains, MJLicmUse *cuses, int *ncuses)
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
        int match = 0;
        if (ins->field == _PyJIT_FIELD_Function_globals &&
            ir->ins[base].op == _PyJIT_OP_obj_LoadField &&
            ir->ins[base].field == _PyJIT_FIELD_Frame_funcobj &&
            ir->ins[base].nargs == 1) {
            _PyJitRef fr = _PyJitIR_Operands(ir, &ir->ins[base])[0];
            if (fr < base && ir->ins[fr].op == _PyJIT_OP_trace_Frame) {
                ckind = MJ_LICM_CHAIN_FUNC_GLOBALS;
                match = 1;
            }
        }
        else if (ins->field == _PyJIT_FIELD_Tuple_size ||
                 (ins->field == _PyJIT_FIELD_Tuple_items && ins->imm >= 0) ||
                 (!lmh && (ins->field == _PyJIT_FIELD_List_items ||
                           ins->field == _PyJIT_FIELD_List_size))) {
            int sl = -1;
            if (mj_licm_ref_is_inv_slot(ir, _PyMethodOpt_DomUnwrapAsObj(ir, base), lws, &sl)) {
                const void *want_tp = (ins->field == _PyJIT_FIELD_Tuple_size ||
                                       ins->field == _PyJIT_FIELD_Tuple_items)
                    ? (const void *)&PyTuple_Type
                    : (const void *)&PyList_Type;
                const MJSlotObjFact *hso = _PyMethodOpt_DomFindObjConst(hf, sl);
                const MJSlotObjFact *lso = _PyMethodOpt_DomFindObjConst(hoist_f, sl);
                if ((hso != NULL && hso->exact_tp == want_tp) ||
                    (lso != NULL && lso->exact_tp == want_tp)) {
                    ckind = MJ_LICM_CHAIN_OBJ_FIELD;
                    cslot = (int16_t)sl;
                    match = 1;
                }
            }
        }
        if (!match) {
            continue;
        }
        int cidx = -1;
        for (int ci = 0; ci < *nchains; ci++) {
            if (chains[ci].kind == ckind && chains[ci].slot == cslot &&
                chains[ci].field == ins->field && chains[ci].imm == ins->imm) {
                cidx = ci;
                break;
            }
        }
        if (cidx < 0) {
            if (*nchains >= MJ_LICM_MAX_CHAINS ||
                m->max_tpl_slots + (uint32_t)(*nchains) >= MJ_EBB_MAX_TPL) {
                continue;
            }
            cidx = (*nchains)++;
            chains[cidx] = (MJLicmChain){
                .kind = ckind,
                .slot = cslot,
                .field = ins->field,
                .imm = ins->imm,
                .rep = ins->rep,
                .tpl_slot = 0,
            };
        }
        if (*ncuses < MJ_LICM_MAX_USES) {
            cuses[(*ncuses)++] = (MJLicmUse){bi, k, cidx};
        }
    }
}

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
     * must check nested inner loops too).  Hoisted tpl slots are only sound
     * if no interior block can be externally entered or leave the C frame. */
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
                m->blocks[bi].term == MJ_TERM_GEN_RETURN) {
                loop_can_tpl = 0;
                break;
            }
        }
    }
    /* Only hoist from blocks guaranteed to execute on every entry to h (h
     * itself and any single-successor fallthrough chain before the first
     * branch/exit), so 0-iteration loops never execute speculative guards. */
    uint32_t uncond_blks[16];
    int nuncond = 0;
    uint32_t cur_u = h;
    while (nuncond < 16) {
        uncond_blks[nuncond++] = cur_u;
        const MJBlock *ub = &m->blocks[cur_u];
        if (ub->term != MJ_TERM_JUMP || ub->nguards > 0 || ub->succ[0] < 0) {
            break;
        }
        uint32_t nxt = (uint32_t)ub->succ[0];
        if (nxt == h || dt->loop_hdr[nxt] != (int32_t)h ||
            dt->is_must_ext[nxt] || dt->is_cold_rejoin[nxt]) {
            break;
        }
        cur_u = nxt;
    }

    uint64_t lws = dt->loop_writes_slot[lid];
    uint8_t lmh = dt->loop_may_mutate_heap[lid];
    const MJDomFacts *hf = &in_f[h];
    MJDomFacts hoist_f = {0};
    for (int ui = 0; ui < nuncond; ui++) {
        const _PyJitIR *ir = m->blocks[uncond_blks[ui]].ir;
        uint64_t li_mask = (uncond_blks[ui] == h) ? latch_int : 0;
        uint64_t lf_mask = (uncond_blks[ui] == h) ? latch_flt : 0;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_trace_Guard && ir->ins[k].nargs == 1) {
                mj_licm_record_guard(m, ir, k, lws, li_mask, lf_mask, lmh, hf,
                                     &hoist_f);
            }
        }
    }
    _PyMethodOpt_DomFilterGuardableFacts(&hoist_f);

    MJLicmChain chains[MJ_LICM_MAX_CHAINS];
    MJLicmUse cuses[MJ_LICM_MAX_USES];
    int nchains = 0, ncuses = 0;
    if (loop_can_tpl && m->max_tpl_slots < 60) {
        for (int ui = 0; ui < nuncond; ui++) {
            mj_licm_scan_block_chains(m, uncond_blks[ui], lws, lmh, hf, &hoist_f,
                                      chains, &nchains, cuses, &ncuses);
        }
    }
    if (_PyMethodOpt_DomFactsEmpty(&hoist_f) && nchains == 0) {
        return 0;
    }

    int32_t interp_bid = _PyMethodJit_GetInterpretBlock(m, (uint32_t)m->blocks[h].py_word);
    int32_t ph_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (interp_bid < 0 || ph_bid < 0) {
        return -1;
    }
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ph_bid, (uint32_t)m->blocks[h].py_word,
                        MJ_FRAME_LIVE, NULL);
    if (!_PyMethodOpt_DomFactsEmpty(&hoist_f) &&
        _PyMethodOpt_DomEmitFactGuards(&pbe, &hoist_f, interp_bid) < 0) {
        return -1;
    }
    for (int ci = 0; ci < nchains; ci++) {
        uint16_t tsl = (uint16_t)m->max_tpl_slots++;
        chains[ci].tpl_slot = tsl;
        _PyJitRef val;
        if (chains[ci].kind == MJ_LICM_CHAIN_FUNC_GLOBALS) {
            _PyJitRef fr = _PyMethodJit_BeFrame(&pbe);
            _PyJitRef fn = _PyMethodJit_BeLoadFieldCached(
                &pbe, fr, _PyJIT_FIELD_Frame_funcobj, _PyJIT_REP_PTR, -1);
            val = _PyMethodJit_BeLoadFieldCached(
                &pbe, fn, _PyJIT_FIELD_Function_globals, chains[ci].rep, -1);
        }
        else {
            _PyJitRef lv = _PyMethodJit_BeLoadHome(&pbe, chains[ci].slot);
            _PyJitRef obj = _PyMethodJit_BeEmitUnary(
                &pbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, lv);
            val = _PyMethodJit_BeLoadFieldCached(
                &pbe, obj, chains[ci].field, chains[ci].rep, chains[ci].imm);
        }
        _PyMethodJit_BeStoreTpl(&pbe, tsl, val);
    }
    if (m->failed) {
        return -1;
    }
    m->blocks[ph_bid].term = MJ_TERM_JUMP;
    m->blocks[ph_bid].succ[0] = (int32_t)h;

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
     * blocks targeting h) through PH so hoisted guards and tpl loads always run. */
    _PyMethodOpt_RedirectColdEdgesTo(m, nb, (int32_t)h, ph_bid);
    m->blocks[h].no_ext_entry = 1;
    if (nchains > 0) {
        /* Every interior block of a loop with hoisted tpl slots must refuse
         * direct external entry so control cannot reach h's TplLoad without
         * first initializing the tpl slots in ph_bid. */
        for (uint32_t i = 0; i < lqt; i++) {
            m->blocks[loop_wk[i]].no_ext_entry = 1;
        }
    }
    if (m->blocks[h].py_word >= 0 &&
        m->winfo[m->blocks[h].py_word].entry_block == (int32_t)h) {
        m->winfo[m->blocks[h].py_word].entry_block = ph_bid;
    }
    if (licm_ph_of_hdr != NULL) {
        licm_ph_of_hdr[h] = ph_bid;
    }
    return 1;
}

/* Dominator-based LICM: for each natural loop with hot non-backedge entry,
 * hoist unconditionally-executed loop-invariant guards and multi-load chains
 * into a hot preheader block PH.  Returns 1 if any loop was transformed. */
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
            m->blocks[h].is_cold || dt->is_must_ext[h]) {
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
