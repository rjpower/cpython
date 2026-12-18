/*
 * Owns virtual inlined frames, field derivations, and escape-driven materialization.
 * Layer 1 — executes emit-time placement rules under the registry's vframe pass bit.
 * Invariant — virtual levels materialize outermost-first before any escaping PYTHON, DRAINS, or FRAME row.
 * Excludes frame-model home tracking and snapshot construction, which live in state.c.
 */

/* Virtual frame placement and derivation rules (pyjit/design/jit.md;
 * Python/jit/trace/passes/pass.c):
 *
 * The push of an exact call that the trace inlines (frame.Allocate in
 * frame.PushExact or frame.PushBoundExact) builds no frame: the callee's
 * level in the frame model (Python/jit/trace/state.c) is virtual.  Its
 * pointer is a marker (VFRAME), its arguments are dirty homes, and its
 * function is an owner the level holds.  A snapshot lists a virtual level
 * with no pointer and its function as a home (_PyTRACE_SLOT_FUNC); an exit
 * builds its frame with _PyFrame_Materialize (Python/jit/trace/exit.c).
 *
 * How each field of a virtual frame derives is declared on the Frame
 * layout's fields (`virtual(...)`, lib/layouts.rop), and _PyJit_Fields
 * carries it.  The rules here read only that declaration and the rows'
 * declared writes:
 * - a store of the push or of the enter's links to a field declared
 *   caller, depth, code, via, zero or link is the materialization's, and is
 *   dropped; one of the function records the level's function; one of the
 *   homes is the frame model's (an argument);
 * - a row whose writes are all of the virtual frame it is passed
 *   (writes_through) and are all derived (frame.PushHead, frame.InitImage)
 *   is dropped;
 * - a load of a field folds by its derivation, and one of the thread's
 *   arena top (`arena`) counts the virtual frames' sizes, so that the
 *   frame.Space guard of a push tests room for the whole chain;
 * - a row of cases that declares `virtual(case)` (frame.Unobserved) takes
 *   that case on a virtual frame;
 * - the retiring row of a return (its dead_frame operand) is the frame
 *   model's virtual retirement (state.c).
 * Any other use of a virtual frame is an escape.
 *
 * Placement (the registry's vframe bit): the levels materialize, outermost
 * first, before the first row that escapes: a row of class PYTHON, DRAINS
 * or FRAME (_PyTraceState_BeforeCall), a row that takes a virtual frame
 * that no rule above folds, and a read of a free variable, which the image
 * copies from the closure.  own.Close, the IR's release, is DRAINS but
 * needs no frame: its deallocations run C only and queue their finalizers.
 * frame.Materialize builds the frame, the trace writes the caller's links
 * after it, and the innermost frame becomes current.  With the bit off,
 * every level materializes before its callee's first word (after its start
 * and entry poll). */

#include "Python.h"
#include "pycore_ceval.h"         // _PyEval_StaticWords
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject
#include "jit_trace.h"         // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#include "build.h"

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
