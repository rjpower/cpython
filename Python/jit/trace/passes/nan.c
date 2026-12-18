/*
 * Owns boundary NaN-check placement for unboxed doubles converted to words.
 * Layer 1 — runs as a whole-trace pass after DCE over finished trace IR.
 * Invariant — val.FloatWord drops its NaN check unless its double feeds a val.DoubleWord or not_nan phi.
 * Excludes exit DOUBLE restores, which map NaNs to immortal floats in exit.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* Whether operand position arg of op requires val.NotNaN */
static int
requires_not_nan(int op, int arg)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    for (int i = 0; i < info->nrequires; i++) {
        if (info->requires[i].arg == arg && !info->requires[i].home &&
            info->requires[i].fact == _PyJIT_FACT_NOT_NAN) {
            return 1;
        }
    }
    return 0;
}

static void
mark(const _PyTracePass *p, uint8_t *word, _PyJitRef v)
{
    v = _PyTraceRw_Resolve(p, v);
    if (v < p->n) {
        word[v] = 1;
    }
}

int
_PyTracePass_Nan(_PyTracePass *p)
{
    const _PyJitIR *ir = p->ir;
    /* word[v]: the double v needs val.NotNaN; used[v]: something uses v */
    uint8_t *word = _PyJitZone_Alloc(ir->zone, p->n + 1);
    uint8_t *used = _PyJitZone_Alloc(ir->zone, p->n + 1);
    if (word == NULL || used == NULL) {
        return -1;
    }
    _PyTracePass_ForIns(p, k) {
        const _PyJitIns *ins = &ir->ins[k];
        if (p->erased[k]) {
            continue;
        }
        if (ins->op == _PyJIT_OP_trace_Phi && _PyJitV_trace_Phi_in(ir, ins).not_nan) {
            _PyJitV_trace_Phi phi = _PyJitV_trace_Phi_in(ir, ins);
            mark(p, word, phi.entry);
            mark(p, word, phi.back);
        }
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            mark(p, used, u.value);
            if (u.role == _PyTRACE_USE_ARG && requires_not_nan(ins->op, (int)u.index)) {
                mark(p, word, u.value);
            }
        }
    }
    _PyTracePass_ForIns(p, k) {
        const _PyJitIns *ins = &ir->ins[k];
        if (p->erased[k] || ins->op != _PyJIT_OP_val_FloatWord || used[k] ||
            _PyJitIR_Case(ins) != 0) {
            continue;
        }
        _PyJitRef z = _PyTraceRw_Resolve(p, _PyJitV_val_FloatWord_in(ir, ins).z);
        if (z < p->n && word[z]) {
            continue;
        }
        _PyTraceRw_Erase(p, k);
        p->stats->nan_checks++;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
