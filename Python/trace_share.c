/* Snapshot sharing, a whole-trace pass: a guard whose snapshot equals the
   previous kept one (the same resume point, homes with the same values,
   the same releases) exits through that one.  It compares each snapshot
   with the previous kept one only: linear in the snapshots' references.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* A release of a value that a pass replaced is a count the trace no longer
 * takes (the commit drops it) */
static int
keeps_release(const _PyTracePass *p, _PyTraceRef v)
{
    return _PyTraceRw_Resolve(p, v) == v;
}

static int
same_snapshot(const _PyTracePass *p, uint16_t x, uint16_t y)
{
    const _PyTraceIR *ir = p->ir;
    const _PyTraceSnap *s = &ir->snaps[x], *t = &ir->snaps[y];
    if (s->kind != t->kind || s->word != t->word || s->raise_entry != t->raise_entry ||
        s->loop_exit != t->loop_exit ||
        s->nhomes != t->nhomes || s->nframes != t->nframes ||
        s->kind == _PyTRACE_SNAP_CONT) {
        return 0;
    }
    for (uint32_t i = 0; i < s->nframes; i++) {
        _PyTrace_Work.visits++;
        const _PyTraceSnapFrame *a = &ir->frames[s->frames + i], *b = &ir->frames[t->frames + i];
        if (a->lframe != b->lframe || a->word != b->word ||
            _PyTraceRw_Resolve(p, a->frame) != _PyTraceRw_Resolve(p, b->frame)) {
            return 0;
        }
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        _PyTrace_Work.visits++;
        const _PyTraceHome *a = &ir->homes[s->homes + h], *b = &ir->homes[t->homes + h];
        if (a->slot != b->slot || a->frame != b->frame || a->restore != b->restore ||
            _PyTraceRw_Resolve(p, a->value) != _PyTraceRw_Resolve(p, b->value)) {
            return 0;
        }
    }
    uint32_t i = 0, j = 0;
    for (;;) {
        _PyTrace_Work.visits++;
        while (i < s->nreleases && !keeps_release(p, ir->releases[s->releases + i])) {
            i++;
        }
        while (j < t->nreleases && !keeps_release(p, ir->releases[t->releases + j])) {
            j++;
        }
        if (i == s->nreleases || j == t->nreleases) {
            return i == s->nreleases && j == t->nreleases;
        }
        if (ir->releases[s->releases + i] != ir->releases[t->releases + j]) {
            return 0;
        }
        i++;
        j++;
    }
}

int
_PyTracePass_Share(_PyTracePass *p)
{
    const _PyTraceIR *ir = p->ir;
    uint16_t last = _PyTRACE_NO_SNAP;
    _PyTracePass_ForIns(p, k) {
        uint16_t snap = ir->ins[k].snap;
        if (p->erased[k] || snap == _PyTRACE_NO_SNAP) {
            continue;
        }
        if (last != _PyTRACE_NO_SNAP && snap != last && same_snapshot(p, last, snap)) {
            _PyTraceRw_ShareSnap(p, k, last);
            p->stats->snaps_shared++;
            continue;
        }
        last = snap;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
