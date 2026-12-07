/* The trace backend's register allocation (pyjit/design/jit.md 6.10;
 * externs-and-call-backend.md 1.2, 2): liveness, a forward linear scan over
 * the trace's SSA order, and parallel moves.
 *
 * Each value has one location for its whole interval, a register of its
 * class (pycore_jit_target.h) or a spill slot, so an exit reads every
 * value of its snapshot from a fixed place.  The register file and the C
 * convention's preserved registers are the target's tables
 * (_PyTraceTarget_Regs, _PyTraceTarget_CAbi); this file names no register. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_jit_pass.h"      // _PyTrace_Work
#include "pycore_jit_target.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Allocation ------------------------------------------------------- */

static int
is_call(const _PyJitIR *ir, const _PyJitIns *ins)
{
    (void)ir;
    return _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL ||
           _PyTrace_OpRefDebugCalls(ins->op);
}

static void
use_at(_PyJitCodegen *c, _PyJitRef v, uint32_t at)
{
    if (c->end[v] < at) {
        c->end[v] = at;
    }
}

/* A use of v, in an operand or a snapshot, for test_done: whether the Bool
 * has other readers than the guard that follows it (saturating) */
static void
count_use(_PyJitCodegen *c, _PyJitRef v)
{
    if (c->uses[v] != UINT16_MAX) {
        c->uses[v]++;
    }
}

/* The intervals: from each value's definition to its last use or snapshot
 * reference; a value defined before the loop and used in it, and a phi,
 * live to the backedge (position nins) */
void
_PyTraceAlloc_Intervals(_PyJitCodegen *c)
{
    const _PyJitIR *ir = c->ir;
    uint32_t n = ir->nins;
    for (uint32_t k = 0; k < n; k++) {
        c->end[k] = k;
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_Loop) {
            c->loop = k;
        }
        if (ins->op == _PyJIT_OP_trace_Phi) {
            use_at(c, (_PyJitRef)k, n);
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
                    use_at(c, u.value, ins->op != _PyJIT_OP_trace_Phi ? k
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
scan_order(const _PyJitCodegen *c, int cls, uint8_t *order)
{
    const _PyTraceRegFile *file = &_PyTraceTarget_Regs[cls];
    uint32_t alloc = file->allocatable;
    if (cls == _PyTRACE_GPR) {
        alloc &= ~c->reserved_gprs;
    }
    uint32_t preserved = _PyTraceTarget_CAbi.preserved[cls];
    int n = 0;
    for (int kept = 0; kept < 2; kept++) {
        for (int r = 0; r < file->nregs; r++) {
            uint32_t bit = 1u << r;
            if ((alloc & bit) && ((preserved & bit) != 0) == kept) {
                order[n++] = (uint8_t)r;
            }
        }
    }
    return n;
}

static int
pinned_gpr(const _PyJitCodegen *c, const _PyJitIns *ins)
{
    if (!_PyJitOp_IsPinned(ins->op)) {
        return -1;
    }
    return ins->op == _PyJIT_OP_trace_Thread
        ? _PyJitCodegen_PinnedThread(c)
        : _PyJitCodegen_PinnedFrame(c);
}

static int
is_const(const _PyJitIR *ir, _PyJitRef v)
{
    return ir->ins[v].op == _PyJIT_OP_trace_Const;
}

static const _PyJitMachineRow *
constraint_of(const _PyJitIns *ins)
{
    if (_PyJit_Ops[ins->op].lowering != _PyJIT_LOWER_MACHINE) {
        return NULL;
    }
    return &_PyJit_Machine[ins->op];
}

/* The fixed registers the trace's ops clobber, each with a prefix count of
 * the positions that clobber it */
#define MAX_FIXED 8

/* The scan's state.  An entry of the active set is a value (an id below n)
 * or a hold (n + its index). */
typedef struct {
    _PyJitCodegen *c;
    const _PyJitIR *ir;
    uint32_t n;
    uint32_t *calls;            // calls[k]: the calls at positions below k
    int nfixed;
    uint8_t fixed_cls[MAX_FIXED], fixed_reg[MAX_FIXED];
    uint32_t *fixed_count[MAX_FIXED];   // [k]: clobbers below k
    int8_t *hint;               // a value's preferred register, or -1
    uint32_t *held;             // a value's hold with a register, or UINT32_MAX
    uint32_t *active;
    uint32_t nactive;
    int owner[_PyTRACE_NCLASSES][32];
    uint8_t order[_PyTRACE_NCLASSES][32];
    int norder[_PyTRACE_NCLASSES];
} Scan;

static uint32_t
last_of(const Scan *s, _PyJitRef v)
{
    return s->c->end[v] < s->n ? s->c->end[v] : s->n;
}

/* Whether v's interval has a call strictly inside: it lives across it */
static int
crosses(const Scan *s, _PyJitRef v)
{
    uint32_t last = last_of(s, v);
    return last > (uint32_t)v + 1 && s->calls[last] - s->calls[v + 1] > 0;
}

/* Whether an op at a position in [lo, hi] clobbers register r of class
 * cls.  A value defined at d with end e is live in (d, e]: its last
 * reference may be the snapshot of an exit after the clobber.  A load hold
 * is live in [start, end]: it is loaded before its start's lowering. */
static int
clobbered(const Scan *s, int cls, int r, uint32_t lo, uint32_t hi)
{
    if (lo > hi) {
        return 0;
    }
    for (int i = 0; i < s->nfixed; i++) {
        if (s->fixed_cls[i] == cls && s->fixed_reg[i] == r) {
            return s->fixed_count[i][hi + 1] - s->fixed_count[i][lo] > 0;
        }
    }
    return 0;
}

static uint32_t
entry_end(const Scan *s, uint32_t e)
{
    return e < s->n ? s->c->end[e] : s->c->holds[e - s->n].end;
}

static int
entry_class(const Scan *s, uint32_t e)
{
    _PyJitRef v = e < s->n ? (_PyJitRef)e : s->c->holds[e - s->n].value;
    return _PyJitCodegen_Class(s->ir, v);
}

static int
entry_reg(const Scan *s, uint32_t e)
{
    return e < s->n ? s->c->loc[e].reg : s->c->holds[e - s->n].reg;
}

static void
activate(Scan *s, uint32_t e, int cls, int reg)
{
    s->owner[cls][reg] = (int)e;
    s->active[s->nactive++] = e;
    if (e >= s->n) {
        _PyTraceHold *h = &s->c->holds[e - s->n];
        h->reg = (int8_t)reg;
        s->held[h->value] = e - s->n;
    }
}

/* Remove active entry a: its register is free */
static void
deactivate(Scan *s, uint32_t a)
{
    uint32_t e = s->active[a];
    s->owner[entry_class(s, e)][entry_reg(s, e)] = -1;
    if (e >= s->n) {
        s->held[s->c->holds[e - s->n].value] = UINT32_MAX;
    }
    s->active[a] = s->active[--s->nactive];
}

static void
deactivate_entry(Scan *s, uint32_t e)
{
    for (uint32_t a = 0; a < s->nactive; a++) {
        _PyTrace_Work.queries++;
        if (s->active[a] == e) {
            deactivate(s, a);
            return;
        }
    }
}

/* The register of operand 0 of k that k's result may take: operand 0's
 * interval ends at k and k's row allows it.  Its entry in *from. */
static int
reusable(Scan *s, _PyJitRef k, int cls, uint32_t *from)
{
    const _PyJitIns *ins = &s->ir->ins[k];
    const _PyJitMachineRow *con = constraint_of(ins);
    if (con == NULL || !con->reuse || ins->snap != _PyJIT_NO_SNAP || ins->nargs < 1) {
        return -1;
    }
    _PyJitRef v = _PyJitIR_Operands(s->ir, ins)[0];
    if (is_const(s->ir, v) || s->c->end[v] != k || _PyJitCodegen_Class(s->ir, v) != cls) {
        return -1;
    }
    _PyJitLoc l = s->c->loc[v];
    if ((l.where == _PyJIT_LOC_GPR || l.where == _PyJIT_LOC_FPR) &&
        s->owner[cls][l.reg] == (int)v) {
        *from = v;
        return l.reg;
    }
    if (s->held[v] != UINT32_MAX) {
        *from = s->n + s->held[v];
        return s->c->holds[s->held[v]].reg;
    }
    return -1;
}

/* A register for an interval of class cls live in [lo, hi] that crosses a
 * call or not: for k's result, operand 0's (reuse); the hint; then the
 * first free in the scan's order; -1 if none is free */
static int
pick(Scan *s, _PyJitRef k, int result, int cls, uint32_t lo, uint32_t hi, int across,
     int hint)
{
    uint32_t preserved = _PyTraceTarget_CAbi.preserved[cls];
#define SUITS(r) ((!across || (preserved & (1u << (r)))) && !clobbered(s, cls, (r), lo, hi))
    uint32_t from;
    int r = result ? reusable(s, k, cls, &from) : -1;
    if (r >= 0 && SUITS(r)) {
        deactivate_entry(s, from);
        return r;
    }
    if (hint >= 0 && !(cls == _PyTRACE_GPR && (s->c->reserved_gprs & (1u << hint))) &&
        s->owner[cls][hint] < 0 && SUITS(hint)) {
        return hint;
    }
    for (int i = 0; i < s->norder[cls]; i++) {
        r = s->order[cls][i];
        if (s->owner[cls][r] < 0 && SUITS(r)) {
            return r;
        }
    }
    return -1;
#undef SUITS
}

/* The active entry that ends last, after hi, whose register suits an
 * interval live in [lo, hi]: it gives its register up.  A value is spilled
 * for its whole life; a hold is dropped (its uses read the slot). */
static int
evict(Scan *s, int cls, uint32_t lo, uint32_t hi, int across, _PyJitRef *spilled)
{
    uint32_t preserved = _PyTraceTarget_CAbi.preserved[cls];
    if (across && preserved == 0) {
        return -1;
    }
    int victim = -1;
    for (uint32_t a = 0; a < s->nactive; a++) {
        uint32_t e = s->active[a];
        _PyTrace_Work.queries++;
        int r = entry_reg(s, e);
        if (entry_class(s, e) != cls || (across && !(preserved & (1u << r))) ||
            clobbered(s, cls, r, lo, hi)) {
            continue;
        }
        if (entry_end(s, e) > hi &&
            (victim < 0 || entry_end(s, e) > entry_end(s, s->active[victim]))) {
            victim = (int)a;
        }
    }
    if (victim < 0) {
        return -1;
    }
    uint32_t e = s->active[victim];
    int reg = entry_reg(s, e);
    deactivate(s, (uint32_t)victim);
    if (e < s->n) {
        /* A victim has held a register since its definition: its slot is
         * new, no free slot is known free that far back */
        s->c->loc[e] = (_PyJitLoc){_PyJIT_LOC_SPILL, 0, (uint16_t)s->c->nspills++};
        *spilled = (_PyJitRef)e;
        return reg;
    }
    s->c->holds[e - s->n].reg = -1;
    return reg;
}

/* The segment of a use at k, or of a definition at k: a call ends one
 * (its operands are read before it, its result is after it), and so do
 * the loop's header and backedge */
static uint32_t
segment(const Scan *s, uint32_t k, int def)
{
    uint32_t calls = s->calls[k] + (def ? (uint32_t)is_call(s->ir, &s->ir->ins[k]) : 0);
    return 2 * calls + (s->c->loop != UINT32_MAX && k > s->c->loop);
}

/* The holds of the values that cross a call, in order of their starts:
 * per value and segment, from its definition or its first use that wants
 * a register to its last such use */
static int
build_holds(Scan *s)
{
    _PyJitCodegen *c = s->c;
    const _PyJitIR *ir = s->ir;
    uint32_t n = s->n;
    size_t cap = n;
    for (uint32_t k = 0; k < n; k++) {
        cap += ir->ins[k].nargs;
    }
    c->holds = _PyJitZone_Alloc(ir->zone, cap * sizeof(_PyTraceHold));
    uint32_t *seg = _PyJitZone_Alloc(ir->zone, cap * sizeof(uint32_t));
    uint32_t *open = _PyJitZone_Alloc(ir->zone, (n + 1) * sizeof(uint32_t));
    if (c->holds == NULL || seg == NULL || open == NULL) {
        return -1;
    }
    memset(open, 0xFF, (n + 1) * sizeof(uint32_t));
    uint32_t nholds = 0;
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitMachineRow *con = constraint_of(ins);
        if (con != NULL && con->in == _PyTRACE_IN_REG) {
            const _PyJitRef *operands = _PyJitIR_Operands(ir, ins);
            uint32_t at = segment(s, k, 0);
            for (int i = 0; i < ins->nargs; i++) {
                _PyJitRef v = operands[i];
                _PyTrace_Work.queries++;
                if (is_const(ir, v) || pinned_gpr(c, &ir->ins[v]) >= 0 || !crosses(s, v)) {
                    continue;
                }
                uint32_t h = open[v];
                if (h != UINT32_MAX && seg[h] == at) {
                    c->holds[h].end = k;
                    continue;
                }
                seg[nholds] = at;
                c->holds[nholds] = (_PyTraceHold){v, k, k, -1, 0};
                open[v] = nholds++;
            }
        }
        if (_PyJitCodegen_HasResult(ins) && ins->op != _PyJIT_OP_trace_Phi &&
            ins->op != _PyJIT_OP_trace_Const && pinned_gpr(c, ins) < 0 &&
            crosses(s, (_PyJitRef)k)) {
            seg[nholds] = segment(s, k, 1);
            c->holds[nholds] = (_PyTraceHold){(_PyJitRef)k, k, k, -1, 1};
            open[k] = nholds++;
        }
    }
    c->nholds = nholds;
    return 0;
}

/* The preferred registers: a call's argument register for a value whose
 * interval ends as that argument, a call's result register for its result */
static void
hints(Scan *s)
{
    const _PyJitIR *ir = s->ir;
    memset(s->hint, 0xFF, s->n);
    for (uint32_t k = 0; k < s->n; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (info->lowering != _PyJIT_LOWER_CALL) {
            continue;
        }
        _PyTrace_Work.steps++;
        _PyTraceCallLayout layout;
        int to_area = info->out == _PyTRACE_OUT_AREA;
        if (_PyTraceAbi_Classify(&_PyTraceTarget_CAbi, &info->csig, &layout) < 0 ||
            info->csig.nargs != ins->nargs + to_area || info->outcomes == NULL) {
            continue;
        }
        const _PyJitRef *operands = _PyJitIR_Operands(ir, ins);
        if (_PyJitCodegen_CallCValueArea(ins->op) >= 0) {
            _PyJitRef v_meth = operands[0];
            _PyJitRef v_self = operands[1];
            if (!is_const(ir, v_meth) && s->c->end[v_meth] == k &&
                _PyJitCodegen_Class(ir, v_meth) == _PyTRACE_GPR) {
                s->hint[v_meth] = (int8_t)_PyTraceTarget_CAbi.results[_PyTRACE_GPR][0];
            }
            if (!is_const(ir, v_self) && s->c->end[v_self] == k &&
                _PyJitCodegen_Class(ir, v_self) == _PyTRACE_GPR) {
                s->hint[v_self] = (int8_t)_PyTraceTarget_CAbi.args[_PyTRACE_GPR][0];
            }
        }
        else {
            for (int i = 0; i < layout.nparts; i++) {
                const _PyTraceCPart *p = &layout.args[i];
                _PyTrace_Work.queries++;
                if (p->arg >= ins->nargs || info->csig.args[p->arg].kind == _PyTRACE_C_AGG ||
                    (p->at.where != _PyJIT_LOC_GPR && p->at.where != _PyJIT_LOC_FPR)) {
                    continue;
                }
                _PyJitRef v = operands[p->arg];
                int cls = p->at.where == _PyJIT_LOC_FPR ? _PyTRACE_FPR : _PyTRACE_GPR;
                if (!is_const(ir, v) && s->c->end[v] == k && _PyJitCodegen_Class(ir, v) == cls) {
                    s->hint[v] = (int8_t)p->at.reg;
                }
            }
        }
        /* The result: the register of its case's payload part */
        if (!_PyJitCodegen_HasResult(ins) || layout.result_in_memory) {
            continue;
        }
        const _PyTraceCOutcome *o = &info->outcomes[info->ncases > 1 ? _PyJitIR_Case(ins) : 0];
        if (o->payload <= _PyTRACE_PART_R1 && o->payload - _PyTRACE_PART_R0 < layout.nresult) {
            _PyJitLoc at = layout.result[o->payload - _PyTRACE_PART_R0].at;
            int cls = at.where == _PyJIT_LOC_FPR ? _PyTRACE_FPR : _PyTRACE_GPR;
            if ((at.where == _PyJIT_LOC_GPR || at.where == _PyJIT_LOC_FPR) &&
                _PyJitCodegen_Class(ir, (_PyJitRef)k) == cls) {
                s->hint[k] = (int8_t)at.reg;
            }
        }
    }
}

/* Forward linear scan (Poletto and Sarkar) with holds
 * (externs-and-call-backend.md 4.2-4.6).  At each position: expire the
 * intervals and holds that ended, allocate the load holds that start, then
 * the result, then its definition's hold.
 * - A value that crosses no call takes a register of its class, caller-saved
 *   first: operand 0's when its row allows reuse, its hint, the first free;
 *   under pressure the active entry that ends last gives up its register.
 * - A value that crosses a call takes a register the C convention preserves
 *   (first come); else it is split: a slot, stored at its definition, and
 *   registers in its holds, which never cross a call.
 * - A register that an op clobbers is taken only by intervals with no such
 *   op inside them.
 * - trace.Const takes nothing: its location is the trace's constant.
 * Results never share an operand's register but by reuse: intervals end
 * strictly before the position they are freed at. */
void
_PyTraceAlloc_Allocate(_PyJitCodegen *c)
{
    const _PyJitIR *ir = c->ir;
    uint32_t n = ir->nins;
    _PyJitZone *zone = ir->zone;
    Scan s = {.c = c, .ir = ir, .n = n};
    s.calls = _PyJitZone_Alloc(zone, (n + 2) * sizeof(uint32_t));
    s.hint = _PyJitZone_Alloc(zone, n + 1);
    s.held = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    /* The spilled intervals by the position they end at, each a list
     * through spill_next, and the slots of those that ended: a slot holds
     * one interval at a time (an exit reads a value from its slot while its
     * interval, extended by the snapshots, lasts).  Each spilled interval
     * is expired once, at its end. */
    _PyJitRef *spill_head = _PyJitZone_Alloc(zone, (n + 2) * sizeof(_PyJitRef));
    _PyJitRef *spill_next = _PyJitZone_Alloc(zone, (n + 1) * sizeof(_PyJitRef));
    uint16_t *free_slots = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint16_t));
    c->cur = _PyJitZone_Alloc(zone, (n + 1) * sizeof(_PyJitLoc));
    c->consts = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint64_t));
    c->const_label = _PyJitZone_Alloc(zone, (n + 1) * sizeof(int));
    uint32_t nfree = 0;
    if (s.calls == NULL || s.hint == NULL || s.held == NULL || spill_head == NULL ||
        spill_next == NULL || free_slots == NULL || c->cur == NULL || c->consts == NULL ||
        c->const_label == NULL) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    memset(spill_head, 0xFF, (n + 2) * sizeof(_PyJitRef));
    memset(s.held, 0xFF, (n + 1) * sizeof(uint32_t));
    s.calls[0] = 0;
    uint32_t clobbers[_PyTRACE_NCLASSES] = {0};
    for (uint32_t k = 0; k < n; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        s.calls[k + 1] = s.calls[k] + (uint32_t)is_call(ir, ins);
        const _PyJitMachineRow *con = constraint_of(ins);
        if (con != NULL) {
            for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
                clobbers[cls] |= _PyTraceTarget_Rows[ins->op].clobbers[cls] &
                                 _PyTraceTarget_Regs[cls].allocatable;
            }
        }
        if (ins->op == _PyJIT_OP_trace_Const) {
            if (c->nconsts > UINT16_MAX) {
                _PyTRACE_FAIL(c, "too many constants");
            }
            c->loc[k] = (_PyJitLoc){_PyJIT_LOC_CONST, 0, (uint16_t)c->nconsts};
            c->const_label[c->nconsts] = -1;
            c->consts[c->nconsts++] = (uint64_t)_PyJitV_trace_Const_of(ir, k).value;
        }
        else {
            int pr = pinned_gpr(c, ins);
            if (pr >= 0) {
                c->loc[k] = _PyJitLoc_Reg(_PyTRACE_GPR, pr);
            }
        }
    }
    s.calls[n + 1] = s.calls[n];
    /* A prefix count per clobbered register: [k] counts the positions
     * below k whose op clobbers it */
    for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
        for (int r = 0; r < 32; r++) {
            if (!(clobbers[cls] & (1u << r))) {
                continue;
            }
            if (s.nfixed == MAX_FIXED) {
                _PyTRACE_FAIL(c, "more than %d fixed registers", MAX_FIXED);
            }
            uint32_t *count = _PyJitZone_Alloc(zone, (n + 2) * sizeof(uint32_t));
            if (count == NULL) {
                _PyTRACE_FAIL(c, "out of memory");
            }
            count[0] = 0;
            for (uint32_t k = 0; k < n; k++) {
                _PyTrace_Work.steps++;
                const _PyJitMachineRow *con = constraint_of(&ir->ins[k]);
                count[k + 1] = count[k] + (con != NULL &&
                                           (_PyTraceTarget_Rows[ir->ins[k].op].clobbers[cls] &
                                            (1u << r)));
            }
            count[n + 1] = count[n];
            s.fixed_cls[s.nfixed] = (uint8_t)cls;
            s.fixed_reg[s.nfixed] = (uint8_t)r;
            s.fixed_count[s.nfixed++] = count;
        }
    }
    if (build_holds(&s) < 0) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    s.active = _PyJitZone_Alloc(zone, (n + c->nholds + 1) * sizeof(uint32_t));
    c->live = _PyJitZone_Alloc(zone, (c->nholds + 1) * sizeof(uint32_t));
    if (s.active == NULL || c->live == NULL) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    hints(&s);
    for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
        s.norder[cls] = scan_order(c, cls, s.order[cls]);
        for (int r = 0; r < 32; r++) {
            s.owner[cls][r] = -1;
        }
    }
#define SPILL(v) do {                                    \
        uint32_t end_ = c->end[v] < n ? c->end[v] : n;   \
        spill_next[v] = spill_head[end_];                \
        spill_head[end_] = (_PyJitRef)(v);             \
    } while (0)
    uint32_t next = 0;
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        /* Expire the entries that ended before k: those in registers (a
         * bounded set), and the spilled values that ended at k - 1 */
        for (uint32_t a = 0; a < s.nactive;) {
            _PyTrace_Work.queries++;
            if (entry_end(&s, s.active[a]) < k) {
                deactivate(&s, a);
                continue;
            }
            a++;
        }
        if (k > 0) {
            for (_PyJitRef v = spill_head[k - 1]; v != _PyJIT_NO_REF; v = spill_next[v]) {
                _PyTrace_Work.queries++;
                free_slots[nfree++] = c->loc[v].spill;
            }
        }
        /* The load holds that start at k, of values that have a slot: they
         * take a free register or none, and evict nothing */
        for (; next < c->nholds && c->holds[next].start == k && !c->holds[next].def; next++) {
            _PyTraceHold *h = &c->holds[next];
            _PyTrace_Work.queries++;
            if (c->loc[h->value].where != _PyJIT_LOC_SPILL) {
                continue;
            }
            int cls = _PyJitCodegen_Class(ir, h->value);
            int reg = pick(&s, k, 0, cls, h->start, h->end, 0, -1);
            if (reg >= 0) {
                activate(&s, n + next, cls, reg);
            }
        }
        const _PyJitIns *ins = &ir->ins[k];
        if (!_PyJitCodegen_HasResult(ins) || ins->op == _PyJIT_OP_trace_Const ||
            pinned_gpr(c, ins) >= 0) {
            continue;
        }
        uint32_t last = last_of(&s, (_PyJitRef)k);
        int across = crosses(&s, (_PyJitRef)k);
        int cls = _PyJitCodegen_Class(ir, (_PyJitRef)k);
        int reg = pick(&s, (_PyJitRef)k, 1, cls, k + 1, last, across, s.hint[k]);
        if (reg < 0) {
            _PyJitRef victim = _PyJIT_NO_REF;
            reg = evict(&s, cls, k + 1, last, across, &victim);
            if (victim != _PyJIT_NO_REF) {
                SPILL(victim);
            }
        }
        if (reg < 0) {
            uint16_t slot = nfree ? free_slots[--nfree] : (uint16_t)c->nspills++;
            c->loc[k] = (_PyJitLoc){_PyJIT_LOC_SPILL, 0, slot};
            SPILL(k);
        }
        else {
            c->loc[k] = _PyJitLoc_Reg(cls, reg);
            activate(&s, k, cls, reg);
        }
        /* Its definition's hold, if it is split and used in its first
         * stretch */
        if (next < c->nholds && c->holds[next].start == k && c->holds[next].def) {
            _PyTraceHold *h = &c->holds[next];
            if (c->loc[k].where == _PyJIT_LOC_SPILL && h->end > h->start) {
                int r = pick(&s, (_PyJitRef)k, 1, cls, k + 1, h->end, 0, s.hint[k]);
                if (r >= 0) {
                    activate(&s, n + next, cls, r);
                }
            }
            next++;
        }
        if (c->nspills > UINT16_MAX) {
            _PyTRACE_FAIL(c, "too many spill slots");
        }
    }
#undef SPILL
    for (uint32_t k = 0; k < n; k++) {
        c->cur[k] = c->loc[k];
    }
}

void
_PyTraceAlloc_Enter(_PyJitCodegen *c, uint32_t k)
{
    const _PyJitIR *ir = c->ir;
    for (int i = 0; i < c->nlive;) {
        _PyTraceHold *h = &c->holds[c->live[i]];
        if (h->end < k) {
            c->cur[h->value] = c->loc[h->value];
            c->live[i] = c->live[--c->nlive];
            continue;
        }
        i++;
    }
    for (; c->next_hold < c->nholds && c->holds[c->next_hold].start <= k; c->next_hold++) {
        _PyTraceHold *h = &c->holds[c->next_hold];
        if (h->reg < 0) {
            continue;
        }
        int cls = _PyJitCodegen_Class(ir, h->value);
        _PyJitLoc reg = _PyJitLoc_Reg(cls, h->reg);
        if (!h->def) {
            _PyTraceTarget_Move(c, reg, c->loc[h->value], cls);
        }
        c->cur[h->value] = reg;
        c->live[c->nlive++] = c->next_hold;
    }
}

void
_PyJitCodegen_Define(_PyJitCodegen *c, _PyJitRef k)
{
    _PyJitLoc l = c->cur[k];
    if ((l.where == _PyJIT_LOC_GPR || l.where == _PyJIT_LOC_FPR) &&
        c->loc[k].where == _PyJIT_LOC_SPILL) {
        _PyTraceTarget_Move(c, c->loc[k], l, _PyJitCodegen_Class(c->ir, k));
    }
}

/* ---- Parallel moves ---------------------------------------------------- */

/* A cycle goes through the class's cycle register */
void
_PyTraceAlloc_ParallelMove(_PyJitCodegen *c, _PyTraceMove *m, int n)
{
    for (int i = 0; i < n;) {
        if (_PyJitLoc_Equal(m[i].dst, m[i].src)) {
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
                if (j != i && _PyJitLoc_Equal(m[j].src, m[i].dst)) {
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
        _PyJitLoc parked = m[0].dst;
        int cls = m[0].cls;
        _PyJitLoc scratch = _PyJitLoc_Reg(cls, _PyTraceTarget_Regs[cls].cycle);
        _PyTraceTarget_Move(c, scratch, parked, cls);
        for (int j = 0; j < n; j++) {
            if (_PyJitLoc_Equal(m[j].src, parked)) {
                m[j].src = scratch;
            }
        }
    }
}

#endif  /* _PY_JIT_SUPPORTED */
