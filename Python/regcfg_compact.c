/* Register CFG slot allocation (compaction), staging, parallel-move
 * sequencing and ingress-recipe resolution.
 */

#include "Python.h"

#include "pycore_interp.h"
#include "pycore_ir.h"                // IR_MAX_SLOTS, IR_NO_DST
#include "pycore_pystate.h"           // _PyInterpreterState_GET()
#include "pycore_regcfg.h"
#include "pycore_rop_metadata.h"      // ROP_OP_Rotate_Cycle, ROP_SELECT_Move_transfer

#include "regcfg_internal.h"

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
slot_error(const _PyRegOp *op, const char *what)
{
    PyErr_Format(PyExc_SystemError, "register allocation: %s at line %d "
                 "(opcode %d)", what, op->loc.lineno, op->opcode);
    return ERROR;
}

typedef struct {
    int *occ;               // per slot less nlocalsplus, its register or -1
    int cap;                // the slots that occ has room for; later ones are free
    int top;                // the slots from top up are free
    int lenient;            // unreachable code, which never runs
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
    int *occ = PyMem_Realloc(o->occ, cap * sizeof(int));
    if (occ == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    for (int i = o->cap; i < cap; i++) {
        occ[i] = -1;
    }
    o->occ = occ;
    o->cap = cap;
    return SUCCESS;
}

static inline void
occ_free(occupancy *o, int s, int v)
{
    if (occ_at(o, s) == v) {
        o->occ[s] = -1;
        while (o->top > 0 && occ_at(o, o->top - 1) < 0) {
            o->top--;
        }
    }
}

static inline int
occ_take(occupancy *o, int s, int v, const _PyRegOp *op)
{
    if (s < 0) {
        return slot_error(op, "a negative slot");
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int max_slots = interp != NULL
                    ? interp->ceval.jit_config.regcfg_max_slots : IR_MAX_SLOTS;
    if (s >= max_slots) {
        // A limit, not an invariant: source can in principle reach it.
        PyErr_Format(PyExc_SyntaxError,
                     "too many temporaries in function at line %d "
                     "(limit %d slots)", op->loc.lineno, max_slots);
        return ERROR;
    }
    RETURN_IF_ERROR(occ_reserve(o, s));
    if (o->occ[s] >= 0 && o->occ[s] != v && !o->lenient) {
        PyErr_Format(PyExc_SystemError, "register allocation: two live "
                     "temporaries in slot %d (%d and %d) at line %d "
                     "(opcode %d)", s, o->occ[s], v, op->loc.lineno,
                     op->opcode);
        return ERROR;
    }
    o->occ[s] = v;
    if (s + 1 > o->top) {
        o->top = s + 1;
    }
    return SUCCESS;
}

/* Whether a parameter whose home is slot s is defined after op i and
 * before op last.  A fresh temporary that lives over such a definition
 * cannot take the slot: SWAP's renames give parameters homes out of stack
 * order. */
static int
canon_defined(const _PyRegCfg *cfg, const occupancy *o, int s, int i,
              int last)
{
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
        if (canon_defined(cfg, o, s, i, take_of(cfg, o, out[j]))) {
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
        return slot_error(op, "a temporary in two slots");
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
    int *slot = PyMem_Realloc(cfg->slot, (cfg->ncanon + f + 1) * sizeof(int));
    if (slot == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    cfg->slot = slot;
    int *take = PyMem_Realloc(o->take, (f + 1) * sizeof(int));
    if (take == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    o->take = take;
    cfg->slot[cfg->ncanon + f] = -1;
    o->take[f] = -1;
    *v = cfg->nvregs++;
    return SUCCESS;
}

/* The register that a staging move of op gives the value of v, or -1 */
static int
staged_from(const _PyRegCfg *cfg, const _PyRegOp *op, int v)
{
    const int *stage = &cfg->operands[op->stage];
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
        int *stage = &cfg->operands[op->stage];
        for (int q = 0; q < op->nstage; q++) {
            if (stage[2 * q] == v) {
                stage[2 * q] = x;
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
    int nl = cfg->nlocalsplus;
    if (v < _PyReg_FRESH0(cfg) && !take_here) {
        // An edge after the op would find the parameter gone
        return slot_error(op, "a parameter to stage that lives on");
    }
    RETURN_IF_ERROR(new_register(cfg, o, x));
    int index;
    RETURN_IF_ERROR(_PyRegCfg_AddOperands(cfg, 2 * (op->nstage + 1), &index));
    if (op->nstage) {
        memcpy(&cfg->operands[index], &cfg->operands[op->stage],
               2 * op->nstage * sizeof(int));
    }
    op->stage = index;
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
    cfg->operands[op->stage + 2 * (op->nstage - 1)] = v;
    cfg->operands[op->stage + 2 * (op->nstage - 1) + 1] = *x;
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
        return slot_error(op, "a local to stage");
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
evict(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op, int i, int lo, int hi)
{
    int nl = cfg->nlocalsplus;
    int move = _PyStack_IsMove(_PyRegCfg_FormatOf(op->opcode));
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
            return slot_error(op, "a parameter where an output goes");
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
    int next = i + 1;
    while (next < o->region_end && cfg->ops[next].opcode == _PyReg_DEAD) {
        next++;
    }
    if (next == o->region_end) {
        return slot_error(op, "a parameter where an output goes");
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
        if (q->nstage) {
            memcpy(&cfg->operands[index], &cfg->operands[q->stage],
                   2 * q->nstage * sizeof(int));
        }
        cfg->operands[index + 2 * q->nstage] = y;
        cfg->operands[index + 2 * q->nstage + 1] = c;
        q->stage = index;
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
place_evicted(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op, int i, int lo,
              int hi)
{
    int nl = cfg->nlocalsplus;
    int move = _PyStack_IsMove(_PyRegCfg_FormatOf(op->opcode));
    for (int q = 0; q < op->nstage; q++) {
        int x = cfg->operands[op->stage + 2 * q + 1];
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
                || canon_defined(cfg, o, s, i, take_of(cfg, o, x));
            const int *in = _PyReg_IN(cfg, op);
            for (int k = 0; k < op->nread && !clash; k++) {
                clash = in[k] >= nl && _PyRegCfg_Slot(cfg, in[k]) == s;
            }
            for (int p = 0; p < op->nstage && !clash; p++) {
                int y = cfg->operands[op->stage + 2 * p + 1];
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
window_vacant(_PyRegCfg *cfg, occupancy *o, const _PyRegOp *op, int i,
              int s, int n)
{
    int nl = cfg->nlocalsplus;
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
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
        if (j < op->nout && out[j] >= _PyReg_FRESH0(cfg) &&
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
window_base(_PyRegCfg *cfg, occupancy *o, _PyRegOp *op, int i, int *base)
{
    int nl = cfg->nlocalsplus;
    const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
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
    if (ok && required < 0 && window_vacant(cfg, o, op, i, b, n)) {
        *base = b;
        return SUCCESS;
    }
    if (required >= 0) {
        b = required;
        RETURN_IF_ERROR(evict(cfg, o, op, i, b, b + n));
        if (ok) {
            *base = b;
            return SUCCESS;
        }
    }
    else {
        b = nl + o->top;
        while (!window_vacant(cfg, o, op, i, b, n)) {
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
    int nl = cfg->nlocalsplus;
    int v = _PyReg_OUT(cfg, op)[through];
    int take = take_of(cfg, o, v);
    if (v < _PyReg_FRESH0(cfg) || take <= i || take >= o->region_end ||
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
static int
any_temp_output(const _PyRegCfg *cfg, const _PyRegOp *op, int first)
{
    const int *out = _PyReg_OUT(cfg, op);
    for (int j = first; j < op->nout; j++) {
        if (out[j] >= cfg->nlocalsplus) {
            return 1;
        }
        if (!_PyStack_IsDstSpan(_PyRegCfg_FormatOf(op->opcode))) {
            return 0;
        }
    }
    return 0;
}

static int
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
    int stored = window ? fmt->dst : _PyRegOp_Through(op, fmt);
    // The staging moves of an earlier compaction take their sources
    for (int q = 0; q < op->nstage; q++) {
        int v = cfg->operands[op->stage + 2 * q];
        if (v >= nl && _PyRegCfg_Slot(cfg, v) >= nl) {
            occ_free(o, _PyRegCfg_Slot(cfg, v) - nl, v);
        }
    }
    // Inputs that the op takes free their slots: the popped ones, and
    // those a raise leaves for the unwinder, but not its recipe's.  A
    // value that is no longer read but not yet taken still holds its slot,
    // as in a loop that never exits.  A move takes its sources.
    for (int k = op->nread - op->npop; k < nin - op->nrecipe; k++) {
        int v = in[k];
        if (v < nl || _PyRegCfg_Slot(cfg, v) < nl) {
            continue;
        }
        int passed = 0;
        for (int j = 0; j < op->nout; j++) {
            passed |= out[j] == v;
        }
        if (!passed) {
            occ_free(o, _PyRegCfg_Slot(cfg, v) - nl, v);
        }
    }
    if (!(op->flags & _PyReg_MOVES) && outputs_blocked(cfg, o, op)) {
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
                return slot_error(op, "a local in a window");
            }
            RETURN_IF_ERROR(window_base(cfg, o, op, i, &base));
            in = _PyReg_IN(cfg, op);
            out = _PyReg_OUT(cfg, op);
        }
        else if (op->nout > 0 && _PyReg_IS_CANON(cfg, out[0])) {
            // Its output is a parameter, whose home is fixed
            base = _PyRegCfg_Slot(cfg, out[0]);
            RETURN_IF_ERROR(evict(cfg, o, op, i, base, base + op->nout));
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
        for (int j = 0; j < op->nout; j++) {
            // A result that a store elimination sent to a local passes
            // through the window
            if (out[j] >= nl) {
                RETURN_IF_ERROR(assign(cfg, o, out[j], base + j, op));
            }
        }
    }
    else {
        int through = _PyRegOp_Through(op, fmt);
        if (through < op->nout && any_temp_output(cfg, op, through)) {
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
                RETURN_IF_ERROR(evict(cfg, o, op, i, dst + through,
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
        RETURN_IF_ERROR(place_evicted(cfg, o, op, i, lo, hi));
    }
    for (int j = 0; j < op->nout; j++) {
        int v = out[j];
        if (v < nl) {
            continue;
        }
        int s = _PyRegCfg_Slot(cfg, v);
        if (s < 0) {
            return slot_error(op, "an output without a slot");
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
    const _PyRegOp *reader = &cfg->ops[load->reader];
    // A call reads its operands from words: no result has to clear them
    if (_PyIR_CALL_SHAPED(
            _PyRegCfg_FormatOf(reader->opcode)->operands)) {
        return SUCCESS;
    }
    const int *in = _PyReg_IN(cfg, reader);
    int above = 0;
    for (int k = load->reader_k + 1; k < reader->nread; k++) {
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
        if (load->reader == reader) {
            int v = _PyReg_OUT(cfg, load)[0];
            occ_free(o, _PyRegCfg_Slot(cfg, v) - cfg->nlocalsplus, v);
        }
        else {
            o->reserved[n++] = load;
        }
    }
    o->nreserved = n;
}

int
_PyRegCfg_Compact(_PyRegCfg *cfg)
{
    int nl = cfg->nlocalsplus;
    int nregs = cfg->ncanon + (cfg->nvregs - _PyReg_FRESH0(cfg));
    PyMem_Free(cfg->slot);
    cfg->slot = PyMem_Malloc(Py_MAX(nregs, 1) * sizeof(int));
    // The slots are numbered from nl, and the allocator rarely gets far
    // above the stack: occupancy grows when a slot needs room
    int cap = Py_MIN(cfg->ncanon + 8, IR_MAX_SLOTS);
    int *occ = PyMem_Malloc(cap * sizeof(int));
    if (cfg->slot == NULL || occ == NULL) {
        PyMem_Free(occ);
        PyErr_NoMemory();
        return ERROR;
    }
    for (int i = 0; i < nregs; i++) {
        cfg->slot[i] = i < cfg->ncanon ? nl + i : -1;
    }
    cfg->ntemps = 0;
    _PyRegOp **reserved = PyMem_Malloc(Py_MAX(cfg->nops, 1) * sizeof(_PyRegOp *));
    if (reserved == NULL) {
        PyMem_Free(occ);
        PyErr_NoMemory();
        return ERROR;
    }
    int nfresh = cfg->nvregs - _PyReg_FRESH0(cfg);
    int *take = PyMem_Malloc(Py_MAX(nfresh, 1) * sizeof(int));
    int *canon_head = PyMem_Malloc(Py_MAX(cfg->ncanon, 1) * sizeof(int));
    int *canon_op = PyMem_Malloc(Py_MAX(cfg->noperands, 1) * sizeof(int));
    int *canon_next = PyMem_Malloc(Py_MAX(cfg->noperands, 1) * sizeof(int));
    if (take == NULL || canon_head == NULL || canon_op == NULL
        || canon_next == NULL)
    {
        PyMem_Free(take);
        PyMem_Free(canon_head);
        PyMem_Free(canon_op);
        PyMem_Free(canon_next);
        PyMem_Free(reserved);
        PyMem_Free(occ);
        PyErr_NoMemory();
        return ERROR;
    }
    for (int f = 0; f < nfresh; f++) {
        take[f] = -1;
    }
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        const int *in = _PyReg_IN(cfg, op);
        for (int k = 0; k < op->nread + op->nimplicit; k++) {
            if (in[k] >= _PyReg_FRESH0(cfg)) {
                take[in[k] - _PyReg_FRESH0(cfg)] = i;
            }
        }
        for (int q = 0; q < op->nstage; q++) {
            int v = cfg->operands[op->stage + 2 * q];
            if (v >= _PyReg_FRESH0(cfg)) {
                take[v - _PyReg_FRESH0(cfg)] = i;
            }
        }
    }
    occupancy o = {.occ = occ, .cap = cap, .top = 0, .reserved = reserved,
                   .take = take, .canon_head = canon_head,
                   .canon_op = canon_op, .canon_next = canon_next};
    int err = SUCCESS;
    for (int b = 0; b < cfg->nblocks && err == SUCCESS; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        o.lenient = !blk->reachable;
        if (!blk->continued) {
            // The parameters that the region defines, in op order
            int last = b;
            while (last + 1 < cfg->nblocks && cfg->blocks[last + 1].continued) {
                last++;
            }
            o.region_end = cfg->blocks[last].end;
            for (int k = 0; k < cfg->ncanon; k++) {
                canon_head[k] = -1;
            }
            int nentries = 0;
            for (int i = cfg->blocks[last].end - 1; i >= blk->start; i--) {
                _PyRegOp *op = &cfg->ops[i];
                if (op->opcode == _PyReg_DEAD) {
                    continue;
                }
                const int *in = _PyReg_IN(cfg, op);
                const int *out = _PyReg_OUT(cfg, op);
                for (int j = 0; j < op->nout; j++) {
                    int v = out[j];
                    if (!_PyReg_IS_CANON(cfg, v) || v - nl >= cfg->ncanon) {
                        continue;
                    }
                    int passed = 0;
                    for (int k = 0; k < op->nread + op->nimplicit; k++) {
                        passed |= in[k] == v;
                    }
                    int h = canon_head[v - nl];
                    if (!passed && (h < 0 || canon_op[h] != i)) {
                        canon_op[nentries] = i;
                        canon_next[nentries] = h;
                        canon_head[v - nl] = nentries++;
                    }
                }
                // A deferred output's staging move defines its parameter
                for (int q = 0; q < op->nstage; q++) {
                    int v = cfg->operands[op->stage + 2 * q + 1];
                    if (!_PyReg_IS_CANON(cfg, v) || v - nl >= cfg->ncanon) {
                        continue;
                    }
                    int h = canon_head[v - nl];
                    if (h < 0 || canon_op[h] != i) {
                        canon_op[nentries] = i;
                        canon_next[nentries] = h;
                        canon_head[v - nl] = nentries++;
                    }
                }
            }
            for (int s = 0; s < o.cap; s++) {
                o.occ[s] = -1;
            }
            // The stack at a region's entry is canonical, and every value
            // on it holds its slot until an op takes it
            o.top = 0;
            o.nreserved = 0;
            for (int k = 0; k < blk->startdepth; k++) {
                err = occ_reserve(&o, k);
                if (err != SUCCESS) {
                    break;
                }
                o.occ[k] = _PyReg_CANON(cfg, k);
                o.top = k + 1;
            }
        }
        for (int i = blk->start; err == SUCCESS && i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode != _PyReg_DEAD) {
                release_folded(cfg, &o, i);
                err = compact_op(cfg, &o, op, i);
            }
            else if (op->flags & _PyReg_LOAD_FOLDED) {
                err = reserve_folded(cfg, &o, op);
            }
        }
    }
    PyMem_Free(reserved);
    PyMem_Free(o.occ);
    PyMem_Free(o.take);
    PyMem_Free(canon_head);
    PyMem_Free(canon_op);
    PyMem_Free(canon_next);
    RETURN_IF_ERROR(err);
    // The frame holds the values at every region's entry, where the
    // unwinder puts an exception, and every slot that a word names
    for (int b = 0; b < cfg->nblocks; b++) {
        cfg->ntemps = Py_MAX(cfg->ntemps, cfg->blocks[b].startdepth);
    }
    for (int i = 0; i < cfg->nops; i++) {
        _PyRegOp *op = &cfg->ops[i];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
        _PyRegSlots slots;
        _PyRegCfg_OpSlots(cfg, op, &slots);
        int high = -1;
        int ndst = 0;
        for (int r = 0; r < 4; r++) {
            int role = fmt->roles[r];
            if (role == _PyIR_ROLE_DST && fmt->dst != _PyStack_NO_DST
                && !(op->flags & _PyReg_DISCARD)) {
                high = Py_MAX(high, slots.out[ndst++]);
            }
            else if (role == _PyIR_ROLE_GROUP) {
                // A window's handler reads and writes from its base up
                int n = Py_MAX(op->nread, op->nout);
                high = Py_MAX(high, slots.base + Py_MAX(n, 1) - 1);
            }
            else if (role >= _PyIR_ROLE_SRC) {
                high = Py_MAX(high, slots.in[role - _PyIR_ROLE_SRC]);
            }
        }
        cfg->ntemps = Py_MAX(cfg->ntemps, high + 1 - nl);
    }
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
    const int *stage = &cfg->operands[op->stage];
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
                return slot_error(op, "a move of what a staging move gives");
            }
        }
        int a = _PyRegCfg_Slot(cfg, v), b = _PyRegCfg_Slot(cfg, x);
        if (a < cfg->nlocalsplus || b < cfg->nlocalsplus) {
            return slot_error(op, "a move from or to a local");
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
            cfg, _PyReg_CANON(cfg, cfg->operands[op->recipe + q]));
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
            int blocked = 0;
            for (int p = 0; p < n && !blocked; p++) {
                blocked = !ran[p] && p != q && src0[p] == dst0[q];
            }
            if (ran[q] || blocked) {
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
    int *buf = PyMem_Malloc(8 * (size_t)n * sizeof(int));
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
    PyMem_Free(buf);
    return at;
}

/* A resolved move word at the place of op: the slots are operands[at...],
 * counts first */
static void
init_move_word(_PyRegOp *move, const _PyRegOp *op, int opcode, int elems,
               int npairs, int recipe_at)
{
    *move = *op;
    move->opcode = opcode;
    move->oparg = 0;
    move->in = elems;
    move->nread = move->npop = move->nimplicit = move->nout = 0;
    move->nstage = 0;
    move->dst = move->target = -1;
    move->reader = -1;
    move->completion = move->kwnames = 0;
    move->flags = _PyReg_SLOT_RECIPE | _PyReg_MOVE_SLOTS;
    move->nrecipe = npairs;
    move->recipe = recipe_at;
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
    _PyRegOp *ops = PyMem_Calloc(cfg->nops + extra, sizeof(_PyRegOp));
    int *first = PyMem_Malloc((cfg->nops + 1) * sizeof(int));
    int *index = PyMem_Malloc((cfg->nops + 1) * sizeof(int));
    int *buf = PyMem_Malloc(12 * max * sizeof(int));
    if (ops == NULL || first == NULL || index == NULL || buf == NULL) {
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
        first[i] = nops;
        int moves = (op->flags & _PyReg_MOVES) != 0;
        if (op->opcode == _PyReg_DEAD || (!moves && op->nstage == 0)) {
            index[i] = nops;
            ops[nops++] = *op;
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
                init_move_word(&ops[nops++], op, ROP_OP_Rotate_Cycle, elems,
                               first_word ? npairs : 0, first_word ? at : 0);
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
                init_move_word(&ops[nops++], op, ROP_SELECT_Move_transfer,
                               elems, first_word ? npairs : 0,
                               first_word ? at : 0);
            }
        }
        index[i] = nops;
        if (moves) {
            // Its words are the moves: it stays, without a word
            ops[nops] = *op;
            ops[nops].opcode = _PyReg_DEAD;
            ops[nops].flags = 0;
            nops++;
        }
        else {
            ops[nops] = *op;
            ops[nops].nstage = 0;
            nops++;
        }
    }
    first[cfg->nops] = index[cfg->nops] = nops;
    for (int i = 0; i < nops; i++) {
        _PyRegOp *op = &ops[i];
        if (op->flags & _PyReg_LOAD_FOLDED) {
            op->reader = index[op->reader];
        }
        if (op->completion > 0) {
            op->completion = index[op->completion - 1] + 1;
        }
    }
    for (int b = 0; b < cfg->nblocks; b++) {
        cfg->blocks[b].start = first[cfg->blocks[b].start];
        cfg->blocks[b].end = first[cfg->blocks[b].end];
    }
    PyMem_Free(cfg->ops);
    cfg->ops = ops;
    ops = NULL;
    cfg->nops = cfg->aops = nops;
    err = SUCCESS;
done:
    PyMem_Free(ops);
    PyMem_Free(first);
    PyMem_Free(index);
    PyMem_Free(buf);
    return err;
}
