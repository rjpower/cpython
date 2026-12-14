/* Single-owner compilation planner for the direct-lowering flat-CFG SSA
 * method JIT (Python/method_plan.c).
 *
 * Computes one immutable per-word MJWordInfo plan before any IR expansion
 * runs: CFG leaders (using _PyIR_ExceptionNext()), lowerability, the single
 * MJSpecialHandler table, body-gate ownership, miss-fallback eligibility,
 * OSR Jump.Warm site numbering, and straight-line EBB grouping. */

#include "Python.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_function.h"
#include "pycore_ir.h"
#include "pycore_ir_exception.h"
#include "pycore_jit.h"
#include "pycore_lazyimportobject.h"
#include "pycore_lock.h"
#include "jit_method.h"
#include "pycore_pystate.h"
#include "pycore_rop_bind.h"
#include "pycore_rop_metadata.h"
#include "pycore_tuple.h"
#include "pycore_value.h"
#include "jit_ir.h"

#ifdef _PY_JIT_SUPPORTED

#include "jit_template.h"
#include "internal.h"

/* Single authoritative classification via _PyMethodJit_SpecialDescs[]. */
MJSpecialHandler
_PyMethodPlan_SpecialHandler(uint16_t handler)
{
    if (handler == 0) {
        return MJ_SPECIAL_NONE;
    }
    for (int k = 1; k < MJ_SPECIAL_COUNT; k++) {
        const MJSpecialDesc *d = &_PyMethodJit_SpecialDescs[k];
        if (d->handlers[0] == handler || d->handlers[1] == handler) {
            return (MJSpecialHandler)k;
        }
    }
    return MJ_SPECIAL_NONE;
}

int
_PyMethodPlan_NeedsDrainAfter(int op)
{
    return (_PyJit_OpEffectAspects[op] & _PyJIT_EFF_NEEDS_DRAIN_AFTER) != 0;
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

static TplPlanEntry tpl_plan_cache[_PyTRACE_TPL_NTEMPLATES];
static int tpl_plan_ready[_PyTRACE_TPL_NTEMPLATES];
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
    if (tid < 0 || tid >= _PyTRACE_TPL_NTEMPLATES) {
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

/* Return 1 if Call.Bound1(len)'s argument slot is written by an earlier
 * Build.Tuple or Build.List in the same method (a PEA scalar-replacement
 * candidate).  passes/pea.c (owned by sibling 19C) currently rejects virtual
 * tuples/lists whose AsObject ptr is spilled to a TplSlot across a multi-block
 * .rop branch chain (pea.c:1983 dead_spill_tpls on MJ_TERM_BRANCH and
 * pea.c:2914 unowned TPL aliases at own.RetireFixed), so keep those sites on
 * the single-block intrinsic until pea.c handles TPL_OBJ aliases across
 * branches. */
static int
len_arg_is_local_pea_container(const MJMethod *m, uint32_t w)
{
    const _PyIRWord *wp = &m->words[w];
    int has_self = _PyIR_CallHasSelf(wp[0]);
    if ((int)IR_C(wp[0]) != has_self + 1) {
        return 0;
    }
    int a0_slot = _PyIR_CallOperand(wp, has_self);
    for (uint32_t u = 0; u < w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            break;
        }
        int uh = (int)IR_HANDLER(m->words[u]);
        if ((uh == ROP_HANDLER_Build_Tuple || uh == ROP_HANDLER_Build_List) &&
            (int)IR_A(m->words[u]) == a0_slot) {
            return 1;
        }
        u += ulen;
    }
    return 0;
}

/* Resolve the _PyTraceTpl for word w: returns a bound .rop template from
 * _PyTrace_BoundTemplates[] (Call.Bound1.*, Call.Bound2[_TT].*,
 * Call.BoundMethod2.*) when the site's feedback pins a matching binding,
 * else the handler's base arm template. */
const _PyTraceTpl *
_PyMethodJit_TemplateForWord(const MJMethod *m, uint32_t w, int handler)
{
    const _PyTraceTpl *t = template_of(handler);
    if (t == NULL || m == NULL || m->words == NULL ||
        (handler != ROP_HANDLER_Call_Bound1 &&
         handler != ROP_HANDLER_Call_Bound2 &&
         handler != ROP_HANDLER_Call_Bound2_TT &&
         handler != ROP_HANDLER_Call_BoundMethod2) ||
        (int)IR_HANDLER(m->words[w]) != handler) {
        return t;
    }
    uint32_t fb_idx = IR_D(m->words[w]);
    if (fb_idx == IR_FB_SHARED) {
        return t;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return t;
    }
    const _PyFbCall *fb = (const _PyFbCall *)fh;
    if (fb->bound.binding == NULL || fb->bound.def == NULL) {
        return t;
    }
    /* Keep isinstance on its base arm template so special_intrinsics.c lowers
     * it with zero C calls (constant/dynamic types branchlessly; matches
     * trace/reduce.c until Wave 3 migrates isinstance to .rop).  Also keep
     * len(local_tuple/list) PEA candidates on the single-block intrinsic until
     * pea.c supports TPL_OBJ aliases across Call.Bound1.len's .rop branches. */
    const char *bname = fb->bound.binding->name;
    if (bname != NULL &&
        (strcmp(bname, "isinstance") == 0 ||
         (strcmp(bname, "len") == 0 && len_arg_is_local_pea_container(m, w)))) {
        return t;
    }
    for (int i = 0; i < _PyTRACE_TPL_NBOUND; i++) {
        if (_PyTrace_BoundTemplates[i].handler == handler &&
            _PyTrace_BoundTemplates[i].binding == fb->bound.binding->id) {
            const _PyTraceTpl *v = &_PyTrace_Templates[_PyTrace_BoundTemplates[i].slot];
            if (v->traceable && v->nblocks <= MJ_MAX_TPL_BLOCKS &&
                v->nvalues <= _PyTRACE_TPL_MAX_VALUES) {
                return v;
            }
            break;
        }
    }
    return t;
}

int
_PyMethodPlan_CanLowerTemplate(const MJMethod *m, uint32_t w, int handler)
{
    const _PyTraceTpl *t = _PyMethodJit_TemplateForWord(m, w, handler);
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
 * or via a hand-lowered special generic fallback in _PyMethodJit_SpecialDescs). */
static int
can_lower_generic_handler(const MJMethod *m, uint32_t w, int generic)
{
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    if (wlen == 0 || w + wlen > m->nwords) {
        return 0;
    }
    MJSpecialHandler sp = _PyMethodPlan_SpecialHandler((uint16_t)generic);
    const MJSpecialDesc *d = &_PyMethodJit_SpecialDescs[sp];
    if (d->is_generic_fb) {
        if (d->generic_min_wlen > 0) {
            return wlen >= d->generic_min_wlen;
        }
        uint32_t count = IR_A(m->words[w]);
        return count <= _PY_ROP_PARK;
    }
    if (generic == ROP_HANDLER_ForIter_Generic) {
        int tgt = _PyMethodJit_StaticTarget(m->words, w);
        return wlen == 1 && w + 1 < m->nwords &&
               tgt >= 0 && (uint32_t)tgt < m->nwords;
    }
    return _PyMethodPlan_CanLowerTemplate(m, w, generic);
}

int
_PyMethodPlan_CanLowerWord(const MJMethod *m, uint32_t w)
{
    uint16_t handler = (uint16_t)IR_HANDLER(m->words[w]);
    MJSpecialHandler sp = _PyMethodPlan_SpecialHandler(handler);
    switch ((MJSpecialCheckKind)_PyMethodJit_SpecialDescs[sp].check_kind) {
        case MJ_SPCHK_STATIC_TGT: {
            int tgt = _PyMethodJit_StaticTarget(m->words, w);
            return tgt >= 0 && (uint32_t)tgt < m->nwords;
        }
        case MJ_SPCHK_START_FRAME: {
            int tgt = _PyMethodJit_StaticTarget(m->words, w);
            return tgt >= 0 && (uint32_t)tgt < m->nwords && w + 1 < m->nwords;
        }
        case MJ_SPCHK_NEXT_WORD:
            return w + 1 < m->nwords;
        case MJ_SPCHK_WORD_BOUNDS: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            return wlen > 0 && w + wlen <= m->nwords;
        }
        case MJ_SPCHK_SINGLE_WORD_NEXT: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            return wlen == 1 && w + 1 < m->nwords;
        }
        case MJ_SPCHK_UNPACK_COUNT: {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
            uint32_t count = IR_A(m->words[w]);
            return wlen > 0 && w + wlen <= m->nwords && count <= _PY_ROP_PARK;
        }
        case MJ_SPCHK_GENERIC_FALLBACK:
            if (!can_lower_generic_handler(m, w, handler)) {
                return 0;
            }
            return !word_is_untouched_cold_generic(m, w, handler);
        case MJ_SPCHK_NONE:
            if (handler == ROP_HANDLER_ForIter_Generic) {
                if (!can_lower_generic_handler(m, w, handler)) {
                    return 0;
                }
                if (m->has_profile &&
                    word_fb_status(m, w, adaptive_counter_warmup().value_and_backoff) == 1) {
                    return 0;
                }
                return 1;
            }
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

static int
plan_resolve_try_exc_global(MJMethod *m, uint32_t name_idx,
                            PyTypeObject **out_exc_tp, uint8_t *out_is_builtin)
{
    if (m->code->co_names == NULL || !PyTuple_Check(m->code->co_names) ||
        name_idx >= (uint32_t)PyTuple_GET_SIZE(m->code->co_names)) {
        return 0;
    }
    PyObject *name = _PyTrace_NameAt(m->code, name_idx);
    if (name == NULL || !PyUnicode_CheckExact(name)) {
        return 0;
    }
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
    if (hash == -1) {
        return 0;
    }
    PyValue val = PyValue_NULL;
    PyValueBorrow key_v = PyValue_FromObjectBorrow(name);
    int rc = _PyDict_GetValue_KnownHash(
        (PyDictObject *)m->compile_globals, key_v, hash, &val);
    if (rc < 0) {
        PyErr_Clear();
        return 0;
    }
    uint8_t is_builtin = 0;
    if (rc == 0) {
        if (m->compile_builtins == NULL || !PyDict_CheckExact(m->compile_builtins)) {
            return 0;
        }
        rc = _PyDict_GetValue_KnownHash(
            (PyDictObject *)m->compile_builtins, key_v, hash, &val);
        if (rc <= 0) {
            if (rc < 0) {
                PyErr_Clear();
            }
            return 0;
        }
        is_builtin = 1;
    }
    PyObject *vo = PyValue_IsObject(val) ? PyValue_AsKnownObjectBorrow(val) : NULL;
    int matched = (vo != NULL && !PyLazyImport_CheckExact(vo) &&
                   (vo == PyExc_KeyError ||
                    vo == PyExc_AttributeError ||
                    vo == PyExc_IndexError));
    PyTypeObject *exc_tp = matched ? (PyTypeObject *)vo : NULL;
    PyValue_CLOSE(val);
    if (!matched) {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (m->globals_cell == NULL) {
        m->globals_cell = _PyMethodJit_AcquireDictCell(interp, m->compile_globals);
        if (m->globals_cell == NULL) {
            return 0;
        }
    }
    if (_PyMethodJit_DictCellAddKey(m->globals_cell, hash) < 0) {
        return 0;
    }
    if (is_builtin) {
        if (m->builtins_cell == NULL) {
            m->builtins_cell = _PyMethodJit_AcquireDictCell(
                interp, m->compile_builtins);
            if (m->builtins_cell == NULL) {
                return 0;
            }
        }
        if (_PyMethodJit_DictCellAddKey(m->builtins_cell, hash) < 0) {
            return 0;
        }
    }
    *out_exc_tp = exc_tp;
    *out_is_builtin = is_builtin;
    return 1;
}

/* Verify a BranchTruth word specifically tests BRANCH_IF_FALSE (not
 * BRANCH_IF_TRUE, Keep*, or Observed). */
static int
is_branch_if_false_handler(uint16_t h, _PyIRWord word)
{
    if (IR_C(word) != ROP_BRANCHMODE_BRANCH_IF_FALSE) {
        return 0;
    }
    switch (h) {
        case ROP_HANDLER_BranchTruth_Generic:
        case ROP_HANDLER_BranchTruth_Bool_BRANCH_IF_FALSE_T:
        case ROP_HANDLER_BranchTruth_Bool_BRANCH_IF_FALSE:
        case ROP_HANDLER_BranchTruth_Int_BRANCH_IF_FALSE_L:
        case ROP_HANDLER_BranchTruth_Int_BRANCH_IF_FALSE:
        case ROP_HANDLER_BranchTruth_Float_BRANCH_IF_FALSE:
        case ROP_HANDLER_BranchTruth_List_BRANCH_IF_FALSE:
        case ROP_HANDLER_BranchTruth_None_BRANCH_IF_FALSE:
        case ROP_HANDLER_BranchTruth_Str_BRANCH_IF_FALSE:
        case ROP_HANDLER_BranchTruth_Plain_BRANCH_IF_FALSE:
        case ROP_HANDLER_BranchTruth_Slot_BRANCH_IF_FALSE:
            return 1;
        default:
            return 0;
    }
}

/* Recognize pure single-class try/except handlers (KeyError / AttributeError /
 * IndexError) with no `as e` binding and no calls/closing mutations before
 * ExceptLeave.Restore, enabling direct exception elision in Tier-2 JIT-M. */
static void
plan_try_handlers(MJMethod *m, uint8_t *word_cold)
{
    if (m->tier == MJ_TIER_BASELINE || m->code == NULL ||
        m->code->_co_ir == NULL || m->exec == NULL ||
        m->compile_globals == NULL || !PyDict_CheckExact(m->compile_globals))
    {
        return;
    }
    const _PyIRWord *words = m->words;
    uint32_t nwords = m->nwords;
    int min_clear = (int)(m->exec->const_first + m->exec->nconst) + 1;
    int nslots = _PyFrame_NumSlotsForCodeObject(m->code);

    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(m->code);
    const unsigned char *scan = semantic.exceptions;
    const unsigned char *end = scan + semantic.exceptions_size;
    enum { TRY_HANDLER_CAP = 32 };
    MJTryHandlerInfo found[TRY_HANDLER_CAP];
    uint16_t nfound = 0;

    while (scan < end && nfound < TRY_HANDLER_CAP) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&scan, end, &entry) < 0) {
            break;
        }
        if (entry.recipe != 0 || entry.lasti != 0 ||
            entry.start < 0 || entry.end <= entry.start ||
            (uint32_t)entry.end > nwords || entry.target < 0 ||
            (uint32_t)entry.target >= nwords)
        {
            continue;
        }
        int first = entry.slot;
        if (first < min_clear || first > nslots || nslots - first > 16) {
            continue;
        }

        uint32_t w0 = (uint32_t)entry.target;
        if (!m->winfo[w0].is_head ||
            m->winfo[w0].handler != ROP_HANDLER_ExceptEnter_Install) {
            continue;
        }
        uint32_t prev_slot = IR_A(words[w0]);
        uint32_t held_slot = IR_B(words[w0]);

        uint32_t w1 = w0 + (uint32_t)_PyIR_WordLength(words[w0]);
        if (w1 >= nwords || !m->winfo[w1].is_head ||
            _PyIR_HandlerFamily[m->winfo[w1].handler] != IR_FAMILY_GlobalRead) {
            continue;
        }
        uint32_t pat_slot = IR_A(words[w1]);
        uint32_t name_idx = IR_B(words[w1]);

        uint32_t w2 = w1 + (uint32_t)_PyIR_WordLength(words[w1]);
        if (w2 >= nwords || !m->winfo[w2].is_head ||
            m->winfo[w2].handler != ROP_HANDLER_ExceptMatch_Match ||
            IR_B(words[w2]) != held_slot || IR_C(words[w2]) != pat_slot)
        {
            continue;
        }
        uint32_t m_slot = IR_A(words[w2]);

        uint32_t w3 = w2 + (uint32_t)_PyIR_WordLength(words[w2]);
        if (w3 >= nwords || !m->winfo[w3].is_head ||
            !is_branch_if_false_handler(m->winfo[w3].handler, words[w3]) ||
            IR_A(words[w3]) != m_slot)
        {
            continue;
        }

        uint32_t w4 = w3 + (uint32_t)_PyIR_WordLength(words[w3]);
        if (w4 >= nwords || !m->winfo[w4].is_head ||
            m->winfo[w4].handler != ROP_HANDLER_Retire_Close ||
            IR_A(words[w4]) != 1 || IR_B(words[w4]) != held_slot)
        {
            continue;
        }

        uint32_t w5 = w4 + (uint32_t)_PyIR_WordLength(words[w4]);
        if (w5 >= nwords || !m->winfo[w5].is_head) {
            continue;
        }
        int16_t copy_dst = -1, copy_src = -1;
        uint32_t leave_w = w5;
        if (m->winfo[w5].handler == ROP_HANDLER_LocalRead_Bound) {
            uint32_t dst = IR_A(words[w5]);
            uint32_t src = IR_B(words[w5]);
            if ((int)dst < first || (int)dst >= nslots || (int)src >= first) {
                continue;
            }
            copy_dst = (int16_t)dst;
            copy_src = (int16_t)src;
            leave_w = w5 + (uint32_t)_PyIR_WordLength(words[w5]);
            if (leave_w >= nwords || !m->winfo[leave_w].is_head) {
                continue;
            }
        }
        if (m->winfo[leave_w].handler != ROP_HANDLER_ExceptLeave_Restore ||
            IR_A(words[leave_w]) != prev_slot)
        {
            continue;
        }
        uint32_t target_w = leave_w + (uint32_t)_PyIR_WordLength(words[leave_w]);
        if (target_w >= nwords || !m->winfo[target_w].is_head ||
            (target_w >= (uint32_t)entry.start && target_w < (uint32_t)entry.end))
        {
            continue;
        }

        PyTypeObject *exc_tp = NULL;
        uint8_t is_builtin = 0;
        if (!plan_resolve_try_exc_global(m, name_idx, &exc_tp, &is_builtin)) {
            continue;
        }

        m->winfo[target_w].is_leader = 1;
        if (word_cold != NULL) {
            for (uint32_t u = target_w; u < nwords; ) {
                if (u != target_w && m->winfo[u].is_leader) {
                    break;
                }
                word_cold[u] = 0;
                u += (uint32_t)_PyIR_WordLength(words[u]);
            }
        }
        found[nfound++] = (MJTryHandlerInfo){
            .try_start = (uint32_t)entry.start,
            .try_end = (uint32_t)entry.end,
            .target_w = target_w,
            .first_clear = (int16_t)first,
            .copy_dst = copy_dst,
            .copy_src = copy_src,
            .is_builtin = is_builtin,
            .exc_type = exc_tp,
        };
    }

    if (nfound > 0) {
        MJTryHandlerInfo *arr = _PyJitZone_Alloc(
            &m->zone, (size_t)nfound * sizeof(MJTryHandlerInfo));
        if (arr != NULL) {
            memcpy(arr, found, (size_t)nfound * sizeof(MJTryHandlerInfo));
            m->try_handlers = arr;
            m->ntry_handlers = nfound;
        }
    }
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
    if (m->winfo[next_w].buf_set2d_w != UINT32_MAX ||
        m->winfo[next_w].buf_set2d_consumed ||
        m->winfo[next_w].buf_in_lease_win ||
        m->winfo[cur_w].buf_set2d_w != UINT32_MAX ||
        m->winfo[cur_w].buf_set2d_consumed ||
        m->winfo[cur_w].buf_in_lease_win) {
        return 0;
    }
    if (m->can_fast_tuple2 &&
        (m->winfo[next_w].tuple2_ret_w != UINT32_MAX ||
         m->winfo[next_w].is_tuple2_const_ret ||
         m->winfo[next_w].is_tuple2_unpack_ret)) {
        return 0;
    }
    uint16_t nh = m->winfo[next_w].handler;
    if (m->can_leaf_entry && nh == ROP_HANDLER_Return_Empty) {
        return 0;
    }
    if (_PyMethodPlan_SpecialHandler(nh) != MJ_SPECIAL_NONE ||
        nh == ROP_HANDLER_ForIter_Generic) {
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
        if (m->winfo[w].buf_set2d_w != UINT32_MAX ||
            m->winfo[w].buf_set2d_consumed ||
            m->winfo[w].buf_in_lease_win) {
            continue;
        }
        if (m->can_fast_tuple2 &&
            (m->winfo[w].tuple2_ret_w != UINT32_MAX ||
             m->winfo[w].is_tuple2_const_ret ||
             m->winfo[w].is_tuple2_unpack_ret)) {
            continue;
        }
        if (_PyMethodPlan_SpecialHandler(h) != MJ_SPECIAL_NONE) {
            continue;
        }
        if (m->tier != MJ_TIER_BASELINE && _PyMethodInline_IsCandidateHandler(h)) {
            continue;
        }
        if (!tpl_can_fallthrough_ebb(_PyMethodJit_TemplateForWord(m, w, h))) {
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
            if (!tpl_can_fallthrough_ebb(
                    _PyMethodJit_TemplateForWord(m, cur_w, m->winfo[cur_w].handler))) {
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

static inline int
is_tuple2_tail_call_handler(int h)
{
    return h == ROP_HANDLER_Call_Exact ||
           h == ROP_HANDLER_Call_BoundExact ||
           h == ROP_HANDLER_Call_PyGeneral ||
           h == ROP_HANDLER_Call_BoundGeneral ||
           h == ROP_HANDLER_CallKw_Plan ||
           h == ROP_HANDLER_CallKw_BoundMethod;
}

/* Plan fast native call/ret ABI (fast_entry) and 2-register tuple-return
 * unpacking (fast_entry_tuple2) eligibility before EBB grouping. */
static void
plan_fast_entry(MJMethod *m)
{
    m->can_fast_entry = 0;
    m->can_fast_tuple2 = 0;
    if (m->tier != MJ_TIER_OPT || m->exec == NULL || m->code == NULL ||
        m->nwords < 2 || m->nwords > MJ_FAST_ENTRY_MAX_WORDS) {
        return;
    }
    unsigned int flags = (unsigned int)m->code->co_flags;
    if (!(flags & CO_OPTIMIZED) ||
        (flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                  CO_ITERABLE_COROUTINE | CO_VARARGS | CO_VARKEYWORDS))) {
        return;
    }
    if (!m->winfo[0].is_head || !m->winfo[0].lowered ||
        m->winfo[0].handler != ROP_HANDLER_Start_Frame) {
        return;
    }

    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    uint32_t nlowered_ret = 0;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        if (m->winfo[w].is_head) {
            int h = m->winfo[w].handler;
            int fam = _PyIR_HandlerFamily[h];
            if (fam == IR_FAMILY_Yield || fam == IR_FAMILY_YieldFrom) {
                return;
            }
            if (fam == IR_FAMILY_Return && m->winfo[w].lowered) {
                if (h != ROP_HANDLER_Return_Empty) {
                    return;
                }
                nlowered_ret++;
            }
        }
        w += len;
    }
    if (nlowered_ret == 0) {
        return;
    }
    m->can_fast_entry = 1;

    /* Check whether this function produces or forwards 2-tuples:
     *   Case 1: Build.Tuple(2) immediately followed by Return.Empty
     *   Case 2: Return.Empty of a constant exact 2-tuple
     *   Case 3: Call.Exact/BoundExact (to a tuple2 callee) followed by Return.Empty
     *   Case 4: any other Return.Empty (dynamic exact-2-tuple unpack on fast_mode==2)
     * Enable fast_entry_tuple2 when at least one Case 1 or Case 3 exists. */
    int nfixed = _PyCode_IRFixed(m->code);
    uint32_t ncase1 = 0;
    uint32_t ncase3 = 0;
    uint32_t prev_head = UINT32_MAX;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        if (m->winfo[w].is_head) {
            int h = m->winfo[w].handler;
            if (h == ROP_HANDLER_Return_Empty && m->winfo[w].lowered) {
                uint32_t ret_slot = IR_A(words[w]);
                int matched = 0;
                /* Case 1: immediately preceded by lowered Build.Tuple(2) */
                if (prev_head != UINT32_MAX &&
                    m->winfo[prev_head].lowered &&
                    m->winfo[prev_head].handler == ROP_HANDLER_Build_Tuple &&
                    !m->winfo[w].is_leader && !m->winfo[w].is_exc_handler &&
                    _PyIR_FormatOf(ROP_HANDLER_Build_Tuple)->roles[0] == _PyIR_ROLE_DST) {
                    uint32_t plen = (uint32_t)_PyIR_WordLength(words[prev_head]);
                    int first = 0, is_src = 0;
                    int cnt = _PyIR_SpanBounds(&words[prev_head],
                                               ROP_HANDLER_Build_Tuple,
                                               0, &first, &is_src);
                    uint32_t dst_slot = IR_A(words[prev_head]);
                    if (prev_head + plen == w && cnt == 2 && is_src &&
                        dst_slot == ret_slot && (int)dst_slot >= nfixed &&
                        (words[w] & IR_F_LOCAL_A) == 0) {
                        int src0 = _PyIR_SpanElement(&words[prev_head],
                                                     ROP_HANDLER_Build_Tuple,
                                                     first + 0);
                        int src1 = _PyIR_SpanElement(&words[prev_head],
                                                     ROP_HANDLER_Build_Tuple,
                                                     first + 1);
                        if (src0 != src1 || src0 < nfixed) {
                            m->winfo[prev_head].tuple2_ret_w = w;
                            ncase1++;
                            matched = 1;
                        }
                    }
                }
                /* Case 2: constant slot holding an exact 2-tuple */
                if (!matched && m->exec->const_image != NULL &&
                    ret_slot >= m->exec->const_first &&
                    ret_slot < (uint32_t)(m->exec->const_first + m->exec->nconst)) {
                    PyValueBorrow cv = m->exec->const_image[ret_slot - m->exec->const_first];
                    if (PyValue_IsObject(cv)) {
                        PyObject *obj = PyValue_AsObject(cv);
                        if (PyTuple_CheckExact(obj) && PyTuple_GET_SIZE(obj) == 2) {
                            m->winfo[w].is_tuple2_const_ret = 1;
                            matched = 1;
                        }
                    }
                }
                /* Case 3: tail-delegating Python call to a tuple2 callee */
                if (!matched && prev_head != UINT32_MAX &&
                    m->winfo[prev_head].lowered &&
                    is_tuple2_tail_call_handler(m->winfo[prev_head].handler) &&
                    !m->winfo[w].is_leader && !m->winfo[w].is_exc_handler) {
                    uint32_t plen = (uint32_t)_PyIR_WordLength(words[prev_head]);
                    if (prev_head + plen == w &&
                        IR_A(words[prev_head]) == ret_slot &&
                        (int)ret_slot >= nfixed &&
                        (words[w] & IR_F_LOCAL_A) == 0) {
                        const _PyCodeExec *ce =
                            _PyMethodPlan_ResolveCallExec(words, prev_head);
                        if (ce != NULL && ce != m->exec &&
                            _PyMethodPlan_CodeMayFastTuple2(ce)) {
                            m->winfo[prev_head].tuple2_call_ret_w = w;
                            ncase3++;
                        }
                    }
                    /* Also attach UNPACK fallback on Return.Empty for non-tuple2 callee */
                    m->winfo[w].is_tuple2_unpack_ret = 1;
                    matched = 1;
                }
                /* Case 4: any other Return.Empty (unpacks exact 2-tuple dynamically) */
                if (!matched) {
                    m->winfo[w].is_tuple2_unpack_ret = 1;
                }
            }
            prev_head = w;
        }
        w += len;
    }
    if (ncase1 >= 1 || ncase3 >= 1) {
        m->can_fast_tuple2 = 1;
        /* Share any Return.Empty body gate onto its paired Build.Tuple(2) head
         * so diverting Return.Empty (e.g. sys.monitoring PY_RETURN) intercepts
         * fast_entry_tuple2 before it skips Build.Tuple(2). */
        for (uint32_t w = 0; w < nwords; w++) {
            uint32_t rw = m->winfo[w].tuple2_ret_w;
            if (rw != UINT32_MAX && m->winfo[rw].needs_gate) {
                m->winfo[w].needs_gate = 1;
                m->winfo[w].has_body_gate = 1;
                m->winfo[w].gate_word = w;
                m->winfo[rw].has_body_gate = 0;
                m->winfo[rw].gate_word = w;
            }
        }
    }
    else {
        for (uint32_t w = 0; w < nwords; w++) {
            m->winfo[w].tuple2_ret_w = UINT32_MAX;
            m->winfo[w].tuple2_call_ret_w = UINT32_MAX;
            m->winfo[w].is_tuple2_const_ret = 0;
            m->winfo[w].is_tuple2_unpack_ret = 0;
        }
    }
}

/* Plan speculative frameless register-arg leaf_entry eligibility before EBB
 * grouping so Return.Empty stays a standalone block for clean leaf lowering. */
static void
plan_leaf_entry(MJMethod *m)
{
    m->can_leaf_entry = 0;
    m->has_leaf_entry = 0;
    m->leaf_is_recursive = 0;
    m->leaf_calls_other = 0;
    m->leaf_uses_funcobj = 0;
    m->leaf_argc = 0;
    m->leaf_nslots = 0;
#if !defined(Py_GIL_DISABLED) && !defined(__EMSCRIPTEN__)
    if (!m->can_fast_entry || m->tier != MJ_TIER_OPT ||
        m->exec == NULL || m->code == NULL) {
        return;
    }
    PyCodeObject *co = m->code;
    if (co->co_argcount < 0 || co->co_argcount > MJ_LEAF_MAX_ARGS ||
        co->co_kwonlyargcount != 0 || co->co_nfreevars != 0 ||
        co->co_ncellvars != 0) {
        return;
    }
    if (m->nwords <= 2 || m->nwords > MJ_LEAF_MAX_WORDS ||
        m->exec->const_first > MJ_LEAF_MAX_LOCALS) {
        return;
    }
    uint32_t nslots = _PyCode_IR(co)->nslots;
    if (nslots == 0 || nslots > MJ_LEAF_MAX_SLOTS) {
        return;
    }
    if (!m->winfo[0].is_head || !m->winfo[0].lowered ||
        m->winfo[0].handler != ROP_HANDLER_Start_Frame ||
        !m->winfo[1].is_head ||
        m->winfo[1].handler != ROP_HANDLER_Resume_Poll ||
        _PyIR_StaticTarget(m->words, 0) != 2 ||
        !m->winfo[2].is_head || !m->winfo[2].lowered) {
        return;
    }
    m->can_leaf_entry = 1;
    m->leaf_argc = (uint8_t)co->co_argcount;
    m->leaf_nslots = (uint8_t)nslots;
#else
    (void)m;
#endif
}

/* Helper: return the observed receiver PyTypeObject* if SetItem.Generic at
 * `set_w` has live feedback for an eligible C Buffer Protocol type with a
 * 2-tuple key (including PyMemoryView_Type for direct fused inline lowering
 * and external exporters like numpy.ndarray for fused / leased lowering). */
static PyTypeObject *
plan_external_buf_set2d_type(const MJMethod *m, uint32_t set_w)
{
    uint32_t fb_idx = IR_D(m->words[set_w]);
    if (fb_idx == IR_FB_SHARED) {
        return NULL;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(m->words, fb_idx);
    if (fh == NULL || fh->kind != FB_BINARY) {
        return NULL;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return NULL;
    }
    PyTypeObject *rtp = _PyType_LookupByVersion(fb->rhs_version);
    if (rtp != &PyTuple_Type) {
        return NULL;
    }
    PyTypeObject *ltp = _PyType_LookupByVersion(fb->lhs_version);
    if (ltp == NULL || ltp->tp_version_tag != fb->lhs_version ||
        ltp == &PyByteArray_Type ||
        !_PyType_IsNativeBufferStoreEligible(ltp))
    {
        return NULL;
    }
    return ltp;
}

static int
word_writes_slot(const _PyIRWord *words, uint32_t w, uint16_t handler, int target_slot)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    _PyIRWord word = words[w];
    uint16_t fields[4] = {
        (uint16_t)IR_A(word), (uint16_t)IR_B(word),
        (uint16_t)IR_C(word), (uint16_t)IR_D(word),
    };
    for (int f = 0; f < 4; f++) {
        uint8_t r = fmt->roles[f];
        if ((r == _PyIR_ROLE_DST || r == _PyIR_ROLE_LOCAL_OUT) &&
            (int)fields[f] == target_slot) {
            return 1;
        }
        if (r == _PyIR_ROLE_GROUP) {
            int first = 0, is_src = 0;
            int cnt = _PyIR_SpanBounds(&words[w], handler, f, &first, &is_src);
            if (!is_src) {
                for (int i = 0; i < cnt; i++) {
                    if (_PyIR_SpanElement(&words[w], handler, first + i) == target_slot) {
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

static int
is_pure_buf_lease_intervening_word(const MJMethod *m, uint32_t w, int obj_slot)
{
    if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
        m->winfo[w].is_leader || m->winfo[w].is_exc_handler ||
        m->winfo[w].miss_generic != 0)
    {
        return 0;
    }
    uint16_t h = m->winfo[w].handler;
    if (_PyMethodPlan_SpecialHandler(h) != MJ_SPECIAL_NONE) {
        return 0;
    }
    if (word_writes_slot(m->words, w, h, obj_slot)) {
        return 0;
    }
    int d = _PyIR_DeclaredArm(h);
    switch (d) {
        case ROP_HANDLER_Const_Pool:
        case ROP_HANDLER_Const_Small:
        case ROP_HANDLER_Const_Common:
        case ROP_HANDLER_LocalRead_Bound:
        case ROP_HANDLER_LocalRead_Checked:
        case ROP_HANDLER_LocalWrite_Store:
        case ROP_HANDLER_LocalWrite_Restore:
        case ROP_HANDLER_Move_Transfer:
        case ROP_HANDLER_Move_Copy:
        case ROP_HANDLER_Add_Int:
        case ROP_HANDLER_Add_Float:
        case ROP_HANDLER_Binary_Int_NB_INPLACE_ADD:
        case ROP_HANDLER_Binary_Int_NB_SUBTRACT:
        case ROP_HANDLER_Binary_Int_NB_INPLACE_SUBTRACT:
        case ROP_HANDLER_Binary_Int_NB_MULTIPLY:
        case ROP_HANDLER_Binary_Int_NB_INPLACE_MULTIPLY:
        case ROP_HANDLER_Binary_Int_NB_FLOOR_DIVIDE:
        case ROP_HANDLER_Binary_Int_NB_REMAINDER:
        case ROP_HANDLER_Binary_Int_NB_AND:
        case ROP_HANDLER_Binary_Int_NB_OR:
        case ROP_HANDLER_Binary_Int_NB_XOR:
        case ROP_HANDLER_Binary_Int_NB_RSHIFT:
        case ROP_HANDLER_Binary_Float_NB_INPLACE_ADD:
        case ROP_HANDLER_Binary_Float_NB_SUBTRACT:
        case ROP_HANDLER_Binary_Float_NB_INPLACE_SUBTRACT:
        case ROP_HANDLER_Binary_Float_NB_MULTIPLY:
        case ROP_HANDLER_Binary_Float_NB_INPLACE_MULTIPLY:
        case ROP_HANDLER_Binary_Float_NB_TRUE_DIVIDE:
        case ROP_HANDLER_GetItem_ListIndex:
        case ROP_HANDLER_GetItem_TupleIndex:
        case ROP_HANDLER_GetAttr_Instance:
        case ROP_HANDLER_GetAttr_Shape:
        case ROP_HANDLER_GetAttr_ValueSlot:
        case ROP_HANDLER_GetAttr_Hint:
            return 1;
        default:
            return 0;
    }
}

/* Plan fused Build.Tuple(2) + SetItem.Generic pairs and pure multi-store
 * Py_buffer lease windows for external C Buffer Protocol objects. */
static void
plan_buffer_set2d(MJMethod *m)
{
    if (m->tier != MJ_TIER_OPT || m->code == NULL) {
        return;
    }
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    int nfixed = _PyCode_IRFixed(m->code);

    /* Pass 1: identify fused Build.Tuple(2) + SetItem.Generic pairs. */
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].handler == ROP_HANDLER_Build_Tuple &&
            m->winfo[w].tuple2_ret_w == UINT32_MAX &&
            w + len < nwords)
        {
            uint32_t sw = w + len;
            if (m->winfo[sw].is_head && m->winfo[sw].lowered &&
                !m->winfo[sw].is_leader && !m->winfo[sw].is_exc_handler &&
                m->winfo[sw].handler == ROP_HANDLER_SetItem_Generic &&
                plan_external_buf_set2d_type(m, sw) != NULL)
            {
                int first = 0, is_src = 0;
                int cnt = _PyIR_SpanBounds(&words[w], ROP_HANDLER_Build_Tuple,
                                           0, &first, &is_src);
                int dst_slot = (int)IR_A(words[w]);
                _PyIRWord sword = words[sw];
                int obj_slot = (int)IR_A(sword);
                int key_slot = (int)IR_B(sword);
                int val_slot = (int)IR_C(sword);
                if (cnt == 2 && is_src &&
                    dst_slot == key_slot && dst_slot >= nfixed &&
                    (sword & IR_F_LOCAL_B) == 0 &&
                    dst_slot != obj_slot && dst_slot != val_slot)
                {
                    int src0 = _PyIR_SpanElement(&words[w], ROP_HANDLER_Build_Tuple,
                                                 first + 0);
                    int src1 = _PyIR_SpanElement(&words[w], ROP_HANDLER_Build_Tuple,
                                                 first + 1);
                    int no_alias =
                        (src0 != src1 || src0 < nfixed) &&
                        (src0 != obj_slot || src0 < nfixed) &&
                        (src1 != obj_slot || src1 < nfixed) &&
                        (src0 != val_slot || src0 < nfixed) &&
                        (src1 != val_slot || src1 < nfixed) &&
                        (obj_slot != val_slot || (sword & IR_F_LOCAL_A) != 0);
                    if (no_alias) {
                        m->winfo[w].buf_set2d_w = sw;
                        m->winfo[sw].buf_set2d_consumed = 1;
                        m->winfo[sw].ebb_head = w;
                        if (m->winfo[sw].needs_gate) {
                            m->winfo[w].has_body_gate = 1;
                            m->winfo[sw].gate_word = w;
                        }
                    }
                }
            }
        }
        w += len;
    }

#ifndef Py_GIL_DISABLED
    /* Pass 2: group >= 2 fused 2D stores to the same local obj_slot & type
     * separated only by pure non-Python words into a single Py_buffer lease
     * window (acquires Py_buffer once, lowers all stores inline, releases once
     * on fallthrough and on every cold exit edge). */
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        if (m->winfo[w].buf_set2d_w == UINT32_MAX ||
            m->winfo[w].buf_in_lease_win)
        {
            w += len;
            continue;
        }
        uint32_t sw0 = m->winfo[w].buf_set2d_w;
        _PyIRWord sword0 = words[sw0];
        if ((sword0 & IR_F_LOCAL_A) == 0) {
            w += len;
            continue;
        }
        int obj_slot = (int)IR_A(sword0);
        PyTypeObject *ltp = plan_external_buf_set2d_type(m, sw0);
        if (ltp == NULL || ltp == &PyMemoryView_Type) {
            w += len;
            continue;
        }
        uint32_t last_sw = sw0;
        int nstores = 1;
        uint32_t cur = sw0 + (uint32_t)_PyIR_WordLength(words[sw0]);
        int ninter = 0;
        while (cur < nwords && ninter < 96 && nstores < 32) {
            uint32_t clen = (uint32_t)_PyIR_WordLength(words[cur]);
            if (clen == 0) {
                clen = 1;
            }
            if (m->winfo[cur].buf_set2d_w != UINT32_MAX &&
                !m->winfo[cur].is_leader && !m->winfo[cur].is_exc_handler)
            {
                uint32_t csw = m->winfo[cur].buf_set2d_w;
                _PyIRWord csword = words[csw];
                if ((csword & IR_F_LOCAL_A) != 0 &&
                    (int)IR_A(csword) == obj_slot &&
                    plan_external_buf_set2d_type(m, csw) == ltp)
                {
                    nstores++;
                    last_sw = csw;
                    cur = csw + (uint32_t)_PyIR_WordLength(words[csw]);
                    continue;
                }
                break;
            }
            if (!is_pure_buf_lease_intervening_word(m, cur, obj_slot)) {
                break;
            }
            ninter++;
            cur += clen;
        }
        if (nstores >= 2) {
            m->winfo[w].buf_lease_end_w = last_sw;
            uint32_t u = sw0 + (uint32_t)_PyIR_WordLength(words[sw0]);
            while (u <= last_sw) {
                uint32_t ulen = (uint32_t)_PyIR_WordLength(words[u]);
                if (ulen == 0) {
                    ulen = 1;
                }
                m->winfo[u].buf_in_lease_win = 1;
                m->winfo[u].ebb_head = w;
                if (m->winfo[u].needs_gate) {
                    m->winfo[w].has_body_gate = 1;
                    m->winfo[u].gate_word = w;
                }
                u += ulen;
            }
            w = last_sw + (uint32_t)_PyIR_WordLength(words[last_sw]);
            continue;
        }
        w += len;
    }
#endif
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
        m->winfo[i].tuple2_ret_w = UINT32_MAX;
        m->winfo[i].tuple2_call_ret_w = UINT32_MAX;
        m->winfo[i].buf_set2d_w = UINT32_MAX;
        m->winfo[i].buf_lease_end_w = UINT32_MAX;
        m->winfo[i].is_tuple2_const_ret = 0;
        m->winfo[i].is_tuple2_unpack_ret = 0;
        m->winfo[i].buf_set2d_consumed = 0;
        m->winfo[i].buf_in_lease_win = 0;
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
    plan_try_handlers(m, word_cold);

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
            m->winfo[w].miss_generic = plan_word_miss_generic(m, w);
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

    plan_fast_entry(m);
    plan_leaf_entry(m);
    plan_buffer_set2d(m);
    plan_ebb_groups(m);

    /* Allocate entry blocks ONLY for lowered EBB heads (never for interior
     * merged words, fused SetItem words, or interior lease-window words). */
    for (uint32_t w = 0; w < nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered ||
            m->winfo[w].ebb_head != w ||
            m->winfo[w].buf_set2d_consumed ||
            m->winfo[w].buf_in_lease_win) {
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

const _PyCodeExec *
_PyMethodPlan_ResolveCallExec(const _PyIRWord *words, uint32_t call_w)
{
    uint32_t fb_idx = IR_D(words[call_w]);
    if (fb_idx == IR_FB_SHARED) {
        return NULL;
    }
    const _PyFbHeader *fh = _PyIR_FbEntry(words, fb_idx);
    if (fh == NULL || fh->kind != FB_CALL) {
        return NULL;
    }
    const _PyFbCall *cfb = (const _PyFbCall *)fh;
    uint32_t fver = cfb->func_version;
    if (!_PyFunction_IsVersionValid(fver)) {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
    PyFunctionObject *live_func = vslot->func;
    if (live_func != NULL && live_func->func_version == fver) {
        PyObject *co = live_func->func_code;
        return (co != NULL && PyCode_Check(co)) ? ((PyCodeObject *)co)->_co_exec : NULL;
    }
    if (vslot->code != NULL && PyCode_Check(vslot->code) &&
        ((PyCodeObject *)vslot->code)->co_version == fver) {
        return ((PyCodeObject *)vslot->code)->_co_exec;
    }
    int h = IR_HANDLER(words[call_w]);
    if ((h == ROP_HANDLER_Call_Exact || h == ROP_HANDLER_Call_BoundExact) &&
        cfb->callee.exec != NULL &&
        _PyMethodJit_IsLiveExec(interp, cfb->callee.exec)) {
        return cfb->callee.exec;
    }
    return NULL;
}

int
_PyMethodPlan_CodeCanFastEntry(const _PyCodeExec *exec)
{
    if (exec == NULL || exec->code == NULL) {
        return 0;
    }
    if (exec->jit_fast_entry != NULL) {
        return 1;
    }
    if (exec->nwords < 2 || exec->nwords > MJ_FAST_ENTRY_MAX_WORDS) {
        return 0;
    }
    unsigned int flags = (unsigned int)exec->code->co_flags;
    if (!(flags & CO_OPTIMIZED) ||
        (flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                  CO_ITERABLE_COROUTINE | CO_VARARGS | CO_VARKEYWORDS))) {
        return 0;
    }
    return 1;
}

static int
code_may_fast_tuple2_rec(const _PyCodeExec *exec, int depth)
{
    if (exec == NULL || exec->code == NULL) {
        return 0;
    }
    if (exec->jit_fast_entry_tuple2 != NULL) {
        return 1;
    }
    if (exec->jit_fast_entry != NULL) {
        return 0;
    }
    if (!_PyMethodPlan_CodeCanFastEntry(exec) || exec->words == NULL) {
        return 0;
    }
    const _PyIRWord *words = exec->words;
    uint32_t nwords = exec->nwords;
    uint32_t prev_w = UINT32_MAX;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        if (len == 0) {
            len = 1;
        }
        int h = IR_HANDLER(words[w]);
        if (h == ROP_HANDLER_Return_Empty && prev_w != UINT32_MAX) {
            int ph = IR_HANDLER(words[prev_w]);
            if (ph == ROP_HANDLER_Build_Tuple) {
                int first = 0, is_src = 0;
                int cnt = _PyIR_SpanBounds(&words[prev_w],
                                           ROP_HANDLER_Build_Tuple,
                                           0, &first, &is_src);
                if (cnt == 2 && is_src &&
                    IR_A(words[prev_w]) == IR_A(words[w])) {
                    return 1;
                }
            }
            else if (depth < 2 &&
                     is_tuple2_tail_call_handler(ph) &&
                     IR_A(words[prev_w]) == IR_A(words[w]) &&
                     (words[w] & IR_F_LOCAL_A) == 0) {
                const _PyCodeExec *ce =
                    _PyMethodPlan_ResolveCallExec(words, prev_w);
                if (ce != NULL && ce != exec &&
                    code_may_fast_tuple2_rec(ce, depth + 1)) {
                    return 1;
                }
            }
        }
        prev_w = w;
        w += len;
    }
    return 0;
}

int
_PyMethodPlan_CodeMayFastTuple2(const _PyCodeExec *exec)
{
    return code_may_fast_tuple2_rec(exec, 0);
}

#endif  /* _PY_JIT_SUPPORTED */
