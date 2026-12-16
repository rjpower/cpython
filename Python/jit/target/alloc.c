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
#include "jit_pass.h"      // _PyTrace_Work
#include "jit_target.h"
#include "pycore_lock.h"            // PyMutex

#ifdef _PY_JIT_SUPPORTED

/* ---- Allocation ------------------------------------------------------- */

/* Compact 1-byte-per-op metadata table for _PyTraceAlloc_Allocate() so the
 * linear scan never strides through the large _PyJit_Ops[] / _PyJit_Machine[]
 * tables in its hot loops. */
enum {
    AOF_CALL       = 1 << 0,
    AOF_PINNED     = 1 << 1,
    AOF_REUSE      = 1 << 2,
    AOF_IN_REG     = 1 << 3,
    AOF_CLOBBER    = 1 << 4,
    AOF_CONST      = 1 << 5,
    AOF_LOWER_CALL = 1 << 6,
};

static uint8_t alloc_op_flags[_PyJIT_OP_COUNT];
static int alloc_op_flags_ready = 0;
static PyMutex alloc_op_flags_mutex = {0};

static Py_NO_INLINE const uint8_t *
init_alloc_op_flags(void)
{
    PyMutex_Lock(&alloc_op_flags_mutex);
    if (!_Py_atomic_load_int_relaxed(&alloc_op_flags_ready)) {
        for (int op = 0; op < _PyJIT_OP_COUNT; op++) {
            const _PyJitOpInfo *info = &_PyJit_Ops[op];
            uint8_t fl = 0;
            if (info->lowering == _PyJIT_LOWER_CALL) {
                fl |= AOF_CALL | AOF_LOWER_CALL;
            }
            else if (_PyTrace_OpRefDebugCalls(op)) {
                fl |= AOF_CALL;
            }
            if (_PyJitOp_IsPinned((uint16_t)op)) {
                fl |= AOF_PINNED;
            }
            if (op == _PyJIT_OP_trace_Const) {
                fl |= AOF_CONST;
            }
            if (info->lowering == _PyJIT_LOWER_MACHINE) {
                if (_PyJit_Machine[op].reuse) {
                    fl |= AOF_REUSE;
                }
                if (_PyJit_Machine[op].in == _PyTRACE_IN_REG) {
                    fl |= AOF_IN_REG;
                }
                for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
                    if (_PyTraceTarget_Rows[op].clobbers[cls] &
                        _PyTraceTarget_Regs[cls].allocatable) {
                        fl |= AOF_CLOBBER;
                        break;
                    }
                }
            }
            alloc_op_flags[op] = fl;
        }
        _Py_atomic_store_int_release(&alloc_op_flags_ready, 1);
    }
    PyMutex_Unlock(&alloc_op_flags_mutex);
    return alloc_op_flags;
}

static inline const uint8_t *
get_alloc_op_flags(void)
{
    if (Py_UNLIKELY(!_Py_atomic_load_int_acquire(&alloc_op_flags_ready))) {
        return init_alloc_op_flags();
    }
    return alloc_op_flags;
}

static inline int
is_call(const _PyJitIR *ir, const _PyJitIns *ins)
{
    (void)ir;
    return _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL ||
           _PyTrace_OpRefDebugCalls(ins->op);
}

static inline void
use_at(_PyJitCodegen *c, _PyJitRef v, uint32_t at)
{
    if (c->end[v] < at) {
        c->end[v] = at;
    }
}

/* A use of v, in an operand or a snapshot, for test_done: whether the Bool
 * has other readers than the guard that follows it (saturating) */
static inline void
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
    uint32_t *end = c->end;
    uint16_t *uses = c->uses;
    for (uint32_t k = 0; k < n; k++) {
        end[k] = k;
    }
    uint64_t visits = 0;
    for (uint32_t k = 0; k < n; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_trace_Loop) {
            c->loop = k;
        }
        if (ins->snap == _PyJIT_NO_SNAP && ins->op != _PyJIT_OP_trace_Phi) {
            const _PyJitRef *operands = _PyJitIR_Operands(ir, ins);
            int nargs = ins->nargs;
            visits += (uint64_t)nargs;
            for (int i = 0; i < nargs; i++) {
                _PyJitRef v = operands[i];
                if (end[v] < k) {
                    end[v] = k;
                }
                if (uses[v] != UINT16_MAX) {
                    uses[v]++;
                }
            }
            continue;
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
    _PyTrace_Work.steps += n;
    _PyTrace_Work.visits += visits;
    if (c->loop != UINT32_MAX) {
        for (uint32_t k = 0; k < c->loop; k++) {
            if (end[k] > c->loop) {
                end[k] = n;
            }
        }
    }
}

static inline int
pinned_gpr_fast(const _PyJitCodegen *c, uint16_t op, uint8_t fl)
{
    if (!(fl & AOF_PINNED)) {
        return -1;
    }
    return op == _PyJIT_OP_trace_Thread
        ? _PyJitCodegen_PinnedThread(c)
        : _PyJitCodegen_PinnedFrame(c);
}

static inline int
is_const(const _PyJitIR *ir, _PyJitRef v)
{
    return ir->ins[v].op == _PyJIT_OP_trace_Const;
}

/* The fixed registers the trace's ops clobber, each with a prefix count of
 * the positions that clobber it */
#define MAX_FIXED 8
#define MAX_REGS_PER_CLASS \
    ((_PyTRACE_TARGET_NGPR > _PyTRACE_TARGET_NFPR) ? _PyTRACE_TARGET_NGPR : _PyTRACE_TARGET_NFPR)
#define MAX_ACTIVE (_PyTRACE_TARGET_NGPR + _PyTRACE_TARGET_NFPR)
#define ALLOC_STACK_N 64

/* The scan's state.  An entry of the active set is a value (an id below n)
 * or a hold (n + its index).  At most MAX_ACTIVE entries can ever hold
 * registers simultaneously. */
typedef struct {
    _PyJitCodegen *c;
    const _PyJitIR *ir;
    const uint8_t *op_flags;
    uint32_t n;
    uint32_t *calls;            // calls[k]: the calls at positions below k (NULL if no calls)
    int nfixed;
    uint8_t fixed_cls[MAX_FIXED], fixed_reg[MAX_FIXED];
    uint32_t *fixed_count[MAX_FIXED];   // [k]: clobbers below k
    int8_t *hint;               // a value's preferred register, or -1 (NULL if no calls)
    uint32_t *held;             // a value's hold with a register, or UINT32_MAX
    int has_holds;
    _PyJitRef *spill_head;      // lazy spill free-list heads (NULL until first spill)
    _PyJitRef *spill_next;
    uint16_t *free_slots;
    _PyJitRef evict_victim;
    uint32_t nactive;
    uint32_t min_end;           // lower bound on active_end[0..nactive-1]
    uint32_t active[MAX_ACTIVE];
    uint32_t active_end[MAX_ACTIVE];
    uint8_t active_cls[MAX_ACTIVE];
    uint8_t active_reg[MAX_ACTIVE];
    uint32_t free_mask[_PyTRACE_NCLASSES];
    uint32_t alloc_mask[_PyTRACE_NCLASSES];
    uint32_t caller_mask[_PyTRACE_NCLASSES];
    uint32_t callee_mask[_PyTRACE_NCLASSES];
    int owner[_PyTRACE_NCLASSES][MAX_REGS_PER_CLASS];
    uint8_t active_pos[_PyTRACE_NCLASSES][MAX_REGS_PER_CLASS];
} Scan;

static inline uint32_t
last_of(const Scan *s, _PyJitRef v)
{
    uint32_t e = s->c->end[v];
    return e < s->n ? e : s->n;
}

/* Whether v's interval has a call strictly inside: it lives across it */
static inline int
crosses(const Scan *s, _PyJitRef v)
{
    uint32_t last = last_of(s, v);
    return last > (uint32_t)v + 1 && s->calls[last] - s->calls[v + 1] > 0;
}

static inline uint32_t
clobbered_mask(const Scan *s, int cls, uint32_t lo, uint32_t hi)
{
    uint32_t mask = 0;
    if (s->nfixed > 0 && lo <= hi) {
        for (int i = 0; i < s->nfixed; i++) {
            if (s->fixed_cls[i] == cls &&
                s->fixed_count[i][hi + 1] != s->fixed_count[i][lo]) {
                mask |= (1u << s->fixed_reg[i]);
            }
        }
    }
    return mask;
}

static inline void
activate(Scan *s, uint32_t e, int cls, int reg, uint32_t end)
{
    s->owner[cls][reg] = (int)e;
    s->free_mask[cls] &= ~(1u << reg);
    uint32_t idx = s->nactive++;
    s->active_pos[cls][reg] = (uint8_t)idx;
    s->active[idx] = e;
    s->active_end[idx] = end;
    s->active_cls[idx] = (uint8_t)cls;
    s->active_reg[idx] = (uint8_t)reg;
    if (end < s->min_end) {
        s->min_end = end;
    }
    if (e >= s->n) {
        _PyTraceHold *h = &s->c->holds[e - s->n];
        h->reg = (int8_t)reg;
        s->held[h->value] = e - s->n;
    }
}

/* Remove active entry a: its register is free */
static inline void
deactivate(Scan *s, uint32_t a)
{
    uint32_t e = s->active[a];
    s->free_mask[s->active_cls[a]] |= (1u << s->active_reg[a]);
    if (e >= s->n) {
        s->held[s->c->holds[e - s->n].value] = UINT32_MAX;
    }
    uint32_t last = --s->nactive;
    if (a != last) {
        s->active[a] = s->active[last];
        s->active_end[a] = s->active_end[last];
        uint8_t lcls = s->active_cls[last];
        uint8_t lreg = s->active_reg[last];
        s->active_cls[a] = lcls;
        s->active_reg[a] = lreg;
        s->active_pos[lcls][lreg] = (uint8_t)a;
    }
}

/* The register of operand 0 of k that k's result may take: operand 0's
 * interval ends at k and k's row allows it. */
static inline int
reusable(Scan *s, _PyJitRef k, int cls)
{
    const _PyJitIns *ins = &s->ir->ins[k];
    if (!(s->op_flags[ins->op] & AOF_REUSE) || ins->snap != _PyJIT_NO_SNAP || ins->nargs < 1) {
        return -1;
    }
    _PyJitRef v = _PyJitIR_Operands(s->ir, ins)[0];
    if (is_const(s->ir, v) || s->c->end[v] != k || _PyJitCodegen_Class(s->ir, v) != cls) {
        return -1;
    }
    _PyJitLoc l = s->c->loc[v];
    if ((l.where == _PyJIT_LOC_GPR || l.where == _PyJIT_LOC_FPR) &&
        !(s->free_mask[cls] & (1u << l.reg)) &&
        s->owner[cls][l.reg] == (int)v) {
        return l.reg;
    }
    if (s->has_holds && s->held[v] != UINT32_MAX) {
        return s->c->holds[s->held[v]].reg;
    }
    return -1;
}

/* A register for an interval of class cls live in [lo, hi] that crosses a
 * call or not: for k's result, operand 0's (reuse); the hint; then the
 * first free in the scan's order (caller-saved then callee-saved, lowest
 * register number first); -1 if none is free */
static inline int
pick(Scan *s, _PyJitRef k, int result, int cls, uint32_t lo, uint32_t hi, int across,
     int hint)
{
    uint32_t allowed = (across ? s->callee_mask[cls] : s->alloc_mask[cls]) &
                       ~clobbered_mask(s, cls, lo, hi);
    if (result) {
        int r = reusable(s, k, cls);
        if (r >= 0 && (allowed & (1u << r))) {
            _PyTrace_Work.queries++;
            deactivate(s, s->active_pos[cls][r]);
            return r;
        }
    }
    uint32_t avail = s->free_mask[cls] & allowed;
    if (hint >= 0 && (avail & (1u << hint)) &&
        (across || !s->has_holds || (s->caller_mask[cls] & (1u << hint))))
    {
        return hint;
    }
    if (avail == 0) {
        return -1;
    }
    uint32_t pref = avail & s->caller_mask[cls];
    uint32_t pick_m = pref ? pref : avail;
    return __builtin_ctz(pick_m);
}

/* The active entry that ends last, after hi, whose register suits an
 * interval live in [lo, hi]: it gives its register up.  A value is spilled
 * for its whole life; a hold is dropped (its uses read the slot). */
static Py_NO_INLINE int
evict(Scan *s, int cls, uint32_t lo, uint32_t hi, int across)
{
    s->evict_victim = _PyJIT_NO_REF;
    uint32_t allowed = (across ? s->callee_mask[cls] : s->alloc_mask[cls]) &
                       ~clobbered_mask(s, cls, lo, hi);
    if (allowed == 0) {
        return -1;
    }
    int victim = -1;
    uint32_t best_end = hi;
    _PyTrace_Work.queries += s->nactive;
    for (uint32_t a = 0; a < s->nactive; a++) {
        if (s->active_cls[a] != (uint8_t)cls) {
            continue;
        }
        int r = s->active_reg[a];
        if (!(allowed & (1u << r))) {
            continue;
        }
        uint32_t e_end = s->active_end[a];
        if (e_end > best_end) {
            best_end = e_end;
            victim = (int)a;
        }
    }
    if (victim < 0) {
        return -1;
    }
    uint32_t e = s->active[victim];
    int reg = s->active_reg[victim];
    deactivate(s, (uint32_t)victim);
    if (e < s->n) {
        /* A victim has held a register since its definition: its slot is
         * new, no free slot is known free that far back */
        s->c->loc[e] = (_PyJitLoc){_PyJIT_LOC_SPILL, 0, (uint16_t)s->c->nspills++};
        s->evict_victim = (_PyJitRef)e;
        return reg;
    }
    s->c->holds[e - s->n].reg = -1;
    return reg;
}

/* The segment of a use at k, or of a definition at k: a call ends one
 * (its operands are read before it, its result is after it), and so do
 * the loop's header and backedge */
static inline uint32_t
segment(const Scan *s, uint32_t k, int def)
{
    uint32_t calls = s->calls[k] +
        (def ? (uint32_t)((s->op_flags[s->ir->ins[k].op] & AOF_CALL) != 0) : 0);
    return 2 * calls + (s->c->loop != UINT32_MAX && k > s->c->loop);
}

/* The holds of the values that cross a call, in order of their starts:
 * per value and segment, from its definition or its first use that wants
 * a register to its last such use */
static Py_NO_INLINE int
build_holds(Scan *s, size_t cap)
{
    _PyJitCodegen *c = s->c;
    const _PyJitIR *ir = s->ir;
    const uint8_t *op_flags = s->op_flags;
    uint32_t n = s->n;
    uint32_t seg_buf[ALLOC_STACK_N * 4];
    uint32_t open_buf[ALLOC_STACK_N + 1];
    c->holds = _PyJitZone_AllocRaw(ir->zone, cap * sizeof(_PyTraceHold));
    uint32_t *seg = cap <= ALLOC_STACK_N * 4
        ? seg_buf : _PyJitZone_AllocRaw(ir->zone, cap * sizeof(uint32_t));
    uint32_t *open = n <= ALLOC_STACK_N
        ? open_buf : _PyJitZone_AllocRaw(ir->zone, (n + 1) * sizeof(uint32_t));
    if (c->holds == NULL || seg == NULL || open == NULL) {
        return -1;
    }
    memset(open, 0xFF, (n + 1) * sizeof(uint32_t));
    uint32_t nholds = 0;
    uint64_t queries = 0;
    for (uint32_t k = 0; k < n; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        uint8_t fl = op_flags[ins->op];
        if (fl & AOF_IN_REG) {
            const _PyJitRef *operands = _PyJitIR_Operands(ir, ins);
            uint32_t at = segment(s, k, 0);
            int nargs = ins->nargs;
            queries += (uint64_t)nargs;
            for (int i = 0; i < nargs; i++) {
                _PyJitRef v = operands[i];
                uint16_t vop = ir->ins[v].op;
                uint8_t vfl = op_flags[vop];
                if ((vfl & AOF_CONST) || pinned_gpr_fast(c, vop, vfl) >= 0 || !crosses(s, v)) {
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
            !(fl & AOF_CONST) && pinned_gpr_fast(c, ins->op, fl) < 0 &&
            crosses(s, (_PyJitRef)k)) {
            seg[nholds] = segment(s, k, 1);
            c->holds[nholds] = (_PyTraceHold){(_PyJitRef)k, k, k, -1, 1};
            open[k] = nholds++;
        }
    }
    _PyTrace_Work.steps += n;
    _PyTrace_Work.queries += queries;
    c->nholds = nholds;
    return 0;
}

/* Per-op immutable C-ABI call layout cache (avoids running
 * _PyTraceAbi_Classify() on every call instruction of every compiled block). */
static _PyTraceCallLayout abi_layout_cache[_PyJIT_OP_COUNT];
static int abi_layout_status[_PyJIT_OP_COUNT]; /* 0: uninit, 1: ok, -1: err */
static PyMutex abi_layout_mutex = {0};

static inline const _PyTraceCallLayout *
cached_abi_layout(uint16_t op, const _PyJitOpInfo *info)
{
    int st = _Py_atomic_load_int_acquire(&abi_layout_status[op]);
    if (st == 1) {
        return &abi_layout_cache[op];
    }
    if (st < 0) {
        return NULL;
    }
    PyMutex_Lock(&abi_layout_mutex);
    st = _Py_atomic_load_int_relaxed(&abi_layout_status[op]);
    if (st == 0) {
        int rc = _PyTraceAbi_Classify(&_PyTraceTarget_CAbi, &info->csig,
                                      &abi_layout_cache[op]);
        st = (rc < 0) ? -1 : 1;
        _Py_atomic_store_int_release(&abi_layout_status[op], st);
    }
    PyMutex_Unlock(&abi_layout_mutex);
    return st == 1 ? &abi_layout_cache[op] : NULL;
}

/* The preferred registers: a call's argument register for a value whose
 * interval ends as that argument, a call's result register for its result */
static Py_NO_INLINE void
hints(Scan *s, const uint32_t *call_pos, uint32_t nlower_calls)
{
    const _PyJitIR *ir = s->ir;
    memset(s->hint, 0xFF, s->n);
    uint64_t queries = 0;
    for (uint32_t ci = 0; ci < nlower_calls; ci++) {
        uint32_t k = call_pos[ci];
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        int to_area = info->out == _PyTRACE_OUT_AREA;
        if (info->csig.nargs != ins->nargs + to_area || info->outcomes == NULL) {
            continue;
        }
        const _PyTraceCallLayout *layout = cached_abi_layout(ins->op, info);
        if (layout == NULL) {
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
            queries += (uint64_t)layout->nparts;
            for (int i = 0; i < layout->nparts; i++) {
                const _PyTraceCPart *p = &layout->args[i];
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
        if (!_PyJitCodegen_HasResult(ins) || layout->result_in_memory) {
            continue;
        }
        const _PyTraceCOutcome *o = &info->outcomes[info->ncases > 1 ? _PyJitIR_Case(ins) : 0];
        if (o->payload <= _PyTRACE_PART_R1 && o->payload - _PyTRACE_PART_R0 < layout->nresult) {
            _PyJitLoc at = layout->result[o->payload - _PyTRACE_PART_R0].at;
            int cls = at.where == _PyJIT_LOC_FPR ? _PyTRACE_FPR : _PyTRACE_GPR;
            if ((at.where == _PyJIT_LOC_GPR || at.where == _PyJIT_LOC_FPR) &&
                _PyJitCodegen_Class(ir, (_PyJitRef)k) == cls) {
                s->hint[k] = (int8_t)at.reg;
            }
        }
    }
    _PyTrace_Work.steps += nlower_calls;
    _PyTrace_Work.queries += queries;
}

static Py_NO_INLINE void
alloc_setup_fixed(Scan *s, uint32_t clob0, uint32_t clob1)
{
    _PyJitCodegen *c = s->c;
    const _PyJitIR *ir = s->ir;
    const uint8_t *op_flags = s->op_flags;
    uint32_t n = s->n;
    _PyJitZone *zone = ir->zone;
    uint32_t clobs[_PyTRACE_NCLASSES] = {clob0, clob1};
    for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
        for (uint32_t cm = clobs[cls]; cm != 0; cm &= cm - 1) {
            int r = __builtin_ctz(cm);
            if (s->nfixed == MAX_FIXED) {
                _PyTRACE_FAIL(c, "more than %d fixed registers", MAX_FIXED);
            }
            uint32_t *count = _PyJitZone_AllocRaw(zone, (n + 2) * sizeof(uint32_t));
            if (count == NULL) {
                _PyTRACE_FAIL(c, "out of memory");
            }
            count[0] = 0;
            uint32_t bit = 1u << r;
            for (uint32_t k = 0; k < n; k++) {
                uint16_t op = ir->ins[k].op;
                count[k + 1] = count[k] +
                    ((op_flags[op] & AOF_CLOBBER) != 0 &&
                     (_PyTraceTarget_Rows[op].clobbers[cls] & bit) != 0);
            }
            _PyTrace_Work.steps += n;
            count[n + 1] = count[n];
            s->fixed_cls[s->nfixed] = (uint8_t)cls;
            s->fixed_reg[s->nfixed] = (uint8_t)r;
            s->fixed_count[s->nfixed++] = count;
        }
    }
}

static Py_NO_INLINE void
alloc_setup_calls(Scan *s, uint32_t ncalls)
{
    _PyJitCodegen *c = s->c;
    const _PyJitIR *ir = s->ir;
    const uint8_t *op_flags = s->op_flags;
    uint32_t n = s->n;
    _PyJitZone *zone = ir->zone;

    s->calls = _PyJitZone_AllocRaw(zone, (n + 2) * sizeof(uint32_t));
    uint32_t call_pos_buf[ALLOC_STACK_N];
    uint32_t *call_pos = ncalls <= ALLOC_STACK_N
        ? call_pos_buf
        : _PyJitZone_AllocRaw(zone, (size_t)ncalls * sizeof(uint32_t));
    if (s->calls == NULL || call_pos == NULL) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    s->calls[0] = 0;
    uint32_t nlower_calls = 0;
    size_t hold_cap = n;
    for (uint32_t k = 0; k < n; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        uint8_t fl = op_flags[ins->op];
        s->calls[k + 1] = s->calls[k] + (uint32_t)((fl & AOF_CALL) != 0);
        if (fl & AOF_LOWER_CALL) {
            call_pos[nlower_calls++] = k;
        }
        if (fl & AOF_IN_REG) {
            hold_cap += ins->nargs;
        }
    }
    s->calls[n + 1] = s->calls[n];

    if (build_holds(s, hold_cap) < 0) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    s->has_holds = (c->nholds > 0);
    if (s->has_holds) {
        s->held = _PyJitZone_AllocRaw(zone, (n + 1) * sizeof(uint32_t));
        c->live = _PyJitZone_AllocRaw(zone, (c->nholds + 1) * sizeof(uint32_t));
        if (s->held == NULL || c->live == NULL) {
            _PyTRACE_FAIL(c, "out of memory");
        }
        memset(s->held, 0xFF, (n + 1) * sizeof(uint32_t));
    }
    else {
        s->held = NULL;
        c->live = NULL;
    }
    s->hint = _PyJitZone_AllocRaw(zone, n + 1);
    if (s->hint == NULL) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    hints(s, call_pos, nlower_calls);
}

static Py_NO_INLINE void
alloc_init_spills(Scan *s)
{
    _PyJitCodegen *c = s->c;
    _PyJitZone *zone = s->ir->zone;
    uint32_t n = s->n;
    size_t head_bytes = (size_t)(n + 2) * sizeof(_PyJitRef);
    size_t next_bytes = (size_t)(n + 1) * sizeof(_PyJitRef);
    size_t free_bytes = (size_t)(n + 1) * sizeof(uint16_t);
    uint8_t *slab = _PyJitZone_AllocRaw(zone, head_bytes + next_bytes + free_bytes);
    if (slab == NULL) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    _PyJitRef *head = (_PyJitRef *)slab;
    memset(head, 0xFF, head_bytes);
    s->spill_head = head;
    s->spill_next = (_PyJitRef *)(slab + head_bytes);
    s->free_slots = (uint16_t *)(slab + head_bytes + next_bytes);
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
    _PyTraceAlloc_AllocateWithHints(c, NULL);
}

void
_PyTraceAlloc_AllocateWithHints(_PyJitCodegen *c, const int8_t *ext_hint)
{
    const _PyJitIR *ir = c->ir;
    uint32_t n = ir->nins;
    if (n == 0) {
        c->cur = NULL;
        c->nconsts = 0;
        c->consts = NULL;
        c->const_label = NULL;
        c->holds = NULL;
        c->nholds = 0;
        c->live = NULL;
        return;
    }
    _PyJitZone *zone = ir->zone;
    const uint8_t *op_flags = get_alloc_op_flags();

    uint32_t ncalls = 0;
    uint32_t clob0 = 0, clob1 = 0;
    uint32_t nconsts = 0;
    uint32_t first_const = n, last_const = 0;
    for (uint32_t k = 0; k < n; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        uint8_t fl = op_flags[ins->op];
        if (fl & AOF_CALL) {
            ncalls++;
        }
        if (fl & AOF_CLOBBER) {
            clob0 |= _PyTraceTarget_Rows[ins->op].clobbers[0] &
                     _PyTraceTarget_Regs[0].allocatable;
            clob1 |= _PyTraceTarget_Rows[ins->op].clobbers[1] &
                     _PyTraceTarget_Regs[1].allocatable;
        }
        if (fl & AOF_CONST) {
            if (nconsts > UINT16_MAX) {
                _PyTRACE_FAIL(c, "too many constants");
            }
            c->loc[k] = (_PyJitLoc){_PyJIT_LOC_CONST, 0, (uint16_t)nconsts};
            if (k < first_const) {
                first_const = k;
            }
            last_const = k;
            nconsts++;
        }
        else if (fl & AOF_PINNED) {
            int pr = ins->op == _PyJIT_OP_trace_Thread
                ? _PyJitCodegen_PinnedThread(c)
                : _PyJitCodegen_PinnedFrame(c);
            if (pr >= 0) {
                c->loc[k] = _PyJitLoc_Reg(_PyTRACE_GPR, pr);
            }
        }
    }

    /* Single coalesced zone allocation for Scan, c->consts, c->const_label,
     * and c->cur (no stack arrays / taken local addresses -> no stack canary). */
    size_t scan_bytes = (sizeof(Scan) + 7u) & ~(size_t)7u;
    size_t consts_bytes = (size_t)nconsts * sizeof(uint64_t);
    size_t clabel_bytes = (size_t)nconsts * sizeof(int);
    size_t cur_bytes = (size_t)(n + 1) * sizeof(_PyJitLoc);
    uint8_t *slab = _PyJitZone_AllocRaw(
        zone, scan_bytes + consts_bytes + clabel_bytes + cur_bytes);
    if (slab == NULL) {
        _PyTRACE_FAIL(c, "out of memory");
    }
    Scan *s = (Scan *)slab;
    uint8_t *p = slab + scan_bytes;
    c->nconsts = nconsts;
    if (nconsts > 0) {
        c->consts = (uint64_t *)p;
        c->const_label = (int *)(p + consts_bytes);
        memset(c->const_label, 0xFF, clabel_bytes);
        uint32_t ci = 0;
        for (uint32_t k = first_const; k <= last_const; k++) {
            if (ir->ins[k].op == _PyJIT_OP_trace_Const) {
                c->consts[ci++] = (uint64_t)_PyJitV_trace_Const_of(ir, k).value;
            }
        }
    }
    else {
        c->consts = NULL;
        c->const_label = NULL;
    }
    c->cur = (_PyJitLoc *)(p + consts_bytes + clabel_bytes);

    s->c = c;
    s->ir = ir;
    s->op_flags = op_flags;
    s->n = n;
    s->calls = NULL;
    s->nfixed = 0;
    s->spill_head = NULL;
    s->spill_next = NULL;
    s->free_slots = NULL;
    s->evict_victim = _PyJIT_NO_REF;
    s->nactive = 0;
    s->min_end = UINT32_MAX;

    if (clob0 != 0 || clob1 != 0) {
        alloc_setup_fixed(s, clob0, clob1);
        if (c->a.failed) {
            return;
        }
    }

    int has_calls = (ncalls > 0);
    if (has_calls) {
        alloc_setup_calls(s, ncalls);
        if (c->a.failed) {
            return;
        }
    }
    else {
        c->holds = NULL;
        c->nholds = 0;
        c->live = NULL;
        s->has_holds = 0;
        s->held = NULL;
        s->hint = NULL;
    }

    for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
        uint32_t alloc = _PyTraceTarget_Regs[cls].allocatable;
        if (cls == _PyTRACE_GPR) {
            alloc &= ~c->reserved_gprs;
        }
        uint32_t preserved = _PyTraceTarget_CAbi.preserved[cls];
        s->alloc_mask[cls] = alloc;
        s->callee_mask[cls] = alloc & preserved;
        s->caller_mask[cls] = alloc & ~preserved;
        s->free_mask[cls] = alloc;
    }

    /* Lazily initialize spill lists only if a spill occurs. */
    uint32_t nfree = 0;
#define SPILL(v) do {                                    \
        if (s->spill_head == NULL) {                     \
            alloc_init_spills(s);                        \
            if (c->a.failed) {                           \
                return;                                  \
            }                                            \
        }                                                \
        uint32_t end_ = c->end[v] < n ? c->end[v] : n;   \
        s->spill_next[v] = s->spill_head[end_];          \
        s->spill_head[end_] = (_PyJitRef)(v);            \
    } while (0)

    uint32_t next = 0;
    uint64_t queries = 0;
    for (uint32_t k = 0; k < n; k++) {
        /* Expire the entries that ended before k: those in registers (a
         * bounded set), and the spilled values that ended at k - 1 */
        if (s->nactive > 0 && s->min_end < k) {
            uint32_t new_min = UINT32_MAX;
            for (uint32_t a = 0; a < s->nactive;) {
                queries++;
                uint32_t ae = s->active_end[a];
                if (ae < k) {
                    deactivate(s, a);
                    continue;
                }
                if (ae < new_min) {
                    new_min = ae;
                }
                a++;
            }
            s->min_end = new_min;
        }
        if (s->spill_head != NULL && k > 0) {
            for (_PyJitRef v = s->spill_head[k - 1]; v != _PyJIT_NO_REF; v = s->spill_next[v]) {
                queries++;
                s->free_slots[nfree++] = c->loc[v].spill;
            }
        }
        /* The load holds that start at k, of values that have a slot: they
         * take a free register or none, and evict nothing */
        if (s->has_holds) {
            for (; next < c->nholds && c->holds[next].start == k && !c->holds[next].def; next++) {
                _PyTraceHold *h = &c->holds[next];
                queries++;
                if (c->loc[h->value].where != _PyJIT_LOC_SPILL) {
                    continue;
                }
                int cls = _PyJitCodegen_Class(ir, h->value);
                int reg = pick(s, k, 0, cls, h->start, h->end, 0, -1);
                if (reg >= 0) {
                    activate(s, n + next, cls, reg, h->end);
                }
            }
        }
        const _PyJitIns *ins = &ir->ins[k];
        uint8_t fl = op_flags[ins->op];
        if (!_PyJitCodegen_HasResult(ins) || (fl & AOF_CONST) ||
            pinned_gpr_fast(c, ins->op, fl) >= 0) {
            continue;
        }
        uint32_t last = last_of(s, (_PyJitRef)k);
        int across = has_calls ? crosses(s, (_PyJitRef)k) : 0;
        int cls = _PyJitCodegen_Class(ir, (_PyJitRef)k);
        int h = (has_calls && s->hint[k] >= 0)
            ? (int)s->hint[k]
            : (ext_hint != NULL ? (int)ext_hint[k] : -1);
        int reg = pick(s, (_PyJitRef)k, 1, cls, k + 1, last, across, h);
        if (reg < 0) {
            reg = evict(s, cls, k + 1, last, across);
            if (s->evict_victim != _PyJIT_NO_REF) {
                SPILL(s->evict_victim);
            }
        }
        if (reg < 0) {
            uint16_t slot = nfree ? s->free_slots[--nfree] : (uint16_t)c->nspills++;
            c->loc[k] = (_PyJitLoc){_PyJIT_LOC_SPILL, 0, slot};
            SPILL(k);
        }
        else {
            c->loc[k] = _PyJitLoc_Reg(cls, reg);
            activate(s, k, cls, reg, c->end[k]);
        }
        /* Its definition's hold, if it is split and used in its first
         * stretch */
        if (s->has_holds && next < c->nholds && c->holds[next].start == k && c->holds[next].def) {
            _PyTraceHold *dh = &c->holds[next];
            if (c->loc[k].where == _PyJIT_LOC_SPILL && dh->end > dh->start) {
                int r = pick(s, (_PyJitRef)k, 1, cls, k + 1, dh->end, 0, h);
                if (r >= 0) {
                    activate(s, n + next, cls, r, dh->end);
                }
            }
            next++;
        }
        if (c->nspills > UINT16_MAX) {
            _PyTRACE_FAIL(c, "too many spill slots");
        }
    }
#undef SPILL
    _PyTrace_Work.steps += n;
    _PyTrace_Work.queries += queries;
    memcpy(c->cur, c->loc, n * sizeof(_PyJitLoc));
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
