/* Virtual frames: the placement of an inlined callee's frame (pyjit/design/
   jit.md; the registry's "vframe" row, Python/trace_pass.c).

   The push of an exact call that the trace inlines (frame.Allocate in
   frame.PushExact or frame.PushBoundExact) builds no frame: the callee's
   level in the frame model (Python/trace_state.c) is virtual.  Its pointer
   is a marker (VFRAME), its arguments are dirty homes and its function an
   owner the level holds.  A snapshot lists a virtual level with no pointer
   and its function as a home (_PyTRACE_SLOT_FUNC); an exit builds its frame
   with _PyFrame_Materialize (Python/trace_exit.c).

   How each field of a virtual frame derives is declared on the Frame
   layout's fields (`virtual(...)`, lib/layouts.rop), and _PyTrace_Fields
   carries it.  The rules here read only that declaration and the rows'
   declared writes:
   - a store of the push or of the enter's links to a field declared
     caller, depth, code, via, zero or link is the materialization's, and is
     dropped; one of the function records the level's function; one of the
     homes is the frame model's (an argument);
   - a row whose writes are all of the virtual frame it is passed
     (writes_through) and are all derived (frame.PushHead, frame.InitImage)
     is dropped;
   - a load of a field folds by its derivation.
   Any other use of a virtual frame refuses the trace.

   Placement: the levels materialize, outermost first, before the first
   word of the callee's body (after its start and its entry poll, whose
   snapshot is virtual).  frame.Materialize builds the frame, the trace
   writes the caller's links after it, and the innermost frame becomes
   current. */

#include "Python.h"
#include "pycore_ceval.h"         // _PyEval_StaticWords
#include "pycore_trace.h"         // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)

#include "trace_build.h"

static int
derived(uint8_t derive)
{
    return derive != _PyTRACE_DERIVE_NONE && derive != _PyTRACE_DERIVE_ESCAPE;
}

int
_PyTraceVFrame_Derived(int op, int arg)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
    if (info->writes_through != arg || info->reentry != _PyTRACE_REENTRY_NONE ||
        info->ncases != 1 || info->cases[0] != _PyTRACE_REP_NONE) {
        return 0;
    }
    for (int f = 0; f < _PyTRACE_FIELD_COUNT; f++) {
        if ((info->writes[f / 64] >> (f % 64)) & 1 && !derived(_PyTrace_Fields[f].derive)) {
            return 0;
        }
    }
    return 1;
}

/* The level whose marker r is */
static int
vframe_level(_PyTraceRef r)
{
    return (int)(r - VFRAME(0));
}

/* A load of field from virtual frame obj, by its derivation */
static int
load_rule(compiler *c, const _PyTraceTplOp *op, _PyTraceRef obj, _PyTraceRef *r)
{
    int field = op->aux;
    int d = vframe_level(obj);
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[field];
    if (d != c->act.depth) {
        return refuse(c, "a load of %s of a virtual frame that is not the innermost", f->name);
    }
    switch (f->derive) {
        case _PyTRACE_DERIVE_CALLER:
            *r = _PyTraceState_LevelFrame(c, d - 1);
            break;
        case _PyTRACE_DERIVE_CODE:
            *r = konst(c, op->rep, (int64_t)(uintptr_t)c->act.code);
            break;
        case _PyTRACE_DERIVE_ZERO:
            *r = konst(c, op->rep, 0);
            break;
        case _PyTRACE_DERIVE_DEPTH: {
            _PyTraceRef caller = _PyTraceState_LevelFrame(c, d - 1);
            _PyTraceRef depth = emit_node(
                c, _PyTraceB_obj_LoadField(caller, _PyTRACE_NO_REF, _PyTRACE_FIELD_Frame_depth,
                                           0),
                _PyTRACE_REP_I64, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
            *r = emit_node(c, _PyTraceB_arith_Add(depth, konst(c, _PyTRACE_REP_I64, 1)),
                           _PyTRACE_REP_I64, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF,
                           _PyTRACE_NO_SNAP);
            break;
        }
        default:
            return refuse(c, "a load of %s of a virtual frame", f->name);
    }
    return failed(c) ? -1 : 1;
}

/* A store of field to obj, or of value: the push's header and the enter's
 * links when the frame is virtual */
static int
store_rule(compiler *c, const _PyTraceTplOp *op, _PyTraceRef obj, _PyTraceRef value)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[op->aux];
    _PyTraceRef push = _PyTraceState_PushFrame(c);
    int linking = is_vframe(push) && obj == c->act.frame;
    if (!is_vframe(obj) && !is_vframe(value) && !(linking && f->derive == _PyTRACE_DERIVE_LINK)) {
        return 0;
    }
    if (is_vframe(obj) && f->derive == _PyTRACE_DERIVE_HOMES && obj == push) {
        /* An argument: the frame model's (_PyTraceState_FrameRule) */
        return 0;
    }
    if (is_vframe(obj) && f->derive == _PyTRACE_DERIVE_FUNCTION && obj == push) {
        return _PyTraceState_PushFunction(c, value) < 0 ? -1 : 1;
    }
    if (is_vframe(value) ? f->derive != _PyTRACE_DERIVE_LINK
                         : !derived(f->derive) || f->derive == _PyTRACE_DERIVE_HOMES ||
                           f->derive == _PyTRACE_DERIVE_FUNCTION) {
        return refuse(c, "a store of %s %s a virtual frame", f->name,
                      is_vframe(value) ? "of" : "to");
    }
    /* The materialization writes it */
    return 1;
}

int
_PyTraceVFrame_Rule(compiler *c, const _PyTraceTplOp *op, _PyTraceRef *args, int n,
                    int64_t imm, _PyTraceRef *r)
{
    (void)imm;
    if (op->op == _PyTRACE_OP_frame_Allocate && c->w.inlining) {
        *r = _PyTraceState_VirtualPush(c);
        return 1;
    }
    if (is_field_op(op->op)) {
        if (op->op == _PyTRACE_OP_obj_LoadField) {
            return is_vframe(args[0]) ? load_rule(c, op, args[0], r) : 0;
        }
        return store_rule(c, op, args[0], args[n - 1]);
    }
    for (int i = 0; i < n; i++) {
        if (!is_vframe(args[i])) {
            continue;
        }
        if (_PyTraceVFrame_Derived(op->op, i + 1)) {
            return 1;
        }
        return refuse(c, "%s takes a virtual frame", _PyTrace_Ops[op->op].name);
    }
    return 0;
}

/* Every virtual level, outermost first, then the innermost frame current */
static int
materialize(compiler *c)
{
    int any = 0;
    for (int d = 1; d <= c->act.depth; d++) {
        if (_PyTraceState_Virtual(c, d)) {
            if (_PyTraceState_MaterializeLevel(c, d) < 0) {
                return -1;
            }
            any = 1;
        }
    }
    if (any) {
        emit_node(c, _PyTraceB_obj_StoreField(c->thread, _PyTRACE_NO_REF, c->act.frame,
                                              _PyTRACE_FIELD_Thread_current_frame, 0),
                  _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
    }
    return failed(c) ? -1 : 0;
}

int
_PyTraceVFrame_BeforeWord(compiler *c)
{
    if (c->act.depth == 0 || !_PyTraceState_Virtual(c, c->act.depth)) {
        return 0;
    }
    return materialize(c);
}

#endif
