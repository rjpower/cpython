/*
 * Virtual inlined frames, field derivations, and escape-driven
 * materialization (_PyTraceVFrame_*), gated by the vframe pass bit in
 * passes/pass.c.
 *
 * Keeps inlined callee levels virtual (VFRAME markers in state.c) until an
 * escaping PYTHON, DRAINS, or FRAME row, an unhandled virtual-frame op, or
 * a free-variable read forces outermost-first materialization (exit.c
 * reconstructs unmaterialized frames on exit). Frame-model home tracking
 * and snapshot construction live in state.c.
 */

#include "Python.h"
#include "pycore_ceval.h"         // _PyEval_StaticWords
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject
#include "jit_trace.h"         // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#include "build.h"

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
    emit_node(c, _PyJitB_obj_StoreField(c->thread, _PyJIT_NO_REF, c->act.frame,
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
    int r = _PyJit_Ops[op].reentry;
    if (r == _PyJIT_REENTRY_NONE && !takes_virtual(args, n)) {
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
    if (info->writes_through != arg || info->reentry != _PyJIT_REENTRY_NONE ||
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
    return emit_node(c, _PyJitB_obj_LoadField(obj, _PyJIT_NO_REF, field, 0), rep,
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
    return emit_node(c, _PyJitB_val_AsObject(_PyTraceState_LevelFunction(c, d)),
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

int
_PyTraceVFrame_Rule(compiler *c, const _PyJitTplOp *op, _PyJitRef *args, int n,
                    int64_t imm, _PyJitRef *r)
{
    (void)imm;
    if (op->op == _PyJIT_OP_frame_Allocate && c->w.inlining) {
        *r = _PyTraceState_VirtualPush(c);
        return 1;
    }
    if (_PyJitOp_IsFieldOp(op->op)) {
        if (c->w.returned && args[0] == c->act.frame) {
            /* The deliver's reads of the caller's links and its write of
             * the result's home: the frame model's, virtual caller or not */
            return 0;
        }
        if (op->op != _PyJIT_OP_obj_LoadField) {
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

#endif
