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
   a rebuild from stores[] (pycore_trace_pass.h) instead of an escape.

   The loads become the stored values.  The close, which ended the owner of
   each item the object held, becomes a close of each item that is not
   uncounted, where it stood, so every owner ends where it did.  The
   allocator's own failure (MemoryError) is gone with it.

   Requires FACTS and USES; each use of each allocation is visited once, so
   the pass is linear in the trace.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* The collector link writers that a sunk object takes with it: rows whose
 * only effect is on the links of their one operand */
static int
is_link_writer(uint16_t op)
{
    return op == _PyTRACE_OP_obj_TupleTrack;
}

static int
add_view(_PyTraceVirtual *v, _PyTraceRef ref, int64_t offset)
{
    if (v->nviews == _PyTRACE_VIRTUAL_MAX_VIEWS) {
        return 0;
    }
    v->view[v->nviews] = ref;
    v->view_offset[v->nviews++] = offset;
    return 1;
}

/* The byte offset of the member that field op ins reaches in the object at
 * offset: -1 when it reaches no fixed member (an indexed or pointed one) */
static int64_t
member_offset(const _PyTraceIns *ins, int64_t offset)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[ins->field];
    if (f->shape == _PyTRACE_SHAPE_SCALAR && ins->imm == -1) {
        return offset + f->offset;
    }
    if (f->shape == _PyTRACE_SHAPE_INLINE && ins->imm >= 0) {
        return offset + f->offset + ins->imm * f->size;
    }
    return -1;
}

/* One use of view i: whether the object stays virtual */
static int
visit_use(_PyTracePass *p, _PyTraceVirtual *v, uint32_t i, const _PyTraceUseOf *u)
{
    const _PyTraceIR *ir = p->ir;
    const _PyTraceIns *ins = &ir->ins[u->ins];
    const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
    _PyTraceRef view = v->view[i];
    if (u->role == _PyTRACE_USE_KEEPER) {
        /* A load of the object's field keeps its word by the object */
        return ins->op == _PyTRACE_OP_obj_LoadField;
    }
    if (u->role != _PyTRACE_USE_ARG) {
        return 0;
    }
    int64_t offset = v->view_offset[i];
    switch (ins->op) {
        case _PyTRACE_OP_val_AsObject:
            return add_view(v, (_PyTraceRef)u->ins, offset);
        case _PyTRACE_OP_obj_AddressAt: {
            _PyTraceRef at = _PyTraceRw_Resolve(p, args[1]);
            if (_PyTraceRw_Resolve(p, args[0]) != view || at == view ||
                ir->ins[at].op != _PyTRACE_OP_trace_Const) {
                return 0;
            }
            return add_view(v, (_PyTraceRef)u->ins,
                            offset + _PyTraceV_trace_Const_of(ir, at).value);
        }
        case _PyTRACE_OP_obj_InitField: {
            if (ins->nargs != 2 || _PyTraceRw_Resolve(p, args[0]) != view ||
                _PyTraceRw_Resolve(p, args[1]) == view ||
                v->nstores == _PyTRACE_VIRTUAL_MAX_STORES) {
                return 0;
            }
            int64_t at = member_offset(ins, offset);
            if (at < 0) {
                return 0;
            }
            v->stores[v->nstores++] = (_PyTraceVirtualStore){
                u->ins, at, ins->field, _PyTraceRw_Resolve(p, args[1])};
            return 1;
        }
        case _PyTRACE_OP_obj_LoadField: {
            if (ins->nargs != 1 || ins->own == _PyTRACE_OWN_OWNED ||
                v->nloads == _PyTRACE_VIRTUAL_MAX_LOADS) {
                return 0;
            }
            v->loads[v->nloads] = u->ins;
            v->load_offset[v->nloads++] = member_offset(ins, offset);
            return 1;
        }
        case _PyTRACE_OP_own_Close:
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
static _PyTraceRef
loaded_value(const _PyTracePass *p, const _PyTraceVirtual *v, uint32_t n)
{
    const _PyTraceIR *ir = p->ir;
    const _PyTraceIns *ld = &ir->ins[v->loads[n]];
    const _PyTraceIns *alloc = &ir->ins[v->alloc];
    if (ld->field == _PyTrace_Ops[alloc->op].sets && ld->imm == -1) {
        return _PyTraceRw_Resolve(p, _PyTraceIR_Operands(ir, alloc)[0]);
    }
    if (v->load_offset[n] < 0) {
        return _PyTRACE_NO_REF;
    }
    _PyTraceRef found = _PyTRACE_NO_REF;
    for (uint32_t i = 0; i < v->nstores; i++) {
        const _PyTraceVirtualStore *s = &v->stores[i];
        if (s->offset != v->load_offset[n]) {
            continue;
        }
        if (found != _PyTRACE_NO_REF || s->at > v->loads[n] ||
            _PyTrace_Fields[s->field].size != _PyTrace_Fields[ld->field].size) {
            return _PyTRACE_NO_REF;
        }
        found = s->value;
    }
    if (found == _PyTRACE_NO_REF || ir->ins[found].rep != ld->rep) {
        return _PyTRACE_NO_REF;
    }
    return found;
}

int
_PyTraceVirtual_Find(_PyTracePass *p, uint32_t alloc, _PyTraceVirtual *v)
{
    const _PyTraceIR *ir = p->ir;
    const _PyTraceIns *a = &ir->ins[alloc];
    if (!_PyTrace_Ops[a->op].fresh || a->rep != _PyTRACE_REP_WORD) {
        return 0;
    }
    *v = (_PyTraceVirtual){.alloc = alloc, .close = UINT32_MAX};
    add_view(v, (_PyTraceRef)alloc, 0);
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
        if (v->loads[n] > v->close || loaded_value(p, v, n) == _PyTRACE_NO_REF) {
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
    const _PyTraceIR *ir = p->ir;
    const _PyTraceFacts *facts = _PyTracePass_Facts(p);
    if (facts == NULL) {
        return -1;
    }
    for (uint32_t n = 0; n < v->nloads; n++) {
        _PyTraceRw_Replace(p, (_PyTraceRef)v->loads[n], loaded_value(p, v, n));
        _PyTraceRw_Erase(p, v->loads[n]);
    }
    /* The owners that the object held, each closed where the object was */
    _PyTraceIns close = ir->ins[v->close];
    for (uint32_t i = 0; i < v->nstores; i++) {
        const _PyTraceVirtualStore *s = &v->stores[i];
        const _PyTraceIns *value = &ir->ins[s->value];
        if (!_PyTrace_Fields[s->field].owned || value->rep != _PyTRACE_REP_WORD ||
            _PyTraceFacts_Uncounted(facts, s->value, v->close)) {
            continue;
        }
        close.nargs = 1;
        if (_PyTraceRw_InsertBefore(p, v->close, &close, &s->value) == _PyTRACE_NO_REF) {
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

int
_PyTracePass_Sink(_PyTracePass *p)
{
    const _PyTraceIR *ir = p->ir;
    if (_PyTracePass_DefUse(p) == NULL || _PyTracePass_Facts(p) == NULL) {
        return -1;
    }
    _PyTracePass_ForIns(p, k) {
        if (p->erased[k] || !_PyTrace_Ops[ir->ins[k].op].fresh) {
            continue;
        }
        _PyTraceVirtual v;
        if (_PyTraceVirtual_Find(p, k, &v) && sink(p, &v) < 0) {
            return -1;
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
