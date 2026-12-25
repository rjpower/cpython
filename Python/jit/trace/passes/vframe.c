/*
 * Virtual inlined frames, field derivations, virtualized call.PushPlan
 * argument binding, and escape-driven materialization (_PyTraceVFrame_*),
 * gated by the vframe pass bit in passes/pass.c.
 *
 * Keeps inlined callee levels virtual (VFRAME markers in state.c) for both
 * exact calls (frame.Allocate) and eligible bind-plan calls (call.PushPlan:
 * positional, keyword, positional defaults, *args, and pending empty
 * **kwargs) until an escaping PYTHON, DRAINS, or FRAME row, an unhandled
 * virtual-frame op, or a free-variable read forces outermost-first
 * materialization (exit.c reconstructs unmaterialized frames on exit).
 * Frame-model home tracking and snapshot construction live in state.c.
 */

#include "Python.h"
#include "pycore_bitutils.h"      // _Py_popcount32()
#include "pycore_ceval.h"         // _PyEval_StaticWords
#include "pycore_function.h"      // PyFunctionObject
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject
#include "pycore_runtime.h"       // _Py_SINGLETON(tuple_empty)
#include "jit_trace.h"            // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#define PYJIT_ALLOW_TRACE_BUILD_IMPL 1
#include "build_impl.h"

/* Virtual frame field derivation and placement rules (lib/layouts.rop
 * `virtual(...)` declarations carried in _PyJit_Fields):
 * - stores of push/enter links to caller, depth, code, via, zero, or link
 *   fields are dropped (materialization supplies them); stores of function
 *   or homes feed the virtual level's state;
 * - writes_through rows whose writes are all derived (frame.PushHead,
 *   frame.InitImage) are dropped;
 * - field loads fold by derivation, thread arena-top loads add virtual
 *   frame sizes so frame.Space checks cover the full chain, virtual(case)
 *   rows (frame.Unobserved) take their virtual case, and retiring rows
 *   retire the virtual level in state.c.
 *
 * When _PyTraceVFrame_On() is set, virtual levels materialize outermost-first
 * before the first escaping row (PYTHON, DRAINS, or FRAME except own.Close,
 * any un-derived virtual-frame operand, or a free-variable read); otherwise
 * each level materializes before its callee's first word. */

int
_PyTraceVFrame_On(void)
{
    return (_PyTraceOpt_Passes() & _PyTRACE_PASS_VFRAME) != 0;
}

/* The level whose marker r is */
static int
vframe_level(_PyJitRef r)
{
    return (int)(r - VFRAME(0));
}

static int
any_virtual(compiler *c)
{
    /* The real frames are a prefix of the stack */
    return c->act.depth > 0 && _PyTraceState_Virtual(c, c->act.depth);
}

/* Every virtual level, outermost first, then the innermost frame current */
int
_PyTraceVFrame_Materialize(compiler *c)
{
    if (!any_virtual(c)) {
        return 0;
    }
    for (int d = 1; d <= c->act.depth; d++) {
        if (_PyTraceState_Virtual(c, d) && _PyTraceState_MaterializeLevel(c, d) < 0) {
            return -1;
        }
    }
    emit_node(c, _PyJitB_thread_Write(c->thread, _PyJIT_NO_REF, c->act.frame,
                                      _PyJIT_FIELD_Thread_current_frame, 0),
              _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    return failed(c) ? -1 : 0;
}

/* Materialize every virtual level, outermost first, leaving the caller
 * (depth - 1) as Thread.current_frame because frame.Depart has already run. */
int
_PyTraceVFrame_MaterializeDeparted(compiler *c)
{
    if (!any_virtual(c)) {
        return 0;
    }
    for (int d = 1; d <= c->act.depth; d++) {
        if (_PyTraceState_Virtual(c, d) && _PyTraceState_MaterializeLevel(c, d) < 0) {
            return -1;
        }
    }
    _PyJitRef caller = _PyTraceState_LevelFrame(c, c->act.depth - 1);
    emit_node(c, _PyJitB_thread_Write(c->thread, _PyJIT_NO_REF, caller,
                                      _PyJIT_FIELD_Thread_current_frame, 0),
              _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    return failed(c) ? -1 : 0;
}

/* The materialization, and args name the frames instead of the markers */
static int
escape(compiler *c, _PyJitRef *args, int n)
{
    if (_PyTraceVFrame_Materialize(c) < 0) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (!is_vframe(args[i])) {
            continue;
        }
        if (vframe_level(args[i]) > c->act.depth) {
            /* The push in progress, which is no level yet */
            return refuse(c, "a row takes the frame of a virtual push");
        }
        args[i] = _PyTraceState_LevelFrame(c, vframe_level(args[i]));
    }
    return 0;
}

static int
takes_virtual(_PyJitRef *args, int n)
{
    for (int i = 0; i < n; i++) {
        if (is_vframe(args[i])) {
            return 1;
        }
    }
    return 0;
}

int
_PyTraceVFrame_Escape(compiler *c, int op, _PyJitRef *args, int n)
{
    if (!any_virtual(c) && !takes_virtual(args, n)) {
        return 0;
    }
    if (_PyJitOp_IsPureNoReentry(&_PyJit_Ops[op]) && !takes_virtual(args, n)) {
        return 0;
    }
    return escape(c, args, n);
}

int
_PyTraceVFrame_Cases(compiler *c, int op, _PyJitRef *args, int n)
{
    if (!takes_virtual(args, n)) {
        return 0;
    }
    if (_PyJit_Ops[op].virtual_case) {
        return _PyJit_Ops[op].virtual_case;
    }
    if (op == _PyJIT_OP_call_PushPlan && c->w.inlining && _PyTraceVFrame_On() &&
        !c->w.effect && !(c->lp.side && c->w.k == 0))
    {
        /* Defer escape so _PyTraceVFrame_TryPushPlan can keep both caller and
         * callee virtual; if it declines, _PyTraceState_BeforeCall escapes. */
        return 0;
    }
    return escape(c, args, n);
}

static int
derived(uint8_t derive)
{
    return derive != _PyJIT_DERIVE_NONE && derive != _PyJIT_DERIVE_ESCAPE;
}

int
_PyTraceVFrame_Derived(int op, int arg)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->writes_through != arg || !_PyJitOp_IsPureNoReentry(info) ||
        info->ncases != 1 || info->cases[0] != _PyJIT_REP_NONE) {
        return 0;
    }
    for (int f = 0; f < _PyJIT_FIELD_COUNT; f++) {
        if ((info->writes[f / 64] >> (f % 64)) & 1 && !derived(_PyJit_Fields[f].derive)) {
            return 0;
        }
    }
    return 1;
}

static _PyJitRef
load(compiler *c, _PyJitRef obj, int field, uint8_t rep)
{
    return emit_node(c, _PyJitB_FieldLoad(obj, _PyJIT_NO_REF, jit_field_from_raw((uint16_t)(field)), -1), rep,
                     _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
}

_PyJitRef
_PyTraceVFrame_Depth(compiler *c, int d)
{
    int real = d;
    while (_PyTraceState_Virtual(c, real)) {
        real--;
    }
    _PyJitRef depth = load(c, _PyTraceState_LevelFrame(c, real), _PyJIT_FIELD_Frame_depth,
                             _PyJIT_REP_I64);
    if (real == d) {
        return depth;
    }
    return emit_node(c, _PyJitB_arith_Add(depth, konst(c, _PyJIT_REP_I64, d - real)),
                     _PyJIT_REP_I64, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
}

/* The level's function as its object */
static _PyJitRef
function_object(compiler *c, int d)
{
    _PyJitRef fn = _PyTraceState_LevelFunction(c, d);
    _PyJitRef cur = fn;
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (cur < sp.n && sp.ins[cur].op == _PyJIT_OP_own_Dup) {
        cur = _PyJitV_own_Dup_sp(sp, cur).value;
    }
    if (cur < sp.n && sp.ins[cur].op == _PyJIT_OP_val_FromObject) {
        return _PyJitV_val_FromObject_sp(sp, cur).o;
    }
    return emit_node(c, _PyJitB_val_AsObject(fn),
                     _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
}

/* A load of field from virtual frame args[0], by its derivation: 1 with *r
 * set, 0 after an escape (no derivation) */
static int
load_rule(compiler *c, const _PyJitTplOp *op, _PyJitRef *args, _PyJitRef *r)
{
    int d = vframe_level(args[0]);
    const _PyJitFieldInfo *f = &_PyJit_Fields[op->aux];
    switch (f->derive) {
        case _PyJIT_DERIVE_CALLER:
            *r = _PyTraceState_LevelFrame(c, d - 1);
            break;
        case _PyJIT_DERIVE_CODE:
            *r = konst(c, op->rep, (int64_t)(uintptr_t)_PyTraceState_LevelCode(c, d));
            break;
        case _PyJIT_DERIVE_ZERO:
            *r = konst(c, op->rep, 0);
            break;
        case _PyJIT_DERIVE_DEPTH:
            *r = _PyTraceVFrame_Depth(c, d);
            break;
        case _PyJIT_DERIVE_FUNCTION:
            *r = function_object(c, d);
            break;
        case _PyJIT_DERIVE_VIA: {
            _PyJitRef fn = function_object(c, d);
            if (!failed(c) && is_const(c, fn)) {
                uintptr_t ptr = (uintptr_t)const_value(c, fn);
                const _PyJitFieldInfo *via = &_PyJit_Fields[f->derive_via];
                if (ptr != 0 && via->is_init && via->shape == _PyJIT_SHAPE_SCALAR &&
                    !via->owned && via->rep != _PyJIT_REP_WORD && via->size == 8) {
                    int64_t val = *(const int64_t *)((const char *)ptr + via->offset);
                    *r = konst(c, op->rep, val);
                    break;
                }
            }
            *r = load(c, fn, f->derive_via, op->rep);
            break;
        }
        default:
            return escape(c, args, 1);
    }
    return failed(c) ? -1 : 1;
}

/* A load of the thread's arena top while levels are virtual: the top their
 * materialization would leave, the sum of their frames' sizes higher (a
 * frame takes its slots above the top and its header below the limit) */
static int
arena_rule(compiler *c, const _PyJitTplOp *op, _PyJitRef *args, _PyJitRef *r)
{
    int64_t bytes = 0;
    for (int d = 1; d <= c->act.depth; d++) {
        if (_PyTraceState_Virtual(c, d)) {
            bytes += (int64_t)(_PyFrame_NumSlotsForCodeObject(_PyTraceState_LevelCode(c, d)) +
                               FRAME_SPECIALS_SIZE) * (int64_t)sizeof(PyValue);
        }
    }
    _PyJitRef top = load(c, args[0], op->aux, op->rep);
    *r = emit_node(c, _PyJitB_arith_Add(top, konst(c, op->rep, bytes)), op->rep,
                   _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    return failed(c) ? -1 : 1;
}

/* A store of field to obj: the push's header, which the materialization
 * derives; a link of a virtual push or of a virtual level (the enter's,
 * frame.Depart's), which the materialization writes */
static int
store_rule(compiler *c, const _PyJitTplOp *op, _PyJitRef *args, int n)
{
    _PyJitRef obj = args[0], value = args[n - 1];
    const _PyJitFieldInfo *f = &_PyJit_Fields[op->aux];
    _PyJitRef push = _PyTraceState_PushFrame(c);
    if (is_vframe(obj) && obj == push) {
        switch (f->derive) {
            case _PyJIT_DERIVE_HOMES:
                /* An argument: the frame model's (_PyTraceState_FrameRule) */
                return 0;
            case _PyJIT_DERIVE_FUNCTION:
                return _PyTraceState_PushFunction(c, value) < 0 ? -1 : 1;
        }
        if (!derived(f->derive)) {
            return refuse(c, "a store of %s to a virtual frame's push", f->name);
        }
        return 1;
    }
    if (f->derive == _PyJIT_DERIVE_LINK && (is_vframe(push) || is_vframe(c->act.frame))) {
        return 1;
    }
    if (!is_vframe(obj) && !is_vframe(value)) {
        return 0;
    }
    return escape(c, args, n);
}

/* Virtualize frame.PushGetitem(thread, frame, owner, subscript): after
 * obj.GetItemFrameReady and the reducer's function-version guard succeed,
 * push a virtual frame with HeapType.getitem and slots 0..1 = owner, subscript
 * without allocating a real frame or escaping subscript to C. */
static int
virtual_push_getitem(compiler *c, _PyJitRef owner, _PyJitRef subscript,
                     _PyJitRef *r)
{
    _PyJitRef obj_p = emit_node(c, _PyJitB_val_AsObject(owner),
                                _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                                _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef tp = load(c, obj_p, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR);
    _PyJitRef fn_p = load(c, tp, _PyJIT_FIELD_HeapType_getitem, _PyJIT_REP_PTR);
    _PyJitRef fn_w = emit_node(c, _PyJitB_val_FromObject(fn_p),
                               _PyJIT_REP_WORD, _PyJIT_OWN_BORROWED,
                               fn_p, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    _PyJitRef fn_owned = fn_w;
    if (!uncounted(c, fn_w)) {
        fn_owned = emit_node(c, _PyJitB_own_Dup(fn_w), _PyJIT_REP_WORD,
                             _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
    }
    _PyJitRef vframe = _PyTraceState_VirtualPush(c);
    if (_PyTraceState_PushFunction(c, fn_owned) < 0) {
        return -1;
    }
    _PyTraceState_PushArg(c, vframe, 0, owner);
    _PyTraceState_PushArg(c, vframe, 1, subscript);
    if (failed(c)) {
        return -1;
    }
    *r = vframe;
    return 1;
}

int
_PyTraceVFrame_Rule(compiler *c, const _PyJitTplOp *op, _PyJitRef *args, int n,
                    int64_t imm, _PyJitRef *r)
{
    (void)imm;
    if (op->op == _PyJIT_OP_frame_Allocate && c->w.inlining) {
        *r = _PyTraceState_VirtualPush(c);
        return 1;
    }
    if (op->op == _PyJIT_OP_frame_PushGetitem && c->w.inlining &&
        _PyTraceVFrame_On() && n == 4)
    {
        return virtual_push_getitem(c, args[2], args[3], r);
    }
    if (_PyJitOp_IsFieldOp(op->op)) {
        if (c->w.returned && args[0] == c->act.frame) {
            /* The deliver's reads of the caller's links and its write of
             * the result's home: the frame model's, virtual caller or not */
            return 0;
        }
        if (!_PyJitOp_IsLoad(op->op)) {
            return store_rule(c, op, args, n);
        }
        if (is_vframe(args[0])) {
            return load_rule(c, op, args, r);
        }
        if (_PyJit_Fields[op->aux].derive == _PyJIT_DERIVE_ARENA && any_virtual(c)) {
            return arena_rule(c, op, args, r);
        }
        return 0;
    }
    int dead = _PyJit_Ops[op->op].dead_frame;
    if (dead && is_vframe(args[dead - 1])) {
        /* The frame model's virtual retirement (retire_level) */
        return 0;
    }
    for (int i = 0; i < n; i++) {
        if (is_vframe(args[i])) {
            if (_PyTraceVFrame_Derived(op->op, i + 1)) {
                return 1;
            }
            return escape(c, args, n) < 0 ? -1 : 0;
        }
    }
    return 0;
}

int
_PyTraceVFrame_BeforeWord(compiler *c)
{
    if (_PyTraceVFrame_On()) {
        return 0;
    }
    return _PyTraceVFrame_Materialize(c);
}

/* ---- Virtualized call.PushPlan argument binding ---- */

#define VFRAME_MAX_VARARGS_EXTRAS 8

typedef struct {
    const _PyIRWord *head;
    const _PyBindPlan *plan;
    PyCodeObject *callee_code;
    int argcount;
    int kwonly;
    int has_varargs;
    int has_self;
    int skip;
    int filled;
    int positional;
    int extras;
    int kwcount;
    int fn_slot;
    int fn_local;
} VFramePushPlan;

static int
take_plan_slot(compiler *c, int slot, int is_local, _PyJitRef *out)
{
    _PyJitRef r = _PyTraceState_ReadSlot(c, slot, 0);
    if (failed(c)) {
        return -1;
    }
    if (is_local) {
        if (!uncounted(c, r)) {
            r = emit_node(c, _PyJitB_own_Dup(r), _PyJIT_REP_WORD,
                          _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            if (failed(c)) {
                return -1;
            }
        }
    }
    else {
        r = _PyTraceExpand_PromoteHomeOwner(c, slot, r);
        if (r == _PyJIT_NO_REF) {
            return failed(c) ? -1
                             : refuse(c, "a take of a home the trace does not own");
        }
        _PyTraceState_SetHome(c, slot, konst(c, _PyJIT_REP_WORD, 0));
    }
    pending_add(c, r);
    *out = r;
    return failed(c) ? -1 : 0;
}

static int64_t
pending_virtual_frame_bytes(compiler *c)
{
    int64_t bytes = 0;
    for (int d = 1; d <= c->act.depth; d++) {
        if (_PyTraceState_Virtual(c, d)) {
            bytes += (int64_t)(_PyFrame_NumSlotsForCodeObject(
                                   _PyTraceState_LevelCode(c, d)) +
                               FRAME_SPECIALS_SIZE) *
                     (int64_t)sizeof(PyValue);
        }
    }
    return bytes;
}

/* Match and validate static call-site and bind-plan shape before emitting any
 * IR or modifying frame homes.  Returns 1 if eligible, 0 to decline. */
static int
match_push_plan(compiler *c, VFramePushPlan *vp)
{
#ifdef Py_GIL_DISABLED
    (void)c;
    (void)vp;
    return 0;
#else
    if (!_PyTraceVFrame_On() || !c->w.inlining || c->w.effect) {
        return 0;
    }
    const _PyTraceLog *log = c->log;
    if (c->w.knext >= log->nentries) {
        return 0;
    }
    const _PyTraceLogEntry *next_e = &log->entries[c->w.knext];
    if (next_e->event != _PyTrace_EVENT_ENTER ||
        next_e->depth != c->act.depth + 1)
    {
        return 0;
    }
    PyCodeObject *callee_code = log->codes[next_e->code].code;
    if (callee_code == NULL || callee_code->_co_exec == NULL) {
        return 0;
    }
    const _PyFbHeader *fh = _PyTraceExpand_FbEntry(c);
    if (fh == NULL || fh->kind != FB_CALL) {
        return 0;
    }
    const _PyBindPlan *plan = &((const _PyFbCall *)fh)->plan;
    uint16_t bits = plan->flags;
    if (!(bits & _Py_CALL_BIND_VALID) ||
        (bits & (_Py_CALL_BIND_GENERATOR | _Py_CALL_BIND_NEW_KWARGS |
                 _Py_CALL_BIND_LEAD)) != 0 ||
        plan->kwonly_mask != 0)
    {
        return 0;
    }
    int argcount = callee_code->co_argcount;
    int kwonly = callee_code->co_kwonlyargcount;
    int has_varargs = (callee_code->co_flags & CO_VARARGS) != 0;
    int has_varkw = (callee_code->co_flags & CO_VARKEYWORDS) != 0;
    if (has_varargs != ((bits & _Py_CALL_BIND_VARARGS) != 0)) {
        return 0;
    }
    if (has_varkw) {
        if (!(bits & _Py_CALL_BIND_VIRTUAL_KWARGS) ||
            callee_code->_co_ir == NULL ||
            !(callee_code->_co_ir->flags & _PyIR_CODE_VIRTUAL_KWARGS))
        {
            return 0;
        }
    }
    else if (bits & _Py_CALL_BIND_VIRTUAL_KWARGS) {
        return 0;
    }

    const _PyIRWord *head = &c->act.words[c->w.entry->word];
    int has_self = _PyIR_CallHasSelf(head[0]);
    int skip = (bits & _Py_CALL_BIND_SKIP) != 0;
    if (skip && !has_self) {
        return 0;
    }
    int is_kw = IR_IS_KW_WORD(head[0]);
    int slot_opds = _PyIR_CallSlotOperands(head[0]);
    int filled = plan->filled;
    int positional = plan->positional;
    int kwcount = plan->keywords;
    if (filled > argcount || positional < filled) {
        return 0;
    }
    int extras = positional - filled;
    if (extras > 0 && (!has_varargs || extras > VFRAME_MAX_VARARGS_EXTRAS)) {
        return 0;
    }
    if (kwcount > 0 && (!is_kw || kwcount > _Py_CALL_BIND_KEYWORD_CAPACITY)) {
        return 0;
    }
    if (skip + positional + kwcount != slot_opds) {
        return 0;
    }
    for (int k = 0; k < kwcount; k++) {
        uint16_t dest = plan->keyword_dest[k];
        if (dest == _Py_CALL_BIND_TO_KWARGS ||
            dest >= (uint16_t)(argcount + kwonly))
        {
            return 0;
        }
    }
    int ndef_slots = _Py_popcount32(plan->default_mask);
    if (plan->default_mask != 0 &&
        (plan->need == 0 || plan->need > argcount || argcount > 16))
    {
        return 0;
    }
    int total_pushes = filled + kwcount + ndef_slots + (has_varargs ? 1 : 0);
    if (total_pushes + 2 > MAX_PENDING) {
        return 0;
    }

    int fn_slot = (int)IR_B(head[0]);
    if (fn_slot >= c->act.nslots) {
        return 0;
    }
    for (int i = 0; i < slot_opds; i++) {
        if (_PyIR_CallOperand(head, i) >= c->act.nslots) {
            return 0;
        }
    }
    *vp = (VFramePushPlan){
        .head = head,
        .plan = plan,
        .callee_code = callee_code,
        .argcount = argcount,
        .kwonly = kwonly,
        .has_varargs = has_varargs,
        .has_self = has_self,
        .skip = skip,
        .filled = filled,
        .positional = positional,
        .extras = extras,
        .kwcount = kwcount,
        .fn_slot = fn_slot,
        .fn_local = (head[0] & IR_F_LOCAL_B) != 0,
    };
    return 1;
#endif
}

/* Emit all pre-effect guards (skip parity, arena headroom, optional positional
 * defaults tuple shape, and optional *args tuple allocation) before c->w.effect
 * so any failure exits cleanly before the call word. */
static int
guard_push_plan(compiler *c, const VFramePushPlan *vp,
                _PyJitRef *out_defaults, _PyJitRef *out_ndefaults,
                _PyJitRef *out_extras_tup)
{
    *out_defaults = _PyJIT_NO_REF;
    *out_ndefaults = _PyJIT_NO_REF;
    *out_extras_tup = _PyJIT_NO_REF;
    if (vp->has_self) {
        int self_slot = _PyIR_CallOperand(vp->head, 0);
        _PyJitRef self_v = _PyTraceState_ReadSlot(c, self_slot, 0);
        if (failed(c)) {
            return -1;
        }
        _PyJitRef present = emit_node(c, _PyJitB_val_Present(self_v),
                                      _PyJIT_REP_BOOL, _PyJIT_OWN_NONE,
                                      _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) ||
            _PyTraceExpand_GuardWith(c, present, vp->skip ? 0 : 1, 0) < 0)
        {
            return -1;
        }
    }

    int callee_nslots = _PyFrame_NumSlotsForCodeObject(vp->callee_code);
    int64_t need_bytes = pending_virtual_frame_bytes(c) +
                         (int64_t)(callee_nslots + FRAME_SPECIALS_SIZE) *
                         (int64_t)sizeof(PyValue);
    _PyJitRef top = load(c, c->thread, _PyJIT_FIELD_Thread_datastack_top,
                         _PyJIT_REP_PTR);
    _PyJitRef limit = load(c, c->thread, _PyJIT_FIELD_Thread_datastack_limit,
                           _PyJIT_REP_PTR);
    _PyJitRef room = emit_node(c, _PyJitB_arith_Sub(limit, top),
                               _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                               _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef fits = emit_node(
        c, _PyJitB_arith_LtU(konst(c, _PyJIT_REP_PTR, need_bytes), room),
        _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, fits, 1, 0) < 0) {
        return -1;
    }

    if (vp->plan->default_mask != 0) {
        _PyJitRef fn_v = _PyTraceState_ReadSlot(c, vp->fn_slot, 0);
        if (failed(c)) {
            return -1;
        }
        _PyJitRef fn_obj = emit_node(c, _PyJitB_val_AsObject(fn_v),
                                     _PyJIT_REP_PTR, _PyJIT_OWN_NONE,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef defaults = emit_node(
            c, _PyJitB_mem_Load64(
                   fn_obj, (int64_t)offsetof(PyFunctionObject, func_defaults)),
            _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef has_def = emit_node(
            c, _PyJitB_arith_Ne(defaults, konst(c, _PyJIT_REP_PTR, 0)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, has_def, 1, 0) < 0) {
            return -1;
        }
        _PyJitRef def_tp = load(c, defaults, _PyJIT_FIELD_Object_type,
                                _PyJIT_REP_PTR);
        _PyJitRef is_tup = emit_node(
            c, _PyJitB_arith_Eq(
                   def_tp,
                   konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, is_tup, 1, 0) < 0) {
            return -1;
        }
        _PyJitRef ndefaults = load(c, defaults, _PyJIT_FIELD_Tuple_size,
                                   _PyJIT_REP_SIZE);
        _PyJitRef lo_ok = emit_node(
            c, _PyJitB_arith_Le(konst(c, _PyJIT_REP_SIZE, vp->plan->need),
                                ndefaults),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, lo_ok, 1, 0) < 0) {
            return -1;
        }
        _PyJitRef hi_ok = emit_node(
            c, _PyJitB_arith_Le(ndefaults,
                                konst(c, _PyJIT_REP_SIZE, vp->argcount)),
            _PyJIT_REP_BOOL, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c) || _PyTraceExpand_GuardWith(c, hi_ok, 1, 0) < 0) {
            return -1;
        }
        *out_defaults = defaults;
        *out_ndefaults = ndefaults;
    }

    if (vp->extras > 0) {
        uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE,
                                               c->w.entry->word);
        if (failed(c)) {
            return -1;
        }
        _PyJitRef tup = emit_node(
            c, _PyJitB_obj_AllocTuple(konst(c, _PyJIT_REP_SIZE, vp->extras), 0),
            _PyJIT_REP_WORD, _PyJIT_OWN_OWNED, _PyJIT_NO_REF, snap);
        if (failed(c)) {
            return -1;
        }
        pending_add(c, tup);
        *out_extras_tup = tup;
    }
    return 0;
}

/* Commit the virtual frame push after all guards succeed: transfer function
 * and bound arguments into VFRAME(depth + 1) and clear temporary caller
 * homes.  No failure or guard exit can occur here. */
static int
commit_push_plan(compiler *c, const VFramePushPlan *vp,
                 _PyJitRef defaults, _PyJitRef ndefaults,
                 _PyJitRef extras_tup, _PyJitRef *out_payload)
{
    _PyJitRef fn_owned = _PyJIT_NO_REF;
    if (take_plan_slot(c, vp->fn_slot, vp->fn_local, &fn_owned) < 0) {
        return -1;
    }
    if (vp->skip && !_PyIR_CallOperandIsLocal(vp->head, 0)) {
        _PyTraceState_SetHome(c, _PyIR_CallOperand(vp->head, 0),
                              konst(c, _PyJIT_REP_WORD, 0));
    }

    _PyJitRef vframe = _PyTraceState_VirtualPush(c);
    if (_PyTraceState_PushFunction(c, fn_owned) < 0) {
        return -1;
    }

    for (int i = 0; i < vp->filled; i++) {
        int op_idx = vp->skip + i;
        _PyJitRef arg_v = _PyJIT_NO_REF;
        if (take_plan_slot(c, _PyIR_CallOperand(vp->head, op_idx),
                           _PyIR_CallOperandIsLocal(vp->head, op_idx),
                           &arg_v) < 0)
        {
            return -1;
        }
        _PyTraceState_PushArg(c, vframe, i, arg_v);
    }

    for (int k = 0; k < vp->kwcount; k++) {
        int op_idx = vp->skip + vp->positional + k;
        _PyJitRef arg_v = _PyJIT_NO_REF;
        if (take_plan_slot(c, _PyIR_CallOperand(vp->head, op_idx),
                           _PyIR_CallOperandIsLocal(vp->head, op_idx),
                           &arg_v) < 0)
        {
            return -1;
        }
        _PyTraceState_PushArg(c, vframe, vp->plan->keyword_dest[k], arg_v);
    }

    if (vp->plan->default_mask != 0) {
        _PyJitRef first_def = emit_node(
            c, _PyJitB_arith_Sub(konst(c, _PyJIT_REP_SIZE, vp->argcount),
                                 ndefaults),
            _PyJIT_REP_SIZE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        _PyJitRef keeper = _PyTraceState_RealFrame(c);
        for (unsigned int mask = vp->plan->default_mask; mask; mask &= mask - 1) {
            int slot = __builtin_ctz(mask);
            _PyJitRef idx = emit_node(
                c, _PyJitB_arith_Sub(konst(c, _PyJIT_REP_SIZE, slot), first_def),
                _PyJIT_REP_SIZE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            _PyJitRef dv = emit_node(
                c, _PyJitB_obj_LoadField(defaults, idx, _PyJIT_FIELD_Tuple_items,
                                         -1),
                _PyJIT_REP_WORD, _PyJIT_OWN_BORROWED, keeper, _PyJIT_NO_SNAP);
            if (failed(c)) {
                return -1;
            }
            if (!uncounted(c, dv)) {
                dv = emit_node(c, _PyJitB_own_Dup(dv), _PyJIT_REP_WORD,
                               _PyJIT_OWN_OWNED, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            }
            _PyTraceState_PushArg(c, vframe, slot, dv);
        }
    }

    if (vp->has_varargs) {
        int varargs_slot = vp->argcount + vp->kwonly;
        if (vp->extras == 0) {
            PyValue empty = (PyValue)_PyValue_STATIC_IMMORTAL(
                &_Py_SINGLETON(tuple_empty));
            _PyJitRef empty_ref = emit_node(
                c, _PyJitB_core_Const((int64_t)empty.bits),
                _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            _PyTraceState_PushArg(c, vframe, varargs_slot, empty_ref);
        }
        else {
            _PyJitRef tup_obj = emit_node(
                c, _PyJitB_val_AsObject(extras_tup),
                _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            for (int j = 0; j < vp->extras; j++) {
                int op_idx = vp->skip + vp->filled + j;
                _PyJitRef ev = _PyJIT_NO_REF;
                if (take_plan_slot(c, _PyIR_CallOperand(vp->head, op_idx),
                                   _PyIR_CallOperandIsLocal(vp->head, op_idx),
                                   &ev) < 0)
                {
                    return -1;
                }
                pending_remove(c, ev);
                emit_node(c, _PyJitB_obj_InitField(tup_obj, _PyJIT_NO_REF, ev,
                                                   _PyJIT_FIELD_Tuple_items, j),
                          _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
                          _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            }
            emit_node(c, _PyJitB_obj_TupleTrack(tup_obj),
                      _PyJIT_REP_NONE, _PyJIT_OWN_NONE,
                      _PyJIT_NO_REF, _PyJIT_NO_SNAP);
            _PyTraceState_PushArg(c, vframe, varargs_slot, extras_tup);
        }
    }

    if (failed(c)) {
        return -1;
    }
    *out_payload = vframe;
    return 1;
}

int
_PyTraceVFrame_TryPushPlan(compiler *c, const _PyJitTplOp *op,
                           const _PyJitRef *args, int n,
                           _PyJitRef *out_payload)
{
    (void)op;
    (void)args;
    (void)n;
    VFramePushPlan vp;
    if (!match_push_plan(c, &vp)) {
        return 0;
    }
    _PyJitRef defaults, ndefaults, extras_tup;
    if (guard_push_plan(c, &vp, &defaults, &ndefaults, &extras_tup) < 0) {
        return -1;
    }
    return commit_push_plan(c, &vp, defaults, ndefaults, extras_tup,
                            out_payload);
}

#endif
