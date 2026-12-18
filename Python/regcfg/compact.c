/*
 * Owns RegCFG physical slot compaction, call-window staging, and edge move resolution.
 * Layer 1 — assigns frame slots to temporaries after optimization passes and before Python/ir_assemble.c.
 * Invariant — live temporaries stay isolated from canonical handler bases and call windows until retired.
 * Excludes liveness dataflow computation, which lives in Python/regcfg/verify.c.
 */

/* Register CFG slot allocation (compaction), staging, parallel-move
 * sequencing and ingress-recipe resolution.
 */

#include "Python.h"

#include "pycore_interp.h"
#include "pycore_ir.h"                // IR_MAX_SLOTS, IR_NO_DST
#include "pycore_pystate.h"           // _PyInterpreterState_GET()
#include "pycore_regcfg.h"
#include "pycore_rop_metadata.h"      // ROP_OP_Rotate_Cycle, ROP_SELECT_Move_transfer

#include "internal.h"

/* Compaction: a slot for every temporary.  A temporary holds its slot
 * from its definition until an op takes it, since the slots of dead
 * temporaries are NULL and an owned value stays until its consumer
 * releases it; liveness alone would free the slot of a value that a loop
 * without an exit keeps.  A temporary defined later takes a slot above
 * every temporary held at its definition; a canonical temporary has the
 * slot of its stack position.  Window outputs go where their window is.
 * Hence
 *
 *   - a window's inputs, the stack top when it runs, are consecutive;
 *   - the temporaries live across an exception handler's range, which the
 *     handler finds below its depth, are canonical, and every other
 *     temporary live in the range was defined after them, so it lies at or
 *     above the handler's first slot, where the unwinder releases it;
 *   - a temporary live across a call was defined before the call's
 *     window, so it lies below it.
 *
 * The verifier checks all three. */


static int
slot_error(const _PyRegCfg *cfg, const _PyRegOp *op, const char *what)
{
    PyErr_Format(PyExc_SystemError, "register allocation: %s at line %d "
                 "(opcode %d)", what, _PyRegCfg_OpCold(cfg, op)->loc.lineno,
                 op->opcode);
    return ERROR;
}

typedef struct {
    const _PyRegCfg *cfg;
    int *occ;               // per slot less nlocalsplus, its register or -1
    uint64_t occ_mask;      // bit s set iff slot s (< 64) is occupied
    int cap;                // initialized slots in occ[0 .. cap - 1]
    int occ_buf_cap;        // allocated capacity of occ backing buffer
    int top;                // the slots from top up are free
    int nocc;               // occupied slots in 0 .. top - 1 (nocc == top => no holes)
    int ncanon_occ;         // canonical registers currently in occ[0 .. top - 1]
    int fresh0;             // cached _PyReg_FRESH0(cfg)
    int max_slots;          // cached interp->ceval.jit_config.regcfg_max_slots
    int lenient;            // unreachable code, which never runs
    int has_canon_defs;     // whether current region defines any canonical param
    int take_built;         // 1 once take[] has been populated
    int occ_heap;           // 1 if occ is heap-allocated
    int take_heap;          // 1 if take is heap-allocated
    int slot_cap;           // allocated capacity of cfg->slot
    int take_cap;           // allocated capacity of take
    _PyRegOp **reserved;    // folded loads that hold their slot
    int nreserved;
    /* The parameters' definitions in the current region: canon_head[k]
     * is the entry of the first, in op order, of CANON(k); an entry is its
     * op (canon_op) and the next entry (canon_next).  take[] is per fresh
     * register the last op that reads it, or -1. */
    int *canon_head;
    int *canon_op;
    int *canon_next;
    int *take;
    int region_end;         // the end of the current region's ops
} occupancy;

static inline int
occ_at(const occupancy *o, int s)
{
    return s < o->cap ? o->occ[s] : -1;
}

/* Room for slot s, which lies below the slot limit */
static int
occ_reserve(occupancy *o, int s)
{
    if (s < o->cap) {
        return SUCCESS;
    }
    if (s >= IR_MAX_SLOTS) {
        PyErr_SetString(PyExc_SyntaxError, "too many temporaries in function");
        return ERROR;
    }
    int cap = Py_MIN(Py_MAX(2 * o->cap, s + 1), IR_MAX_SLOTS);
    if (cap <= o->occ_buf_cap) {
        for (int i = o->cap; i < cap; i++) {
            o->occ[i] = -1;
        }
        o->cap = cap;
        return SUCCESS;
    }
    int *occ;
    if (o->occ_heap) {
        occ = PyMem_Realloc(o->occ, (size_t)cap * sizeof(int));
    }
    else {
        occ = PyMem_Malloc((size_t)cap * sizeof(int));
        if (occ != NULL && o->cap > 0) {
            memcpy(occ, o->occ, (size_t)o->cap * sizeof(int));
        }
    }
    if (occ == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    for (int i = o->cap; i < cap; i++) {
        occ[i] = -1;
    }
    o->occ = occ;
    o->cap = cap;
    o->occ_buf_cap = cap;
    o->occ_heap = 1;
    return SUCCESS;
}

static inline void
occ_free(occupancy *o, int s, int v)
{
    if (occ_at(o, s) == v) {
        o->occ[s] = -1;
        if ((unsigned)s < 64) {
            o->occ_mask &= ~(1ULL << s);
        }
        o->nocc--;
        if (v < o->fresh0) {
            o->ncanon_occ--;
        }
        if (o->top <= 64) {
            o->top = o->occ_mask ? (64 - __builtin_clzll(o->occ_mask)) : 0;
        }
        else {
            while (o->top > 0 && o->occ[o->top - 1] < 0) {
                o->top--;
            }
        }
        assert(o->nocc >= 0 && o->nocc <= o->top);
        assert(o->ncanon_occ >= 0 && o->ncanon_occ <= o->nocc);
    }
}

static inline int
occ_take(occupancy *o, int s, int v, const _PyRegOp *op)
{
    if (s < 0) {
        return slot_error(o->cfg, op, "a negative slot");
    }
    int max_slots = o->max_slots;
    if (s >= max_slots) {
        // A limit, not an invariant: source can in principle reach it.
        PyErr_Format(PyExc_SyntaxError,
                     "too many temporaries in function at line %d "
                     "(limit %d slots)", _PyRegCfg_OpCold(o->cfg, op)->loc.lineno,
                     max_slots);
        return ERROR;
    }
    RETURN_IF_ERROR(occ_reserve(o, s));
    int prev = o->occ[s];
    if (prev >= 0 && prev != v && !o->lenient) {
        PyErr_Format(PyExc_SystemError, "register allocation: two live "
                     "temporaries in slot %d (%d and %d) at line %d "
                     "(opcode %d)", s, prev, v,
                     _PyRegCfg_OpCold(o->cfg, op)->loc.lineno,
                     op->opcode);
        return ERROR;
    }
    if (prev < 0) {
        o->nocc++;
        if (v < o->fresh0) {
            o->ncanon_occ++;
        }
    }
    else if (prev != v) {
        if (prev < o->fresh0) {
            o->ncanon_occ--;
        }
        if (v < o->fresh0) {
            o->ncanon_occ++;
        }
    }
    o->occ[s] = v;
    if ((unsigned)s < 64) {
        o->occ_mask |= (1ULL << s);
    }
    if (s + 1 > o->top) {
        o->top = s + 1;
    }
    assert(o->nocc >= 0 && o->nocc <= o->top);
    assert(o->ncanon_occ >= 0 && o->ncanon_occ <= o->nocc);
    return SUCCESS;
}

static void
ensure_take(const _PyRegCfg *cfg, occupancy *o)
{
    if (o->take_built) {
        return;
    }
    int fresh0 = o->fresh0;
    int nfresh = cfg->nvregs - fresh0;
    if (nfresh > 0) {
        memset(o->take, 0xFF, (size_t)nfresh * sizeof(int));
    }
    const _PyRegOp *const ops = cfg->ops;
    const int *const operands0 = cfg->operands;
    for (int i = 0; i < cfg->nops; i++) {
        const _PyRegOp *op = &ops[i];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        const int *in = &operands0[op->in];
        int nin = op->nread + op->nimplicit;
        for (int k = 0; k < nin; k++) {
            if (in[k] >= fresh0) {
                o->take[in[k] - fresh0] = i;
            }
        }
        if (op->nstage > 0) {
            const int *stage = &operands0[cfg->op_cold[i].stage];
            for (int q = 0; q < op->nstage; q++) {
                int v = stage[2 * q];
                if (v >= fresh0) {
                    o->take[v - fresh0] = i;
                }
            }
        }
    }
    o->take_built = 1;
}

/* Whether a parameter whose home is slot s is defined after op i and
 * before op last.  A fresh temporary that lives over such a definition
 * cannot take the slot: SWAP's renames give parameters homes out of stack
 * order. */
static inline int
canon_defined(const _PyRegCfg *cfg, const occupancy *o, int s, int i,
              int last)
{
    if (!o->has_canon_defs) {
        return 0;
    }
    int k = s - cfg->nlocalsplus;
    if (k < 0 || k >= cfg->ncanon) {
        return 0;
    }
    for (int e = o->canon_head[k]; e >= 0 && o->canon_op[e] < last;
         e = o->canon_next[e])
    {
        if (o->canon_op[e] > i) {
            return 1;
        }
    }
    return 0;
}

static inline int
take_of(const _PyRegCfg *cfg, const occupancy *o, int v)
{
    assert(o->take_built);
    return v >= _PyReg_FRESH0(cfg) ? o->take[v - _PyReg_FRESH0(cfg)] : INT_MAX;
}

/* Whether outputs first .. nout - 1 of op i, from slot dst + first, would
 * meet a later parameter's home, a held slot or an input */
static int
fresh_conflict(_PyRegCfg *cfg, occupancy *o, const _PyRegOp *op, int i,
               int dst, int first, int strict)
{
    int nl = cfg->nlocalsplus;
    const int *in = _PyReg_IN(cfg, op);
    const int *out = _PyReg_OUT(cfg, op);
    for (int j = first; j < op->nout; j++) {
        int s = dst + j;
        if (out[j] < nl || _PyReg_IS_CANON(cfg, out[j])) {
            continue;
        }
        if (o->has_canon_defs &&
            canon_defined(cfg, o, s, i, take_of(cfg, o, out[j])))
        {
            return 1;
        }
        if (!strict) {
            continue;
        }
        if (occ_at(o, s - nl) >= 0) {
            return 1;
        }
        for (int k = 0; k < op->nread; k++) {
            if (in[k] >= nl && _PyRegCfg_Slot(cfg, in[k]) == s) {
                return 1;
            }
        }
    }
    return 0;
}

static int
assign(_PyRegCfg *cfg, occupancy *o, int v, int s, const _PyRegOp *op)
{
    int *slot = &cfg->slot[_PyReg_INDEX(cfg, v)];
    if (*slot >= 0 && *slot != s && !o->lenient) {
        return slot_error(cfg, op, "a temporary in two slots");
    }
    *slot = s;
    return SUCCESS;
}

/* Staging.  Where an op needs a value in another slot than its own (a
 * window's consecutive inputs, the input that an in-place handler turns
 * into its output), a move before the op gives it there to a fresh
 * register, which the op and the region's later ops read instead.  The
 * move takes the old register; its slot was vacant.  A compaction that runs
 * again finds the staged register unplaced and places it anew. */

static int
new_register(_PyRegCfg *cfg, occupancy *o, int *v)
{
    int f = cfg->nvregs - _PyReg_FRESH0(cfg);
    int need_slot = cfg->ncanon + f + 1;
    if (need_slot > o->slot_cap) {
        int ncap = Py_MAX(16, o->slot_cap * 2);
        while (ncap < need_slot) {
            ncap *= 2;
        }
        int *slot = PyMem_Realloc(cfg->slot, (size_t)ncap * sizeof(int));
        if (slot == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        cfg->slot = slot;
        o->slot_cap = ncap;
    }
    int need_take = f + 1;
    if (need_take > o->take_cap) {
        int ncap = Py_MAX(16, o->take_cap * 2);
        while (ncap < need_take) {
            ncap *= 2;
        }
        int *take;
        if (o->take_heap) {
            take = PyMem_Realloc(o->take, (size_t)ncap * sizeof(int));
        }
        else {
            take = PyMem_Malloc((size_t)ncap * sizeof(int));
            if (take != NULL && f > 0) {
                memcpy(take, o->take, (size_t)f * sizeof(int));
            }
        }
        if (take == NULL) {
            PyErr_NoMemory();
            return ERROR;
        }
        o->take = take;
        o->take_cap = ncap;
        o->take_heap = 1;
    }
    cfg->slot[cfg->ncanon + f] = -1;
    o->take[f] = -1;
    *v = cfg->nvregs++;
    return SUCCESS;
}

/* The register that a staging move of op gives the value of v, or -1 */
static int
staged_from(const _PyRegCfg *cfg, const _PyRegOp *op, int v)
{
    if (op->nstage == 0) {
        return -1;
    }
    const int *stage = &cfg->operands[_PyRegCfg_OpCold(cfg, op)->stage];
    for (int q = 0; q < op->nstage; q++) {
        if (stage[2 * q + 1] == v) {
            return stage[2 * q];
        }
    }
    return -1;
}

/* Rename the reads of v in ops first .. last - 1 to x, up to the op that
 * defines v again: a parameter has a definition per edge that binds it */
static void
rename_reads(_PyRegCfg *cfg, int first, int last, int v, int x)
{
    for (int i = first; i < last; i++) {
        _PyRegOp *op = &cfg->ops[i];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        int *in = _PyReg_IN(cfg, op);
        for (int k = 0; k < op->nread + op->nimplicit; k++) {
            if (in[k] == v) {
                in[k] = x;
            }
        }
        if (op->nstage > 0) {
            int *stage = &cfg->operands[cfg->op_cold[i].stage];
            for (int q = 0; q < op->nstage; q++) {
                if (stage[2 * q] == v) {
                    stage[2 * q] = x;
                }
            }
        }
        const int *out = _PyReg_OUT(cfg, op);
        for (int j = 0; j < op->nout; j++) {
            if (out[j] == v) {
                return;
            }
        }
    }
}

/* A staging move before op i of v to a new register *x, unplaced, which
 * the reads of v from op i on name instead.  take_here: the op takes v. */
static int
add_stage(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op, int i, int v,
          int take_here, int *x)
{
    ensure_take(cfg, o);
    int nl = cfg->nlocalsplus;
    if (v < _PyReg_FRESH0(cfg) && !take_here) {
        // An edge after the op would find the parameter gone
        return slot_error(cfg, op, "a parameter to stage that lives on");
    }
    RETURN_IF_ERROR(new_register(cfg, o, x));
    int index;
    RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, 2 * (op->nstage + 1), &index));
    _PyRegOpCold *cold = _PyRegCfg_OpCold(cfg, op);
    if (op->nstage) {
        memcpy(&cfg->operands[index], &cfg->operands[cold->stage],
               2 * op->nstage * sizeof(int));
    }
    cold->stage = index;
    op->nstage++;
    int f = *x - _PyReg_FRESH0(cfg);
    if (v >= _PyReg_FRESH0(cfg)) {
        o->take[f] = o->take[v - _PyReg_FRESH0(cfg)];
        o->take[v - _PyReg_FRESH0(cfg)] = i;
    }
    else {
        o->take[f] = i;
    }
    rename_reads(cfg, i, o->region_end, v, *x);
    // The move takes v.  The staged sources were renamed too: set the pair.
    occ_free(o, _PyRegCfg_Slot(cfg, v) - nl, v);
    cfg->operands[cold->stage + 2 * (op->nstage - 1)] = v;
    cfg->operands[cold->stage + 2 * (op->nstage - 1) + 1] = *x;
    return SUCCESS;
}

/* Put the value of op's input k in slot s, by a staging move unless an
 * earlier compaction staged it already */
static int
stage_input(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op, int i, int k, int s)
{
    int nl = cfg->nlocalsplus;
    int v = _PyReg_IN(cfg, op)[k];
    if (v < nl) {
        return slot_error(cfg, op, "a local to stage");
    }
    int x = v;
    if (staged_from(cfg, op, v) < 0) {
        RETURN_IF_ERROR(add_stage(cfg, o, op, i, v,
                                  k >= op->nread - op->npop, &x));
    }
    cfg->slot[_PyReg_INDEX(cfg, x)] = s;
    cfg->ntemps = Py_MAX(cfg->ntemps, s - nl + 1);
    if (k < op->nread - op->npop) {
        // The op reads it and leaves it
        RETURN_IF_ERROR(occ_take(o, s - nl, x, op));
    }
    return SUCCESS;
}

/* Whether op reads register v, or a staging move gives it */
static int
op_reads(const _PyRegCfg *cfg, const _PyRegOp *op, int v)
{
    const int *in = _PyReg_IN(cfg, op);
    for (int k = 0; k < op->nread; k++) {
        if (in[k] == v) {
            return 1;
        }
    }
    return 0;
}

/* A folded load's register that holds its slot for the reader (see
 * reserve_folded()) has no value: an output that needs the slot moves the
 * reservation to the first free slot from hi up, with no staging move.
 * Returns 1 if w was such a register, 0 if not. */
static int
relocate_folded(_PyRegCfg *cfg, occupancy *o, const _PyRegOp *op, int w,
                int hi)
{
    int nl = cfg->nlocalsplus;
    for (int r = 0; r < o->nreserved; r++) {
        if (_PyReg_OUT(cfg, o->reserved[r])[0] != w) {
            continue;
        }
        occ_free(o, _PyRegCfg_Slot(cfg, w) - nl, w);
        int s = Py_MAX(o->top, hi - nl);
        while (occ_at(o, s) >= 0) {
            s++;
        }
        cfg->slot[_PyReg_INDEX(cfg, w)] = nl + s;
        cfg->ntemps = Py_MAX(cfg->ntemps, s + 1);
        RETURN_IF_ERROR(occ_take(o, s, w, op));
        return 1;
    }
    return 0;
}

/* Outputs whose slots a parameter's home fixes: the live values in slots
 * lo .. hi - 1 that op neither reads nor writes move away first.  A Move
 * leaves its sources live, so a source there moves away too. */
static int
evict(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op, const _PyStackFormat *fmt,
      int i, int lo, int hi)
{
    int nl = cfg->nlocalsplus;
    int move = _PyStack_IsMove(fmt);
    for (int s = lo; s < hi; s++) {
        int w = occ_at(o, s - nl);
        if (w < 0 || (!move && op_reads(cfg, op, w))) {
            continue;
        }
        const int *out = _PyReg_OUT(cfg, op);
        int passed = 0;
        for (int j = 0; j < op->nout; j++) {
            passed |= out[j] == w;
        }
        if (passed) {
            continue;
        }
        if (w < _PyReg_FRESH0(cfg)) {
            return slot_error(cfg, op, "a parameter where an output goes");
        }
        int moved = relocate_folded(cfg, o, op, w, hi);
        RETURN_IF_ERROR(moved);
        if (moved) {
            continue;
        }
        int x;
        RETURN_IF_ERROR(add_stage(cfg, o, op, i, w, 0, &x));
    }
    return SUCCESS;
}

/* Whether the slots that op's parameter outputs fix hold a parameter that
 * op neither reads nor writes */
static int
outputs_blocked(_PyRegCfg *cfg, occupancy *o, const _PyRegOp *op)
{
    int nl = cfg->nlocalsplus;
    const int *out = _PyReg_OUT(cfg, op);
    int base = -1;
    for (int j = 0; j < op->nout && base < 0; j++) {
        if (_PyReg_IS_CANON(cfg, out[j])) {
            base = _PyRegCfg_Slot(cfg, out[j]) - j;
        }
    }
    for (int j = 0; base >= 0 && j < op->nout; j++) {
        int w = occ_at(o, base + j - nl);
        if (w < 0 || w >= _PyReg_FRESH0(cfg) || op_reads(cfg, op, w)) {
            continue;
        }
        int passed = 0;
        for (int p = 0; p < op->nout; p++) {
            passed |= out[p] == w;
        }
        if (!passed) {
            return 1;
        }
    }
    return 0;
}

/* Op's parameter outputs go to new registers instead, which a staging move
 * before the region's next op gives to the parameters: their homes hold a
 * parameter until then */
static int
defer_outputs(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op, int i)
{
    ensure_take(cfg, o);
    int next = i + 1;
    while (next < o->region_end && cfg->ops[next].opcode == _PyReg_DEAD) {
        next++;
    }
    if (next == o->region_end) {
        return slot_error(cfg, op, "a parameter where an output goes");
    }
    _PyRegOp *q = &cfg->ops[next];
    for (int j = 0; j < op->nout; j++) {
        int c = _PyReg_OUT(cfg, op)[j];
        if (!_PyReg_IS_CANON(cfg, c) || op_reads(cfg, op, c)) {
            continue;
        }
        int y;
        RETURN_IF_ERROR(new_register(cfg, o, &y));
        o->take[y - _PyReg_FRESH0(cfg)] = next;
        int index;
        RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, 2 * (q->nstage + 1),
                                              &index));
        _PyRegOpCold *qcold = _PyRegCfg_OpCold(cfg, q);
        if (q->nstage) {
            memcpy(&cfg->operands[index], &cfg->operands[qcold->stage],
                   2 * q->nstage * sizeof(int));
        }
        cfg->operands[index + 2 * q->nstage] = y;
        cfg->operands[index + 2 * q->nstage + 1] = c;
        qcold->stage = index;
        q->nstage++;
        _PyReg_OUT(cfg, op)[j] = y;
    }
    return SUCCESS;
}

/* Slots for the registers that staging moves give values to and that op
 * does not read, as evict() makes them: vacant ones outside lo .. hi - 1,
 * where op's inputs and outputs are.  A Move's evicted source is read but
 * lives on: it is placed the same way. */
static int
place_evicted(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op,
              const _PyStackFormat *fmt, int i, int lo, int hi)
{
    int nl = cfg->nlocalsplus;
    int move = _PyStack_IsMove(fmt);
    if (op->nstage == 0) {
        return SUCCESS;
    }
    int stage_at = _PyRegCfg_OpCold(cfg, op)->stage;
    for (int q = 0; q < op->nstage; q++) {
        int x = cfg->operands[stage_at + 2 * q + 1];
        if (!move && op_reads(cfg, op, x)) {
            continue;
        }
        if (_PyReg_IS_CANON(cfg, x)) {
            // A deferred output, to its home
            RETURN_IF_ERROR(occ_take(o, _PyRegCfg_Slot(cfg, x) - nl, x, op));
            continue;
        }
        if (_PyRegCfg_Slot(cfg, x) >= 0) {
            continue;
        }
        for (int s = nl + o->top;; s++) {
            if (s >= lo && s < hi) {
                continue;
            }
            int clash = occ_at(o, s - nl) >= 0
                || (o->has_canon_defs &&
                    canon_defined(cfg, o, s, i, take_of(cfg, o, x)));
            const int *in = _PyReg_IN(cfg, op);
            for (int k = 0; k < op->nread && !clash; k++) {
                clash = in[k] >= nl && _PyRegCfg_Slot(cfg, in[k]) == s;
            }
            for (int p = 0; p < op->nstage && !clash; p++) {
                int y = cfg->operands[stage_at + 2 * p + 1];
                clash = y >= nl && _PyRegCfg_Slot(cfg, y) == s;
            }
            if (!clash) {
                cfg->slot[_PyReg_INDEX(cfg, x)] = s;
                cfg->ntemps = Py_MAX(cfg->ntemps, s - nl + 1);
                RETURN_IF_ERROR(occ_take(o, s - nl, x, op));
                break;
            }
        }
    }
    return SUCCESS;
}

/* Whether slots s .. s + n - 1 are vacant, past the inputs that op takes,
 * and no parameter whose home is one of them is defined while the output
 * there lives */
static int
window_vacant(_PyRegCfg *cfg, occupancy *o, const _PyRegOp *op,
              const _PyStackFormat *fmt, int i, int s, int n)
{
    int nl = cfg->nlocalsplus;
    const int *in = _PyReg_IN(cfg, op);
    const int *out = _PyReg_OUT(cfg, op);
    // The op's other inputs stay where they are until it reads them
    int nwin = (fmt->flags & _PyStack_WINDOW) ? op->nread - fmt->ninputs : 1;
    for (int k = nwin; k < op->nread; k++) {
        int h = in[k] >= nl ? _PyRegCfg_Slot(cfg, in[k]) : -1;
        if (h >= s && h < s + n) {
            return 0;
        }
    }
    for (int j = 0; j < n; j++) {
        int v = occ_at(o, s + j - nl);
        int passed = j < op->nout && v == out[j];
        if (v >= 0 && !passed) {
            return 0;
        }
        if (o->has_canon_defs &&
            j < op->nout && out[j] >= _PyReg_FRESH0(cfg) &&
            canon_defined(cfg, o, s + j, i, take_of(cfg, o, out[j])))
        {
            return 0;
        }
    }
    return 1;
}

/* The base of a window: its first input's slot, if its inputs are
 * consecutive from there and its outputs go to vacant slots, else a base
 * where the inputs are staged.  A window whose output is a parameter has the
 * base that puts the parameter in its home. */
static int
window_base(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op,
            const _PyStackFormat *fmt, int i, int *base)
{
    int nl = cfg->nlocalsplus;
    int nwin = op->nread - fmt->ninputs;
    int n = Py_MAX(nwin, op->nout);
    const int *in = _PyReg_IN(cfg, op);
    const int *out = _PyReg_OUT(cfg, op);
    int required = -1;
    for (int j = 0; j < op->nout; j++) {
        if (_PyReg_IS_CANON(cfg, out[j])) {
            required = _PyRegCfg_Slot(cfg, out[j]) - j;
            break;
        }
    }
    int b = in[0] >= nl ? _PyRegCfg_Slot(cfg, in[0]) : -1;
    int ok = b >= nl && (required < 0 || b == required);
    for (int k = 1; ok && k < nwin; k++) {
        ok = in[k] >= nl && _PyRegCfg_Slot(cfg, in[k]) == b + k;
    }
    if (ok && required < 0 && window_vacant(cfg, o, op, fmt, i, b, n)) {
        *base = b;
        return SUCCESS;
    }
    if (required >= 0) {
        b = required;
        RETURN_IF_ERROR(evict(cfg, o, op, fmt, i, b, b + n));
        if (ok) {
            *base = b;
            return SUCCESS;
        }
    }
    else {
        b = nl + o->top;
        while (!window_vacant(cfg, o, op, fmt, i, b, n)) {
            b++;
        }
    }
    for (int k = 0; k < nwin; k++) {
        RETURN_IF_ERROR(stage_input(cfg, o, op, i, k, b + k));
    }
    *base = b;
    return SUCCESS;
}

/* A vacant slot below the top for the one new output of op i, or -1.  A
 * temporary that an op takes below others leaves its slot vacant (SWAP
 * reorders the stack and emits no word), and without reuse the next output
 * would go above the survivor: straight-line code would creep up one slot
 * per such pair.  The slot keeps the three invariants of compaction:
 *
 *   - nothing holds it and no parameter whose home it is gets defined
 *     while the output lives (fresh_conflict());
 *   - it is no input's slot, so the op reads every input before it writes;
 *   - every handler whose range the output lives across finds it at or
 *     above the handler's first slot, where the unwinder releases it;
 *
 * A window that reads the output would stage it back to the top, so such
 * an output keeps the top.
 *
 * Reuse stays clear of what relies on stack order.  A jump that gives its
 * input as its output where it goes (_PyReg_JUMP_OUTPUT) leaves the value
 * in place, so the value must sit in the home of the output's parameter,
 * where stack order puts it: such a value keeps the top, and no reused slot
 * is the home of a parameter that the region defines later. */
static int
reuse_slot(_PyRegCfg *cfg, occupancy *o, const _PyRegOp *op, int i,
           int through)
{
    if (o->nocc >= o->top) {
        return -1;
    }
    int nl = cfg->nlocalsplus;
    int v = _PyReg_OUT(cfg, op)[through];
    if (v < o->fresh0) {
        return -1;
    }
    ensure_take(cfg, o);
    int take = take_of(cfg, o, v);
    if (take <= i || take >= o->region_end ||
        (cfg->ops[take].flags & _PyReg_JUMP_OUTPUT))
    {
        return -1;
    }
    // A window takes its inputs from consecutive slots at the top: a value
    // it reads stays there rather than be staged back
    const _PyRegOp *reader = &cfg->ops[take];
    if (_PyRegCfg_FormatOf(reader->opcode)->flags & _PyStack_WINDOW) {
        return -1;
    }
    int floor = 0;
    for (int j = i + 1; j <= take; j++) {
        const _PyRegOp *u = &cfg->ops[j];
        if (u->opcode != _PyReg_DEAD && u->except >= 0) {
            floor = Py_MAX(floor, _PyRegCfg_HandlerBase(cfg, u->except));
        }
    }
    if (o->top <= 64) {
        if (floor >= o->top) {
            return -1;
        }
        uint64_t top_mask = o->top == 64 ? ~0ULL : ((1ULL << o->top) - 1);
        uint64_t floor_mask = floor == 0 ? ~0ULL : ~((1ULL << floor) - 1);
        uint64_t free_bits = (~o->occ_mask) & top_mask & floor_mask;
        while (free_bits) {
            int s = __builtin_ctzll(free_bits);
            free_bits &= free_bits - 1;
            if (!canon_defined(cfg, o, nl + s, i, o->region_end) &&
                !fresh_conflict(cfg, o, op, i, nl + s - through, through, 1))
            {
                return nl + s;
            }
        }
        return -1;
    }
    for (int s = floor; s < o->top; s++) {
        if (occ_at(o, s) < 0 &&
            !canon_defined(cfg, o, nl + s, i, o->region_end) &&
            !fresh_conflict(cfg, o, op, i, nl + s - through, through, 1))
        {
            return nl + s;
        }
    }
    return -1;
}

/* Whether an output of op from first on is a temporary.  Most ops give the
 * output at `first` itself; an unpack's targets that stores sent to locals
 * leave the others (or none) */
static inline int
any_temp_output(const _PyRegCfg *cfg, const _PyRegOp *op,
                const _PyStackFormat *fmt, int first)
{
    const int *out = _PyReg_OUT(cfg, op);
    for (int j = first; j < op->nout; j++) {
        if (out[j] >= cfg->nlocalsplus) {
            return 1;
        }
        if (!_PyStack_IsDstSpan(fmt)) {
            return 0;
        }
    }
    return 0;
}

static inline void
compact_update_ntemps_fallback(_PyRegCfg *cfg, const _PyRegOp *op,
                               const _PyStackFormat *fmt, int nl, int lenient)
{
    if (op->dst < 0 && !(op->flags & _PyReg_DISCARD) &&
        fmt->dst != _PyStack_NO_DST &&
        !_PyIR_CALL_SHAPED(fmt->operands) &&
        fmt->operands != _PyIR_OPERANDS_SPANS &&
        Py_MAX(op->npop + fmt->dst, 0) >= op->nout)
    {
        for (int r = 0; r < 4; r++) {
            if (fmt->roles[r] == _PyIR_ROLE_DST) {
                cfg->ntemps = Py_MAX(cfg->ntemps, op->depth + fmt->dst + 1);
                break;
            }
        }
    }
    if (lenient && op->nread > 0) {
        const int *in = _PyReg_IN(cfg, op);
        for (int k = 0; k < op->nread; k++) {
            if (in[k] >= nl) {
                int s = _PyRegCfg_Slot(cfg, in[k]);
                if (s >= nl) {
                    cfg->ntemps = Py_MAX(cfg->ntemps, s + 1 - nl);
                }
            }
        }
    }
}

static Py_NO_INLINE int
compact_op_slow(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op,
                const _PyStackFormat *fmt, int i, int top_before)
{
    int nl = cfg->nlocalsplus;
    int *in = _PyReg_IN(cfg, op);
    int *out = _PyReg_OUT(cfg, op);
    int window = (fmt->flags & _PyStack_WINDOW) != 0;
    int stored = window ? fmt->dst : _PyRegOp_Through(op, fmt);
    if (o->ncanon_occ > 0 && op->nout > 0 && !(op->flags & _PyReg_MOVES) &&
        outputs_blocked(cfg, o, op))
    {
        RETURN_IF_ERROR(defer_outputs(cfg, o, op, i));
        in = _PyReg_IN(cfg, op);
        out = _PyReg_OUT(cfg, op);
    }
    if (op->flags & _PyReg_MOVES) {
        // Its outputs are parameters, whose homes are fixed
    }
    else if (window) {
        int base;
        if (op->nread > 0) {
            if (in[0] < nl) {
                return slot_error(cfg, op, "a local in a window");
            }
            RETURN_IF_ERROR(window_base(cfg, o, op, fmt, i, &base));
            in = _PyReg_IN(cfg, op);
            out = _PyReg_OUT(cfg, op);
        }
        else if (op->nout > 0 && _PyReg_IS_CANON(cfg, out[0])) {
            // Its output is a parameter, whose home is fixed
            base = _PyRegCfg_Slot(cfg, out[0]);
            RETURN_IF_ERROR(evict(cfg, o, op, fmt, i, base, base + op->nout));
            in = _PyReg_IN(cfg, op);
            out = _PyReg_OUT(cfg, op);
        }
        else {
            base = nl + top_before;
            while (fresh_conflict(cfg, o, op, i, base, 0, 1)) {
                base++;
            }
        }
        op->base = base;
        int wn = Py_MAX(op->nread, op->nout);
        cfg->ntemps = Py_MAX(cfg->ntemps, base + Py_MAX(wn, 1) - nl);
        for (int j = 0; j < op->nout; j++) {
            // A result that a store elimination sent to a local passes
            // through the window
            if (out[j] >= nl) {
                RETURN_IF_ERROR(assign(cfg, o, out[j], base + j, op));
            }
        }
    }
    else {
        int through = stored;
        if (through < op->nout && any_temp_output(cfg, op, fmt, through)) {
            int dst;
            // An output that is a parameter has a fixed home, whichever of
            // the outputs it is: the others follow it
            int canon = through;
            while (canon < op->nout - 1 && !(out[canon] >= nl
                                             && _PyReg_IS_CANON(cfg, out[canon]))) {
                canon++;
            }
            if (out[canon] >= nl && _PyReg_IS_CANON(cfg, out[canon])) {
                dst = _PyRegCfg_Slot(cfg, out[canon]) - canon;
                RETURN_IF_ERROR(evict(cfg, o, op, fmt, i, dst + through,
                                      dst + op->nout));
                in = _PyReg_IN(cfg, op);
                out = _PyReg_OUT(cfg, op);
            }
            else if (op->nout - through == 1 &&
                     (dst = reuse_slot(cfg, o, op, i, through)) >= 0)
            {
                dst -= through;
            }
            else {
                dst = nl + o->top - through;
                // An output must not land on an input that the handler
                // has not given up yet: only the input at its own stack
                // position, which the handler consumes before writing it.
                // A call is the exception: it reads its operands before it
                // writes, and the store of its result releases the operand
                // that it displaces.
                int bump = 0;
                for (int j = through; j < op->nout && !bump &&
                     fmt->operands == _PyIR_OPERANDS_NONE; j++) {
                    int pos = op->depth - op->npop + j;
                    for (int k = 0; k < op->nread; k++) {
                        int pin = op->depth - op->nread + k;
                        if (in[k] >= nl && pin != pos
                            && _PyRegCfg_Slot(cfg, in[k]) == dst + j)
                        {
                            bump = 1;
                        }
                    }
                }
                // A single output may take the slot of the input at its
                // own stack position, which the op takes
                int own = op->depth - op->npop + through;
                int k = own - (op->depth - op->nread);
                if (bump && op->nout - through == 1 && k >= 0
                    && k < op->nread && in[k] >= nl
                    && k >= op->nread - op->npop
                    && occ_at(o, _PyRegCfg_Slot(cfg, in[k]) - nl) < 0)
                {
                    bump = 0;
                    dst = _PyRegCfg_Slot(cfg, in[k]) - through;
                }
                if (bump) {
                    int high = nl + o->top;
                    for (int k = 0; k < op->nread; k++) {
                        if (in[k] >= nl) {
                            high = Py_MAX(high, _PyRegCfg_Slot(cfg, in[k]) + 1);
                        }
                    }
                    dst = high - through;
                }
                if (fresh_conflict(cfg, o, op, i, dst, through, 0)) {
                    dst = Py_MAX(dst + 1, nl + o->top - through);
                    while (fresh_conflict(cfg, o, op, i, dst, through, 1)) {
                        dst++;
                    }
                }
            }
            for (int j = through; j < op->nout; j++) {
                // An unpack's output that a store sent to a local has no slot
                if (out[j] >= nl) {
                    RETURN_IF_ERROR(assign(cfg, o, out[j], dst + j, op));
                }
            }
        }
        compact_update_ntemps_fallback(cfg, op, fmt, nl, o->lenient);
    }
    if (op->nstage) {
        int lo = INT_MAX, hi = 0;
        for (int j = 0; j < op->nout; j++) {
            int s = out[j] >= nl ? _PyRegCfg_Slot(cfg, out[j]) : -1;
            if (s >= 0) {
                lo = Py_MIN(lo, s);
                hi = Py_MAX(hi, s + 1);
            }
        }
        RETURN_IF_ERROR(place_evicted(cfg, o, op, fmt, i, lo, hi));
    }
    for (int j = 0; j < op->nout; j++) {
        int v = out[j];
        if (v < nl) {
            continue;
        }
        int s = _PyRegCfg_Slot(cfg, v);
        if (s < 0) {
            return slot_error(cfg, op, "an output without a slot");
        }
        cfg->ntemps = Py_MAX(cfg->ntemps, s - nl + 1);
        // A jump whose result a store elimination sent to a local leaves
        // the result's slot NULL where it falls through
        if ((op->dst >= 0 && j == stored) || (op->flags & _PyReg_JUMP_OUTPUT)
            || ((op->flags & _PyReg_DISCARD) && j == stored)) {
            continue;
        }
        RETURN_IF_ERROR(occ_take(o, s - nl, v, op));
    }
    return SUCCESS;
}

static int
compact_resolve_dst_conflict(const _PyRegCfg *cfg, const occupancy *o,
                             const _PyRegOp *op, const int *in, int nl, int dst)
{
    int bump = 0;
    int pos = op->depth - op->npop;
    for (int k = 0; k < op->nread; k++) {
        int pin = op->depth - op->nread + k;
        if (in[k] >= nl && pin != pos && _PyRegCfg_Slot(cfg, in[k]) == dst) {
            bump = 1;
            break;
        }
    }
    if (!bump) {
        return dst;
    }
    int own = pos - (op->depth - op->nread);
    if (own >= 0 && own < op->nread && in[own] >= nl &&
        own >= op->nread - op->npop &&
        occ_at(o, _PyRegCfg_Slot(cfg, in[own]) - nl) < 0)
    {
        return _PyRegCfg_Slot(cfg, in[own]);
    }
    int high = dst;
    for (int k = 0; k < op->nread; k++) {
        if (in[k] >= nl) {
            high = Py_MAX(high, _PyRegCfg_Slot(cfg, in[k]) + 1);
        }
    }
    return high;
}

static inline int
compact_op(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op, int i)
{
    int nl = cfg->nlocalsplus;
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
    int *in = _PyReg_IN(cfg, op);
    int *out = _PyReg_OUT(cfg, op);
    int nin = op->nread + op->nimplicit;
    int window = (fmt->flags & _PyStack_WINDOW) != 0;
    // A window without inputs starts at the stack top, above the values a
    // raise leaves for the unwinder
    int top_before = o->top;
    // The staging moves of an earlier compaction take their sources
    if (op->nstage > 0) {
        const int *stage = &cfg->operands[_PyRegCfg_OpCold(cfg, op)->stage];
        for (int q = 0; q < op->nstage; q++) {
            int v = stage[2 * q];
            if (v >= nl && _PyRegCfg_Slot(cfg, v) >= nl) {
                occ_free(o, _PyRegCfg_Slot(cfg, v) - nl, v);
            }
        }
    }
    // Inputs that the op takes free their slots: the popped ones, and
    // those a raise leaves for the unwinder, but not its recipe's.  A
    // value that is no longer read but not yet taken still holds its slot,
    // as in a loop that never exits.  A move takes its sources.
    int free_start = op->nread - op->npop;
    int free_end = nin - op->nrecipe;
    if (free_start < free_end) {
        if (op->nout == 0) {
            for (int k = free_start; k < free_end; k++) {
                int v = in[k];
                if (v >= nl) {
                    int sv = _PyRegCfg_Slot(cfg, v);
                    if (sv >= nl) {
                        occ_free(o, sv - nl, v);
                    }
                }
            }
        }
        else {
            for (int k = free_start; k < free_end; k++) {
                int v = in[k];
                if (v < nl) {
                    continue;
                }
                int sv = _PyRegCfg_Slot(cfg, v);
                if (sv < nl) {
                    continue;
                }
                int passed = 0;
                for (int j = 0; j < op->nout; j++) {
                    passed |= out[j] == v;
                }
                if (!passed) {
                    occ_free(o, sv - nl, v);
                }
            }
        }
    }

    if (!window && !(op->flags & _PyReg_MOVES) && op->nstage == 0) {
        /* Fast path for zero-output ops (StoreLocal, Return, Jump, Retire,
         * TestBranch, StoreAttr, StoreSubscr, Resume, ...) and single-output
         * ops whose sole output is a local. */
        if (op->nout == 0 || (op->nout == 1 && out[0] < nl)) {
            if (o->lenient || fmt->dst != _PyStack_NO_DST) {
                compact_update_ntemps_fallback(cfg, op, fmt, nl, o->lenient);
            }
            return SUCCESS;
        }
        /* Fast path for common single-output register-style ops (Const,
         * LocalRead, binary/attr/call ops) with no canonical conflicts and no
         * occupancy holes below top. */
        if (op->nout == 1 && !o->has_canon_defs && o->nocc == o->top &&
            out[0] >= o->fresh0 && _PyRegOp_Through(op, fmt) == 0)
        {
            int dst = nl + o->top;
            if (op->nread > 0 && fmt->operands == _PyIR_OPERANDS_NONE) {
                dst = compact_resolve_dst_conflict(cfg, o, op, in, nl, dst);
            }
            int v = out[0];
            int idx = cfg->ncanon + (v - o->fresh0);
            int *slot_p = &cfg->slot[idx];
            int cur = *slot_p;
            if (cur < 0) {
                *slot_p = dst;
            }
            else if (cur != dst && !o->lenient) {
                return slot_error(cfg, op, "a temporary in two slots");
            }
            else {
                *slot_p = dst;
            }
            int rel = dst - nl;
            cfg->ntemps = Py_MAX(cfg->ntemps, rel + 1);
            if (o->lenient) {
                compact_update_ntemps_fallback(cfg, op, fmt, nl, 1);
            }
            if (op->dst >= 0 || (op->flags & (_PyReg_JUMP_OUTPUT | _PyReg_DISCARD))) {
                return SUCCESS;
            }
            if (rel == o->top && rel < o->cap && rel < o->max_slots) {
                assert(o->occ[rel] < 0);
                o->occ[rel] = v;
                if ((unsigned)rel < 64) {
                    o->occ_mask |= (1ULL << rel);
                }
                o->nocc++;
                o->top = rel + 1;
                return SUCCESS;
            }
            return occ_take(o, rel, v, op);
        }
    }

    return compact_op_slow(cfg, o, op, fmt, i, top_before);
}

/* A folded load under a temporary that its reader also reads keeps its
 * slot until the reader runs.  A handler may write an output only to the
 * slot of the input at the output's own stack position, or to a slot no
 * input holds; were the load's slot given to the values above it, the
 * reader's result would have to go above them, and a window that then
 * reads it would not be consecutive. */
static int
reserve_folded(_PyRegCfg *cfg, occupancy *o, _PyRegOp *load)
{
    int nl = cfg->nlocalsplus;
    const _PyRegOpCold *lcold = _PyRegCfg_OpCold(cfg, load);
    const _PyRegOp *reader = &cfg->ops[lcold->reader];
    // A call reads its operands from words: no result has to clear them
    if (_PyIR_CALL_SHAPED(
            _PyRegCfg_FormatOf(reader->opcode)->operands)) {
        return SUCCESS;
    }
    const int *in = _PyReg_IN(cfg, reader);
    int above = 0;
    for (int k = lcold->reader_k + 1; k < reader->nread; k++) {
        above |= in[k] >= nl;
    }
    if (!above) {
        return SUCCESS;
    }
    int v = _PyReg_OUT(cfg, load)[0];
    RETURN_IF_ERROR(assign(cfg, o, v, nl + o->top, load));
    RETURN_IF_ERROR(occ_take(o, o->top, v, load));
    cfg->ntemps = Py_MAX(cfg->ntemps, o->top);
    o->reserved[o->nreserved++] = load;
    return SUCCESS;
}

/* The reader of folded loads frees the slots they kept. */
static void
release_folded(_PyRegCfg *cfg, occupancy *o, int reader)
{
    int n = 0;
    for (int r = 0; r < o->nreserved; r++) {
        _PyRegOp *load = o->reserved[r];
        if (_PyRegCfg_OpCold(cfg, load)->reader == reader) {
            int v = _PyReg_OUT(cfg, load)[0];
            occ_free(o, _PyRegCfg_Slot(cfg, v) - cfg->nlocalsplus, v);
        }
        else {
            o->reserved[n++] = load;
        }
    }
    o->nreserved = n;
}

static inline void
verify_ntemps_debug(const _PyRegCfg *cfg)
{
#ifndef NDEBUG
    int nl = cfg->nlocalsplus;
    int expected = 0;
    for (int b = 0; b < cfg->nblocks; b++) {
        expected = Py_MAX(expected, cfg->blocks[b].startdepth);
    }
    for (int i = 0; i < cfg->nops; i++) {
        const _PyRegOp *op = &cfg->ops[i];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
        _PyRegSlots slots;
        _PyRegCfg_OpSlotsWithFmt(cfg, op, fmt, &slots);
        int high = -1;
        int ndst = 0;
        for (int r = 0; r < 4; r++) {
            int role = fmt->roles[r];
            if (role == _PyIR_ROLE_DST && fmt->dst != _PyStack_NO_DST
                && !(op->flags & _PyReg_DISCARD)) {
                high = Py_MAX(high, slots.out[ndst++]);
            }
            else if (role == _PyIR_ROLE_GROUP) {
                int n = Py_MAX(op->nread, op->nout);
                high = Py_MAX(high, slots.base + Py_MAX(n, 1) - 1);
            }
            else if (role >= _PyIR_ROLE_SRC) {
                high = Py_MAX(high, slots.in[role - _PyIR_ROLE_SRC]);
            }
        }
        expected = Py_MAX(expected, high + 1 - nl);
    }
    assert(cfg->ntemps >= expected);
#else
    (void)cfg;
#endif
}

enum {
    COMPACT_OCC_STATIC = 64,
    COMPACT_RES_STATIC = 128,
    COMPACT_TAKE_STATIC = 256,
    COMPACT_CANON_STATIC = 64,
    COMPACT_CENT_STATIC = 256,
};

typedef struct {
    int occ[COMPACT_OCC_STATIC];
    _PyRegOp *reserved[COMPACT_RES_STATIC];
    int take[COMPACT_TAKE_STATIC];
    int canon_head[COMPACT_CANON_STATIC];
    int canon_op[COMPACT_CENT_STATIC];
    int canon_next[COMPACT_CENT_STATIC];
} compact_scratch;

/* Process-wide reusable scratch buffer for _PyRegCfg_Compact(), eliminating
 * the 4.8 KB stack frame, stack-probe page, and stack canary on every compile.
 * Guarded by an atomic busy flag so concurrent subinterpreter (per-interpreter
 * GIL) or free-threaded compiles and unexpected reentrancy safely fall back
 * to heap buffers. */
static compact_scratch compact_static_scratch;
static int compact_static_in_use = 0;

static inline void
compact_release_static(int use_static)
{
    if (use_static) {
        _Py_atomic_store_int_release(&compact_static_in_use, 0);
    }
}

static int
compact_collect_canon_defs(const _PyRegCfg *cfg, int reg_start, int reg_end,
                           int *canon_head, int *canon_op, int *canon_next)
{
    int nl = cfg->nlocalsplus;
    unsigned ncanon_u = (unsigned)cfg->ncanon;
    if (ncanon_u == 0) {
        return 0;
    }
    const int *opnds = cfg->operands;
    const _PyRegOp *ops = cfg->ops;
    int nentries = 0;
    const _PyRegOp *op = &ops[reg_end - 1];
    for (int i = reg_end - 1; i >= reg_start; i--, op--) {
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        int nout = op->nout;
        const int *out = &opnds[op->out];
        const int *in = &opnds[op->in];
        int nin = op->nread + op->nimplicit;
        for (int j = 0; j < nout; j++) {
            int v = out[j];
            unsigned cidx = (unsigned)(v - nl);
            if (cidx >= ncanon_u) {
                continue;
            }
            int passed = 0;
            for (int k = 0; k < nin; k++) {
                passed |= in[k] == v;
            }
            if (passed) {
                continue;
            }
            if (nentries == 0) {
                memset(canon_head, 0xFF, (size_t)cfg->ncanon * sizeof(int));
            }
            int h = canon_head[cidx];
            if (h < 0 || canon_op[h] != i) {
                canon_op[nentries] = i;
                canon_next[nentries] = h;
                canon_head[cidx] = nentries++;
            }
        }
        // A deferred output's staging move defines its parameter
        if (op->nstage > 0) {
            const int *stage = &opnds[cfg->op_cold[i].stage];
            for (int q = 0; q < op->nstage; q++) {
                int v = stage[2 * q + 1];
                unsigned cidx = (unsigned)(v - nl);
                if (cidx >= ncanon_u) {
                    continue;
                }
                if (nentries == 0) {
                    memset(canon_head, 0xFF, (size_t)cfg->ncanon * sizeof(int));
                }
                int h = canon_head[cidx];
                if (h < 0 || canon_op[h] != i) {
                    canon_op[nentries] = i;
                    canon_next[nentries] = h;
                    canon_head[cidx] = nentries++;
                }
            }
        }
    }
    return nentries;
}

int _Py_NO_STACK_PROTECTOR
_PyRegCfg_Compact(_PyRegCfg *cfg)
{
    int use_static = (_Py_atomic_exchange_int(&compact_static_in_use, 1) == 0);
    compact_scratch *scratch = use_static ? &compact_static_scratch : NULL;

    int nl = cfg->nlocalsplus;
    int fresh0 = _PyReg_FRESH0(cfg);
    int nfresh = cfg->nvregs - fresh0;
    int nregs = cfg->ncanon + nfresh;
    int slot_cap = Py_MAX(nregs, 1);
    if (Py_UNLIKELY(cfg->slot != NULL)) {
        PyMem_Free(cfg->slot);
    }
    cfg->slot = PyMem_Malloc((size_t)slot_cap * sizeof(int));
    if (Py_UNLIKELY(cfg->slot == NULL)) {
        compact_release_static(use_static);
        PyErr_NoMemory();
        return ERROR;
    }

    int cap = Py_MIN(cfg->ncanon + 8, IR_MAX_SLOTS);
    int occ_heap = (!use_static || cap > COMPACT_OCC_STATIC);
    int *occ = occ_heap ? PyMem_Malloc((size_t)cap * sizeof(int)) : scratch->occ;
    int occ_buf_cap = occ_heap ? cap : COMPACT_OCC_STATIC;

    int res_heap = (!use_static || cfg->nops > COMPACT_RES_STATIC);
    _PyRegOp **reserved = res_heap
        ? PyMem_Malloc((size_t)Py_MAX(cfg->nops, 1) * sizeof(_PyRegOp *))
        : scratch->reserved;

    int take_cap = Py_MAX(nfresh, 1);
    int take_heap = (!use_static || take_cap > COMPACT_TAKE_STATIC);
    int *take = take_heap ? PyMem_Malloc((size_t)take_cap * sizeof(int)) : scratch->take;
    if (!take_heap) {
        take_cap = COMPACT_TAKE_STATIC;
    }

    int chead_heap = (cfg->ncanon > 0 && (!use_static || cfg->ncanon > COMPACT_CANON_STATIC));
    int *canon_head = chead_heap
        ? PyMem_Malloc((size_t)cfg->ncanon * sizeof(int))
        : (use_static ? scratch->canon_head : NULL);

    int cent_heap = (cfg->ncanon > 0 && (!use_static || cfg->noperands > COMPACT_CENT_STATIC));
    int *canon_op = cent_heap
        ? PyMem_Malloc((size_t)Py_MAX(cfg->noperands, 1) * sizeof(int))
        : (use_static ? scratch->canon_op : NULL);
    int *canon_next = cent_heap
        ? PyMem_Malloc((size_t)Py_MAX(cfg->noperands, 1) * sizeof(int))
        : (use_static ? scratch->canon_next : NULL);

    if (Py_UNLIKELY(occ == NULL || reserved == NULL || take == NULL ||
                    (cfg->ncanon > 0 &&
                     (canon_head == NULL || canon_op == NULL || canon_next == NULL))))
    {
        if (take_heap) PyMem_Free(take);
        if (chead_heap) PyMem_Free(canon_head);
        if (cent_heap) {
            PyMem_Free(canon_op);
            PyMem_Free(canon_next);
        }
        if (res_heap) PyMem_Free(reserved);
        if (occ_heap) PyMem_Free(occ);
        compact_release_static(use_static);
        PyErr_NoMemory();
        return ERROR;
    }

    for (int i = 0; i < cfg->ncanon; i++) {
        cfg->slot[i] = nl + i;
    }
    if (nfresh > 0) {
        memset(cfg->slot + cfg->ncanon, 0xFF, (size_t)nfresh * sizeof(int));
    }
    memset(occ, 0xFF, (size_t)cap * sizeof(int));
    cfg->ntemps = 0;

    _PyRegOp *const ops = cfg->ops;
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int max_slots = interp != NULL
                    ? interp->ceval.jit_config.regcfg_max_slots : IR_MAX_SLOTS;
    occupancy o = {
        .cfg = cfg,
        .occ = occ, .occ_mask = 0, .cap = cap, .occ_buf_cap = occ_buf_cap,
        .top = 0, .nocc = 0, .ncanon_occ = 0, .fresh0 = fresh0,
        .max_slots = max_slots, .take_built = 0, .occ_heap = occ_heap,
        .take_heap = take_heap, .slot_cap = slot_cap, .take_cap = take_cap,
        .reserved = reserved, .take = take, .canon_head = canon_head,
        .canon_op = canon_op, .canon_next = canon_next,
    };
    int err = SUCCESS;
    for (int b = 0; b < cfg->nblocks && err == SUCCESS; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        cfg->ntemps = Py_MAX(cfg->ntemps, blk->startdepth);
        o.lenient = !blk->reachable;
        if (!blk->continued) {
            // The parameters that the region defines, in op order
            int last = b;
            while (last + 1 < cfg->nblocks && cfg->blocks[last + 1].continued) {
                last++;
            }
            o.region_end = cfg->blocks[last].end;
            int nentries = compact_collect_canon_defs(
                cfg, blk->start, o.region_end,
                canon_head, canon_op, canon_next);
            o.has_canon_defs = (nentries > 0);
            if (o.has_canon_defs && !o.take_built) {
                ensure_take(cfg, &o);
            }
            if (o.top > 0) {
                memset(o.occ, 0xFF, (size_t)o.top * sizeof(int));
            }
            // The stack at a region's entry is canonical, and every value
            // on it holds its slot until an op takes it
            o.top = 0;
            o.occ_mask = 0;
            o.nocc = 0;
            o.ncanon_occ = 0;
            o.nreserved = 0;
            if (blk->startdepth > 0) {
                err = occ_reserve(&o, blk->startdepth - 1);
                if (err == SUCCESS) {
                    for (int k = 0; k < blk->startdepth; k++) {
                        o.occ[k] = nl + k;
                    }
                    o.top = blk->startdepth;
                    o.occ_mask = blk->startdepth >= 64
                        ? ~0ULL : ((1ULL << blk->startdepth) - 1);
                    o.nocc = blk->startdepth;
                    o.ncanon_occ = blk->startdepth;
                }
            }
        }
        for (int i = blk->start; err == SUCCESS && i < blk->end; i++) {
            _PyRegOp *op = &ops[i];
            if (op->opcode != _PyReg_DEAD) {
                if (o.nreserved > 0) {
                    release_folded(cfg, &o, i);
                }
                err = compact_op(cfg, &o, op, i);
            }
            else if (op->flags & _PyReg_LOAD_FOLDED) {
                err = reserve_folded(cfg, &o, op);
            }
        }
    }
    if (res_heap) PyMem_Free(reserved);
    if (o.occ_heap) PyMem_Free(o.occ);
    if (o.take_heap) PyMem_Free(o.take);
    if (chead_heap) PyMem_Free(canon_head);
    if (cent_heap) {
        PyMem_Free(canon_op);
        PyMem_Free(canon_next);
    }
    compact_release_static(use_static);
    RETURN_IF_ERROR(err);
    verify_ntemps_debug(cfg);
    return SUCCESS;
}


/* Resolution.  Allocation leaves moves where homes disagree: the staging
 * moves before an op and the parallel moves (_PyReg_MOVES) that bind a
 * region's parameters at an edge.  Each set becomes one Move.Transfer
 * word (Python/register_ops/values.rop), whose run is the parallel move
 * that the unwinder's recipes sequence the same way
 * (_PyRegCfg_SequenceRecipe()).  A
 * move's target is vacant (NULL) or the source of another move of the
 * set, so no value ever has two owners, and none is left behind.  The
 * set is sequenced here: the pairs that form no cycle are ordered so that
 * each destination is vacant when its pair runs, and each cycle becomes a
 * Rotate.Cycle word of its own.  The word
 * keeps its op's handler, with the recipe that finds the handler's values
 * where they are before it (_PyReg_SLOT_RECIPE). */

typedef struct {
    int *src;           // pending moves, slot to slot
    int *dst;
    int n;
} move_set;

/* The parallel moves of op as slot pairs in m, and its recipe: the slot
 * before the moves of each value that the handler finds elsewhere than its
 * home, in from[], and the home, in home[]. */
static int
collect_moves(_PyRegCfg *cfg, _PyRegOp *op, move_set *m, int *from,
              int *home, int *nrec)
{
    const int *in = _PyReg_IN(cfg, op);
    const int *out = _PyReg_OUT(cfg, op);
    const _PyRegOpCold *cold = _PyRegCfg_OpCold(cfg, op);
    const int *stage = op->nstage > 0 ? &cfg->operands[cold->stage] : NULL;
    m->n = 0;
    int moves = (op->flags & _PyReg_MOVES) != 0;
    // A parallel move runs with the staging moves before it as one
    int npairs = (moves ? op->nout : 0) + op->nstage;
    for (int q = 0; q < npairs; q++) {
        int st = q - (moves ? op->nout : 0);
        int v = st < 0 ? in[op->nread + q] : stage[2 * st];
        int x = st < 0 ? out[q] : stage[2 * st + 1];
        for (int p = 0; moves && st >= 0 && p < op->nout; p++) {
            if (in[op->nread + p] == x) {
                return slot_error(cfg, op, "a move of what a staging move gives");
            }
        }
        int a = _PyRegCfg_Slot(cfg, v), b = _PyRegCfg_Slot(cfg, x);
        if (a < cfg->nlocalsplus || b < cfg->nlocalsplus) {
            return slot_error(cfg, op, "a move from or to a local");
        }
        if (a != b) {
            m->src[m->n] = a;
            m->dst[m->n] = b;
            m->n++;
        }
    }
    *nrec = 0;
    const int *rsrc = &in[op->nread + op->nimplicit - op->nrecipe];
    for (int q = 0; q < op->nrecipe; q++) {
        int r = rsrc[q];
        int s = _PyRegCfg_Slot(cfg, r);
        // A parallel move's recipe names the values before it; an op's
        // names those that its staging gives
        for (int p = 0; !moves && p < op->nstage; p++) {
            if (stage[2 * p + 1] == r) {
                s = _PyRegCfg_Slot(cfg, stage[2 * p]);
            }
        }
        from[*nrec] = s;
        home[*nrec] = _PyRegCfg_Slot(
            cfg, _PyReg_CANON(cfg, cfg->operands[cold->recipe + q]));
        (*nrec)++;
    }
    // A parameter that a staging move gives, as for a deferred output, is
    // where its source is until the move
    int hd = op->except >= 0 ? _PyRegCfg_HandlerBase(cfg, op->except) : 0;
    for (int p = 0; p < op->nstage; p++) {
        int x = stage[2 * p + 1];
        if (_PyReg_IS_CANON(cfg, x) && x - cfg->nlocalsplus < hd) {
            from[*nrec] = _PyRegCfg_Slot(cfg, stage[2 * p]);
            home[*nrec] = _PyRegCfg_Slot(cfg, x);
            (*nrec)++;
        }
    }
    return SUCCESS;
}

/* Sequence the n pairs src[q] to dst[q], which are a parallel move: the
 * pairs that form no cycle, in place and in order (a pair runs when no pair
 * that has not run reads its destination), the number of which is returned,
 * and the cycles after them in cyc[], each as the homes in turn: home i + 1
 * takes home i's owner, and home 0 the last's.  cycle_len[] gets the length
 * of each and *ncycles their number.  scratch has room for 3n ints. */
int
_PyRegCfg_SequenceMoves(int n, int *src, int *dst, int *scratch, int *cyc,
                        int *cycle_len, int *ncycles)
{
    int *src0 = scratch, *dst0 = scratch + n, *ran = scratch + 2 * n;
    memcpy(src0, src, n * sizeof(int));
    memcpy(dst0, dst, n * sizeof(int));
    memset(ran, 0, n * sizeof(int));
    int out = 0, left = n, ncyc = 0;
    *ncycles = 0;
    for (int progress = 1; progress && left > 0;) {
        progress = 0;
        for (int q = 0; q < n; q++) {
            if (ran[q]) {
                continue;
            }
            int blocked = 0;
            for (int p = 0; p < n && !blocked; p++) {
                blocked = !ran[p] && p != q && src0[p] == dst0[q];
            }
            if (blocked) {
                continue;
            }
            src[out] = src0[q];
            dst[out] = dst0[q];
            out++;
            ran[q] = 1;
            left--;
            progress = 1;
        }
    }
    // What is left is cycles: pair q's destination is the next pair's source
    for (int q = 0; q < n; q++) {
        if (ran[q]) {
            continue;
        }
        int len = 0;
        for (int p = q;;) {
            cyc[ncyc++] = src0[p];
            len++;
            ran[p] = 1;
            int next = -1;
            for (int r = 0; r < n && next < 0; r++) {
                if (!ran[r] && src0[r] == dst0[p]) {
                    next = r;
                }
            }
            if (next < 0) {
                break;
            }
            p = next;
        }
        cycle_len[(*ncycles)++] = len;
    }
    return out;
}

/* The sequenced ingress recipe (pycore_ir_exception.h) of the n pairs of a
 * source slot and a home, in out[], which has room for 4 * n + 3 entries:
 * the pairs that form no cycle in order, then the pairs of each cycle in
 * turn, then the cycles' lengths and the sources that no home takes, which
 * the unwinder releases.  Returns the entries, or -1 with MemoryError. */
int
_PyRegCfg_SequenceRecipe(int n, const int *from, const int *home, int32_t *out)
{
    int buf_stack[8 * 16];
    int *buf = n <= 16 ? buf_stack : PyMem_Malloc(8 * (size_t)n * sizeof(int));
    if (buf == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    int *src = buf, *dst = buf + n, *scratch = buf + 2 * n;
    int *cyc = buf + 5 * n, *cycle_len = buf + 6 * n;
    memcpy(src, from, n * sizeof(int));
    memcpy(dst, home, n * sizeof(int));
    int ncycles;
    int npath = _PyRegCfg_SequenceMoves(n, src, dst, scratch, cyc, cycle_len,
                                        &ncycles);
    int at = 0;
    out[at++] = n;
    for (int q = 0; q < npath; q++) {
        out[at++] = src[q];
        out[at++] = dst[q];
    }
    for (int c = 0, first = 0; c < ncycles; first += cycle_len[c++]) {
        for (int i = 0; i < cycle_len[c]; i++) {
            out[at++] = cyc[first + i];
            out[at++] = cyc[first + (i + 1) % cycle_len[c]];
        }
    }
    out[at++] = ncycles;
    for (int c = 0; c < ncycles; c++) {
        out[at++] = cycle_len[c];
    }
    int nrel_at = at++;
    int nrel = 0;
    for (int q = 0; q < npath; q++) {
        int is_home = 0;
        for (int p = 0; p < n; p++) {
            is_home |= home[p] == src[q];
        }
        if (!is_home) {
            out[at++] = src[q];
            nrel++;
        }
    }
    out[nrel_at] = nrel;
    if (buf != buf_stack) {
        PyMem_Free(buf);
    }
    return at;
}

/* A resolved move word at the place of op: the slots are operands[at...],
 * counts first */
static void
init_move_word(_PyRegOp *move, _PyRegOpCold *mcold,
               const _PyRegOp *op, const _PyRegOpCold *cold,
               int opcode, int elems, int npairs, int recipe_at)
{
    *move = *op;
    *mcold = *cold;
    move->opcode = opcode;
    move->oparg = 0;
    move->in = elems;
    move->nread = move->npop = move->nimplicit = move->nout = 0;
    move->nstage = 0;
    move->dst = move->target = -1;
    move->flags = _PyReg_SLOT_RECIPE | _PyReg_MOVE_SLOTS;
    move->nrecipe = (int16_t)npairs;
    mcold->reader = -1;
    mcold->completion = mcold->kwnames = 0;
    mcold->recipe = recipe_at;
    mcold->stage = 0;
}

int
_PyRegCfg_ResolveMoves(_PyRegCfg *cfg)
{
    int extra = 0, max = 1;
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        int n = ((op->flags & _PyReg_MOVES) ? op->nout : 0) + op->nstage;
        // A word for the pairs that form no cycle, and one for each cycle
        extra += n > 0 ? n / 2 + 1 : 0;
        max = Py_MAX(max, n + op->nrecipe);
    }
    if (extra == 0) {
        return SUCCESS;
    }
    int err = ERROR;
    int first_buf[128];
    int index_buf[128];
    int scratch_buf[12 * 16];
    int idx_heap = (cfg->nops + 1 > 128);
    int buf_heap = (max > 16);
    _PyRegOp *ops = PyMem_Malloc((size_t)(cfg->nops + extra) * sizeof(_PyRegOp));
    _PyRegOpCold *op_cold = PyMem_Malloc((size_t)(cfg->nops + extra) * sizeof(_PyRegOpCold));
    int *first = idx_heap ? PyMem_Malloc((size_t)(cfg->nops + 1) * sizeof(int)) : first_buf;
    int *index = idx_heap ? PyMem_Malloc((size_t)(cfg->nops + 1) * sizeof(int)) : index_buf;
    int *buf = buf_heap ? PyMem_Malloc((size_t)(12 * max) * sizeof(int)) : scratch_buf;
    if (ops == NULL || op_cold == NULL || first == NULL || index == NULL || buf == NULL) {
        PyErr_NoMemory();
        goto done;
    }
    move_set m = {.src = buf, .dst = buf + max};
    int *from = buf + 4 * max, *home = buf + 5 * max;
    int *scratch = buf + 6 * max, *cyc = buf + 9 * max;
    int *cycle_len = buf + 10 * max;
    int nops = 0;
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        const _PyRegOpCold *cold = &cfg->op_cold[i];
        first[i] = nops;
        int moves = (op->flags & _PyReg_MOVES) != 0;
        if (op->opcode == _PyReg_DEAD || (!moves && op->nstage == 0)) {
            index[i] = nops;
            ops[nops] = *op;
            op_cold[nops] = *cold;
            nops++;
            continue;
        }
        int nrec;
        if (collect_moves(cfg, op, &m, from, &home[0], &nrec) < 0) {
            goto done;
        }
        if (m.n > 0) {
            // The recipe before the word: where the handler's values are
            int npairs = 0;
            for (int q = 0; q < nrec; q++) {
                npairs += from[q] != home[q];
            }
            int at = 0;
            if (npairs && _PyRegCfg_AddOperands(cfg, 2 * npairs, &at) < 0) {
                goto done;
            }
            int *pairs = &cfg->operands[at];
            for (int q = 0, p = 0; q < nrec; q++) {
                if (from[q] != home[q]) {
                    pairs[2 * p] = from[q];
                    pairs[2 * p + 1] = home[q];
                    p++;
                }
            }
            int ncycles;
            m.n = _PyRegCfg_SequenceMoves(m.n, m.src, m.dst, scratch, cyc,
                                          cycle_len, &ncycles);
            // The first word of the set carries the recipe: the others
            // follow it with no op between
            int first_word = 1;
            int homes = 0;
            for (int c = 0; c < ncycles; c++) {
                int len = cycle_len[c], elems;
                if (_PyRegCfg_AddOperands(cfg, 2 + len, &elems) < 0) {
                    goto done;
                }
                int *e = &cfg->operands[elems];
                e[0] = len;
                e[1] = 0;
                memcpy(e + 2, cyc + homes, len * sizeof(int));
                homes += len;
                init_move_word(&ops[nops], &op_cold[nops], op, cold,
                               ROP_OP_Rotate_Cycle, elems,
                               first_word ? npairs : 0, first_word ? at : 0);
                nops++;
                first_word = 0;
            }
            if (m.n > 0) {
                int elems;
                if (_PyRegCfg_AddOperands(cfg, 2 + 2 * m.n, &elems) < 0) {
                    goto done;
                }
                // Its counts, then the destinations, then the sources
                int *e = &cfg->operands[elems];
                e[0] = e[1] = m.n;
                for (int q = 0; q < m.n; q++) {
                    e[2 + q] = m.dst[q];
                    e[2 + m.n + q] = m.src[q];
                }
                init_move_word(&ops[nops], &op_cold[nops], op, cold,
                               ROP_SELECT_Move_transfer,
                               elems, first_word ? npairs : 0,
                               first_word ? at : 0);
                nops++;
            }
        }
        index[i] = nops;
        if (moves) {
            // Its words are the moves: it stays, without a word
            ops[nops] = *op;
            op_cold[nops] = *cold;
            ops[nops].opcode = _PyReg_DEAD;
            ops[nops].flags = 0;
            nops++;
        }
        else {
            ops[nops] = *op;
            op_cold[nops] = *cold;
            ops[nops].nstage = 0;
            nops++;
        }
    }
    first[cfg->nops] = index[cfg->nops] = nops;
    for (int i = 0; i < nops; i++) {
        _PyRegOp *op = &ops[i];
        _PyRegOpCold *cold = &op_cold[i];
        if (op->flags & _PyReg_LOAD_FOLDED) {
            cold->reader = index[cold->reader];
        }
        if (cold->completion > 0) {
            cold->completion = index[cold->completion - 1] + 1;
        }
    }
    for (int b = 0; b < cfg->nblocks; b++) {
        cfg->blocks[b].start = first[cfg->blocks[b].start];
        cfg->blocks[b].end = first[cfg->blocks[b].end];
    }
    PyMem_Free(cfg->ops);
    PyMem_Free(cfg->op_cold);
    cfg->ops = ops;
    cfg->op_cold = op_cold;
    ops = NULL;
    op_cold = NULL;
    cfg->nops = cfg->aops = nops;
    err = SUCCESS;
done:
    PyMem_Free(ops);
    PyMem_Free(op_cold);
    if (idx_heap) {
        PyMem_Free(first);
        PyMem_Free(index);
    }
    if (buf_heap) {
        PyMem_Free(buf);
    }
    return err;
}
