/* Single-owner compilation planner for the direct-lowering flat-CFG SSA
 * method JIT (Python/method_plan.c).
 *
 * Computes one immutable per-word MJWordInfo plan before any IR expansion
 * runs: CFG leaders (using _PyIR_ExceptionNext()), lowerability, the single
 * MJSpecialHandler table, body-gate ownership, miss-fallback eligibility,
 * OSR Jump.Warm site numbering, and straight-line EBB grouping. */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_feedback.h"
#include "pycore_ir.h"
#include "pycore_ir_exception.h"
#include "pycore_jit.h"
#include "pycore_lock.h"
#include "pycore_method_jit.h"
#include "pycore_rop_metadata.h"
#include "pycore_jit_ir.h"

#ifdef _PY_JIT_SUPPORTED

#include "trace_template.h"
#include "method_jit_internal.h"

#define MJ_MAX_EBB_WORDS          64
#define MJ_MAX_EBB_WORDS_BASELINE 16

/* Single authoritative classification of hand-lowered special handlers. */
MJSpecialHandler
_PyMethodPlan_SpecialHandler(uint16_t handler)
{
    switch (handler) {
        case ROP_HANDLER_Jump_Warm:
        case ROP_HANDLER_Jump_Poll:
            return MJ_SPECIAL_JUMP_WARM;
        case ROP_HANDLER_Start_Frame:
            return MJ_SPECIAL_START_FRAME;
        case ROP_HANDLER_Resume_Poll:
        case ROP_HANDLER_Resume_Warm:
            return MJ_SPECIAL_RESUME_POLL;
        case ROP_HANDLER_Call_PolyExact:
            return MJ_SPECIAL_CALL_POLY_EXACT;
        case ROP_HANDLER_Unpack_Tuple:
            return MJ_SPECIAL_UNPACK_TUPLE;
        case ROP_HANDLER_Unpack_List:
            return MJ_SPECIAL_UNPACK_LIST;
        case ROP_HANDLER_Unpack_Generic:
            return MJ_SPECIAL_UNPACK_GENERIC;
        case ROP_HANDLER_Binary_Generic:
            return MJ_SPECIAL_BINARY_GENERIC;
        case ROP_HANDLER_Add_Generic:
            return MJ_SPECIAL_ADD_GENERIC;
        case ROP_HANDLER_GetAttr_PointerSlot:
            return MJ_SPECIAL_GETATTR_POINTER_SLOT;
        case ROP_HANDLER_ForIter_Gen:
            return MJ_SPECIAL_FOR_ITER_GEN;
        case ROP_HANDLER_Send_Gen:
            return MJ_SPECIAL_SEND_GEN;
        case ROP_HANDLER_Yield_Ordinary:
        case ROP_HANDLER_YieldFrom_Delegated:
            return MJ_SPECIAL_YIELD;
        case ROP_HANDLER_Return_Generator:
        case ROP_HANDLER_Return_GeneratorEmpty:
            return MJ_SPECIAL_RETURN_GENERATOR;
        default:
            return MJ_SPECIAL_NONE;
    }
}

int
_PyMethodPlan_NeedsDrainAfter(int op)
{
    if (op == _PyJIT_OP_frame_DrainFinalizers ||
        op == _PyJIT_OP_own_RetireFrame ||
        op == _PyJIT_OP_own_RetireFixed) {
        return 0;
    }
    uint8_t re = _PyJit_Ops[op].reentry;
    return re == _PyJIT_REENTRY_DRAINS || re == _PyJIT_REENTRY_PYTHON;
}

/* ---- Per-template immutable plan cache --------------------------------- */

typedef struct {
    uint16_t max_opd_end_bit;
    uint8_t static_ok;
    uint8_t can_fallthrough_ebb;
    uint8_t has_name_arg;
    uint8_t target_opd_mask;
    uint8_t raw_target_opd_mask;
    uint8_t name_opd_mask;
    uint8_t span16_opd_mask;
} TplPlanEntry;

static TplPlanEntry tpl_plan_cache[ROP_NUM_ARMS];
static int tpl_plan_ready[ROP_NUM_ARMS];
static PyMutex tpl_plan_mutex = {0};

static int tpl_can_fallthrough_ebb_raw(const _PyTraceTpl *t);

static void
tpl_plan_note_arg(const _PyTraceTpl *t, const _PyTraceTplArg *a, TplPlanEntry *pe)
{
    if (a->kind == _PyTRACE_TPLARG_NAME) {
        pe->has_name_arg = 1;
        if (a->index < t->noperands &&
            TPL_OPERAND(t, a->index)->kind != _PyTRACE_TPLOPD_CALL_HOME) {
            pe->name_opd_mask |= (uint8_t)(1u << a->index);
        }
    }
    else if (a->kind == _PyTRACE_TPLARG_TARGET) {
        if (a->index < t->noperands) {
            uint8_t k = TPL_OPERAND(t, a->index)->kind;
            if (k != _PyTRACE_TPLOPD_TARGET && k != _PyTRACE_TPLOPD_CALL_HOME) {
                pe->raw_target_opd_mask |= (uint8_t)(1u << a->index);
            }
        }
    }
}

static void
tpl_plan_cache_build(TplPlanEntry *pe, const _PyTraceTpl *t)
{
    memset(pe, 0, sizeof(*pe));
    pe->can_fallthrough_ebb = (uint8_t)tpl_can_fallthrough_ebb_raw(t);
    if (t->backedge || t->nblocks == 0 || t->nblocks > MJ_MAX_TPL_BLOCKS ||
        t->nvalues > _PyTRACE_TPL_MAX_VALUES ||
        t->noperands > _PyTRACE_TPL_MAX_OPERANDS) {
        return;
    }
    uint16_t max_end = 0;
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyTRACE_TPLOPD_CALL_HOME) {
            continue;
        }
        uint16_t end_bit = (uint16_t)(o->offset + o->bits);
        if (end_bit > max_end) {
            max_end = end_bit;
        }
        if (o->kind == _PyTRACE_TPLOPD_TARGET) {
            pe->target_opd_mask |= (uint8_t)(1u << i);
        }
    }
    pe->max_opd_end_bit = max_end;

    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            for (int j = 0; j < op->nargs; j++) {
                tpl_plan_note_arg(t, TPL_ARG(t, op, j), pe);
            }
            switch (op->code) {
                case _PyTRACE_TPL_UNSUPPORTED:
                    return;
                case _PyTRACE_TPL_OP: {
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    if (info->lowering == _PyJIT_LOWER_NONE || info->held != 0) {
                        return;
                    }
                    if (!_PyJitOp_IsFieldOp(op->op) && info->ncases > 1) {
                        return;
                    }
                    break;
                }
                case _PyTRACE_TPL_CASES: {
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    if (info->lowering == _PyJIT_LOWER_NONE || info->held != 0) {
                        return;
                    }
                    if (info->lowering == _PyJIT_LOWER_CALL) {
                        if (info->ncases == 0 || info->ncases > MJ_MAX_CASES ||
                            op->flags > info->ncases || info->outcomes == NULL) {
                            return;
                        }
                    }
                    else if (info->lowering == _PyJIT_LOWER_MACHINE) {
                        if (info->ncases < 2 || info->ncases > MJ_MAX_CASES) {
                            return;
                        }
                    }
                    else {
                        return;
                    }
                    for (int ei = 0; ei < op->flags; ei++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        for (int j = 0; j < e->nargs; j++) {
                            tpl_plan_note_arg(t, TPL_EDGE_ARG(t, e, j), pe);
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_BRANCH:
                case _PyTRACE_TPL_GOTO: {
                    int nedges = op->code == _PyTRACE_TPL_BRANCH ? 2 : 1;
                    for (int ei = 0; ei < nedges; ei++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        for (int j = 0; j < e->nargs; j++) {
                            tpl_plan_note_arg(t, TPL_EDGE_ARG(t, e, j), pe);
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_EXIT:
                    if (op->aux != 0 && op->aux != 1 &&
                        op->aux != _PyTRACE_TPL_EXIT_RAISE &&
                        op->aux != _PyTRACE_TPL_EXIT_REDIRECT &&
                        op->aux != _PyTRACE_TPL_EXIT_ENTER &&
                        op->aux != _PyTRACE_TPL_EXIT_RETURN) {
                        return;
                    }
                    if (op->aux == 1) {
                        uint16_t idx = TPL_ARG(t, op, 0)->index;
                        if (idx < t->noperands) {
                            uint8_t k = TPL_OPERAND(t, idx)->kind;
                            if (k != _PyTRACE_TPLOPD_TARGET &&
                                k != _PyTRACE_TPLOPD_CALL_HOME) {
                                pe->raw_target_opd_mask |= (uint8_t)(1u << idx);
                            }
                        }
                    }
                    break;
                case _PyTRACE_TPL_TAKE_RANGE:
                    if (op->flags != _PyTRACE_TPL_NO_OPERAND) {
                        const _PyTraceTplArg *af = TPL_ARG(t, op, 2);
                        const _PyTraceTplArg *an = TPL_ARG(t, op, 3);
                        if (af->kind != _PyTRACE_TPLARG_CONST &&
                            af->kind != _PyTRACE_TPLARG_IMM) {
                            return;
                        }
                        if (an->kind == _PyTRACE_TPLARG_VALUE) {
                            if (op->aux != _PyJIT_FIELD_Tuple_items ||
                                op->flags >= t->noperands) {
                                return;
                            }
                            if (TPL_OPERAND(t, op->flags)->kind != _PyTRACE_TPLOPD_CALL_HOME) {
                                pe->span16_opd_mask |= (uint8_t)(1u << op->flags);
                            }
                        }
                        else if (an->kind != _PyTRACE_TPLARG_CONST &&
                                 an->kind != _PyTRACE_TPLARG_IMM) {
                            return;
                        }
                    }
                    break;
                case _PyTRACE_TPL_TAKE_SPAN:
                    if (op->aux >= t->noperands) {
                        return;
                    }
                    if (TPL_OPERAND(t, op->aux)->kind != _PyTRACE_TPLOPD_CALL_HOME) {
                        pe->span16_opd_mask |= (uint8_t)(1u << op->aux);
                    }
                    break;
                default:
                    break;
            }
        }
    }
    pe->static_ok = 1;
}

static const TplPlanEntry *
tpl_plan_cache_get(const _PyTraceTpl *t)
{
    if (t == NULL) {
        return NULL;
    }
    ptrdiff_t tid = t - _PyTrace_Templates;
    if (tid < 0 || tid >= ROP_NUM_ARMS) {
        return NULL;
    }
    if (_Py_atomic_load_int_acquire(&tpl_plan_ready[tid])) {
        return &tpl_plan_cache[tid];
    }
    PyMutex_Lock(&tpl_plan_mutex);
    if (!_Py_atomic_load_int_relaxed(&tpl_plan_ready[tid])) {
        tpl_plan_cache_build(&tpl_plan_cache[tid], t);
        _Py_atomic_store_int_release(&tpl_plan_ready[tid], 1);
    }
    PyMutex_Unlock(&tpl_plan_mutex);
    return &tpl_plan_cache[tid];
}

int
_PyMethodPlan_CanLowerTemplate(const MJMethod *m, uint32_t w, int handler)
{
    const _PyTraceTpl *t = template_of(handler);
    const TplPlanEntry *pe = tpl_plan_cache_get(t);
    if (pe == NULL || !pe->static_ok) {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    if (wlen == 0 || w + wlen > m->nwords) {
        return 0;
    }
    if (t->size != 0 && t->size > wlen) {
        return 0;
    }
    if ((uint32_t)pe->max_opd_end_bit > wlen * 64u) {
        return 0;
    }
    if (pe->has_name_arg &&
        (m->code->co_names == NULL || !PyTuple_Check(m->code->co_names))) {
        return 0;
    }
    uint8_t check_mask = (uint8_t)(pe->target_opd_mask | pe->raw_target_opd_mask |
                                   pe->name_opd_mask | pe->span16_opd_mask);
    if (check_mask == 0) {
        if (pe->has_name_arg && PyTuple_GET_SIZE(m->code->co_names) == 0) {
            return 0;
        }
        return 1;
    }
    const _PyIRWord *wp = &m->words[w];
    uint64_t nnames = pe->has_name_arg
        ? (uint64_t)PyTuple_GET_SIZE(m->code->co_names) : 0;
    for (uint8_t mask = check_mask; mask != 0; mask &= (uint8_t)(mask - 1)) {
        int i = __builtin_ctz((unsigned)mask);
        uint8_t bit = (uint8_t)(1u << i);
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        uint64_t v = field_bits(wp, o->offset, o->bits);
        uint64_t val = v;
        if (pe->target_opd_mask & bit) {
            int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                  64 - o->bits);
            int64_t tgt = (int64_t)w + 1 + d;
            if (tgt < 0 || (uint64_t)tgt >= m->nwords) {
                return 0;
            }
            val = (uint64_t)tgt;
        }
        if ((pe->raw_target_opd_mask & bit) && val >= m->nwords) {
            return 0;
        }
        if ((pe->name_opd_mask & bit) && val >= nnames) {
            return 0;
        }
        if ((pe->span16_opd_mask & bit) && val > 16) {
            return 0;
        }
    }
    if (pe->has_name_arg && pe->name_opd_mask == 0 && nnames == 0) {
        return 0;
    }
    return 1;
}

/* Classify word w's dedicated (non-shared) feedback entry:
 *  0 = no dedicated feedback entry (NULL or IR_FB_SHARED)
 *  1 = untouched (FB_COLD, !jit_missed, counter == warmup)
 *  2 = touched (state != FB_COLD || jit_missed || counter != warmup) */
static int
word_fb_status(const MJMethod *m, uint32_t w, uint16_t warmup)
{
    if (m->exec == NULL) {
        return 0;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (h == NULL || h == _PyIR_FbEntry(m->words, IR_FB_SHARED)) {
        return 0;
    }
    if (h->state == FB_COLD && !h->jit_missed &&
        FT_ATOMIC_LOAD_UINT16_RELAXED(h->counter.value_and_backoff) == warmup) {
        return 1;
    }
    return 2;
}

/* On warmed-up functions (not cold PYTHON_JIT=always compiles or unprofiled
 * manual _PyJit_Compile calls when JIT is off), skip lowering specializable
 * generic words whose dedicated feedback counter is still completely untouched
 * (0 executions during warmup).  Those words live on untaken branches; if ever
 * reached later, they run once in the interpreter (ticking their feedback) and
 * immediately rejoin compiled code via rejoin_bits. */
static int
word_is_untouched_cold_generic(const MJMethod *m, uint32_t w, int handler)
{
    const _PyTraceTpl *t = template_of(handler);
    if (!m->has_profile || t == NULL || t->ncands == 0) {
        return 0;
    }
    return word_fb_status(m, w, adaptive_counter_warmup().value_and_backoff) == 1;
}

/* Whether generic handler can be lowered for word w (either via its template
 * or via a hand-lowered special generic fallback in method_special.c). */
static int
can_lower_generic_handler(const MJMethod *m, uint32_t w, int generic)
{
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    if (wlen == 0 || w + wlen > m->nwords) {
        return 0;
    }
    switch (_PyMethodPlan_SpecialHandler((uint16_t)generic)) {
        case MJ_SPECIAL_BINARY_GENERIC:
            return wlen >= 2;
        case MJ_SPECIAL_ADD_GENERIC:
            return wlen >= 1;
        case MJ_SPECIAL_UNPACK_GENERIC: {
            uint32_t count = IR_A(m->words[w]);
            return count <= _PY_ROP_PARK;
        }
        default:
            return _PyMethodPlan_CanLowerTemplate(m, w, generic);
    }
}

int
_PyMethodPlan_CanLowerWord(const MJMethod *m, uint32_t w)
{
    uint16_t handler = (uint16_t)IR_HANDLER(m->words[w]);
    switch (_PyMethodPlan_SpecialHandler(handler)) {
        case MJ_SPECIAL_JUMP_WARM: {
            int tgt = _PyMethodJit_StaticTarget(m->words, w);
            return tgt >= 0 && (uint32_t)tgt < m->nwords;
        }
        case MJ_SPECIAL_START_FRAME: {
            int tgt = _PyMethodJit_StaticTarget(m->words, w);
            return tgt >= 0 && (uint32_t)tgt < m->nwords && w + 1 < m->nwords;
        }
        case MJ_SPECIAL_RESUME_POLL:
            return w + 1 < m->nwords;
        case MJ_SPECIAL_CALL_POLY_EXACT:
        case MJ_SPECIAL_GETATTR_POINTER_SLOT:
        case MJ_SPECIAL_RETURN_GENERATOR: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            return wlen > 0 && w + wlen <= m->nwords;
        }
        case MJ_SPECIAL_FOR_ITER_GEN:
        case MJ_SPECIAL_SEND_GEN:
        case MJ_SPECIAL_YIELD: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            return wlen == 1 && w + 1 < m->nwords;
        }
        case MJ_SPECIAL_UNPACK_TUPLE:
        case MJ_SPECIAL_UNPACK_LIST: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            uint32_t count = IR_A(m->words[w]);
            return wlen > 0 && w + wlen <= m->nwords && count <= _PY_ROP_PARK;
        }
        case MJ_SPECIAL_UNPACK_GENERIC:
        case MJ_SPECIAL_BINARY_GENERIC:
        case MJ_SPECIAL_ADD_GENERIC:
            if (!can_lower_generic_handler(m, w, handler)) {
                return 0;
            }
            return !word_is_untouched_cold_generic(m, w, handler);
        case MJ_SPECIAL_NONE:
            if (!_PyMethodPlan_CanLowerTemplate(m, w, handler)) {
                return 0;
            }
            return !word_is_untouched_cold_generic(m, w, handler);
    }
    Py_UNREACHABLE();
}

/* Returns the family's generic handler if word w is a specialized arm whose
 * feedback shows misses since specialization (and whose generic arm is
 * lowerable), else 0. */
static uint16_t
plan_word_miss_generic(const MJMethod *m, uint32_t w)
{
    int handler = m->winfo[w].handler;
    int generic = _PyJit_GenericOf(handler);
    if (generic == handler) {
        return 0;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (h == NULL || h == _PyIR_FbEntry(m->words, IR_FB_SHARED)) {
        return 0;
    }
    if (!_PySpec_FbHasMissed(h)) {
        return 0;
    }
    return can_lower_generic_handler(m, w, generic) ? (uint16_t)generic : 0;
}

/* Decode the IR exception table via _PyIR_ExceptionNext() to mark every
 * exception handler target word as a CFG leader. */
static void
mark_exception_handlers(MJMethod *m)
{
    if (m->code->_co_ir == NULL) {
        return;
    }
    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(m->code);
    const unsigned char *scan = semantic.exceptions;
    const unsigned char *end = scan + semantic.exceptions_size;
    while (scan < end) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&scan, end, &entry) < 0) {
            break;
        }
        if (entry.target >= 0 && (uint32_t)entry.target < m->nwords) {
            m->winfo[entry.target].is_leader = 1;
            m->winfo[entry.target].is_exc_handler = 1;
        }
    }
}

/* Whether word w's arm can be rewritten in place by specialization, PEP 523
 * despecialization, or Start/Resume updates (so it needs a body gate for
 * internal diversion). */
static int
word_can_change_arm(int handler)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->fb != _PyIR_LOC_NONE || fmt->fb_size != 0) {
        return 1;
    }
    int fam = _PyIR_HandlerFamily[handler];
    if (fam == IR_FAMILY_Start || fam == IR_FAMILY_Resume ||
        (fmt->effects & _PyIR_PUSHES_FRAME) != 0) {
        return 1;
    }
    if (handler >= ROP_FIRST_HANDLER &&
        handler < ROP_FIRST_HANDLER + ROP_NUM_ARMS &&
        _PyRop_Arms[handler - ROP_FIRST_HANDLER].in_place) {
        return 1;
    }
    return 0;
}

/* Whether template t's hot path from block 0 executes in a single MJBlock and
 * falls straight through to EXIT(0) (next word), so a consecutive non-leader
 * word can be merged directly into the same EBB block without splitting. */
static int
tpl_can_fallthrough_ebb_raw(const _PyTraceTpl *t)
{
    if (t == NULL || t->ncands > 0 || t->nblocks == 0 ||
        t->nblocks > MJ_MAX_TPL_BLOCKS) {
        return 0;
    }
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    tpl_init_consts(consts);
    uint8_t pure_miss[MJ_MAX_TPL_BLOCKS];
    _PyMethodJit_ComputePureMiss(t, consts, pure_miss, 0);

    /* Walk the unique hot fallthrough chain starting at block 0. */
    uint8_t visited[MJ_MAX_TPL_BLOCKS] = {0};
    int cur = 0;
    while (cur >= 0 && cur < t->nblocks) {
        if (visited[cur]) {
            return 0;
        }
        visited[cur] = 1;
        const _PyTraceTplBlock *b = TPL_BLOCK(t, cur);
        int next = -1;
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            switch (op->code) {
                case _PyTRACE_TPL_OP:
                    if (_PyJit_Ops[op->op].lowering == _PyJIT_LOWER_CALL &&
                        _PyMethodPlan_NeedsDrainAfter(op->op)) {
                        return 0;
                    }
                    break;
                case _PyTRACE_TPL_ARGS_SPEND:
                case _PyTRACE_TPL_TAKE_SPAN:
                case _PyTRACE_TPL_TAKE_RANGE:
                    if (op->code != _PyTRACE_TPL_TAKE_RANGE ||
                        op->flags == _PyTRACE_TPL_NO_OPERAND) {
                        return 0;
                    }
                    break;
                case _PyTRACE_TPL_CASES: {
                    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
                    int inlined_case0 = 0;
                    if (info->lowering == _PyJIT_LOWER_MACHINE) {
                        inlined_case0 = 1;
                    }
                    else if (_PyJitOp_IsInlineCases(op->op) && op->flags == 2) {
                        const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                        const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                        inlined_case0 = (e0->nargs == 0 && e1->nargs == 0);
                    }
                    if (!inlined_case0) {
                        return 0;
                    }
                    const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    if (e0->block == _PyTRACE_TPL_NO_BLOCK || pure_miss[e0->block]) {
                        return 0;
                    }
                    next = e0->block;
                    break;
                }
                case _PyTRACE_TPL_BRANCH: {
                    const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                    int e0_miss = (e0->block == _PyTRACE_TPL_NO_BLOCK || pure_miss[e0->block]);
                    int e1_miss = (e1->block == _PyTRACE_TPL_NO_BLOCK || pure_miss[e1->block]);
                    if (!e0_miss && e1_miss) {
                        next = e0->block;
                    }
                    else if (!e1_miss && e0_miss) {
                        next = e1->block;
                    }
                    else if (!e1_miss && !e0_miss && e0->freq == 2 && e0->nargs == 0) {
                        next = e1->block;
                    }
                    else {
                        return 0;
                    }
                    break;
                }
                case _PyTRACE_TPL_GOTO: {
                    const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                    if (ge->block == _PyTRACE_TPL_NO_BLOCK || pure_miss[ge->block]) {
                        return 0;
                    }
                    next = ge->block;
                    break;
                }
                case _PyTRACE_TPL_EXIT:
                    return op->aux == 0;
                case _PyTRACE_TPL_MISS:
                    return 0;
                default:
                    break;
            }
        }
        cur = next;
    }
    return 0;
}

static inline int
tpl_can_fallthrough_ebb(const _PyTraceTpl *t)
{
    const TplPlanEntry *pe = tpl_plan_cache_get(t);
    return pe != NULL ? pe->can_fallthrough_ebb : 0;
}

static uint32_t
word_plan_length(const MJMethod *m, uint32_t w)
{
    const _PyTraceTpl *tpl = template_of(m->winfo[w].handler);
    return (tpl != NULL && tpl->size)
        ? tpl->size : (uint32_t)_PyIR_WordLength(m->words[w]);
}

/* Whether word next_w can legally join the EBB after cur_w. */
static int
can_join_ebb(const MJMethod *m, uint32_t cur_w, uint32_t next_w)
{
    if (next_w >= m->nwords || !m->winfo[next_w].is_head ||
        !m->winfo[next_w].lowered || m->winfo[next_w].is_leader ||
        m->winfo[next_w].ebb_head != next_w) {
        return 0;
    }
    if (m->winfo[cur_w].miss_generic != 0) {
        return 0;
    }
    uint16_t nh = m->winfo[next_w].handler;
    if (_PyMethodPlan_SpecialHandler(nh) != MJ_SPECIAL_NONE) {
        return 0;
    }
    const _PyTraceTpl *ntpl = template_of(nh);
    if (ntpl == NULL || ntpl->ncands > 0) {
        return 0;
    }
    if ((_PyIR_FormatOf(nh)->effects & _PyIR_PUSHES_FRAME) != 0 &&
        nh != ROP_HANDLER_Return_Empty) {
        return 0;
    }
    return 1;
}

/* Compute straight-line EBB grouping and up-front body-gate ownership before
 * allocating any MJBlocks. */
static void
plan_ebb_groups(MJMethod *m)
{
    uint32_t nwords = m->nwords;
    int max_ebb = (m->tier == MJ_TIER_BASELINE)
        ? MJ_MAX_EBB_WORDS_BASELINE : MJ_MAX_EBB_WORDS;
    for (uint32_t w = 0; w < nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].ebb_head != w) {
            continue;
        }
        uint16_t h = m->winfo[w].handler;
        if (_PyMethodPlan_SpecialHandler(h) != MJ_SPECIAL_NONE) {
            continue;
        }
        if (m->tier != MJ_TIER_BASELINE && _PyMethodInline_IsCandidateHandler(h)) {
            continue;
        }
        if (!tpl_can_fallthrough_ebb(template_of(h))) {
            continue;
        }
        uint32_t cur_w = w;
        int ebb_words = 1;
        while (ebb_words < max_ebb) {
            uint32_t next_w = cur_w + word_plan_length(m, cur_w);
            if (!can_join_ebb(m, cur_w, next_w)) {
                break;
            }
            m->winfo[cur_w].ebb_next = next_w;
            m->winfo[next_w].ebb_head = w;
            if (m->winfo[next_w].needs_gate) {
                m->winfo[w].has_body_gate = 1;
                m->winfo[next_w].gate_word = w;
            }
            cur_w = next_w;
            ebb_words++;
            if (!tpl_can_fallthrough_ebb(template_of(m->winfo[cur_w].handler))) {
                break;
            }
        }
    }
}

static int
word_has_touched_fb(const MJMethod *m, uint32_t w, uint16_t warmup)
{
    return word_fb_status(m, w, warmup) == 2;
}

static int
family_falls_through(int fam)
{
    return fam != IR_FAMILY_Jump &&
           fam != IR_FAMILY_Return &&
           fam != IR_FAMILY_Raise &&
           fam != IR_FAMILY_Reraise;
}

/* On profiled functions, mark provably unvisited / cold basic blocks (and
 * subgraphs dominated solely by them or untouched exception handlers) so they
 * emit tiny cold EXIT_INTERPRET stubs instead of full template expansions. */
static void
plan_mark_cold_blocks(MJMethod *m, uint8_t *word_cold)
{
    assert(m->has_profile);
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    uint32_t bb_start_buf[128], bb_end_buf[128], bb_last_w_buf[128];
    int32_t word_bb_buf[128];
    uint32_t *bb_start, *bb_end, *bb_last_w;
    int32_t *word_bb;
    if (nwords <= 128) {
        bb_start = bb_start_buf;
        bb_end = bb_end_buf;
        bb_last_w = bb_last_w_buf;
        word_bb = word_bb_buf;
    }
    else {
        bb_start = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint32_t));
        bb_end = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint32_t));
        bb_last_w = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint32_t));
        word_bb = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(int32_t));
        if (bb_start == NULL || bb_end == NULL || bb_last_w == NULL || word_bb == NULL) {
            return;
        }
    }
    memset(word_bb, 0xFF, (size_t)nwords * sizeof(int32_t));
    uint32_t nbb = 0;
    for (uint32_t w = 0; w < nwords; ) {
        if (!m->winfo[w].is_head) {
            w++;
            continue;
        }
        uint32_t cur_bb = nbb++;
        bb_start[cur_bb] = w;
        uint32_t last_w = w;
        do {
            uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
            word_bb[w] = (int32_t)cur_bb;
            last_w = w;
            w += len;
        } while (w < nwords && (!m->winfo[w].is_head || !m->winfo[w].is_leader));
        bb_end[cur_bb] = w;
        bb_last_w[cur_bb] = last_w;
    }
    if (nbb <= 1) {
        return;
    }

    uint8_t bb_flags_buf[64 * 5];
    uint32_t bfs_q_buf[64];
    uint8_t *bb_cold, *bb_hot_fb, *bb_start_res, *bb_has_pred, *bb_reach;
    uint32_t *bfs_q;
    if (nbb <= 64) {
        memset(bb_flags_buf, 0, (size_t)nbb * 5);
        bb_cold = bb_flags_buf;
        bb_hot_fb = bb_cold + nbb;
        bb_start_res = bb_hot_fb + nbb;
        bb_has_pred = bb_start_res + nbb;
        bb_reach = bb_has_pred + nbb;
        bfs_q = bfs_q_buf;
    }
    else {
        uint8_t *flags = _PyJitZone_Alloc(&m->zone, (size_t)nbb * 5);
        bfs_q = _PyJitZone_Alloc(&m->zone, (size_t)nbb * sizeof(uint32_t));
        if (flags == NULL || bfs_q == NULL) {
            return;
        }
        bb_cold = flags;
        bb_hot_fb = bb_cold + nbb;
        bb_start_res = bb_hot_fb + nbb;
        bb_has_pred = bb_start_res + nbb;
        bb_reach = bb_has_pred + nbb;
    }

    uint16_t warmup = adaptive_counter_warmup().value_and_backoff;
    for (uint32_t b = 0; b < nbb; b++) {
        uint8_t untouched_fb = 0;
        for (uint32_t w = bb_start[b]; w < bb_end[b]; ) {
            uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
            int h = m->winfo[w].handler;
            int fam = _PyIR_HandlerFamily[h];
            if (fam == IR_FAMILY_Start || fam == IR_FAMILY_Resume) {
                bb_start_res[b] = 1;
            }
            int fb_st = word_fb_status(m, w, warmup);
            if (fb_st == 2) {
                bb_hot_fb[b] = 1;
            }
            else if (fb_st == 1) {
                const _PyTraceTpl *t = template_of(h);
                if (t != NULL && t->ncands > 0) {
                    untouched_fb = 1;
                }
            }
            w += len;
        }
        uint32_t last_w = bb_last_w[b];
        int last_fam = _PyIR_HandlerFamily[m->winfo[last_w].handler];
        int tgt = _PyMethodJit_StaticTarget(words, last_w);
        if (tgt >= 0 && (uint32_t)tgt < nwords && word_bb[tgt] >= 0) {
            bb_has_pred[word_bb[tgt]] = 1;
        }
        if (family_falls_through(last_fam) && bb_end[b] < nwords &&
            word_bb[bb_end[b]] >= 0) {
            bb_has_pred[word_bb[bb_end[b]]] = 1;
        }
        if (!bb_start_res[b] && !bb_hot_fb[b] &&
            (untouched_fb || last_fam == IR_FAMILY_Raise ||
             last_fam == IR_FAMILY_Reraise)) {
            bb_cold[b] = 1;
        }
    }
    /* Exception-handler-only blocks with no normal CFG predecessor and no
     * touched feedback during warmup are also cold. */
    for (uint32_t b = 0; b < nbb; b++) {
        if (!bb_start_res[b] && !bb_hot_fb[b] &&
            m->winfo[bb_start[b]].is_exc_handler && !bb_has_pred[b]) {
            bb_cold[b] = 1;
        }
    }

    /* Forward BFS over non-cold blocks from entry, resumes, hot-feedback
     * blocks, and non-cold exception handlers. */
    uint32_t qh = 0, qt = 0;
    for (uint32_t b = 0; b < nbb; b++) {
        if (bb_cold[b]) {
            continue;
        }
        if (b == 0 || bb_start_res[b] || bb_hot_fb[b] ||
            m->winfo[bb_start[b]].is_exc_handler) {
            bb_reach[b] = 1;
            bfs_q[qt++] = b;
        }
    }
    while (qh < qt) {
        uint32_t b = bfs_q[qh++];
        uint32_t last_w = bb_last_w[b];
        int last_fam = _PyIR_HandlerFamily[m->winfo[last_w].handler];
        int tgt = _PyMethodJit_StaticTarget(words, last_w);
        if (tgt >= 0 && (uint32_t)tgt < nwords) {
            int32_t sb = word_bb[tgt];
            if (sb >= 0 && !bb_cold[sb] && !bb_reach[sb]) {
                bb_reach[sb] = 1;
                bfs_q[qt++] = (uint32_t)sb;
            }
        }
        if (family_falls_through(last_fam) && bb_end[b] < nwords) {
            int32_t fb_bb = word_bb[bb_end[b]];
            if (fb_bb >= 0 && !bb_cold[fb_bb] && !bb_reach[fb_bb]) {
                bb_reach[fb_bb] = 1;
                bfs_q[qt++] = (uint32_t)fb_bb;
            }
        }
    }

    for (uint32_t b = 0; b < nbb; b++) {
        if (bb_reach[b]) {
            continue;
        }
        for (uint32_t w = bb_start[b]; w < bb_end[b]; ) {
            word_cold[w] = 1;
            w += (uint32_t)_PyIR_WordLength(words[w]);
        }
    }
}

int
_PyMethodPlan_Build(MJMethod *m)
{
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    m->winfo = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(MJWordInfo));
    if (m->winfo == NULL) {
        return -1;
    }
    for (uint32_t i = 0; i < nwords; i++) {
        m->winfo[i].ebb_head = i;
        m->winfo[i].ebb_next = UINT32_MAX;
        m->winfo[i].entry_block = -1;
        m->winfo[i].miss_block = -1;
        m->winfo[i].interpret_block = -1;
        m->winfo[i].gate_word = UINT32_MAX;
        m->winfo[i].site_idx = UINT32_MAX;
    }
    if (nwords > 0) {
        m->winfo[0].is_leader = 1;
    }
    mark_exception_handlers(m);

    /* Determine whether this function was profiled before compilation under an
     * active warmed-up JIT.  Only then can untouched FB_COLD generic words and
     * unvisited cold basic blocks be safely pruned in favor of interpreter
     * execution + rejoin_bits. */
    m->has_profile = 0;
    if (m->exec != NULL) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        if (interp->ceval.jit_config.jit == _PyJIT_ON &&
            interp->opt_config.specialization_enabled) {
            uint16_t warmup = adaptive_counter_warmup().value_and_backoff;
            for (uint32_t w = 0; w < nwords; ) {
                uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
                if (word_has_touched_fb(m, w, warmup)) {
                    m->has_profile = 1;
                    break;
                }
                w += len;
            }
        }
    }

    /* Pass 1: identify word heads, handlers, and CFG basic-block leaders. */
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        int h = IR_HANDLER(words[w]);
        m->winfo[w].is_head = 1;
        m->winfo[w].handler = (uint16_t)h;
        int tgt = _PyMethodJit_StaticTarget(words, w);
        if (tgt >= 0 && (uint32_t)tgt < nwords) {
            m->winfo[tgt].is_leader = 1;
            if (w + len < nwords) {
                m->winfo[w + len].is_leader = 1;
            }
        }
        int fam = _PyIR_HandlerFamily[h];
        if (((_PyIR_FormatOf(h)->effects & _PyIR_PUSHES_FRAME) != 0 ||
             !family_falls_through(fam)) &&
            w + len < nwords) {
            m->winfo[w + len].is_leader = 1;
        }
        w += len;
    }

    uint8_t word_cold_buf[128];
    uint8_t *word_cold = NULL;
    if (m->has_profile && nwords > 0) {
        if (nwords <= 128) {
            memset(word_cold_buf, 0, nwords);
            word_cold = word_cold_buf;
        }
        else {
            word_cold = _PyJitZone_Alloc(&m->zone, nwords);
        }
        if (word_cold != NULL) {
            plan_mark_cold_blocks(m, word_cold);
        }
    }

    /* Pass 2: decide per-word lowering, gates, miss copies, and OSR sites. */
    uint32_t nlowered = 0;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        int h = m->winfo[w].handler;
        int can = (word_cold != NULL && word_cold[w])
            ? 0 : _PyMethodPlan_CanLowerWord(m, w);
        m->winfo[w].lowered = (uint8_t)can;
        if (can) {
            nlowered++;
            uint8_t gate = (uint8_t)word_can_change_arm(h);
            m->winfo[w].needs_gate = gate;
            m->winfo[w].has_body_gate = gate;
            m->winfo[w].gate_word = w;
            m->winfo[w].miss_generic = (m->tier == MJ_TIER_BASELINE)
                ? 0 : plan_word_miss_generic(m, w);
            if (m->tier != MJ_TIER_BASELINE &&
                _PyMethodPlan_SpecialHandler((uint16_t)h) == MJ_SPECIAL_JUMP_WARM) {
                m->winfo[w].site_idx = m->nsites++;
            }
        }
        else if (w + len < nwords) {
            m->winfo[w + len].is_leader = 1;
        }
        w += len;
    }

    if (nlowered == 0) {
        return -1;
    }

    plan_ebb_groups(m);

    /* Allocate entry blocks ONLY for lowered EBB heads (never for interior
     * merged words, so no pre-allocated block is ever clobbered). */
    for (uint32_t w = 0; w < nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].ebb_head != w) {
            continue;
        }
        int32_t bid = _PyMethodJit_NewBlock(m, (int32_t)w, 0);
        if (bid < 0) {
            return -1;
        }
        m->blocks[bid].has_body_gate = m->winfo[w].has_body_gate;
        m->winfo[w].entry_block = bid;
    }
    return 0;
}

/* Sound forward may-be-written bitmask over local slots [0, const_first) and
 * the discard slot, used by wc_expand_retire_fixed() to skip provably-NULL
 * slots on unobserved thread-frame returns.  Safe because Return.Empty only
 * enters own.RetireFixed when !_PyFrame_IsCold(dying) (no PyFrameObject was
 * ever created, so f_locals/debugger could never have written a local slot). */
int
_PyMethodPlan_EnsureLocalMayWrite(MJMethod *m)
{
    if (m->local_may_write_done != 0) {
        return m->local_may_write_done > 0;
    }
    if (m->tier == MJ_TIER_BASELINE) {
        m->local_may_write_done = -1;
        return 0;
    }
    if (m->exec == NULL || m->exec->const_first == 0 ||
        m->exec->const_first > 64 || m->nwords == 0) {
        m->local_may_write_done = -1;
        return 0;
    }

    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    int nlocals = (int)m->exec->const_first;
    int discard = nlocals + (int)m->exec->nconst;
    uint64_t all_mask = (nlocals == 64) ? ~0ULL : ((1ULL << nlocals) - 1);

    uint64_t *in_mask = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint64_t));
    uint8_t *in_disc = _PyJitZone_Alloc(&m->zone, (size_t)nwords);
    uint64_t *gen_mask = _PyJitZone_Alloc(&m->zone, (size_t)nwords * sizeof(uint64_t));
    uint8_t *gen_disc = _PyJitZone_Alloc(&m->zone, (size_t)nwords);
    uint8_t *reach = _PyJitZone_Alloc(&m->zone, (size_t)nwords);
    if (in_mask == NULL || in_disc == NULL || gen_mask == NULL ||
        gen_disc == NULL || reach == NULL) {
        m->local_may_write_done = -1;
        return 0;
    }

    /* Entry mask: parameters plus any non-plain-local slots (cells/freevars). */
    PyCodeObject *co = m->code;
    uint64_t init_mask = 0;
    if (!(co->co_flags & CO_OPTIMIZED)) {
        init_mask = all_mask;
    }
    else {
        int nparams = co->co_argcount + co->co_kwonlyargcount +
                      ((co->co_flags & CO_VARARGS) ? 1 : 0) +
                      ((co->co_flags & CO_VARKEYWORDS) ? 1 : 0);
        for (int s = 0; s < nlocals; s++) {
            if (s < nparams || s >= co->co_nlocalsplus ||
                _PyLocals_GetKind(co->co_localspluskinds, s) != CO_FAST_LOCAL) {
                init_mask |= (1ULL << s);
            }
        }
    }
    in_mask[0] = init_mask;
    reach[0] = 1;
    for (uint32_t w = 0; w < nwords; w++) {
        if (m->winfo[w].is_exc_handler) {
            in_mask[w] = all_mask;
            in_disc[w] = 1;
            reach[w] = 1;
        }
    }

    /* Per-word written-slot summary from authoritative _PyIRFormat metadata. */
    for (uint32_t u = 0; u < nwords; ) {
        _PyIRWord word = words[u];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        int handler = m->winfo[u].handler;
        const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
        uint16_t fields[4] = {
            (uint16_t)IR_A(word), (uint16_t)IR_B(word),
            (uint16_t)IR_C(word), (uint16_t)IR_D(word),
        };
        uint64_t gm = 0;
        uint8_t gd = 0;
        for (int f = 0; f < 4; f++) {
            uint8_t r = fmt->roles[f];
            if (r == _PyIR_ROLE_DST || r == _PyIR_ROLE_LOCAL_OUT) {
                int s = fields[f];
                if (s < nlocals) {
                    gm |= (1ULL << s);
                }
                else if (s == discard) {
                    gd = 1;
                }
            }
            else if (r == _PyIR_ROLE_GROUP) {
                for (int p = 0; p < (int)fmt->group; p++) {
                    int s = fields[f] + p;
                    if (s < nlocals) {
                        gm |= (1ULL << s);
                    }
                    else if (s == discard) {
                        gd = 1;
                    }
                }
            }
        }
        if (fmt->operands == _PyIR_OPERANDS_SPANS) {
            int nspans = _PyIR_SpanCountFields(fmt);
            for (int k = 0; k < nspans; k++) {
                int first = 0, is_src = 1;
                int cnt = _PyIR_SpanBounds(&words[u], handler, k, &first, &is_src);
                if (!is_src) {
                    for (int j = 0; j < cnt; j++) {
                        int s = _PyIR_SpanElement(&words[u], handler, first + j);
                        if (s < nlocals) {
                            gm |= (1ULL << s);
                        }
                        else if (s == discard) {
                            gd = 1;
                        }
                    }
                }
            }
        }
        int gen_h = _PyJit_GenericOf(handler);
        if ((fmt->effects & _PyIR_PUSHES_FRAME) != 0 ||
            (_PyIR_FormatOf(gen_h)->effects & _PyIR_PUSHES_FRAME) != 0) {
            gd = 1;
        }
        gen_mask[u] = gm;
        gen_disc[u] = gd;
        u += wlen;
    }

    int changed = 1;
    int iter = 0;
    while (changed && iter < 64) {
        changed = 0;
        iter++;
        for (uint32_t u = 0; u < nwords; ) {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(words[u]);
            if (reach[u]) {
                const _PyIRFormat *fmt = _PyIR_FormatOf(m->winfo[u].handler);
                uint64_t om = in_mask[u] | gen_mask[u];
                uint8_t od = in_disc[u] | gen_disc[u];
                if ((fmt->normal & 1) != 0 && u + wlen < nwords) {
                    uint32_t nxt = u + wlen;
                    if (!reach[nxt] || (in_mask[nxt] | om) != in_mask[nxt] ||
                        (in_disc[nxt] | od) != in_disc[nxt]) {
                        reach[nxt] = 1;
                        in_mask[nxt] |= om;
                        in_disc[nxt] |= od;
                        changed = 1;
                    }
                }
                int tgt = _PyMethodJit_StaticTarget(words, u);
                if (tgt >= 0 && (uint32_t)tgt < nwords) {
                    uint32_t tw = (uint32_t)tgt;
                    if (!reach[tw] || (in_mask[tw] | om) != in_mask[tw] ||
                        (in_disc[tw] | od) != in_disc[tw]) {
                        reach[tw] = 1;
                        in_mask[tw] |= om;
                        in_disc[tw] |= od;
                        changed = 1;
                    }
                }
            }
            u += wlen;
        }
    }
    if (changed) {
        m->local_may_write_done = -1;
        return 0;
    }
    /* Conservatively mark unreachable words as all-written. */
    for (uint32_t w = 0; w < nwords; w++) {
        if (!reach[w]) {
            in_mask[w] = all_mask;
            in_disc[w] = 1;
        }
    }
    m->local_may_write = in_mask;
    m->discard_may_write = in_disc;
    m->local_may_write_done = 1;
    return 1;
}

#endif  /* _PY_JIT_SUPPORTED */
