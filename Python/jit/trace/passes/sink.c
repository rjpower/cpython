/*
 * Allocation sinking (_PyTracePass_Sink, _PyTraceVirtual_Find) for
 * non-escaping fresh allocations in finished _PyJitIR, running before
 * refcount simplification (rc.c) in passes/pass.c using FACTS and USES.
 *
 * Tracks val.AsObject / obj.AddressAt views, field stores, non-owned loads,
 * GC link writers, and the closing own.Close. When an allocation never
 * escapes (including into exit snapshots or elided-guard dependencies),
 * forwards loads and dissolves the allocation, stores, links, and close
 * together. In non-kernel traces, when an allocation's only snapshot uses
 * lie in an effect-free window after a pre-word allocation snapshot, those
 * guards re-anchor to the allocation's pre-word snapshot (preserving any
 * live intermediate own.Dup owners as exit releases) so the temporary
 * allocation dissolves without losing exit reconstruction or tracebacks.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#define SINK_MAX_REANCHOR_GUARDS 64
#define SINK_MAX_EXTRA_RELEASES  32
#define SINK_MAX_VIRTUAL_DUPS    8

typedef struct {
    uint32_t guards[SINK_MAX_REANCHOR_GUARDS];
    uint8_t guard_kind[SINK_MAX_REANCHOR_GUARDS]; /* 1 = release-only, 2 = home (needs reanchor) */
    uint32_t nguards;
    uint32_t max_reanchor_guard;
    uint16_t alloc_snap;
    uint32_t vdups[SINK_MAX_VIRTUAL_DUPS];
    uint32_t vdup_closes[SINK_MAX_VIRTUAL_DUPS];
    uint32_t nvdups;
} sink_reanchor;

typedef struct {
    uint32_t at;
    _PyJitIns proto;
    _PyJitRef arg;
} sink_close_ins;

typedef struct {
    uint32_t guard;
    uint16_t base_snap;
    uint8_t where;              /* JitReleaseWhere */
    uint8_t has_replace;
    _PyJitRef replace;
    uint32_t nextra;
    _PyJitRef extra[SINK_MAX_EXTRA_RELEASES];
} sink_snap_override;

typedef struct {
    sink_close_ins *closes;
    uint32_t ncloses, closes_cap;
    sink_snap_override *overrides;
    uint32_t noverrides, overrides_cap;
    int32_t *guard_override;    /* guard ins index -> overrides[] index, or -1 */
} sink_plan;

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

static int
add_reanchor_guard(const _PyTracePass *p, const _PyTraceVirtual *v,
                   sink_reanchor *re, uint32_t ins_idx, uint8_t kind)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    const _PyJitIns *ins = &sp.ins[ins_idx];
    if (_PyJitIR_IsKernel(ir) || ins_idx <= v->alloc ||
        ins->op == _PyJIT_OP_trace_Flush)
    {
        return 0;
    }
    uint16_t gsnap = _PyJitRw_SnapOf(rw, ins_idx);
    if (gsnap == _PyJIT_NO_SNAP) {
        return 0;
    }
    if (kind == 2) {
        if (re->alloc_snap == _PyJIT_NO_SNAP) {
            return 0;
        }
        const _PyJitSnap *as = _PyJitIR_Snap(ir, re->alloc_snap);
        const _PyJitSnap *gs = _PyJitIR_Snap(ir, gsnap);
        if (as->kind != _PyJIT_SNAP_BEFORE ||
            as->nframes == 0 ||
            (gs->kind != _PyJIT_SNAP_BEFORE &&
             gs->kind != _PyJIT_SNAP_AT &&
             gs->kind != _PyJIT_SNAP_COMPLETE &&
             gs->kind != _PyJIT_SNAP_CONT))
        {
            return 0;
        }
    }
    for (uint32_t g = 0; g < re->nguards; g++) {
        if (re->guards[g] == ins_idx) {
            if (kind > re->guard_kind[g]) {
                re->guard_kind[g] = kind;
            }
            if (kind == 2 && ins_idx > re->max_reanchor_guard) {
                re->max_reanchor_guard = ins_idx;
            }
            return 1;
        }
    }
    if (re->nguards == SINK_MAX_REANCHOR_GUARDS) {
        return 0;
    }
    re->guards[re->nguards] = ins_idx;
    re->guard_kind[re->nguards] = kind;
    re->nguards++;
    if (kind == 2 && ins_idx > re->max_reanchor_guard) {
        re->max_reanchor_guard = ins_idx;
    }
    return 1;
}

/* One use of view i: whether the object stays virtual.  When re != NULL,
 * snapshot HOME/RELEASE uses of the allocation in non-kernel guards are
 * collected for effect-free pre-word snapshot re-anchoring validation. */
static int
visit_use(_PyTracePass *p, _PyTraceVirtual *v, sink_reanchor *re,
          uint32_t i, const _PyTraceUseOf *u)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    const _PyJitIns *ins = &sp.ins[u->ins];
    const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
    _PyJitRef view = v->view[i];
    if (u->role == _PyTRACE_USE_KEEPER) {
        /* A heap load of the object keeps its word by the object */
        return _PyJitOp_IsHeapLoad(ins->op);
    }
    if (re != NULL && i == 0 &&
        (u->role == _PyTRACE_USE_HOME || u->role == _PyTRACE_USE_RELEASE))
    {
        uint8_t kind = (u->role == _PyTRACE_USE_RELEASE) ? 1 : 2;
        return add_reanchor_guard(p, v, re, u->ins, kind);
    }
    if (u->role != _PyTRACE_USE_ARG) {
        return 0;
    }
    int64_t offset = v->view_offset[i];
    _PyJitMemAccess ma;
    if (_PyJitIR_MemAccess(ir, (_PyJitRef)u->ins, &ma)) {
        if (ma.role == _PyJIT_MEM_INIT) {
            if (ma.index != _PyJIT_NO_REF ||
                _PyJitRw_Resolve(rw, ma.base) != view ||
                _PyJitRw_Resolve(rw, ma.value) == view ||
                v->nstores == _PyTRACE_VIRTUAL_MAX_STORES) {
                return 0;
            }
            int64_t at = access_offset(ins, &ma, offset);
            if (at < 0) {
                return 0;
            }
            v->stores[v->nstores++] = (_PyTraceVirtualStore){
                u->ins, at, ma.field, _PyJitRw_Resolve(rw, ma.value)};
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
            _PyJitRef at = _PyJitRw_Resolve(rw, args[1]);
            if (_PyJitRw_Resolve(rw, args[0]) != view || at == view ||
                sp.ins[at].op != _PyJIT_OP_core_Const) {
                return 0;
            }
            return add_view(v, (_PyJitRef)u->ins,
                            offset + _PyJitV_core_Const_sp(sp, at).value);
        }
        case _PyJIT_OP_own_Dup:
            if (re == NULL || i != 0 || _PyJitIR_IsKernel(ir) ||
                _PyJitRw_Resolve(rw, args[0]) != view ||
                re->nvdups == SINK_MAX_VIRTUAL_DUPS)
            {
                return 0;
            }
            re->vdups[re->nvdups] = u->ins;
            re->vdup_closes[re->nvdups] = UINT32_MAX;
            re->nvdups++;
            return 1;
        case _PyJIT_OP_own_Close:
            if (i != 0 || !u->takes || v->close != UINT32_MAX) {
                return 0;
            }
            v->close = u->ins;
            return 1;
        default:
            if (_PyJitOp_IsLinkWriter(ins->op) && ins->nargs == 1 && v->nlinks < 4 &&
                _PyJitRw_Resolve(rw, args[0]) == view) {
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
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    const _PyJitIns *ld = &sp.ins[v->loads[n]];
    const _PyJitIns *alloc = &sp.ins[v->alloc];
    _PyJitMemAccess ma;
    if (!_PyJitIR_MemAccess(ir, (_PyJitRef)v->loads[n], &ma)) {
        return _PyJIT_NO_REF;
    }
    if (ma.kind == _PyJIT_MEMKIND_FIELD &&
        ma.field == _PyJit_Ops[alloc->op].sets && ld->imm == -1) {
        return _PyJitRw_Resolve(rw, _PyJitSpan_Operands(sp, alloc)[0]);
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
    if (found == _PyJIT_NO_REF || sp.ins[found].rep != ld->rep) {
        return _PyJIT_NO_REF;
    }
    return found;
}

static int
find_virtual(_PyTracePass *p, uint32_t alloc, _PyTraceVirtual *v,
             sink_reanchor *re)
{
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    uint32_t loop = _PyTracePass_Loop(p);
    const _PyJitIns *a = &sp.ins[alloc];
    if (!_PyJit_Ops[a->op].fresh || a->rep != _PyJIT_REP_WORD) {
        return 0;
    }
    *v = (_PyTraceVirtual){.alloc = alloc, .close = UINT32_MAX};
    if (re != NULL) {
        *re = (sink_reanchor){.alloc_snap = _PyJitRw_SnapOf(rw, alloc)};
    }
    add_view(v, (_PyJitRef)alloc, 0);
    for (uint32_t i = 0; i < v->nviews; i++) {
        _PyTraceUsesOf it;
        _PyTraceUseOf u;
        _PyTracePass_UsesOf(p, &it, v->view[i]);
        while (_PyTracePass_NextUse(&it, &u)) {
            if (!visit_use(p, v, re, i, &u)) {
                return 0;
            }
        }
    }
    if (v->close == UINT32_MAX) {
        return 0;
    }
    /* The object lives and dies on one side of the loop header */
    if (loop != UINT32_MAX && (alloc < loop) != (v->close < loop)) {
        return 0;
    }
    if (re != NULL && re->nvdups > 0) {
        for (uint32_t di = 0; di < re->nvdups; di++) {
            uint32_t dup_ins = re->vdups[di];
            _PyTraceUsesOf it;
            _PyTraceUseOf u;
            _PyTracePass_UsesOf(p, &it, (_PyJitRef)dup_ins);
            while (_PyTracePass_NextUse(&it, &u)) {
                const _PyJitIns *uins = &sp.ins[u.ins];
                if (u.role == _PyTRACE_USE_ARG &&
                    uins->op == _PyJIT_OP_own_Close && u.takes)
                {
                    if (re->vdup_closes[di] != UINT32_MAX) {
                        return 0;
                    }
                    re->vdup_closes[di] = u.ins;
                }
                else if (u.role == _PyTRACE_USE_HOME ||
                         u.role == _PyTRACE_USE_RELEASE)
                {
                    if (!add_reanchor_guard(p, v, re, u.ins, 2)) {
                        return 0;
                    }
                }
                else {
                    return 0;
                }
            }
            if (re->vdup_closes[di] == UINT32_MAX ||
                re->vdup_closes[di] <= dup_ins ||
                re->vdup_closes[di] >= v->close)
            {
                return 0;
            }
            if (loop != UINT32_MAX &&
                ((dup_ins < loop) != (alloc < loop) ||
                 (re->vdup_closes[di] < loop) != (alloc < loop)))
            {
                return 0;
            }
        }
        /* Drop any collected guard that is itself an erased vdup close, and
         * recompute max_reanchor_guard for the remaining live guards. */
        uint32_t kept = 0;
        re->max_reanchor_guard = 0;
        for (uint32_t g = 0; g < re->nguards; g++) {
            int is_vdc = 0;
            for (uint32_t di = 0; di < re->nvdups; di++) {
                if (re->vdup_closes[di] == re->guards[g]) {
                    is_vdc = 1;
                    break;
                }
            }
            if (is_vdc) {
                continue;
            }
            re->guards[kept] = re->guards[g];
            re->guard_kind[kept] = re->guard_kind[g];
            if (re->guard_kind[kept] == 2 &&
                re->guards[kept] > re->max_reanchor_guard)
            {
                re->max_reanchor_guard = re->guards[kept];
            }
            kept++;
        }
        re->nguards = kept;
    }
    if (re != NULL && re->nguards > 0) {
        for (uint32_t g = 0; g < re->nguards; g++) {
            if (re->guards[g] >= v->close) {
                return 0;
            }
        }
    }
    for (uint32_t n = 0; n < v->nloads; n++) {
        if (v->loads[n] > v->close || loaded_value(p, v, n) == _PyJIT_NO_REF) {
            return 0;
        }
    }
    return 1;
}

int
_PyTraceVirtual_Find(_PyTracePass *p, uint32_t alloc, _PyTraceVirtual *v)
{
    return find_virtual(p, alloc, v, NULL);
}

static int
is_virtual_init_or_link(const _PyTraceVirtual *v, const sink_reanchor *re,
                        uint32_t ins)
{
    for (uint32_t i = 0; i < v->nstores; i++) {
        if (v->stores[i].at == ins) {
            return 1;
        }
    }
    for (uint32_t i = 0; i < v->nlinks; i++) {
        if (v->links[i] == ins) {
            return 1;
        }
    }
    if (re != NULL) {
        for (uint32_t i = 0; i < re->nvdups; i++) {
            if (re->vdups[i] == ins || re->vdup_closes[i] == ins) {
                return 1;
            }
        }
    }
    return 0;
}

/* Collect indices into v->stores[] of counted owned fields at instruction `at`,
 * ordered in descending field offset order for tuples (matching tupledealloc's
 * ob_item[n-1..0] teardown).  When require_owned_ssa is non-zero, also require
 * the stored value's SSA ownership to be _PyJIT_OWN_OWNED (snapshot releases). */
static uint32_t
collect_virtual_owned_stores(const _PyTracePass *p, const _PyJitFacts *facts,
                             const _PyTraceVirtual *v, uint32_t at,
                             int require_owned_ssa, uint32_t *order_out)
{
    JitInsSpan sp = _PyTracePass_Span(p);
    uint32_t norder = 0;
    for (uint32_t s = 0; s < v->nstores; s++) {
        const _PyTraceVirtualStore *st = &v->stores[s];
        const _PyJitIns *val = &sp.ins[st->value];
        if (!_PyJit_Fields[st->field].owned ||
            val->rep != _PyJIT_REP_WORD ||
            (require_owned_ssa && val->own != _PyJIT_OWN_OWNED) ||
            _PyJitFacts_Uncounted(facts, st->value, at))
        {
            continue;
        }
        order_out[norder++] = s;
    }
    if (v->nviews > 0 && sp.ins[v->view[0]].op == _PyJIT_OP_obj_AllocTuple) {
        for (uint32_t i = 1; i < norder; i++) {
            uint32_t idx = order_out[i];
            int64_t off = v->stores[idx].offset;
            uint32_t j = i;
            while (j > 0 && v->stores[order_out[j - 1]].offset < off) {
                order_out[j] = order_out[j - 1];
                j--;
            }
            order_out[j] = idx;
        }
    }
    return norder;
}

static int
ref_in_list(const _PyJitRef *list, uint32_t n, _PyJitRef ref)
{
    for (uint32_t i = 0; i < n; i++) {
        if (list[i] == ref) {
            return 1;
        }
    }
    return 0;
}

/* Validate snapshot uses in re->guards[]:
 * - Release-only uses (guard_kind == 1, occurring after all v->stores[]) keep
 *   their own snapshot and splice counted owned elements of v in-place (in
 *   descending offset order for tuples).  If v lives in the post-drain list
 *   (where exit.c drains after each release) and has >=2 counted elements,
 *   refuse to sink so neither mid-container drains nor peer reordering occur.
 * - Home uses (guard_kind == 2, up to re->max_reanchor_guard) require an
 *   effect-free window (v->alloc, re->max_reanchor_guard] that consumes no
 *   pre-existing counted owner, re-anchoring to re->alloc_snap plus live
 *   intermediate own.Dup releases. */
static int
validate_reanchor_window(_PyTracePass *p, const _PyTraceVirtual *v,
                         const sink_reanchor *re, const sink_plan *plan,
                         sink_snap_override *out_ov, uint32_t *out_nov)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    const _PyJitFacts *facts = _PyTracePass_Facts(p);
    if (facts == NULL || re->nguards == 0) {
        return 0;
    }
    uint32_t max_store = v->alloc;
    for (uint32_t i = 0; i < v->nstores; i++) {
        if (v->stores[i].at > max_store) {
            max_store = v->stores[i].at;
        }
    }
    for (uint32_t i = 0; i < re->nguards; i++) {
        if (plan->guard_override[re->guards[i]] >= 0 ||
            re->guards[i] >= v->close)
        {
            return 0;
        }
        if (re->guard_kind[i] == 1 && re->guards[i] <= max_store) {
            return 0;
        }
    }
    uint32_t nov = 0;
    uint32_t store_order[_PyTRACE_VIRTUAL_MAX_STORES];
    for (uint32_t i = 0; i < re->nguards; i++) {
        if (re->guard_kind[i] != 1) {
            continue;
        }
        uint32_t g = re->guards[i];
        uint16_t base_snap = _PyJitRw_SnapOf(rw, g);
        JitReleaseList orig = _PyJitIR_SnapReleases(ir, base_snap);
        int in_pre = ref_in_list(orig.pre, orig.npre, (_PyJitRef)v->alloc);
        int in_post = !in_pre && ref_in_list(orig.post, orig.npost, (_PyJitRef)v->alloc);
        if (!in_pre && !in_post) {
            return 0;
        }
        uint32_t norder = collect_virtual_owned_stores(p, facts, v, g, 1, store_order);
        if (norder > SINK_MAX_EXTRA_RELEASES) {
            return 0;
        }
        /* Post-drain snapshot releases drain after every entry in exit.c;
         * expanding >=2 counted elements there would drain mid-container, while
         * moving them to pre-drain would close them before g's own finalizers
         * and any earlier post-drain peers. */
        if (in_post && norder >= 2) {
            return 0;
        }
        sink_snap_override *ov = &out_ov[nov++];
        ov->guard = g;
        ov->base_snap = base_snap;
        ov->where = in_pre ? (uint8_t)JIT_RELEASE_PRE_DRAIN
                           : (uint8_t)JIT_RELEASE_POST_DRAIN;
        ov->has_replace = 1;
        ov->replace = (_PyJitRef)v->alloc;
        ov->nextra = norder;
        for (uint32_t k = 0; k < norder; k++) {
            ov->extra[k] = v->stores[store_order[k]].value;
        }
    }
    if (re->max_reanchor_guard == 0) {
        *out_nov = nov;
        return 1;
    }
    /* Reject re-anchoring if an earlier sunk allocation already overrode
     * v->alloc's snapshot, erased a release from re->alloc_snap, or queued
     * replacement closes inside (v->alloc, re->max_reanchor_guard]. */
    if (plan->guard_override[v->alloc] >= 0) {
        return 0;
    }
    JitReleaseList arel = _PyJitIR_SnapReleases(ir, re->alloc_snap);
    for (uint32_t r = 0; r < arel.npre; r++) {
        _PyJitRef rv = arel.pre[r];
        if (_PyJitRw_Resolve(rw, rv) != rv || _PyJitRw_IsErased(rw, rv)) {
            return 0;
        }
    }
    for (uint32_t r = 0; r < arel.npost; r++) {
        _PyJitRef rv = arel.post[r];
        if (_PyJitRw_Resolve(rw, rv) != rv || _PyJitRw_IsErased(rw, rv)) {
            return 0;
        }
    }
    for (uint32_t ci = 0; ci < plan->ncloses; ci++) {
        if (plan->closes[ci].at > v->alloc &&
            plan->closes[ci].at <= re->max_reanchor_guard)
        {
            return 0;
        }
    }
    uint32_t created_dups[SINK_MAX_EXTRA_RELEASES];
    uint8_t dup_alive[SINK_MAX_EXTRA_RELEASES];
    uint32_t ndups = 0;

    for (uint32_t j = v->alloc + 1; j <= re->max_reanchor_guard; j++) {
        _PyTrace_Work.visits++;
        int is_guard = 0;
        for (uint32_t g = 0; g < re->nguards; g++) {
            if (re->guards[g] == j && re->guard_kind[g] == 2) {
                is_guard = 1;
                break;
            }
        }
        if (is_guard) {
            /* Match verify.c: check_snapshot() runs AFTER instruction j spends
             * its own taken operands (e.g., own.Close %x excludes %x). */
            _PyJitRef closed_here = _PyJIT_NO_REF;
            if (!_PyJitRw_IsErased(rw, j) && sp.ins[j].op == _PyJIT_OP_own_Close) {
                closed_here = _PyJitRw_Resolve(
                    rw, _PyJitV_own_Close_sp(sp, j).value);
            }
            sink_snap_override *ov = &out_ov[nov++];
            ov->guard = j;
            ov->base_snap = re->alloc_snap;
            ov->where = (uint8_t)JIT_RELEASE_POST_DRAIN;
            ov->has_replace = 0;
            ov->replace = _PyJIT_NO_REF;
            ov->nextra = 0;
            for (uint32_t m = 0; m < ndups; m++) {
                if (dup_alive[m] &&
                    created_dups[m] != closed_here &&
                    _PyJitFacts_UncountedFrom(facts, created_dups[m]) > j)
                {
                    ov->extra[ov->nextra++] = (_PyJitRef)created_dups[m];
                }
            }
        }
        if (_PyJitRw_IsErased(rw, j) || is_virtual_init_or_link(v, re, j)) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[j];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        /* Note: own.DrainFence is a read-only eval_breaker guard on the hot
         * path (and nothing in an accepted re-anchor window can queue a
         * finalizer or trigger a loop switch), so it re-anchors like
         * core.Guard while _PyTrace_Exit still drains unconditionally. */
        if (ins->op == _PyJIT_OP_trace_Flush ||
            ins->op == _PyJIT_OP_trace_Loop ||
            ins->op == _PyJIT_OP_trace_PollGuard ||
            ins->op == _PyJIT_OP_frame_Materialize ||
            info->dead_frame || info->new_frame)
        {
            return 0;
        }
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, (_PyJitRef)j, &ma) &&
            ma.role >= _PyJIT_MEM_STORE)
        {
            return 0;
        }
        if ((info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_allocates |
                              _PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_polls |
                              _PyJIT_EFFECT_switches_frame)) != 0)
        {
            return 0;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            _PyJitRef val = _PyJitRw_Resolve(
                rw, _PyJitV_own_Close_sp(sp, j).value);
            if (_PyJitFacts_Uncounted(facts, val, j)) {
                continue;
            }
            int found = -1;
            for (uint32_t m = 0; m < ndups; m++) {
                if (created_dups[m] == val && dup_alive[m]) {
                    found = (int)m;
                    break;
                }
            }
            if (found < 0) {
                return 0;
            }
            /* Closing a duplicate created after v->alloc cannot invoke
             * tp_dealloc as long as its source stays alive through j. */
            _PyJitRef src = _PyJitRw_Resolve(
                rw, _PyJitV_own_Dup_sp(sp, val).value);
            if (src == v->alloc) {
                return 0;
            }
            if (src > v->alloc && !_PyJitFacts_Uncounted(facts, src, j)) {
                int src_alive = 0;
                if (sp.ins[src].own == _PyJIT_OWN_BORROWED) {
                    /* Inside this write-free window, a borrowed value not
                     * loaded from v itself remains kept by its container. */
                    src_alive = 1;
                    for (uint32_t li = 0; li < v->nloads; li++) {
                        if (v->loads[li] == src) {
                            src_alive = 0;
                            break;
                        }
                    }
                }
                for (uint32_t m = 0; !src_alive && m < ndups; m++) {
                    if (created_dups[m] == src && dup_alive[m]) {
                        src_alive = 1;
                        break;
                    }
                }
                if (!src_alive) {
                    return 0;
                }
            }
            dup_alive[found] = 0;
            continue;
        }
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, j, _PyTRACE_USES_OPERANDS);
        while (_PyTraceUses_Next(&it, &u)) {
            if (u.role == _PyTRACE_USE_ARG && u.takes) {
                _PyJitRef rv = _PyJitRw_Resolve(rw, u.value);
                if (sp.ins[rv].rep == _PyJIT_REP_WORD &&
                    sp.ins[rv].own == _PyJIT_OWN_OWNED &&
                    !_PyJitFacts_Uncounted(facts, rv, j))
                {
                    return 0;
                }
            }
        }
        if (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_OWNED &&
            _PyJitFacts_UncountedFrom(facts, j) > j + 1)
        {
            if (ins->op != _PyJIT_OP_own_Dup ||
                ndups == SINK_MAX_EXTRA_RELEASES)
            {
                return 0;
            }
            _PyJitRef src = _PyJitRw_Resolve(
                rw, _PyJitV_own_Dup_sp(sp, j).value);
            if (src == v->alloc) {
                return 0;
            }
            created_dups[ndups] = j;
            dup_alive[ndups] = 1;
            ndups++;
        }
    }
    *out_nov = nov;
    return 1;
}

static int
plan_add_close(_PyJitZone *zone, sink_plan *plan, uint32_t at,
               const _PyJitIns *proto, _PyJitRef arg)
{
    if (_PyJitZone_Reserve(zone, (void **)&plan->closes, &plan->closes_cap,
                           plan->ncloses, 1, sizeof(sink_close_ins)) < 0)
    {
        return -1;
    }
    plan->closes[plan->ncloses++] = (sink_close_ins){at, *proto, arg};
    return 0;
}

static int
plan_add_overrides(_PyJitZone *zone, sink_plan *plan,
                   const sink_snap_override *ovs, uint32_t nov)
{
    if (nov == 0) {
        return 0;
    }
    if (_PyJitZone_Reserve(zone, (void **)&plan->overrides, &plan->overrides_cap,
                           plan->noverrides, nov,
                           sizeof(sink_snap_override)) < 0)
    {
        return -1;
    }
    for (uint32_t i = 0; i < nov; i++) {
        uint32_t idx = plan->noverrides++;
        plan->overrides[idx] = ovs[i];
        plan->guard_override[ovs[i].guard] = (int32_t)idx;
    }
    return 0;
}

/* Remove the virtual object v: its loads are what was stored, its
 * allocation, views, stores and link writers go, and its close becomes a
 * close of each owner it held */
static int
sink(_PyTracePass *p, const _PyTraceVirtual *v, const sink_reanchor *re,
     sink_plan *plan)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyTraceOptStats *stats = _PyTracePass_Stats(p);
    _PyJitZone *zone = _PyJitIR_Zone(ir);
    const _PyJitFacts *facts = _PyTracePass_Facts(p);
    if (facts == NULL) {
        return -1;
    }
    for (uint32_t n = 0; n < v->nloads; n++) {
        _PyJitRw_Replace(rw, (_PyJitRef)v->loads[n], loaded_value(p, v, n));
        _PyJitRw_Erase(rw, v->loads[n]);
    }
    /* The owners that the object held, each closed where the object was.
     * Tuples deallocate ob_item[n-1..0] in reverse order (tuple_dealloc in
     * Objects/tupleobject.c), so emit sunk tuple element closes in descending
     * field offset order to preserve exact __del__ finalizer ordering. */
    _PyJitIns close = sp.ins[v->close];
    uint32_t close_order[_PyTRACE_VIRTUAL_MAX_STORES];
    uint32_t nclose_order = collect_virtual_owned_stores(
        p, facts, v, v->close, 0, close_order);
    for (uint32_t ci = 0; ci < nclose_order; ci++) {
        const _PyTraceVirtualStore *s = &v->stores[close_order[ci]];
        close.nargs = 1;
        if (plan_add_close(zone, plan, v->close, &close, s->value) < 0) {
            return -1;
        }
    }
    for (uint32_t i = 0; i < v->nstores; i++) {
        _PyJitRw_Erase(rw, v->stores[i].at);
    }
    for (uint32_t i = 0; i < v->nlinks; i++) {
        _PyJitRw_Erase(rw, v->links[i]);
    }
    if (re != NULL) {
        for (uint32_t i = 0; i < re->nvdups; i++) {
            _PyJitRw_Erase(rw, re->vdups[i]);
            _PyJitRw_Erase(rw, re->vdup_closes[i]);
        }
    }
    for (uint32_t i = v->nviews; i-- > 0;) {
        _PyJitRw_Erase(rw, v->view[i]);
    }
    _PyJitRw_Erase(rw, v->close);
    stats->sunk++;
    return 0;
}

/* Resolve a test operand through any pending replacements and own.Dup wrappers
 * (which refcount has not removed yet when sink runs), setting *changed if
 * sinking replaced any value along the chain. */
static _PyJitRef
sunk_fact_arg(const _PyTracePass *p, _PyJitRef a, int *changed)
{
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    _PyJitRef r = _PyJitRw_Resolve(rw, a);
    if (r != a) {
        *changed = 1;
    }
    a = r;
    for (int depth = 0; depth < 8 && a < sp.n && sp.ins[a].op == _PyJIT_OP_own_Dup; depth++) {
        _PyJitRef inner = _PyJitV_own_Dup_sp(sp, a).value;
        r = _PyJitRw_Resolve(rw, inner);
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
    JitInsSpan sp = _PyTracePass_Span(p);
    const _PyJitIns *c = &sp.ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[c->op];
    if (!info->pure || (info->ntests == 0 && info->nsufficient == 0)) {
        return 0;
    }
    const _PyJitRef *args = _PyJitSpan_Operands(sp, c);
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
            for (int b = 0; b < _PyJIT_FACT_COUNT && holds; b++) {
                if (info->sufficient[i].facts & _PyJIT_FACT_BIT(b)) {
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
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyTraceOptStats *stats = _PyTracePass_Stats(p);
    const _PyJitFacts *facts = _PyTracePass_Facts(p);
    uint8_t *pinned = _PyJitZone_Alloc(_PyJitIR_Zone(ir), sp.n + 1);
    if (pinned == NULL) {
        return -1;
    }
    memset(pinned, 0, sp.n + 1);
    uint32_t nelided = 0;
    const _PyTraceElided *elided = _PyJitIR_Elided(ir, &nelided);
    for (uint32_t i = 0; i < nelided; i++) {
        if (elided[i].cond < sp.n) {
            pinned[elided[i].cond] = 1;
        }
    }
    uint32_t ndeps = 0;
    const _PyTraceDep *deps = _PyJitIR_Deps(ir, &ndeps);
    for (uint32_t i = 0; i < ndeps; i++) {
        if (deps[i].by < sp.n) {
            pinned[deps[i].by] = 1;
        }
    }
    _PyTracePass_ForIns(p, k) {
        if (_PyJitRw_IsErased(rw, k) || sp.ins[k].op != _PyJIT_OP_core_Guard) {
            continue;
        }
        _PyJitRef cond = _PyJitRw_Resolve(rw, _PyJitV_core_Guard_sp(sp, k).cond);
        if (cond < sp.n && !_PyJitRw_IsErased(rw, cond) && !pinned[cond] &&
            sunk_test_proven(p, facts, cond, k)) {
            _PyJitRw_Erase(rw, k);
            stats->guards_elided++;
        }
    }
    return 0;
}

/* Seed reach[] with the operands of elided guard `cond` that are NOT direct
 * operands of `at`, matching verify.c's elided_reads() stopping rule. */
static void
mark_elided_roots(JitInsSpan sp, uint8_t *reach, uint32_t at, _PyJitRef cond, uint32_t n)
{
    if (cond >= n) {
        return;
    }
    const _PyJitRef *at_args = at < n ? _PyJitSpan_Operands(sp, &sp.ins[at]) : NULL;
    int at_nargs = at < n ? sp.ins[at].nargs : 0;
    for (int j = 0; j < at_nargs; j++) {
        if (at_args[j] == cond) {
            return;
        }
    }
    const _PyJitIns *c = &sp.ins[cond];
    if (_PyJitOp_IsHeapLoad(c->op)) {
        reach[cond] = 1;
        return;
    }
    if (_PyJitIR_ElidedWalkStop(c)) {
        return;
    }
    const _PyJitRef *c_args = _PyJitSpan_Operands(sp, c);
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
    JitInsSpan sp = _PyTracePass_Span(p);
    const JitRewriter *rw = _PyTracePass_RwConst(p);
    if (cond >= sp.n || _PyJitRw_IsErased(rw, cond) || is_dep[cond]) {
        return 0;
    }
    const _PyJitIns *ins = &sp.ins[cond];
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
 * would cause verify.c's check_elided() to see that write. */
static int
build_elided_safety(_PyTracePass *p, uint8_t **elided_reach_out, uint8_t **dirty_load_out,
                    uint8_t **is_dep_out)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    uint32_t loop = _PyTracePass_Loop(p);
    *elided_reach_out = NULL;
    *dirty_load_out = NULL;
    *is_dep_out = NULL;
    uint32_t nelided = 0, ndeps = 0;
    const _PyTraceElided *elided = _PyJitIR_Elided(ir, &nelided);
    const _PyTraceDep *deps = _PyJitIR_Deps(ir, &ndeps);
    if (nelided == 0 && ndeps == 0) {
        return 0;
    }
    uint32_t n = sp.n;
    _PyJitZone *zone = _PyJitIR_Zone(ir);
    uint8_t *reach = _PyJitZone_Alloc(zone, n + 1);
    uint8_t *dirty = _PyJitZone_Alloc(zone, n + 1);
    uint8_t *is_dep = _PyJitZone_Alloc(zone, n + 1);
    if (reach == NULL || dirty == NULL || is_dep == NULL) {
        return -1;
    }
    memset(reach, 0, n + 1);
    memset(dirty, 0, n + 1);
    memset(is_dep, 0, n + 1);
    for (uint32_t i = 0; i < ndeps; i++) {
        if (deps[i].by < n) {
            is_dep[deps[i].by] = 1;
        }
        mark_elided_roots(sp, reach, deps[i].at, deps[i].by, n);
    }
    for (uint32_t i = 0; i < nelided; i++) {
        if (!is_dead_elided_cond(p, elided[i].cond, is_dep)) {
            mark_elided_roots(sp, reach, elided[i].at, elided[i].cond, n);
        }
    }
    for (uint32_t x = n; x-- > 0; ) {
        if (!reach[x]) {
            continue;
        }
        const _PyJitIns *ins = &sp.ins[x];
        if (_PyJitIR_ElidedWalkStop(ins)) {
            continue;
        }
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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
        const _PyJitIns *ins = &sp.ins[x];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, (_PyJitRef)x, &ma) && ma.role >= _PyJIT_MEM_STORE) {
            if (ma.kind == _PyJIT_MEMKIND_FIELD) {
                last_write[ma.field] = x + 1;
                last_any = x + 1;
            }
            else if (ma.base >= n || sp.ins[ma.base].op != _PyJIT_OP_core_Slot) {
                last_reentry = x + 1;
                last_any = x + 1;
            }
        }
        else if (ins->op != _PyJIT_OP_own_DrainFence &&
                 _PyJitOp_MayRunPython(info)) {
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
        const _PyJitIns *ins = &sp.ins[x];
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
                lw = (ma.base < n && sp.ins[ma.base].op == _PyJIT_OP_core_Slot)
                    ? 0
                    : last_any;
            }
            if (lw > x + 1 || (loop != UINT32_MAX && x < loop && lw > loop)) {
                dirty[x] = 1;
            }
            continue;
        }
        if (_PyJitIR_ElidedWalkStop(ins)) {
            continue;
        }
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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
    uint32_t n = _PyTracePass_NIns(p);
    for (uint32_t i = 0; i < v->nloads; i++) {
        uint32_t ld = v->loads[i];
        if (ld >= n || !elided_reach[ld]) {
            continue;
        }
        _PyJitRef val = loaded_value(p, v, i);
        if (val < n && dirty_load[val]) {
            return 1;
        }
    }
    return 0;
}

static int
sink_apply_plan(_PyTracePass *p, const sink_plan *plan)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    for (uint32_t i = 0; i < plan->noverrides; i++) {
        const sink_snap_override *ov = &plan->overrides[i];
        if (_PyJitRw_IsErased(rw, ov->guard)) {
            continue;
        }
        JitReleaseEdit edit = {
            .add = ov->extra,
            .nadd = ov->nextra,
            .where = (JitReleaseWhere)ov->where,
            .replace = ov->replace,
            .has_replace = ov->has_replace,
        };
        uint16_t snap = _PyJitRw_EditSnap(rw, ov->base_snap, &edit);
        if (snap == _PyJIT_NO_SNAP) {
            return -1;
        }
        _PyJitRw_ShareSnap(rw, ov->guard, snap);
    }
    if (plan->ncloses == 0) {
        return 0;
    }
    uint32_t n = _PyTracePass_NIns(p);
    _PyJitZone *zone = _PyJitIR_Zone(ir);
    uint32_t *close_at = _PyJitZone_Alloc(zone, (n + 2) * sizeof(uint32_t));
    uint32_t *close_order = _PyJitZone_Alloc(
        zone, (plan->ncloses + 1) * sizeof(uint32_t));
    _PyJitRef *rem_buf = _PyJitZone_Alloc(
        zone, (plan->ncloses + 1) * sizeof(_PyJitRef));
    if (close_at == NULL || close_order == NULL || rem_buf == NULL) {
        return -1;
    }
    memset(close_at, 0, (n + 2) * sizeof(uint32_t));
    for (uint32_t i = 0; i < plan->ncloses; i++) {
        close_at[plan->closes[i].at + 1]++;
    }
    for (uint32_t k = 0; k <= n; k++) {
        close_at[k + 1] += close_at[k];
    }
    for (uint32_t i = 0; i < plan->ncloses; i++) {
        close_order[close_at[plan->closes[i].at]++] = i;
    }
    for (uint32_t k = n + 1; k > 0; k--) {
        close_at[k] = close_at[k - 1];
    }
    close_at[0] = 0;

    for (uint32_t k = 0; k <= n; k++) {
        for (uint32_t ci = close_at[k]; ci < close_at[k + 1]; ci++) {
            const sink_close_ins *cl = &plan->closes[close_order[ci]];
            _PyJitIns proto = cl->proto;
            uint32_t nrem = close_at[k + 1] - (ci + 1);
            if (proto.snap != _PyJIT_NO_SNAP && nrem > 0) {
                /* Owners from the same sunk object that have not been closed
                 * yet must close non-draining before this close's queued
                 * finalizers drain (matching tupledealloc). */
                for (uint32_t r = 0; r < nrem; r++) {
                    rem_buf[r] = plan->closes[close_order[ci + 1 + r]].arg;
                }
                JitReleaseEdit edit = {
                    .add = rem_buf,
                    .nadd = nrem,
                    .where = JIT_RELEASE_PRE_DRAIN,
                };
                proto.snap = _PyJitRw_EditSnap(rw, proto.snap, &edit);
                if (proto.snap == _PyJIT_NO_SNAP) {
                    return -1;
                }
            }
            if (_PyJitRw_InsertBefore(rw, cl->at, &proto, &cl->arg) == _PyJIT_NO_REF) {
                return -1;
            }
        }
    }
    return 0;
}

int
_PyTracePass_Sink(_PyTracePass *p)
{
    const _PyJitIR *ir = _PyTracePass_IR(p);
    JitInsSpan sp = _PyTracePass_Span(p);
    JitRewriter *rw = _PyTracePass_Rw(p);
    _PyJitZone *zone = _PyJitIR_Zone(ir);
    if (_PyTracePass_DefUse(p) == NULL || _PyTracePass_Facts(p) == NULL) {
        return -1;
    }
    uint8_t *elided_reach = NULL;
    uint8_t *dirty_load = NULL;
    uint8_t *is_dep = NULL;
    if (build_elided_safety(p, &elided_reach, &dirty_load, &is_dep) < 0) {
        return -1;
    }
    sink_plan plan = {0};
    plan.guard_override = _PyJitZone_Alloc(zone,
                                           (sp.n + 1) * sizeof(int32_t));
    if (plan.guard_override == NULL) {
        return -1;
    }
    memset(plan.guard_override, 0xFF, (sp.n + 1) * sizeof(int32_t));

    _PyTracePass_ForIns(p, k) {
        if (_PyJitRw_IsErased(rw, k) || !_PyJit_Ops[sp.ins[k].op].fresh) {
            continue;
        }
        _PyTraceVirtual v;
        sink_reanchor re;
        if (!find_virtual(p, k, &v, &re) ||
            plan.guard_override[v.close] >= 0 ||
            sink_breaks_elided(p, &v, elided_reach, dirty_load))
        {
            continue;
        }
        /* A _PyJIT_SNAP_CONT snapshot forbids snapshot releases, so we cannot
         * replace a single close carrying a continuation snapshot with 2+
         * element closes (which must place the remaining owners in releases). */
        uint16_t csnap = sp.ins[v.close].snap;
        if (csnap != _PyJIT_NO_SNAP &&
            _PyJitIR_Snap(ir, csnap)->kind == _PyJIT_SNAP_CONT)
        {
            const _PyJitFacts *cfacts = _PyTracePass_Facts(p);
            uint32_t ncounted = 0;
            for (uint32_t si = 0; si < v.nstores; si++) {
                const _PyTraceVirtualStore *st = &v.stores[si];
                const _PyJitIns *sval = &sp.ins[st->value];
                if (_PyJit_Fields[st->field].owned &&
                    sval->rep == _PyJIT_REP_WORD &&
                    !_PyJitFacts_Uncounted(cfacts, st->value, v.close))
                {
                    ncounted++;
                }
            }
            if (ncounted > 1) {
                continue;
            }
        }
        int vdup_conflict = 0;
        for (uint32_t di = 0; di < re.nvdups; di++) {
            if (plan.guard_override[re.vdup_closes[di]] >= 0) {
                vdup_conflict = 1;
                break;
            }
        }
        if (vdup_conflict) {
            continue;
        }
        sink_snap_override ovs[SINK_MAX_REANCHOR_GUARDS];
        uint32_t nov = 0;
        if (re.nguards > 0 &&
            !validate_reanchor_window(p, &v, &re, &plan, ovs, &nov))
        {
            continue;
        }
        if (plan_add_overrides(zone, &plan, ovs, nov) < 0 ||
            sink(p, &v, &re, &plan) < 0)
        {
            return -1;
        }
    }
    if (_PyJitRw_HasEdits(rw) && is_dep != NULL) {
        /* Drop dead pure elided conditions now so commit drops their stale
         * ir->elided entries before assert-mode post-sink verification. */
        uint32_t nelided = 0;
        const _PyTraceElided *elided = _PyJitIR_Elided(ir, &nelided);
        for (uint32_t i = 0; i < nelided; i++) {
            _PyJitRef cond = elided[i].cond;
            if (is_dead_elided_cond(p, cond, is_dep)) {
                _PyJitRw_Erase(rw, cond);
            }
        }
    }
    if (_PyJitRw_HasEdits(rw) && (_PyTracePass_Mask(p) & _PyTRACE_PASS_GUARDS)) {
        if (elide_sunk_guards(p) < 0) {
            return -1;
        }
    }
    if (!_PyJitRw_HasEdits(rw)) {
        return 0;
    }
    return sink_apply_plan(p, &plan);
}

#endif  /* _PY_JIT_SUPPORTED */
