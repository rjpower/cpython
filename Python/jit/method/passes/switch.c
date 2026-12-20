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
switch_ins_is_slot_load(const _PyJitIR *ir, _PyJitRef r, int16_t *out_slot)
{
    if (r >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op != _PyJIT_OP_obj_LoadField || ins->nargs != 1 ||
        ins->field != _PyJIT_FIELD_Frame_slots || ins->imm < 0 ||
        ins->imm > INT16_MAX)
    {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
    if (base >= r || ir->ins[base].op != _PyJIT_OP_trace_Frame) {
        return 0;
    }
    *out_slot = (int16_t)ins->imm;
    return 1;
}

/* Classify a guard condition as a globals/builtins dict-identity or cell-valid
 * check (including LICM-hoisted TplLoad dict checks). Returns 1 if matched. */
static int
switch_classify_dict_guard(const MJMethod *m, const _PyJitIR *ir,
                           _PyJitRef cond, uint8_t *uses_globals,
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
    if (cond < ir->nins && ir->ins[cond].op == _PyJIT_OP_arith_Eq) {
        _PyJitRef lhs = _PyJIT_NO_REF;
        int64_t imm = 0;
        if (_PyMethodOpt_DomExtractCmpConst(ir, &ir->ins[cond], &lhs, &imm) &&
            lhs < cond && ir->ins[lhs].op == _PyJIT_OP_trace_TplLoad &&
            ir->ins[lhs].imm >= 0 && ir->ins[lhs].imm < MJ_EBB_MAX_TPL)
        {
            if (m->compile_globals != NULL &&
                (uintptr_t)imm == (uintptr_t)m->compile_globals)
            {
                *uses_globals = 1;
                if (*globals_tpl < 0) {
                    *globals_tpl = (int16_t)ir->ins[lhs].imm;
                }
                return 1;
            }
            if (m->compile_builtins != NULL &&
                (uintptr_t)imm == (uintptr_t)m->compile_builtins)
            {
                *uses_builtins = 1;
                if (*builtins_tpl < 0) {
                    *builtins_tpl = (int16_t)ir->ins[lhs].imm;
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
    if (ins->op == _PyJIT_OP_trace_Guard ||
        ins->op == _PyJIT_OP_trace_TplStore ||
        info->lowering != _PyJIT_LOWER_MACHINE ||
        info->reentry != _PyJIT_REENTRY_NONE ||
        _PyJitOp_IsStore(ins->op) ||
        (info->effects & ~_PyJIT_EFFECT_reads) != 0)
    {
        return 0;
    }
    if (ins->op == _PyJIT_OP_obj_LoadField) {
        return ins->field == _PyJIT_FIELD_Frame_slots ||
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
    const MJBlock *b = &m->blocks[bid];
    if (b->is_cold || b->term != MJ_TERM_BRANCH ||
        b->succ[0] < 0 || b->succ[1] < 0)
    {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    _PyJitRef cond = b->u.branch.cond;
    if (cond >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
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
    const _PyJitIns *li = &ir->ins[lhs];
    if (li->op == _PyJIT_OP_val_IntScaled && li->nargs == 1) {
        _PyJitRef x_ref = _PyJitIR_Operands(ir, li)[0];
        if (!switch_ins_is_slot_load(ir, x_ref, &x_slot) ||
            !switch_extract_scaled_const(imm, &const_val))
        {
            return 0;
        }
    }
    else if (li->op == _PyJIT_OP_val_IntIndex && li->nargs == 1) {
        _PyJitRef x_ref = _PyJitIR_Operands(ir, li)[0];
        if (!switch_ins_is_slot_load(ir, x_ref, &x_slot) ||
            !_PyValue_IntFitsInline(imm))
        {
            return 0;
        }
        const_val = imm;
    }
    else if (switch_ins_is_slot_load(ir, lhs, &x_slot)) {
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
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_Guard) {
            if (ins->nargs != 1) {
                return 0;
            }
            _PyJitRef gc = _PyJitIR_Operands(ir, ins)[0];
            if (gc < k && ir->ins[gc].op == _PyJIT_OP_val_BothInlineInt &&
                ir->ins[gc].nargs == 2)
            {
                const _PyJitRef *ga = _PyJitIR_Operands(ir, &ir->ins[gc]);
                int16_t s0 = -1, s1 = -1;
                int ok0 = switch_ins_is_slot_load(ir, ga[0], &s0) && s0 == x_slot;
                int ok1 = switch_ins_is_slot_load(ir, ga[1], &s1) && s1 == x_slot;
                int64_t tmp_c = 0;
                int c0 = (ga[0] < gc && ir->ins[ga[0]].op == _PyJIT_OP_trace_Const &&
                          switch_extract_inline_word(ir->ins[ga[0]].imm, &tmp_c));
                int c1 = (ga[1] < gc && ir->ins[ga[1]].op == _PyJIT_OP_trace_Const &&
                          switch_extract_inline_word(ir->ins[ga[1]].imm, &tmp_c));
                if ((ok0 && (ok1 || c1)) || (ok1 && c0)) {
                    continue;
                }
            }
            if (switch_classify_dict_guard(m, ir, gc, &uses_globals,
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
    out->arm_bid = eq_taken ? b->succ[0] : b->succ[1];
    out->next_bid = eq_taken ? b->succ[1] : b->succ[0];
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
    if (clr_bid >= m->nblocks) {
        return 0;
    }
    const MJBlock *b = &m->blocks[clr_bid];
    if (b->is_cold || b->py_word >= 0 || (!b->no_ext_entry && is_must_ext[clr_bid]) ||
        b->has_body_gate || b->nguards != 0 || b->term != MJ_TERM_JUMP ||
        b->succ[0] < 0 || pred_cnt[clr_bid] != 1)
    {
        return 0;
    }
    const _PyJitIR *ir = b->ir;
    int cleared1 = 0, cleared2 = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_Frame ||
            ins->op == _PyJIT_OP_trace_Const)
        {
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_LoadField) {
            int16_t sl = -1;
            if (!switch_ins_is_slot_load(ir, (_PyJitRef)k, &sl) ||
                (sl != t1 && sl != t2))
            {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Close && ins->nargs == 1) {
            int16_t sl = -1;
            _PyJitRef arg = _PyJitIR_Operands(ir, ins)[0];
            if (!switch_ins_is_slot_load(ir, arg, &sl) ||
                (sl != t1 && sl != t2))
            {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_InitField && ins->nargs == 2 &&
            ins->field == _PyJIT_FIELD_Frame_slots)
        {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] >= k || ir->ins[a[0]].op != _PyJIT_OP_trace_Frame ||
                a[1] >= k || ir->ins[a[1]].op != _PyJIT_OP_trace_Const ||
                ir->ins[a[1]].imm != 0)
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
    *out_target = b->succ[0];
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
    const MJBlock *bl = &m->blocks[bid];
    if (bl->is_cold || bl->term != MJ_TERM_JUMP || bl->succ[0] < 0) {
        return 0;
    }
    uint32_t cmp_bid = (uint32_t)bl->succ[0];
    if (cmp_bid >= m->nblocks || cmp_bid == bid) {
        return 0;
    }

    const _PyJitIR *ir = bl->ir;
    int16_t x_slot = -1;
    int16_t t_x = -1;
    int16_t t_c = -1;
    int64_t const_val = 0;
    uint8_t uses_globals = 0;
    uint8_t uses_builtins = 0;
    int16_t globals_tpl = -1;
    int16_t builtins_tpl = -1;
    uint32_t cold_rejoin_cnt = 0;

    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_Guard) {
            if (ins->nargs != 1 || ins->snap >= bl->nguards) {
                return 0;
            }
            _PyJitRef gc = _PyJitIR_Operands(ir, ins)[0];
            if (!switch_classify_dict_guard(m, ir, gc, &uses_globals,
                                            &uses_builtins, &globals_tpl,
                                            &builtins_tpl))
            {
                return 0;
            }
            int32_t gt = bl->guard_targets[ins->snap];
            if (gt >= 0 && (uint32_t)gt < m->nblocks) {
                const MJBlock *gb = &m->blocks[gt];
                if (gb->is_cold && gb->term == MJ_TERM_JUMP &&
                    gb->succ[0] == (int32_t)cmp_bid)
                {
                    cold_rejoin_cnt++;
                }
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_own_Dup && ins->nargs == 1) {
            int16_t sl = -1;
            if (!switch_ins_is_slot_load(ir, _PyJitIR_Operands(ir, ins)[0], &sl) ||
                sl < 0 || sl >= nfixed)
            {
                return 0;
            }
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_InitField && ins->nargs == 2 &&
            ins->field == _PyJIT_FIELD_Frame_slots &&
            ins->imm >= nfixed && ins->imm <= INT16_MAX)
        {
            const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
            if (a[0] >= k || ir->ins[a[0]].op != _PyJIT_OP_trace_Frame ||
                a[1] >= k)
            {
                return 0;
            }
            int16_t dst_t = (int16_t)ins->imm;
            _PyJitRef val_r = a[1];
            if (ir->ins[val_r].op == _PyJIT_OP_trace_Const &&
                ir->ins[val_r].rep == _PyJIT_REP_WORD)
            {
                int64_t cv = 0;
                if (t_c >= 0 || !switch_extract_inline_word(ir->ins[val_r].imm, &cv)) {
                    return 0;
                }
                t_c = dst_t;
                const_val = cv;
                continue;
            }
            if (ir->ins[val_r].op == _PyJIT_OP_own_Dup && ir->ins[val_r].nargs == 1) {
                val_r = _PyJitIR_Operands(ir, &ir->ins[val_r])[0];
            }
            int16_t src_sl = -1;
            if (t_x >= 0 || !switch_ins_is_slot_load(ir, val_r, &src_sl) ||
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
    const MJBlock *bc = &m->blocks[cmp_bid];
    if (bc->is_cold || bc->py_word >= 0 ||
        (!bc->no_ext_entry && is_must_ext[cmp_bid]) || bc->has_body_gate ||
        bc->term != MJ_TERM_BRANCH || bc->succ[0] < 0 || bc->succ[1] < 0 ||
        pred_cnt[cmp_bid] != 1u + cold_rejoin_cnt)
    {
        return 0;
    }

    const _PyJitIR *cir = bc->ir;
    _PyJitRef cond = bc->u.branch.cond;
    if (cond >= cir->nins) {
        return 0;
    }
    const _PyJitIns *ci = &cir->ins[cond];
    if ((ci->op != _PyJIT_OP_arith_Eq && ci->op != _PyJIT_OP_arith_Ne) ||
        ci->nargs != 2)
    {
        return 0;
    }
    const _PyJitRef *ca = _PyJitIR_Operands(cir, ci);
    if (ca[0] >= cond || ca[1] >= cond) {
        return 0;
    }
    int16_t cs0 = -1, cs1 = -1;
    if (cir->ins[ca[0]].op == _PyJIT_OP_val_IntScaled &&
        cir->ins[ca[1]].op == _PyJIT_OP_val_IntScaled &&
        cir->ins[ca[0]].nargs == 1 && cir->ins[ca[1]].nargs == 1)
    {
        if (!switch_ins_is_slot_load(cir, _PyJitIR_Operands(cir, &cir->ins[ca[0]])[0], &cs0) ||
            !switch_ins_is_slot_load(cir, _PyJitIR_Operands(cir, &cir->ins[ca[1]])[0], &cs1))
        {
            return 0;
        }
    }
    else if (cir->ins[ca[0]].op == _PyJIT_OP_val_IntIndex &&
             cir->ins[ca[1]].op == _PyJIT_OP_val_IntIndex &&
             cir->ins[ca[0]].nargs == 1 && cir->ins[ca[1]].nargs == 1)
    {
        if (!switch_ins_is_slot_load(cir, _PyJitIR_Operands(cir, &cir->ins[ca[0]])[0], &cs0) ||
            !switch_ins_is_slot_load(cir, _PyJitIR_Operands(cir, &cir->ins[ca[1]])[0], &cs1))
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

    for (uint32_t k = 0; k < cir->nins; k++) {
        const _PyJitIns *ins = &cir->ins[k];
        if (ins->op == _PyJIT_OP_trace_Guard) {
            if (ins->nargs != 1) {
                return 0;
            }
            _PyJitRef gc = _PyJitIR_Operands(cir, ins)[0];
            if (gc < k && cir->ins[gc].op == _PyJIT_OP_val_BothInlineInt &&
                cir->ins[gc].nargs == 2)
            {
                const _PyJitRef *ga = _PyJitIR_Operands(cir, &cir->ins[gc]);
                int16_t gs0 = -1, gs1 = -1;
                if (switch_ins_is_slot_load(cir, ga[0], &gs0) &&
                    switch_ins_is_slot_load(cir, ga[1], &gs1) &&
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
    uint32_t eq_clr = (uint32_t)(eq_taken ? bc->succ[0] : bc->succ[1]);
    uint32_t ne_clr = (uint32_t)(eq_taken ? bc->succ[1] : bc->succ[0]);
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

    int32_t bid = mj_cfg_add_block_from(m, -1, 0, parent_bid);
    if (bid < 0) {
        return -1;
    }
    (void)mj_cfg_mark_no_ext_entry(m, bid);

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
    _PyMethodJit_BeInit(&be, m, bid, 0, MJ_FRAME_LIVE, NULL);
    _PyJitRef xi = _PyMethodJit_BeLoadTpl(&be, xi_tpl, _PyJIT_REP_SIZE);
    _PyJitRef cv = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, cmp_val);
    _PyJitRef cargs[2] = {xi, cv};
    _PyJitRef cond = _PyMethodJit_BeEmitOp(&be, cmp_op, _PyJIT_REP_BOOL, 0, 0,
                                           cargs, 2);
    mj_cfg_set_branch(m, bid, cond, t_bid, f_bid);
    return m->failed ? -1 : bid;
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
        if (m->compile_globals == NULL || m->globals_cell == NULL) {
            return -1;
        }
        _PyJitRef gdict;
        if (globals_tpl >= 0) {
            gdict = _PyMethodJit_BeLoadTpl(be, (uint16_t)globals_tpl, _PyJIT_REP_PTR);
        }
        else {
            funcobj = _PyMethodJit_BeEmitOp(
                be, _PyJIT_OP_obj_LoadField, _PyJIT_REP_PTR,
                _PyJIT_FIELD_Frame_funcobj, -1, &frame, 1);
            gdict = _PyMethodJit_BeEmitOp(
                be, _PyJIT_OP_obj_LoadField, _PyJIT_REP_PTR,
                _PyJIT_FIELD_Function_globals, -1, &funcobj, 1);
        }
        _PyJitRef eq_a[2] = {
            gdict,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)m->compile_globals)
        };
        _PyJitRef gok = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, 0, 0, eq_a, 2);
        if (_PyMethodJit_BeEmitGuard(be, gok, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef vptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->globals_cell->valid);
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
        if (m->compile_builtins == NULL || m->builtins_cell == NULL) {
            return -1;
        }
        _PyJitRef bdict;
        if (builtins_tpl >= 0) {
            bdict = _PyMethodJit_BeLoadTpl(be, (uint16_t)builtins_tpl, _PyJIT_REP_PTR);
        }
        else {
            if (funcobj == _PyJIT_NO_REF) {
                funcobj = _PyMethodJit_BeEmitOp(
                    be, _PyJIT_OP_obj_LoadField, _PyJIT_REP_PTR,
                    _PyJIT_FIELD_Frame_funcobj, -1, &frame, 1);
            }
            bdict = _PyMethodJit_BeEmitOp(
                be, _PyJIT_OP_obj_LoadField, _PyJIT_REP_PTR,
                _PyJIT_FIELD_Function_builtins, -1, &funcobj, 1);
        }
        _PyJitRef eq_a[2] = {
            bdict,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)m->compile_builtins)
        };
        _PyJitRef bok = _PyMethodJit_BeEmitOp(
            be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, 0, 0, eq_a, 2);
        if (_PyMethodJit_BeEmitGuard(be, bok, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef vptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&m->builtins_cell->valid);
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
    if ((need_globals && (m->compile_globals == NULL || m->globals_cell == NULL)) ||
        (need_builtins && (m->compile_builtins == NULL || m->builtins_cell == NULL)))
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
    int32_t fallback_head_bid = mj_cfg_add_block_from(m, -1, 1, (int32_t)b0);
    if (fallback_head_bid < 0) {
        return -1;
    }

    /* Hoist body gates from intermediate steps onto b0 before marking the
     * linear fallback chain cold, so monitoring/respecialization on any elif
     * word still diverts at the head of the switch. When an intermediate step
     * has an additional cold predecessor (e.g. a cold external-entry adapter),
     * keep its own gate intact while also ensuring b0 carries a body gate. */
    for (int i = 1; i < nsteps; i++) {
        uint32_t ebid = steps[i].entry_bid;
        if (m->blocks[ebid].has_body_gate) {
            if (pred_cnt[ebid] == 1) {
                _PyMethodJit_HoistBodyGate(m, ebid, (int32_t)b0);
            }
            else {
                m->blocks[b0].has_body_gate = 1;
            }
        }
    }

    /* Move b0's original IR/guards/terminator into the cold fallback head and
     * give b0 a fresh IR buffer while preserving b0's entry/gate metadata. */
    _PyJitIR *fresh_ir = _PyJitIR_New(&m->zone, 0);
    if (fresh_ir == NULL) {
        m->failed = 1;
        return -1;
    }
    MJBlock *b0_blk = &m->blocks[b0];
    MJBlock *fb_blk = &m->blocks[fallback_head_bid];
    fb_blk->ir = b0_blk->ir;
    fb_blk->guard_targets = b0_blk->guard_targets;
    fb_blk->nguards = b0_blk->nguards;
    fb_blk->guards_cap = b0_blk->guards_cap;
    mj_cfg_copy_term(m, fallback_head_bid, (int32_t)b0);
    (void)mj_cfg_mark_no_ext_entry(m, fallback_head_bid);

    b0_blk = &m->blocks[b0];
    b0_blk->ir = fresh_ir;
    b0_blk->guard_targets = NULL;
    b0_blk->nguards = 0;
    b0_blk->guards_cap = 0;
    mj_cfg_clear_term(m, (int32_t)b0);

    /* Move consumed linear-chain blocks into the cold stream. Only drop
     * external entry on single-predecessor blocks so cold external-entry
     * adapters targeting an intermediate elif remain valid. */
    for (int i = 0; i < nsteps; i++) {
        if (i > 0) {
            uint32_t ebid = steps[i].entry_bid;
            if (pred_cnt[ebid] == 1) {
                m->blocks[ebid].is_cold = 1;
                (void)mj_cfg_mark_no_ext_entry(m, (int32_t)ebid);
            }
            else if (m->blocks[ebid].no_ext_entry) {
                m->blocks[ebid].is_cold = 1;
            }
        }
        if (steps[i].cmp_bid != steps[i].entry_bid) {
            m->blocks[steps[i].cmp_bid].is_cold = 1;
            (void)mj_cfg_mark_no_ext_entry(m, (int32_t)steps[i].cmp_bid);
        }
        if (steps[i].eq_clr_bid != UINT32_MAX) {
            m->blocks[steps[i].eq_clr_bid].is_cold = 1;
            (void)mj_cfg_mark_no_ext_entry(m, (int32_t)steps[i].eq_clr_bid);
        }
        if (steps[i].ne_clr_bid != UINT32_MAX) {
            m->blocks[steps[i].ne_clr_bid].is_cold = 1;
            (void)mj_cfg_mark_no_ext_entry(m, (int32_t)steps[i].ne_clr_bid);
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
    uint32_t py_w = (m->blocks[b0].py_word >= 0) ? (uint32_t)m->blocks[b0].py_word : 0u;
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
    _PyMethodJit_BeStoreTpl(&be, xi_tpl, xi);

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

    mj_cfg_set_branch(m, (int32_t)b0, cond, root_t, root_f);
    return m->failed ? -1 : 1;
}

static int
switch_block_can_drop_ext_entry(const MJMethod *m, uint32_t bid,
                                const uint8_t *is_must_ext)
{
    const MJBlock *b = &m->blocks[bid];
    if (b->no_ext_entry || !is_must_ext[bid]) {
        return 1;
    }
    if (b->py_word <= 0 || (uint32_t)b->py_word >= m->nwords) {
        return 0;
    }
    uint32_t w = (uint32_t)b->py_word;
    const MJWordInfo *wi = &m->winfo[w];
    if (wi->is_exc_handler || wi->viter_role == MJ_VITER_ROLE_HEADER ||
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
    if (!(ctx->valid_an & MJ_AN_DOM) || m->tier == MJ_TIER_BASELINE) {
        return MJ_PASS_UNCHANGED;
    }
    uint32_t nb = m->nblocks;
    if (nb < MJ_SWITCH_MIN_CASES || m->max_tpl_slots >= MJ_EBB_MAX_TPL) {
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
    const uint8_t *reach = ctx->dt.reach;
    const uint8_t *is_must_ext = ctx->dt.is_must_ext;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reach[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        int is_hot = !b->is_cold;
        int nsucc = _PyMethodOpt_BlockTermNSucc(b);
        for (int si = 0; si < nsucc; si++) {
            int32_t t = b->succ[si];
            if (t >= 0 && (uint32_t)t < nb) {
                pred_cnt[t]++;
                if (is_hot) {
                    hot_pred_cnt[t]++;
                }
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t t = b->guard_targets[g];
            if (t >= 0 && (uint32_t)t < nb) {
                pred_cnt[t]++;
                if (is_hot) {
                    hot_pred_cnt[t]++;
                }
            }
        }
        int32_t aux[MJ_AUX_COUNT];
        (void)_PyMethodOpt_BlockAuxEdges(b, aux);
        for (int ai = 0; ai < MJ_AUX_COUNT; ai++) {
            if (aux[ai] >= 0 && (uint32_t)aux[ai] < nb) {
                pred_cnt[aux[ai]]++;
                if (is_hot) {
                    hot_pred_cnt[aux[ai]]++;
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
            !m->blocks[st.next_bid].is_cold &&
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
        const MJBlock *b0_blk = &m->blocks[bi];

        while (nsteps < MJ_SWITCH_MAX_ARMS) {
            int32_t nxt_bid = steps[nsteps - 1].next_bid;
            if (nxt_bid < 0 || (uint32_t)nxt_bid >= nb) {
                break;
            }
            uint32_t nu = (uint32_t)nxt_bid;
            if (!reach[nu] || consumed[nu] || hot_pred_cnt[nu] != 1) {
                break;
            }
            const MJBlock *nb_blk = &m->blocks[nu];
            if (nb_blk->is_cold ||
                !switch_block_can_drop_ext_entry(m, nu, is_must_ext))
            {
                break;
            }
            if (nb_blk->has_body_gate) {
                if (b0_blk->py_word < 0) {
                    break;
                }
                int viter_compat =
                    (!nb_blk->has_viter_divert && !b0_blk->has_viter_divert) ||
                    (nb_blk->has_viter_divert && b0_blk->has_viter_divert &&
                     nb_blk->viter_divert_bid == b0_blk->viter_divert_bid);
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
            if (m->max_tpl_slots >= MJ_EBB_MAX_TPL) {
                break;
            }
            xi_tpl = (uint16_t)m->max_tpl_slots++;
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
