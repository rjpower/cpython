/* Dead code elimination (pyjit/design/jit.md 6.8, pass 6), a whole-trace
   pass: an instruction that is no root and that nothing live uses goes.
   Roots: guards, the loop and its phis, effects, cases, snapshots, own.Dup
   and the frame's values.  A snapshot's references are uses, and a home's
   borrow keeps its keeper.  Two backward sweeps: linear.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

static int
is_root(const _PyTraceIns *ins)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    switch (ins->op) {
        case _PyTRACE_OP_trace_Guard:
        case _PyTRACE_OP_trace_Loop:
        case _PyTRACE_OP_trace_Phi:
        case _PyTRACE_OP_trace_Thread:
        case _PyTRACE_OP_trace_Frame:
        case _PyTRACE_OP_own_Dup:
            return 1;
    }
    return info->ncases > 1 || info->test_only || ins->snap != _PyTRACE_NO_SNAP ||
           (info->effects & ~_PyTRACE_EFFECT_reads) != 0;
}

static void
mark(const _PyTracePass *p, uint8_t *live, _PyTraceRef v)
{
    v = _PyTraceRw_Resolve(p, v);
    if (v < p->n) {
        live[v] = 1;
    }
}

int
_PyTracePass_Dce(_PyTracePass *p)
{
    const _PyTraceIR *ir = p->ir;
    uint8_t *live = _PyTraceZone_Alloc(ir->zone, p->n + 1);
    if (live == NULL) {
        return -1;
    }
    _PyTracePass_ForInsBackward(p, k) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (p->erased[k]) {
            continue;
        }
        if (is_root(ins)) {
            live[k] = 1;
        }
        /* A phi's backedge value is defined after it */
        if (ins->op == _PyTRACE_OP_trace_Phi) {
            mark(p, live, _PyTraceV_trace_Phi_in(ir, ins).back);
        }
    }
    _PyTracePass_ForInsBackward(p, k) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (p->erased[k]) {
            continue;
        }
        if (!live[k]) {
            _PyTraceRw_Erase(p, k);
            p->stats->dead++;
            p->stats->dead_loads += ins->op == _PyTRACE_OP_obj_LoadField ||
                                    ins->op == _PyTRACE_OP_mem_Load8 ||
                                    ins->op == _PyTRACE_OP_mem_Load16 ||
                                    ins->op == _PyTRACE_OP_mem_Load32 ||
                                    ins->op == _PyTRACE_OP_mem_Load64;
            continue;
        }
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            _PyTraceRef v = _PyTraceRw_Resolve(p, u.value);
            mark(p, live, v);
            /* A home's borrow needs its keeper where the exit stores it */
            if ((u.role == _PyTRACE_USE_HOME || u.role == _PyTRACE_USE_COMMITTED) &&
                v < p->n && ir->ins[v].keeper != _PyTRACE_NO_REF) {
                mark(p, live, ir->ins[v].keeper);
            }
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
