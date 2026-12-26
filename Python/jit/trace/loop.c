/*
 * Log compiler entry point (_PyTrace_CompileLog), log walker
 * (_PyTraceLoop_Walk), and trace IR printer (_PyTrace_WriteTrace).
 *
 * Turns a closed _PyTraceLog from record.c into optimized _PyJitIR by
 * running carry analysis (carry.c), loading entry homes, optionally
 * emitting a peeled prefix iteration, emitting trace.Loop and trace.Phi
 * nodes, lowering the steady loop body via expand.c, closing with
 * trace.PollGuard (or trace.Link for side traces), and running
 * _PyTracePasses_Run(). Loop-carried phi entry values take ownership of
 * dirty loop homes. Peeling thresholds live in policy.c.
 */

#include "Python.h"
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "jit_log.h"       // _PyJitLog_*, JIT_LOG_CONT()
#include "jit_annot.h"     // _PyJitAnnot_Enabled()

#include <stdio.h>

#include "jit_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#define PYJIT_ALLOW_TRACE_BUILD_IMPL 1
#include "build_impl.h"

/* Peeling eligibility and length caps are owned by Python/jit/trace/policy.c
 * (_PyTracePolicy_ShouldPeel). */

/* Whether a loop-carried home's phi is of an unboxed rep: its word is of
 * that rep's kind at the entry and the iteration leaves a value of that rep
 * in it (jit.md 4.6); the rep, or NULL for a word phi */
static const _PyJitRepInfo *
phi_rep(compiler *c, int slot)
{
    const carry_level *root = &c->lp.carry.lv[0];
    const _PyJitRepInfo *ri = _PyJitIR_RepOfKind(tag_kind(root->tag[slot]));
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
        c->lp.phi[slot] = _PyJIT_NO_REF;
        if (!root->written[slot] || root->cleared[slot]) {
            continue;
        }
        _PyJitRef v = _PyTraceState_Home(c, slot);
        const _PyJitRepInfo *ri = phi_rep(c, slot);
        if (ri != NULL) {
            if (_PyJitIR_Span(c->ir).ins[v].rep == _PyJIT_REP_WORD) {
                if (kind_of(c, v) != ri->kind &&
                    _PyTraceExpand_KindGuard(c, v, ri->kind, c->w.entry->word) < 0) {
                    return -1;
                }
                v = emit_pure(c, ri->unbox, _PyJIT_REP_NONE, _PyJIT_OWN_NONE, 0, 0, &v, 1);
            }
            if (failed(c)) {
                return -1;
            }
            if (_PyJitIR_Span(c->ir).ins[v].rep != ri->rep) {
                return refuse(c, "slot %d's value at the peeled iteration's end is not of "
                              "its phi's rep", slot);
            }
            c->lp.phi[slot] = v;
            continue;
        }
        v = word_of(c, v);
        int kind = tag_kind(root->tag[slot]);
        if (kind != _PyJIT_KIND_ANY && kind_of(c, v) != kind &&
            _PyTraceExpand_KindGuard(c, v, kind, c->w.entry->word) < 0) {
            return -1;
        }
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, v) && _PyJitIR_Span(c->ir).ins[v].own != _PyJIT_OWN_OWNED) {
            return refuse(c, "slot %d carries a borrow into the loop", slot);
        }
        c->lp.phi[slot] = v;
    }
    return 0;
}

static int
phi_in_releases(const _PyJitIR *ir, _PyJitRef phi)
{
    uint32_t nsnaps = _PyJitIR_NSnaps(ir);
    for (uint32_t s = 0; s < nsnaps; s++) {
        JitReleaseList rel = _PyJitIR_SnapReleases(ir, (uint16_t)s);
        for (uint32_t r = 0; r < rel.npre; r++) {
            if (rel.pre[r] == phi) {
                return 1;
            }
        }
        for (uint32_t r = 0; r < rel.npost; r++) {
            if (rel.post[r] == phi) {
                return 1;
            }
        }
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
        uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->w.entry->word);
        emit_node(c, _PyJitB_trace_PollGuard(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, snap);
        return failed(c) ? -1 : 0;
    }
    if (c->w.next != c->log->header) {
        return refuse(c, "the loop does not close at its header");
    }
    for (int slot = 0; slot < c->act.nslots; slot++) {
        _PyJitRef h = _PyTraceState_Home(c, slot);
        if (c->lp.carry.lv[0].cleared[slot] && !(is_const(c, h) && const_value(c, h) == 0)) {
            return refuse(c, "slot %d is not NULL at the iteration's end", slot);
        }
    }
    if (c->lp.peeling) {
        if (carry_entries(c) < 0) {
            return -1;
        }
        uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->w.entry->word);
        emit_node(c, _PyJitB_trace_PollGuard(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, snap);
        return failed(c) ? -1 : 0;
    }
    for (int slot = 0; slot < c->act.nslots; slot++) {
        _PyJitRef phi = c->lp.phi[slot];
        if (phi == _PyJIT_NO_REF) {
            continue;
        }
        _PyJitRef back = _PyTraceState_Home(c, slot);
        const _PyJitRepInfo *ri = _PyJitIR_RepInfo(_PyJitIR_Span(c->ir).ins[phi].rep);
        if (ri != NULL) {
            /* An unboxed phi: a word back value (a home a flush
             * committed, or one written with a word of another producer)
             * is guarded to the rep's kind and unboxed */
            if (_PyJitIR_Span(c->ir).ins[back].rep == _PyJIT_REP_WORD) {
                if (kind_of(c, back) != ri->kind &&
                    _PyTraceExpand_KindGuard(c, back, ri->kind, c->w.entry->word) < 0) {
                    return -1;
                }
                back = emit_pure(c, ri->unbox, _PyJIT_REP_NONE, _PyJIT_OWN_NONE, 0, 0,
                                 &back, 1);
            }
            if (failed(c)) {
                return -1;
            }
            if (_PyJitIR_Span(c->ir).ins[back].rep != ri->rep) {
                return refuse(c, "slot %d's value at the backedge is not of its phi's rep",
                              slot);
            }
            _PyJitIR_SetPhiBack(c->ir, phi, back);
            continue;
        }
        back = word_of(c, back);
        /* kind_guard emits, which may move c->ir->ins: read the phi first.
         * The phi's kind is what holds at the loop's head, its entry
         * value's tag class */
        uint8_t phi_kind = (uint8_t)_PyJitFacts_Kind(_PyTraceEmit_Facts(c->em), phi, phi + 1);
        uint8_t phi_own = _PyJitIR_Span(c->ir).ins[phi].own;
        if (phi_kind != _PyJIT_KIND_ANY && kind_of(c, back) != phi_kind) {
            if (_PyTraceExpand_KindGuard(c, back, phi_kind, c->w.entry->word) < 0) {
                return -1;
            }
        }
        if (phi_own == _PyJIT_OWN_OWNED && !uncounted(c, back) &&
            _PyJitIR_Span(c->ir).ins[back].own != _PyJIT_OWN_OWNED) {
            return refuse(c, "slot %d carries a borrow round the loop", slot);
        }
        _PyJitIR_SetPhiBack(c->ir, phi, back);
        /* If both the entry and backedge values of an owned word phi are
         * proven immortal (e.g. ASCII char singletons), mark the phi
         * uncounted so trace_rc can eliminate its own.Close inside the loop. */
        if (phi_own == _PyJIT_OWN_OWNED) {
            JitInsSpan sp = _PyJitIR_Span(c->ir);
            _PyJitRef entry = _PyJitV_core_Phi_sp(sp, phi).entry;
            const _PyJitFacts *facts = _PyTraceEmit_Facts(c->em);
            _PyJitFactSet imm = _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
            if (_PyJitFacts_Has(facts, entry, imm, phi) &&
                _PyJitFacts_Has(facts, back, imm, sp.n) &&
                !phi_in_releases(c->ir, phi)) {
                _PyJitIR_SetInsOwn(c->ir, phi, _PyJIT_OWN_UNCOUNTED, sp.ins[phi].keeper);
            }
        }
    }
    uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->w.entry->word);
    emit_node(c, _PyJitB_trace_PollGuard(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, snap);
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
        c->w.returned_virtual = 0;
        c->w.return_delivered = 0;
        c->w.return_saved_old = _PyJIT_NO_REF;
        if (c->w.entry->depth != c->act.depth) {
            return refuse(c, "a word of depth %d at the trace's level %d",
                          (int)c->w.entry->depth, c->act.depth);
        }
        _PyTraceReduceTarget target;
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
            _PyJitLoc_SetEntry(&c->loc, c->w.entry->word, (uint32_t)c->w.k,
                               tpl_loc_index(c->w.tpl));
            sync_loc(c);
            /* An inlined callee's Start word, or its entry RESUME, which
             * follows the Start word unless the start skipped it */
            if (c->rules->callee_start(c) < 0 || failed(c)) {
                return -1;
            }
            c->w.started = family == ROP_FAMILY_Start;
            continue;
        }
        c->w.tpl = _PyTraceReduce_EntryTemplate(c, &target);
        if (c->w.tpl == NULL) {
            return -1;
        }
        _PyJitLoc_SetEntry(&c->loc, c->w.entry->word, (uint32_t)c->w.k,
                           tpl_loc_index(c->w.tpl));
        sync_loc(c);
        if (_PyTraceVFrame_BeforeWord(c) < 0 || _PyTraceReduce_PrepareWord(c) < 0) {
            return -1;
        }
        int status = c->w.tpl->backedge ? c->rules->backedge(c, c->w.k == log->nentries - 1)
                   : (c->w.tpl->traceable &&
                      target.kind == _PyTRACE_REDUCE_BLOCK &&
                      target.block == 0) ? _PyTraceExpand_From(c, 0)
                   : _PyTraceReduce_Residual(c, target);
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
    JitLocScope hdr = _PyJitLoc_Enter(&c->loc, JIT_LOC_SYNTHETIC, JIT_LOC_NO_AUX);
    sync_loc(c);
    c->thread = emit_node(c, _PyJitB_core_Thread(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF,
                          _PyJIT_NO_SNAP);
    _PyTraceState_SetRootFrame(c, emit_node(c, _PyJitB_core_Frame(), _PyJIT_REP_NONE, 0,
                                            _PyJIT_NO_REF, _PyJIT_NO_SNAP));
    const carry_result *carry = &c->lp.carry;
    const carry_level *root = &carry->lv[0];
    for (int slot = 0; slot < c->act.nslots; slot++) {
        if (root->cleared[slot]) {
            if (slot < _PyCode_IRFixed(c->act.code)) {
                /* A fixed slot (user local or frame discard slot) may hold a
                 * live owner on another path reaching the loop header.  Guard
                 * slot == NULL once before trace.Loop so assuming MEM_ZERO
                 * and omitting a phi never leaks or clobbers a live value. */
                _PyJitRef v = _PyTraceState_LoadHome(c, slot, 0, 0, c->lp.start);
                if (failed(c)) {
                    _PyJitLoc_Leave(&c->loc, hdr);
                    return -1;
                }
                _PyJitRef zero = konst(c, _PyJIT_REP_WORD, 0);
                _PyJitRef is_null = emit_pure(c, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                                              _PyJIT_OWN_NONE, 0, 0,
                                              (_PyJitRef[]){v, zero}, 2);
                uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->lp.start);
                emit_guard(c, is_null, snap);
                if (failed(c)) {
                    _PyJitLoc_Leave(&c->loc, hdr);
                    return -1;
                }
            }
            /* Not loop-carried: NULL at the header as at the iteration's
             * end, with no phi.  Frame memory holds NULL at trace entry, so
             * seed MEM_ZERO instead of marking the slot dirty eagerly. */
            _PyJitRef null = konst(c, _PyJIT_REP_WORD, 0);
            _PyTraceState_SetEntryHome(c, slot, null);
            _PyTraceState_InitMemZero(c, slot);
        }
        else if (root->read_first[slot] || root->written[slot]) {
            _PyJitRef v = _PyTraceState_LoadHome(c, slot, root->tag[slot],
                                                   root->written[slot], c->lp.start);
            /* Phi selection: a loop-carried home whose word is of an
             * unboxed rep's kind at the entry, and which the iteration
             * leaves holding a value of that rep, is carried unboxed; a
             * home the loop only reads is held unboxed too.  The entry
             * converts once; a read that wants the word boxes it */
            const _PyJitRepInfo *ri = _PyJitIR_RepOfKind(tag_kind(root->tag[slot]));
            if (ri != NULL && (root->written[slot] ? root->back_rep[slot] == ri->rep
                                                   : root->read_first[slot])) {
                v = emit_pure(c, ri->unbox, _PyJIT_REP_NONE, _PyJIT_OWN_NONE, 0, 0, &v, 1);
            }
            _PyTraceState_SetEntryHome(c, slot, v);
            if (failed(c)) {
                _PyJitLoc_Leave(&c->loc, hdr);
                return -1;
            }
        }
    }
    _PyJitLoc_Leave(&c->loc, hdr);
    return 0;
}

/* trace.Loop and a phi per loop-carried home, whose entry value is the
 * home's value (phis: the peeled iteration's, in c->lp.phi): it takes the
 * home's count, and the slot is dirty from here on (the backedge value
 * replaces the second operand) */
static int
emit_header(compiler *c, int peeled)
{
    JitLocScope hdr = _PyJitLoc_Enter(&c->loc, JIT_LOC_SYNTHETIC, JIT_LOC_NO_AUX);
    sync_loc(c);
    emit_node(c, _PyJitB_trace_Loop(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF,
              _PyJIT_NO_SNAP);
    const carry_result *carry = &c->lp.carry;
    const carry_level *root = &carry->lv[0];
    /* Non-cleared slots change across backedge phis; cleared slots that never
     * flushed a non-zero value remain MEM_ZERO across steady-state iterations. */
    _PyTraceState_InvalidateRootMem(c, 1, root->cleared, root->flushed_nonzero);
    for (int slot = 0; slot < c->act.nslots; slot++) {
        if (root->cleared[slot] && carry->flushes &&
            (root->flushed_nonzero[slot] || !_PyTraceState_RootMemIsZero(c, slot)))
        {
            /* NULL at the header, and dirty there: the backedge comes from
             * an iteration whose flush may have stored a non-zero value in
             * the slot that its end cleared in the trace only */
            _PyTraceState_SetHome(c, slot, _PyTraceState_Home(c, slot));
        }
        if (!root->written[slot] || root->cleared[slot]) {
            continue;
        }
        _PyJitRef v = peeled ? c->lp.phi[slot] : _PyTraceState_Home(c, slot);
        _PyJitIns e = _PyJitIR_Span(c->ir).ins[v];
        /* A word phi owns its word unless its kind, the one fact it
         * carries, is an inline number's (as the kind guard makes the entry
         * load uncounted) */
        uint8_t own = e.own;
        if (e.rep == _PyJIT_REP_WORD) {
            int kind = kind_of(c, v);
            own = kind == _PyJIT_KIND_INT || kind == _PyJIT_KIND_FLOAT ||
                  kind == _PyJIT_KIND_INDEX ? _PyJIT_OWN_UNCOUNTED : _PyJIT_OWN_OWNED;
        }
        /* A double phi claims not NaN, which its entry's unbox and its
         * back value's FloatWord guard prove (the verifier checks both) */
        _PyJitRef phi = emit_node(c, _PyJitB_core_Phi(v, v, e.rep == _PyJIT_REP_F64),
                                    e.rep, own, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            _PyJitLoc_Leave(&c->loc, hdr);
            return -1;
        }
        c->lp.phi[slot] = phi;
        _PyTraceState_SetHome(c, slot, phi);
    }
    _PyJitLoc_Leave(&c->loc, hdr);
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

static int
verify_cleared_mem_zero(compiler *c)
{
    const carry_result *carry = &c->lp.carry;
    const carry_level *root = &carry->lv[0];
    if (!carry->flushes) {
        return 0;
    }
    for (int slot = 0; slot < c->act.nslots; slot++) {
        if (root->cleared[slot] && !root->flushed_nonzero[slot] &&
            !_PyTraceState_RootMemIsZero(c, slot))
        {
            return refuse(c, "slot %d flushed non-zero despite carry analysis", slot);
        }
    }
    return 0;
}

/* A loop not peeled: the entry, trace.Loop, a phi per written home, then
 * the iteration */
static int
emit_loop(compiler *c)
{
    if (emit_entry(c) < 0 || emit_header(c, 0) < 0 || _PyTraceLoop_Walk(c) < 0) {
        return -1;
    }
    return verify_cleared_mem_zero(c);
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
    _PyJitIR_SetPeeled(c->ir, 1);
    _PyTraceEmit_Peel(c->em);
    c->lp.peeling = 1;
    _PyTraceState_Peeling(c, 1);
    int status = _PyTraceLoop_Walk(c);
    c->lp.peeling = 0;
    _PyTraceState_Peeling(c, 0);
    if (status < 0 || emit_header(c, 1) < 0 || _PyTraceLoop_Walk(c) < 0) {
        return -1;
    }
    if (verify_cleared_mem_zero(c) < 0) {
        return -1;
    }
    _PyJitRef x = _PyTraceEmit_Hoisted(c->em);
    if (x != _PyJIT_NO_REF) {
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
    JitLocScope hdr = _PyJitLoc_Enter(&c->loc, JIT_LOC_SYNTHETIC, JIT_LOC_NO_AUX);
    sync_loc(c);
    c->thread = emit_node(c, _PyJitB_core_Thread(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF,
                          _PyJIT_NO_SNAP);
    _PyTraceState_SetRootFrame(c, emit_node(c, _PyJitB_core_Frame(), _PyJIT_REP_NONE, 0,
                                            _PyJIT_NO_REF, _PyJIT_NO_SNAP));
    _PyJitLoc_Leave(&c->loc, hdr);
    if (_PyTraceState_EnterSideFrames(c) < 0) {
        return -1;
    }
    JitLocScope ehdr = _PyJitLoc_Enter(&c->loc, JIT_LOC_SYNTHETIC, JIT_LOC_NO_AUX);
    sync_loc(c);
    const carry_result *carry = &c->lp.carry;
    for (int lev = 0; lev < carry->nlevels; lev++) {
        const carry_level *cl = &carry->lv[lev];
        for (int slot = 0; slot < cl->nslots; slot++) {
            if (cl->cleared[slot]) {
                _PyTraceState_SetLevelEntryHome(c, lev, slot, konst(c, _PyJIT_REP_WORD, 0));
            }
            else if (cl->read_first[slot] || cl->written[slot]) {
                _PyTraceState_SetLevelEntryHome(
                    c, lev, slot,
                    _PyTraceState_LoadHomeOf(c, lev, slot, cl->tag[slot], cl->written[slot],
                                             c->lp.start));
                if (failed(c)) {
                    _PyJitLoc_Leave(&c->loc, ehdr);
                    return -1;
                }
            }
        }
    }
    _PyJitLoc_Leave(&c->loc, ehdr);
    dirty_written(c);
    if (_PyTraceLoop_Walk(c) < 0) {
        return -1;
    }
    if (c->act.depth != 0) {
        return refuse(c, "the side trace did not return to the root frame");
    }
    uint16_t snap = _PyTraceState_Snapshot(c, _PyJIT_SNAP_BEFORE, c->log->header);
    emit_node(c, _PyJitB_trace_Link(), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, snap);
    return failed(c) ? -1 : 0;
}

/* The emission's walk: every pre-existing home it reads was loaded at entry */
static _PyJitRef
entry_read(compiler *c, int lev, int slot, int tag)
{
    (void)tag;
    (void)refuse(c, "frame %d slot %d was not loaded at trace entry", lev, slot);
    return _PyJIT_NO_REF;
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

/* The whole-trace passes on the emitted trace, then the verifier
 * (Python/jit/trace/passes/pass.c).  An assert build verifies after emission
 * and after each pass, so that a refusal names the emitter or the pass. */
static int
optimize(_PyJitIR **ir, char *why, size_t size)
{
    /* -X trace_dump=passes / PYTHON_TRACE_DUMP=passes: trace after each pass */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    PyCodeObject *root = _PyJitIR_NCodes(*ir) > 0
        ? (PyCodeObject *)_PyJitIR_CodeAt(*ir, 0) : NULL;
    FILE *dump = NULL;
    if (_PyJitLog_Enabled(interp, _PyJIT_LOG_TRACE_PASSES, root)) {
        dump = _PyJitLog_Sink(interp);
        if (root != NULL) {
            JIT_LOG_CONT(interp, _PyJIT_LOG_TRACE_PASSES,
                         "=== trace passes: %C ===\n", root);
        }
    }
    _PyTraceOptStats *opt = _PyJitIR_Opt(*ir);
    _PyTraceOptStats stats = opt != NULL ? *opt : (_PyTraceOptStats){0};
    if (_PyTracePasses_Run(ir, _PyTraceOpt_Passes(), &stats, dump, why, size) < 0) {
        return -1;
    }
    opt = _PyJitIR_Opt(*ir);
    if (opt != NULL) {
        *opt = stats;
    }
    return 0;
}

/* The log in two parts: the carry analysis (Python/jit/trace/carry.c), then the
 * emission of the loop, the peeled loop or the side trace */
static _PyJitIR *
compile_log(_PyJitZone *zone, const _PyTraceLog *log, int record_macros,
            char *why, size_t size,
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
    c.ir = NULL;  // refusals before any trace exists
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
        c.rd.callees = _PyJitZone_AllocOwned(zone, bytes);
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
    c.lp.phi = _PyJitZone_Alloc(zone, n * sizeof(_PyJitRef) + 16);
    if (c.lp.phi == NULL) {
        (void)refuse(&c, "no memory");
        goto fail;
    }
    c.lp.carry.nlevels = log->side ? log->side_depth + 1 : 1;
    for (int lev = 0; lev < c.lp.carry.nlevels; lev++) {
        PyCodeObject *lcode = lev == 0 ? code : log->codes[log->side_frames[lev - 1].code].code;
        int lslots = _PyFrame_NumSlotsForCodeObject(lcode);
        char *lmem = _PyJitZone_Alloc(zone, (size_t)lslots * 6 + 16);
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
        cl->flushed_nonzero = cl->back_rep + lslots;
    }
    c.lp.side = log->side;
    c.lp.start = log->side ? log->entries[0].word : log->header;

    if (_PyTraceCarry_Analyze(&c) < 0) {
        c.ir = NULL;
        goto fail;
    }
    int peel = !c.lp.side && (_PyTraceOpt_Passes() & _PyTRACE_PASS_PEEL) &&
               _PyTracePolicy_ShouldPeel(_PyInterpreterState_GET(),
                                         c.lp.carry.length, c.lp.carry.flushes);

    _PyJitIR *ir = _PyJitIR_New(zone, 0);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int want_macros = record_macros ||
                      _PyJitLog_ChannelOn(interp, _PyJIT_LOG_TRACE_FULL) ||
                      _PyJitLog_Enabled(interp, _PyJIT_LOG_TRACE_PASSES, code) ||
                      _PyJitAnnot_Enabled();
    JitLocTable *loctab = NULL;
    _PyTraceOptStats *opt = NULL;
    if (ir != NULL) {
        loctab = _PyJitLocTable_New(zone, code, want_macros);
        opt = _PyJitZone_Alloc(zone, sizeof(_PyTraceOptStats));
        _PyJitIR_SetLocTab(ir, loctab);
        _PyJitIR_SetOpt(ir, opt);
    }
    c.em = (ir == NULL || loctab == NULL || opt == NULL)
        ? NULL : _PyTraceEmit_New(ir, _PyTraceOpt_Passes());
    if (c.em == NULL) {
        c.ir = NULL;
        (void)refuse(&c, "no memory");
        goto fail;
    }
    _PyJitIR_SetCallees(ir, c.rd.callees, (uint32_t)log->ncallees);
    c.ir = ir;
    c.rules = &emission_rules;
    _PyTraceState_Begin(&c);
    for (size_t i = 0; i < n; i++) {
        c.lp.phi[i] = _PyJIT_NO_REF;
    }
    c.w.entry = NULL;
    c.w.tpl = NULL;
    uint64_t work = _PyTraceWork_Total();
    int status = c.lp.side ? emit_side(&c) : peel ? emit_peeled(&c) : emit_loop(&c);
    if (status == 0) {
        c.em->stats.emit_work = (uint32_t)(_PyTraceWork_Total() - work);
        *opt = c.em->stats;
        /* The guards guard() found passed are the engine's too */
        uint32_t nelided = 0;
        (void)_PyJitIR_Elided(ir, &nelided);
        opt->guards_elided = nelided;
    }
    status = status < 0 ? -1 : optimize(&ir, why, size);
    if (status < 0) {
        goto fail;
    }
    _PyTraceOptStats *final_opt = _PyJitIR_Opt(ir);
    if (final_opt != NULL) {
        final_opt->zone_bytes = (uint32_t)zone->used;
    }
    return ir;
fail:
    *refused_call = c.rd.refused_call;
    return NULL;
}

_PyJitIR *
_PyTrace_CompileLogEx(_PyJitZone *zone, const _PyTraceLog *log, int record_macros,
                      char *why, size_t size)
{
    residual_plan plan;
    _PyTraceReduce_PlanInit(&plan);
    for (;;) {
        int refused_call = -1;
        _PyJitIR *ir = compile_log(zone, log, record_macros, why, size, &plan, &refused_call);
        if (ir != NULL || !_PyTraceReduce_Retry(&plan, refused_call)) {
            return ir;
        }
    }
}

_PyJitIR *
_PyTrace_CompileLog(_PyJitZone *zone, const _PyTraceLog *log, char *why, size_t size)
{
    return _PyTrace_CompileLogEx(zone, log, 0, why, size);
}

/* ---- Dumps ---- */

/* The macro chain of template location loc of handler's template */
static const char *
loc_chain(const _PyJitTpl *t, int loc)
{
    return loc == 0 ? "" : _PyJit_TplStrings[_PyJit_TplLocs[t->locs + loc].chain];
}

int
_PyTrace_WriteTrace(FILE *out, const _PyTraceLog *log, const _PyJitIR *ir, int full)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (fprintf(out, "pytrace-trace 1\ninstructions %u snapshots %u\n",
                (unsigned)sp.n, (unsigned)_PyJitIR_NSnaps(ir)) < 0) {
        return -1;
    }
    /* What the optimizer removed (_PyTraceOptStats) */
    _PyTraceOptStats zero_opt = {0};
    const _PyTraceOptStats *ir_opt = _PyJitIR_Opt(ir);
    const _PyTraceOptStats *o = ir_opt != NULL ? ir_opt : &zero_opt;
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
        if (o->work[i] && fprintf(out, " %s %u", _PyTrace_Passes[i].meta.name,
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
    const _PyJitFacts *known = _PyJitFacts_BuildNew(ir);
    int rc = -1;
    int entry = -2;
    uint32_t loop = sp.n;
    for (uint32_t j = 0; j < sp.n; j++) {
        if (sp.ins[j].op == _PyJIT_OP_trace_Loop) {
            loop = j;
        }
    }
    JitLocTable *loctab = _PyJitIR_LocTab(ir);
    int has_locs = _PyJitIR_HasLocs(ir);
    int peeled = _PyJitIR_IsPeeled(ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        JitLocId loc = has_locs ? _PyJitIR_InsLoc(ir, k) : JIT_LOC_NONE;
        const JitLocEntry *le_loc = _PyJitLocTable_Get(loctab, loc);
        int e = -1, l = 0;
        const _PyJitTpl *t = NULL;
        /* The entry, trace.Loop and the phis; a peeled iteration prints by
         * its log entries */
        if (le_loc != NULL && le_loc->kind != (uint8_t)JIT_LOC_SYNTHETIC &&
            le_loc->aux != JIT_LOC_NO_AUX &&
            le_loc->aux < (uint32_t)log->nentries &&
            le_loc->tpl != JIT_LOC_NO_TPL &&
            (peeled || k > loop) &&
            sp.ins[k].op != _PyJIT_OP_core_Phi)
        {
            e = (int)le_loc->aux;
            l = (int)le_loc->macro;
            t = &_PyJit_Templates[le_loc->tpl];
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
        if (fputc(' ', out) == EOF || _PyJitIR_WriteIns(out, ir, known, k) < 0) {
            goto done;
        }
    }
    rc = fputc('\n', out) == EOF ? -1 : 0;
done:
    return rc;
}
#endif
