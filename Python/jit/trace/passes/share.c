/*
 * Snapshot sharing (_PyTracePass_Share) on finished trace IR, running after
 * NaN-check placement (nan.c) and before mandatory compaction in passes/pass.c.
 *
 * Shares kept adjacent snapshots (excluding _PyJIT_SNAP_CONT) via
 * _PyTraceRw_ShareSnap() when their kind, resume word, raise entry, resolved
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
keeps_release(const _PyTracePass *p, _PyJitRef v)
{
    return _PyTraceRw_Resolve(p, v) == v;
}

static int
same_snapshot(const _PyTracePass *p, uint16_t x, uint16_t y)
{
    const _PyJitIR *ir = p->ir;
    const _PyJitSnap *s = &ir->snaps[x], *t = &ir->snaps[y];
    if (s->kind != t->kind || s->word != t->word || s->raise_entry != t->raise_entry ||
        s->nhomes != t->nhomes || s->nframes != t->nframes ||
        s->kind == _PyJIT_SNAP_CONT) {
        return 0;
    }
    for (uint32_t i = 0; i < s->nframes; i++) {
        _PyTrace_Work.visits++;
        const _PyJitSnapFrame *a = &ir->frames[s->frames + i], *b = &ir->frames[t->frames + i];
        if (a->lframe != b->lframe || a->word != b->word ||
            _PyTraceRw_Resolve(p, a->frame) != _PyTraceRw_Resolve(p, b->frame)) {
            return 0;
        }
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        _PyTrace_Work.visits++;
        const _PyJitHome *a = &ir->homes[s->homes + h], *b = &ir->homes[t->homes + h];
        if (a->slot != b->slot || a->frame != b->frame || a->restore != b->restore ||
            _PyTraceRw_Resolve(p, a->value) != _PyTraceRw_Resolve(p, b->value)) {
            return 0;
        }
    }
    uint32_t i = 0, j = 0;
    uint32_t s_pre = 0, t_pre = 0;
    for (;;) {
        _PyTrace_Work.visits++;
        while (i < s->nreleases && !keeps_release(p, ir->releases[s->releases + i])) {
            i++;
        }
        while (j < t->nreleases && !keeps_release(p, ir->releases[t->releases + j])) {
            j++;
        }
        if (i == s->nreleases || j == t->nreleases) {
            return i == s->nreleases && j == t->nreleases && s_pre == t_pre;
        }
        if (ir->releases[s->releases + i] != ir->releases[t->releases + j]) {
            return 0;
        }
        s_pre += (i < s->npre_releases);
        t_pre += (j < t->npre_releases);
        if (s_pre != t_pre) {
            return 0;
        }
        i++;
        j++;
    }
}

int
_PyTracePass_Share(_PyTracePass *p)
{
    const _PyJitIR *ir = p->ir;
    uint16_t last = _PyJIT_NO_SNAP;
    _PyTracePass_ForIns(p, k) {
        uint16_t snap = ir->ins[k].snap;
        if (p->erased[k] || snap == _PyJIT_NO_SNAP) {
            continue;
        }
        if (last != _PyJIT_NO_SNAP && snap != last && same_snapshot(p, last, snap)) {
            _PyTraceRw_ShareSnap(p, k, last);
            p->stats->snaps_shared++;
            continue;
        }
        last = snap;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
