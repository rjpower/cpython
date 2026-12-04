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

/* A pre-existing frame's home that the walk reads before the trace has a
 * value for it: loaded where it is first read, as an owner (which homes the
 * emission carries as owned is what the analysis finds out) */
static _PyTraceRef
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
    for (int slot = 0; slot < cl->nslots; slot++) {
        cl->written[slot] = (uint8_t)_PyTraceState_LevelWritten(c, lev, slot);
        _PyTraceRef h = _PyTraceState_LevelHome(c, lev, slot);
        if (!cl->written[slot] || h == _PyTRACE_NO_REF) {
            continue;
        }
        cl->cleared[slot] = !cl->read_first[slot] && slot >= _PyCode_IRFixed(code);
        cl->back_rep[slot] = c->ir->ins[h].rep;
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
    if (_PyTraceState_EnterSideFrames(c) < 0 || _PyTraceLoop_Walk(c) < 0) {
        return -1;
    }
    if (c->act.depth != 0) {
        return refuse(c, "the trace did not return to the root frame");
    }
    carry_result *carry = &c->lp.carry;
    carry_level *root = &carry->lv[0];
    for (int slot = 0; slot < root->nslots; slot++) {
        root->written[slot] = (uint8_t)_PyTraceState_RootWritten(c, slot);
        _PyTraceRef h = _PyTraceState_Home(c, slot);
        if (!root->written[slot] || h == _PyTRACE_NO_REF) {
            continue;
        }
        /* A loop's temporary that is NULL at the iteration's end is NULL at
           the header.  A side trace carries nothing round a loop; a
           temporary it writes before it reads is dead at its start, and a
           dead temporary is NULL (a word writes a temporary without closing
           it) */
        root->cleared[slot] = c->lp.side
            ? !root->read_first[slot] && slot >= _PyCode_IRFixed(c->act.code)
            : is_const(c, h) && ir->ins[h].rep == _PyTRACE_REP_WORD && const_value(c, h) == 0;
        /* A loop home written before it is read has no logged tag: its entry
           is guarded with the kind of the value the iteration leaves there,
           so that the phi has one kind round the loop.  A side trace has no
           phi, and the slot may hold NULL (e.g. an unassigned local or return
           slot) or a different type at entry. */
        if (!c->lp.side && root->tag[slot] == 0) {
            root->tag[slot] = kind_tag(home_kind(c, h));
        }
        root->back_rep[slot] = ir->ins[h].rep;
    }
    carry->flushes = _PyTraceState_Flushes(c) > 0;
    carry->length = ir->nins;
    return 0;
}

#endif
