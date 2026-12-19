/*
 * Dead instruction elimination (_PyTracePass_Dce) on finished trace IR,
 * running after refcount simplification (rc.c) and before NaN-check placement
 * (nan.c) in passes/pass.c.
 *
 * Uses two backward counted walks (_PyTracePass_ForInsBackward): the first
 * marks DCE roots, snapshot-carrying instructions, and trace.Phi backedges;
 * the second erases unmarked instructions while keeping snapshot uses,
 * argument uses, and borrow keepers live. Compaction happens at commit in
 * rewrite.c.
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
