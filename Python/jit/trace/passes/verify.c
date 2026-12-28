/*
 * Trace-pass semantic verification (_PyJitIR_VerifyPasses), invoked as the
 * final mandatory step in passes/pass.c and after every pass in debug
 * builds.
 *
 * Validates ownership balance, borrow liveness, snapshot release counts,
 * witness ordering (_PyTraceDep), and elided-guard alias safety across
 * _PyJitIR in O(n log n) time using ROOTS, FACTS, and WRITES
 * (skip_home_keepers=1). Shared SSA structural verification lives in
 * Python/jit/ir/verify.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_ir.h"              // _PyIR_CallSlotOperands()
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <stdarg.h>
#include <string.h>

static int
fail(char *msg, size_t size, const char *format, ...)
{
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(msg, size, format, va);
    va_end(va);
    return -1;
}

/* ---- Trace-pass verification ---- */

typedef struct {
    const _PyJitIR *ir;
    uint32_t n;
    uint32_t loop;          // trace.Loop, or UINT32_MAX
    _PyTraceRoots roots;
    _PyJitFacts *facts;
    /* The writes, without those of Frame.slots that leave the homes a trace
     * reads by borrow: a home the trace reads by borrow is not one it
     * writes, and trace.Flush stores only those; Python that a call runs
     * writes a home only through f_locals, which parks the old value until
     * the frame's next poll (trace.PollGuard exits for it) and disturbs the
     * frame, which the guard after the call tests */
    _PyTraceWrites writes;
    uint8_t *live;          // an owner the trace holds
    uint8_t *counted;       // a live owner that is a counted word here
    uint8_t *guarded;       // bit 0: a guard proved it true; bit 1: false
    uint16_t *count;        // in a snapshot's check: how often it lists each owner
    /* The live counted owners, those among them that are owned loads of a
     * slot of a snapshot's frame (the counts that stay in their homes), and
     * the load that holds each home, by key; ambiguous: two live loads of
     * one home, so each snapshot enumerates its owners */
    uint32_t ncounted, nhomes;
    _PyJitFrameKeys fk;
    _PyJitRef *slot_owner;
    int ambiguous;
    /* By key, what the frame's slot holds as far as the walk knows (the
     * value a trace.Flush or a store put there, or an owned load of it);
     * by instruction, the position after the retirement that spent the
     * owner, or 0 */
    _PyJitRef *slot_value;
    uint32_t *spent_by;
    /* The owners that stop being counted words at each position (FACTS'
     * UncountedFrom), by position */
    uint32_t *uncount_at, *uncount;
    /* check_elided's summaries, by instruction: the first write after any
     * load its condition reads, for the loads before the loop and those in
     * it; summarized: 1 while its operands are summarized, 2 when done */
    uint32_t *dirty_pre, *dirty_post;
    uint8_t *summarized;
    /* elided_reads' walks: seen[v] == stamp once v is reached */
    uint32_t *seen;
    uint32_t stamp;
    _PyJitRef *work;
    uint32_t work_cap;
    char *msg;
    size_t size;
} pass_check;

static int
push_work(pass_check *pc, uint32_t *n, _PyJitRef v)
{
    if (*n == pc->work_cap) {
        uint32_t cap = pc->work_cap ? pc->work_cap * 2 : 64;
        _PyJitRef *more = _PyJitZone_Grow(pc->ir->zone, pc->work,
                                              (size_t)pc->work_cap * sizeof(_PyJitRef),
                                              (size_t)cap * sizeof(_PyJitRef));
        if (more == NULL) {
            return fail(pc->msg, pc->size, "out of memory");
        }
        pc->work = more;
        pc->work_cap = cap;
    }
    pc->work[(*n)++] = v;
    return 0;
}

/* The write that may reach access a after instruction from and before to,
 * or UINT32_MAX.  A value defined before the loop and used in it sees every
 * write of the loop's body, which runs again before the next use. */
static uint32_t
write_between(pass_check *pc, const _PyTraceAccess *a, uint32_t from, uint32_t to)
{
    return _PyTraceWrites_Between(&pc->writes, a, from, to, pc->loop, NULL);
}

/* The write that may reach heap load x (described by ma) after instruction
 * from and before to, or UINT32_MAX. */
static uint32_t
mem_write_between(pass_check *pc, const _PyJitMemAccess *ma, uint32_t x,
                  uint32_t from, uint32_t to, uint32_t loop)
{
    return _PyTraceWrites_MemBetween(&pc->writes, ma, x, from, to, loop, NULL);
}

static int
owner(const _PyJitIR *ir, _PyJitRef v)
{
    return ir->ins[v].rep == _PyJIT_REP_WORD && ir->ins[v].own == _PyJIT_OWN_OWNED;
}

/* A use of v at instruction k: an interior borrow must not have been
 * overwritten, and no owned keeper along its keeper chain may have been
 * closed by a frame retirement or own.ReleaseCallable before k. */
static int
check_borrow(pass_check *pc, _PyJitRef v, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    _PyJitRef orig = v;
    const _PyJitIns *orig_ins = &ir->ins[orig];
    int orig_borrowed = orig_ins->rep == _PyJIT_REP_WORD &&
                        orig_ins->own == _PyJIT_OWN_BORROWED;
    v = _PyTraceRoots_Source(&pc->roots, v);
    const _PyJitIns *ins = &ir->ins[v];
    _PyJitMemAccess ma;
    if (!_PyJitIR_MemAccess(ir, v, &ma) || ma.role != _PyJIT_MEM_LOAD) {
        return 0;
    }
    int load_borrowed = (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_BORROWED) ||
                        (orig_borrowed && ins->rep == _PyJIT_REP_PTR);
    if (!load_borrowed) {
        return 0;
    }
    uint32_t w = mem_write_between(pc, &ma, v, v, k, pc->loop);
    if (w != UINT32_MAX) {
        /* A borrowed load proven uncounted (None, bool, inline int/float,
         * immortal) before the overwriting write cannot become dangling. */
        uint32_t u = _PyJitFacts_UncountedFrom(pc->facts, orig);
        uint32_t uv = _PyJitFacts_UncountedFrom(pc->facts, v);
        if (uv < u) {
            u = uv;
        }
        if (u <= w &&
            (pc->loop == UINT32_MAX || v >= pc->loop || k < pc->loop || u <= pc->loop)) {
            return 0;
        }
        const char *name = ma.kind == _PyJIT_MEMKIND_FIELD
            ? _PyJit_Fields[ma.field].name : _PyJit_Ops[ins->op].name;
        return fail(pc->msg, pc->size,
                    "%%%u: the borrow %%%u of %s is used after %%%u writes it",
                    k, v, name, w);
    }
    _PyJitRef cur = ma.base;
    for (int depth = 0; depth < 16 && cur < pc->n; depth++) {
        const _PyJitIns *ci = &ir->ins[cur];
        if (ci->op == _PyJIT_OP_val_AsObject) {
            cur = _PyJitV_val_AsObject_in(ir, ci).v;
            continue;
        }
        if (ci->op == _PyJIT_OP_val_FromObject) {
            cur = _PyJitV_val_FromObject_in(ir, ci).o;
            continue;
        }
        if (ci->op == _PyJIT_OP_obj_AddressAt) {
            cur = _PyJitV_obj_AddressAt_in(ir, ci).obj;
            continue;
        }
        if (owner(ir, cur)) {
            if (pc->spent_by[cur]) {
                uint32_t closed_at = pc->spent_by[cur] - 1;
                uint32_t u = _PyJitFacts_UncountedFrom(pc->facts, orig);
                uint32_t uv = _PyJitFacts_UncountedFrom(pc->facts, v);
                if (uv < u) {
                    u = uv;
                }
                if (!(u <= closed_at &&
                      (pc->loop == UINT32_MAX || v >= pc->loop || k < pc->loop ||
                       u <= pc->loop))) {
                    return fail(pc->msg, pc->size,
                                "%%%u: the borrow %%%u outlives its keeper %%%u, "
                                "which %%%u closed",
                                k, orig, cur, closed_at);
                }
            }
            break;
        }
        _PyJitMemAccess cma;
        if (!_PyJitIR_MemAccess(ir, cur, &cma) || cma.role != _PyJIT_MEM_LOAD) {
            break;
        }
        cur = cma.base;
    }
    return 0;
}

/* The home whose count owner v is, by key, if v is an owned load of a
 * slot of a snapshot's frame (any frame of the stack), which stays in the
 * frame until the trace writes the home (the dirty homes,
 * jit_ir.h); else -1 */
static int64_t
home_slot(const pass_check *pc, _PyJitRef v)
{
    if (pc->ir->ins[v].op != _PyJIT_OP_frame_LoadSlot) {
        return -1;
    }
    return _PyJitFrameKeys_FieldKey(&pc->fk, pc->ir, v);
}

/* Whether owner v is the count of a home that snapshot s leaves alone */
static int
home_keeps(const pass_check *pc, const _PyJitSnap *s, _PyJitRef v)
{
    int64_t key = home_slot(pc, v);
    if (key < 0) {
        return 0;
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        if (_PyJitFrameKeys_HomeKey(&pc->fk, pc->ir, s, &pc->ir->homes[s->homes + h]) == key) {
            return 0;
        }
    }
    return 1;
}

/* Owner v stops counting among the counted owners: spent, or no longer a
 * counted word */
static void
uncount(pass_check *pc, _PyJitRef v)
{
    if (!pc->counted[v]) {
        return;
    }
    pc->counted[v] = 0;
    pc->ncounted--;
    if (home_slot(pc, v) >= 0) {
        pc->nhomes--;
    }
}

/* Instruction k's owner, which the trace holds from k on */
static void
hold(pass_check *pc, uint32_t k)
{
    pc->live[k] = 1;
    /* It is checked from position k + 1 on */
    if (_PyJitFacts_UncountedFrom(pc->facts, k) <= k + 1) {
        return;
    }
    pc->counted[k] = 1;
    pc->ncounted++;
    int64_t slot = home_slot(pc, k);
    if (slot >= 0) {
        _PyJitRef old = pc->slot_owner[slot];
        if (old != _PyJIT_NO_REF && pc->counted[old]) {
            pc->ambiguous = 1;
        }
        pc->slot_owner[slot] = (_PyJitRef)k;
        pc->nhomes++;
    }
}

/* The snapshot check's enumeration of every owner held, for the error it
 * names (or for every snapshot when two loads hold one slot) */
static int
check_held(pass_check *pc, uint32_t k, const _PyJitSnap *s)
{
    const _PyJitIR *ir = pc->ir;
    for (uint32_t v = 0; v < k; v++) {
        _PyTrace_Work.steps++;
        if (pc->counted[v] && pc->count[v] != 1 && !(pc->count[v] == 0 && home_keeps(pc, s, v))) {
            return fail(pc->msg, pc->size, pc->count[v] ? "%%%u: snapshot %u writes the owner "
                        "%%%u twice" : "%%%u: snapshot %u loses the owner %%%u",
                        k, ir->ins[k].snap, v);
        }
    }
    return 0;
}

/* The snapshot of instruction k, after its operands are spent and before
 * its result: every owner the trace holds is written once, as a home or a
 * release, or stays in its home; nothing else that owns is written.  The
 * check costs the snapshot's references: the owners it does not list are
 * counted, not enumerated. */
static int
check_snapshot(pass_check *pc, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    uint16_t snap = ir->ins[k].snap;
    const _PyJitSnap *s = &ir->snaps[snap];
    _PyTraceUses it;
    _PyTraceUse r;
    int rc = 0;
    uint32_t listed = 0, listed_homes = 0;
    int twice = 0;
    /* A home holds its owner whether the exit stores it (dirty) or the
     * frame's slot already holds it (committed by a trace.Flush); a release
     * is closed by the exit */
    _PyTraceUses_Snap(&it, ir, snap);
    while (rc == 0 && _PyTraceUses_Next(&it, &r)) {
        int home = r.role == _PyTRACE_USE_HOME || r.role == _PyTRACE_USE_COMMITTED;
        if (!home && r.role != _PyTRACE_USE_RELEASE) {
            continue;
        }
        if (home && check_borrow(pc, r.value, k) < 0) {
            return -1;
        }
        if (!owner(ir, r.value) || _PyJitFacts_Uncounted(pc->facts, r.value, k)) {
            continue;
        }
        /* A home stored counted takes no owner: the owner is held there */
        if (r.role == _PyTRACE_USE_HOME &&
            ir->homes[s->homes + r.index].restore == _PyJIT_RESTORE_DUP) {
            if (!pc->live[r.value]) {
                rc = fail(pc->msg, pc->size, "%%%u: snapshot %u counts %%%u, an owner the "
                          "trace no longer holds", k, snap, r.value);
            }
            continue;
        }
        if (!pc->live[r.value]) {
            rc = fail(pc->msg, pc->size, "%%%u: snapshot %u writes %%%u, an owner the trace "
                      "no longer holds", k, snap, r.value);
        }
        if (++pc->count[r.value] == 1) {
            listed += pc->counted[r.value];
            listed_homes += pc->counted[r.value] && home_slot(pc, r.value) >= 0;
        }
        else {
            twice = 1;
        }
    }
    /* A continuation's template disposes of the owners it captures (and of
     * its payload) that no home holds */
    _PyTraceUses_Snap(&it, ir, snap);
    while (rc == 0 && _PyTraceUses_Next(&it, &r)) {
        if ((r.role == _PyTRACE_USE_PAYLOAD || r.role == _PyTRACE_USE_CAPTURE) &&
            r.value < k && owner(ir, r.value) &&
            pc->live[r.value] && pc->count[r.value] == 0) {
            pc->count[r.value] = 1;
            listed += pc->counted[r.value];
            listed_homes += pc->counted[r.value] && home_slot(pc, r.value) >= 0;
        }
    }
    if (rc == 0) {
        /* Every counted owner it does not list is a home's count, and no
         * home it writes is one of them */
        int ok = !twice && !pc->ambiguous && pc->ncounted - listed == pc->nhomes - listed_homes;
        for (uint32_t h = 0; ok && h < s->nhomes; h++) {
            const _PyJitHome *home = &ir->homes[s->homes + h];
            int64_t key = _PyJitFrameKeys_HomeKey(&pc->fk, ir, s, home);
            _PyJitRef o = key >= 0 ? pc->slot_owner[key] : _PyJIT_NO_REF;
            ok = o == _PyJIT_NO_REF || !pc->counted[o] || pc->count[o] != 0;
        }
        if (!ok) {
            rc = check_held(pc, k, s);
        }
    }
    _PyTraceUses_Snap(&it, ir, snap);
    while (_PyTraceUses_Next(&it, &r)) {
        pc->count[r.value] = 0;
    }
    return rc;
}

/* The summaries of the loads that cond reads, through operands but not
 * through phis: for those before the loop and those in it, the first write
 * after the load that may reach it.  Each instruction is summarized once
 * for the whole trace. */
static int
summarize(pass_check *pc, _PyJitRef cond)
{
    const _PyJitIR *ir = pc->ir;
    if (pc->summarized[cond] == 2) {
        return 0;
    }
    uint32_t n = 0;
    if (push_work(pc, &n, cond) < 0) {
        return -1;
    }
    while (n > 0) {
        _PyJitRef x = pc->work[n - 1];
        const _PyJitIns *ins = &ir->ins[x];
        int stop = _PyJitIR_ElidedWalkStop(ins);
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        _PyTrace_Work.steps++;
        if (pc->summarized[x] == 0) {
            pc->summarized[x] = 1;
            for (int i = 0; !stop && i < ins->nargs; i++) {
                if (pc->summarized[args[i]] == 0 && push_work(pc, &n, args[i]) < 0) {
                    return -1;
                }
            }
            continue;
        }
        n--;
        if (pc->summarized[x] == 2) {
            continue;
        }
        uint32_t pre = UINT32_MAX, post = UINT32_MAX;
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, x, &ma) && ma.role == _PyJIT_MEM_LOAD) {
            uint32_t w = mem_write_between(pc, &ma, x, x, UINT32_MAX, UINT32_MAX);
            if (x < pc->loop) {
                pre = w;
            }
            else {
                post = w;
            }
        }
        for (int i = 0; !stop && i < ins->nargs; i++) {
            pre = pc->dirty_pre[args[i]] < pre ? pc->dirty_pre[args[i]] : pre;
            post = pc->dirty_post[args[i]] < post ? pc->dirty_post[args[i]] : post;
        }
        pc->dirty_pre[x] = pre;
        pc->dirty_post[x] = post;
        pc->summarized[x] = 2;
    }
    return 0;
}

/* The loads that the elided guard before instruction k re-reads, none of
 * which a write may reach before k.  The summaries are of every load behind
 * cond; this walk, which runs only where they find a write, stops at k's
 * operands: the guard is the check of k's template on them, which the
 * emitter found computed before, and a value k takes is its input, whose
 * loads the template does not repeat (a loop's index read from a range
 * iterator that the loop then advances) */
static int
elided_reads(pass_check *pc, _PyJitRef cond, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    uint32_t n = 0;
    if (++pc->stamp == 0) {
        memset(pc->seen, 0, (ir->nins + 1) * sizeof(uint32_t));
        pc->stamp = 1;
    }
    if (k < ir->nins) {
        const _PyJitIns *at = &ir->ins[k];
        const _PyJitRef *operands = _PyJitIR_Operands(ir, at);
        for (int i = 0; i < at->nargs; i++) {
            pc->seen[operands[i]] = pc->stamp;
        }
    }
    if (pc->seen[cond] == pc->stamp) {
        return 0;
    }
    pc->seen[cond] = pc->stamp;
    if (push_work(pc, &n, cond) < 0) {
        return -1;
    }
    while (n > 0) {
        _PyJitRef x = pc->work[--n];
        const _PyJitIns *ins = &ir->ins[x];
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, x, &ma) && ma.role == _PyJIT_MEM_LOAD) {
            /* A write between x and cond happened before cond was even
             * computed/guarded (e.g. RangeIter.start loaded as local i, then
             * updated by ForIter before any bounds guard on i).  Only writes
             * after cond (or after x when x crosses trace.Loop) can invalidate
             * an elided guard on cond. */
            uint32_t from = (pc->loop != UINT32_MAX && x < pc->loop && k >= pc->loop)
                ? x : (cond > x ? cond : x);
            uint32_t w = mem_write_between(pc, &ma, x, from, k, pc->loop);
            if (w != UINT32_MAX) {
                const char *name = ma.kind == _PyJIT_MEMKIND_FIELD
                    ? _PyJit_Fields[ma.field].name : _PyJit_Ops[ins->op].name;
                return fail(pc->msg, pc->size, "%%%u: the elided guard on %%%u reads %%%u "
                            "of %s, which %%%u writes before it", k, cond, x, name, w);
            }
        }
        if (_PyJitIR_ElidedWalkStop(ins)) {
            continue;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            _PyTrace_Work.steps++;
            if (pc->seen[args[i]] != pc->stamp) {
                pc->seen[args[i]] = pc->stamp;
                if (push_work(pc, &n, args[i]) < 0) {
                    return -1;
                }
            }
        }
    }
    return 0;
}

/* The guard on cond that the optimizer removed before instruction k: an
 * earlier guard, a test whose facts FACTS proves, or a constant proves
 * it, and none of the loads it reads has been overwritten since */
static int
check_elided(pass_check *pc, const _PyTraceElided *e, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    _PyJitRef cond = e->cond;
    if (cond >= k) {
        return fail(pc->msg, pc->size, "%%%u: the elided guard's %%%u is defined after it",
                    k, cond);
    }
    const _PyJitIns *c = &ir->ins[cond];
    if (c->op == _PyJIT_OP_core_Const) {
        if ((_PyJitV_core_Const_in(ir, c).value != 0) != e->want) {
            return fail(pc->msg, pc->size, "%%%u: an elided guard fails: %%%u is constant",
                        k, cond);
        }
        return 0;
    }
    if (_PyJit_Ops[c->op].ncases > 1) {
        if (c->snap == _PyJIT_NO_SNAP || c->imm != e->want) {
            return fail(pc->msg, pc->size, "%%%u: nothing proves the elided guard on %%%u",
                        k, cond);
        }
    }
    else {
        int proved = (pc->guarded[cond] >> (e->want ? 0 : 1)) & 1;
        if (!proved && !(e->want && _PyJitFacts_Test(pc->facts, cond, k) == 1)) {
            return fail(pc->msg, pc->size, "%%%u: nothing proves the elided guard on %%%u",
                        k, cond);
        }
    }
    if (summarize(pc, cond) < 0) {
        return -1;
    }
    /* A load before the loop that the guard reads in it sees every write of
     * the body */
    int wraps = pc->loop != UINT32_MAX && k >= pc->loop;
    int holds = wraps ? pc->dirty_pre[cond] == UINT32_MAX && pc->dirty_post[cond] >= k
                      : pc->dirty_pre[cond] >= k && pc->dirty_post[cond] >= k;
    return holds ? 0 : elided_reads(pc, cond, k);
}

static int
same_obj_root(const pass_check *pc, _PyJitRef obj_ptr, _PyJitRef word_ref)
{
    _PyJitRef po = _PyTraceRoots_Object(&pc->roots, obj_ptr);
    return po == _PyTraceRoots_Object(&pc->roots, word_ref) ||
           po == _PyTraceRoots_Source(&pc->roots, word_ref);
}

static PyObject *
const_word_object(const pass_check *pc, _PyJitRef v)
{
    const _PyJitIR *ir = pc->ir;
    _PyJitRef r = _PyTraceRoots_Word(&pc->roots, v);
    if (r >= pc->n || ir->ins[r].op != _PyJIT_OP_core_Const ||
        ir->ins[r].rep != _PyJIT_REP_WORD)
    {
        return NULL;
    }
    PyValue w = {(uintptr_t)_PyJitV_core_Const_in(ir, &ir->ins[r]).value};
    return PyValue_IsObject(w) ? PyValue_AsKnownObjectBorrow(w) : NULL;
}

static int
const_word_inline_int(const pass_check *pc, _PyJitRef v, int64_t *out)
{
    const _PyJitIR *ir = pc->ir;
    _PyJitRef r = _PyTraceRoots_Word(&pc->roots, v);
    if (r >= pc->n || ir->ins[r].op != _PyJIT_OP_core_Const ||
        ir->ins[r].rep != _PyJIT_REP_WORD)
    {
        return 0;
    }
    PyValue w = {(uintptr_t)_PyJitV_core_Const_in(ir, &ir->ins[r]).value};
    if (!PyValue_IsInlineInt(w)) {
        return 0;
    }
    *out = PyValue_InlineInt64(w);
    return 1;
}

static int
witness_matches_str_index(const pass_check *pc, _PyJitRef idx_val,
                          _PyJitRef key_word, _PyJitRef len_ref,
                          uint32_t bound)
{
    const _PyJitIR *ir = pc->ir;
    if (idx_val >= bound) {
        return 0;
    }
    const _PyJitIns *ii = &ir->ins[idx_val];
    if (ii->op == _PyJIT_OP_arith_FoldFromEnd && ii->nargs == 2) {
        const _PyJitRef *fa = _PyJitIR_Operands(ir, ii);
        if (fa[1] != len_ref) {
            return 0;
        }
        idx_val = fa[0];
        if (idx_val >= bound) {
            return 0;
        }
        ii = &ir->ins[idx_val];
    }
    if (ii->op == _PyJIT_OP_val_IntIndex && ii->nargs == 1) {
        _PyJitRef kw = _PyJitV_val_IntIndex_in(ir, ii).k;
        return _PyTraceRoots_Word(&pc->roots, kw) ==
               _PyTraceRoots_Word(&pc->roots, key_word);
    }
    if (ii->op == _PyJIT_OP_core_Const) {
        int64_t kv = 0;
        if (const_word_inline_int(pc, key_word, &kv)) {
            int64_t cv = _PyJitV_core_Const_in(ir, ii).value;
            return cv == kv;
        }
    }
    return 0;
}

/* Verify that witness dep->by actually proves the predicate required by row k
 * and is bound to row k's operands (not an unrelated guarded Bool). */
static int
check_witness_identity(const pass_check *pc, uint32_t k, const _PyTraceDep *dep)
{
    const _PyJitIR *ir = pc->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    const _PyJitIns *w = &ir->ins[dep->by];
    const _PyJitRef *wargs = _PyJitIR_Operands(ir, w);
    switch (ins->op) {
        case _PyJIT_OP_call_Native:
        case _PyJIT_OP_call_NativeExDirect:
        case _PyJIT_OP_call_NativeEx:
        case _PyJIT_OP_call_NativeObservedEx:
        case _PyJIT_OP_call_NativeSnap:
        case _PyJIT_OP_call_NativeObservedSnap: {
            int fn_idx = (ins->op == _PyJIT_OP_call_NativeObservedEx ||
                          ins->op == _PyJIT_OP_call_NativeSnap ||
                          ins->op == _PyJIT_OP_call_NativeObservedSnap) ? 3 : 2;
            if (ins->nargs <= fn_idx) {
                return fail(pc->msg, pc->size,
                            "%%%u: %s lacks callable operand for witness",
                            k, _PyJit_Ops[ins->op].name);
            }
            _PyJitRef fn_root = _PyTraceRoots_Word(&pc->roots, args[fn_idx]);
            if (w->op == _PyJIT_OP_call_PythonTargetSnap && dep->want == 1 &&
                w->imm == 1 && w->snap != _PyJIT_NO_SNAP &&
                w->nargs >= 2 &&
                _PyTraceRoots_Word(&pc->roots, wargs[1]) == fn_root)
            {
                return 0;
            }
            if (w->op == _PyJIT_OP_call_PythonTarget && !dep->want &&
                w->nargs >= 3 && wargs[1] == args[1] &&
                _PyTraceRoots_Word(&pc->roots, wargs[2]) == fn_root)
            {
                return 0;
            }
            if (w->op == _PyJIT_OP_call_ClassifyGenericTarget && dep->want == 0 &&
                w->imm == 0 && w->snap != _PyJIT_NO_SNAP &&
                w->nargs >= 3 && wargs[1] == args[1] &&
                _PyTraceRoots_Word(&pc->roots, wargs[2]) == fn_root)
            {
                return 0;
            }
            if (w->op == _PyJIT_OP_call_NotPythonCallable && dep->want &&
                w->nargs >= 1 &&
                _PyTraceRoots_Word(&pc->roots, wargs[0]) == fn_root)
            {
                return 0;
            }
            return fail(pc->msg, pc->size,
                        "%%%u: %s witness %%%u (%s, want=%u) does not prove "
                        "call.NativeTarget on its callable",
                        k, _PyJit_Ops[ins->op].name, dep->by,
                        _PyJit_Ops[w->op].name, (unsigned)dep->want);
        }
        case _PyJIT_OP_call_ClassValues: {
            if (!dep->want || ins->nargs < 3) {
                return fail(pc->msg, pc->size,
                            "%%%u: call.ClassValues witness %%%u has wrong polarity",
                            k, dep->by);
            }
            _PyJitRef fn = args[2];
            if (w->op == _PyJIT_OP_arith_Ne && w->nargs == 2) {
                _PyJitRef vc = _PyJIT_NO_REF;
                if (wargs[0] < dep->by && ir->ins[wargs[0]].op == _PyJIT_OP_core_Const &&
                    _PyJitV_core_Const_in(ir, &ir->ins[wargs[0]]).value == 0)
                {
                    vc = wargs[1];
                }
                else if (wargs[1] < dep->by && ir->ins[wargs[1]].op == _PyJIT_OP_core_Const &&
                         _PyJitV_core_Const_in(ir, &ir->ins[wargs[1]]).value == 0)
                {
                    vc = wargs[0];
                }
                if (vc < dep->by &&
                    ir->ins[vc].op == _PyJIT_OP_obj_LoadField &&
                    ir->ins[vc].field == _PyJIT_FIELD_Type_vectorcall)
                {
                    _PyJitRef t = _PyJitV_obj_LoadField_in(ir, &ir->ins[vc]).obj;
                    if (same_obj_root(pc, t, fn)) {
                        return 0;
                    }
                }
                if (vc < dep->by && ir->ins[vc].op == _PyJIT_OP_core_Const &&
                    _PyJitV_core_Const_in(ir, &ir->ins[vc]).value != 0)
                {
                    PyObject *o = const_word_object(pc, fn);
                    if (o != NULL && PyType_Check(o) &&
                        ((PyTypeObject *)o)->tp_vectorcall != NULL)
                    {
                        return 0;
                    }
                }
            }
            else if (w->op == _PyJIT_OP_core_Const &&
                     _PyJitV_core_Const_in(ir, w).value != 0)
            {
                PyObject *o = const_word_object(pc, fn);
                if (o != NULL && PyType_Check(o) &&
                    ((PyTypeObject *)o)->tp_vectorcall != NULL)
                {
                    return 0;
                }
            }
            return fail(pc->msg, pc->size,
                        "%%%u: call.ClassValues witness %%%u (%s) does not prove "
                        "call.BuiltinClass on its callable",
                        k, dep->by, _PyJit_Ops[w->op].name);
        }
        case _PyJIT_OP_obj_UnicodeAsciiChar: {
            if (!dep->want || ins->nargs < 2) {
                return fail(pc->msg, pc->size,
                            "%%%u: obj.UnicodeAsciiChar witness %%%u has wrong polarity",
                            k, dep->by);
            }
            _PyJitRef str_v = args[0];
            _PyJitRef key_v = args[1];
            if (w->op == _PyJIT_OP_arith_LtU && w->nargs == 2) {
                _PyJitRef lhs = wargs[0];
                _PyJitRef rhs = wargs[1];
                int len_ok = 0;
                if (rhs < dep->by &&
                    ir->ins[rhs].op == _PyJIT_OP_obj_LoadField &&
                    ir->ins[rhs].field == _PyJIT_FIELD_Unicode_length)
                {
                    _PyJitRef s = _PyJitV_obj_LoadField_in(ir, &ir->ins[rhs]).obj;
                    len_ok = same_obj_root(pc, s, str_v);
                }
                else if (rhs < dep->by && ir->ins[rhs].op == _PyJIT_OP_core_Const) {
                    PyObject *so = const_word_object(pc, str_v);
                    if (so != NULL && PyUnicode_CheckExact(so) &&
                        _PyJitV_core_Const_in(ir, &ir->ins[rhs]).value ==
                            PyUnicode_GET_LENGTH(so))
                    {
                        len_ok = 1;
                    }
                }
                if (len_ok &&
                    witness_matches_str_index(pc, lhs, key_v, rhs, dep->by))
                {
                    return 0;
                }
            }
            else if (w->op == _PyJIT_OP_core_Const &&
                     _PyJitV_core_Const_in(ir, w).value != 0)
            {
                PyObject *so = const_word_object(pc, str_v);
                int64_t kv = 0;
                if (so != NULL && PyUnicode_CheckExact(so) &&
                    const_word_inline_int(pc, key_v, &kv))
                {
                    Py_ssize_t len = PyUnicode_GET_LENGTH(so);
                    if (kv >= -len && kv < len) {
                        return 0;
                    }
                }
            }
            return fail(pc->msg, pc->size,
                        "%%%u: obj.UnicodeAsciiChar witness %%%u (%s) does not prove "
                        "obj.InBounds on its string and index",
                        k, dep->by, _PyJit_Ops[w->op].name);
        }
        default:
            return fail(pc->msg, pc->size,
                        "%%%u: %s has unhandled witnessed predicate %%%u",
                        k, _PyJit_Ops[ins->op].name, dep->by);
    }
}

/* The witnesses of row k (_PyTraceDep, from deps[*d] on): one for each of
 * its witnessed requirements, each a check before it that still holds
 * there, which check_elided and check_witness_identity prove.  Advances *d
 * past them. */
static int
check_witnesses(pass_check *pc, uint32_t k, uint32_t *d)
{
    const _PyJitIR *ir = pc->ir;
    int have = 0;
    for (; *d < ir->ndeps && ir->deps[*d].at == k; (*d)++) {
        const _PyTraceDep *dep = &ir->deps[*d];
        if (dep->by == _PyJIT_NO_REF) {
            return fail(pc->msg, pc->size, "%%%u: %s lost the check that witnesses its "
                        "requirement", k, _PyJit_Ops[ir->ins[k].op].name);
        }
        _PyTraceElided e = {k, dep->by, dep->want};
        if (check_elided(pc, &e, k) < 0) {
            return -1;
        }
        if (check_witness_identity(pc, k, dep) < 0) {
            return -1;
        }
        have++;
    }
    int want = ir->kernel ? 0 : _PyJit_Ops[ir->ins[k].op].nwitness;
    if (have < want) {
        return fail(pc->msg, pc->size, "%%%u: %s has %d witnesses of its %d witnessed "
                    "requirements", k, _PyJit_Ops[ir->ins[k].op].name, have, want);
    }
    return 0;
}

/* A required fact of a home that row k takes by address (push_plan's
 * callable): the fact holds of what the slot holds there.  The address is
 * obj.AddressAt of the frame's Frame.slots and a constant offset. */
static int
check_home_requires(pass_check *pc, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    for (int i = 0; i < info->nrequires; i++) {
        if (!info->requires[i].home || ir->kernel) {
            continue;
        }
        _PyJitRef a = args[info->requires[i].arg];
        _PyJitRef v = _PyJIT_NO_REF;
        if (a < k && ir->ins[a].op == _PyJIT_OP_obj_AddressAt) {
            _PyJitV_obj_AddressAt at = _PyJitV_obj_AddressAt_of(ir, a);
            const _PyJitIns *base = &ir->ins[at.obj];
            const _PyJitIns *off = &ir->ins[at.offset];
            if (base->op == _PyJIT_OP_frame_SlotAddr &&
                off->op == _PyJIT_OP_core_Const) {
                int64_t key = _PyJitFrameKeys_Key(&pc->fk, ir,
                                        _PyJitV_frame_SlotAddr_of(ir, at.obj).frame,
                                        _PyJitV_core_Const_in(ir, off).value /
                                        (int64_t)sizeof(PyValue));
                v = key < 0 ? _PyJIT_NO_REF : pc->slot_value[key];
            }
        }
        int fact = info->requires[i].fact;
        int proved = v != _PyJIT_NO_REF &&
                     (fact == _PyJIT_FACT_EXACT
                      ? _PyJitFacts_Type(pc->facts, v, k) == info->requires[i].type
                      : _PyJitFacts_Has(pc->facts, v, _PyJIT_FACT_BIT(fact), k));
        if (!proved) {
            return fail(pc->msg, pc->size, "%%%u: %s needs %s of the home it takes by "
                        "address, which nothing before it proves", k, info->name,
                        _PyJit_Facts[fact].name);
        }
    }
    return 0;
}

/* What instruction k puts in the slots of the frames: a trace.Flush the
 * dirty homes it stores, a store of a frame slot its value, an owned load
 * of one its own count, which stays there */
static void
track_slots(pass_check *pc, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op == _PyJIT_OP_trace_Flush) {
        const _PyJitSnap *s = &ir->snaps[ins->snap];
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyJitHome *home = &ir->homes[s->homes + h];
            int64_t key = _PyJitFrameKeys_HomeKey(&pc->fk, ir, s, home);
            if (key >= 0 && _PyJitIR_InsFlushStores(ir, k, s, home)) {
                pc->slot_value[key] = home->value;
            }
        }
        return;
    }
    int64_t key = _PyJitFrameKeys_FieldKey(&pc->fk, ir, k);
    if (key < 0) {
        return;
    }
    if (ins->op == _PyJIT_OP_frame_WriteSlot) {
        pc->slot_value[key] = _PyJitIR_StoredValue(ir, k);
    }
    else if (owner(ir, k)) {
        pc->slot_value[key] = (_PyJitRef)k;
    }
}

/* The retirement at k closes every owner in its frame's slots: each one
 * the trace holds there is spent, as a Close spends (the verifier proves
 * that no dirty owner home of the frame is left, and that nothing names
 * the frame after it) */
static void
retire_owners(pass_check *pc, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    const _PyJitIns *ins = &ir->ins[k];
    _PyJitRef f = _PyJitIR_Operands(ir, ins)[_PyJit_Ops[ins->op].dead_frame - 1];
    if (pc->fk.base[f] == UINT32_MAX) {
        return;
    }
    for (uint32_t i = 0; i < pc->fk.size[f]; i++) {
        _PyJitRef v = pc->slot_value[pc->fk.base[f] + i];
        if (v != _PyJIT_NO_REF && owner(ir, v) && pc->live[v]) {
            pc->live[v] = 0;
            uncount(pc, v);
            pc->spent_by[v] = k + 1;
        }
    }
}

/* A binder at k (push_plan: a row whose first case is the frame it bound a
 * call's operands into, which it read through the caller's frame) moves the
 * call's temporaries, the callable's home and the operands that are not
 * locals, into the frame it pushed: the owners the trace holds in those
 * slots are spent.  The caller and its call word are the innermost frame of
 * the binder's snapshot. */
static void
binder_owners(pass_check *pc, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->snap == _PyJIT_NO_SNAP) {
        return;
    }
    const _PyJitSnap *s = &ir->snaps[ins->snap];
    if (s->nframes == 0) {
        return;
    }
    const _PyJitSnapFrame *f = &ir->frames[s->frames + s->nframes - 1];
    uint16_t code = ir->lframes[f->lframe].code;
    if (code >= ir->ncodes) {
        return;
    }
    const _PyIRWord *head = &((PyCodeObject *)ir->codes[code])->_co_exec->words[f->word];
    int n = _PyIR_CallSlotOperands(head[0]);
    for (int i = -1; i < n; i++) {
        if (i < 0 ? (head[0] & IR_F_LOCAL_B) != 0 : _PyIR_CallOperandIsLocal(head, i)) {
            continue;
        }
        int64_t key = _PyJitFrameKeys_Key(&pc->fk, ir, f->frame,
                                i < 0 ? (int64_t)IR_B(head[0]) : _PyIR_CallOperand(head, i));
        _PyJitRef v = key < 0 ? _PyJIT_NO_REF : pc->slot_value[key];
        if (v != _PyJIT_NO_REF && owner(ir, v) && pc->live[v]) {
            pc->live[v] = 0;
            uncount(pc, v);
        }
    }
}

/* own.ReleaseCallable at k closes the owner that the trace holds in the
 * call's callable home, a slot of the frame at the address operand
 * (obj.AddressAt of the frame's slots at the slot's offset): it is spent as
 * a Close spends it */
static void
release_callable_owner(pass_check *pc, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    _PyJitV_own_ReleaseCallable r = _PyJitV_own_ReleaseCallable_of(ir, k);
    const _PyJitIns *home = &ir->ins[r.fn];
    if (home->op != _PyJIT_OP_obj_AddressAt) {
        return;
    }
    _PyJitV_obj_AddressAt at = _PyJitV_obj_AddressAt_in(ir, home);
    if (ir->ins[at.offset].op != _PyJIT_OP_core_Const) {
        return;
    }
    int64_t key = _PyJitFrameKeys_Key(&pc->fk, ir, r.f,
                            _PyJitV_core_Const_of(ir, at.offset).value / (int64_t)sizeof(PyValue));
    _PyJitRef v = key < 0 ? _PyJIT_NO_REF : pc->slot_value[key];
    if (v != _PyJIT_NO_REF && owner(ir, v) && pc->live[v]) {
        pc->live[v] = 0;
        uncount(pc, v);
        pc->spent_by[v] = k + 1;
    }
}

/* A store whose keeper names the load its old owner is (mem.c):
 * the keeper is a load of the same access that takes no count, and no
 * write between it and the store may reach the access, so the field still
 * holds the load's word */
static int
check_old_value(pass_check *pc, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    const _PyJitIns *ins = &ir->ins[k];
    if ((ins->op != _PyJIT_OP_obj_StoreField && ins->op != _PyJIT_OP_frame_WriteSlot) ||
        ins->keeper == _PyJIT_NO_REF ||
        ins->own != _PyJIT_OWN_OWNED) {
        return 0;
    }
    _PyJitRef v = ins->keeper;
    const _PyJitIns *load = &ir->ins[v];
    if (v < k && _PyJitOp_IsFieldOp(load->op) && _PyJitOp_IsLoad(load->op) &&
        load->rep == _PyJIT_REP_WORD &&
        load->own != _PyJIT_OWN_OWNED && ins->rep == _PyJIT_REP_WORD) {
        _PyTraceAccess a = _PyJitIR_Access(ir, v), b = _PyJitIR_Access(ir, k);
        if (a.field == b.field && a.obj == b.obj && a.index == b.index && a.at == b.at &&
            write_between(pc, &a, v, k) == UINT32_MAX) {
            return 0;
        }
    }
    return fail(pc->msg, pc->size, "%%%u: the store's old owner claims the word of %%%u, "
                "which is no load of its access", k, v);
}

static int
check_pass_ins(pass_check *pc, uint32_t k)
{
    const _PyJitIR *ir = pc->ir;
    const _PyJitIns *ins = &ir->ins[k];
    int phi = ins->op == _PyJIT_OP_core_Phi;
    if (check_old_value(pc, k) < 0) {
        return -1;
    }
    /* The owners that stop being counted words here */
    for (uint32_t i = pc->uncount_at[k]; i < pc->uncount_at[k + 1]; i++) {
        uncount(pc, pc->uncount[i]);
    }
    _PyTraceUses it;
    _PyTraceUse u;
    _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_OPERANDS);
    while (_PyTraceUses_Next(&it, &u)) {
        /* A phi's backedge value is checked at the backedge */
        if (phi && u.index == 1) {
            continue;
        }
        if (u.role == _PyTRACE_USE_KEEPER && u.value >= k) {
            return fail(pc->msg, pc->size, "%%%u: keeper %%%u is not defined before it",
                        k, (unsigned)u.value);
        }
        if (check_borrow(pc, u.value, k) < 0) {
            return -1;
        }
        if (pc->spent_by[u.value]) {
            return fail(pc->msg, pc->size, "%%%u: %s uses %%%u, which the retirement at "
                        "%%%u closed", k, _PyJit_Ops[ins->op].name, u.value,
                        pc->spent_by[u.value] - 1);
        }
    }
    /* A phi takes its entry value's owner at the header */
    _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_OPERANDS);
    while (_PyTraceUses_Next(&it, &u)) {
        _PyJitRef v = u.value;
        if (u.role != _PyTRACE_USE_ARG || (phi && u.index == 1) || !u.takes || !owner(ir, v)) {
            continue;
        }
        int uncounted = _PyJitFacts_Uncounted(pc->facts, v, k);
        if (!phi && pc->loop != UINT32_MAX && v < pc->loop && k > pc->loop && !uncounted) {
            return fail(pc->msg, pc->size, "%%%u: %s takes the owner %%%u, defined before "
                        "the loop, on every iteration", k, _PyJit_Ops[ins->op].name, v);
        }
        if (pc->live[v]) {
            pc->live[v] = 0;
            uncount(pc, v);
        }
        else if (!uncounted) {
            return fail(pc->msg, pc->size, "%%%u: %s takes the owner %%%u, which the trace "
                        "no longer holds", k, _PyJit_Ops[ins->op].name, v);
        }
    }
    if (_PyJit_Ops[ins->op].dead_frame) {
        retire_owners(pc, k);
    }
    if (ins->op == _PyJIT_OP_own_ReleaseCallable) {
        release_callable_owner(pc, k);
    }
    /* A binder's snapshot is its failure's, where it has closed the
     * temporaries it took (a continuation, which keeps the committed homes) */
    if (ins->snap != _PyJIT_NO_SNAP && check_snapshot(pc, k) < 0) {
        return -1;
    }
    if (_PyJitOp_TransfersCallHomes(ins->op)) {
        binder_owners(pc, k);
    }
    if (owner(ir, k)) {
        hold(pc, k);
    }
    track_slots(pc, k);
    if (ins->op == _PyJIT_OP_core_Guard) {
        _PyJitRef cond = _PyJitV_core_Guard_in(ir, ins).cond;
        const _PyJitIns *c = &ir->ins[cond];
        pc->guarded[cond] |= 1;
        /* A guard that b is false tests arith.Eq(b, 0) */
        if (c->op == _PyJIT_OP_arith_Eq) {
            _PyJitV_arith_Eq eq = _PyJitV_arith_Eq_in(ir, c);
            if (ir->ins[eq.b].op == _PyJIT_OP_core_Const &&
                _PyJitV_core_Const_of(ir, eq.b).value == 0 &&
                ir->ins[eq.a].rep == _PyJIT_REP_BOOL) {
                pc->guarded[eq.a] |= 2;
            }
        }
    }
    return 0;
}

/* At the backedge the owners the body made and still holds are its phis'
 * back values; an owner from before the loop that it still holds is held
 * round the loop */
static int
check_backedge(pass_check *pc)
{
    const _PyJitIR *ir = pc->ir;
    uint32_t end = ir->nins;
    for (uint32_t p = pc->loop + 1; p < end && ir->ins[p].op == _PyJIT_OP_core_Phi; p++) {
        _PyJitRef back = _PyJitV_core_Phi_of(ir, p).back;
        if (check_borrow(pc, back, end) < 0) {
            return -1;
        }
        if (!owner(ir, back) || _PyJitFacts_Uncounted(pc->facts, back, end)) {
            continue;
        }
        if (!pc->live[back] || back < pc->loop) {
            return fail(pc->msg, pc->size, "the phi %%%u carries %%%u, an owner the body "
                        "does not hold", p, back);
        }
        pc->live[back] = 0;
    }
    for (uint32_t v = pc->loop + 1; v < end; v++) {
        if (pc->live[v] && !_PyJitFacts_Uncounted(pc->facts, v, end)) {
            return fail(pc->msg, pc->size, "the owner %%%u is neither spent nor carried "
                        "round the loop", v);
        }
    }
    return 0;
}

/* The owners by the position at which they stop being counted words */
static int
bucket_uncounted(pass_check *pc)
{
    const _PyJitIR *ir = pc->ir;
    uint32_t n = pc->n;
    pc->uncount_at = _PyJitZone_Alloc(ir->zone, (n + 2) * sizeof(uint32_t));
    if (pc->uncount_at == NULL) {
        return -1;
    }
    for (uint32_t v = 0; v < n; v++) {
        if (owner(ir, v)) {
            uint32_t from = _PyJitFacts_UncountedFrom(pc->facts, v);
            if (from < n) {
                pc->uncount_at[from + 1]++;
            }
        }
    }
    for (uint32_t p = 0; p <= n; p++) {
        pc->uncount_at[p + 1] += pc->uncount_at[p];
    }
    pc->uncount = _PyJitZone_Alloc(ir->zone, (pc->uncount_at[n + 1] + 1) * sizeof(uint32_t));
    if (pc->uncount == NULL) {
        return -1;
    }
    for (uint32_t v = 0; v < n; v++) {
        if (owner(ir, v)) {
            uint32_t from = _PyJitFacts_UncountedFrom(pc->facts, v);
            if (from < n) {
                pc->uncount[pc->uncount_at[from]++] = v;
            }
        }
    }
    for (uint32_t p = n + 1; p > 0; p--) {
        pc->uncount_at[p] = pc->uncount_at[p - 1];
    }
    pc->uncount_at[0] = 0;
    return 0;
}

int
_PyJitIR_VerifyPasses(const _PyJitIR *ir, char *msg, size_t size)
{
    pass_check pc = {.ir = ir, .n = ir->nins, .loop = UINT32_MAX, .msg = msg, .size = size};
    uint32_t n = ir->nins;
    uint8_t mode = ir->kernel ? _PyJIT_MODE_KERNEL : _PyJIT_MODE_TRACE;
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        uint16_t op = ir->ins[k].op;
        if (!_PyJitOp_IsLegal(op, mode, _PyJIT_STAGE_OPTIMIZED)) {
            return fail(msg, size, "%%%u: %s is not legal in optimized %s IR", k,
                        op < _PyJIT_OP_COUNT ? _PyJit_Ops[op].name : "<invalid>",
                        ir->kernel ? "kernel" : "trace");
        }
        if (op == _PyJIT_OP_trace_Loop) {
            pc.loop = k;
        }
    }
    _PyTraceRoots_Begin(&pc.roots, ir);
    _PyTraceWrites_Begin(&pc.writes, ir, &pc.roots, 1);
    _PyJitZone *zone = ir->zone;
    pc.live = _PyJitZone_Alloc(zone, n + 1);
    pc.counted = _PyJitZone_Alloc(zone, n + 1);
    pc.guarded = _PyJitZone_Alloc(zone, n + 1);
    pc.summarized = _PyJitZone_Alloc(zone, n + 1);
    pc.seen = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    pc.count = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint16_t));
    pc.dirty_pre = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    pc.dirty_post = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    if (_PyJitFrameKeys_Build(&pc.fk, ir) == 0) {
        pc.slot_owner = _PyJitZone_Alloc(zone, (pc.fk.total + 1) * sizeof(_PyJitRef));
        pc.slot_value = _PyJitZone_Alloc(zone, (pc.fk.total + 1) * sizeof(_PyJitRef));
    }
    pc.spent_by = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    if (pc.live == NULL || pc.counted == NULL || pc.guarded == NULL || pc.summarized == NULL ||
        pc.seen == NULL ||
        pc.count == NULL || pc.dirty_pre == NULL || pc.dirty_post == NULL ||
        pc.slot_owner == NULL || pc.slot_value == NULL || pc.spent_by == NULL ||
        _PyTraceRoots_Build(&pc.roots, ir) < 0 ||
        (pc.facts = _PyJitFacts_BuildNew(ir)) == NULL ||
        _PyTraceWrites_Build(&pc.writes, ir, &pc.roots, 1) < 0 ||
        bucket_uncounted(&pc) < 0) {
        return fail(msg, size, "out of memory");
    }
    /* The facts the trace relies on are proven from the trace alone */
    if (_PyJitFacts_Verify(pc.facts, msg, size) < 0) {
        return -1;
    }
    memset(pc.slot_owner, 0xFF, (pc.fk.total + 1) * sizeof(_PyJitRef));
    memset(pc.slot_value, 0xFF, (pc.fk.total + 1) * sizeof(_PyJitRef));
    uint32_t e = 0, d = 0;
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        for (; e < ir->nelided && ir->elided[e].at <= k; e++) {
            if (check_elided(&pc, &ir->elided[e], k) < 0) {
                return -1;
            }
        }
        if (d < ir->ndeps && ir->deps[d].at < k) {
            return fail(msg, size, "%%%u: a witness out of order", ir->deps[d].at);
        }
        if (check_witnesses(&pc, k, &d) < 0 || check_home_requires(&pc, k) < 0) {
            return -1;
        }
        if (check_pass_ins(&pc, k) < 0) {
            return -1;
        }
    }
    for (; e < ir->nelided; e++) {
        if (check_elided(&pc, &ir->elided[e], n) < 0) {
            return -1;
        }
    }
    if (pc.loop != UINT32_MAX && check_backedge(&pc) < 0) {
        return -1;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
