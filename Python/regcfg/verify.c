/*
 * Backward liveness dataflow and structural, ownership, and physical-slot
 * verification for Python/regcfg/regcfg.c, covering post-pass and
 * post-compaction _PyRegCfg invariants.
 *
 * Verifies that exception edges keep live temporaries canonical, folded loads
 * never cross writes or Python-running ops, and compacted slots keep call
 * windows and handler bases isolated. Slot assignment lives in compact.c.
 */

#include "Python.h"

#include "pycore_ir.h"                // IR_MAX_SLOTS
#include "pycore_regcfg.h"
#include "pycore_rop_metadata.h"

#include "internal.h"

/* Liveness: backward dataflow over the blocks, with the exception edges,
 * to a fixpoint.  A temporary is live from its definition to the op that
 * reads it last; a raise reads every value it leaves on the stack, which
 * the unwinder releases or hands to a handler.  Bit sets cover the
 * temporaries, canonical ones first. */

static inline int
temp_bit(const _PyRegCfg *cfg, int v)
{
    assert(v >= cfg->nlocalsplus);
    if (v < _PyReg_FRESH0(cfg)) {
        return v - cfg->nlocalsplus;
    }
    return _PyReg_INDEX(cfg, v);
}

#define BIT_GET(S, I)   (((S)[(I) >> 6] >> ((I) & 63)) & 1)
#define BIT_SET(S, I)   ((S)[(I) >> 6] |= (uint64_t)1 << ((I) & 63))
#define BIT_CLEAR(S, I) ((S)[(I) >> 6] &= ~((uint64_t)1 << ((I) & 63)))

void
_PyRegCfg_FreeLiveness(_PyRegLiveness *lv)
{
    PyMem_Free(lv->last);
    if (lv->live_in != NULL) {
        PyMem_Free(lv->live_in[0]);
    }
    PyMem_Free(lv->live_in);
    PyMem_Free(lv->live_out);
    memset(lv, 0, sizeof(*lv));
}

/* The staging moves before op (_PyRegCfg_Compact()) define the registers
 * that they give values to and read their sources */
static void
transfer_stage(_PyRegCfg *cfg, _PyRegOp *op, uint64_t *live)
{
    if (op->nstage == 0) {
        return;
    }
    const int *stage = &cfg->operands[_PyRegCfg_OpCold(cfg, op)->stage];
    for (int q = 0; q < op->nstage; q++) {
        BIT_CLEAR(live, temp_bit(cfg, stage[2 * q + 1]));
    }
    for (int q = 0; q < op->nstage; q++) {
        if (stage[2 * q] >= cfg->nlocalsplus) {
            BIT_SET(live, temp_bit(cfg, stage[2 * q]));
        }
    }
}

/* The live set before op, given live, the set after it, in place.  When
 * last is not NULL, record which operands the op reads last or writes
 * dead.  With stage_apart, the set is the one after op's staging moves. */
static void
transfer_op(_PyRegCfg *cfg, _PyRegLiveness *lv, _PyRegOp *op, uint64_t *live,
            uint8_t *last, int stage_apart)
{
    if (op->opcode == _PyReg_DEAD) {
        return;
    }
    int nl = cfg->nlocalsplus;
    int *in = _PyReg_IN(cfg, op);
    int *out = _PyReg_OUT(cfg, op);
    for (int j = 0; j < op->nout; j++) {
        if (out[j] >= nl) {
            int bit = temp_bit(cfg, out[j]);
            if (last != NULL) {
                last[op->out + j] = !BIT_GET(live, bit);
            }
        }
    }
    int nin = op->nread + op->nimplicit;
    if (last != NULL) {
        for (int k = 0; k < nin; k++) {
            if (in[k] >= nl) {
                last[op->in + k] = !BIT_GET(live, temp_bit(cfg, in[k]));
            }
        }
    }
    for (int j = 0; j < op->nout; j++) {
        if (out[j] >= nl) {
            BIT_CLEAR(live, temp_bit(cfg, out[j]));
        }
    }
    for (int k = 0; k < nin; k++) {
        if (in[k] >= nl) {
            BIT_SET(live, temp_bit(cfg, in[k]));
        }
    }
    // The handler finds the values below its depth where they are, so
    // they are live while the op runs.  Those of its recipe are the op's
    // implicit inputs.
    if (op->except >= 0) {
        int hd = _PyRegCfg_HandlerBase(cfg, op->except);
        uint64_t *h = lv->live_in[op->except];
        for (int k = 0; k < hd; k++) {
            if (BIT_GET(h, k) && !_PyRegOp_RecipeDst(cfg, op, k)) {
                BIT_SET(live, k);
            }
        }
    }
    if (!stage_apart) {
        transfer_stage(cfg, op, live);
    }
}

static void
transfer(_PyRegCfg *cfg, _PyRegLiveness *lv, _PyRegOp *op, uint64_t *live,
         uint8_t *last)
{
    transfer_op(cfg, lv, op, live, last, 0);
}

int
_PyRegCfg_Liveness(_PyRegCfg *cfg, _PyRegLiveness *lv)
{
    memset(lv, 0, sizeof(*lv));
    int n = cfg->nblocks;
    int nbits = cfg->ncanon + (cfg->nvregs - _PyReg_FRESH0(cfg));
    int nwords = (nbits + 63) / 64;
    lv->nwords = nwords;
    lv->last = PyMem_Calloc(Py_MAX(cfg->noperands, 1), 1);
    lv->live_in = PyMem_Calloc(Py_MAX(n, 1), sizeof(uint64_t *));
    lv->live_out = PyMem_Calloc(Py_MAX(n, 1), sizeof(uint64_t *));
    uint64_t *sets = PyMem_Calloc((size_t)(2 * n + 1) * nwords, sizeof(uint64_t));
    if (lv->last == NULL || lv->live_in == NULL || lv->live_out == NULL
        || sets == NULL)
    {
        PyMem_Free(sets);
        _PyRegCfg_FreeLiveness(lv);
        PyErr_NoMemory();
        return ERROR;
    }
    for (int b = 0; b < n; b++) {
        lv->live_in[b] = sets + (size_t)(2 * b) * nwords;
        lv->live_out[b] = sets + (size_t)(2 * b + 1) * nwords;
    }
    if (n == 0) {
        lv->live_in[0] = sets;
        return SUCCESS;
    }
    uint64_t *work = sets + (size_t)(2 * n) * nwords;
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int b = n - 1; b >= 0; b--) {
            _PyRegBlock *blk = &cfg->blocks[b];
            uint64_t *lout = lv->live_out[b];
            memset(work, 0, nwords * sizeof(uint64_t));
            if (blk->falls_through) {
                uint64_t *s = lv->live_in[b + 1];
                for (int w = 0; w < nwords; w++) {
                    work[w] |= s[w];
                }
            }
            for (int i = blk->start; i < blk->end; i++) {
                _PyRegOp *op = &cfg->ops[i];
                if (op->opcode != _PyReg_DEAD && _PyRegCfg_OpJumps(op)) {
                    uint64_t *s = lv->live_in[op->target];
                    for (int w = 0; w < nwords; w++) {
                        work[w] |= s[w];
                    }
                }
            }
            memcpy(lout, work, nwords * sizeof(uint64_t));
            for (int i = blk->end - 1; i >= blk->start; i--) {
                transfer(cfg, lv, &cfg->ops[i], work, NULL);
            }
            uint64_t *lin = lv->live_in[b];
            if (memcmp(lin, work, nwords * sizeof(uint64_t)) != 0) {
                memcpy(lin, work, nwords * sizeof(uint64_t));
                changed = 1;
            }
        }
    }
    // The last reads, from the fixpoint
    for (int b = 0; b < n; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        memcpy(work, lv->live_out[b], nwords * sizeof(uint64_t));
        for (int i = blk->end - 1; i >= blk->start; i--) {
            transfer(cfg, lv, &cfg->ops[i], work, lv->last);
        }
    }
    return SUCCESS;
}


/* How many times o reads register v */
static int
reads_of(const _PyRegCfg *cfg, const _PyRegOp *o, int v)
{
    const int *in = _PyReg_IN(cfg, o);
    int n = 0;
    for (int k = 0; k < o->nread + o->nimplicit; k++) {
        n += in[k] == v;
    }
    return n;
}

/* The verifier.  Before compaction it checks the registers: every input
 * is defined on every path, windows hold temporaries, and only canonical
 * temporaries cross region boundaries.  It checks folded loads against the
 * instruction contract at every stage.  After compaction it checks the
 * slots: windows are consecutive, and an exception edge finds or
 * releases every live temporary. */

static int
verify_error(const _PyRegCfg *cfg, const char *after, const _PyRegOp *op, const char *what)
{
    PyErr_Format(PyExc_SystemError, "register CFG after %s: %s at line %d "
                 "(opcode %d)", after, what,
                 op ? _PyRegCfg_OpCold(cfg, op)->loc.lineno : -1,
                 op ? op->opcode : -1);
    return ERROR;
}

/* A folded load's reader reads the local when it runs, not when the load
 * would have, so no live op in between may write the local or run Python
 * code, which may rebind it through frame.f_locals (G1).  "May run Python"
 * depends on the operands (_PyStack_MayRunPython()): a word whose dst names a
 * local releases the local's old value, and that may run __del__.  Copy
 * propagation keeps this rule only because store elimination, which gives
 * words such a dst, runs after it; the check makes the order a checked
 * rule.  A reader that a later pass removed or rewrote reads nothing. */
static int
check_folded_load(_PyRegCfg *cfg, const char *after, int i)
{
    const _PyRegOp *load = &cfg->ops[i];
    const _PyRegOpCold *lcold = &cfg->op_cold[i];
    int x = load->oparg;
    if (x >= cfg->const_first && x < cfg->const_first + cfg->nconst) {
        // A constant slot is written by nobody (checked in _PyRegCfg_Verify())
        return SUCCESS;
    }
    if (lcold->reader <= i || lcold->reader >= cfg->nops) {
        return verify_error(cfg, after, load, "a folded load without a reader "
                            "after it");
    }
    const _PyRegOp *reader = &cfg->ops[lcold->reader];
    if (reader->opcode == _PyReg_DEAD || lcold->reader_k >= reader->nread
        || _PyReg_IN(cfg, reader)[lcold->reader_k] != x)
    {
        return SUCCESS;
    }
    for (int j = i + 1; j < lcold->reader; j++) {
        const _PyRegOp *op = &cfg->ops[j];
        if (op->opcode == _PyReg_DEAD) {
            continue;
        }
        const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
        int role = _PyStack_OpargRole(fmt);
        if (_PyRegOp_WritesLocal(cfg, op, x) || (op->oparg == x && (role == _PyIR_ROLE_LOCAL_OUT
                                                || role == _PyIR_ROLE_LOCAL_CLEAR
                                                || role == _PyIR_ROLE_LOCAL_MOVE)))
        {
            return verify_error(cfg, after, op, "a write to the local of a folded "
                                "load before its reader");
        }
        if (_PyStack_MayRunPython(fmt, op->dst >= 0)) {
            return verify_error(cfg, after, op, "code that may rebind the local "
                                "of a folded load before its reader");
        }
    }
    return SUCCESS;
}

/* Whether register v is a temporary: not a local, cell, free variable or
 * constant slot */
static int
is_temporary(const _PyRegCfg *cfg, int v)
{
    return v >= cfg->nlocalsplus
        && !(v >= cfg->const_first && v < cfg->const_first + cfg->nconst);
}

/* Whether a temporary occurs twice in vs[0 .. n - 1] */
static int
has_duplicate(const _PyRegCfg *cfg, const int *vs, int n)
{
    for (int a = 0; a < n; a++) {
        for (int b = a + 1; b < n; b++) {
            if (vs[a] == vs[b] && is_temporary(cfg, vs[a])) {
                return 1;
            }
        }
    }
    return 0;
}

/* Ownership: each value has one owner (RV change 9).  An op takes no value
 * twice; a parallel move, a recipe and a Retire.Close name each value once;
 * and within a region nothing names a temporary after an op took it,
 * unless an op has defined it again.  A wrong alias breaks one of these:
 * a value released twice, or a home read after it was emptied.  Ops that
 * resolution made name slots, not registers, and are not checked. */
static int
verify_owners(_PyRegCfg *cfg, const char *after)
{
    int nl = cfg->nlocalsplus;
    int *taken = PyMem_Malloc(Py_MAX(cfg->nvregs - nl, 1) * sizeof(int));
    if (taken == NULL) {
        PyErr_NoMemory();
        return ERROR;
    }
    // taken[v - nl]: the region (block index + 1) in which v was taken
    memset(taken, 0, Py_MAX(cfg->nvregs - nl, 1) * sizeof(int));
    int err = SUCCESS, region = 0;
    for (int b = 0; b < cfg->nblocks && err == SUCCESS; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        if (!blk->continued) {
            region = b + 1;
        }
        assert(blk->reachable);
        for (int i = blk->start; err == SUCCESS && i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == _PyReg_DEAD
                || (op->flags & (_PyReg_MOVE_SLOTS | _PyReg_SLOT_RECIPE)))
            {
                continue;
            }
            const int *in = _PyReg_IN(cfg, op);
            const int *out = _PyReg_OUT(cfg, op);
            const int *stage = op->nstage > 0
                ? &cfg->operands[cfg->op_cold[i].stage] : NULL;
            int nin = op->nread + op->nimplicit;
            for (int k = 0; k < nin && err == SUCCESS; k++) {
                if (is_temporary(cfg, in[k]) && taken[in[k] - nl] == region) {
                    err = verify_error(cfg, after, op, "a value named after the "
                                       "op that took it");
                }
            }
            for (int q = 0; q < op->nstage && err == SUCCESS; q++) {
                int v = stage[2 * q];
                if (is_temporary(cfg, v) && taken[v - nl] == region) {
                    err = verify_error(cfg, after, op, "a value named after the "
                                       "op that took it");
                }
            }
            if (err != SUCCESS) {
                break;
            }
            // The values the op takes: the popped inputs it does not pass
            // through, or a parallel move's sources
            int first = op->nread - op->npop, ntake = op->npop;
            if (op->flags & _PyReg_MOVES) {
                first = 0;
                ntake = op->nout;
            }
            if (has_duplicate(cfg, &in[first], ntake)) {
                err = verify_error(cfg, after, op, "a value that the op takes "
                                   "twice");
            }
            else if (has_duplicate(cfg, &in[nin - op->nrecipe], op->nrecipe)) {
                err = verify_error(cfg, after, op, "a value that a recipe moves "
                                   "twice");
            }
            if (err != SUCCESS) {
                break;
            }
            for (int k = first; k < first + ntake; k++) {
                int v = in[k];
                int through = 0;
                for (int j = 0; j < op->nout; j++) {
                    through |= out[j] == v;
                }
                if (is_temporary(cfg, v) && !through) {
                    taken[v - nl] = region;
                }
            }
            for (int q = 0; q < op->nstage; q++) {
                int v = stage[2 * q];
                if (v >= nl) {
                    taken[v - nl] = region;
                }
            }
            for (int q = 0; q < op->nstage; q++) {
                int v = stage[2 * q + 1];
                if (v >= nl) {
                    taken[v - nl] = 0;
                }
            }
            for (int j = 0; j < op->nout; j++) {
                if (out[j] >= nl) {
                    taken[out[j] - nl] = 0;
                }
            }
        }
    }
    PyMem_Free(taken);
    return err;
}

/* Verify that every live temporary lies inside the frame, occupies a distinct
 * slot, and keeps held canonical temporaries strictly slot-ordered by stack
 * position (slot(CANON(k)) == nl + k) so frame_setlineno's descending-slot
 * LIFO teardown unwinds nested iterators and context managers innermost-first. */
static int
verify_slots(_PyRegCfg *cfg, _PyRegLiveness *lv, const uint64_t *live,
             const char *after, _PyRegOp *op)
{
    int nl = cfg->nlocalsplus;
    uint64_t seen[IR_MAX_SLOTS / 64 + 1] = {0};
    int prev_canon_slot = -1;
    for (int wi = 0; wi < lv->nwords; wi++) {
        uint64_t word = live[wi];
        while (word != 0) {
            int bit = wi * 64 + __builtin_ctzll(word);
            word &= word - 1;
            int v = bit < cfg->ncanon ? nl + bit
                    : _PyReg_FRESH0(cfg) + bit - cfg->ncanon;
            int s = _PyRegCfg_Slot(cfg, v) - nl;
            if (s < 0 || s >= cfg->ntemps) {
                return verify_error(cfg, after, op, "a live temporary outside the "
                                    "frame");
            }
            if (bit < cfg->ncanon) {
                assert(s == bit && s > prev_canon_slot);
                if (s != bit || s <= prev_canon_slot) {
                    return verify_error(cfg, after, op,
                                        "held temporary out of stack-position "
                                        "slot order");
                }
                prev_canon_slot = s;
            }
            if ((seen[s >> 6] >> (s & 63)) & 1) {
                return verify_error(cfg, after, op, "two live temporaries in one "
                                    "slot");
            }
            seen[s >> 6] |= (uint64_t)1 << (s & 63);
        }
    }
    return SUCCESS;
}

/* Verify that an exception edge finds or releases every live temporary. */
static int
verify_except_slots(_PyRegCfg *cfg, _PyRegLiveness *lv, const uint64_t *work,
                    const char *after, _PyRegOp *op)
{
    int nl = cfg->nlocalsplus;
    int *out = _PyReg_OUT(cfg, op);
    int hd = _PyRegCfg_HandlerBase(cfg, op->except);
    int first = nl + hd;
    for (int wi = 0; wi < lv->nwords; wi++) {
        uint64_t word = work[wi];
        while (word != 0) {
            int bit = wi * 64 + __builtin_ctzll(word);
            word &= word - 1;
            int v = bit < cfg->ncanon ? nl + bit
                    : _PyReg_FRESH0(cfg) + bit - cfg->ncanon;
            int s = _PyRegCfg_Slot(cfg, v);
            int is_out = 0;
            for (int j = 0; j < op->nout; j++) {
                is_out |= out[j] == v;
            }
            if (is_out) {
                continue;
            }
            // The recipe moves its values, and releases what its homes held
            if (_PyRegOp_RecipeSource(cfg, op, v) ||
                (s < first && _PyRegOp_RecipeDst(cfg, op, s - nl)))
            {
                continue;
            }
            if (bit < hd ? s != nl + bit : s < first) {
                return verify_error(cfg, after, op, "a temporary that "
                                    "the unwinder would not find "
                                    "or would release");
            }
        }
    }
    return SUCCESS;
}

int
_PyRegCfg_Verify(_PyRegCfg *cfg, const char *after, int physical)
{
    int nl = cfg->nlocalsplus;
    _PyRegLiveness lv;
    RETURN_IF_ERROR(_PyRegCfg_Liveness(cfg, &lv));
    int err = SUCCESS;
    uint64_t *work = PyMem_Malloc(Py_MAX(lv.nwords, 1) * sizeof(uint64_t));
    if (work == NULL) {
        PyErr_NoMemory();
        err = ERROR;
        goto done;
    }
    for (int b = 0; b < cfg->nblocks && err == SUCCESS; b++) {
        _PyRegBlock *blk = &cfg->blocks[b];
        uint64_t *lin = lv.live_in[b];
        assert(blk->reachable);
        // Defined on every path: nothing is live at the entry, and a
        // handler finds only what lies below its depth
        int limit = b == 0 ? 0 : blk->is_handler ? blk->startdepth
                  : cfg->ncanon;
        for (int wi = 0; wi < lv.nwords && err == SUCCESS; wi++) {
            uint64_t word = lin[wi];
            while (word != 0) {
                int bit = wi * 64 + __builtin_ctzll(word);
                word &= word - 1;
                if (bit >= limit && (b == 0 || blk->is_handler)) {
                    err = verify_error(cfg, after, NULL, "a temporary used before "
                                       "it is defined");
                    break;
                }
                if (!blk->continued && bit >= cfg->ncanon) {
                    err = verify_error(cfg, after, NULL, "a fresh temporary live "
                                       "into a block that is not continued");
                    break;
                }
            }
        }
        for (int i = blk->start; err == SUCCESS && i < blk->end; i++) {
            _PyRegOp *op = &cfg->ops[i];
            if (op->opcode == _PyReg_DEAD) {
                continue;
            }
            const _PyStackFormat *fmt = _PyRegCfg_FormatOf(op->opcode);
            int *in = _PyReg_IN(cfg, op);
            int *out = _PyReg_OUT(cfg, op);
            // A value that nothing reads is not an error: a loop without an
            // exit, as in a finally that never ends, keeps what is below it
            // until the frame is cleared or an exception unwinds it.
            if (op->flags & _PyReg_MOVES) {
                // A parallel move: its outputs are parameters in their homes
            }
            else if (fmt->flags & _PyStack_WINDOW) {
                int nwin = op->nread - fmt->ninputs;
                for (int k = 0; k < op->nread; k++) {
                    if (in[k] < nl) {
                        // Only a source that its field borrows may be a local
                        int f = k - nwin;
                        if (f < 0 || !(fmt->borrow_mask & (1 << f))) {
                            err = verify_error(cfg, after, op, "a local in a window");
                        }
                    }
                    else if (physical && k < nwin && _PyRegCfg_Slot(cfg, in[k])
                             != _PyRegCfg_Slot(cfg, in[0]) + k)
                    {
                        err = verify_error(cfg, after, op, "a window that is not "
                                           "consecutive");
                    }
                }
                for (int j = 0; physical && j < op->nout; j++) {
                    int base = op->nread > 0 ? _PyRegCfg_Slot(cfg, in[0])
                                             : op->base;
                    if (out[j] >= nl && _PyRegCfg_Slot(cfg, out[j]) != base + j) {
                        err = verify_error(cfg, after, op, "a window output out "
                                           "of place");
                    }
                }
            }
            else if (_PyIR_CALL_SHAPED(fmt->operands)) {
                for (int k = 0; k < op->nread; k++) {
                    if (in[k] < nl && !_PyRegOp_CallBorrows(op, k)) {
                        err = verify_error(cfg, after, op, "a local in an input "
                                           "that takes it");
                    }
                }
            }
            else {
                int first = op->nread - fmt->ninputs;
                for (int k = 0; k < op->nread; k++) {
                    if (in[k] >= nl) {
                        continue;
                    }
                    int f = k - first;
                    if (f < 0 || !(fmt->borrow_mask & (1 << f))) {
                        err = verify_error(cfg, after, op, "a local in a field "
                                           "that takes its input");
                    }
                }
            }
            if (op->dst >= 0
                && !(fmt->flags & _PyStack_STORE_DST)) {
                err = verify_error(cfg, after, op, "a local dst");
            }
            // A jump gives a temporary where it goes by leaving it in
            // place (a constant slot's readers name the slot itself)
            if (physical && (op->flags & _PyReg_JUMP_OUTPUT)
                && (op->nread != 1 || op->nout != 1
                    || (in[0] >= nl && _PyRegCfg_Slot(cfg, in[0])
                                       != _PyRegCfg_Slot(cfg, out[0]))))
            {
                err = verify_error(cfg, after, op, "a jump output that is not "
                                   "its input's slot");
            }
            if (cfg->nconst) {
                int role = _PyStack_OpargRole(fmt);
                int written = op->dst;
                if (role == _PyIR_ROLE_LOCAL_OUT
                    || role == _PyIR_ROLE_LOCAL_CLEAR
                    || role == _PyIR_ROLE_LOCAL_MOVE)
                {
                    written = op->oparg;
                }
                if (written >= cfg->const_first
                    && written < cfg->const_first + cfg->nconst)
                {
                    err = verify_error(cfg, after, op, "a write to a constant slot");
                }
            }
            if ((op->flags & _PyReg_ELIDED)
                && ((op->opcode != PUSH_NULL && !(op->flags & _PyReg_KWNAMES))
                    || op->dst >= 0 || op->nout != 1 || out[0] < nl)) {
                err = verify_error(cfg, after, op, "an elided op that is not a "
                                   "PUSH_NULL or the names of a call");
            }
            if (op->flags & _PyReg_DISCARD) {
                // A fresh register lives within its region
                int reads = 0, last = b;
                while (last + 1 < cfg->nblocks && cfg->blocks[last + 1].continued) {
                    last++;
                }
                for (int q = i + 1; q < cfg->blocks[last].end; q++) {
                    if (cfg->ops[q].opcode != _PyReg_DEAD) {
                        reads += reads_of(cfg, &cfg->ops[q], out[0]);
                    }
                }
                if (!(fmt->flags & _PyStack_DISCARDS) || op->dst >= 0
                    || op->nout != 1 || reads != 0)
                {
                    err = verify_error(cfg, after, op, "a discarded result that "
                                       "is read or cannot be discarded");
                }
            }
        }
    }
    for (int i = 0; i < cfg->nops && err == SUCCESS; i++) {
        const _PyRegOp *op = &cfg->ops[i];
        if (op->opcode == _PyReg_DEAD && (op->flags & _PyReg_LOAD_FOLDED)) {
            err = check_folded_load(cfg, after, i);
        }
    }
    if (err == SUCCESS) {
        err = verify_owners(cfg, after);
    }
    if (err == SUCCESS && physical) {
        // An exception edge finds or releases every live temporary, op by op
        for (int b = 0; b < cfg->nblocks && err == SUCCESS; b++) {
            _PyRegBlock *blk = &cfg->blocks[b];
            assert(blk->reachable);
            err = verify_slots(cfg, &lv, lv.live_in[b], after,
                               blk->start < blk->end ? &cfg->ops[blk->start] : NULL);
            if (err != SUCCESS) {
                break;
            }
            memcpy(work, lv.live_out[b], lv.nwords * sizeof(uint64_t));
            for (int i = blk->end - 1; i >= blk->start && err == SUCCESS; i--) {
                _PyRegOp *op = &cfg->ops[i];
                if (op->opcode == _PyReg_DEAD) {
                    continue;
                }
                // work is the set live after op: those live across it
                // are live after it and not written by it
                if (op->except >= 0) {
                    err = verify_except_slots(cfg, &lv, work, after, op);
                }
                // Compaction shares a slot only between temporaries that
                // are never live at once
                if (err == SUCCESS) {
                    err = verify_slots(cfg, &lv, work, after, op);
                }
                transfer_op(cfg, &lv, op, work, NULL, 1);
                if (err == SUCCESS && op->nstage
                    && !(op->flags & _PyReg_MOVES))
                {
                    // A staging move gives its value to a vacant slot
                    err = verify_slots(cfg, &lv, work, after, op);
                }
                transfer_stage(cfg, op, work);
            }
        }
    }
done:
    PyMem_Free(work);
    _PyRegCfg_FreeLiveness(&lv);
    if (err == SUCCESS) {
        err = _PyRegCfg_VerifyCallRoles(cfg);
    }
    return err;
}
