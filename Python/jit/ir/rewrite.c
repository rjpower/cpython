/*
 * Unified IR rewriter (JitRewriter), DCE liveness marking (_PyJitIR_MarkDead),
 * lockstep in-place compaction (_PyJitIR_CompactInPlace), and IR splitting
 * (_PyJitIR_Split).
 *
 * Implements both JIT_RW_EDIT (deferred Trace compaction with snapshot release
 * editing and in-place Method block edits with immediate keeper/terminator
 * consistency) and JIT_RW_REBUILD (streaming a fresh _PyJitIR with automatic
 * JitRemap values[] vs positions[] separation and two-phase JitBoundaryOps
 * publication). Preserves _PyJitIR.locs[], _PyJitIR.loctab, keeper links,
 * snapshot npre_releases, dirty flags, and JitChange masks automatically.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_rewrite.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* ---- Internal rewriter state ---- */

typedef struct {
    uint32_t at;
    JitLocId loc;
    _PyJitIns proto;
    _PyJitRef args[_PyJIT_MAX_ARGS + 2];
} JitRwInserted;

typedef struct {
    uint16_t base_snap;
    uint8_t where;              /* JitReleaseWhere */
    uint8_t has_replace;
    _PyJitRef replace;
    uint32_t nadd;
    _PyJitRef *add;
} JitRwSnapEdit;

struct JitRewriter {
    _PyJitIR *in;
    _PyJitIR *out;              /* REBUILD output IR */
    _PyJitIR *replacement;      /* optional full-IR replacement (e.g. unroll) */
    _PyJitZone *zone;
    JitRwMode mode;
    JitRwHost host;
    JitRemap map;               /* REBUILD remap */
    uint32_t n;                 /* snapshot of in->nins at Begin */
    uint32_t cursor;            /* Seek position for Insert */
    JitLocId cur_loc;           /* explicit loc override (JIT_LOC_NONE = inherit) */
    unsigned changes;           /* JitChange bitmask */
    uint8_t error;
    uint8_t aborted;

    /* Deferred JIT_RW_EDIT (inplace == 0) side tables */
    _PyJitRef *subst;
    uint8_t *erased;
    uint16_t *snap_of;
    uint8_t *close_mode_of;     /* lazily allocated: 0=unchanged, mode+1=override */
    _PyJitRef *members;
    _PyJitRef *members_next;
    _PyJitRef *members_tail;
    JitRwInserted *inserts;
    uint32_t ninserts, inserts_cap;
    JitRwSnapEdit *snap_edits;
    uint32_t nsnap_edits, snap_edits_cap;
};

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
    out->enum_sync_slot = in->enum_sync_slot;
    out->unchecked = in->unchecked;
    if (in->ncodes > 0 || in->nlframes > 0 || in->callees != NULL) {
        if (_PyJitIR_CopyFrames(out, in) < 0) {
            return -1;
        }
    }
    return 0;
}

static inline void
rw_mark_dirty(JitRewriter *rw, unsigned change_bits)
{
    rw->changes |= change_bits;
    if (rw->host.inplace && rw->in != NULL) {
        rw->in->epoch++;
    }
    if (rw->host.dirty_flag != NULL) {
        *rw->host.dirty_flag = 1;
    }
    if (rw->host.boundary != NULL && rw->host.boundary->mark_dirty != NULL) {
        rw->host.boundary->mark_dirty(rw->host.boundary_ctx);
    }
}

/* ---- Unified rewriter lifecycle ---- */

JitRewriter *
_PyJitRw_Begin(_PyJitIR *ir, JitRwMode mode, const JitRwHost *host)
{
    if (ir == NULL) {
        return NULL;
    }
    _PyJitZone *zone = (host != NULL && host->zone != NULL) ? host->zone : ir->zone;
    if (zone == NULL) {
        return NULL;
    }
    JitRewriter *rw = _PyJitZone_Alloc(zone, sizeof(JitRewriter));
    if (rw == NULL) {
        return NULL;
    }
    rw->in = ir;
    rw->zone = zone;
    rw->mode = mode;
    if (host != NULL) {
        rw->host = *host;
    }
    rw->host.zone = zone;
    rw->n = ir->nins;
    rw->cursor = ir->nins;
    rw->cur_loc = JIT_LOC_NONE;

    if (mode == JIT_RW_REBUILD) {
        _PyJitIR *out = _PyJitIR_New(zone, ir->kernel);
        if (out == NULL ||
            copy_ir_metadata(out, ir) < 0 ||
            alloc_remap(zone, ir->nins, &rw->map) < 0)
        {
            return NULL;
        }
        rw->out = out;
        return rw;
    }

    if (rw->host.inplace) {
        return rw;
    }

    /* Deferred JIT_RW_EDIT mode (Trace-JIT whole-trace passes). */
    uint32_t n = rw->n;
    rw->subst = _PyJitZone_Alloc(zone, ((size_t)n + 1) * sizeof(_PyJitRef));
    rw->erased = _PyJitZone_Alloc(zone, (size_t)n + 1);
    rw->snap_of = _PyJitZone_Alloc(zone, ((size_t)n + 1) * sizeof(uint16_t));
    if (rw->subst == NULL || rw->erased == NULL || rw->snap_of == NULL) {
        return NULL;
    }
    if (rw->host.track_members) {
        rw->members = _PyJitZone_Alloc(zone, ((size_t)n + 1) * sizeof(_PyJitRef));
        rw->members_next = _PyJitZone_Alloc(zone, ((size_t)n + 1) * sizeof(_PyJitRef));
        rw->members_tail = _PyJitZone_Alloc(zone, ((size_t)n + 1) * sizeof(_PyJitRef));
        if (rw->members == NULL || rw->members_next == NULL ||
            rw->members_tail == NULL)
        {
            return NULL;
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        if (rw->host.track_work) {
            _PyTrace_Work.steps++;
        }
        rw->subst[k] = (_PyJitRef)k;
        rw->snap_of[k] = ir->ins[k].snap;
        if (rw->host.track_members) {
            rw->members[k] = rw->members_tail[k] = (_PyJitRef)k;
            rw->members_next[k] = _PyJIT_NO_REF;
        }
    }
    return rw;
}

JitInsSpan
_PyJitRw_Input(const JitRewriter *rw)
{
    if (rw == NULL || rw->in == NULL) {
        return (JitInsSpan){NULL, NULL, 0};
    }
    return (JitInsSpan){rw->in->ins, rw->in->operands, rw->in->nins};
}

void
_PyJitRw_Abort(JitRewriter *rw)
{
    if (rw != NULL) {
        rw->aborted = 1;
        rw->error = 1;
    }
}

/* ---- Cursor, emission, cloning, and aliasing ---- */

void
_PyJitRw_Seek(JitRewriter *rw, uint32_t k)
{
    assert(rw != NULL);
    rw->cursor = k <= rw->n ? k : rw->n;
}

void
_PyJitRw_SeekLoc(JitRewriter *rw, JitLocId loc)
{
    assert(rw != NULL);
    rw->cur_loc = loc;
    if (rw->out != NULL) {
        rw->out->loc = loc;
    }
}

_PyJitRef
_PyJitRw_Emit(JitRewriter *rw, JitLocId loc,
              const _PyJitIns *proto, const _PyJitRef *args)
{
    if (rw == NULL || rw->error || rw->out == NULL || proto == NULL) {
        if (rw != NULL) {
            rw->error = 1;
        }
        return _PyJIT_NO_REF;
    }
    uint32_t saved_loc = rw->out->loc;
    rw->out->loc = loc;
    _PyJitRef nr = _PyJitIR_Emit(rw->out, proto, args);
    rw->out->loc = saved_loc;
    if (nr == _PyJIT_NO_REF) {
        rw->error = 1;
        return _PyJIT_NO_REF;
    }
    rw->map.new_n = rw->out->nins;
    rw_mark_dirty(rw, JIT_CHANGE_INSNS);
    return nr;
}

_PyJitRef
_PyJitRw_InsertBefore(JitRewriter *rw, uint32_t k,
                      const _PyJitIns *proto, const _PyJitRef *args)
{
    if (rw == NULL || rw->error || proto == NULL) {
        return _PyJIT_NO_REF;
    }
    if (rw->mode == JIT_RW_REBUILD) {
        JitLocId loc = rw->cur_loc;
        if (loc == JIT_LOC_NONE && rw->in->locs != NULL && rw->in->nins > 0) {
            uint32_t src_k = k < rw->in->nins ? k : rw->in->nins - 1;
            loc = rw->in->locs[src_k];
        }
        return _PyJitRw_Emit(rw, loc, proto, args);
    }
    assert(!rw->host.inplace);
    if (rw->host.track_work) {
        _PyTrace_Work.edits++;
    }
    if (rw->n + rw->ninserts + 1 >= _PyJIT_MAX_INS ||
        proto->nargs > _PyJIT_MAX_ARGS + 2)
    {
        rw->error = 1;
        return _PyJIT_NO_REF;
    }
    if (rw->ninserts == rw->inserts_cap) {
        uint32_t cap = rw->inserts_cap ? rw->inserts_cap * 2 : 16;
        void *more = _PyJitZone_Grow(rw->zone, rw->inserts,
                                     (size_t)rw->inserts_cap * sizeof(JitRwInserted),
                                     (size_t)cap * sizeof(JitRwInserted));
        if (more == NULL) {
            rw->error = 1;
            return _PyJIT_NO_REF;
        }
        rw->inserts = (JitRwInserted *)more;
        rw->inserts_cap = cap;
    }
    JitRwInserted *in = &rw->inserts[rw->ninserts];
    in->at = k;
    in->loc = rw->cur_loc;
    in->proto = *proto;
    if (proto->nargs > 0 && args != NULL) {
        memcpy(in->args, args, (size_t)proto->nargs * sizeof(_PyJitRef));
    }
    rw_mark_dirty(rw, JIT_CHANGE_INSNS);
    return (_PyJitRef)(rw->n + rw->ninserts++);
}

_PyJitRef
_PyJitRw_Insert(JitRewriter *rw, const _PyJitNode *node)
{
    if (rw == NULL || node == NULL) {
        return _PyJIT_NO_REF;
    }
    return _PyJitRw_InsertBefore(rw, rw->cursor, &node->ins,
                                 node->ins.nargs ? node->args : NULL);
}

_PyJitRef
_PyJitRw_CloneWithSnap(JitRewriter *rw, uint32_t k, uint16_t snap)
{
    if (rw == NULL || rw->error || rw->out == NULL || k >= rw->in->nins) {
        if (rw != NULL) {
            rw->error = 1;
        }
        return _PyJIT_NO_REF;
    }
    const _PyJitIR *in = rw->in;
    _PyJitIns proto = in->ins[k];
    if (proto.nargs > _PyJIT_MAX_ARGS + 2) {
        rw->error = 1;
        return _PyJIT_NO_REF;
    }
    const _PyJitRef *src_args = &in->operands[in->ins[k].args];
    _PyJitRef nargs[_PyJIT_MAX_ARGS + 2];
    for (int i = 0; i < proto.nargs; i++) {
        int is_back = (proto.op == _PyJIT_OP_core_Phi && i == 1);
        if (is_back) {
            nargs[i] = 0;
        }
        else {
            _PyJitRef mapped = _PyJitRemap_Value(&rw->map, src_args[i]);
            if (mapped == _PyJIT_NO_REF && !in->unchecked) {
                rw->error = 1;
                return _PyJIT_NO_REF;
            }
            nargs[i] = mapped;
        }
    }
    if (proto.keeper != _PyJIT_NO_REF) {
        _PyJitRef mapped_keeper = _PyJitRemap_Value(&rw->map, proto.keeper);
        if (mapped_keeper == _PyJIT_NO_REF && !in->unchecked) {
            rw->error = 1;
            return _PyJIT_NO_REF;
        }
        proto.keeper = mapped_keeper;
    }
    proto.snap = snap;
    _PyJitRef nr = _PyJitIR_EmitLike(rw->out, in, k, &proto, nargs);
    if (nr == _PyJIT_NO_REF) {
        rw->error = 1;
        return _PyJIT_NO_REF;
    }
    rw->map.values[k] = nr;
    rw->map.positions[k] = (uint32_t)nr;
    rw->map.new_n = rw->out->nins;
    return nr;
}

_PyJitRef
_PyJitRw_Clone(JitRewriter *rw, uint32_t k)
{
    if (rw == NULL || rw->error || rw->in == NULL || k >= rw->in->nins) {
        if (rw != NULL) {
            rw->error = 1;
        }
        return _PyJIT_NO_REF;
    }
    return _PyJitRw_CloneWithSnap(rw, k, rw->in->ins[k].snap);
}

void
_PyJitRw_Alias(JitRewriter *rw, uint32_t k, _PyJitRef to)
{
    if (rw == NULL || rw->error || k >= rw->map.old_n) {
        return;
    }
    assert(to == _PyJIT_NO_REF || to < rw->out->nins);
    rw->map.values[k] = to;
    rw->map.positions[k] = JIT_POS_ERASED;
    rw_mark_dirty(rw, JIT_CHANGE_INSNS);
}

_PyJitRef
_PyJitRw_MapRef(const JitRewriter *rw, _PyJitRef old_ref)
{
    if (rw == NULL) {
        return _PyJIT_NO_REF;
    }
    return _PyJitRemap_Value(&rw->map, old_ref);
}

const JitRemap *
_PyJitRw_Remap(const JitRewriter *rw)
{
    return rw != NULL ? &rw->map : NULL;
}

_PyJitIR *
_PyJitRw_OutIR(JitRewriter *rw)
{
    return rw != NULL ? rw->out : NULL;
}

/* ---- Edits (deferred Trace and in-place Method) ---- */

_PyJitRef
_PyJitRw_Resolve(const JitRewriter *rw, _PyJitRef v)
{
    if (rw == NULL || rw->subst == NULL) {
        return v;
    }
    while (v < rw->n && rw->subst[v] != v) {
        v = rw->subst[v];
    }
    return v;
}

int
_PyJitRw_IsErased(const JitRewriter *rw, uint32_t k)
{
    return rw != NULL && rw->erased != NULL && k < rw->n && rw->erased[k];
}

const uint8_t *
_PyJitRw_ErasedMask(const JitRewriter *rw)
{
    return rw != NULL ? rw->erased : NULL;
}

uint16_t
_PyJitRw_SnapOf(const JitRewriter *rw, uint32_t k)
{
    if (rw == NULL || k >= rw->n) {
        return _PyJIT_NO_SNAP;
    }
    if (rw->snap_of != NULL) {
        return rw->snap_of[k];
    }
    return rw->in->ins[k].snap;
}

int
_PyJitRw_HasEdits(const JitRewriter *rw)
{
    return rw != NULL && (rw->changes != JIT_CHANGE_NONE || rw->replacement != NULL);
}

int
_PyJitRw_HasReplacement(const JitRewriter *rw)
{
    return rw != NULL && rw->replacement != NULL;
}

_PyJitRef
_PyJitRw_MemberHead(const JitRewriter *rw, _PyJitRef v)
{
    if (rw == NULL || rw->members == NULL || v >= rw->n) {
        return _PyJIT_NO_REF;
    }
    return rw->members[v];
}

_PyJitRef
_PyJitRw_MemberNext(const JitRewriter *rw, _PyJitRef v)
{
    if (rw == NULL || rw->members_next == NULL || v >= rw->n) {
        return _PyJIT_NO_REF;
    }
    return rw->members_next[v];
}

void
_PyJitRw_Replace(JitRewriter *rw, _PyJitRef old_ref, _PyJitRef new_ref)
{
    assert(rw != NULL && rw->mode == JIT_RW_EDIT);
    if (rw->host.inplace) {
        _PyJitIR *ir = rw->in;
        for (uint32_t k = (uint32_t)old_ref + 1; k < ir->nins; k++) {
            _PyJitIns *ins = &ir->ins[k];
            _PyJitRef *args = &ir->operands[ins->args];
            for (int i = 0; i < ins->nargs; i++) {
                if (args[i] == old_ref) {
                    args[i] = new_ref;
                }
            }
            if (ins->keeper == old_ref) {
                ins->keeper = new_ref;
            }
        }
        if (rw->host.boundary != NULL && rw->host.boundary->replace_ref != NULL) {
            rw->host.boundary->replace_ref(rw->host.boundary_ctx, old_ref, new_ref);
        }
        rw_mark_dirty(rw, JIT_CHANGE_INSNS);
        return;
    }
    if (rw->host.track_work) {
        _PyTrace_Work.edits++;
    }
    new_ref = _PyJitRw_Resolve(rw, new_ref);
    rw->subst[old_ref] = new_ref;
    rw_mark_dirty(rw, JIT_CHANGE_INSNS);
    if (rw->host.track_members && new_ref < rw->n) {
        rw->members_next[rw->members_tail[new_ref]] = rw->members[old_ref];
        rw->members_tail[new_ref] = rw->members_tail[old_ref];
    }
}

void
_PyJitRw_Erase(JitRewriter *rw, uint32_t k)
{
    assert(rw != NULL && rw->mode == JIT_RW_EDIT);
    if (rw->host.inplace) {
        _PyJitIR *ir = rw->in;
        assert(k < ir->nins);
#if !defined(NDEBUG) || defined(Py_DEBUG)
        for (uint32_t j = k + 1; j < ir->nins; j++) {
            assert(ir->ins[j].keeper != (_PyJitRef)k);
        }
#endif
        ir->ins[k] = (_PyJitIns){
            .op = _PyJIT_OP_core_Const,
            .rep = _PyJIT_REP_I64,
            .nargs = 0,
            .own = _PyJIT_OWN_NONE,
            .keeper = _PyJIT_NO_REF,
            .snap = _PyJIT_NO_SNAP,
            .imm = 0,
        };
        rw_mark_dirty(rw, JIT_CHANGE_INSNS);
        return;
    }
    if (rw->host.track_work) {
        _PyTrace_Work.edits++;
    }
    assert(k < rw->n);
    rw->erased[k] = 1;
    rw_mark_dirty(rw, JIT_CHANGE_INSNS);
}

void
_PyJitRw_ReplaceIns(JitRewriter *rw, uint32_t k,
                    const _PyJitIns *proto, const _PyJitRef *args)
{
    assert(rw != NULL && rw->mode == JIT_RW_EDIT && rw->host.inplace);
    assert(proto != NULL);
    _PyJitIR *ir = rw->in;
    assert(k < ir->nins);
    _PyJitIns ins = *proto;
    if (ins.nargs == 0) {
        ins.args = ir->ins[k].args;
    }
    else if (ins.nargs <= ir->ins[k].nargs) {
        ins.args = ir->ins[k].args;
        memcpy(&ir->operands[ins.args], args, (size_t)ins.nargs * sizeof(_PyJitRef));
    }
    else {
        if (_PyJitZone_Reserve(ir->zone, (void **)&ir->operands, &ir->operands_cap,
                               ir->noperands, ins.nargs, sizeof(_PyJitRef)) < 0)
        {
            ir->error = 1;
            rw->error = 1;
            return;
        }
        ins.args = ir->noperands;
        memcpy(&ir->operands[ir->noperands], args, (size_t)ins.nargs * sizeof(_PyJitRef));
        ir->noperands += ins.nargs;
    }
    ir->ins[k] = ins;
    rw_mark_dirty(rw, JIT_CHANGE_INSNS);
}

void
_PyJitRw_SetCloseMode(JitRewriter *rw, uint32_t k, JitCloseMode mode)
{
    assert(rw != NULL && rw->mode == JIT_RW_EDIT);
    if (rw->host.inplace) {
        _PyJitIR_SetCloseMode(rw->in, k, mode);
        rw_mark_dirty(rw, JIT_CHANGE_OWNERSHIP);
        return;
    }
    assert(k < rw->n && rw->in->ins[k].op == _PyJIT_OP_own_Close);
    if (rw->close_mode_of == NULL) {
        rw->close_mode_of = _PyJitZone_Alloc(rw->zone, (size_t)rw->n + 1);
        if (rw->close_mode_of == NULL) {
            rw->error = 1;
            return;
        }
        memset(rw->close_mode_of, 0, (size_t)rw->n + 1);
    }
    rw->close_mode_of[k] = (uint8_t)((unsigned)mode + 1u);
    rw_mark_dirty(rw, JIT_CHANGE_OWNERSHIP);
}

static JitLocId
rw_resolve_fence_loc(const _PyJitIR *ir, uint32_t end_k)
{
    if (ir->locs != NULL && ir->nins > 0) {
        uint32_t src_k = (end_k > 0 && end_k <= ir->nins) ? (end_k - 1) : (ir->nins - 1);
        if (ir->locs[src_k] != JIT_LOC_NONE) {
            return ir->locs[src_k];
        }
    }
    if (ir->loctab != NULL) {
        JitLocEntry syn = {
            .parent = JIT_LOC_NONE,
            .cw = JIT_LOC_NO_CW,
            .aux = JIT_LOC_NO_AUX,
            .code = 0,
            .tpl = JIT_LOC_NO_TPL,
            .macro = 0,
            .kind = (uint8_t)JIT_LOC_SYNTHETIC,
            .flags = 0,
        };
        return _PyJitLocTable_Append(ir->loctab, &syn);
    }
    return JIT_LOC_NONE;
}

int
_PyJitRw_EmitCloseGroup(JitRewriter *rw, const JitCloseGroup *group,
                        uint16_t fence_snap)
{
    if (rw == NULL || rw->error || group == NULL) {
        return -1;
    }
    _PyJitIR *ir = rw->in;
    if (group->first > group->end || group->end > ir->nins) {
        rw->error = 1;
        return -1;
    }
    int want_fence = (group->mode == JIT_CLOSE_NODRAIN &&
                      fence_snap != _PyJIT_NO_SNAP);
    _PyJitIns fence = {
        .op = _PyJIT_OP_own_DrainFence,
        .rep = _PyJIT_REP_NONE,
        .nargs = 0,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = fence_snap,
        .field = _PyJIT_FIELD_COUNT,
        .imm = group->check_switch ? _PyJIT_DRAIN_FENCE_SWITCH
                                   : _PyJIT_DRAIN_FENCE_FINALIZERS,
    };

    if (rw->mode == JIT_RW_REBUILD) {
        for (uint32_t k = group->first; k < group->end; k++) {
            _PyJitRef nr = _PyJitRw_Clone(rw, k);
            if (nr == _PyJIT_NO_REF) {
                return -1;
            }
            const _PyJitIns *orig = &ir->ins[k];
            if (orig->op == _PyJIT_OP_own_Close &&
                _PyJitClose_MayInvokeDealloc(orig))
            {
                JitCloseMode cur = _PyJitClose_Mode(orig);
                if (group->mode == JIT_CLOSE_SAFE_DEALLOC ||
                    (group->mode == JIT_CLOSE_NODRAIN && cur == JIT_CLOSE_DRAINING))
                {
                    _PyJitIR_SetCloseMode(rw->out, nr, group->mode);
                    rw_mark_dirty(rw, JIT_CHANGE_OWNERSHIP);
                }
            }
        }
        if (want_fence) {
            JitLocId loc = rw_resolve_fence_loc(ir, group->end);
            if (_PyJitRw_Emit(rw, loc, &fence, NULL) == _PyJIT_NO_REF) {
                return -1;
            }
        }
        return rw->error ? -1 : 0;
    }

    /* JIT_RW_EDIT (in-place Method or deferred Trace) */
    for (uint32_t k = group->first; k < group->end; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_own_Close && _PyJitClose_MayInvokeDealloc(ins)) {
            JitCloseMode cur = _PyJitClose_Mode(ins);
            if (group->mode == JIT_CLOSE_SAFE_DEALLOC ||
                (group->mode == JIT_CLOSE_NODRAIN && cur == JIT_CLOSE_DRAINING))
            {
                _PyJitRw_SetCloseMode(rw, k, group->mode);
                if (rw->error) {
                    return -1;
                }
            }
        }
    }
    if (want_fence) {
        if (rw->host.inplace) {
            assert(group->end == ir->nins);
            JitLocId saved = _PyJitIR_CurLoc(ir);
            if (saved == JIT_LOC_NONE) {
                _PyJitIR_SetCurLoc(ir, rw_resolve_fence_loc(ir, group->end));
            }
            _PyJitRef fr = _PyJitIR_Emit(ir, &fence, NULL);
            _PyJitIR_SetCurLoc(ir, saved);
            if (fr == _PyJIT_NO_REF) {
                rw->error = 1;
                return -1;
            }
            rw_mark_dirty(rw, JIT_CHANGE_INSNS | JIT_CHANGE_OWNERSHIP);
        }
        else {
            if (_PyJitRw_InsertBefore(rw, group->end, &fence, NULL) == _PyJIT_NO_REF) {
                return -1;
            }
        }
    }
    return rw->error ? -1 : 0;
}

void
_PyJitRw_SetCloseTypeHint(JitRewriter *rw, uint32_t k, uint8_t type_hint)
{
    assert(rw != NULL && rw->mode == JIT_RW_EDIT && rw->host.inplace);
    _PyJitIR_SetCloseTypeHint(rw->in, k, type_hint);
    rw_mark_dirty(rw, JIT_CHANGE_OWNERSHIP);
}

void
_PyJitRw_ShareSnap(JitRewriter *rw, uint32_t k, uint16_t snap)
{
    assert(rw != NULL && rw->mode == JIT_RW_EDIT && !rw->host.inplace);
    if (rw->host.track_work) {
        _PyTrace_Work.edits++;
    }
    assert(k < rw->n);
    rw->snap_of[k] = snap;
    rw_mark_dirty(rw, JIT_CHANGE_SNAPSHOTS);
}

uint16_t
_PyJitRw_EditSnap(JitRewriter *rw, uint16_t base_snap,
                  const JitReleaseEdit *edit)
{
    assert(rw != NULL && rw->mode == JIT_RW_EDIT && !rw->host.inplace);
    if (rw->host.track_work) {
        _PyTrace_Work.edits++;
    }
    if (base_snap == _PyJIT_NO_SNAP || base_snap >= rw->in->nsnaps) {
        return _PyJIT_NO_SNAP;
    }
    if (edit == NULL || edit->nadd == 0) {
        return base_snap;
    }
    uint32_t handle = rw->in->nsnaps + rw->nsnap_edits;
    if (handle >= _PyJIT_NO_SNAP) {
        return _PyJIT_NO_SNAP;
    }
    if (rw->nsnap_edits == rw->snap_edits_cap) {
        uint32_t cap = rw->snap_edits_cap ? rw->snap_edits_cap * 2 : 8;
        void *more = _PyJitZone_Grow(rw->zone, rw->snap_edits,
                                     (size_t)rw->snap_edits_cap * sizeof(JitRwSnapEdit),
                                     (size_t)cap * sizeof(JitRwSnapEdit));
        if (more == NULL) {
            rw->error = 1;
            return _PyJIT_NO_SNAP;
        }
        rw->snap_edits = (JitRwSnapEdit *)more;
        rw->snap_edits_cap = cap;
    }
    _PyJitRef *copy = _PyJitZone_Alloc(rw->zone,
                                       (size_t)edit->nadd * sizeof(_PyJitRef));
    if (copy == NULL) {
        rw->error = 1;
        return _PyJIT_NO_SNAP;
    }
    memcpy(copy, edit->add, (size_t)edit->nadd * sizeof(_PyJitRef));
    JitRwSnapEdit *se = &rw->snap_edits[rw->nsnap_edits++];
    se->base_snap = base_snap;
    se->where = (uint8_t)edit->where;
    se->has_replace = edit->has_replace;
    se->replace = edit->has_replace ? edit->replace : _PyJIT_NO_REF;
    se->nadd = edit->nadd;
    se->add = copy;
    rw_mark_dirty(rw, JIT_CHANGE_SNAPSHOTS);
    return (uint16_t)handle;
}

void
_PyJitRw_SetReplacement(JitRewriter *rw, _PyJitIR *replacement)
{
    assert(rw != NULL);
    rw->replacement = replacement;
    if (replacement != NULL) {
        rw_mark_dirty(rw, JIT_CHANGE_INSNS);
    }
}

/* ---- Deferred compaction commit (Trace-JIT) ---- */

static int
keeps_release(const JitRewriter *rw, _PyJitRef v)
{
    return _PyJitRw_Resolve(rw, v) == v && (v >= rw->n || !rw->erased[v]);
}

typedef struct {
    const JitRewriter *rw;
    _PyJitIR *out;
    JitRemap map;
    _PyJitRef *ins_to;        /* where each inserted value (n + i) went */
    uint16_t *snap_to;        /* where each base or edited snapshot went */
    _PyJitRef *pre_buf;
    _PyJitRef *post_buf;
} JitRwCommitter;

static inline _PyJitRef
resolve_mapped(const JitRwCommitter *c, _PyJitRef v)
{
    _PyJitRef r = _PyJitRw_Resolve(c->rw, v);
    if (r < c->rw->n) {
        return c->map.values[r];
    }
    uint32_t idx = (uint32_t)r - c->rw->n;
    return idx < c->rw->ninserts ? c->ins_to[idx] : _PyJIT_NO_REF;
}

static _PyJitRef
commit_deferred_ins(JitRwCommitter *c, _PyJitIns proto, const _PyJitRef *args,
                    uint16_t snap, JitLocId loc)
{
    const JitRewriter *rw = c->rw;
    const _PyJitIR *ir = rw->in;
    _PyJitIR *out = c->out;
    _PyJitRef nargs[_PyJIT_MAX_ARGS + 2];
    for (int i = 0; i < proto.nargs; i++) {
        int back = (proto.op == _PyJIT_OP_core_Phi && i == 1);
        nargs[i] = back ? 0 : resolve_mapped(c, args[i]);
    }
    if (proto.keeper != _PyJIT_NO_REF) {
        proto.keeper = resolve_mapped(c, proto.keeper);
    }
    if (snap != _PyJIT_NO_SNAP && c->snap_to[snap] == _PyJIT_NO_SNAP) {
        uint16_t base_snap = snap;
        const JitRwSnapEdit *se = NULL;
        if (snap >= ir->nsnaps) {
            se = &rw->snap_edits[snap - ir->nsnaps];
            base_snap = se->base_snap;
        }
        const _PyJitSnap *s = &ir->snaps[base_snap];
        JitReleaseList orig = _PyJitIR_SnapReleases(ir, base_snap);
        uint32_t npre = 0;
        uint32_t npost = 0;
        if (se != NULL && se->where == JIT_RELEASE_PRE_DRAIN && se->has_replace) {
            int spliced = 0;
            for (uint32_t r = 0; r < orig.npre; r++) {
                if (!spliced && orig.pre[r] == se->replace) {
                    spliced = 1;
                    for (uint32_t a = 0; a < se->nadd; a++) {
                        if (keeps_release(rw, se->add[a])) {
                            c->pre_buf[npre++] = se->add[a];
                        }
                    }
                    continue;
                }
                if (keeps_release(rw, orig.pre[r])) {
                    c->pre_buf[npre++] = orig.pre[r];
                }
            }
        }
        else {
            /* New pre-drain additions (remaining elements of an inner closing
             * container) finish closing before any outer pre-drain releases. */
            if (se != NULL && se->where == JIT_RELEASE_PRE_DRAIN) {
                for (uint32_t a = 0; a < se->nadd; a++) {
                    if (keeps_release(rw, se->add[a])) {
                        c->pre_buf[npre++] = se->add[a];
                    }
                }
            }
            for (uint32_t r = 0; r < orig.npre; r++) {
                if (keeps_release(rw, orig.pre[r])) {
                    c->pre_buf[npre++] = orig.pre[r];
                }
            }
        }
        if (se != NULL && se->where == JIT_RELEASE_POST_DRAIN && se->has_replace) {
            int spliced = 0;
            for (uint32_t r = 0; r < orig.npost; r++) {
                if (!spliced && orig.post[r] == se->replace) {
                    spliced = 1;
                    for (uint32_t a = 0; a < se->nadd; a++) {
                        if (keeps_release(rw, se->add[a])) {
                            c->post_buf[npost++] = se->add[a];
                        }
                    }
                    continue;
                }
                if (keeps_release(rw, orig.post[r])) {
                    c->post_buf[npost++] = orig.post[r];
                }
            }
        }
        else {
            for (uint32_t r = 0; r < orig.npost; r++) {
                if (keeps_release(rw, orig.post[r])) {
                    c->post_buf[npost++] = orig.post[r];
                }
            }
            if (se != NULL && se->where == JIT_RELEASE_POST_DRAIN) {
                for (uint32_t a = 0; a < se->nadd; a++) {
                    if (keeps_release(rw, se->add[a])) {
                        c->post_buf[npost++] = se->add[a];
                    }
                }
            }
        }
        JitReleaseList rel = { c->pre_buf, npre, c->post_buf, npost };
        uint16_t to_snap = _PyJitIR_SnapshotEx(out, s->kind, s->word, s->raise_entry,
                                               &ir->frames[s->frames], s->nframes,
                                               &ir->homes[s->homes], s->nhomes,
                                               rel);
        if (to_snap == _PyJIT_NO_SNAP) {
            return _PyJIT_NO_REF;
        }
        if (s->kind == _PyJIT_SNAP_CONT) {
            const _PyTraceCont *ct = &ir->conts[s->cont];
            if (_PyJitIR_Continue(out, to_snap, ct, &ir->cont_values[ct->values],
                                  ct->nvalues) < 0)
            {
                return _PyJIT_NO_REF;
            }
        }
        _PyTraceUsesMut it;
        _PyTraceUseMut u;
        _PyTraceUsesMut_Snap(&it, out, to_snap);
        while (_PyTraceUsesMut_Next(&it, &u)) {
            *u.at = resolve_mapped(c, u.value);
        }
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
                 _PyJitRw_Resolve(rw, was->value) != was->value) &&
                out->ins[home->value].own == _PyJIT_OWN_OWNED)
            {
                home->restore = _PyJIT_RESTORE_DUP;
            }
        }
        c->snap_to[snap] = to_snap;
    }
    proto.snap = snap == _PyJIT_NO_SNAP ? _PyJIT_NO_SNAP : c->snap_to[snap];
    uint32_t saved_loc = out->loc;
    out->loc = loc;
    _PyJitRef nr = _PyJitIR_Emit(out, &proto, nargs);
    out->loc = saved_loc;
    return nr;
}

static _PyJitIR *
commit_deferred(JitRewriter *rw)
{
    const _PyJitIR *ir = rw->in;
    uint32_t n = rw->n;
    uint32_t total = n + rw->ninserts;
    const JitRwInserted *ins = rw->inserts;
    _PyJitZone *zone = rw->zone;
    JitRwCommitter c = {.rw = rw};

    c.out = _PyJitIR_New(zone, ir->kernel);
    if (c.out == NULL ||
        copy_ir_metadata(c.out, ir) < 0 ||
        alloc_remap(zone, n, &c.map) < 0)
    {
        return NULL;
    }
    uint32_t total_snaps = ir->nsnaps + rw->nsnap_edits;
    c.ins_to = _PyJitZone_Alloc(zone, ((size_t)rw->ninserts + 1) * sizeof(_PyJitRef));
    c.snap_to = _PyJitZone_Alloc(zone, ((size_t)total_snaps + 1) * sizeof(uint16_t));
    uint32_t most_base = 1;
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        if (ir->snaps[i].nreleases > most_base) {
            most_base = ir->snaps[i].nreleases;
        }
    }
    uint32_t most_add = 0;
    for (uint32_t i = 0; i < rw->nsnap_edits; i++) {
        if (rw->snap_edits[i].nadd > most_add) {
            most_add = rw->snap_edits[i].nadd;
        }
    }
    uint32_t rel_cap = most_base + most_add;
    c.pre_buf = _PyJitZone_Alloc(zone, (size_t)rel_cap * sizeof(_PyJitRef));
    c.post_buf = _PyJitZone_Alloc(zone, (size_t)rel_cap * sizeof(_PyJitRef));
    uint32_t *insert_at = _PyJitZone_Alloc(zone, ((size_t)n + 2) * sizeof(uint32_t));
    uint32_t *order = _PyJitZone_Alloc(zone, ((size_t)rw->ninserts + 1) * sizeof(uint32_t));
    _PyJitRef *next = _PyJitZone_Alloc(zone, ((size_t)n + 1) * sizeof(_PyJitRef));
    if (c.ins_to == NULL || c.snap_to == NULL || c.pre_buf == NULL ||
        c.post_buf == NULL || insert_at == NULL || order == NULL || next == NULL)
    {
        return NULL;
    }
    memset(c.snap_to, 0xFF, ((size_t)total_snaps + 1) * sizeof(uint16_t));
    for (uint32_t i = 0; i < rw->ninserts; i++) {
        c.ins_to[i] = _PyJIT_NO_REF;
    }
    for (uint32_t i = 0; i < rw->ninserts; i++) {
        insert_at[ins[i].at + 1]++;
    }
    for (uint32_t k = 0; k <= n; k++) {
        insert_at[k + 1] += insert_at[k];
    }
    for (uint32_t i = 0; i < rw->ninserts; i++) {
        order[insert_at[ins[i].at]++] = i;
    }
    for (uint32_t k = n + 1; k > 0; k--) {
        insert_at[k] = insert_at[k - 1];
    }
    insert_at[0] = 0;

    for (uint32_t k = 0; k <= n; k++) {
        for (uint32_t j = insert_at[k]; j < insert_at[k + 1]; j++) {
            const JitRwInserted *in = &ins[order[j]];
            JitLocId loc = in->loc;
            if (loc == JIT_LOC_NONE && ir->locs != NULL && n > 0) {
                loc = ir->locs[k < n ? k : n - 1];
            }
            c.ins_to[order[j]] = commit_deferred_ins(
                &c, in->proto, in->args, in->proto.snap, loc);
            if (c.ins_to[order[j]] == _PyJIT_NO_REF) {
                return NULL;
            }
        }
        if (k == n) {
            continue;
        }
        if (rw->erased[k]) {
            _PyJitRef resolved = _PyJitRw_Resolve(rw, (_PyJitRef)k);
            if (resolved != k) {
                c.map.values[k] = resolve_mapped(&c, resolved);
                c.map.positions[k] = JIT_POS_ERASED;
            }
            continue;
        }
        _PyJitIns proto = ir->ins[k];
        if (rw->close_mode_of != NULL && rw->close_mode_of[k] != 0 &&
            proto.op == _PyJIT_OP_own_Close)
        {
            JitCloseMode nm = (JitCloseMode)(rw->close_mode_of[k] - 1u);
            proto.imm = _PyJitClose_EncodeImm(nm, _PyJitClose_TypeHint(proto.imm));
        }
        JitLocId loc = ir->locs != NULL ? ir->locs[k] : JIT_LOC_NONE;
        _PyJitRef nr = commit_deferred_ins(&c, proto, &ir->operands[proto.args],
                                           rw->snap_of[k], loc);
        if (nr == _PyJIT_NO_REF) {
            return NULL;
        }
        c.map.values[k] = nr;
        c.map.positions[k] = (uint32_t)nr;
    }
    _PyJitIR *out = c.out;
    if (out->error) {
        return NULL;
    }
    for (uint32_t k = 0; k < n; k++) {
        if (rw->host.track_work) {
            _PyTrace_Work.steps++;
        }
        if (c.map.positions[k] != JIT_POS_ERASED &&
            ir->ins[k].op == _PyJIT_OP_core_Phi)
        {
            _PyJitRef back = resolve_mapped(&c, _PyJitV_core_Phi_of(ir, k).back);
            _PyJitIR_SetPhiBack(out, (_PyJitRef)c.map.positions[k], back);
        }
    }
    next[n] = (_PyJitRef)out->nins;
    for (uint32_t k = n; k-- > 0; ) {
        next[k] = c.map.positions[k] != JIT_POS_ERASED
            ? (_PyJitRef)c.map.positions[k] : next[k + 1];
    }
    for (uint32_t i = 0; i < ir->nelided; i++) {
        const _PyTraceElided *e = &ir->elided[i];
        _PyJitRef cond = _PyJitRw_Resolve(rw, e->cond);
        _PyJitRef mapped_cond = cond < total ? resolve_mapped(&c, cond) : _PyJIT_NO_REF;
        if (mapped_cond == _PyJIT_NO_REF) {
            continue;
        }
        if (out->error ||
            _PyJitZone_Reserve(zone, (void **)&out->elided, &out->elided_cap,
                               out->nelided, 1, sizeof(_PyTraceElided)) < 0)
        {
            return NULL;
        }
        out->elided[out->nelided++] = (_PyTraceElided){
            next[e->at < n ? e->at : n], mapped_cond, e->want};
    }
    for (uint32_t i = 0; i < ir->ndeps; i++) {
        const _PyTraceDep *d = &ir->deps[i];
        if (d->at >= n || c.map.positions[d->at] == JIT_POS_ERASED) {
            continue;
        }
        _PyJitRef by = d->by < total ? resolve_mapped(&c, d->by) : _PyJIT_NO_REF;
        if (_PyJitIR_Depend(out, c.map.positions[d->at], by, d->want) < 0) {
            return NULL;
        }
    }
    if (out->error) {
        return NULL;
    }
    return out;
}

JitChange
_PyJitRw_Commit(JitRewriter *rw)
{
    if (rw == NULL || rw->aborted || rw->error) {
        return JIT_CHANGE_ERROR;
    }
    if (rw->mode == JIT_RW_REBUILD) {
        if (rw->out == NULL || rw->out->error) {
            return JIT_CHANGE_ERROR;
        }
        rw->map.new_n = rw->out->nins;
        void *prepared = NULL;
        const JitBoundaryOps *ops = rw->host.boundary;
        if (ops != NULL && ops->prepare_remap != NULL) {
            if (ops->prepare_remap(rw->host.boundary_ctx, &rw->map, &prepared) < 0) {
                return JIT_CHANGE_ERROR;
            }
        }
        if (rw->host.copy_snaps) {
            rw->out->snaps = rw->in->snaps;
            rw->out->nsnaps = rw->in->nsnaps;
            rw->out->snaps_cap = rw->in->snaps_cap;
            rw->out->frames = rw->in->frames;
            rw->out->nframes = rw->in->nframes;
            rw->out->frames_cap = rw->in->frames_cap;
        }
        if (rw->host.target_ir != NULL) {
            *rw->host.target_ir = rw->out;
        }
        if (ops != NULL && ops->publish_ir != NULL) {
            ops->publish_ir(rw->host.boundary_ctx, rw->out);
        }
        if (ops != NULL && ops->commit_remap != NULL) {
            ops->commit_remap(rw->host.boundary_ctx, prepared);
        }
        rw_mark_dirty(rw, JIT_CHANGE_INSNS);
        return (JitChange)rw->changes;
    }

    if (rw->host.inplace) {
        if (rw->in->error) {
            return JIT_CHANGE_ERROR;
        }
        return (JitChange)rw->changes;
    }

    /* Deferred JIT_RW_EDIT commit. */
    _PyJitIR *out = NULL;
    if (rw->replacement != NULL) {
        out = rw->replacement;
    }
    else {
        out = commit_deferred(rw);
        if (out == NULL) {
            rw->error = 1;
            return JIT_CHANGE_ERROR;
        }
    }
    if (rw->host.target_ir != NULL) {
        *rw->host.target_ir = out;
    }
    if (rw->host.boundary != NULL && rw->host.boundary->publish_ir != NULL) {
        rw->host.boundary->publish_ir(rw->host.boundary_ctx, out);
    }
    return (JitChange)(rw->changes ? rw->changes : JIT_CHANGE_INSNS);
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
        const _PyJitRef *args = &ir->operands[ins->args];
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
build_compact_remap(_PyJitIR *ir, const uint8_t *dead, JitRemap *remap,
                    uint32_t *out_noperands)
{
    uint32_t n = ir->nins;
    if (alloc_remap(ir->zone, n, remap) < 0) {
        return -1;
    }
    uint32_t dst = 0;
    uint32_t needed_operands = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (dead[k]) {
            remap->values[k] = _PyJIT_NO_REF;
            remap->positions[k] = JIT_POS_ERASED;
        }
        else {
            remap->values[k] = (_PyJitRef)dst;
            remap->positions[k] = dst;
            needed_operands += (uint32_t)ir->ins[k].nargs;
            dst++;
        }
    }
    remap->new_n = dst;
    if (!ir->unchecked) {
        for (uint32_t k = 0; k < n; k++) {
            if (dead[k]) {
                continue;
            }
            const _PyJitIns *ins = &ir->ins[k];
            const _PyJitRef *args = &ir->operands[ins->args];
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
    *out_noperands = needed_operands;
    return 0;
}

static void
apply_compact_inplace(_PyJitIR *ir, const uint8_t *dead, const JitRemap *remap,
                      _PyJitRef *new_operands, uint32_t new_operands_cap)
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
            new_operands[new_noperands + (uint32_t)i] =
                old_arg < n ? remap->values[old_arg] : _PyJIT_NO_REF;
        }
        new_noperands += (uint32_t)ins.nargs;
        if (ins.keeper != _PyJIT_NO_REF) {
            ins.keeper = ins.keeper < n ? remap->values[ins.keeper] : _PyJIT_NO_REF;
        }
        ir->ins[dst] = ins;
        if (ir->locs != NULL) {
            ir->locs[dst] = ir->locs[k];
        }
        dst++;
    }
    if (new_operands != NULL) {
        ir->operands = new_operands;
        ir->operands_cap = new_operands_cap;
    }
    ir->nins = dst;
    ir->noperands = new_noperands;
    ir->epoch++;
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
    uint32_t needed_operands = 0;
    if (build_compact_remap(ir, dead, &remap, &needed_operands) < 0) {
        return -1;
    }
    /* Compact into a fresh operand pool so out-of-order operand slices from
     * _PyJitRw_ReplaceIns growth can never alias surviving later operands. */
    _PyJitRef *new_operands = NULL;
    if (needed_operands > 0) {
        new_operands = _PyJitZone_Alloc(
            ir->zone, (size_t)needed_operands * sizeof(_PyJitRef));
        if (new_operands == NULL) {
            return -1;
        }
    }
    void *prepared = NULL;
    if (ops != NULL && ops->prepare_remap != NULL) {
        if (ops->prepare_remap(owner, &remap, &prepared) < 0) {
            return -1;
        }
    }
    apply_compact_inplace(ir, dead, &remap, new_operands, needed_operands);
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
    if (!ir->unchecked) {
        for (uint32_t k = split_k; k < n; k++) {
            const _PyJitIns *ins = &ir->ins[k];
            const _PyJitRef *args = &ir->operands[ins->args];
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
        if (_PyJitIR_EmitLike(head, ir, k, ins, &ir->operands[ins->args]) == _PyJIT_NO_REF) {
            return -1;
        }
    }
    for (uint32_t k = split_k; k < n; k++) {
        _PyJitIns proto = ir->ins[k];
        if (proto.nargs > _PyJIT_MAX_ARGS + 2) {
            return -1;
        }
        const _PyJitRef *src_args = &ir->operands[ir->ins[k].args];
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
