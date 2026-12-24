/*
 * Whole-trace pass rewriter (_PyTracePass_Begin, _PyTraceRw_*), lazy
 * analysis dispatch (_PyTracePass_{Roots,Facts,Writes,DefUse}), and
 * compaction commit (_PyTraceRw_Commit).
 *
 * Keeps _PyJitIR immutable during a pass while recording substitutions,
 * erasures, snapshot sharing, and pre-insertions in side tables, and keeps
 * _PyTracePass_UsesOf() consistent across Replace and Erase until pass.c
 * commits edits in one linear pass. Individual pass logic and pipeline order
 * live in pass.c and sibling passes/ files.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_rewrite.h"
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* An instruction InsertBefore() placed before instruction at */
typedef struct {
    uint32_t at;
    _PyJitIns proto;
    _PyJitRef args[_PyJIT_MAX_ARGS + 2];
} inserted;

int
_PyTracePass_Begin(_PyTracePass *p, const _PyJitIR *ir, unsigned mask,
                   _PyTraceOptStats *stats)
{
    uint32_t n = ir->nins;
    memset(p, 0, sizeof(*p));
    p->ir = ir;
    p->n = n;
    p->loop = UINT32_MAX;
    p->mask = mask;
    p->stats = stats;
    _PyJitZone *zone = ir->zone;
    p->subst = _PyJitZone_Alloc(zone, (n + 1) * sizeof(_PyJitRef));
    p->erased = _PyJitZone_Alloc(zone, n + 1);
    p->snap_of = _PyJitZone_Alloc(zone, (n + 1) * sizeof(uint16_t));
    p->members = _PyJitZone_Alloc(zone, (n + 1) * sizeof(_PyJitRef));
    p->members_next = _PyJitZone_Alloc(zone, (n + 1) * sizeof(_PyJitRef));
    p->members_tail = _PyJitZone_Alloc(zone, (n + 1) * sizeof(_PyJitRef));
    if (p->subst == NULL || p->erased == NULL || p->snap_of == NULL || p->members == NULL ||
        p->members_next == NULL || p->members_tail == NULL) {
        return -1;
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        p->subst[k] = (_PyJitRef)k;
        p->snap_of[k] = ir->ins[k].snap;
        p->members[k] = p->members_tail[k] = (_PyJitRef)k;
        p->members_next[k] = _PyJIT_NO_REF;
        if (ir->ins[k].op == _PyJIT_OP_trace_Loop) {
            p->loop = k;
        }
    }
    return 0;
}

/* ---- Analyses on request ---- */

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

const _PyJitFacts *
_PyTracePass_Facts(_PyTracePass *p)
{
    if (!(p->built & _PyTRACE_AN_FACTS)) {
        if (_PyJitFacts_Build(&p->facts, p->ir) < 0) {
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
_PyTracePass_UsesOf(_PyTracePass *p, _PyTraceUsesOf *it, _PyJitRef v)
{
    it->p = p;
    it->v = v < p->n ? p->members[v] : _PyJIT_NO_REF;
    it->i = it->end = 0;
    if (it->v != _PyJIT_NO_REF) {
        it->i = p->uses.start[it->v];
        it->end = p->uses.start[it->v + 1];
    }
}

int
_PyTracePass_NextUse(_PyTraceUsesOf *it, _PyTraceUseOf *u)
{
    const _PyTracePass *p = it->p;
    for (;;) {
        if (it->v == _PyJIT_NO_REF) {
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
        if (it->v != _PyJIT_NO_REF) {
            it->i = p->uses.start[it->v];
            it->end = p->uses.start[it->v + 1];
        }
    }
}

/* ---- Edits ---- */

void
_PyTraceRw_Replace(_PyTracePass *p, _PyJitRef old, _PyJitRef new_value)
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

_PyJitRef
_PyTraceRw_InsertBefore(_PyTracePass *p, uint32_t k, const _PyJitIns *proto,
                        const _PyJitRef *args)
{
    _PyTrace_Work.edits++;
    if (p->n + p->ninserts + 1 >= _PyJIT_MAX_INS || proto->nargs > _PyJIT_MAX_ARGS + 2) {
        return _PyJIT_NO_REF;
    }
    if (p->ninserts == p->inserts_cap) {
        uint32_t cap = p->inserts_cap ? p->inserts_cap * 2 : 16;
        void *more = _PyJitZone_Grow(p->ir->zone, p->inserts,
                                       (size_t)p->inserts_cap * sizeof(inserted),
                                       (size_t)cap * sizeof(inserted));
        if (more == NULL) {
            return _PyJIT_NO_REF;
        }
        p->inserts = more;
        p->inserts_cap = cap;
    }
    inserted *in = &((inserted *)p->inserts)[p->ninserts];
    in->at = k;
    in->proto = *proto;
    memcpy(in->args, args, proto->nargs * sizeof(_PyJitRef));
    p->edited = 1;
    return (_PyJitRef)(p->n + p->ninserts++);
}

/* ---- The commit ---- */

/* A release of a value that a pass replaced is a count the trace no longer
 * takes: the substitute is a borrow or uncounted */
static int
keeps_release(const _PyTracePass *p, _PyJitRef v)
{
    return _PyTraceRw_Resolve(p, v) == v;
}

typedef struct {
    const _PyTracePass *p;
    JitIRCopy cp;
    _PyJitRef *ins_to;        // where each inserted value (n + i) went
    uint16_t *snap_to;        // where each snapshot went
    _PyJitRef *releases;      // scratch
} committer;

static inline _PyJitRef
resolve_mapped(const committer *c, _PyJitRef v)
{
    _PyJitRef r = _PyTraceRw_Resolve(c->p, v);
    if (r < c->p->n) {
        return c->cp.map.values[r];
    }
    uint32_t idx = (uint32_t)r - c->p->n;
    return idx < c->p->ninserts ? c->ins_to[idx] : _PyJIT_NO_REF;
}

/* Instruction proto with operands args (values of p's trace) into c->cp.out:
 * its operands, keeper, snapshot, and loc mapped via JitIRCopy */
static _PyJitRef
commit_ins(committer *c, _PyJitIns proto, const _PyJitRef *args, uint16_t snap,
           JitLocId loc)
{
    const _PyTracePass *p = c->p;
    const _PyJitIR *ir = p->ir;
    _PyJitIR *out = c->cp.out;
    _PyJitRef nargs[_PyJIT_MAX_ARGS + 2];
    for (int i = 0; i < proto.nargs; i++) {
        /* A phi's backedge value is set when the loop is done */
        int back = proto.op == _PyJIT_OP_core_Phi && i == 1;
        nargs[i] = back ? 0 : resolve_mapped(c, args[i]);
    }
    if (proto.keeper != _PyJIT_NO_REF) {
        proto.keeper = resolve_mapped(c, proto.keeper);
    }
    if (snap != _PyJIT_NO_SNAP && c->snap_to[snap] == _PyJIT_NO_SNAP) {
        /* The snapshot as it was, less the releases of replaced values,
         * then each of its references mapped */
        const _PyJitSnap *s = &ir->snaps[snap];
        uint32_t nreleases = 0;
        uint32_t npre = 0;
        for (uint32_t r = 0; r < s->nreleases; r++) {
            _PyJitRef v = ir->releases[s->releases + r];
            if (keeps_release(p, v)) {
                c->releases[nreleases++] = v;
                if (r < s->npre_releases) {
                    npre++;
                }
            }
        }
        uint16_t to_snap = _PyJitIR_Snapshot(out, s->kind, s->word, s->raise_entry,
                                               &ir->frames[s->frames], s->nframes,
                                               &ir->homes[s->homes], s->nhomes,
                                               c->releases, nreleases);
        if (to_snap == _PyJIT_NO_SNAP) {
            return _PyJIT_NO_REF;
        }
        out->snaps[to_snap].npre_releases = (uint16_t)npre;
        if (s->kind == _PyJIT_SNAP_CONT) {
            const _PyTraceCont *ct = &ir->conts[s->cont];
            if (_PyJitIR_Continue(out, to_snap, ct, &ir->cont_values[ct->values],
                                    ct->nvalues) < 0) {
                return _PyJIT_NO_REF;
            }
        }
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Snap(&it, out, to_snap);
        while (_PyTraceUses_Next(&it, &u)) {
            *u.at = resolve_mapped(c, u.value);
        }
        /* A home whose value was replaced takes the action of its new
         * value; an owner that stands for a cancelled duplicate keeps its
         * count where it is, so the home is stored counted */
        const _PyJitSnap *t = &out->snaps[to_snap];
        for (uint32_t h = 0; h < t->nhomes; h++) {
            _PyJitHome *home = &out->homes[t->homes + h];
            const _PyJitHome *was = &ir->homes[s->homes + h];
            if (home->restore == _PyJIT_RESTORE_KEEP) {
                continue;
            }
            home->restore = _PyJitIR_RestoreOf(out, home->value);
            if (home->restore == _PyJIT_RESTORE_STORE &&
                (was->restore == _PyJIT_RESTORE_DUP ||
                 _PyTraceRw_Resolve(p, was->value) != was->value) &&
                out->ins[home->value].own == _PyJIT_OWN_OWNED) {
                home->restore = _PyJIT_RESTORE_DUP;
            }
        }
        c->snap_to[snap] = to_snap;
    }
    proto.snap = snap == _PyJIT_NO_SNAP ? _PyJIT_NO_SNAP : c->snap_to[snap];
    return _PyJitIRCopy_Emit(&c->cp, loc, &proto, nargs);
}

_PyJitIR *
_PyTraceRw_Commit(_PyTracePass *p)
{
    const _PyJitIR *ir = p->ir;
    uint32_t n = p->n, total = p->n + p->ninserts;
    const inserted *ins = p->inserts;
    committer c = {.p = p};
    _PyJitZone *zone = ir->zone;
    if (_PyJitIRCopy_Begin(&c.cp, zone, ir) < 0) {
        return NULL;
    }
    c.ins_to = _PyJitZone_Alloc(zone, (p->ninserts + 1) * sizeof(_PyJitRef));
    c.snap_to = _PyJitZone_Alloc(zone, (ir->nsnaps + 1) * sizeof(uint16_t));
    uint32_t most = 1;
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        most = ir->snaps[i].nreleases > most ? ir->snaps[i].nreleases : most;
    }
    c.releases = _PyJitZone_Alloc(zone, most * sizeof(_PyJitRef));
    /* The inserts by position, in the order they were made: order[] lists
     * them, insert_at[k] is where those before k start */
    uint32_t *insert_at = _PyJitZone_Alloc(zone, (n + 2) * sizeof(uint32_t));
    uint32_t *order = _PyJitZone_Alloc(zone, (p->ninserts + 1) * sizeof(uint32_t));
    _PyJitRef *next = _PyJitZone_Alloc(zone, (n + 1) * sizeof(_PyJitRef));
    if (c.ins_to == NULL || c.snap_to == NULL || c.releases == NULL ||
        insert_at == NULL || order == NULL || next == NULL) {
        return NULL;
    }
    memset(c.snap_to, 0xFF, (ir->nsnaps + 1) * sizeof(uint16_t));
    for (uint32_t i = 0; i < p->ninserts; i++) {
        c.ins_to[i] = _PyJIT_NO_REF;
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
            JitLocId loc = (ir->locs != NULL && n > 0)
                ? ir->locs[k < n ? k : n - 1] : JIT_LOC_NONE;
            c.ins_to[order[j]] = commit_ins(&c, in->proto, in->args, in->proto.snap, loc);
            if (c.ins_to[order[j]] == _PyJIT_NO_REF) {
                return NULL;
            }
        }
        if (k == n) {
            continue;
        }
        if (p->erased[k]) {
            _PyJitRef resolved = _PyTraceRw_Resolve(p, (_PyJitRef)k);
            if (resolved != k) {
                _PyJitIRCopy_Alias(&c.cp, k, resolve_mapped(&c, resolved));
            }
            continue;
        }
        const _PyJitIns *src = &ir->ins[k];
        JitLocId loc = ir->locs != NULL ? ir->locs[k] : JIT_LOC_NONE;
        _PyJitRef nr = commit_ins(&c, *src, _PyJitIR_Operands(ir, src),
                                  p->snap_of[k], loc);
        if (nr == _PyJIT_NO_REF) {
            return NULL;
        }
        c.cp.map.values[k] = nr;
        c.cp.map.positions[k] = (uint32_t)nr;
    }
    _PyJitIR *out = _PyJitIRCopy_Commit(&c.cp);
    if (out == NULL) {
        return NULL;
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        if (c.cp.map.positions[k] != JIT_POS_ERASED &&
            ir->ins[k].op == _PyJIT_OP_core_Phi)
        {
            _PyJitRef back = resolve_mapped(&c, _PyJitV_core_Phi_of(ir, k).back);
            _PyJitIR_SetPhiBack(out, (_PyJitRef)c.cp.map.positions[k], back);
        }
    }
    /* next[k]: where instruction k, or the first kept one after it, went */
    next[n] = out->nins;
    for (uint32_t k = n; k-- > 0;) {
        next[k] = c.cp.map.positions[k] != JIT_POS_ERASED
            ? (_PyJitRef)c.cp.map.positions[k] : next[k + 1];
    }
    for (uint32_t i = 0; i < ir->nelided; i++) {
        const _PyTraceElided *e = &ir->elided[i];
        _PyJitRef cond = _PyTraceRw_Resolve(p, e->cond);
        _PyJitRef mapped_cond = cond < total ? resolve_mapped(&c, cond) : _PyJIT_NO_REF;
        if (mapped_cond == _PyJIT_NO_REF) {
            continue;
        }
        if (out->error || _PyJitZone_Reserve(zone, (void **)&out->elided, &out->elided_cap,
                                         out->nelided, 1, sizeof(_PyTraceElided)) < 0) {
            return NULL;
        }
        out->elided[out->nelided++] = (_PyTraceElided){
            next[e->at < n ? e->at : n], mapped_cond, e->want};
    }
    /* A witness follows its row's physical position; a removed row needs none. */
    for (uint32_t i = 0; i < ir->ndeps; i++) {
        const _PyTraceDep *d = &ir->deps[i];
        if (d->at >= n || c.cp.map.positions[d->at] == JIT_POS_ERASED) {
            continue;
        }
        _PyJitRef by = d->by < total ? resolve_mapped(&c, d->by) : _PyJIT_NO_REF;
        if (_PyJitIR_Depend(out, c.cp.map.positions[d->at], by, d->want) < 0) {
            return NULL;
        }
    }
    if (out->error) {
        return NULL;
    }
    return out;
}

#endif  /* _PY_JIT_SUPPORTED */
