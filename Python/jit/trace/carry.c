/*
 * Pre-emission carry analysis (_PyTraceCarry_Analyze) over a closed
 * _PyTraceLog for loop.c. Walks the log into a scratch _PyJitIR using
 * expand.c and state.c so emit-time folding and facts decide final
 * representations and kinds without duplicating template semantics.
 *
 * Identifies which root-frame homes are read before written, which written
 * homes require loop-carried phis, which slots end NULL (cleared), and
 * pre-existing side-trace frame state before retirement. Final trace IR
 * emission and loop peeling live in loop.c.
 */

#include "Python.h"

#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "jit_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#define PYJIT_ALLOW_TRACE_BUILD_IMPL 1
#include "build_impl.h"

/* A pre-existing frame's home that the walk reads before the trace has a
 * value for it: loaded where it is first read, as an owner (which homes the
 * emission carries as owned is what the analysis finds out) */
static _PyJitRef
first_read(compiler *c, int lev, int slot, int tag)
{
    carry_level *cl = &c->lp.carry.lv[lev];
    cl->read_first[slot] = 1;
    if (cl->tag[slot] == 0) {
        cl->tag[slot] = (uint8_t)tag;
    }
    uint32_t word = c->w.entry != NULL ? c->w.entry->word : c->lp.start;
    return _PyTraceState_LoadHomeOf(c, lev, slot, cl->tag[slot], 1, word);
}

/* Snapshot the written/cleared/tag state of a pre-existing inlined level
 * right before it retires (before a subsequent call can reuse its slot in
 * frame_state.lv[]) */
static void
retire_carry(compiler *c, int lev)
{
    carry_level *cl = &c->lp.carry.lv[lev];
    PyCodeObject *code = _PyTraceState_LevelCode(c, lev);
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    for (int slot = 0; slot < cl->nslots; slot++) {
        cl->written[slot] = (uint8_t)_PyTraceState_LevelWritten(c, lev, slot);
        _PyJitRef h = _PyTraceState_LevelHome(c, lev, slot);
        if (!cl->written[slot] || h == _PyJIT_NO_REF) {
            continue;
        }
        cl->cleared[slot] = !cl->read_first[slot] && slot >= _PyCode_IRFixed(code);
        cl->back_rep[slot] = sp.ins[h].rep;
    }
}

/* A backedge word: only the loop's closing at its header */
static int
closes(compiler *c, int last)
{
    if (last && !c->lp.side && c->w.next != c->log->header) {
        return refuse(c, "the loop does not close at its header");
    }
    return 0;
}

static int
no_poll(compiler *c)
{
    (void)c;
    return 0;
}

static const walk_rules carry_rules = {
    .entry_read = first_read,
    .level_retire = retire_carry,
    .backedge = closes,
    .callee_start = no_poll,
};

int
_PyTraceCarry_Analyze(compiler *c)
{
    _PyJitIR *ir = _PyJitIR_New(c->zone, 0);
    c->em = ir == NULL ? NULL : _PyTraceEmit_New(ir, _PyTraceOpt_Passes());
    if (c->em == NULL) {
        return refuse(c, "no memory");
    }
    c->ir = ir;
    c->rules = &carry_rules;
    _PyTraceState_Begin(c);
    c->thread = emit_node(c, _PyJitB_core_Thread(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF,
                          _PyJIT_NO_SNAP);
    _PyTraceState_SetRootFrame(c, emit_node(c, _PyJitB_core_Frame(), _PyJIT_REP_NONE, 0,
                                            _PyJIT_NO_REF, _PyJIT_NO_SNAP));
    if (_PyTraceState_EnterSideFrames(c) < 0 || _PyTraceLoop_Walk(c) < 0) {
        return -1;
    }
    if (c->act.depth != 0) {
        return refuse(c, "the trace did not return to the root frame");
    }
    carry_result *carry = &c->lp.carry;
    carry_level *root = &carry->lv[0];
    JitInsSpan sp = _PyJitIR_Span(ir);
    for (int slot = 0; slot < root->nslots; slot++) {
        root->written[slot] = (uint8_t)_PyTraceState_RootWritten(c, slot);
        root->flushed_nonzero[slot] = (uint8_t)_PyTraceState_RootFlushedNonZero(c, slot);
        _PyJitRef h = _PyTraceState_Home(c, slot);
        if (!root->written[slot] || h == _PyJIT_NO_REF) {
            continue;
        }
        /* A loop's slot that is NULL at the iteration's end is cleared at the
           header; for fixed slots (< nfixed, including user locals and the
           frame's discard slot), emit_entry() guards slot == NULL once before
           trace.Loop so another path entering the header with a live owner
           cannot leak or be clobbered.  A side trace carries nothing round a
           loop; only a temporary (>= nfixed) it writes before it reads is
           guaranteed dead (NULL) at its start. */
        root->cleared[slot] = c->lp.side
            ? (!root->read_first[slot] && slot >= _PyCode_IRFixed(c->act.code))
            : (is_const(c, h) && sp.ins[h].rep == _PyJIT_REP_WORD &&
               const_value(c, h) == 0);
        /* A loop home written before it is read has no logged tag: its entry
           is guarded with the kind of the value the iteration leaves there,
           so that the phi has one kind round the loop.  A side trace has no
           phi, and the slot may hold NULL (e.g. an unassigned local or return
           slot) or a different type at entry. */
        if (!c->lp.side && root->tag[slot] == 0) {
            root->tag[slot] = kind_tag(home_kind(c, h));
        }
        root->back_rep[slot] = sp.ins[h].rep;
    }
    carry->flushes = _PyTraceState_Flushes(c) > 0;
    carry->length = sp.n;
    return 0;
}

#endif
