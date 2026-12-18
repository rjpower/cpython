/*
 * Owns dead instruction elimination on a finished trace.
 * Layer 1 — runs after refcount simplification and before NaN placement (pass 6).
 * Invariant — snapshot uses, phi backedges, and borrow keepers stay live in two backward sweeps.
 * Excludes compaction, which the pass driver performs at commit.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

static void
mark(const _PyTracePass *p, uint8_t *live, _PyJitRef v)
{
    v = _PyTraceRw_Resolve(p, v);
    if (v < p->n) {
        live[v] = 1;
    }
}

int
_PyTracePass_Dce(_PyTracePass *p)
{
    const _PyJitIR *ir = p->ir;
    uint8_t *live = _PyJitZone_Alloc(ir->zone, p->n + 1);
    if (live == NULL) {
        return -1;
    }
    _PyTracePass_ForInsBackward(p, k) {
        const _PyJitIns *ins = &ir->ins[k];
        if (p->erased[k]) {
            continue;
        }
        if (_PyJitOp_IsDceRoot(ins->op) || ins->snap != _PyJIT_NO_SNAP) {
            live[k] = 1;
        }
        /* A phi's backedge value is defined after it */
        if (ins->op == _PyJIT_OP_trace_Phi) {
            mark(p, live, _PyJitV_trace_Phi_in(ir, ins).back);
        }
    }
    _PyTracePass_ForInsBackward(p, k) {
        const _PyJitIns *ins = &ir->ins[k];
        if (p->erased[k]) {
            continue;
        }
        if (!live[k]) {
            _PyTraceRw_Erase(p, k);
            p->stats->dead++;
            p->stats->dead_loads += _PyJitOp_IsHeapLoad(ins->op);
            continue;
        }
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            _PyJitRef v = _PyTraceRw_Resolve(p, u.value);
            mark(p, live, v);
            /* A home's borrow needs its keeper where the exit stores it */
            if ((u.role == _PyTRACE_USE_HOME || u.role == _PyTRACE_USE_COMMITTED) &&
                v < p->n && ir->ins[v].keeper != _PyJIT_NO_REF) {
                mark(p, live, ir->ins[v].keeper);
            }
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
