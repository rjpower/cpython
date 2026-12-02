/* The carry analysis of a path log (pyjit/design/jit.md §6.3, §6.8).

   Before the log compiler emits a loop it needs to know what one iteration
   does to the root frame's homes: which it reads before it writes them
   (the entry loads them and guards their logged kinds), which it writes
   (each is carried by a phi whose entry value takes the home's count),
   which it leaves NULL (a temporary, with no phi), and in which rep it
   leaves each written home (an unboxed rep there selects an unboxed phi).
   A side trace needs the same, without the loop.  It also needs whether
   the iteration flushes, and the iteration's length, which decides whether
   the loop is peeled.

   The analysis walks the log with the log compiler's own expansion, into a
   scratch trace that is then dropped.  The rep and the kind that an
   iteration leaves in a home are values the expansion makes, with the
   emitter's folding and facts (a float add leaves an unboxed double, an
   extern a word), so only the expansion decides them; an analysis of the
   log alone would restate each template's effect on homes, a second
   statement of the semantics.  The walk's rules (walk_rules) are the
   analysis's: a root slot the trace has not touched is loaded where the
   iteration first reads it, which records the read and its logged tag; no
   loop is closed and no poll is emitted, since a poll would change the
   facts and the length.  The rest comes from the frame model after the
   walk: the homes the trace wrote and their values at the end.

   When representation selection is a pass, phis can be words and that pass
   unboxes them; the rep then leaves this analysis, which can become one of
   the log alone over declared home effects. */

#include "Python.h"

#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "pycore_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)

#include "trace_build.h"

/* A root home the iteration reads before the trace has a value for it:
 * loaded where the iteration first reads it, as an owner (which homes the
 * emission carries in owned phis is what the analysis finds out) */
static _PyTraceRef
first_read(compiler *c, int slot, int tag)
{
    carry_result *carry = &c->lp.carry;
    carry->read_first[slot] = 1;
    if (carry->tag[slot] == 0) {
        carry->tag[slot] = (uint8_t)tag;
    }
    return _PyTraceState_LoadHome(c, slot, carry->tag[slot], 1, c->lp.start);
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
    .root_read = first_read,
    .backedge = closes,
    .callee_start = no_poll,
};

int
_PyTraceCarry_Analyze(compiler *c)
{
    _PyTraceIR *ir = _PyTraceIR_New(c->zone, 0);
    c->em = ir == NULL ? NULL : _PyTraceEmit_New(ir, _PyTraceOpt_Passes());
    if (c->em == NULL) {
        return refuse(c, "no memory");
    }
    c->ir = ir;
    c->rules = &carry_rules;
    _PyTraceState_Begin(c);
    c->thread = emit_node(c, _PyTraceB_trace_Thread(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                          _PyTRACE_NO_SNAP);
    _PyTraceState_SetRootFrame(c, emit_node(c, _PyTraceB_trace_Frame(), _PyTRACE_REP_NONE, 0,
                                            _PyTRACE_NO_REF, _PyTRACE_NO_SNAP));
    if (_PyTraceLoop_Walk(c) < 0) {
        return -1;
    }
    carry_result *carry = &c->lp.carry;
    for (int slot = 0; slot < c->act.nslots; slot++) {
        carry->written[slot] = (uint8_t)_PyTraceState_RootWritten(c, slot);
        _PyTraceRef h = _PyTraceState_Home(c, slot);
        if (!carry->written[slot] || h == _PyTRACE_NO_REF) {
            continue;
        }
        /* A loop's temporary that is NULL at the iteration's end is NULL at
           the header.  A side trace carries nothing round a loop; a
           temporary it writes before it reads is dead at its start, and a
           dead temporary is NULL (a word writes a temporary without closing
           it) */
        carry->cleared[slot] = c->lp.side
            ? !carry->read_first[slot] && slot >= _PyCode_IRFixed(c->act.code)
            : is_const(c, h) && ir->ins[h].rep == _PyTRACE_REP_WORD && const_value(c, h) == 0;
        /* A home the iteration writes before it reads it has no logged tag:
           its entry is guarded with the kind of the value the iteration
           leaves there, so that the phi has one kind round the loop */
        if (carry->tag[slot] == 0) {
            carry->tag[slot] = kind_tag(home_kind(c, h));
        }
        carry->back_rep[slot] = ir->ins[h].rep;
    }
    carry->flushes = _PyTraceState_Flushes(c) > 0;
    carry->length = ir->nins;
    return 0;
}

#endif
