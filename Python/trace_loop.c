/* The log compiler's loops and driver (pyjit/design/jit.md §6.3).

   A closed log lists the words that one iteration of a loop ran, each with
   the arm that ran it, the word it went to, its case trail and the facts of
   the operands its guards test (Python/trace_record.c).  The compiler
   expands each word's template (Python/generated_trace_templates.h, which
   Tools/cases_generator/rop_templates.py writes from the arm's own .rop
   body) with abstract values.  An op whose operands are constants folds; a
   test whose facts the trace knows folds; every other op becomes a trace
   instruction (Include/internal/pycore_trace_ir.h).  At each case edge the
   compiler follows the edge the log took, and the edges it did not take
   become guards whose snapshot resumes before the word.

   A loop compiles in two walks of the log.  The first finds the homes that
   the iteration reads before it writes them and the homes it writes.  The
   second loads those homes and guards their logged kinds, expands the
   iteration once (the peeled iteration), gives each written home's value
   the phi's rep and kind as the backedge does, emits trace.Loop with a phi
   for each written home, expands the iteration again, and closes the loop
   at the backedge word with trace.PollGuard.  The emitter's tables carry
   across trace.Loop, so the loop's instructions that the peeled iteration
   already computed, invariantly, are not emitted again: the loop keeps only
   what varies (jit.md 6.8, LuaJIT's loop optimization).  A loop whose
   iteration is longer than _PyTRACE_PEEL_MAX_INS, or compiled without the
   peel pass, is not peeled: trace.Loop and its phis follow the loads.

   A side trace's log (jit.md 6.11) starts at its parent's exit word and
   ends where the next word is the root's header.  It compiles in the same
   two walks with no loop: the homes are loaded and their kinds guarded at
   the start (the log's entry facts are not folded: the exit drains
   finalizers after it writes the homes); the written homes are dirty from
   there on; every
   backedge in the log is a poll; and the trace ends with trace.Link, whose
   snapshot resumes before the header, where the manager links it to the
   root.

   Ownership of the loop-carried homes: the phi's entry value takes the
   home's ownership, and the frame's slot is dirty from the header on,
   exactly as the backend's dirty-home invariant states (pycore_trace_ir.h).
   Every snapshot in the loop writes each dirty home with its current value,
   so an exit taken before the iteration writes a home stores the entry
   value back, and the home keeps its one count.

   Tracing is compiled out where recording is (the free-threaded build) and
   where the baseline JIT is not supported. */

#include "Python.h"
#include "pycore_initconfig.h"    // _Py_get_xoption()
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "pycore_pystate.h"        // _PyInterpreterState_GET()

#include <stdio.h>
#include <wchar.h>

#include "pycore_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#include "trace_build.h"

/* The longest iteration, in the carry analysis's instructions, that a loop
 * peels.  Peeling doubles a root trace's code (1.8x over the 29 kernels'
 * roots); the loop's own copy does not grow.  The largest root, nbody's
 * advance loop (3013 instructions after the passes unpeeled, 51 KB of code),
 * peels to 97 KB; the cap admits it and bounds the prefix that runs once per
 * entry at about twice that */
#define _PyTRACE_PEEL_MAX_INS 4000

/* Whether a loop-carried home's phi is of an unboxed rep: its word is of
 * that rep's kind at the entry and the iteration leaves a value of that rep
 * in it (jit.md 4.6); the rep, or NULL for a word phi */
static const _PyTraceRepInfo *
phi_rep(compiler *c, int slot)
{
    const carry_level *root = &c->lp.carry.lv[0];
    const _PyTraceRepInfo *ri = _PyTraceIR_RepOfKind(tag_kind(root->tag[slot]));
    return ri != NULL && root->back_rep[slot] == ri->rep ? ri : NULL;
}

/* At the peeled iteration's end: the value each loop-carried home takes
 * into its phi (in c->lp.phi until the phis exist), in the phi's rep and with
 * the kind the entry guarded, as the backedge converts a back value */
static int
carry_entries(compiler *c)
{
    const carry_level *root = &c->lp.carry.lv[0];
    for (int slot = 0; slot < c->act.nslots; slot++) {
        c->lp.phi[slot] = _PyTRACE_NO_REF;
        if (!root->written[slot] || root->cleared[slot]) {
            continue;
        }
        _PyTraceRef v = _PyTraceState_Home(c, slot);
        const _PyTraceRepInfo *ri = phi_rep(c, slot);
        if (ri != NULL) {
            if (c->ir->ins[v].rep == _PyTRACE_REP_WORD) {
                if (kind_of(c, v) != ri->kind &&
                    _PyTraceExpand_KindGuard(c, v, ri->kind, c->w.entry->word) < 0) {
                    return -1;
                }
                v = emit_pure(c, ri->unbox, _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, 0, 0, &v, 1);
            }
            if (failed(c)) {
                return -1;
            }
            if (c->ir->ins[v].rep != ri->rep) {
                return refuse(c, "slot %d's value at the peeled iteration's end is not of "
                              "its phi's rep", slot);
            }
            c->lp.phi[slot] = v;
            continue;
        }
        v = word_of(c, v);
        int kind = tag_kind(root->tag[slot]);
        if (kind != _PyTRACE_KIND_ANY && kind_of(c, v) != kind &&
            _PyTraceExpand_KindGuard(c, v, kind, c->w.entry->word) < 0) {
            return -1;
        }
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, v) && c->ir->ins[v].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "slot %d carries a borrow into the loop", slot);
        }
        c->lp.phi[slot] = v;
    }
    return 0;
}

/* The backedge word: the loop's poll (trace.PollGuard) and, at the log's
 * end, the phis' backedge values with the kind guards they need, or at the
 * peeled iteration's end their entry values */
static int
expand_backedge(compiler *c, int last)
{
    if (!last || c->lp.side) {
        uint16_t snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, c->w.entry->word);
        emit_node(c, _PyTraceB_trace_PollGuard(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
        return failed(c) ? -1 : 0;
    }
    if (c->w.next != c->log->header) {
        return refuse(c, "the loop does not close at its header");
    }
    for (int slot = 0; slot < c->act.nslots; slot++) {
        _PyTraceRef h = _PyTraceState_Home(c, slot);
        if (c->lp.carry.lv[0].cleared[slot] && !(is_const(c, h) && const_value(c, h) == 0)) {
            return refuse(c, "slot %d is not NULL at the iteration's end", slot);
        }
    }
    if (c->lp.peeling) {
        if (carry_entries(c) < 0) {
            return -1;
        }
        uint16_t snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, c->w.entry->word);
        emit_node(c, _PyTraceB_trace_PollGuard(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
        return failed(c) ? -1 : 0;
    }
    for (int slot = 0; slot < c->act.nslots; slot++) {
        _PyTraceRef phi = c->lp.phi[slot];
        if (phi == _PyTRACE_NO_REF) {
            continue;
        }
        _PyTraceRef back = _PyTraceState_Home(c, slot);
        const _PyTraceRepInfo *ri = _PyTraceIR_RepInfo(c->ir->ins[phi].rep);
        if (ri != NULL) {
            /* An unboxed phi: a word back value (a home a flush
             * committed, or one written with a word of another producer)
             * is guarded to the rep's kind and unboxed */
            if (c->ir->ins[back].rep == _PyTRACE_REP_WORD) {
                if (kind_of(c, back) != ri->kind &&
                    _PyTraceExpand_KindGuard(c, back, ri->kind, c->w.entry->word) < 0) {
                    return -1;
                }
                back = emit_pure(c, ri->unbox, _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, 0, 0,
                                 &back, 1);
            }
            if (failed(c)) {
                return -1;
            }
            if (c->ir->ins[back].rep != ri->rep) {
                return refuse(c, "slot %d's value at the backedge is not of its phi's rep",
                              slot);
            }
            _PyTraceIR_SetPhiBack(c->ir, phi, back);
            continue;
        }
        back = word_of(c, back);
        /* kind_guard emits, which may move c->ir->ins: read the phi first.
         * The phi's kind is what holds at the loop's head, its entry
         * value's tag class */
        uint8_t phi_kind = (uint8_t)_PyTraceFacts_Kind(_PyTraceEmit_Facts(c->em), phi, phi + 1);
        uint8_t phi_own = c->ir->ins[phi].own;
        if (phi_kind != _PyTRACE_KIND_ANY && kind_of(c, back) != phi_kind) {
            if (_PyTraceExpand_KindGuard(c, back, phi_kind, c->w.entry->word) < 0) {
                return -1;
            }
        }
        if (phi_own == _PyTRACE_OWN_OWNED && !uncounted(c, back) &&
            c->ir->ins[back].own != _PyTRACE_OWN_OWNED) {
            return refuse(c, "slot %d carries a borrow round the loop", slot);
        }
        _PyTraceIR_SetPhiBack(c->ir, phi, back);
    }
    uint16_t snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, c->w.entry->word);
    emit_node(c, _PyTraceB_trace_PollGuard(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
    return failed(c) ? -1 : 0;
}

/* Walk the log: each word's template expanded, its call inlined or run
 * residually; the loop's words and an inlined callee's start as the walk's
 * rules say */
int
_PyTraceLoop_Walk(compiler *c)
{
    const _PyTraceLog *log = c->log;
    c->w.started = 0;
    for (c->w.k = 0; c->w.k < log->nentries; c->w.k = c->w.knext) {
        c->w.entry = &log->entries[c->w.k];
        c->w.knext = c->w.k + 1;
        c->w.next = c->w.entry->next;
        c->w.tpl = NULL;
        /* An inlined return is the word's own: a guard before the next
         * word's template, or a walk that runs again, does not see it */
        c->w.returned = 0;
        if (c->w.entry->depth != c->act.depth) {
            return refuse(c, "a word of depth %d at the trace's level %d",
                          (int)c->w.entry->depth, c->act.depth);
        }
        int block;
        c->w.inlining = 0;
        int family = _PyRop_Arms[c->w.entry->arm - ROP_FIRST_HANDLER].family;
        int started = c->w.started;
        c->w.started = 0;
        if (c->act.depth > 0 &&
            (family == ROP_FAMILY_Start ||
             (family == ROP_FAMILY_Resume &&
              (c->w.entry->event == _PyTrace_EVENT_ENTER || started ||
               (c->lp.side && c->w.k == 0))))) {
            c->w.tpl = template_of(c->w.entry->arm);
            c->ir->loc = LOC(c->w.k, c->w.tpl, 0);
            /* An inlined callee's Start word, or its entry RESUME, which
             * follows the Start word unless the start skipped it */
            if (c->rules->callee_start(c) < 0 || failed(c)) {
                return -1;
            }
            c->w.started = family == ROP_FAMILY_Start;
            continue;
        }
        c->w.tpl = _PyTraceReduce_EntryTemplate(c, &block);
        if (c->w.tpl == NULL) {
            return -1;
        }
        c->ir->loc = LOC(c->w.k, c->w.tpl, 0);
        if (_PyTraceVFrame_BeforeWord(c) < 0 || _PyTraceReduce_PrepareWord(c) < 0) {
            return -1;
        }
        int status = c->w.tpl->backedge ? c->rules->backedge(c, c->w.k == log->nentries - 1)
                   : c->w.tpl->traceable && block == 0 ? _PyTraceExpand_From(c, 0)
                   : _PyTraceReduce_Residual(c, block);
        if (status < 0) {
            return -1;
        }
        if (c->w.k == log->nentries - 1 && !c->w.tpl->backedge && !c->lp.side) {
            return refuse(c, "the loop closes at a word that is not a backedge");
        }
    }
    if (c->lp.side && c->w.entry->next != log->header) {
        return refuse(c, "the side trace does not end at the root's header");
    }
    return 0;
}

/* A loop's entry: the loads and kind guards of the homes the loop reads or
 * writes, and the unbox of each home of an unboxed phi or that the loop only
 * reads */
static int
emit_entry(compiler *c)
{
    c->ir->loc = LOC_HEADER;
    c->thread = emit_node(c, _PyTraceB_trace_Thread(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                          _PyTRACE_NO_SNAP);
    _PyTraceState_SetRootFrame(c, emit_node(c, _PyTraceB_trace_Frame(), _PyTRACE_REP_NONE, 0,
                                            _PyTRACE_NO_REF, _PyTRACE_NO_SNAP));
    const carry_result *carry = &c->lp.carry;
    const carry_level *root = &carry->lv[0];
    for (int slot = 0; slot < c->act.nslots; slot++) {
        if (root->cleared[slot]) {
            /* Not loop-carried: NULL at the header as at the iteration's
             * end, with no phi.  A flush in the body may have stored a
             * value there that the iteration's end cleared in the trace
             * only: the exits store the NULL. */
            _PyTraceRef null = konst(c, _PyTRACE_REP_WORD, 0);
            _PyTraceState_SetEntryHome(c, slot, null);
            if (carry->flushes) {
                _PyTraceState_SetHome(c, slot, null);
            }
        }
        else if (root->read_first[slot] || root->written[slot]) {
            _PyTraceRef v = _PyTraceState_LoadHome(c, slot, root->tag[slot],
                                                   root->written[slot], c->lp.start);
            /* Phi selection: a loop-carried home whose word is of an
             * unboxed rep's kind at the entry, and which the iteration
             * leaves holding a value of that rep, is carried unboxed; a
             * home the loop only reads is held unboxed too.  The entry
             * converts once; a read that wants the word boxes it */
            const _PyTraceRepInfo *ri = _PyTraceIR_RepOfKind(tag_kind(root->tag[slot]));
            if (ri != NULL && (root->written[slot] ? root->back_rep[slot] == ri->rep
                                                   : root->read_first[slot])) {
                v = emit_pure(c, ri->unbox, _PyTRACE_REP_NONE, _PyTRACE_OWN_NONE, 0, 0, &v, 1);
            }
            _PyTraceState_SetEntryHome(c, slot, v);
            if (failed(c)) {
                return -1;
            }
        }
    }
    return 0;
}

/* trace.Loop and a phi per loop-carried home, whose entry value is the
 * home's value (phis: the peeled iteration's, in c->lp.phi): it takes the
 * home's count, and the slot is dirty from here on (the backedge value
 * replaces the second operand) */
static int
emit_header(compiler *c, int peeled)
{
    c->ir->loc = LOC_HEADER;
    emit_node(c, _PyTraceB_trace_Loop(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
              _PyTRACE_NO_SNAP);
    const carry_result *carry = &c->lp.carry;
    const carry_level *root = &carry->lv[0];
    for (int slot = 0; slot < c->act.nslots; slot++) {
        if (root->cleared[slot] && carry->flushes) {
            /* NULL at the header, and dirty there: the backedge comes from
             * an iteration whose flush may have stored a value in the slot
             * that its end cleared in the trace only */
            _PyTraceState_SetHome(c, slot, _PyTraceState_Home(c, slot));
        }
        if (!root->written[slot] || root->cleared[slot]) {
            continue;
        }
        _PyTraceRef v = peeled ? c->lp.phi[slot] : _PyTraceState_Home(c, slot);
        const _PyTraceIns *e = &c->ir->ins[v];
        /* A word phi owns its word unless its kind, the one fact it
         * carries, is an inline number's (as the kind guard makes the entry
         * load uncounted) */
        uint8_t own = e->own;
        if (e->rep == _PyTRACE_REP_WORD) {
            int kind = kind_of(c, v);
            own = kind == _PyTRACE_KIND_INT || kind == _PyTRACE_KIND_FLOAT ||
                  kind == _PyTRACE_KIND_INDEX ? _PyTRACE_OWN_UNCOUNTED : _PyTRACE_OWN_OWNED;
        }
        /* A double phi claims not NaN, which its entry's unbox and its
         * back value's FloatWord guard prove (the verifier checks both) */
        _PyTraceRef phi = emit_node(c, _PyTraceB_trace_Phi(v, v, e->rep == _PyTRACE_REP_F64),
                                    e->rep, own, _PyTRACE_NO_REF, _PyTRACE_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        c->lp.phi[slot] = phi;
        _PyTraceState_SetHome(c, slot, phi);
    }
    return 0;
}

/* A written home's load took the slot's count: exits write it back until
 * the trace writes the home */
static void
dirty_written(compiler *c)
{
    const carry_result *carry = &c->lp.carry;
    for (int lev = 0; lev < carry->nlevels; lev++) {
        const carry_level *cl = &carry->lv[lev];
        for (int slot = 0; slot < cl->nslots; slot++) {
            if (cl->written[slot] && !cl->cleared[slot]) {
                _PyTraceState_DirtyLevelHome(c, lev, slot);
            }
        }
    }
}

/* A loop not peeled: the entry, trace.Loop, a phi per written home, then
 * the iteration */
static int
emit_loop(compiler *c)
{
    if (emit_entry(c) < 0 || emit_header(c, 0) < 0) {
        return -1;
    }
    return _PyTraceLoop_Walk(c);
}

/* A peeled loop: the entry; the peeled iteration, from the entry's homes,
 * the written ones dirty from the start; the phis' entry values; trace.Loop
 * and the phis; the iteration again */
static int
emit_peeled(compiler *c)
{
    if (emit_entry(c) < 0) {
        return -1;
    }
    dirty_written(c);
    c->ir->peeled = 1;
    _PyTraceEmit_Peel(c->em);
    c->lp.peeling = 1;
    _PyTraceState_Peeling(c, 1);
    int status = _PyTraceLoop_Walk(c);
    c->lp.peeling = 0;
    _PyTraceState_Peeling(c, 0);
    if (status < 0 || emit_header(c, 1) < 0 || _PyTraceLoop_Walk(c) < 0) {
        return -1;
    }
    _PyTraceRef x = _PyTraceEmit_Hoisted(c->em);
    if (x != _PyTRACE_NO_REF) {
        return refuse(c, "the loop writes the field of %%%u, which it took from the "
                      "peeled iteration", (unsigned)x);
    }
    return 0;
}

/* A side log: any pre-existing inlined frames, the loads of the homes each
 * pre-existing level reads or writes, the written ones dirty from the start,
 * then the words and the link at the root's header */
static int
emit_side(compiler *c)
{
    c->ir->loc = LOC_HEADER;
    c->thread = emit_node(c, _PyTraceB_trace_Thread(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF,
                          _PyTRACE_NO_SNAP);
    _PyTraceState_SetRootFrame(c, emit_node(c, _PyTraceB_trace_Frame(), _PyTRACE_REP_NONE, 0,
                                            _PyTRACE_NO_REF, _PyTRACE_NO_SNAP));
    if (_PyTraceState_EnterSideFrames(c) < 0) {
        return -1;
    }
    const carry_result *carry = &c->lp.carry;
    for (int lev = 0; lev < carry->nlevels; lev++) {
        const carry_level *cl = &carry->lv[lev];
        for (int slot = 0; slot < cl->nslots; slot++) {
            if (cl->cleared[slot]) {
                _PyTraceState_SetLevelEntryHome(c, lev, slot, konst(c, _PyTRACE_REP_WORD, 0));
            }
            else if (cl->read_first[slot] || cl->written[slot]) {
                _PyTraceState_SetLevelEntryHome(
                    c, lev, slot,
                    _PyTraceState_LoadHomeOf(c, lev, slot, cl->tag[slot], cl->written[slot],
                                             c->lp.start));
                if (failed(c)) {
                    return -1;
                }
            }
        }
    }
    dirty_written(c);
    if (_PyTraceLoop_Walk(c) < 0) {
        return -1;
    }
    if (c->act.depth != 0) {
        return refuse(c, "the side trace did not return to the root frame");
    }
    uint16_t snap = _PyTraceState_Snapshot(c, _PyTRACE_SNAP_BEFORE, c->log->header);
    emit_node(c, _PyTraceB_trace_Link(), _PyTRACE_REP_NONE, 0, _PyTRACE_NO_REF, snap);
    return failed(c) ? -1 : 0;
}

/* The emission's walk: every pre-existing home it reads was loaded at entry */
static _PyTraceRef
entry_read(compiler *c, int lev, int slot, int tag)
{
    (void)tag;
    (void)refuse(c, "frame %d slot %d was not loaded at trace entry", lev, slot);
    return _PyTRACE_NO_REF;
}

static const walk_rules emission_rules = {
    .entry_read = entry_read,
    .level_retire = NULL,
    .backedge = expand_backedge,
    .callee_start = _PyTraceReduce_CalleeStart,
};

static int
check_log(compiler *c)
{
    const _PyTraceLog *log = c->log;
    if (log->status != _PyTrace_CLOSED) {
        return refuse(c, "the log is not closed (%s)", _PyTrace_StatusName(log->status));
    }
    if (log->nentries < 1 || log->ncodes < 1) {
        return refuse(c, "an empty log");
    }
    if (log->side) {
        if (log->side_depth > _PyTrace_MAX_DEPTH) {
            return refuse(c, "side depth %u exceeds limit", (unsigned)log->side_depth);
        }
        for (int i = 0; i < log->side_depth; i++) {
            uint8_t ci = log->side_frames[i].code;
            if (ci >= log->ncodes || log->codes[ci].code->_co_exec == NULL) {
                return refuse(c, "side frame %d has no executing code", i + 1);
            }
        }
    }
    /* The callees' entries are skipped (residual calls); a RESIDUAL entry
       names its callee's code */
    for (int k = 0; k < log->nentries; k++) {
        const _PyTraceLogEntry *e = &log->entries[k];
        if (e->depth == 0 && e->code != 0 && e->event != _PyTrace_EVENT_RESIDUAL) {
            return refuse(c, "entry %d is of code %u at depth 0", k, (unsigned)e->code);
        }
    }
    return 0;
}

int
_PyTrace_FilterMatches(PyCodeObject *code)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const PyConfig *config = &interp->config;
    char xbuf[256];
    const char *filter = NULL;
    const wchar_t *fopt = _Py_get_xoption(&config->xoptions, L"trace_filter");
    if (fopt != NULL) {
        const wchar_t *sep = wcschr(fopt, L'=');
        if (sep != NULL) {
            size_t n = 0;
            while (sep[1 + n] != L'\0' && n + 1 < sizeof(xbuf)) {
                xbuf[n] = sep[1 + n] < 128 ? (char)sep[1 + n] : '?';
                n++;
            }
            xbuf[n] = '\0';
            filter = xbuf;
        }
    }
    else {
        filter = _Py_GetEnv(config->use_environment, "PYTHON_TRACE_FILTER");
    }
    if (filter == NULL || filter[0] == '\0') {
        return 1;
    }
    if (code == NULL) {
        return 0;
    }
    PyObject *exc = PyErr_GetRaisedException();
    int matched = 0;
    if (code->co_qualname != NULL && PyUnicode_Check(code->co_qualname)) {
        const char *qname = PyUnicode_AsUTF8(code->co_qualname);
        if (qname != NULL && strstr(qname, filter) != NULL) {
            matched = 1;
        }
        else {
            PyErr_Clear();
        }
    }
    if (!matched && code->co_name != NULL && PyUnicode_Check(code->co_name)) {
        const char *name = PyUnicode_AsUTF8(code->co_name);
        if (name != NULL && strstr(name, filter) != NULL) {
            matched = 1;
        }
        else {
            PyErr_Clear();
        }
    }
    PyErr_SetRaisedException(exc);
    return matched;
}

/* The whole-trace passes on the emitted trace, then the verifier
 * (Python/trace_pass.c).  An assert build verifies after emission and
 * after each pass, so that a refusal names the emitter or the pass. */
static int
optimize(_PyTraceIR **ir, char *why, size_t size)
{
    /* -X trace_dump=passes: the trace after emission and each pass */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const wchar_t *opt = _Py_get_xoption(&interp->config.xoptions, L"trace_dump");
    PyCodeObject *root = (*ir)->ncodes > 0 ? (PyCodeObject *)(*ir)->codes[0] : NULL;
    FILE *dump = (opt != NULL && wcscmp(opt, L"trace_dump=passes") == 0 &&
                  _PyTrace_FilterMatches(root)) ? stderr : NULL;
    if (dump != NULL && root != NULL && root->co_qualname != NULL &&
        PyUnicode_Check(root->co_qualname)) {
        PyObject *exc = PyErr_GetRaisedException();
        const char *qname = PyUnicode_AsUTF8(root->co_qualname);
        if (qname != NULL) {
            fprintf(dump, "=== trace passes: %s ===\n", qname);
        }
        else {
            PyErr_Clear();
        }
        PyErr_SetRaisedException(exc);
    }
    _PyTraceOptStats stats = (*ir)->opt;
    if (_PyTracePasses_Run(ir, _PyTraceOpt_Passes(), &stats, dump, why, size) < 0) {
        return -1;
    }
    (*ir)->opt = stats;
    return 0;
}

/* The log in two parts: the carry analysis (Python/trace_carry.c), then the
 * emission of the loop, the peeled loop or the side trace */
static _PyTraceIR *
compile_log(_PyTraceZone *zone, const _PyTraceLog *log, char *why, size_t size,
            const residual_plan *plan, int *refused_call)
{
    compiler c;
    memset(&c, 0, sizeof(c));
    c.zone = zone;
    c.rd.plan = plan;
    c.rd.refused_call = -1;
    c.log = log;
    c.why = why;
    c.whysize = size;
    why[0] = '\0';
    _PyTraceIR scratch_check = {0};
    c.ir = &scratch_check;  // refusals before any trace exists
    if (check_log(&c) < 0) {
        goto fail;
    }
    PyCodeObject *code = log->codes[0].code;
    if (code->_co_exec == NULL) {
        (void)refuse(&c, "the root code has no executing copy");
        goto fail;
    }
    tpl_init_consts(c.consts);
    if (log->ncallees > 0) {
        size_t bytes = (size_t)log->ncallees * sizeof(_PyFbCall);
        c.rd.callees = _PyTraceZone_AllocOwned(zone, bytes);
        if (c.rd.callees == NULL) {
            (void)refuse(&c, "no memory");
            goto fail;
        }
        memcpy(c.rd.callees, log->callees, bytes);
    }
    if (_PyTraceState_New(&c, code) < 0) {
        (void)refuse(&c, "no memory");
        goto fail;
    }
    /* Slot arrays for the loop's phis and each pre-existing frame level's
     * carry analysis (the zone's memory is zeroed) */
    size_t n = (size_t)c.act.nslots;
    c.lp.phi = _PyTraceZone_Alloc(zone, n * sizeof(_PyTraceRef) + 16);
    if (c.lp.phi == NULL) {
        (void)refuse(&c, "no memory");
        goto fail;
    }
    c.lp.carry.nlevels = log->side ? log->side_depth + 1 : 1;
    for (int lev = 0; lev < c.lp.carry.nlevels; lev++) {
        PyCodeObject *lcode = lev == 0 ? code : log->codes[log->side_frames[lev - 1].code].code;
        int lslots = _PyFrame_NumSlotsForCodeObject(lcode);
        char *lmem = _PyTraceZone_Alloc(zone, (size_t)lslots * 5 + 16);
        if (lmem == NULL) {
            (void)refuse(&c, "no memory");
            goto fail;
        }
        carry_level *cl = &c.lp.carry.lv[lev];
        cl->nslots = lslots;
        cl->read_first = (uint8_t *)lmem;
        cl->written = cl->read_first + lslots;
        cl->tag = cl->written + lslots;
        cl->cleared = cl->tag + lslots;
        cl->back_rep = cl->cleared + lslots;
    }
    c.lp.side = log->side;
    c.lp.start = log->side ? log->entries[0].word : log->header;

    if (_PyTraceCarry_Analyze(&c) < 0) {
        c.ir = &scratch_check;
        goto fail;
    }
    int peel = !c.lp.side && (_PyTraceOpt_Passes() & _PyTRACE_PASS_PEEL) &&
               c.lp.carry.length <= _PyTRACE_PEEL_MAX_INS;

    _PyTraceIR *ir = _PyTraceIR_New(zone, 0);
    c.em = ir == NULL ? NULL : _PyTraceEmit_New(ir, _PyTraceOpt_Passes());
    if (c.em == NULL) {
        c.ir = &scratch_check;
        (void)refuse(&c, "no memory");
        goto fail;
    }
    ir->callees = c.rd.callees;
    ir->ncallees = log->ncallees;
    c.ir = ir;
    c.rules = &emission_rules;
    _PyTraceState_Begin(&c);
    for (size_t i = 0; i < n; i++) {
        c.lp.phi[i] = _PyTRACE_NO_REF;
    }
    c.w.entry = NULL;
    c.w.tpl = NULL;
    uint64_t work = _PyTraceWork_Total();
    int status = c.lp.side ? emit_side(&c) : peel ? emit_peeled(&c) : emit_loop(&c);
    if (status == 0) {
        c.em->stats.emit_work = (uint32_t)(_PyTraceWork_Total() - work);
        ir->opt = c.em->stats;
        /* The guards guard() found passed are the engine's too */
        ir->opt.guards_elided = ir->nelided;
    }
    status = status < 0 ? -1 : optimize(&ir, why, size);
    if (status < 0) {
        goto fail;
    }
    ir->opt.zone_bytes = (uint32_t)zone->used;
    return ir;
fail:
    *refused_call = c.rd.refused_call;
    return NULL;
}

_PyTraceIR *
_PyTrace_CompileLog(_PyTraceZone *zone, const _PyTraceLog *log, char *why, size_t size)
{
    residual_plan plan;
    _PyTraceReduce_PlanInit(&plan);
    for (;;) {
        int refused_call = -1;
        _PyTraceIR *ir = compile_log(zone, log, why, size, &plan, &refused_call);
        if (ir != NULL || !_PyTraceReduce_Retry(&plan, refused_call)) {
            return ir;
        }
    }
}

/* ---- Dumps ------------------------------------------------------------ */

/* The macro chain of template location loc of handler's template */
static const char *
loc_chain(const _PyTraceTpl *t, int loc)
{
    return loc == 0 ? "" : _PyTrace_TplStrings[_PyTrace_TplLocs[t->locs + loc].chain];
}

int
_PyTrace_WriteTrace(FILE *out, const _PyTraceLog *log, const _PyTraceIR *ir, int full)
{
    if (fprintf(out, "pytrace-trace 1\ninstructions %u snapshots %u\n",
                (unsigned)ir->nins, (unsigned)ir->nsnaps) < 0) {
        return -1;
    }
    /* What the optimizer removed (_PyTraceOptStats) */
    const _PyTraceOptStats *o = &ir->opt;
    if (fprintf(out, "opt: folds %u cse %u loads %u forwarded %u guards %u dups %u closes %u "
                "pairs %u dead %u shared %u sunk %u hoisted %u zone %u\n", (unsigned)o->folds,
                (unsigned)o->pure_cse, (unsigned)o->loads_cse, (unsigned)o->loads_forwarded,
                (unsigned)o->guards_elided, (unsigned)o->dups, (unsigned)o->closes,
                (unsigned)o->pairs, (unsigned)o->dead, (unsigned)o->snaps_shared,
                (unsigned)o->sunk, (unsigned)o->hoisted, (unsigned)o->zone_bytes) < 0) {
        return -1;
    }
    /* The work of emission and of each whole-trace pass that ran */
    if (fprintf(out, "work: emit %u", (unsigned)o->emit_work) < 0) {
        return -1;
    }
    for (int i = 0; i < _PyTrace_NPasses && i < _PyTRACE_MAX_PASSES; i++) {
        if (o->work[i] && fprintf(out, " %s %u", _PyTrace_Passes[i].name,
                                  (unsigned)o->work[i]) < 0) {
            return -1;
        }
    }
    if (fputc('\n', out) == EOF) {
        return -1;
    }
    /* Collapsed: one line per log entry with the instructions it gave;
     * full: one line per instruction with its macro chain.  A dump without
     * memory for the facts prints no kinds. */
    _PyTraceFacts facts;
    const _PyTraceFacts *known = _PyTraceFacts_Build(&facts, ir) < 0 ? NULL : &facts;
    int rc = -1;
    int entry = -2;
    uint32_t loop = ir->nins;
    for (uint32_t j = 0; j < ir->nins; j++) {
        if (ir->ins[j].op == _PyTRACE_OP_trace_Loop) {
            loop = j;
        }
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint32_t loc = ir->locs != NULL ? ir->locs[k] : 0;
        int e = -1, l = 0;
        const _PyTraceTpl *t = NULL;
        /* The entry, trace.Loop and the phis; a peeled iteration prints by
         * its log entries */
        if (loc != LOC_HEADER && (ir->peeled || k > loop) &&
            ir->ins[k].op != _PyTRACE_OP_trace_Phi) {
            e = LOC_ENTRY(loc);
            l = LOC_MACRO(loc);
            t = LOC_TEMPLATE(loc);
        }
        if (e != entry || full) {
            if (k && fputc('\n', out) == EOF) {
                goto done;
            }
            if (e < 0) {
                if (fprintf(out, "  entry:") < 0) {
                    goto done;
                }
            }
            else {
                const _PyTraceLogEntry *le = &log->entries[e];
                const char *arm = _PyRop_Arms[le->arm - ROP_FIRST_HANDLER].name;
                /* A generic arm expands the candidate the facts admit */
                int as = strcmp(t->name, arm) != 0;
                if (fprintf(out, "  e%d w%u py.%s%s%s:", e, (unsigned)le->word, arm,
                            as ? " as " : "", as ? t->name : "") < 0) {
                    goto done;
                }
                if (full && l && fprintf(out, " (%s)", loc_chain(t, l)) < 0) {
                    goto done;
                }
            }
            entry = e;
        }
        else if (fputc(';', out) == EOF) {
            goto done;
        }
        if (fputc(' ', out) == EOF || _PyTraceIR_WriteIns(out, ir, known, k) < 0) {
            goto done;
        }
    }
    rc = fputc('\n', out) == EOF ? -1 : 0;
done:
    return rc;
}
#endif
