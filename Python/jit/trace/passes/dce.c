/*
 * Dead instruction elimination (_PyTracePass_Dce) on finished trace IR,
 * running after refcount simplification (rc.c) and before NaN-check placement
 * (nan.c) in passes/pass.c.
 *
 * Delegates backward liveness marking (DCE roots, snapshot homes/releases/
 * keepers, core.Phi backedges, arguments, and borrow keepers) to
 * _PyJitIR_MarkDead() and queues erasures for rewrite.c compaction.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_rewrite.h"
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

int
_PyTracePass_Dce(_PyTracePass *p)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyTraceOptStats *stats = _PyTracePass_Stats(p);
    uint8_t *dead = _PyJitZone_Alloc(_PyJitIR_Zone(ir), sp.n + 1);
    if (dead == NULL) {
        return -1;
    }
    uint32_t ndead = 0;
    if (_PyJitIR_MarkDead(ir, NULL, NULL, NULL, NULL,
                          _PyJitRw_ErasedMask(rw), dead, &ndead) < 0) {
        return -1;
    }
    _PyTrace_Work.steps += sp.n;
    if (ndead == 0) {
        return 0;
    }
    _PyTracePass_ForInsBackward(p, k) {
        if (dead[k]) {
            _PyJitRw_Erase(rw, k);
            stats->dead++;
            stats->dead_loads += _PyJitOp_IsHeapLoad(sp.ins[k].op);
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
