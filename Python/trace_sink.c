/* Allocation sinking, a whole-trace pass: an object that a trace allocates
   and that nothing sees but its own field stores, its field loads and the
   close that spends it is never built.  `for i, x in enumerate(a_list)`
   allocates the pair that the next word unpacks and closes; with the pass
   the loop makes no tuple.

   An allocation is any instruction whose table entry is fresh (an
   obj.Allocate of a layout that names its allocator), so the pass knows no
   layout.  Its uses are followed through the views of the object
   (val.AsObject, obj.AddressAt of a constant).  They may be:

   - obj.InitField: the stores are the object's whole state, recorded with
     their byte offsets (_PyTraceVirtual);
   - obj.LoadField of a field, borrowed: it is the value stored at its
     offset, or, for the field that the allocator sets from its size
     operand, that operand;
   - a collector link writer of the layout (obj.TupleTrack), which has
     nothing to link once the object is gone;
   - the one own.Close that takes the owner.

   Any other use, such as a snapshot that holds the object, a call that
   takes it, a phi or a load that takes an owner, is an escape: the object
   stays.  The stage-4 materialization at exits turns a snapshot's use into
   a rebuild from stores[] (pycore_jit_pass.h) instead of an escape.

   The loads become the stored values.  The close, which ended the owner of
   each item the object held, becomes a close of each item that is not
   uncounted, where it stood, so every owner ends where it did.  The
   allocator's own failure (MemoryError) is gone with it.

   Requires FACTS and USES; each use of each allocation is visited once, so
   the pass is linear in the trace.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_jit_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* The collector link writers that a sunk object takes with it: rows whose
 * only effect is on the links of their one operand */
static int
is_link_writer(uint16_t op)
{
    return op == _PyJIT_OP_obj_TupleTrack;
}

static int
add_view(_PyTraceVirtual *v, _PyJitRef ref, int64_t offset)
{
    if (v->nviews == _PyTRACE_VIRTUAL_MAX_VIEWS) {
        return 0;
    }
    v->view[v->nviews] = ref;
    v->view_offset[v->nviews++] = offset;
    return 1;
}

/* The byte offset of the direct member reached by heap access ma relative
 * to an object view at offset: -1 for indexed, pointed, or address-only ops */
static int64_t
access_offset(const _PyJitIns *ins, const _PyJitMemAccess *ma, int64_t offset)
{
    if (ma->index != _PyJIT_NO_REF) {
        return -1;
    }
    if (ma->kind == _PyJIT_MEMKIND_RAW) {
        return offset + ma->offset;
    }
    const _PyJitFieldInfo *f = &_PyJit_Fields[ma->field];
    if (f->shape == _PyJIT_SHAPE_SCALAR && ins->imm == -1) {
        return offset + ma->offset;
    }
    if (f->shape == _PyJIT_SHAPE_INLINE && ins->imm >= 0) {
        return offset + ma->offset;
    }
    return -1;
}

/* One use of view i: whether the object stays virtual */
static int
visit_use(_PyTracePass *p, _PyTraceVirtual *v, uint32_t i, const _PyTraceUseOf *u)
{
    const _PyJitIR *ir = p->ir;
    const _PyJitIns *ins = &ir->ins[u->ins];
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    _PyJitRef view = v->view[i];
    if (u->role == _PyTRACE_USE_KEEPER) {
        /* A heap load of the object keeps its word by the object */
        return _PyJitOp_IsHeapLoad(ins->op);
    }
    if (u->role != _PyTRACE_USE_ARG) {
        return 0;
    }
    int64_t offset = v->view_offset[i];
    _PyJitMemAccess ma;
    if (_PyJitIR_MemAccess(ir, (_PyJitRef)u->ins, &ma)) {
        if (ma.role == _PyJIT_MEM_INIT) {
            if (ma.index != _PyJIT_NO_REF ||
                _PyTraceRw_Resolve(p, ma.base) != view ||
                _PyTraceRw_Resolve(p, ma.value) == view ||
                v->nstores == _PyTRACE_VIRTUAL_MAX_STORES) {
                return 0;
            }
            int64_t at = access_offset(ins, &ma, offset);
            if (at < 0) {
                return 0;
            }
            v->stores[v->nstores++] = (_PyTraceVirtualStore){
                u->ins, at, ma.field, _PyTraceRw_Resolve(p, ma.value)};
            return 1;
        }
        if (ma.role == _PyJIT_MEM_LOAD) {
            if (ma.index != _PyJIT_NO_REF || ma.owned ||
                v->nloads == _PyTRACE_VIRTUAL_MAX_LOADS) {
                return 0;
            }
            v->loads[v->nloads] = u->ins;
            v->load_offset[v->nloads++] = access_offset(ins, &ma, offset);
            return 1;
        }
        return 0;
    }
    switch (ins->op) {
        case _PyJIT_OP_val_AsObject:
            return add_view(v, (_PyJitRef)u->ins, offset);
        case _PyJIT_OP_obj_AddressAt: {
            _PyJitRef at = _PyTraceRw_Resolve(p, args[1]);
            if (_PyTraceRw_Resolve(p, args[0]) != view || at == view ||
                ir->ins[at].op != _PyJIT_OP_trace_Const) {
                return 0;
            }
            return add_view(v, (_PyJitRef)u->ins,
                            offset + _PyJitV_trace_Const_of(ir, at).value);
        }
        case _PyJIT_OP_own_Close:
            if (i != 0 || !u->takes || v->close != UINT32_MAX) {
                return 0;
            }
            v->close = u->ins;
            return 1;
        default:
            if (is_link_writer(ins->op) && ins->nargs == 1 && v->nlinks < 4 &&
                _PyTraceRw_Resolve(p, args[0]) == view) {
                v->links[v->nlinks++] = u->ins;
                return 1;
            }
            return 0;
    }
}

/* The stored value that load k reads, or NO_REF: the one store at its
 * offset before it, or the operand the allocator set the field from */
static _PyJitRef
loaded_value(const _PyTracePass *p, const _PyTraceVirtual *v, uint32_t n)
{
    const _PyJitIR *ir = p->ir;
    const _PyJitIns *ld = &ir->ins[v->loads[n]];
    const _PyJitIns *alloc = &ir->ins[v->alloc];
    _PyJitMemAccess ma;
    if (!_PyJitIR_MemAccess(ir, (_PyJitRef)v->loads[n], &ma)) {
        return _PyJIT_NO_REF;
    }
    if (ma.kind == _PyJIT_MEMKIND_FIELD &&
        ma.field == _PyJit_Ops[alloc->op].sets && ld->imm == -1) {
        return _PyTraceRw_Resolve(p, _PyJitIR_Operands(ir, alloc)[0]);
    }
    if (v->load_offset[n] < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef found = _PyJIT_NO_REF;
    for (uint32_t i = 0; i < v->nstores; i++) {
        const _PyTraceVirtualStore *s = &v->stores[i];
        if (s->offset != v->load_offset[n]) {
            continue;
        }
        const _PyJitFieldInfo *sf = &_PyJit_Fields[s->field];
        if (found != _PyJIT_NO_REF || s->at > v->loads[n] ||
            sf->size != ma.width ||
            (ma.width < 8 && sf->is_signed != ma.is_signed)) {
            return _PyJIT_NO_REF;
        }
        found = s->value;
    }
    if (found == _PyJIT_NO_REF || ir->ins[found].rep != ld->rep) {
        return _PyJIT_NO_REF;
    }
    return found;
}

int
_PyTraceVirtual_Find(_PyTracePass *p, uint32_t alloc, _PyTraceVirtual *v)
{
    const _PyJitIR *ir = p->ir;
    const _PyJitIns *a = &ir->ins[alloc];
    if (!_PyJit_Ops[a->op].fresh || a->rep != _PyJIT_REP_WORD) {
        return 0;
    }
    *v = (_PyTraceVirtual){.alloc = alloc, .close = UINT32_MAX};
    add_view(v, (_PyJitRef)alloc, 0);
    for (uint32_t i = 0; i < v->nviews; i++) {
        _PyTraceUsesOf it;
        _PyTraceUseOf u;
        _PyTracePass_UsesOf(p, &it, v->view[i]);
        while (_PyTracePass_NextUse(&it, &u)) {
            if (!visit_use(p, v, i, &u)) {
                return 0;
            }
        }
    }
    if (v->close == UINT32_MAX) {
        return 0;
    }
    /* The object lives and dies on one side of the loop header */
    if (p->loop != UINT32_MAX && (alloc < p->loop) != (v->close < p->loop)) {
        return 0;
    }
    for (uint32_t n = 0; n < v->nloads; n++) {
        if (v->loads[n] > v->close || loaded_value(p, v, n) == _PyJIT_NO_REF) {
            return 0;
        }
    }
    return 1;
}

/* Remove the virtual object v: its loads are what was stored, its
 * allocation, views, stores and link writers go, and its close becomes a
 * close of each owner it held */
static int
sink(_PyTracePass *p, const _PyTraceVirtual *v)
{
    const _PyJitIR *ir = p->ir;
    const _PyJitFacts *facts = _PyTracePass_Facts(p);
    if (facts == NULL) {
        return -1;
    }
    for (uint32_t n = 0; n < v->nloads; n++) {
        _PyTraceRw_Replace(p, (_PyJitRef)v->loads[n], loaded_value(p, v, n));
        _PyTraceRw_Erase(p, v->loads[n]);
    }
    /* The owners that the object held, each closed where the object was */
    _PyJitIns close = ir->ins[v->close];
    for (uint32_t i = 0; i < v->nstores; i++) {
        const _PyTraceVirtualStore *s = &v->stores[i];
        const _PyJitIns *value = &ir->ins[s->value];
        if (!_PyJit_Fields[s->field].owned || value->rep != _PyJIT_REP_WORD ||
            _PyJitFacts_Uncounted(facts, s->value, v->close)) {
            continue;
        }
        close.nargs = 1;
        if (_PyTraceRw_InsertBefore(p, v->close, &close, &s->value) == _PyJIT_NO_REF) {
            return -1;
        }
    }
    for (uint32_t i = 0; i < v->nstores; i++) {
        _PyTraceRw_Erase(p, v->stores[i].at);
    }
    for (uint32_t i = 0; i < v->nlinks; i++) {
        _PyTraceRw_Erase(p, v->links[i]);
    }
    for (uint32_t i = v->nviews; i-- > 0;) {
        _PyTraceRw_Erase(p, v->view[i]);
    }
    _PyTraceRw_Erase(p, v->close);
    p->stats->sunk++;
    return 0;
}

/* Resolve a test operand through any pending replacements and own.Dup wrappers
 * (which refcount has not removed yet when sink runs), setting *changed if
 * sinking replaced any value along the chain. */
static _PyJitRef
sunk_fact_arg(const _PyTracePass *p, _PyJitRef a, int *changed)
{
    const _PyJitIR *ir = p->ir;
    _PyJitRef r = _PyTraceRw_Resolve(p, a);
    if (r != a) {
        *changed = 1;
    }
    a = r;
    for (int depth = 0; depth < 8 && a < p->n && ir->ins[a].op == _PyJIT_OP_own_Dup; depth++) {
        _PyJitRef inner = _PyJitV_own_Dup_of(ir, a).value;
        r = _PyTraceRw_Resolve(p, inner);
        if (r != inner) {
            *changed = 1;
        }
        a = r;
    }
    return a;
}

/* Check whether pure test instruction `cond` is now proven true at `at` after
 * sinking replaced one or more of its load operands with their stored values. */
static int
sunk_test_proven(const _PyTracePass *p, const _PyJitFacts *facts, _PyJitRef cond,
                 uint32_t at)
{
    const _PyJitIR *ir = p->ir;
    const _PyJitIns *c = &ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[c->op];
    if (!info->pure || (info->ntests == 0 && info->nsufficient == 0)) {
        return 0;
    }
    const _PyJitRef *args = _PyJitIR_Operands(ir, c);
    int replaced = 0;
    for (int i = 0; i < c->nargs; i++) {
        (void)sunk_fact_arg(p, args[i], &replaced);
    }
    if (!replaced) {
        return 0;
    }
    if (info->ntests > 0 && info->tests_decide) {
        int all = 1;
        for (int i = 0; i < info->ntests && all; i++) {
            if (info->tests[i].arg >= c->nargs) {
                all = 0;
                break;
            }
            int dummy = 0;
            _PyJitRef a = sunk_fact_arg(p, args[info->tests[i].arg], &dummy);
            all = _PyJitFacts_Decide(facts, info->tests[i].fact, info->tests[i].type,
                                       a, at) == 1;
        }
        if (all) {
            return 1;
        }
    }
    for (int i = 0; i < info->nsufficient;) {
        int set = info->sufficient[i].set, holds = 1;
        for (; i < info->nsufficient && info->sufficient[i].set == set; i++) {
            if (info->sufficient[i].arg >= c->nargs) {
                holds = 0;
                continue;
            }
            int dummy = 0;
            _PyJitRef a = sunk_fact_arg(p, args[info->sufficient[i].arg], &dummy);
            for (int b = 0; b < _PyTRACE_FACT_COUNT && holds; b++) {
                if (info->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) {
                    holds = _PyJitFacts_Decide(facts, b, NULL, a, at) == 1;
                }
            }
        }
        if (holds) {
            return 1;
        }
    }
    return 0;
}

/* Drop guards whose pure test is now proven true by the values that sinking
 * forwarded (e.g., val.BothInlineInt on a sunk val.FromInlineInt from
 * enumerate()).  Skips any condition referenced by elided guards or witnesses. */
static int
elide_sunk_guards(_PyTracePass *p)
{
    const _PyJitIR *ir = p->ir;
    const _PyJitFacts *facts = _PyTracePass_Facts(p);
    uint8_t *pinned = _PyJitZone_Alloc(ir->zone, p->n + 1);
    if (pinned == NULL) {
        return -1;
    }
    memset(pinned, 0, p->n + 1);
    for (uint32_t i = 0; i < ir->nelided; i++) {
        if (ir->elided[i].cond < p->n) {
            pinned[ir->elided[i].cond] = 1;
        }
    }
    for (uint32_t i = 0; i < ir->ndeps; i++) {
        if (ir->deps[i].by < p->n) {
            pinned[ir->deps[i].by] = 1;
        }
    }
    _PyTracePass_ForIns(p, k) {
        if (p->erased[k] || ir->ins[k].op != _PyJIT_OP_trace_Guard) {
            continue;
        }
        _PyJitRef cond = _PyTraceRw_Resolve(p, _PyJitV_trace_Guard_of(ir, k).cond);
        if (cond < p->n && !p->erased[cond] && !pinned[cond] &&
            sunk_test_proven(p, facts, cond, k)) {
            _PyTraceRw_Erase(p, k);
            p->stats->guards_elided++;
        }
    }
    return 0;
}

/* Seed reach[] with the operands of elided guard `cond` that are NOT direct
 * operands of `at`, matching trace_verify.c's elided_reads() stopping rule. */
static void
mark_elided_roots(const _PyJitIR *ir, uint8_t *reach, uint32_t at, _PyJitRef cond, uint32_t n)
{
    if (cond >= n) {
        return;
    }
    const _PyJitRef *at_args = at < n ? _PyJitIR_Operands(ir, &ir->ins[at]) : NULL;
    int at_nargs = at < n ? ir->ins[at].nargs : 0;
    for (int j = 0; j < at_nargs; j++) {
        if (at_args[j] == cond) {
            return;
        }
    }
    const _PyJitIns *c = &ir->ins[cond];
    if (_PyJitOp_IsHeapLoad(c->op)) {
        reach[cond] = 1;
        return;
    }
    if (_PyJitIR_ElidedWalkStop(c)) {
        return;
    }
    const _PyJitRef *c_args = _PyJitIR_Operands(ir, c);
    for (int i = 0; i < c->nargs; i++) {
        _PyJitRef a = c_args[i];
        if (a >= n) {
            continue;
        }
        int stopped = 0;
        for (int j = 0; j < at_nargs; j++) {
            if (at_args[j] == a) {
                stopped = 1;
                break;
            }
        }
        if (!stopped) {
            reach[a] = 1;
        }
    }
}

/* Whether pure condition `cond` in ir->elided has no live uses (dead, as DCE
 * would erase it) and is not a witness in ir->deps. */
static int
is_dead_elided_cond(_PyTracePass *p, _PyJitRef cond, const uint8_t *is_dep)
{
    const _PyJitIR *ir = p->ir;
    if (cond >= p->n || p->erased[cond] || is_dep[cond]) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (!info->pure || info->ncases > 1 || ins->snap != _PyJIT_NO_SNAP) {
        return 0;
    }
    _PyTraceUsesOf it;
    _PyTraceUseOf u;
    _PyTracePass_UsesOf(p, &it, cond);
    return !_PyTracePass_NextUse(&it, &u);
}

/* Linear O(n) precomputation for elided-guard safety:
 * - elided_reach[x]: 1 if any live ir->elided or ir->deps check walks to x.
 * - dirty_load[x]: 1 if x walks to an obj.LoadField of a field written later
 *   (or written in the loop body when x is before the loop).
 * Replacing a load reachable from an elided guard with a dirty_load value
 * would cause trace_verify.c's check_elided() to see that write. */
static int
build_elided_safety(_PyTracePass *p, uint8_t **elided_reach_out, uint8_t **dirty_load_out,
                    uint8_t **is_dep_out)
{
    const _PyJitIR *ir = p->ir;
    *elided_reach_out = NULL;
    *dirty_load_out = NULL;
    *is_dep_out = NULL;
    if (ir->nelided == 0 && ir->ndeps == 0) {
        return 0;
    }
    uint32_t n = p->n;
    uint8_t *reach = _PyJitZone_Alloc(ir->zone, n + 1);
    uint8_t *dirty = _PyJitZone_Alloc(ir->zone, n + 1);
    uint8_t *is_dep = _PyJitZone_Alloc(ir->zone, n + 1);
    if (reach == NULL || dirty == NULL || is_dep == NULL) {
        return -1;
    }
    memset(reach, 0, n + 1);
    memset(dirty, 0, n + 1);
    memset(is_dep, 0, n + 1);
    for (uint32_t i = 0; i < ir->ndeps; i++) {
        if (ir->deps[i].by < n) {
            is_dep[ir->deps[i].by] = 1;
        }
        mark_elided_roots(ir, reach, ir->deps[i].at, ir->deps[i].by, n);
    }
    for (uint32_t i = 0; i < ir->nelided; i++) {
        if (!is_dead_elided_cond(p, ir->elided[i].cond, is_dep)) {
            mark_elided_roots(ir, reach, ir->elided[i].at, ir->elided[i].cond, n);
        }
    }
    for (uint32_t x = n; x-- > 0; ) {
        if (!reach[x]) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[x];
        if (_PyJitIR_ElidedWalkStop(ins)) {
            continue;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] < x) {
                reach[args[i]] = 1;
            }
        }
    }
    uint32_t last_write[_PyJIT_FIELD_COUNT] = {0};
    uint32_t last_reentry = 0;
    uint32_t last_any = 0;
    for (uint32_t x = 0; x < n; x++) {
        const _PyJitIns *ins = &ir->ins[x];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, (_PyJitRef)x, &ma) && ma.role >= _PyJIT_MEM_STORE) {
            if (ma.kind == _PyJIT_MEMKIND_FIELD) {
                last_write[ma.field] = x + 1;
                last_any = x + 1;
            }
            else if (ma.base >= n || ir->ins[ma.base].op != _PyJIT_OP_trace_Slot) {
                last_reentry = x + 1;
                last_any = x + 1;
            }
        }
        else if (info->reentry == _PyJIT_REENTRY_PYTHON) {
            last_reentry = x + 1;
            last_any = x + 1;
        }
        else if (info->effects) {
            for (int f = 0; f < _PyJIT_FIELD_COUNT; f++) {
                if ((info->writes[f >> 6] & (UINT64_C(1) << (f & 63))) &&
                    !_PyJitField_IsImmutable((uint16_t)f)) {
                    last_write[f] = x + 1;
                    last_any = x + 1;
                }
            }
        }
    }
    for (uint32_t x = 0; x < n; x++) {
        const _PyJitIns *ins = &ir->ins[x];
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, (_PyJitRef)x, &ma) && ma.role == _PyJIT_MEM_LOAD) {
            uint32_t lw;
            if (ma.kind == _PyJIT_MEMKIND_FIELD) {
                if (_PyJitField_IsImmutable(ma.field)) {
                    lw = last_write[ma.field];
                }
                else {
                    lw = last_write[ma.field] > last_reentry
                        ? last_write[ma.field]
                        : last_reentry;
                }
            }
            else {
                lw = (ma.base < n && ir->ins[ma.base].op == _PyJIT_OP_trace_Slot)
                    ? 0
                    : last_any;
            }
            if (lw > x + 1 || (p->loop != UINT32_MAX && x < p->loop && lw > p->loop)) {
                dirty[x] = 1;
            }
            continue;
        }
        if (_PyJitIR_ElidedWalkStop(ins)) {
            continue;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] < x && dirty[args[i]]) {
                dirty[x] = 1;
                break;
            }
        }
    }
    *elided_reach_out = reach;
    *dirty_load_out = dirty;
    *is_dep_out = is_dep;
    return 0;
}

static int
sink_breaks_elided(const _PyTracePass *p, const _PyTraceVirtual *v,
                   const uint8_t *elided_reach, const uint8_t *dirty_load)
{
    if (elided_reach == NULL) {
        return 0;
    }
    for (uint32_t i = 0; i < v->nloads; i++) {
        uint32_t ld = v->loads[i];
        if (ld >= p->n || !elided_reach[ld]) {
            continue;
        }
        _PyJitRef val = loaded_value(p, v, i);
        if (val < p->n && dirty_load[val]) {
            return 1;
        }
    }
    return 0;
}

int
_PyTracePass_Sink(_PyTracePass *p)
{
    const _PyJitIR *ir = p->ir;
    if (_PyTracePass_DefUse(p) == NULL || _PyTracePass_Facts(p) == NULL) {
        return -1;
    }
    uint8_t *elided_reach = NULL;
    uint8_t *dirty_load = NULL;
    uint8_t *is_dep = NULL;
    if (build_elided_safety(p, &elided_reach, &dirty_load, &is_dep) < 0) {
        return -1;
    }
    _PyTracePass_ForIns(p, k) {
        if (p->erased[k] || !_PyJit_Ops[ir->ins[k].op].fresh) {
            continue;
        }
        _PyTraceVirtual v;
        if (_PyTraceVirtual_Find(p, k, &v) &&
            !sink_breaks_elided(p, &v, elided_reach, dirty_load) &&
            sink(p, &v) < 0) {
            return -1;
        }
    }
    if (p->edited && is_dep != NULL) {
        /* Drop dead pure elided conditions now so commit drops their stale
         * ir->elided entries before assert-mode post-sink verification. */
        for (uint32_t i = 0; i < ir->nelided; i++) {
            _PyJitRef cond = ir->elided[i].cond;
            if (is_dead_elided_cond(p, cond, is_dep)) {
                _PyTraceRw_Erase(p, cond);
            }
        }
    }
    if (p->edited && (p->mask & _PyTRACE_PASS_GUARDS)) {
        return elide_sunk_guards(p);
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
