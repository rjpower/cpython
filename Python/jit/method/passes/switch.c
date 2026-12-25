/*
 * Balanced binary-search switch formation for the Method JIT CFG.
 * Runs in the optimization pipeline after dominator optimization (dom_opt) so
 * baked module/builtin constants and constant-folded comparisons are visible
 * as trace.Const values.
 *
 * Recognizes linear side-effect-free equality-dispatch chains testing the same
 * local frame slot against at least four distinct inline integer constants
 * (both direct TestBranch blocks and temp-copy + baked-global + TestBranch +
 * temp-clear step sequences). Rewrites the chain head into a single guarded
 * entry block checking optional watched-dict validity and val.BothInlineInt
 * once, then dispatching through an O(log N) balanced binary-search tree over
 * unboxed 51-bit signed integers (val.IntIndex).
 *
 * Non-inline-int inputs (floats, bools, big ints, custom __eq__ objects) and
 * invalidated watched globals branch to a cold clone of the original chain
 * head, preserving exact Python equality semantics and evaluation order.
 * Intermediate blocks must be non-external-entry single-predecessor blocks;
 * any body gates on consumed intermediate steps are hoisted onto the switch
 * head so sys.monitoring and respecialization continue to divert cleanly.
 */

#include "Python.h"
#include "pycore_jit_memory.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#include "pycore_code.h"
#include "pycore_value.h"
#include "opt.h"
#include "cfg_iter.h"

#define MJ_SWITCH_MIN_CASES 4
#define MJ_SWITCH_MAX_ARMS  128

typedef struct {
    uint32_t entry_bid;       /* entry block of this dispatch step */
    uint32_t cmp_bid;         /* compare block (same as entry_bid if direct) */
    uint32_t eq_clr_bid;      /* true-edge temp-clear block, or UINT32_MAX */
    uint32_t ne_clr_bid;      /* false-edge temp-clear block, or UINT32_MAX */
    uint32_t ne_pred_bid;     /* block whose edge enters next_bid */
    int32_t  arm_bid;         /* target block when slot == const_val */
    int32_t  next_bid;        /* target block when slot != const_val */
    int16_t  x_slot;          /* local frame slot being tested */
    int16_t  globals_tpl;     /* hoisted TplLoad slot for f_globals, or -1 */
    int16_t  builtins_tpl;    /* hoisted TplLoad slot for f_builtins, or -1 */
    int64_t  const_val;       /* exact signed 51-bit inline int key */
    uint8_t  uses_globals;    /* 1 if step relies on globals_cell->valid */
    uint8_t  uses_builtins;   /* 1 if step relies on builtins_cell->valid */
} MJSwitchStep;

typedef struct {
    int64_t val;
    int32_t arm_bid;
} MJSwitchCase;

/* ---- Analysis helpers: predecessor counts and inline-int extraction ---- */

static int
switch_extract_inline_word(int64_t raw_word, int64_t *out_val)
{
    PyValueBorrow v = { (uintptr_t)raw_word };
    if (!PyValue_IsInlineInt(v)) {
        return 0;
    }
    *out_val = _PyValue_UnscaleInt(_PyValue_IntScaled(v));
    return 1;
}

static int
switch_extract_scaled_const(int64_t scaled, int64_t *out_val)
{
    if (_PyValue_FloorScaled(scaled) != scaled) {
        return 0;
    }
    *out_val = _PyValue_UnscaleInt(scaled);
    return 1;
}

static int
switch_ins_is_slot_load(JitInsSpan sp, _PyJitRef r, int16_t *out_slot)
{
    if (r >= sp.n) {
        return 0;
    }
    const _PyJitIns *ins = &sp.ins[r];
    if (ins->op != _PyJIT_OP_frame_LoadSlot || ins->nargs != 1 ||
        ins->imm < 0 || ins->imm > INT16_MAX)
    {
        return 0;
    }
    _PyJitRef base = _PyJitSpan_Operands(sp, ins)[0];
    if (base >= r || sp.ins[base].op != _PyJIT_OP_core_Frame) {
        return 0;
    }
    *out_slot = (int16_t)ins->imm;
    return 1;
}

/* Classify a guard condition as a globals/builtins dict-identity or cell-valid
 * check (including LICM-hoisted TplLoad dict checks). Returns 1 if matched. */
static int
switch_classify_dict_guard(const MJMethod *m, const _PyJitIR *ir,
                           JitInsSpan sp, _PyJitRef cond, uint8_t *uses_globals,
                           uint8_t *uses_builtins, int16_t *globals_tpl,
                           int16_t *builtins_tpl)
{
    MJGuardFact gf;
    if (_PyMethodOpt_ParseGuardFact(m, ir, cond, &gf)) {
        if (gf.kind == MJ_GFACT_GLOBALS_DICT ||
            gf.kind == MJ_GFACT_GLOBALS_VALID)
        {
            *uses_globals = 1;
            return 1;
        }
        if (gf.kind == MJ_GFACT_BUILTINS_DICT ||
            gf.kind == MJ_GFACT_BUILTINS_VALID)
        {
            *uses_builtins = 1;
            return 1;
        }
    }
    if (cond < sp.n && sp.ins[cond].op == _PyJIT_OP_arith_Eq) {
        _PyJitRef lhs = _PyJIT_NO_REF;
        int64_t imm = 0;
        if (_PyMethodOpt_DomExtractCmpConst(ir, &sp.ins[cond], &lhs, &imm) &&
            lhs < cond && sp.ins[lhs].op == _PyJIT_OP_tpl_Load &&
            sp.ins[lhs].imm >= 0 && sp.ins[lhs].imm < MJ_EBB_MAX_TPL)
        {
            if (m->plan.compile_globals != NULL &&
                (uintptr_t)imm == (uintptr_t)m->plan.compile_globals)
            {
                *uses_globals = 1;
                if (*globals_tpl < 0) {
                    *globals_tpl = (int16_t)sp.ins[lhs].imm;
                }
                return 1;
            }
            if (m->plan.compile_builtins != NULL &&
                (uintptr_t)imm == (uintptr_t)m->plan.compile_builtins)
            {
                *uses_builtins = 1;
                if (*builtins_tpl < 0) {
                    *builtins_tpl = (int16_t)sp.ins[lhs].imm;
                }
                return 1;
            }
        }
    }
    return 0;
}

static int
switch_is_allowed_pure_read(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (ins->op == _PyJIT_OP_core_Guard ||
        ins->op == _PyJIT_OP_tpl_Store ||
        info->lowering != _PyJIT_LOWER_MACHINE ||
        !_PyJitOp_IsPureNoReentry(info) ||
        _PyJitOp_IsStore(ins->op) ||
        (info->effects & ~_PyJIT_EFFECT_reads) != 0)
    {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsLoad(ins->op)) {
        return ins->op == _PyJIT_OP_frame_LoadSlot ||
               ins->field == _PyJIT_FIELD_Frame_funcobj ||
               _PyJitField_IsImmutable(ins->field);
    }
    return 1;
}

/* Match a direct single-block inline-int equality branch:
 *   x = Frame.slots[x_slot]
 *   [optional BothInlineInt / watched-dict guards]
 *   branch (IntScaled(x) ==/!= Const(c<<13) | IntIndex(x) ==/!= Const(c)
 *           | x ==/!= Const(tagged_c)) -> arm_bid / next_bid */
static int
switch_match_direct_step(const MJMethod *m, uint32_t bid, int nfixed,
                         MJSwitchStep *out)
{
    JitBlockId id = jit_block_id((int32_t)bid);
    if (_PyMethodCfg_IsCold(m, id) ||
        _PyMethodCfg_TermKind(m, id) != MJ_TERM_BRANCH)
    {
        return 0;
    }
    int32_t s0 = _PyMethodCfg_Succ(m, id, 0).v;
    int32_t s1 = _PyMethodCfg_Succ(m, id, 1).v;
    if (s0 < 0 || s1 < 0) {
        return 0;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, id);
    JitInsSpan sp = _PyJitIR_Span(ir);
    _PyJitRef cond = _PyMethodCfg_TermBranch(m, id)->cond;
    if (cond >= sp.n) {
        return 0;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    if (ci->op != _PyJIT_OP_arith_Eq && ci->op != _PyJIT_OP_arith_Ne) {
        return 0;
    }
    _PyJitRef lhs = _PyJIT_NO_REF;
    int64_t imm = 0;
    if (!_PyMethodOpt_DomExtractCmpConst(ir, ci, &lhs, &imm) || lhs >= cond) {
        return 0;
    }

    int16_t x_slot = -1;
    int64_t const_val = 0;
    const _PyJitIns *li = &sp.ins[lhs];
    if (li->op == _PyJIT_OP_val_IntScaled && li->nargs == 1) {
        _PyJitRef x_ref = _PyJitSpan_Operands(sp, li)[0];
        if (!switch_ins_is_slot_load(sp, x_ref, &x_slot) ||
            !switch_extract_scaled_const(imm, &const_val))
        {
            return 0;
        }
    }
    else if (li->op == _PyJIT_OP_val_IntIndex && li->nargs == 1) {
        _PyJitRef x_ref = _PyJitSpan_Operands(sp, li)[0];
        if (!switch_ins_is_slot_load(sp, x_ref, &x_slot) ||
            !_PyValue_IntFitsInline(imm))
        {
            return 0;
        }
        const_val = imm;
    }
    else if (switch_ins_is_slot_load(sp, lhs, &x_slot)) {
        if (!switch_extract_inline_word(imm, &const_val)) {
            return 0;
        }
    }
    else {
        return 0;
    }
    if (x_slot < 0 || x_slot >= nfixed) {
        return 0;
    }

    uint8_t uses_globals = 0;
    uint8_t uses_builtins = 0;
    int16_t globals_tpl = -1;
    int16_t builtins_tpl = -1;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_core_Guard) {
            if (ins->nargs != 1) {
                return 0;
            }
            _PyJitRef gc = _PyJitSpan_Operands(sp, ins)[0];
            if (gc < k && sp.ins[gc].op == _PyJIT_OP_val_BothInlineInt &&
                sp.ins[gc].nargs == 2)
            {
                const _PyJitRef *ga = _PyJitSpan_Operands(sp, &sp.ins[gc]);
                int16_t s0 = -1, s1 = -1;
                int ok0 = switch_ins_is_slot_load(sp, ga[0], &s0) && s0 == x_slot;
                int ok1 = switch_ins_is_slot_load(sp, ga[1], &s1) && s1 == x_slot;
                int64_t tmp_c = 0;
                int c0 = (ga[0] < gc && sp.ins[ga[0]].op == _PyJIT_OP_core_Const &&
                          switch_extract_inline_word(sp.ins[ga[0]].imm, &tmp_c));
                int c1 = (ga[1] < gc && sp.ins[ga[1]].op == _PyJIT_OP_core_Const &&
                          switch_extract_inline_word(sp.ins[ga[1]].imm, &tmp_c));
                if ((ok0 && (ok1 || c1)) || (ok1 && c0)) {
                    continue;
                }
            }
            if (switch_classify_dict_guard(m, ir, sp, gc, &uses_globals,
                                           &uses_builtins, &globals_tpl,
                                           &builtins_tpl))
            {
                continue;
            }
            return 0;
        }
        if (!switch_is_allowed_pure_read(ins)) {
            return 0;
        }
    }

    int eq_taken = (ci->op == _PyJIT_OP_arith_Eq);
    out->entry_bid = bid;
    out->cmp_bid = bid;
    out->eq_clr_bid = UINT32_MAX;
    out->ne_clr_bid = UINT32_MAX;
    out->ne_pred_bid = bid;
    out->arm_bid = eq_taken ? s0 : s1;
    out->next_bid = eq_taken ? s1 : s0;
    out->x_slot = x_slot;
    out->globals_tpl = globals_tpl;
    out->builtins_tpl = builtins_tpl;
    out->const_val = const_val;
    out->uses_globals = uses_globals;
    out->uses_builtins = uses_builtins;
    return 1;
}

/* Verify that block `clr_bid` is a side-effect-free temp-slot clear trampoline
 * that clears temp slots t1 and t2 to 0 (with optional own.Close of values
 * loaded from t1/t2) and jumps unconditionally to *out_target. */
static int
switch_match_temp_clear(const MJMethod *m, uint32_t clr_bid,
                        const uint32_t *pred_cnt, const uint8_t *is_must_ext,
                        int16_t t1, int16_t t2, int32_t *out_target)
{
    if (clr_bid >= _PyMethodCfg_NumBlocks(m)) {
        return 0;
    }
    JitBlockId cid = jit_block_id((int32_t)clr_bid);
    int32_t c_s0 = _PyMethodCfg_Succ(m, cid, 0).v;
    if (_PyMethodCfg_IsCold(m, cid) || _PyMethodCfg_PyWord(m, cid) >= 0 ||
        (!_PyMethodCfg_NoExtEntry(m, cid) && is_must_ext[clr_bid]) ||
        _PyMethodCfg_HasBodyGate(m, cid) ||
        _PyMethodCfg_NumGuards(m, cid) != 0 ||
        _PyMethodCfg_TermKind(m, cid) != MJ_TERM_JUMP ||
        c_s0 < 0 || pred_cnt[clr_bid] != 1)
    {
        return 0;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, cid);
    JitInsSpan sp = _PyJitIR_Span(ir);
    int cleared1 = 0, cleared2 = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_core_Frame ||
            ins->op == _PyJIT_OP_core_Const)
        {
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_LoadSlot) {
            int16_t sl = -1;
            if (!switch_ins_is_slot_load(sp, (_PyJitRef)k, &sl) ||
                (sl != t1 && sl != t2))
            {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            int16_t sl = -1;
            _PyJitRef arg = _PyJitSpan_Operands(sp, ins)[0];
            if (!switch_ins_is_slot_load(sp, arg, &sl) ||
                (sl != t1 && sl != t2))
            {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_WriteSlot && ins->nargs == 2)
        {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            if (a[0] >= k || sp.ins[a[0]].op != _PyJIT_OP_core_Frame ||
                a[1] >= k || sp.ins[a[1]].op != _PyJIT_OP_core_Const ||
                sp.ins[a[1]].imm != 0)
            {
                return 0;
            }
            if (ins->imm == t1) {
                cleared1 = 1;
            }
            else if (ins->imm == t2) {
                cleared2 = 1;
            }
            else {
                return 0;
            }
            continue;
        }
        return 0;
    }
    if (!cleared1 || !cleared2) {
        return 0;
    }
    *out_target = c_s0;
    return 1;
}

/* Match a temp-copy + baked-global + TestBranch + temp-clear dispatch step:
 *   B_load: t1 = dup(Frame.slots[x_slot]); [dict guards]; t2 = Const(c); jump B_cmp
 *   B_cmp:  BothInlineInt(t1, t2); branch IntScaled(t1) ==/!= IntScaled(t2) -> clr_eq / clr_ne
 *   clr_eq: clear t1, t2; jump arm_bid
 *   clr_ne: clear t1, t2; jump next_bid */
static int
switch_match_temp_step(const MJMethod *m, uint32_t bid, int nfixed,
                       const uint32_t *pred_cnt, const uint8_t *is_must_ext,
                       MJSwitchStep *out)
{
    JitBlockId bl_id = jit_block_id((int32_t)bid);
    int32_t bl_s0 = _PyMethodCfg_Succ(m, bl_id, 0).v;
    if (_PyMethodCfg_IsCold(m, bl_id) ||
        _PyMethodCfg_TermKind(m, bl_id) != MJ_TERM_JUMP || bl_s0 < 0)
    {
        return 0;
    }
    uint32_t cmp_bid = (uint32_t)bl_s0;
    if (cmp_bid >= _PyMethodCfg_NumBlocks(m) || cmp_bid == bid) {
        return 0;
    }

    const _PyJitIR *ir = _PyMethodCfg_BlockIR(m, bl_id);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint16_t bl_ng = _PyMethodCfg_NumGuards(m, bl_id);
    int16_t x_slot = -1;
    int16_t t_x = -1;
    int16_t t_c = -1;
    int64_t const_val = 0;
    uint8_t uses_globals = 0;
    uint8_t uses_builtins = 0;
    int16_t globals_tpl = -1;
    int16_t builtins_tpl = -1;
    uint32_t cold_rejoin_cnt = 0;

    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_core_Guard) {
            if (ins->nargs != 1 || ins->snap >= bl_ng) {
                return 0;
            }
            _PyJitRef gc = _PyJitSpan_Operands(sp, ins)[0];
            if (!switch_classify_dict_guard(m, ir, sp, gc, &uses_globals,
                                            &uses_builtins, &globals_tpl,
                                            &builtins_tpl))
            {
                return 0;
            }
            int32_t gt = _PyMethodCfg_GuardTarget(m, bl_id, ins->snap).v;
            if (gt >= 0 && (uint32_t)gt < _PyMethodCfg_NumBlocks(m)) {
                JitBlockId gid = jit_block_id(gt);
                if (_PyMethodCfg_IsCold(m, gid) &&
                    _PyMethodCfg_TermKind(m, gid) == MJ_TERM_JUMP &&
                    _PyMethodCfg_Succ(m, gid, 0).v == (int32_t)cmp_bid)
                {
                    cold_rejoin_cnt++;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            int16_t sl = -1;
            if (!switch_ins_is_slot_load(sp, _PyJitSpan_Operands(sp, ins)[0], &sl) ||
                sl < 0 || sl >= nfixed)
            {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_frame_WriteSlot && ins->nargs == 2 &&
            ins->imm >= nfixed && ins->imm <= INT16_MAX)
        {
            const _PyJitRef *a = _PyJitSpan_Operands(sp, ins);
            if (a[0] >= k || sp.ins[a[0]].op != _PyJIT_OP_core_Frame ||
                a[1] >= k)
            {
                return 0;
            }
            int16_t dst_t = (int16_t)ins->imm;
            _PyJitRef val_r = a[1];
            if (sp.ins[val_r].op == _PyJIT_OP_core_Const &&
                sp.ins[val_r].rep == _PyJIT_REP_WORD)
            {
                int64_t cv = 0;
                if (t_c >= 0 || !switch_extract_inline_word(sp.ins[val_r].imm, &cv)) {
                    return 0;
                }
                t_c = dst_t;
                const_val = cv;
                continue;
            }
            if (sp.ins[val_r].op == _PyJIT_OP_own_Dup && sp.ins[val_r].nargs == 1) {
                val_r = _PyJitSpan_Operands(sp, &sp.ins[val_r])[0];
            }
            int16_t src_sl = -1;
            if (t_x >= 0 || !switch_ins_is_slot_load(sp, val_r, &src_sl) ||
                src_sl < 0 || src_sl >= nfixed)
            {
                return 0;
            }
            t_x = dst_t;
            x_slot = src_sl;
            continue;
        }
        if (!switch_is_allowed_pure_read(ins)) {
            return 0;
        }
    }
    if (x_slot < 0 || t_x < 0 || t_c < 0 || t_x == t_c) {
        return 0;
    }

    /* B_cmp must be entered only from B_load and B_load's cold fallback(s). */
    JitBlockId bc_id = jit_block_id((int32_t)cmp_bid);
    int32_t bc_s0 = _PyMethodCfg_Succ(m, bc_id, 0).v;
    int32_t bc_s1 = _PyMethodCfg_Succ(m, bc_id, 1).v;
    if (_PyMethodCfg_IsCold(m, bc_id) || _PyMethodCfg_PyWord(m, bc_id) >= 0 ||
        (!_PyMethodCfg_NoExtEntry(m, bc_id) && is_must_ext[cmp_bid]) ||
        _PyMethodCfg_HasBodyGate(m, bc_id) ||
        _PyMethodCfg_TermKind(m, bc_id) != MJ_TERM_BRANCH ||
        bc_s0 < 0 || bc_s1 < 0 ||
        pred_cnt[cmp_bid] != 1u + cold_rejoin_cnt)
    {
        return 0;
    }

    const _PyJitIR *cir = _PyMethodCfg_BlockIR(m, bc_id);
    JitInsSpan csp = _PyJitIR_Span(cir);
    _PyJitRef cond = _PyMethodCfg_TermBranch(m, bc_id)->cond;
    if (cond >= csp.n) {
        return 0;
    }
    const _PyJitIns *ci = &csp.ins[cond];
    if ((ci->op != _PyJIT_OP_arith_Eq && ci->op != _PyJIT_OP_arith_Ne) ||
        ci->nargs != 2)
    {
        return 0;
    }
    const _PyJitRef *ca = _PyJitSpan_Operands(csp, ci);
    if (ca[0] >= cond || ca[1] >= cond) {
        return 0;
    }
    int16_t cs0 = -1, cs1 = -1;
    if (csp.ins[ca[0]].op == _PyJIT_OP_val_IntScaled &&
        csp.ins[ca[1]].op == _PyJIT_OP_val_IntScaled &&
        csp.ins[ca[0]].nargs == 1 && csp.ins[ca[1]].nargs == 1)
    {
        if (!switch_ins_is_slot_load(csp, _PyJitSpan_Operands(csp, &csp.ins[ca[0]])[0], &cs0) ||
            !switch_ins_is_slot_load(csp, _PyJitSpan_Operands(csp, &csp.ins[ca[1]])[0], &cs1))
        {
            return 0;
        }
    }
    else if (csp.ins[ca[0]].op == _PyJIT_OP_val_IntIndex &&
             csp.ins[ca[1]].op == _PyJIT_OP_val_IntIndex &&
             csp.ins[ca[0]].nargs == 1 && csp.ins[ca[1]].nargs == 1)
    {
        if (!switch_ins_is_slot_load(csp, _PyJitSpan_Operands(csp, &csp.ins[ca[0]])[0], &cs0) ||
            !switch_ins_is_slot_load(csp, _PyJitSpan_Operands(csp, &csp.ins[ca[1]])[0], &cs1))
        {
            return 0;
        }
    }
    else {
        return 0;
    }
    if (!((cs0 == t_x && cs1 == t_c) || (cs0 == t_c && cs1 == t_x))) {
        return 0;
    }

    for (uint32_t k = 0; k < csp.n; k++) {
        const _PyJitIns *ins = &csp.ins[k];
        if (ins->op == _PyJIT_OP_core_Guard) {
            if (ins->nargs != 1) {
                return 0;
            }
            _PyJitRef gc = _PyJitSpan_Operands(csp, ins)[0];
            if (gc < k && csp.ins[gc].op == _PyJIT_OP_val_BothInlineInt &&
                csp.ins[gc].nargs == 2)
            {
                const _PyJitRef *ga = _PyJitSpan_Operands(csp, &csp.ins[gc]);
                int16_t gs0 = -1, gs1 = -1;
                if (switch_ins_is_slot_load(csp, ga[0], &gs0) &&
                    switch_ins_is_slot_load(csp, ga[1], &gs1) &&
                    (gs0 == t_x || gs0 == t_c) && (gs1 == t_x || gs1 == t_c))
                {
                    continue;
                }
            }
            return 0;
        }
        if (!switch_is_allowed_pure_read(ins)) {
            return 0;
        }
    }

    int eq_taken = (ci->op == _PyJIT_OP_arith_Eq);
    uint32_t eq_clr = (uint32_t)(eq_taken ? bc_s0 : bc_s1);
    uint32_t ne_clr = (uint32_t)(eq_taken ? bc_s1 : bc_s0);
    if (eq_clr == ne_clr) {
        return 0;
    }
    int32_t arm_bid = -1, next_bid = -1;
    if (!switch_match_temp_clear(m, eq_clr, pred_cnt, is_must_ext, t_x, t_c, &arm_bid) ||
        !switch_match_temp_clear(m, ne_clr, pred_cnt, is_must_ext, t_x, t_c, &next_bid))
    {
        return 0;
    }

    out->entry_bid = bid;
    out->cmp_bid = cmp_bid;
    out->eq_clr_bid = eq_clr;
    out->ne_clr_bid = ne_clr;
    out->ne_pred_bid = ne_clr;
    out->arm_bid = arm_bid;
    out->next_bid = next_bid;
    out->x_slot = x_slot;
    out->globals_tpl = globals_tpl;
    out->builtins_tpl = builtins_tpl;
    out->const_val = const_val;
    out->uses_globals = uses_globals;
    out->uses_builtins = uses_builtins;
    return 1;
}

static int
switch_match_step(const MJMethod *m, uint32_t bid, int nfixed,
                  const uint32_t *pred_cnt, const uint8_t *is_must_ext,
                  MJSwitchStep *out)
{
    if (switch_match_direct_step(m, bid, nfixed, out)) {
        return 1;
    }
    return switch_match_temp_step(m, bid, nfixed, pred_cnt, is_must_ext, out);
}

/* ---- Balanced binary-search decision tree emission ---- */

static int
switch_case_cmp(const void *pa, const void *pb)
{
    const MJSwitchCase *a = (const MJSwitchCase *)pa;
    const MJSwitchCase *b = (const MJSwitchCase *)pb;
    if (a->val < b->val) {
        return -1;
    }
    if (a->val > b->val) {
        return 1;
    }
    return 0;
}

static int32_t
switch_emit_tree(MJMethod *m, const MJSwitchCase *cases, int lo, int hi,
                 int32_t default_bid, uint16_t xi_tpl, int is_dense,
                 int32_t parent_bid)
{
    int count = hi - lo;
    assert(count >= 1);
    if (is_dense && count == 1) {
        return cases[lo].arm_bid;
    }

    JitBlockId bid = _PyMethodCfg_AddBlockFrom(m, -1, 0, jit_block_id(parent_bid));
    if (!jit_block_is_valid(bid)) {
        return -1;
    }
    (void)_PyMethodCfg_MarkNoExtEntry(m, bid);

    int32_t t_bid = -1;
    int32_t f_bid = -1;
    uint16_t cmp_op = _PyJIT_OP_arith_Lt;
    int64_t cmp_val = 0;

    if (!is_dense && count == 1) {
        cmp_op = _PyJIT_OP_arith_Eq;
        cmp_val = cases[lo].val;
        t_bid = cases[lo].arm_bid;
        f_bid = default_bid;
    }
    else if (!is_dense && count == 2) {
        cmp_op = _PyJIT_OP_arith_Eq;
        cmp_val = cases[lo].val;
        t_bid = cases[lo].arm_bid;
        f_bid = switch_emit_tree(m, cases, lo + 1, hi, default_bid, xi_tpl, 0,
                                 parent_bid);
        if (f_bid < 0) {
            return -1;
        }
    }
    else {
        int mid = lo + count / 2;
        cmp_op = _PyJIT_OP_arith_Lt;
        cmp_val = cases[mid].val;
        t_bid = switch_emit_tree(m, cases, lo, mid, default_bid, xi_tpl,
                                 is_dense, parent_bid);
        if (t_bid < 0) {
            return -1;
        }
        f_bid = switch_emit_tree(m, cases, mid, hi, default_bid, xi_tpl,
                                 is_dense, parent_bid);
        if (f_bid < 0) {
            return -1;
        }
    }

    MJBlockEmit be;
    uint32_t sw_pw = mj_block_origin_word(m, jit_block_id(parent_bid));
    _PyMethodJit_BeInit(&be, m, bid.v, sw_pw, MJ_FRAME_LIVE, NULL);
    _PyJitRef xi = _PyMethodJit_BeLoadTpl(&be, jit_tpl_slot((uint16_t)(xi_tpl)), _PyJIT_REP_SIZE);
    _PyJitRef cv = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, cmp_val);
    _PyJitRef cargs[2] = {xi, cv};
    _PyJitRef cond = _PyMethodJit_BeEmitOp(&be, cmp_op, _PyJIT_REP_BOOL, 0, 0,
                                           cargs, 2);
    _PyMethodCfg_SetBranch(m, bid, cond, jit_block_id(t_bid), jit_block_id(f_bid));
    return m->failed ? -1 : bid.v;
}

static int
switch_emit_dict_guards(MJBlockEmit *be, int need_globals, int need_builtins,
                        int16_t globals_tpl, int16_t builtins_tpl,
                        int32_t fallback_bid)
{
    MJMethod *m = be->m;
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef funcobj = _PyJIT_NO_REF;

    if (need_globals) {
        if (m->plan.compile_globals == NULL || m->plan.globals_cell == NULL) {
            return -1;
        }
        _PyJitRef gdict;
        if (globals_tpl >= 0) {
            gdict = _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)globals_tpl), _PyJIT_REP_PTR);
        }
        else {
            funcobj = _PyMethodJit_BeEmitOp(
                be, _PyJIT_OP_frame_LoadHdr, _PyJIT_REP_PTR,
                _PyJIT_FIELD_Frame_funcobj, -1, &frame, 1);
            gdict = _PyMethodJit_BeEmitOp(
                be, _PyJIT_OP_obj_LoadField, _PyJIT_REP_PTR,
                _PyJIT_FIELD_Function_globals, -1, &funcobj, 1);
        }
        _PyJitRef eq_a[2] = {
            gdict,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)m->plan.compile_globals)
        };
        _PyJitRef gok = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, 0, 0, eq_a, 2);
        if (_PyMethodJit_BeEmitGuard(be, gok, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef vptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->plan.globals_cell->valid);
        _PyJitRef vbyte = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, 0, 0, &vptr, 1);
        _PyJitRef ne_a[2] = {
            vbyte, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0)
        };
        _PyJitRef vok = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, 0, 0, ne_a, 2);
        if (_PyMethodJit_BeEmitGuard(be, vok, fallback_bid) < 0) {
            return -1;
        }
    }

    if (need_builtins) {
        if (m->plan.compile_builtins == NULL || m->plan.builtins_cell == NULL) {
            return -1;
        }
        _PyJitRef bdict;
        if (builtins_tpl >= 0) {
            bdict = _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)builtins_tpl), _PyJIT_REP_PTR);
        }
        else {
            if (funcobj == _PyJIT_NO_REF) {
                funcobj = _PyMethodJit_BeEmitOp(
                    be, _PyJIT_OP_frame_LoadHdr, _PyJIT_REP_PTR,
                    _PyJIT_FIELD_Frame_funcobj, -1, &frame, 1);
            }
            bdict = _PyMethodJit_BeEmitOp(
                be, _PyJIT_OP_obj_LoadField, _PyJIT_REP_PTR,
                _PyJIT_FIELD_Function_builtins, -1, &funcobj, 1);
        }
        _PyJitRef eq_a[2] = {
            bdict,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)m->plan.compile_builtins)
        };
        _PyJitRef bok = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, 0, 0, eq_a, 2);
        if (_PyMethodJit_BeEmitGuard(be, bok, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef vptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->plan.builtins_cell->valid);
        _PyJitRef vbyte = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_mem_Load8, _PyJIT_REP_I64, 0, 0, &vptr, 1);
        _PyJitRef ne_a[2] = {
            vbyte, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0)
        };
        _PyJitRef vok = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, 0, 0, ne_a, 2);
        if (_PyMethodJit_BeEmitGuard(be, vok, fallback_bid) < 0) {
            return -1;
        }
    }
    return 0;
}

static int
switch_bid_in_chain(const MJSwitchStep *steps, int nsteps, int32_t bid)
{
    if (bid < 0) {
        return 0;
    }
    uint32_t u = (uint32_t)bid;
    for (int i = 0; i < nsteps; i++) {
        if (steps[i].entry_bid == u || steps[i].cmp_bid == u ||
            steps[i].eq_clr_bid == u || steps[i].ne_clr_bid == u)
        {
            return 1;
        }
    }
    return 0;
}

static int
switch_transform_chain(MJMethod *m, const MJSwitchStep *steps, int nsteps,
                       const uint32_t *pred_cnt, uint16_t xi_tpl)
{
    MJSwitchCase cases[MJ_SWITCH_MAX_ARMS];
    int ncases = 0;
    int need_globals = 0;
    int need_builtins = 0;
    for (int i = 0; i < nsteps; i++) {
        need_globals |= steps[i].uses_globals;
        need_builtins |= steps[i].uses_builtins;
        /* Preserve if/elif duplicate-key semantics: first matching arm wins. */
        int dup = 0;
        for (int j = 0; j < ncases; j++) {
            if (cases[j].val == steps[i].const_val) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            cases[ncases].val = steps[i].const_val;
            cases[ncases].arm_bid = steps[i].arm_bid;
            ncases++;
        }
    }
    if (ncases < MJ_SWITCH_MIN_CASES) {
        return 0;
    }
    if ((need_globals && (m->plan.compile_globals == NULL || m->plan.globals_cell == NULL)) ||
        (need_builtins && (m->plan.compile_builtins == NULL || m->plan.builtins_cell == NULL)))
    {
        return 0;
    }
    int32_t default_bid = steps[nsteps - 1].next_bid;
    if (default_bid < 0 || switch_bid_in_chain(steps, nsteps, default_bid)) {
        return 0;
    }
    for (int i = 0; i < ncases; i++) {
        if (cases[i].arm_bid < 0 ||
            switch_bid_in_chain(steps, nsteps, cases[i].arm_bid))
        {
            return 0;
        }
    }

    qsort(cases, (size_t)ncases, sizeof(cases[0]), switch_case_cmp);

    uint32_t b0 = steps[0].entry_bid;
    JitBlockId b0_id = jit_block_id((int32_t)b0);
    JitBlockId fb_id = _PyMethodCfg_AddBlockFrom(m, -1, 1, b0_id);
    if (!jit_block_is_valid(fb_id)) {
        return -1;
    }
    int32_t fallback_head_bid = fb_id.v;

    /* Hoist body gates from intermediate steps onto b0 before marking the
     * linear fallback chain cold, so monitoring/respecialization on any elif
     * word still diverts at the head of the switch. When an intermediate step
     * has an additional cold predecessor (e.g. a cold external-entry adapter),
     * keep its own gate intact while also ensuring b0 carries a body gate. */
    for (int i = 1; i < nsteps; i++) {
        uint32_t ebid = steps[i].entry_bid;
        if (_PyMethodCfg_HasBodyGate(m, jit_block_id((int32_t)ebid))) {
            if (pred_cnt[ebid] == 1) {
                _PyMethodJit_HoistBodyGate(m, ebid, (int32_t)b0);
            }
            else {
                _PyMethodCfg_SetBodyGate(m, b0_id, 1);
            }
        }
    }

    /* Move b0's original IR/guards/terminator into the cold fallback head and
     * give b0 a fresh IR buffer while preserving b0's entry/gate metadata. */
    if (_PyMethodCfg_MoveBodyTo(m, b0_id, fb_id) < 0) {
        return -1;
    }
    (void)_PyMethodCfg_MarkNoExtEntry(m, fb_id);

    /* Move consumed linear-chain blocks into the cold stream. Only drop
     * external entry on single-predecessor blocks so cold external-entry
     * adapters targeting an intermediate elif remain valid. */
    for (int i = 0; i < nsteps; i++) {
        if (i > 0) {
            uint32_t ebid = steps[i].entry_bid;
            JitBlockId e_id = jit_block_id((int32_t)ebid);
            if (pred_cnt[ebid] == 1) {
                _PyMethodCfg_SetCold(m, e_id, 1);
                (void)_PyMethodCfg_MarkNoExtEntry(m, e_id);
            }
            else if (_PyMethodCfg_NoExtEntry(m, e_id)) {
                _PyMethodCfg_SetCold(m, e_id, 1);
            }
        }
        if (steps[i].cmp_bid != steps[i].entry_bid) {
            JitBlockId cid = jit_block_id((int32_t)steps[i].cmp_bid);
            _PyMethodCfg_SetCold(m, cid, 1);
            (void)_PyMethodCfg_MarkNoExtEntry(m, cid);
        }
        if (steps[i].eq_clr_bid != UINT32_MAX) {
            JitBlockId eqid = jit_block_id((int32_t)steps[i].eq_clr_bid);
            _PyMethodCfg_SetCold(m, eqid, 1);
            (void)_PyMethodCfg_MarkNoExtEntry(m, eqid);
        }
        if (steps[i].ne_clr_bid != UINT32_MAX) {
            JitBlockId neid = jit_block_id((int32_t)steps[i].ne_clr_bid);
            _PyMethodCfg_SetCold(m, neid, 1);
            (void)_PyMethodCfg_MarkNoExtEntry(m, neid);
        }
    }

    int is_dense = (cases[ncases - 1].val - cases[0].val == (int64_t)(ncases - 1));
    int32_t root_t = -1;
    int32_t root_f = -1;
    if (is_dense) {
        root_t = switch_emit_tree(m, cases, 0, ncases, default_bid, xi_tpl, 1,
                                  (int32_t)b0);
        if (root_t < 0) {
            return -1;
        }
        root_f = default_bid;
    }
    else {
        int mid = ncases / 2;
        root_t = switch_emit_tree(m, cases, 0, mid, default_bid, xi_tpl, 0,
                                  (int32_t)b0);
        if (root_t < 0) {
            return -1;
        }
        root_f = switch_emit_tree(m, cases, mid, ncases, default_bid, xi_tpl, 0,
                                  (int32_t)b0);
        if (root_f < 0) {
            return -1;
        }
    }

    MJBlockEmit be;
    int32_t b0_pw = _PyMethodCfg_PyWord(m, b0_id);
    uint32_t py_w = (b0_pw >= 0) ? (uint32_t)b0_pw : 0u;
    _PyMethodJit_BeInit(&be, m, (int32_t)b0, py_w, MJ_FRAME_LIVE, NULL);
    if (switch_emit_dict_guards(&be, need_globals, need_builtins,
                                steps[0].globals_tpl, steps[0].builtins_tpl,
                                fallback_head_bid) < 0)
    {
        return -1;
    }
    _PyJitRef x = _PyMethodJit_BeLoadHome(&be, steps[0].x_slot);
    _PyJitRef bi_a[2] = {x, x};
    _PyJitRef is_int = _PyMethodJit_BeEmitOp(
        &be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, 0, 0, bi_a, 2);
    if (_PyMethodJit_BeEmitGuard(&be, is_int, fallback_head_bid) < 0) {
        return -1;
    }
    _PyJitRef xi = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, x);
    _PyMethodJit_BeStoreTpl(&be, jit_tpl_slot((uint16_t)(xi_tpl)), xi);

    _PyJitRef cond;
    if (is_dense) {
        _PyJitRef idx = xi;
        if (cases[0].val != 0) {
            _PyJitRef sub_a[2] = {
                xi, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, cases[0].val)
            };
            idx = _PyMethodJit_BeEmitOp(&be, _PyJIT_OP_arith_Sub,
                                        _PyJIT_REP_SIZE, 0, 0, sub_a, 2);
        }
        _PyJitRef ltu_a[2] = {
            idx, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)ncases)
        };
        cond = _PyMethodJit_BeEmitOp(&be, _PyJIT_OP_arith_LtU,
                                     _PyJIT_REP_BOOL, 0, 0, ltu_a, 2);
    }
    else {
        int mid = ncases / 2;
        _PyJitRef lt_a[2] = {
            xi, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, cases[mid].val)
        };
        cond = _PyMethodJit_BeEmitOp(&be, _PyJIT_OP_arith_Lt,
                                     _PyJIT_REP_BOOL, 0, 0, lt_a, 2);
    }

    _PyMethodCfg_SetBranch(m, b0_id, cond, jit_block_id(root_t), jit_block_id(root_f));
    return m->failed ? -1 : 1;
}

static int
switch_block_can_drop_ext_entry(const MJMethod *m, uint32_t bid,
                                const uint8_t *is_must_ext)
{
    JitBlockId id = jit_block_id((int32_t)bid);
    if (_PyMethodCfg_NoExtEntry(m, id) || !is_must_ext[bid]) {
        return 1;
    }
    int32_t pw = _PyMethodCfg_PyWord(m, id);
    if (pw <= 0 || (uint32_t)pw >= m->nwords) {
        return 0;
    }
    uint32_t w = (uint32_t)pw;
    const MJWordInfo *wi = &m->winfo[w];
    if (wi->is_exc_handler ||
        mj_viter_role_eq(wi->viter_role, MJ_VITER_ROLE_HEADER) ||
        _PyIR_HandlerFamily[wi->handler] == IR_FAMILY_Resume)
    {
        return 0;
    }
    /* An elif head sitting immediately after an unlowered arm body that ends
     * in an unconditional Jump/Return/Raise/Reraise cannot be entered by
     * fallthrough from the preceding word; verify no unlowered word targets w. */
    uint32_t prev_w = UINT32_MAX;
    for (uint32_t u = w; u > 0; u--) {
        if (m->winfo[u - 1].is_head) {
            prev_w = u - 1;
            break;
        }
    }
    if (prev_w == UINT32_MAX) {
        return 0;
    }
    int pfam = _PyIR_HandlerFamily[m->winfo[prev_w].handler];
    if (pfam != IR_FAMILY_Jump && pfam != IR_FAMILY_Return &&
        pfam != IR_FAMILY_Raise && pfam != IR_FAMILY_Reraise)
    {
        return 0;
    }
    for (uint32_t u = 0; u < m->nwords; u++) {
        if (m->winfo[u].is_head && !m->winfo[u].lowered &&
            _PyMethodJit_StaticTarget(m->words, u) == (int)w)
        {
            return 0;
        }
    }
    return 1;
}

/* ---- Pass entry point ---- */

int
_PyMethodPass_FormSwitches(MJMethod *m, MJPassCtx *ctx)
{
    if (m->tier == MJ_TIER_BASELINE) {
        return MJ_PASS_UNCHANGED;
    }
    const MJDomTree *dt = _PyMethodAn_Dom(ctx, MJ_AN_DOM_STRUCT);
    if (dt == NULL) {
        if (m->budget.exhausted) {
            return MJ_PASS_BUDGET;
        }
        return m->failed ? -1 : MJ_PASS_UNCHANGED;
    }
    uint32_t nb = _PyMethodCfg_NumBlocks(m);
    if (nb < MJ_SWITCH_MIN_CASES || m->plan.max_tpl_slots >= MJ_EBB_MAX_TPL) {
        return MJ_PASS_UNCHANGED;
    }
    int nfixed = _PyCode_IRFixed(m->code);
    if (nfixed <= 0) {
        return MJ_PASS_UNCHANGED;
    }

    /* Count total and hot incoming CFG edges (succ[], guard_targets[], aux
     * edges) across all reachable blocks so single-predecessor checks are
     * exact while tolerating cold external-entry adapter predecessors. */
    uint32_t *pred_cnt = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint32_t *hot_pred_cnt = _PyJitZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint8_t *consumed = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (pred_cnt == NULL || hot_pred_cnt == NULL || consumed == NULL) {
        m->failed = 1;
        return -1;
    }
    const uint8_t *reach = dt->reach;
    const uint8_t *is_must_ext = dt->is_must_ext;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        JitBlockId bid = jit_block_id((int32_t)bi);
        int is_hot = !_PyMethodCfg_IsCold(m, bid);
        MJEdgeIter eit = mj_edge_iter_init(m, bid);
        int32_t t;
        while (mj_edge_next(&eit, &t, NULL)) {
            if (t >= 0 && (uint32_t)t < nb) {
                pred_cnt[t]++;
                if (is_hot) {
                    hot_pred_cnt[t]++;
                }
            }
        }
    }

    /* Precompute which reachable blocks are valid dispatch steps so we only
     * start chain collection at maximal chain heads. */
    uint8_t *has_step_pred = _PyJitZone_Alloc(&m->zone, (size_t)nb);
    if (has_step_pred == NULL) {
        m->failed = 1;
        return -1;
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        MJSwitchStep st;
        if (!switch_match_step(m, bi, nfixed, pred_cnt, is_must_ext, &st)) {
            continue;
        }
        if (st.next_bid >= 0 && (uint32_t)st.next_bid < nb &&
            hot_pred_cnt[st.next_bid] == 1 &&
            !_PyMethodCfg_IsCold(m, jit_block_id(st.next_bid)) &&
            switch_block_can_drop_ext_entry(m, (uint32_t)st.next_bid, is_must_ext))
        {
            MJSwitchStep nxt;
            if (switch_match_step(m, (uint32_t)st.next_bid, nfixed, pred_cnt,
                                  is_must_ext, &nxt) &&
                nxt.x_slot == st.x_slot)
            {
                has_step_pred[st.next_bid] = 1;
            }
        }
    }

    int changed = 0;
    int xi_tpl_allocated = 0;
    uint16_t xi_tpl = 0;

    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi] || consumed[bi] || has_step_pred[bi]) {
            continue;
        }
        MJSwitchStep steps[MJ_SWITCH_MAX_ARMS];
        int nsteps = 0;
        if (!switch_match_step(m, bi, nfixed, pred_cnt, is_must_ext, &steps[0])) {
            continue;
        }
        nsteps = 1;
        JitBlockId b0_id = jit_block_id((int32_t)bi);
        int32_t b0_pw = _PyMethodCfg_PyWord(m, b0_id);
        int b0_has_vd = _PyMethodCfg_HasViterDivert(m, b0_id);
        JitBlockId b0_vd = _PyMethodCfg_ViterDivertBid(m, b0_id);

        while (nsteps < MJ_SWITCH_MAX_ARMS) {
            int32_t nxt_bid = steps[nsteps - 1].next_bid;
            if (nxt_bid < 0 || (uint32_t)nxt_bid >= nb) {
                break;
            }
            uint32_t nu = (uint32_t)nxt_bid;
            if (!reach[nu] || consumed[nu] || hot_pred_cnt[nu] != 1) {
                break;
            }
            JitBlockId nu_id = jit_block_id(nxt_bid);
            if (_PyMethodCfg_IsCold(m, nu_id) ||
                !switch_block_can_drop_ext_entry(m, nu, is_must_ext))
            {
                break;
            }
            if (_PyMethodCfg_HasBodyGate(m, nu_id)) {
                if (b0_pw < 0) {
                    break;
                }
                int nu_has_vd = _PyMethodCfg_HasViterDivert(m, nu_id);
                int viter_compat =
                    (!nu_has_vd && !b0_has_vd) ||
                    (nu_has_vd && b0_has_vd &&
                     jit_block_eq(_PyMethodCfg_ViterDivertBid(m, nu_id), b0_vd));
                if (!viter_compat) {
                    break;
                }
            }
            if (switch_bid_in_chain(steps, nsteps, nxt_bid)) {
                break;
            }
            MJSwitchStep cand;
            if (!switch_match_step(m, nu, nfixed, pred_cnt, is_must_ext, &cand) ||
                cand.x_slot != steps[0].x_slot)
            {
                break;
            }
            steps[nsteps++] = cand;
        }

        if (nsteps < MJ_SWITCH_MIN_CASES) {
            continue;
        }
        if (!xi_tpl_allocated) {
            if (m->plan.max_tpl_slots >= MJ_EBB_MAX_TPL) {
                break;
            }
            xi_tpl = (uint16_t)m->plan.max_tpl_slots++;
            xi_tpl_allocated = 1;
        }
        int trc = switch_transform_chain(m, steps, nsteps, pred_cnt, xi_tpl);
        if (trc < 0) {
            return -1;
        }
        if (trc > 0) {
            changed = 1;
            for (int i = 0; i < nsteps; i++) {
                consumed[steps[i].entry_bid] = 1;
                if (steps[i].cmp_bid < nb) {
                    consumed[steps[i].cmp_bid] = 1;
                }
                if (steps[i].eq_clr_bid < nb) {
                    consumed[steps[i].eq_clr_bid] = 1;
                }
                if (steps[i].ne_clr_bid < nb) {
                    consumed[steps[i].ne_clr_bid] = 1;
                }
            }
        }
    }

    return changed ? (MJ_PASS_CHANGED_CFG | MJ_PASS_CHANGED_IR) : MJ_PASS_UNCHANGED;
}

#endif  /* _PY_JIT_SUPPORTED */
