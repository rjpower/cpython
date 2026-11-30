/* The rewriter of whole-trace passes (Include/internal/pycore_trace_pass.h):
   the pass context, its analyses on request, edits in side tables, and the
   commit that applies them in one compaction.

   The trace is read-only while a pass runs, so the walker's pointers and
   every analysis stay valid; Replace and Erase keep USES consistent
   (a value's uses include those of the values replaced by it), and the
   driver commits after the pass.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* An instruction InsertBefore() placed before instruction at */
typedef struct {
    uint32_t at;
    _PyTraceIns proto;
    _PyTraceRef args[_PyTRACE_MAX_ARGS + 2];
} inserted;

int
_PyTracePass_Begin(_PyTracePass *p, const _PyTraceIR *ir, unsigned mask,
                   _PyTraceOptStats *stats)
{
    uint32_t n = ir->nins;
    memset(p, 0, sizeof(*p));
    p->ir = ir;
    p->n = n;
    p->loop = UINT32_MAX;
    p->mask = mask;
    p->stats = stats;
    p->subst = PyMem_RawMalloc((n + 1) * sizeof(_PyTraceRef));
    p->erased = PyMem_RawCalloc(n + 1, 1);
    p->snap_of = PyMem_RawMalloc((n + 1) * sizeof(uint16_t));
    p->members = PyMem_RawMalloc((n + 1) * sizeof(_PyTraceRef));
    p->members_next = PyMem_RawMalloc((n + 1) * sizeof(_PyTraceRef));
    p->members_tail = PyMem_RawMalloc((n + 1) * sizeof(_PyTraceRef));
    if (p->subst == NULL || p->erased == NULL || p->snap_of == NULL || p->members == NULL ||
        p->members_next == NULL || p->members_tail == NULL) {
        _PyTracePass_End(p);
        return -1;
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        p->subst[k] = (_PyTraceRef)k;
        p->snap_of[k] = ir->ins[k].snap;
        p->members[k] = p->members_tail[k] = (_PyTraceRef)k;
        p->members_next[k] = _PyTRACE_NO_REF;
        if (ir->ins[k].op == _PyTRACE_OP_trace_Loop) {
            p->loop = k;
        }
    }
    return 0;
}

void
_PyTracePass_End(_PyTracePass *p)
{
    if (p->built & _PyTRACE_AN_FACTS) {
        _PyTraceFacts_Fini(&p->facts);
    }
    if (p->built & _PyTRACE_AN_WRITES) {
        _PyTraceWrites_Fini(&p->writes);
    }
    if (p->built & _PyTRACE_AN_USES) {
        _PyTraceDefUse_Fini(&p->uses);
    }
    if (p->built & _PyTRACE_AN_ROOTS) {
        _PyTraceRoots_Fini(&p->roots);
    }
    p->built = 0;
    PyMem_RawFree(p->subst);
    PyMem_RawFree(p->erased);
    PyMem_RawFree(p->snap_of);
    PyMem_RawFree(p->members);
    PyMem_RawFree(p->members_next);
    PyMem_RawFree(p->members_tail);
    PyMem_RawFree(p->inserts);
    p->subst = NULL;
    p->erased = NULL;
    p->snap_of = NULL;
    p->members = p->members_next = p->members_tail = NULL;
    p->inserts = NULL;
}

/* ---- Analyses on request ----------------------------------------------- */

const _PyTraceRoots *
_PyTracePass_Roots(_PyTracePass *p)
{
    if (!(p->built & _PyTRACE_AN_ROOTS)) {
        if (_PyTraceRoots_Build(&p->roots, p->ir) < 0) {
            return NULL;
        }
        p->built |= _PyTRACE_AN_ROOTS;
    }
    return &p->roots;
}

const _PyTraceFacts *
_PyTracePass_Facts(_PyTracePass *p)
{
    if (!(p->built & _PyTRACE_AN_FACTS)) {
        if (_PyTraceFacts_Build(&p->facts, p->ir) < 0) {
            return NULL;
        }
        p->built |= _PyTRACE_AN_FACTS;
    }
    return &p->facts;
}

const _PyTraceWrites *
_PyTracePass_Writes(_PyTracePass *p)
{
    if (!(p->built & _PyTRACE_AN_WRITES)) {
        const _PyTraceRoots *roots = _PyTracePass_Roots(p);
        if (roots == NULL || _PyTraceWrites_Build(&p->writes, p->ir, roots, 0) < 0) {
            return NULL;
        }
        p->built |= _PyTRACE_AN_WRITES;
    }
    return &p->writes;
}

const _PyTraceDefUse *
_PyTracePass_DefUse(_PyTracePass *p)
{
    if (!(p->built & _PyTRACE_AN_USES)) {
        if (_PyTraceDefUse_Build(&p->uses, p->ir) < 0) {
            return NULL;
        }
        p->built |= _PyTRACE_AN_USES;
    }
    return &p->uses;
}

void
_PyTracePass_UsesOf(_PyTracePass *p, _PyTraceUsesOf *it, _PyTraceRef v)
{
    it->p = p;
    it->v = v < p->n ? p->members[v] : _PyTRACE_NO_REF;
    it->i = it->end = 0;
    if (it->v != _PyTRACE_NO_REF) {
        it->i = p->uses.start[it->v];
        it->end = p->uses.start[it->v + 1];
    }
}

int
_PyTracePass_NextUse(_PyTraceUsesOf *it, _PyTraceUseOf *u)
{
    const _PyTracePass *p = it->p;
    for (;;) {
        if (it->v == _PyTRACE_NO_REF) {
            return 0;
        }
        while (it->i < it->end) {
            _PyTrace_Work.queries++;
            *u = p->uses.uses[it->i++];
            if (!p->erased[u->ins]) {
                return 1;
            }
        }
        /* The next value whose uses are v's */
        it->v = p->members_next[it->v];
        if (it->v != _PyTRACE_NO_REF) {
            it->i = p->uses.start[it->v];
            it->end = p->uses.start[it->v + 1];
        }
    }
}

/* ---- Edits ------------------------------------------------------------- */

void
_PyTraceRw_Replace(_PyTracePass *p, _PyTraceRef old, _PyTraceRef new_value)
{
    _PyTrace_Work.edits++;
    new_value = _PyTraceRw_Resolve(p, new_value);
    p->subst[old] = new_value;
    p->edited = 1;
    /* old's uses, and those of the values replaced by it, are new's (an
     * inserted value's are known after the commit) */
    if (new_value < p->n) {
        p->members_next[p->members_tail[new_value]] = p->members[old];
        p->members_tail[new_value] = p->members_tail[old];
    }
}

void
_PyTraceRw_Erase(_PyTracePass *p, uint32_t k)
{
    _PyTrace_Work.edits++;
    p->erased[k] = 1;
    p->edited = 1;
}

void
_PyTraceRw_ShareSnap(_PyTracePass *p, uint32_t k, uint16_t snap)
{
    _PyTrace_Work.edits++;
    p->snap_of[k] = snap;
    p->edited = 1;
}

_PyTraceRef
_PyTraceRw_InsertBefore(_PyTracePass *p, uint32_t k, const _PyTraceIns *proto,
                        const _PyTraceRef *args)
{
    _PyTrace_Work.edits++;
    if (p->n + p->ninserts + 1 >= _PyTRACE_MAX_INS || proto->nargs > _PyTRACE_MAX_ARGS + 2) {
        return _PyTRACE_NO_REF;
    }
    if (p->ninserts == p->inserts_cap) {
        uint32_t cap = p->inserts_cap ? p->inserts_cap * 2 : 16;
        void *more = PyMem_RawRealloc(p->inserts, cap * sizeof(inserted));
        if (more == NULL) {
            return _PyTRACE_NO_REF;
        }
        p->inserts = more;
        p->inserts_cap = cap;
    }
    inserted *in = &((inserted *)p->inserts)[p->ninserts];
    in->at = k;
    in->proto = *proto;
    memcpy(in->args, args, proto->nargs * sizeof(_PyTraceRef));
    p->edited = 1;
    return (_PyTraceRef)(p->n + p->ninserts++);
}

/* ---- The commit -------------------------------------------------------- */

static int
grow1(void **items, uint32_t *cap, uint32_t len, size_t size)
{
    if (len < *cap) {
        return 0;
    }
    uint32_t want = *cap ? *cap * 2 : 64;
    void *more = PyMem_RawRealloc(*items, want * size);
    if (more == NULL) {
        return -1;
    }
    *items = more;
    *cap = want;
    return 0;
}

/* A release of a value that a pass replaced is a count the trace no longer
 * takes: the substitute is a borrow or uncounted */
static int
keeps_release(const _PyTracePass *p, _PyTraceRef v)
{
    return _PyTraceRw_Resolve(p, v) == v;
}

typedef struct {
    const _PyTracePass *p;
    _PyTraceIR *out;
    _PyTraceRef *to;            // where each value went (inserted ones after n)
    uint16_t *snap_to;          // where each snapshot went
    _PyTraceRef *releases;      // scratch
} committer;

/* Instruction proto with operands args (values of p's trace) into out:
 * its operands, keeper and snapshot mapped */
static _PyTraceRef
commit_ins(committer *c, _PyTraceIns proto, const _PyTraceRef *args, uint16_t snap,
           uint32_t loc)
{
    const _PyTracePass *p = c->p;
    const _PyTraceIR *ir = p->ir;
    _PyTraceRef nargs[_PyTRACE_MAX_ARGS + 2];
    for (int i = 0; i < proto.nargs; i++) {
        /* A phi's backedge value is set when the loop is done */
        int back = proto.op == _PyTRACE_OP_trace_Phi && i == 1;
        nargs[i] = back ? 0 : c->to[_PyTraceRw_Resolve(p, args[i])];
    }
    if (proto.keeper != _PyTRACE_NO_REF) {
        proto.keeper = c->to[_PyTraceRw_Resolve(p, proto.keeper)];
    }
    if (snap != _PyTRACE_NO_SNAP && c->snap_to[snap] == _PyTRACE_NO_SNAP) {
        /* The snapshot as it was, less the releases of replaced values,
         * then each of its references mapped */
        const _PyTraceSnap *s = &ir->snaps[snap];
        uint32_t nreleases = 0;
        for (uint32_t r = 0; r < s->nreleases; r++) {
            _PyTraceRef v = ir->releases[s->releases + r];
            if (keeps_release(p, v)) {
                c->releases[nreleases++] = v;
            }
        }
        uint16_t to_snap = _PyTraceIR_Snapshot(c->out, s->kind, s->word, s->raise_entry,
                                               &ir->frames[s->frames], s->nframes,
                                               &ir->homes[s->homes], s->nhomes,
                                               c->releases, nreleases);
        if (to_snap == _PyTRACE_NO_SNAP) {
            return _PyTRACE_NO_REF;
        }
        if (s->kind == _PyTRACE_SNAP_CONT) {
            const _PyTraceCont *ct = &ir->conts[s->cont];
            if (_PyTraceIR_Continue(c->out, to_snap, ct, &ir->cont_values[ct->values],
                                    ct->nvalues) < 0) {
                return _PyTRACE_NO_REF;
            }
        }
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Snap(&it, c->out, to_snap);
        while (_PyTraceUses_Next(&it, &u)) {
            *u.at = c->to[_PyTraceRw_Resolve(p, u.value)];
        }
        /* A home whose value was replaced takes the action of its new value */
        const _PyTraceSnap *t = &c->out->snaps[to_snap];
        for (uint32_t h = 0; h < t->nhomes; h++) {
            _PyTraceHome *home = &c->out->homes[t->homes + h];
            if (home->restore != _PyTRACE_RESTORE_KEEP) {
                home->restore = _PyTraceIR_RestoreOf(c->out, home->value);
            }
        }
        c->snap_to[snap] = to_snap;
    }
    proto.snap = snap == _PyTRACE_NO_SNAP ? _PyTRACE_NO_SNAP : c->snap_to[snap];
    c->out->loc = loc;
    return _PyTraceIR_Emit(c->out, &proto, nargs);
}

_PyTraceIR *
_PyTraceRw_Commit(_PyTracePass *p)
{
    const _PyTraceIR *ir = p->ir;
    uint32_t n = p->n, total = p->n + p->ninserts;
    const inserted *ins = p->inserts;
    committer c = {.p = p};
    c.out = _PyTraceIR_New(ir->kernel);
    c.to = PyMem_RawMalloc((total + 1) * sizeof(_PyTraceRef));
    c.snap_to = PyMem_RawMalloc((ir->nsnaps + 1) * sizeof(uint16_t));
    uint32_t most = 1;
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        most = ir->snaps[i].nreleases > most ? ir->snaps[i].nreleases : most;
    }
    c.releases = PyMem_RawMalloc(most * sizeof(_PyTraceRef));
    /* The inserts by position, in the order they were made: order[] lists
     * them, insert_at[k] is where those before k start */
    uint32_t *insert_at = PyMem_RawCalloc(n + 2, sizeof(uint32_t));
    uint32_t *order = PyMem_RawMalloc((p->ninserts + 1) * sizeof(uint32_t));
    _PyTraceRef *next = PyMem_RawMalloc((n + 1) * sizeof(_PyTraceRef));
    if (c.out == NULL || c.to == NULL || c.snap_to == NULL || c.releases == NULL ||
        insert_at == NULL || order == NULL || next == NULL) {
        goto fail;
    }
    memset(c.snap_to, 0xFF, (ir->nsnaps + 1) * sizeof(uint16_t));
    for (uint32_t i = 0; i < ir->ncodes; i++) {
        if (_PyTraceIR_Code(c.out, ir->codes[i]) < 0) {
            goto fail;
        }
    }
    for (uint32_t v = 0; v < total; v++) {
        c.to[v] = _PyTRACE_NO_REF;
    }
    for (uint32_t i = 0; i < p->ninserts; i++) {
        insert_at[ins[i].at + 1]++;
    }
    for (uint32_t k = 0; k <= n; k++) {
        insert_at[k + 1] += insert_at[k];
    }
    for (uint32_t i = 0; i < p->ninserts; i++) {
        order[insert_at[ins[i].at]++] = i;
    }
    for (uint32_t k = n + 1; k > 0; k--) {
        insert_at[k] = insert_at[k - 1];
    }
    insert_at[0] = 0;
    for (uint32_t k = 0; k <= n; k++) {
        for (uint32_t j = insert_at[k]; j < insert_at[k + 1]; j++) {
            const inserted *in = &ins[order[j]];
            uint32_t loc = ir->locs != NULL && k < n ? ir->locs[k] : 0;
            c.to[n + order[j]] = commit_ins(&c, in->proto, in->args, in->proto.snap, loc);
            if (c.to[n + order[j]] == _PyTRACE_NO_REF) {
                goto fail;
            }
        }
        if (k == n || p->erased[k]) {
            continue;
        }
        const _PyTraceIns *src = &ir->ins[k];
        c.to[k] = commit_ins(&c, *src, _PyTraceIR_Args(ir, src), p->snap_of[k],
                             ir->locs != NULL ? ir->locs[k] : 0);
        if (c.to[k] == _PyTRACE_NO_REF) {
            goto fail;
        }
    }
    _PyTraceIR *out = c.out;
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        if (c.to[k] != _PyTRACE_NO_REF && ir->ins[k].op == _PyTRACE_OP_trace_Phi) {
            _PyTraceRef back = _PyTraceRw_Resolve(p, _PyTraceIR_Args(ir, &ir->ins[k])[1]);
            out->operands[out->ins[c.to[k]].args + 1] = c.to[back];
        }
    }
    /* next[k]: where instruction k, or the first kept one after it, went */
    next[n] = out->nins;
    for (uint32_t k = n; k-- > 0;) {
        next[k] = c.to[k] != _PyTRACE_NO_REF ? c.to[k] : next[k + 1];
    }
    for (uint32_t i = 0; i < ir->nelided; i++) {
        const _PyTraceElided *e = &ir->elided[i];
        _PyTraceRef cond = _PyTraceRw_Resolve(p, e->cond);
        if (cond >= total || c.to[cond] == _PyTRACE_NO_REF) {
            continue;
        }
        if (out->error || grow1((void **)&out->elided, &out->elided_cap, out->nelided,
                                sizeof(_PyTraceElided)) < 0) {
            goto fail;
        }
        out->elided[out->nelided++] = (_PyTraceElided){
            next[e->at < n ? e->at : n], c.to[cond], e->want};
    }
    if (out->error) {
        goto fail;
    }
    out->opt = ir->opt;
    PyMem_RawFree(c.to);
    PyMem_RawFree(c.snap_to);
    PyMem_RawFree(c.releases);
    PyMem_RawFree(insert_at);
    PyMem_RawFree(order);
    PyMem_RawFree(next);
    return out;
fail:
    _PyTraceIR_Free(c.out);
    PyMem_RawFree(c.to);
    PyMem_RawFree(c.snap_to);
    PyMem_RawFree(c.releases);
    PyMem_RawFree(insert_at);
    PyMem_RawFree(order);
    PyMem_RawFree(next);
    return NULL;
}

#endif  /* _PY_JIT_SUPPORTED */
