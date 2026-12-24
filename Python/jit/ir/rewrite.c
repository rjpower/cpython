/*
 * Implementation of the shared IR copy-rewriter (JitIRCopy), DCE liveness
 * marking (_PyJitIR_MarkDead), lockstep in-place compaction
 * (_PyJitIR_CompactInPlace), and IR splitting (_PyJitIR_Split).
 *
 * All helpers preserve _PyJitIR.locs[] and _PyJitIR.loctab automatically and
 * keep value substitution (JitRemap.values) strictly separate from instruction
 * position relocation (JitRemap.positions). Two-phase boundary commit runs
 * prepare_remap before publishing any IR mutation so failures stay atomic.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_rewrite.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

static int
alloc_remap(_PyJitZone *zone, uint32_t old_n, JitRemap *out)
{
    _PyJitRef *values = _PyJitZone_Alloc(zone, ((size_t)old_n + 1) * sizeof(_PyJitRef));
    uint32_t *positions = _PyJitZone_Alloc(zone, ((size_t)old_n + 1) * sizeof(uint32_t));
    if (values == NULL || positions == NULL) {
        return -1;
    }
    for (uint32_t i = 0; i < old_n; i++) {
        values[i] = _PyJIT_NO_REF;
        positions[i] = JIT_POS_ERASED;
    }
    out->values = values;
    out->positions = positions;
    out->old_n = old_n;
    out->new_n = 0;
    return 0;
}

static int
copy_ir_metadata(_PyJitIR *out, const _PyJitIR *in)
{
    out->loctab = in->loctab;
    out->opt = in->opt;
    out->peeled = in->peeled;
    out->unchecked = in->unchecked;
    if (in->ncodes > 0 || in->nlframes > 0 || in->callees != NULL) {
        if (_PyJitIR_CopyFrames(out, in) < 0) {
            return -1;
        }
    }
    return 0;
}

/* ---- Copy rewriter ---- */

int
_PyJitIRCopy_Begin(JitIRCopy *cp, _PyJitZone *zone, const _PyJitIR *in)
{
    memset(cp, 0, sizeof(*cp));
    cp->in = in;
    if (zone == NULL || in == NULL) {
        cp->error = 1;
        return -1;
    }
    _PyJitIR *out = _PyJitIR_New(zone, in->kernel);
    if (out == NULL ||
        copy_ir_metadata(out, in) < 0 ||
        alloc_remap(zone, in->nins, &cp->map) < 0)
    {
        cp->error = 1;
        return -1;
    }
    cp->out = out;
    return 0;
}

_PyJitRef
_PyJitIRCopy_InsWithSnap(JitIRCopy *cp, uint32_t k, uint16_t snap)
{
    if (cp->error || cp->out == NULL || k >= cp->in->nins) {
        cp->error = 1;
        return _PyJIT_NO_REF;
    }
    const _PyJitIR *in = cp->in;
    _PyJitIns proto = in->ins[k];
    if (proto.nargs > _PyJIT_MAX_ARGS + 2) {
        cp->error = 1;
        return _PyJIT_NO_REF;
    }
    const _PyJitRef *src_args = _PyJitIR_Operands(in, &in->ins[k]);
    _PyJitRef nargs[_PyJIT_MAX_ARGS + 2];
    for (int i = 0; i < proto.nargs; i++) {
        /* A core.Phi backedge operand is wired after the loop body is copied. */
        int is_back = (proto.op == _PyJIT_OP_core_Phi && i == 1);
        if (is_back) {
            nargs[i] = 0;
        }
        else {
            _PyJitRef mapped = _PyJitRemap_Value(&cp->map, src_args[i]);
            if (mapped == _PyJIT_NO_REF && !in->unchecked) {
                cp->error = 1;
                return _PyJIT_NO_REF;
            }
            nargs[i] = mapped;
        }
    }
    if (proto.keeper != _PyJIT_NO_REF) {
        _PyJitRef mapped_keeper = _PyJitRemap_Value(&cp->map, proto.keeper);
        if (mapped_keeper == _PyJIT_NO_REF && !in->unchecked) {
            cp->error = 1;
            return _PyJIT_NO_REF;
        }
        proto.keeper = mapped_keeper;
    }
    proto.snap = snap;
    _PyJitRef nr = _PyJitIR_EmitLike(cp->out, in, k, &proto, nargs);
    if (nr == _PyJIT_NO_REF) {
        cp->error = 1;
        return _PyJIT_NO_REF;
    }
    cp->map.values[k] = nr;
    cp->map.positions[k] = (uint32_t)nr;
    cp->map.new_n = cp->out->nins;
    return nr;
}

_PyJitRef
_PyJitIRCopy_Ins(JitIRCopy *cp, uint32_t k)
{
    if (cp->error || cp->in == NULL || k >= cp->in->nins) {
        cp->error = 1;
        return _PyJIT_NO_REF;
    }
    return _PyJitIRCopy_InsWithSnap(cp, k, cp->in->ins[k].snap);
}

_PyJitRef
_PyJitIRCopy_Emit(JitIRCopy *cp, JitLocId loc,
                  const _PyJitIns *proto, const _PyJitRef *args)
{
    if (cp->error || cp->out == NULL || proto == NULL) {
        cp->error = 1;
        return _PyJIT_NO_REF;
    }
    uint32_t saved_loc = cp->out->loc;
    cp->out->loc = loc;
    _PyJitRef nr = _PyJitIR_Emit(cp->out, proto, args);
    cp->out->loc = saved_loc;
    if (nr == _PyJIT_NO_REF) {
        cp->error = 1;
        return _PyJIT_NO_REF;
    }
    cp->map.new_n = cp->out->nins;
    return nr;
}

void
_PyJitIRCopy_Alias(JitIRCopy *cp, uint32_t k, _PyJitRef to)
{
    if (cp->error || k >= cp->map.old_n) {
        return;
    }
    /* `to` must already be a canonical ref in cp->out (or _PyJIT_NO_REF), not
     * an unmapped source ref. */
    assert(to == _PyJIT_NO_REF || to < cp->out->nins);
    /* Value references redirect to `to`, while physical instruction position
     * stays JIT_POS_ERASED so site-specific metadata never migrates onto `to`. */
    cp->map.values[k] = to;
    cp->map.positions[k] = JIT_POS_ERASED;
}

_PyJitIR *
_PyJitIRCopy_Commit(JitIRCopy *cp)
{
    if (cp->error || cp->out == NULL || cp->out->error) {
        return NULL;
    }
    cp->map.new_n = cp->out->nins;
    return cp->out;
}

int
_PyJitIRCopy_CommitWithBoundary(JitIRCopy *cp, const JitBoundaryOps *ops,
                                void *owner, _PyJitIR **out_ir)
{
    if (cp->error || cp->out == NULL || cp->out->error || out_ir == NULL) {
        return -1;
    }
    cp->map.new_n = cp->out->nins;
    void *prepared = NULL;
    if (ops != NULL && ops->prepare_remap != NULL) {
        if (ops->prepare_remap(owner, &cp->map, &prepared) < 0) {
            return -1;
        }
    }
    /* Commit phase is infallible once prepare_remap succeeds. */
    *out_ir = cp->out;
    if (ops != NULL && ops->commit_remap != NULL) {
        ops->commit_remap(owner, prepared);
    }
    return 0;
}

/* ---- Shared DCE liveness marking ---- */

typedef struct {
    uint8_t *dead;
    uint32_t n;
} JitDceRootCtx;

static int
dce_visit_root(void *ctx, _PyJitRef ref, JitRootKind kind)
{
    (void)kind;
    JitDceRootCtx *rc = (JitDceRootCtx *)ctx;
    if (ref < rc->n) {
        rc->dead[ref] = 0;
    }
    return 0;
}

/* Mark dead instructions in `ir`.
 *
 * Precondition: `ir` must have no pending uncommitted value substitutions
 * (every surviving operand, keeper, phi backedge, and snapshot value must
 * reference a non-erased canonical instruction in [0, ir->nins)). */
int
_PyJitIR_MarkDead(const _PyJitIR *ir, const JitBoundaryOps *ops,
                  const void *owner, JitDceRemovableFn is_removable,
                  void *ctx, const uint8_t *erased,
                  uint8_t *out_dead, uint32_t *out_ndead)
{
    if (ir == NULL || out_dead == NULL) {
        return -1;
    }
    uint32_t n = ir->nins;
    if (out_ndead != NULL) {
        *out_ndead = 0;
    }
    if (n == 0) {
        return 0;
    }
    memset(out_dead, 1, n);
    if (ops != NULL && ops->visit_roots != NULL) {
        JitDceRootCtx rc = {out_dead, n};
        if (ops->visit_roots(owner, dce_visit_root, &rc) < 0) {
            return -1;
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        if ((erased == NULL || !erased[k]) && ir->ins[k].op == _PyJIT_OP_core_Phi) {
            _PyJitRef back = _PyJitV_core_Phi_in(ir, &ir->ins[k]).back;
            if (back < n) {
                assert(erased == NULL || !erased[back]);
                out_dead[back] = 0;
            }
        }
    }
    uint32_t ndead = 0;
    for (uint32_t k = n; k-- > 0; ) {
        if (erased != NULL && erased[k]) {
            out_dead[k] = 0;
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        if (out_dead[k]) {
            int rem = (is_removable != NULL)
                ? is_removable(ir, k, ctx)
                : (!_PyJitOp_IsDceRoot(ins->op) && ins->snap == _PyJIT_NO_SNAP);
            if (rem) {
                ndead++;
                continue;
            }
            out_dead[k] = 0;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (args[i] < n) {
                assert(erased == NULL || !erased[args[i]]);
                out_dead[args[i]] = 0;
            }
        }
        if (ins->keeper < n) {
            assert(erased == NULL || !erased[ins->keeper]);
            out_dead[ins->keeper] = 0;
        }
        if (ins->snap < ir->nsnaps) {
            _PyTraceUses it;
            _PyTraceUse u;
            _PyTraceUses_Snap(&it, ir, ins->snap);
            while (_PyTraceUses_Next(&it, &u)) {
                if (u.value < n) {
                    assert(erased == NULL || !erased[u.value]);
                    out_dead[u.value] = 0;
                    if ((u.role == _PyTRACE_USE_HOME ||
                         u.role == _PyTRACE_USE_COMMITTED) &&
                        ir->ins[u.value].keeper < n)
                    {
                        assert(erased == NULL || !erased[ir->ins[u.value].keeper]);
                        out_dead[ir->ins[u.value].keeper] = 0;
                    }
                }
            }
        }
    }
    if (out_ndead != NULL) {
        *out_ndead = ndead;
    }
    return 0;
}

/* ---- In-place compaction and splitting ---- */

static int
build_compact_remap(_PyJitIR *ir, const uint8_t *dead, JitRemap *remap)
{
    uint32_t n = ir->nins;
    if (alloc_remap(ir->zone, n, remap) < 0) {
        return -1;
    }
    uint32_t dst = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (dead[k]) {
            remap->values[k] = _PyJIT_NO_REF;
            remap->positions[k] = JIT_POS_ERASED;
        }
        else {
            remap->values[k] = (_PyJitRef)dst;
            remap->positions[k] = dst;
            dst++;
        }
    }
    remap->new_n = dst;
    /* Validate before mutating: no surviving instruction may reference a dead ref. */
    if (!ir->unchecked) {
        for (uint32_t k = 0; k < n; k++) {
            if (dead[k]) {
                continue;
            }
            const _PyJitIns *ins = &ir->ins[k];
            const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
            for (int i = 0; i < ins->nargs; i++) {
                if (args[i] >= n || remap->values[args[i]] == _PyJIT_NO_REF) {
                    return -1;
                }
            }
            if (ins->keeper != _PyJIT_NO_REF &&
                (ins->keeper >= n || remap->values[ins->keeper] == _PyJIT_NO_REF))
            {
                return -1;
            }
        }
    }
    return 0;
}

static void
apply_compact_inplace(_PyJitIR *ir, const uint8_t *dead, const JitRemap *remap)
{
    uint32_t n = ir->nins;
    uint32_t dst = 0;
    uint32_t new_noperands = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (dead[k]) {
            continue;
        }
        _PyJitIns ins = ir->ins[k];
        uint32_t src_args_off = ins.args;
        ins.args = new_noperands;
        for (int i = 0; i < ins.nargs; i++) {
            _PyJitRef old_arg = ir->operands[src_args_off + (uint32_t)i];
            ir->operands[new_noperands + (uint32_t)i] =
                old_arg < n ? remap->values[old_arg] : _PyJIT_NO_REF;
        }
        new_noperands += ins.nargs;
        if (ins.keeper != _PyJIT_NO_REF) {
            ins.keeper = ins.keeper < n ? remap->values[ins.keeper] : _PyJIT_NO_REF;
        }
        ir->ins[dst] = ins;
        if (ir->locs != NULL) {
            ir->locs[dst] = ir->locs[k];
        }
        dst++;
    }
    ir->nins = dst;
    ir->noperands = new_noperands;
}

int
_PyJitIR_CompactInPlaceWithBoundary(_PyJitIR *ir, const uint8_t *dead,
                                    const JitBoundaryOps *ops, void *owner,
                                    JitRemap *out_remap)
{
    if (ir == NULL || dead == NULL) {
        return -1;
    }
    JitRemap remap;
    if (build_compact_remap(ir, dead, &remap) < 0) {
        return -1;
    }
    void *prepared = NULL;
    if (ops != NULL && ops->prepare_remap != NULL) {
        if (ops->prepare_remap(owner, &remap, &prepared) < 0) {
            return -1;
        }
    }
    apply_compact_inplace(ir, dead, &remap);
    if (ops != NULL && ops->commit_remap != NULL) {
        ops->commit_remap(owner, prepared);
    }
    if (out_remap != NULL) {
        *out_remap = remap;
    }
    return 0;
}

int
_PyJitIR_CompactInPlace(_PyJitIR *ir, const uint8_t *dead, JitRemap *out_remap)
{
    return _PyJitIR_CompactInPlaceWithBoundary(ir, dead, NULL, NULL, out_remap);
}

int
_PyJitIR_Split(_PyJitZone *zone, const _PyJitIR *ir, uint32_t split_k,
               _PyJitIR **out_head, _PyJitIR **out_tail,
               JitRemap *out_tail_remap)
{
    if (zone == NULL || ir == NULL || split_k > ir->nins ||
        out_head == NULL || out_tail == NULL)
    {
        return -1;
    }
    uint32_t n = ir->nins;
    /* Verify that [split_k, n) is self-contained before allocating or publishing. */
    if (!ir->unchecked) {
        for (uint32_t k = split_k; k < n; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
            for (int i = 0; i < ins->nargs; i++) {
                if (args[i] < split_k || args[i] >= n) {
                    return -1;
                }
            }
            if (ins->keeper != _PyJIT_NO_REF &&
                (ins->keeper < split_k || ins->keeper >= n))
            {
                return -1;
            }
        }
    }
    _PyJitIR *head = _PyJitIR_New(zone, ir->kernel);
    _PyJitIR *tail = _PyJitIR_New(zone, ir->kernel);
    if (head == NULL || tail == NULL ||
        copy_ir_metadata(head, ir) < 0 ||
        copy_ir_metadata(tail, ir) < 0)
    {
        return -1;
    }
    JitRemap tail_remap;
    if (out_tail_remap != NULL) {
        if (alloc_remap(zone, n, &tail_remap) < 0) {
            return -1;
        }
    }
    for (uint32_t k = 0; k < split_k; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (_PyJitIR_EmitLike(head, ir, k, ins, _PyJitIR_Operands(ir, ins)) == _PyJIT_NO_REF) {
            return -1;
        }
    }
    for (uint32_t k = split_k; k < n; k++) {
        _PyJitIns proto = ir->ins[k];
        if (proto.nargs > _PyJIT_MAX_ARGS + 2) {
            return -1;
        }
        const _PyJitRef *src_args = _PyJitIR_Operands(ir, &ir->ins[k]);
        _PyJitRef nargs[_PyJIT_MAX_ARGS + 2];
        for (int i = 0; i < proto.nargs; i++) {
            nargs[i] = src_args[i] >= split_k
                ? (_PyJitRef)(src_args[i] - split_k)
                : _PyJIT_NO_REF;
        }
        if (proto.keeper != _PyJIT_NO_REF) {
            proto.keeper = proto.keeper >= split_k
                ? (_PyJitRef)(proto.keeper - split_k)
                : _PyJIT_NO_REF;
        }
        _PyJitRef nr = _PyJitIR_EmitLike(tail, ir, k, &proto, nargs);
        if (nr == _PyJIT_NO_REF) {
            return -1;
        }
        if (out_tail_remap != NULL) {
            tail_remap.values[k] = nr;
            tail_remap.positions[k] = (uint32_t)nr;
        }
    }
    if (out_tail_remap != NULL) {
        tail_remap.new_n = tail->nins;
        *out_tail_remap = tail_remap;
    }
    *out_head = head;
    *out_tail = tail;
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
