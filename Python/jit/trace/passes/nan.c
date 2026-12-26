/*
 * Boundary NaN-check elimination (_PyTracePass_Nan) on finished trace IR,
 * running after dead-code elimination (dce.c) and before snapshot sharing
 * (share.c) in passes/pass.c.
 *
 * Marks doubles flowing into instructions that require val.NotNaN or into
 * not_nan trace.Phi nodes, and erases unused case-0 val.FloatWord checks
 * whose double operand is unmarked. Exit DOUBLE restores in exit.c call
 * PyValue_FromDouble() to box NaNs (with an immortal OOM fallback) without
 * failing.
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
mark(const JitRewriter *rw, uint32_t n, uint8_t *word, _PyJitRef v)
{
    v = _PyJitRw_Resolve(rw, v);
    if (v < n) {
        word[v] = 1;
    }
}

int
_PyTracePass_Nan(_PyTracePass *p)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyTraceOptStats *stats = _PyTracePass_Stats(p);
    /* word[v]: the double v needs val.NotNaN; used[v]: something uses v;
     * snap_seen[v]: epoch tag of last snapshot referencing v as DOUBLE. */
    uint8_t *word = _PyJitZone_Alloc(_PyJitIR_Zone(ir), sp.n + 1);
    uint8_t *used = _PyJitZone_Alloc(_PyJitIR_Zone(ir), sp.n + 1);
    uint32_t *snap_seen = _PyJitZone_Alloc(_PyJitIR_Zone(ir),
                                           (size_t)(sp.n + 1) * sizeof(uint32_t));
    if (word == NULL || used == NULL || snap_seen == NULL) {
        return -1;
    }
    /* Keep val.FloatWord whenever an unboxed double is referenced by two or
     * more _PyJIT_RESTORE_DOUBLE homes in the same snapshot: CSE can merge two
     * distinct float operations (e.g. `x = v - v; y = v - v`) into one SSA ref,
     * which is sound only for non-NaN inline floats (distinct NaNs must not
     * alias on exit). */
    uint32_t nsnaps = _PyJitIR_NSnaps(ir);
    for (uint32_t si = 0; si < nsnaps; si++) {
        const _PyJitSnap *s = _PyJitIR_Snap(ir, (uint16_t)si);
        const _PyJitHome *homes = _PyJitIR_SnapHomes(ir, (uint16_t)si);
        uint32_t tag = si + 1;
        for (uint32_t hi = 0; hi < s->nhomes; hi++) {
            if (homes[hi].restore != _PyJIT_RESTORE_DOUBLE) {
                continue;
            }
            _PyJitRef v = _PyJitRw_Resolve(rw, homes[hi].value);
            if (v < sp.n) {
                if (snap_seen[v] == tag) {
                    word[v] = 1;
                }
                else {
                    snap_seen[v] = tag;
                }
            }
        }
    }
    _PyTracePass_ForIns(p, k) {
        const _PyJitIns *ins = &sp.ins[k];
        if (_PyJitRw_IsErased(rw, k)) {
            continue;
        }
        if (ins->op == _PyJIT_OP_core_Phi && _PyJitV_core_Phi_sp(sp, k).not_nan) {
            _PyJitV_core_Phi phi = _PyJitV_core_Phi_sp(sp, k);
            mark(rw, sp.n, word, phi.entry);
            mark(rw, sp.n, word, phi.back);
        }
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            mark(rw, sp.n, used, u.value);
            if (u.role == _PyTRACE_USE_ARG && requires_not_nan(ins->op, (int)u.index)) {
                mark(rw, sp.n, word, u.value);
            }
        }
    }
    _PyTracePass_ForIns(p, k) {
        const _PyJitIns *ins = &sp.ins[k];
        if (_PyJitRw_IsErased(rw, k) || ins->op != _PyJIT_OP_val_FloatWord || used[k] ||
            _PyJitIR_Case(ins) != 0) {
            continue;
        }
        _PyJitRef z = _PyJitRw_Resolve(rw, _PyJitV_val_FloatWord_sp(sp, k).z);
        if (z < sp.n && word[z]) {
            continue;
        }
        _PyJitRw_Erase(rw, k);
        stats->nan_checks++;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
