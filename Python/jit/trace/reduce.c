/*
 * Word reduction (_PyTraceReduce_*, _PyTrace_ClassifyLogged,
 * _PyTrace_TemplateReason) mapping each logged word to its template,
 * generic-candidate specialization (admits()), bound call body, or residual
 * call.
 *
 * _PyTrace_ClassifyLogged() inspects feedback read-only without adapting
 * sites or mutating interpreter state. When compilation refuses inside an
 * inlined callee, residual_plan retries compilation (up to
 * MAX_RESIDUAL_RETRIES) with that call marked residual. Template expansion
 * lives in expand.c, expand_calls.c, and expand_spans.c.
 */

#include "Python.h"
#include "pycore_feedback.h"      // _PySpec_FbTriedAdapting()
#include "pycore_frame.h"
#include "pycore_pystate.h"        // _PyInterpreterState_GET()
#include "pycore_rop_bind.h"      // _PyRopBinding

#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "jit_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#define PYJIT_ALLOW_TRACE_BUILD_IMPL 1
#include "build_impl.h"

static int
arm_inlines(int arm)
{
    return _PyRop_Arms[arm - ROP_FIRST_HANDLER].inlines ||
           arm == ROP_HANDLER_GetItem_Getitem;
}

static int
is_span_build_arm(int arm)
{
    /* Span builders whose ROP op is a 1-outcome _PyJIT_TPL_OP with an
     * implicit OOM error case (info->ncases > 1): _PyJIT_TPL_TAKE_SPAN sets
     * c->w.effect = 1 before the op, so _PyTraceExpand_Op would refuse the
     * post-effect snapshot, whereas _PyTraceExpand_SpanBuild emits it with
     * _PyJIT_SNAP_RAISE.  _PyJIT_TPL_CASES builders (Build.Map, Build.Set,
     * Function.Make) expand directly via _PyJIT_TPL_TAKE_SPAN + expand_cases. */
    switch (arm) {
        case ROP_HANDLER_Build_List:
        case ROP_HANDLER_BuildText_Join:
        case ROP_HANDLER_BuildSlice_Generic:
            return 1;
        default:
            return 0;
    }
}

static int
is_residual_op_family(int family)
{
    return family == ROP_FAMILY_CallEx ||
           family == ROP_FAMILY_GetAttr ||
           family == ROP_FAMILY_GetItem ||
           family == ROP_FAMILY_Binary ||
           family == ROP_FAMILY_Add;
}

/* ---- Templates ---- */

const char *
_PyTrace_TemplateReason(int handler, int *calls)
{
    const _PyJitTpl *t = template_of(handler);
    *calls = t != NULL && t->calls;
    return t == NULL ? "no arm" : _PyJit_TplStrings[t->reason];
}

/* Whether candidate t of a generic word stands in for it on the logged
 * path (§6.3, trace-local specialization): its member and the slot classes
 * it fixes are the word's, it reads no feedback (its admission is by tag
 * tests alone), its admission facts decide its guards (t->decided: every
 * guard of its entry is a deciding test of what the log records), and the
 * logged facts satisfy every one (_PyJit_TplAdmits).  A fact the log
 * lacks does not admit: the generic word stays, which is right for every
 * operand. */
static int
admits(compiler *c, const _PyJitTpl *t)
{
    if (!t->decided) {
        return 0;
    }
    const _PyIRWord *w = &c->act.words[c->w.entry->word];
    if (t == template_of(ROP_HANDLER_Binary_Int)) {
        const _PyJitNumericBinop *bi = _PyJit_NumericBinopInfo((int)IR_D(w[0]));
        if (bi == NULL || !bi->binary_int_admits) {
            return 0;
        }
    }
    for (int i = 0; i < t->noperands; i++) {
        const _PyJitTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyJIT_TPLOPD_FB) {
            return 0;
        }
        if (o->kind == _PyJIT_TPLOPD_HOME && o->local && o->flag &&
            (int)((w[0] >> o->flag) & 1) != (o->local == 1)) {
            return 0;
        }
    }
    if (t->member != 0xFF) {
        const _PyJitTplOperand *o = TPL_OPERAND(t, t->member);
        if ((int64_t)field_bits(w, o->offset, o->bits) != c->consts[t->member_value]) {
            return 0;
        }
    }
    /* The required admits (group 0), then each group of alternatives,
     * which the generator writes in order: a group holds when every admit
     * of one of its alternatives does */
    int group = 0, alt = 0, alt_holds = 1, group_holds = 0;
    for (int i = 0; i < t->nadmits; i++) {
        const _PyJitTplAdmit *a = &_PyJit_TplAdmits[t->admits + i];
        if (a->group != group || a->alt != alt) {
            group_holds |= alt_holds;
            if (a->group != group) {
                if (group != 0 && !group_holds) {
                    return 0;
                }
                group_holds = 0;
            }
            group = a->group;
            alt = a->alt;
            alt_holds = 1;
        }
        int holds = -1;
        for (int m = 0; m < c->w.entry->nfacts && holds < 0; m++) {
            const _PyTraceFact *f = &c->w.entry->facts[m];
            if (f->operand == a->position) {
                holds = fact_holds(f, a->fact, (uintptr_t)a->type);
            }
        }
        if (holds != 1 && group == 0) {
            return 0;
        }
        alt_holds &= holds == 1;
    }
    return group == 0 || group_holds || alt_holds;
}

/* Whether the logged facts do not contradict t's admission facts: a word
 * that holds t's arm and whose facts fail them missed (template_for_entry) */
static int
facts_admit(compiler *c, const _PyJitTpl *t)
{
    for (int i = 0; i < t->nadmits; i++) {
        const _PyJitTplAdmit *a = &_PyJit_TplAdmits[t->admits + i];
        if (a->group != 0) {
            /* An alternative is sufficient, not necessary */
            continue;
        }
        for (int m = 0; m < c->w.entry->nfacts; m++) {
            const _PyTraceFact *f = &c->w.entry->facts[m];
            if (f->operand == a->position && !fact_holds(f, a->fact, (uintptr_t)a->type)) {
                return 0;
            }
        }
    }
    return 1;
}

/* The template of the generic arm of handler's family (the arm with
 * candidates), or NULL */
static const _PyJitTpl *
generic_template(int handler)
{
    int family = _PyRop_Arms[handler - ROP_FIRST_HANDLER].family;
    for (int i = 0; i < ROP_NUM_ARMS; i++) {
        if (_PyRop_Arms[i].family == family && _PyJit_Templates[i].ncands > 0) {
            return &_PyJit_Templates[i];
        }
    }
    return NULL;
}

/* A bound arm's template for the binding that the word's entry holds
 * (rop_bind.bound_variant): the arm with the binding's body in place of its
 * call.Bound<n>.  The entry's binding and definition are read now, as the
 * template reads them, so its guard on the callee's definition is the
 * binding's.  t itself when the arm is not bound or the variant is not
 * traceable: it calls the body through the binding.  A word that adapted
 * after the log holds another arm's entry: refused. */
static const _PyJitTpl *
bound_template(compiler *c, const _PyJitTpl *t)
{
    int handler = ROP_FIRST_HANDLER + (int)(t - _PyJit_Templates);
    const _PyIRWord *w = &c->act.words[c->w.entry->word];
    const _PyFbCall *fb = NULL;
    for (int i = 0; i < _PyJIT_TPL_NBOUND; i++) {
        if (_PyJit_BoundTemplates[i].handler != handler) {
            continue;
        }
        if (fb == NULL) {
            if ((int)IR_HANDLER(w[0]) != handler) {
                (void)refuse(c, "the bound word adapted after the log");
                return NULL;
            }
            for (int j = 0; j < t->noperands && fb == NULL; j++) {
                const _PyJitTplOperand *o = TPL_OPERAND(t, j);
                if (o->kind == _PyJIT_TPLOPD_FB) {
                    uint32_t k = (uint32_t)field_bits(w, o->offset, o->bits);
                    fb = (const _PyFbCall *)_PyIR_FbEntry(c->act.words, k);
                }
            }
            if (fb == NULL || fb->bound.binding == NULL) {
                return t;
            }
        }
        if (_PyJit_BoundTemplates[i].binding == fb->bound.binding->id) {
            const _PyJitTpl *v = &_PyJit_Templates[_PyJit_BoundTemplates[i].slot];
            if (!v->traceable || c->w.entry->missed) {
                return t;
            }
            /* Keep Call.Bound2 for isinstance so expand_calls lowers it through
             * the unified _PyJitIntrinsic_EmitIsInstance emitter (zero C calls,
             * branchless True/False, handles both constant and dynamic classes). */
            if (fb->bound.binding->name != NULL &&
                strcmp(fb->bound.binding->name, "isinstance") == 0) {
                return t;
            }
            return v;
        }
    }
    return t;
}

/* The template to expand for the logged word: its arm's, or for a generic
 * arm the first candidate, in the adaptation's order (those that call
 * last), that admits it, else the generic arm's own.  A word whose arm's
 * admission facts the log contradicts missed: the family's generic arm ran
 * it (as _PyEval_JitMiss does), which the log compiles as that arm's
 * admitted candidate. */
static const _PyJitTpl *
template_for_entry(compiler *c, int quiet)
{
    const _PyJitTpl *t = template_of(c->w.entry->arm);
    if (t == NULL) {
        (void)refuse(c, "handler %u has no arm", (unsigned)c->w.entry->arm);
        return NULL;
    }
    const _PyJitTpl *orig = t;
    int fam = _PyRop_Arms[c->w.entry->arm - ROP_FIRST_HANDLER].family;
    int skip_orig = c->w.entry->missed && t->ncands == 0 &&
                    (fam == ROP_FAMILY_Binary || fam == ROP_FAMILY_Add);
    if (t->traceable && t->ncands == 0 && (skip_orig || !facts_admit(c, t))) {
        const _PyJitTpl *g = generic_template(c->w.entry->arm);
        if (g != NULL) {
            t = g;
        }
    }
    c->w.tpl = t;
    /* A candidate that calls is admitted after every one that does not: its
       admission facts do not cover what the call decides */
    for (int calls = 0; calls < 2; calls++) {
        for (int i = 0; i < t->ncands; i++) {
            const _PyJitTpl *cand = template_of(_PyJit_TplCandidates[t->cands + i]);
            if (cand != NULL && (!skip_orig || cand != orig) &&
                cand->traceable && !cand->backedge && cand->calls == calls &&
                admits(c, cand)) {
                return bound_template(c, cand);
            }
        }
    }
    /* A generic arm that runs Python is its own last candidate, unless the
     * logged word was the generic arm and has adapted since: the trace
     * would run the generic arm where the interpreter runs the arm it
     * chose, and a later log records that arm.  A word that missed stays
     * as it was, and the generic arm runs it for these operands. */
    if (t->traceable && t == template_of(c->w.entry->arm) && t->ncands > 0 &&
        !c->w.entry->missed &&
        (int)IR_HANDLER(c->act.words[c->w.entry->word]) != c->w.entry->arm) {
        if (!quiet) {
            (void)refuse(c, "the generic word adapted after the log");
        }
        return NULL;
    }
    if (t->traceable) {
        return bound_template(c, t);
    }
    if (quiet) {
        return NULL;
    }
    if (t->ncands > 0) {
        (void)refuse(c, "no candidate of the generic arm admits the logged facts");
    }
    else {
        (void)refuse(c, "the arm is not traceable: %s", _PyJit_TplStrings[t->reason]);
    }
    return NULL;
}

/* ---- Residual calls ---- */

/* A call whose callee the log entered (ENTER .. RETURN) or ran unrecorded
   (RESIDUAL), or whose arm has no template, runs as a nested activation
   (§6.6): the family's generic arm from its block that calls a native
   callable, which calls a Python function through its vectorcall as it
   calls any other.  A guard that the C stack has room for the activation
   comes first (trace.CStackOk); when it fails the interpreter makes the
   call in place.  The callee's entries are not compiled: the trace goes on
   at the caller's word after the call. */

static const struct {
    uint8_t family;
    uint16_t generic;       // the arm whose template has the block
    uint16_t native;        // the row its block calls
} residual_arms[] = {
    {ROP_FAMILY_Call, ROP_HANDLER_Call_Generic, _PyJIT_OP_call_Native},
    {ROP_FAMILY_CallKw, ROP_HANDLER_CallKw_Generic, _PyJIT_OP_call_Native},
};

/* The template and block that run entry's call residually, or NULL */
static const _PyJitTpl *
residual_template(const _PyTraceLogEntry *entry, int *block)
{
    int family = _PyRop_Arms[entry->arm - ROP_FIRST_HANDLER].family;
    for (size_t i = 0; i < Py_ARRAY_LENGTH(residual_arms); i++) {
        if (residual_arms[i].family != family) {
            continue;
        }
        const _PyJitTpl *t = template_of(residual_arms[i].generic);
        /* The block that calls the native row (after it reads the callable) */
        for (int b = 0; t != NULL && b < t->nblocks; b++) {
            const _PyJitTplBlock *tb = TPL_BLOCK(t, b);
            for (int j = 0; j < tb->nops; j++) {
                const _PyJitTplOp *op = TPL_OP(t, tb->ops + j);
                if (op->code == _PyJIT_TPL_CASES && op->op == residual_arms[i].native) {
                    *block = b;
                    return t;
                }
            }
        }
    }
    return NULL;
}

/* Whether a generic arm has already attempted and backed off (or exhausted)
 * adaptation, so compiling it residually will not freeze an unadapted site
 * before the interpreter specialises it. */
static int
generic_tried_adapting(compiler *c, const _PyJitTpl *own)
{
    if ((int)IR_HANDLER(c->act.words[c->w.entry->word]) != c->w.entry->arm) {
        return 0;
    }
    const _PyIRWord *w = &c->act.words[c->w.entry->word];
    for (int j = 0; j < own->noperands; j++) {
        const _PyJitTplOperand *o = TPL_OPERAND(own, j);
        if (o->kind == _PyJIT_TPLOPD_FB) {
            uint32_t k = (uint32_t)field_bits(w, o->offset, o->bits);
            const _PyFbHeader *fb = _PyIR_FbEntry(c->act.words, k);
            return _PySpec_FbTriedAdapting(fb);
        }
    }
    return 1;
}

/* Whether a generic ForIter step on a non-generator, non-indexed object
 * (such as a C iterator without tp_iternext_value like itertools.permutations)
 * can expand residually via obj.SlotStep. */
static int
can_residual_foriter(compiler *c)
{
    const _PyTraceLogEntry *e = c->w.entry;
    if (e->arm != ROP_HANDLER_ForIter_Generic) {
        return 0;
    }
    if (!e->missed &&
        (int)IR_HANDLER(c->act.words[e->word]) != e->arm) {
        return 0;
    }
    uint32_t next_word = e->word + (uint32_t)_PyIR_WordLength(c->act.words[e->word]);
    if (c->w.next != next_word) {
        return 0;
    }
    if (e->nfacts == 0) {
        return 0;
    }
    const _PyTraceFact *f = &e->facts[0];
    if (f->tag != _PyTrace_TAG_OBJECT && f->tag != _PyTrace_TAG_IMMORTAL) {
        return 0;
    }
    if (f->type == (uintptr_t)&PyGen_Type) {
        return 0;
    }
    if (fact_holds(f, _PyJIT_FACT_ITER_BY_INDEX, 0) == 1) {
        return 0;
    }
    return 1;
}

/* The template of entry k and the dispatch target it starts at; for a residual
   call, c->w.knext and c->w.next become the caller's word after it */
const _PyJitTpl *
_PyTraceReduce_EntryTemplate(compiler *c, _PyTraceReduceTarget *target)
{
    const _PyTraceLog *log = c->log;
    const _PyTraceLogEntry *e = c->w.entry;
    const _PyTraceLogEntry *after = c->w.k + 1 < log->nentries ? &log->entries[c->w.k + 1] : NULL;
    int r = -1;
    if (after != NULL && after->event == _PyTrace_EVENT_ENTER) {
        for (r = c->w.k + 1; r < log->nentries && log->entries[r].depth > e->depth; r++) {
        }
        if (r == log->nentries || log->entries[r].event != _PyTrace_EVENT_RETURN) {
            (void)refuse(c, "the callee entered at entry %d does not return in the log",
                         c->w.k + 1);
            return NULL;
        }
    }
    else if (after != NULL && after->event == _PyTrace_EVENT_RESIDUAL) {
        r = c->w.k + 1;
    }
    *target = (_PyTraceReduceTarget){_PyTRACE_REDUCE_BLOCK, 0};
    if (r < 0 && is_span_build_arm(e->arm)) {
        const _PyJitTpl *own = template_of(e->arm);
        if (own != NULL) {
            c->w.tpl = own;
            target->kind = _PyTRACE_REDUCE_SPAN_BUILD;
            return own;
        }
    }
    if (r < 0 && _PyTraceExpand_CanPolyAttr(c)) {
        const _PyJitTpl *own = template_of(e->arm);
        if (own != NULL) {
            c->w.tpl = own;
            target->kind = _PyTRACE_REDUCE_POLY_ATTR;
            return own;
        }
    }
    int residual = 0;
    for (int i = 0; i < c->rd.plan->nresidual; i++) {
        residual |= c->rd.plan->residual[i] == c->w.k;
    }
    if (r >= 0 && after->event == _PyTrace_EVENT_ENTER &&
        arm_inlines(e->arm) && c->act.depth + 1 < MAX_LEVELS &&
        !residual) {
        /* An inlined call (declared `inlines` or GetItem.Getitem): the word's
         * own template pushes and enters the callee, whose words follow */
        const _PyJitTpl *own = template_of(e->arm);
        if (own != NULL && own->traceable) {
            c->w.tpl = own;
            c->w.inlining = 1;
            return own;
        }
    }
    int native = 0;
    const _PyJitTpl *t = residual_template(e, &native);
    int family = _PyRop_Arms[e->arm - ROP_FIRST_HANDLER].family;
    if (e->arm == ROP_HANDLER_Call_Observed ||
        e->arm == ROP_HANDLER_CallKw_Observed ||
        e->arm == ROP_HANDLER_CallEx_Observed)
    {
        t = NULL;
    }
    /* The generic call arm runs its own native block: its candidates are
       admitted by the logged facts, which do not decide the word's own
       conditions (a self operand) */
    int generic = t != NULL && template_of(e->arm) == t;
    if (r < 0 && !generic) {
        const _PyJitTpl *own = template_for_entry(c, 1);
        if (own != NULL || failed(c)) {
            return own;
        }
    }
    /* A residual Call / CallKw that entered a Python function or __init__ in
     * place must transfer temporary operand ownership before entering the
     * callee (just like Call.Generic's Python path and Call.Init), rather than
     * borrowing caller slots across call.Native. */
    if (t != NULL && r >= 0) {
        int residual_mode = _PyTRACE_RESIDUAL_PYTHON;
        const _PyJitTpl *res_tpl = t;
        if (e->arm == ROP_HANDLER_Call_Init) {
            const _PyJitTpl *own = template_of(e->arm);
            if (own == NULL ||
                (int)IR_HANDLER(c->act.words[e->word]) != ROP_HANDLER_Call_Init ||
                (c->act.words[e->word] & IR_F_LOCAL_B) != 0)
            {
                (void)refuse(c, "Call.Init adapted after the log");
                return NULL;
            }
            residual_mode = _PyTRACE_RESIDUAL_INIT;
            res_tpl = own;
        }
        c->w.tpl = res_tpl;
        uint32_t next = e->word + _PyTraceExpand_WordLength(c);
        if (log->entries[r].word != next) {
            (void)refuse(c, "the caller goes on at w%u after the callee, not w%u",
                         (unsigned)log->entries[r].word, (unsigned)next);
            return NULL;
        }
        c->w.knext = r;
        c->w.next = next;
        target->kind = _PyTRACE_REDUCE_RESIDUAL_OP;
        target->block = residual_mode;
        return res_tpl;
    }
    target->block = native;
    if (t == NULL) {
        const _PyJitTpl *own = template_of(e->arm);
        int generic_fallback =
            own != NULL &&
            (e->arm == ROP_HANDLER_Binary_Generic ||
             e->arm == ROP_HANDLER_Add_Generic ||
             (e->arm == ROP_HANDLER_GetItem_Generic && r < 0) ||
             ((e->arm == ROP_HANDLER_GetAttr_Generic ||
               e->arm == ROP_HANDLER_GetItem_Generic) &&
              (c->act.depth == 0 || !c->rd.plan->retry))) &&
            generic_tried_adapting(c, own);
        int missed_fallback =
            e->missed &&
            (family == ROP_FAMILY_Binary || family == ROP_FAMILY_Add ||
             ((family == ROP_FAMILY_GetAttr || family == ROP_FAMILY_GetItem) &&
              (c->act.depth == 0 || !c->rd.plan->retry)));
        int untraceable_fallback =
            own != NULL && !own->traceable && own->ncands == 0 &&
            family == ROP_FAMILY_GetAttr &&
            (c->act.depth == 0 || !c->rd.plan->retry);
        int unadapted_binary_generic =
            (e->arm == ROP_HANDLER_Binary_Generic ||
             e->arm == ROP_HANDLER_Add_Generic) &&
            (own == NULL || !generic_tried_adapting(c, own));
        int residual_fallback =
            e->arm != ROP_HANDLER_Call_Observed &&
            e->arm != ROP_HANDLER_CallKw_Observed &&
            e->arm != ROP_HANDLER_CallEx_Observed &&
            !unadapted_binary_generic &&
            ((r >= 0 && is_residual_op_family(family)) ||
             family == ROP_FAMILY_CallEx ||
             generic_fallback ||
             missed_fallback ||
             untraceable_fallback);
        if (residual_fallback) {
            if (own != NULL) {
                c->w.tpl = own;
                if (r >= 0) {
                    uint32_t next = e->word + _PyTraceExpand_WordLength(c);
                    if (log->entries[r].word != next) {
                        (void)refuse(c, "the caller goes on at w%u after the callee, not w%u",
                                     (unsigned)log->entries[r].word, (unsigned)next);
                        return NULL;
                    }
                    c->w.knext = r;
                    c->w.next = next;
                }
                target->kind = _PyTRACE_REDUCE_RESIDUAL_OP;
                target->block = (family == ROP_FAMILY_CallEx && r >= 0)
                    ? _PyTRACE_RESIDUAL_PYTHON
                    : _PyTRACE_RESIDUAL_DEFAULT;
                return own;
            }
        }
        if (r < 0 && own != NULL && can_residual_foriter(c)) {
            c->w.tpl = own;
            target->kind = _PyTRACE_REDUCE_RESIDUAL_FORITER;
            return own;
        }
        if (r >= 0) {
            (void)refuse(c, "a callee entered from py.%s, which has no residual form",
                         _PyRop_Arms[e->arm - ROP_FIRST_HANDLER].name);
        }
        else {
            (void)template_for_entry(c, 0);
        }
        return NULL;
    }
    c->w.tpl = t;
    if (r >= 0) {
        uint32_t next = e->word + _PyTraceExpand_WordLength(c);
        if (log->entries[r].word != next) {
            (void)refuse(c, "the caller goes on at w%u after the callee, not w%u",
                         (unsigned)log->entries[r].word, (unsigned)next);
            return NULL;
        }
        c->w.knext = r;
        c->w.next = next;
    }
    return t;
}

/* The C stack guard, then the generic arm's template from target */
int
_PyTraceReduce_Residual(compiler *c, _PyTraceReduceTarget target)
{
    switch (target.kind) {
        case _PyTRACE_REDUCE_SPAN_BUILD:
            return _PyTraceExpand_SpanBuild(c);
        case _PyTRACE_REDUCE_RESIDUAL_OP:
            return _PyTraceExpand_ResidualOp(c, target.block);
        case _PyTRACE_REDUCE_POLY_ATTR:
            return _PyTraceExpand_PolyAttr(c);
        case _PyTRACE_REDUCE_RESIDUAL_FORITER:
            return _PyTraceExpand_ResidualForIter(c);
        case _PyTRACE_REDUCE_BLOCK:
            break;
    }
    c->w.effect = c->w.python = 0;
    _PyJitRef ok = emit_node(c, _PyJitB_core_CStackOk(), _PyJIT_REP_BOOL, 0,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
        return -1;
    }
    /* Guard that the callable is not a direct Python target before entering
     * Call.Generic / CallKw.Generic's ^Native block so a dynamic Python callee
     * never borrows caller temporaries across call.Native. */
    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    _PyJitRef fn_v = _PyTraceState_ReadSlot(c, (int)IR_B(head[0]), 0);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef pt_args[4] = {
        c->thread,
        c->act.frame,
        fn_v,
        konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head),
    };
    if (failed(c) ||
        _PyTraceState_BeforeCall(c, _PyJIT_OP_call_PythonTarget, pt_args, 4) < 0)
    {
        return -1;
    }
    pt_args[1] = c->act.frame;
    _PyJitRef is_py = emit(c, _PyJIT_OP_call_PythonTarget, _PyJIT_REP_BOOL, 0,
                           _PyJIT_NO_REF, _PyJIT_NO_SNAP, 0, 0, pt_args, 4);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_py, 0, 0) < 0) {
        return -1;
    }
    _PyJitRef wk_args[3] = {
        c->act.frame,
        fn_v,
        pt_args[3],
    };
    if (_PyTraceState_BeforeCall(c, _PyJIT_OP_call_IsWeakBoundMethod, wk_args, 3) < 0) {
        return -1;
    }
    wk_args[0] = c->act.frame;
    _PyJitRef is_wk = emit(c, _PyJIT_OP_call_IsWeakBoundMethod, _PyJIT_REP_BOOL, 0,
                           _PyJIT_NO_REF, _PyJIT_NO_SNAP, 0, 0, wk_args, 3);
    if (failed(c) || _PyTraceExpand_GuardWith(c, is_wk, 0, 0) < 0) {
        return -1;
    }
    c->w.residual_native_witness_plus1 = (uint32_t)is_py + 1u;
    return _PyTraceExpand_From(c, target.block);
}

/* The guards an inlined call's words need before them: the callee's depth
 * under the recursion limit (the caller's depth below it, which the callee's
 * start tests as IR_ENTER_FRAME does), and the return's head of a caller
 * that waited while a row ran Python */
int
_PyTraceReduce_PrepareWord(compiler *c)
{
    c->w.effect = 0;
    c->w.npending = 0;
    const _PyTraceLog *log = c->log;
    if (c->act.depth > 0 && c->w.knext < log->nentries) {
        /* A callee's backedge: its loop is its own trace's, and the trace
         * runs the call residually instead (_PyTrace_CompileLog) */
        const _PyTraceLogEntry *n = &log->entries[c->w.knext];
        if (n->event == _PyTrace_EVENT_NONE && n->depth == c->w.entry->depth &&
            n->code == c->w.entry->code && n->word <= c->w.entry->word) {
            return refuse(c, "a loop in an inlined callee");
        }
    }
    if (c->w.inlining) {
        /* A virtual caller's depth derives from its nearest real level's:
         * with no escape in the loop the guard reads loop invariants, and
         * peeling takes it out of the loop */
        _PyJitRef depth = _PyTraceVFrame_Depth(c, c->act.depth);
        _PyJitRef limit = emit_node(
            c, _PyJitB_thread_Load(c->thread, _PyJIT_NO_REF,
                                   _PyJIT_FIELD_Thread_recursion_limit, 0),
            _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef ok = emit_node(c, _PyJitB_arith_Lt(depth, limit),
                                   _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                                   _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, ok, 1, 0) < 0) {
            return -1;
        }
        _PyTraceState_Budget(c, ok);
        /* The push reads the site's callee entry when the trace compiles,
         * and frame_exec_init reads it when the trace runs: the entry still
         * describes the function the version guard admits, which a
         * respecialisation of the site changes */
        _PyTraceExpand_DecodeOperands(c);
        uint32_t want_ver = log->codes[log->entries[c->w.knext].code].func_version;
        if (c->w.entry->arm == ROP_HANDLER_GetItem_Getitem) {
            /* GetItem.Getitem has no feedback entry: guard that the receiver's
             * cached __getitem__ function has the version the log entered. */
            if (!_PyFunction_IsVersionValid(want_ver)) {
                (void)refuse(c, "inlined __getitem__ has no valid function version");
                c->rd.refused_call = c->w.k;
                return -1;
            }
            int obj_slot = (int)IR_B(c->act.words[c->w.entry->word]);
            _PyJitRef obj_w = _PyTraceState_ReadSlot(c, obj_slot, 0);
            if (failed(c) ||
                _PyTraceExpand_KindGuard(c, obj_w, _PyJIT_KIND_OBJECT,
                                         c->w.entry->word) < 0) {
                return -1;
            }
            _PyJitRef obj_p = emit_node(c, _PyJitB_val_AsObject(obj_w),
                                          _PyJIT_REP_NONE, 0, _PyJIT_NO_REF,
                                          _PyJIT_NO_SNAP);
            _PyJitRef tp = emit_node(
                c, _PyJitB_obj_LoadField(obj_p, _PyJIT_NO_REF,
                                           _PyJIT_FIELD_Object_type, -1),
                _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            _PyJitRef flags = emit_node(
                c, _PyJitB_obj_LoadField(tp, _PyJIT_NO_REF,
                                           _PyJIT_FIELD_Type_flags, -1),
                _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            if (failed(c)) {
                return -1;
            }
            uint8_t frep = _PyJitIR_Span(c->ir).ins[flags].rep;
            _PyJitRef heap_bit = emit_node(
                c, _PyJitB_arith_And(flags, konst(c, frep, Py_TPFLAGS_HEAPTYPE)),
                _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            _PyJitRef is_heap = emit_node(
                c, _PyJitB_arith_Ne(heap_bit, konst(c, frep, 0)),
                _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            if (failed(c) || _PyTraceExpand_GuardWith(c, is_heap, 1, 0) < 0) {
                return -1;
            }
            _PyJitRef getitem = emit_node(
                c, _PyJitB_obj_LoadField(tp, _PyJIT_NO_REF,
                                           _PyJIT_FIELD_HeapType_getitem, -1),
                _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            _PyJitRef cached = emit_node(
                c, _PyJitB_arith_Ne(getitem, konst(c, _PyJIT_REP_PTR, 0)),
                _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            if (failed(c) || _PyTraceExpand_GuardWith(c, cached, 1, 0) < 0) {
                return -1;
            }
            _PyJitRef ver = emit_node(
                c, _PyJitB_obj_LoadField(getitem, _PyJIT_NO_REF,
                                           _PyJIT_FIELD_Function_version, -1),
                _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            _PyJitRef same = emit_node(
                c, _PyJitB_arith_Eq(ver, konst(c, _PyJIT_REP_I64, want_ver)),
                _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            if (failed(c) || _PyTraceExpand_GuardWith(c, same, 1, 0) < 0) {
                return -1;
            }
            goto entry_checked;
        }
        const _PyFbHeader *entry = _PyTraceExpand_FbEntry(c);
        if (entry == NULL) {
            return refuse(c, "an inlined call without its feedback entry");
        }
        /* A call's entry names the callee; a binary operator's, the left
         * type's dunder; an attribute entry's, the property / __getattribute__ */
        int fb_kind = _PyIR_FormatOf(c->w.entry->arm)->fb_kind;
        uint32_t func_version;
        int func_field;
        if (fb_kind == FB_BINARY) {
            func_version = ((const _PyFbBinary *)entry)->func_version;
            func_field = _PyJIT_FIELD_BinaryEntry_func_version;
        }
        else if (fb_kind == FB_ATTR) {
            static_assert(offsetof(_PyFbAttr, func_version) == offsetof(_PyFbAttr, dict_version),
                          "AttrEntry func_version shares keys_version offset");
            func_version = ((const _PyFbAttr *)entry)->func_version;
            func_field = _PyJIT_FIELD_AttrEntry_keys_version;
        }
        else {
            func_version = ((const _PyFbCall *)entry)->func_version;
            func_field = _PyJIT_FIELD_CallEntry_func_version;
        }
        /* The words inlined are the function's the log entered, and the
         * word's guard admits the function the entry names: the two agree
         * (a site that saw two functions may have respecialised between
         * the recording and the compile).  An __init__ call's entry names
         * the class's cached __init__ */
        if (!_PyFunction_IsVersionValid(want_ver) || want_ver != func_version) {
            (void)refuse(c, "the call's entry names another function than the log entered");
            /* A retry runs this call residually (_PyTrace_CompileLog) */
            c->rd.refused_call = c->w.k;
            return -1;
        }
        if (c->w.entry->callee != 0) {
            /* The log's record of the callee is the entry the push reads, and
             * it never changes: the version guard of the word is all */
            goto entry_checked;
        }
        _PyJitRef seen = emit_node(
            c, _PyJitB_cache_Load(konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)entry),
                                  _PyJIT_NO_REF, func_field, 0),
            _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef same = emit_node(
            c, _PyJitB_arith_Eq(seen, konst(c, _PyJIT_REP_I64, func_version)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, same, 1, 0) < 0) {
            return -1;
        }
    }
entry_checked:
    if (c->w.knext < log->nentries && log->entries[c->w.knext].event == _PyTrace_EVENT_RETURN &&
        _PyTraceState_ReturnHeadGuard(c) < 0) {
        return -1;
    }
    return 0;
}

/* An inlined callee's Start word: the header that follows from its code,
 * which the trace's push left (frame.InitImage).  The start's test of the
 * entry RESUME is the trace's: the RESUME that the log shows next, if any,
 * is the callee's poll.  Its entry RESUME, or the first word of a
 * generator's frame that it enters: its poll.  Its instrumentation test is
 * the trace's: a code that becomes observed unlinks every trace that
 * inlines it. */
int
_PyTraceReduce_CalleeStart(compiler *c)
{
    c->w.effect = 0;
    c->w.npending = 0;
    if (_PyRop_Arms[c->w.entry->arm - ROP_FIRST_HANDLER].family == ROP_FAMILY_Start) {
        /* The guard's exit resumes the frame at its Start word, which the
         * interpreter runs: the header is written after it.  A virtual
         * frame's materialization writes it (passes/vframe.c) */
        if (is_vframe(c->act.frame) &&
            _PyTraceVFrame_Derived(_PyJIT_OP_frame_InitImage, 1)) {
            return 0;
        }
        if (is_vframe(c->act.frame) && _PyTraceVFrame_Materialize(c) < 0) {
            return -1;
        }
        emit_node(c, _PyJitB_frame_InitImage(c->act.frame), _PyJIT_REP_NONE,
                  _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        return failed(c) ? -1 : 0;
    }
    if (is_vframe(c->act.frame) && _PyTraceVFrame_On()) {
        /* Observers see frames only through Python code or a poll: a
         * virtual callee polls at the trace's backedge, where no level is
         * virtual */
        return 0;
    }
    uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->w.entry->word);
    emit_node(c, _PyJitB_trace_PollGuard(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, snap);
    return 0;
}

/* ---- The callee a generic call word enters ---- */

/* The arm that the generic call word (arm) at word of frame stands for if
 * it enters a Python callee that the log compiler can inline, and in *entry
 * the feedback entry that describes the callee; 0 if the word has no such
 * arm.  The classifier row that the arm's `inlines(...)` names
 * (call.ClassifyLogged) reads and fills the entry it is given, and nothing
 * else (the generator holds its declaration to that): no write to the site's
 * feedback, no adaptation, no lowering, no Python.  Assert builds check the
 * site's entry is untouched. */
#ifndef NDEBUG
typedef struct {
    _PyFbCall site;
    const _PyFbCall *kept;
    int has_entry;
} fb_call_snapshot;

static inline fb_call_snapshot
fb_call_snapshot_take(const _PyInterpreterFrame *frame, const _PyInstr *word)
{
    fb_call_snapshot snap;
    snap.kept = (const _PyFbCall *)_PyIR_FbEntry(frame->ir_words, IR_D(word[0]));
    snap.has_entry = (const _PyFbHeader *)snap.kept !=
                     _PyIR_FbEntry(frame->ir_words, IR_FB_SHARED);
    if (snap.has_entry) {
        memcpy(&snap.site, snap.kept, sizeof(snap.site));
    }
    return snap;
}

static inline void
fb_call_assert_unchanged(const fb_call_snapshot *snap)
{
    assert(!snap->has_entry || memcmp(&snap->site, snap->kept, sizeof(snap->site)) == 0);
}
#else
typedef struct {
    int _unused;
} fb_call_snapshot;

static inline fb_call_snapshot
fb_call_snapshot_take(const _PyInterpreterFrame *Py_UNUSED(frame),
                      const _PyInstr *Py_UNUSED(word))
{
    return (fb_call_snapshot){0};
}

static inline void
fb_call_assert_unchanged(const fb_call_snapshot *Py_UNUSED(snap))
{
}
#endif

uint16_t
_PyTrace_ClassifyLogged(int arm, _PyInterpreterFrame *frame, const _PyInstr *word,
                        _PyFbCall *entry)
{
    /* A polymorphic call site inlines the observed callee as Call.Exact or
     * Call.BoundExact, just like Call.Generic. */
    if (arm == ROP_HANDLER_Call_PolyExact) {
        arm = ROP_HANDLER_Call_Generic;
    }
    const _PyJitTplLogged *first = NULL;
    for (int i = 0; i < _PyJIT_TPL_NLOGGED && first == NULL; i++) {
        first = _PyJit_TplLogged[i].generic == arm ? &_PyJit_TplLogged[i] : NULL;
    }
    if (first == NULL) {
        return 0;
    }
    typedef int (*classify_fn)(const _PyInstr *, _PyFbCall *, PyValueBorrow, const _PyIRWord *);
    classify_fn classify = (classify_fn)(uintptr_t)first->classify;
    fb_call_snapshot snap = fb_call_snapshot_take(frame, word);
    PyValue fn = frame->slots[IR_B(word[0])];
    int k = classify(word, entry, PyValue_Borrow(fn), word);
    fb_call_assert_unchanged(&snap);
    for (int i = 0; i < _PyJIT_TPL_NLOGGED; i++) {
        if (_PyJit_TplLogged[i].generic == arm && _PyJit_TplLogged[i].case_index == k) {
            return _PyJit_TplLogged[i].handler;
        }
    }
    return 0;
}

/* ---- The residual retry ---- */

/* A refusal inside an inlined callee: retry with that call running residually
 * up to the policy's bounded retry budget. */
void
_PyTraceReduce_PlanInit(residual_plan *plan)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    plan->nresidual = 0;
    plan->retry = _PyTracePolicy_AllowResidualRetry(interp);
}

/* Whether to compile again, with the call of entry refused_call residual */
int
_PyTraceReduce_Retry(residual_plan *plan, int refused_call)
{
    int limit = plan->retry < MAX_RESIDUAL_RETRIES
                ? plan->retry : MAX_RESIDUAL_RETRIES;
    if (limit <= 0 || refused_call < 0 || plan->nresidual >= limit) {
        return 0;
    }
    for (int i = 0; i < plan->nresidual; i++) {
        if (plan->residual[i] == refused_call) {
            return 0;
        }
    }
    plan->residual[plan->nresidual++] = refused_call;
    return 1;
}

#endif
