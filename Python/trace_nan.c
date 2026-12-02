/* NaN at the boundary (pyjit/design/jit.md 6.8), a whole-trace pass: a
   double needs its NaN check only where it becomes a word, so a
   val.FloatWord whose word nothing uses is dropped when its double needs
   no val.NotNaN.  A double needs it as an operand of an op that requires
   it (val.DoubleWord: a box, a flush's box, a word argument), as a
   `not_nan` phi's entry or back value, and as a home of a CONT or RAISE
   snapshot, whose exit goes on inside a word.  A BEFORE or AT snapshot's
   exit boxes a NaN home itself (_PyTrace_Exit), and double arithmetic,
   compares and truth tests compute on a NaN as the float arms do.  So a
   chain such as a * b + c keeps the check of the value it boxes and none
   inside it.  Two sweeps: linear.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* Whether operand position arg of op requires val.NotNaN */
static int
requires_not_nan(int op, int arg)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
    for (int i = 0; i < info->nrequires; i++) {
        if (info->requires[i].arg == arg && !info->requires[i].home &&
            info->requires[i].fact == _PyTRACE_FACT_NOT_NAN) {
            return 1;
        }
    }
    return 0;
}

static void
mark(const _PyTracePass *p, uint8_t *word, _PyTraceRef v)
{
    v = _PyTraceRw_Resolve(p, v);
    if (v < p->n) {
        word[v] = 1;
    }
}

int
_PyTracePass_Nan(_PyTracePass *p)
{
    const _PyTraceIR *ir = p->ir;
    /* word[v]: the double v needs val.NotNaN; used[v]: something uses v */
    uint8_t *word = _PyTraceZone_Alloc(ir->zone, p->n + 1);
    uint8_t *used = _PyTraceZone_Alloc(ir->zone, p->n + 1);
    if (word == NULL || used == NULL) {
        return -1;
    }
    _PyTracePass_ForIns(p, k) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (p->erased[k]) {
            continue;
        }
        if (ins->op == _PyTRACE_OP_trace_Phi && _PyTraceV_trace_Phi_in(ir, ins).not_nan) {
            _PyTraceV_trace_Phi phi = _PyTraceV_trace_Phi_in(ir, ins);
            mark(p, word, phi.entry);
            mark(p, word, phi.back);
        }
        int keeps = ins->snap != _PyTRACE_NO_SNAP &&
                    (ir->snaps[ins->snap].kind == _PyTRACE_SNAP_CONT ||
                     ir->snaps[ins->snap].kind == _PyTRACE_SNAP_RAISE);
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            mark(p, used, u.value);
            if (u.role == _PyTRACE_USE_ARG ? requires_not_nan(ins->op, (int)u.index)
                : keeps && (u.role == _PyTRACE_USE_HOME || u.role == _PyTRACE_USE_COMMITTED)) {
                mark(p, word, u.value);
            }
        }
    }
    _PyTracePass_ForIns(p, k) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (p->erased[k] || ins->op != _PyTRACE_OP_val_FloatWord || used[k] ||
            _PyTraceIR_Case(ins) != 0) {
            continue;
        }
        _PyTraceRef z = _PyTraceRw_Resolve(p, _PyTraceV_val_FloatWord_in(ir, ins).z);
        if (z < p->n && word[z]) {
            continue;
        }
        _PyTraceRw_Erase(p, k);
        p->stats->nan_checks++;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
