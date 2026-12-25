/*
 * Snapshot sharing (_PyTracePass_Share) on finished trace IR, running after
 * NaN-check placement (nan.c) and before mandatory compaction in passes/pass.c.
 *
 * Shares kept adjacent snapshots (excluding _PyJIT_SNAP_CONT) via
 * _PyJitRw_ShareSnap() when their kind, resume word, raise entry, resolved
 * frames, resolved homes, and live release sets match. Snapshot construction
 * and release-set generation live in state.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* A release of a value that a pass replaced is a count the trace no longer
 * takes (the commit drops it) */
static int
keeps_release(const JitRewriter *rw, _PyJitRef v)
{
    return _PyJitRw_Resolve(rw, v) == v;
}

static int
same_release_slice(const JitRewriter *rw, const _PyJitRef *a, uint32_t na,
                   const _PyJitRef *b, uint32_t nb)
{
    uint32_t i = 0, j = 0;
    for (;;) {
        _PyTrace_Work.visits++;
        while (i < na && !keeps_release(rw, a[i])) {
            i++;
        }
        while (j < nb && !keeps_release(rw, b[j])) {
            j++;
        }
        if (i == na || j == nb) {
            return i == na && j == nb;
        }
        if (a[i] != b[j]) {
            return 0;
        }
        i++;
        j++;
    }
}

static int
same_snapshot(const _PyTracePass *p, uint16_t x, uint16_t y)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    const _PyJitSnap *s = _PyJitIR_Snap(ir, x), *t = _PyJitIR_Snap(ir, y);
    if (s->kind != t->kind || s->word != t->word || s->raise_entry != t->raise_entry ||
        s->nhomes != t->nhomes || s->nframes != t->nframes ||
        s->kind == _PyJIT_SNAP_CONT) {
        return 0;
    }
    const _PyJitSnapFrame *sf = _PyJitIR_SnapFrames(ir, x);
    const _PyJitSnapFrame *tf = _PyJitIR_SnapFrames(ir, y);
    for (uint32_t i = 0; i < s->nframes; i++) {
        _PyTrace_Work.visits++;
        const _PyJitSnapFrame *a = &sf[i], *b = &tf[i];
        if (a->lframe != b->lframe || a->word != b->word ||
            _PyJitRw_Resolve(rw, a->frame) != _PyJitRw_Resolve(rw, b->frame)) {
            return 0;
        }
    }
    const _PyJitHome *sh = _PyJitIR_SnapHomes(ir, x);
    const _PyJitHome *th = _PyJitIR_SnapHomes(ir, y);
    for (uint32_t h = 0; h < s->nhomes; h++) {
        _PyTrace_Work.visits++;
        const _PyJitHome *a = &sh[h], *b = &th[h];
        if (a->slot != b->slot || a->frame != b->frame || a->restore != b->restore ||
            _PyJitRw_Resolve(rw, a->value) != _PyJitRw_Resolve(rw, b->value)) {
            return 0;
        }
    }
    JitReleaseList sr = _PyJitIR_SnapReleases(ir, x);
    JitReleaseList tr = _PyJitIR_SnapReleases(ir, y);
    return same_release_slice(rw, sr.pre, sr.npre, tr.pre, tr.npre) &&
           same_release_slice(rw, sr.post, sr.npost, tr.post, tr.npost);
}

int
_PyTracePass_Share(_PyTracePass *p)
{
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyTraceOptStats *stats = _PyTracePass_Stats(p);
    uint16_t last = _PyJIT_NO_SNAP;
    _PyTracePass_ForIns(p, k) {
        uint16_t snap = sp.ins[k].snap;
        if (_PyJitRw_IsErased(rw, k) || snap == _PyJIT_NO_SNAP) {
            continue;
        }
        if (last != _PyJIT_NO_SNAP && snap != last && same_snapshot(p, last, snap)) {
            _PyJitRw_ShareSnap(rw, k, last);
            stats->snaps_shared++;
            continue;
        }
        last = snap;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
