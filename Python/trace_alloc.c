/* The trace backend's register allocation (pyjit/design/jit.md 6.10;
 * externs-and-call-backend.md 1.2, 2): liveness, a forward linear scan over
 * the trace's SSA order, and parallel moves.
 *
 * Each value has one location for its whole interval, a register of its
 * class (pycore_trace_target.h) or a spill slot, so an exit reads every
 * value of its snapshot from a fixed place.  The register file and the C
 * convention's preserved registers are the target's tables
 * (_PyTraceTarget_Regs, _PyTraceTarget_CAbi); this file names no register. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"      // _PyTrace_Work
#include "pycore_trace_target.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Allocation ------------------------------------------------------- */

static int
is_call(const _PyTraceIR *ir, const _PyTraceIns *ins)
{
    if (_PyTrace_Ops[ins->op].lowering == _PyTRACE_LOWER_CALL) {
        return 1;
    }
#ifdef Py_REF_DEBUG
    if (ins->op == _PyTRACE_OP_own_Dup || ins->op == _PyTRACE_OP_own_Close) {
        return 1;
    }
#endif
    (void)ir;
    return 0;
}

static void
use_at(_PyTraceCodegen *c, _PyTraceRef v, uint32_t at)
{
    if (c->end[v] < at) {
        c->end[v] = at;
    }
}

/* A use of v, in an operand or a snapshot, for test_done: whether the Bool
 * has other readers than the guard that follows it (saturating) */
static void
count_use(_PyTraceCodegen *c, _PyTraceRef v)
{
    if (c->uses[v] != UINT16_MAX) {
        c->uses[v]++;
    }
}

/* The intervals: from each value's definition to its last use or snapshot
 * reference; a value defined before the loop and used in it, and a phi,
 * live to the backedge (position nins) */
void
_PyTraceAlloc_Intervals(_PyTraceCodegen *c)
{
    const _PyTraceIR *ir = c->ir;
    uint32_t n = ir->nins;
    for (uint32_t k = 0; k < n; k++) {
        c->end[k] = k;
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        const _PyTraceIns *ins = &ir->ins[k];
        if (ins->op == _PyTRACE_OP_trace_Loop) {
            c->loop = k;
        }
        if (ins->op == _PyTRACE_OP_trace_Phi) {
            use_at(c, (_PyTraceRef)k, n);
        }
        /* A call's guard reads its snapshot after the call */
        uint32_t snap_at = is_call(ir, ins) ? k + 1 : k;
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            switch (u.role) {
                case _PyTRACE_USE_ARG:
                    /* A phi's entry value moves at the loop, its backedge
                     * value at the backedge */
                    use_at(c, u.value, ins->op != _PyTRACE_OP_trace_Phi ? k
                                       : u.index == 0 ? c->loop : n);
                    break;
                case _PyTRACE_USE_KEEPER:
                    /* A keeper is not read */
                    continue;
                case _PyTRACE_USE_COMMITTED:
                    /* A committed home is not read */
                    continue;
                case _PyTRACE_USE_FRAME:
                    /* The root's pointer is the trace's frame, which the
                     * exit has */
                    if (u.index == 0) {
                        continue;
                    }
                    use_at(c, u.value, snap_at);
                    break;
                default:
                    use_at(c, u.value, snap_at);
                    break;
            }
            /* A snapshot reads a test as any other value: it stays a Bool */
            count_use(c, u.value);
        }
    }
    if (c->loop != UINT32_MAX) {
        for (uint32_t k = 0; k < c->loop; k++) {
            if (c->end[k] > c->loop) {
                c->end[k] = n;
            }
        }
    }
}

/* The registers of class cls in the scan's order: those a C call
 * clobbers, then those it preserves, each by number */
static int
scan_order(int cls, uint8_t *order)
{
    const _PyTraceRegFile *file = &_PyTraceTarget_Regs[cls];
    uint32_t preserved = _PyTraceTarget_CAbi.preserved[cls];
    int n = 0;
    for (int kept = 0; kept < 2; kept++) {
        for (int r = 0; r < file->nregs; r++) {
            uint32_t bit = 1u << r;
            if ((file->allocatable & bit) && ((preserved & bit) != 0) == kept) {
                order[n++] = (uint8_t)r;
            }
        }
    }
    return n;
}

/* Forward linear scan (Poletto and Sarkar): each value gets a register or,
 * when none is free, the value whose interval ends last gives up its
 * register for its whole life.  An interval that crosses a call takes a
 * register the C convention preserves or a spill slot; a class with none
 * (doubles, on SysV) spills it.  Results never share an operand's register:
 * intervals end strictly before the position they are freed at. */
void
_PyTraceAlloc_Allocate(_PyTraceCodegen *c)
{
    const _PyTraceIR *ir = c->ir;
    uint32_t n = ir->nins;
    /* calls[k]: the calls at positions below k */
    _PyTraceZone *zone = ir->zone;
    uint32_t *calls = _PyTraceZone_Alloc(zone, (n + 2) * sizeof(uint32_t));
    _PyTraceRef *active = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(_PyTraceRef));
    /* The spilled intervals by the position they end at, each a list
     * through spill_next, and the slots of those that ended: a slot holds
     * one interval at a time (an exit reads a value from its slot while its
     * interval, extended by the snapshots, lasts).  Each spilled interval
     * is expired once, at its end. */
    _PyTraceRef *spill_head = _PyTraceZone_Alloc(zone, (n + 2) * sizeof(_PyTraceRef));
    _PyTraceRef *spill_next = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(_PyTraceRef));
    uint16_t *free_slots = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(uint16_t));
    uint32_t nfree = 0;
    if (calls == NULL || active == NULL || spill_head == NULL || spill_next == NULL ||
        free_slots == NULL) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    memset(spill_head, 0xFF, (n + 2) * sizeof(_PyTraceRef));
    for (uint32_t k = 0; k < n; k++) {
        calls[k + 1] = calls[k] + (uint32_t)is_call(ir, &ir->ins[k]);
    }
    calls[n + 1] = calls[n];
    uint32_t nactive = 0;
    uint8_t order[_PyTRACE_NCLASSES][32];
    int norder[_PyTRACE_NCLASSES];
    int owner[_PyTRACE_NCLASSES][32];
    for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
        norder[cls] = scan_order(cls, order[cls]);
        for (int r = 0; r < 32; r++) {
            owner[cls][r] = -1;
        }
    }
#define SPILL(v) do {                                    \
        uint32_t end_ = c->end[v] < n ? c->end[v] : n;   \
        spill_next[v] = spill_head[end_];                \
        spill_head[end_] = (_PyTraceRef)(v);             \
    } while (0)
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        /* Expire the intervals that ended before k: those in registers (a
         * bounded set), and the spilled ones that ended at k - 1 */
        for (uint32_t a = 0; a < nactive;) {
            _PyTraceRef v = active[a];
            _PyTrace_Work.queries++;
            if (c->end[v] < k) {
                owner[_PyTraceCodegen_Class(ir, v)][c->loc[v].reg] = -1;
                active[a] = active[--nactive];
                continue;
            }
            a++;
        }
        if (k > 0) {
            for (_PyTraceRef v = spill_head[k - 1]; v != _PyTRACE_NO_REF; v = spill_next[v]) {
                _PyTrace_Work.queries++;
                free_slots[nfree++] = c->loc[v].spill;
            }
        }
        const _PyTraceIns *ins = &ir->ins[k];
        if (!_PyTraceCodegen_HasResult(ins)) {
            continue;
        }
        /* Calls strictly inside the interval: k < p < end */
        uint32_t last = c->end[k] < n ? c->end[k] : n;
        int crosses = last > k + 1 && calls[last] - calls[k + 1] > 0;
        int cls = _PyTraceCodegen_Class(ir, (_PyTraceRef)k);
        uint32_t preserved = _PyTraceTarget_CAbi.preserved[cls];
#define SUITS(r) (!crosses || (preserved & (1u << (r))))
        int reg = -1;
        for (int i = 0; i < norder[cls]; i++) {
            int r = order[cls][i];
            if (owner[cls][r] < 0 && SUITS(r)) {
                reg = r;
                break;
            }
        }
        if (reg < 0 && (!crosses || preserved != 0)) {
            /* Take the register of the interval that ends last, if it ends
             * after this one and its register suits this one */
            int victim = -1;
            for (uint32_t a = 0; a < nactive; a++) {
                _PyTraceRef v = active[a];
                _PyTrace_Work.queries++;
                _PyTraceLoc l = c->loc[v];
                int suits = _PyTraceCodegen_Class(ir, v) == cls && SUITS(l.reg);
                if (suits && c->end[v] > c->end[k] &&
                    (victim < 0 || c->end[v] > c->end[active[victim]])) {
                    victim = (int)a;
                }
            }
            if (victim >= 0) {
                _PyTraceRef v = active[victim];
                reg = c->loc[v].reg;
                /* A victim has held a register since its definition: its
                 * slot is new, no free slot is known free that far back */
                c->loc[v] = (_PyTraceLoc){_PyTRACE_LOC_SPILL, 0, (uint16_t)c->nspills++};
                SPILL(v);
                active[victim] = active[--nactive];
            }
        }
        if (reg < 0) {
            uint16_t slot = nfree ? free_slots[--nfree] : (uint16_t)c->nspills++;
            c->loc[k] = (_PyTraceLoc){_PyTRACE_LOC_SPILL, 0, slot};
            SPILL(k);
        }
        else {
            c->loc[k] = _PyTraceLoc_Reg(cls, reg);
            owner[cls][reg] = (int)k;
        }
        if (c->loc[k].where != _PyTRACE_LOC_SPILL) {
            active[nactive++] = (_PyTraceRef)k;
        }
        if (c->nspills > UINT16_MAX) {
            _PyTRACE_FAIL(c, "too many spill slots");
        }
    }
#undef SUITS
#undef SPILL
}

/* ---- Parallel moves ---------------------------------------------------- */

/* A cycle goes through the class's cycle register */
void
_PyTraceAlloc_ParallelMove(_PyTraceCodegen *c, _PyTraceMove *m, int n)
{
    for (int i = 0; i < n;) {
        if (_PyTraceLoc_Equal(m[i].dst, m[i].src)) {
            m[i] = m[--n];
            continue;
        }
        i++;
    }
    while (n > 0) {
        int done = 0;
        for (int i = 0; i < n; i++) {
            int blocked = 0;
            for (int j = 0; j < n; j++) {
                if (j != i && _PyTraceLoc_Equal(m[j].src, m[i].dst)) {
                    blocked = 1;
                    break;
                }
            }
            if (!blocked) {
                _PyTraceTarget_Move(c, m[i].dst, m[i].src, m[i].cls);
                m[i] = m[--n];
                done = 1;
                break;
            }
        }
        if (done) {
            continue;
        }
        /* A cycle: park the first move's destination in scratch */
        _PyTraceLoc parked = m[0].dst;
        int cls = m[0].cls;
        _PyTraceLoc scratch = _PyTraceLoc_Reg(cls, _PyTraceTarget_Regs[cls].cycle);
        _PyTraceTarget_Move(c, scratch, parked, cls);
        for (int j = 0; j < n; j++) {
            if (_PyTraceLoc_Equal(m[j].src, parked)) {
                m[j].src = scratch;
            }
        }
    }
}

#endif  /* _PY_JIT_SUPPORTED */
