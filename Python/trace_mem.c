/* The emitter's memory rules (Include/internal/pycore_trace_pass.h; passes
   5 and 6 of jit.md 6.8): load CSE and store-to-load forwarding, keyed on
   field ids.

   The emitter notes each load and store it appends: per access (field,
   object, index), the value the last one left there and where.  A later
   load of the same access is that value unless a write that may reach it
   came in between (WRITES, whose alias rule is _PyTraceIR_MayAlias()).  A
   load that takes the home's owner is the trace's one count and is never
   replaced.  trace.Loop drops what the loads know: a store later in the
   body changes a field for the next iteration.  In a peeled loop a load
   from before trace.Loop stays known where it is invariant: no write of
   the peeled iteration, and so none of the loop, may reach it
   (trace_fold.c).  A stored value never crosses trace.Loop.

   A store that gives the field's old owner, where the trace knows the
   load (borrowed or uncounted) the field still holds, names it as its
   keeper: its
   result is the load's word with the field's count (FACTS, ROOTS), which
   pass 7 checks.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

static int
same_access(const _PyTraceAccess *a, const _PyTraceAccess *b)
{
    return a->field == b->field && a->obj == b->obj && a->index == b->index &&
           (a->index != _PyTRACE_NO_REF || a->at == b->at);
}

/* Whether a store's value may stand for later loads: the trace's ownership
 * of it stays as the IR states, because the field does not own or the
 * value is uncounted */
static int
forwardable(const _PyTraceEmitter *em, uint16_t field, _PyTraceRef v, uint32_t at)
{
    const _PyTraceIns *ins = &em->ir->ins[v];
    if (ins->rep != _PyTrace_Fields[field].rep) {
        return 0;
    }
    if (!_PyTrace_Fields[field].owned || ins->rep != _PyTRACE_REP_WORD) {
        return 1;
    }
    return _PyTraceFacts_Uncounted(&em->facts, v, at);
}

static uint32_t
hash_access(const _PyTraceAccess *a)
{
    uint64_t h = (uint64_t)a->field * 0x9E3779B97F4A7C15ULL;
    h = (h ^ a->obj) * 0x100000001B3ULL;
    h = (h ^ a->index) * 0x100000001B3ULL;
    if (a->index == _PyTRACE_NO_REF) {
        h = (h ^ (uint64_t)a->at) * 0x100000001B3ULL;
    }
    return (uint32_t)(h ^ (h >> 29));
}

/* The slot of access a: its entry, or the free slot it would take */
static _PyTraceMemEntry *
mem_slot(_PyTraceEmitter *em, const _PyTraceAccess *a)
{
    uint32_t h = hash_access(a) & (em->mem_cap - 1);
    while (em->mem[h].used && !same_access(&em->mem[h].access, a)) {
        h = (h + 1) & (em->mem_cap - 1);
    }
    return &em->mem[h];
}

/* What the field of access a holds as the trace knows it: the value of the
 * last load or store of it with no write that may reach it since (and none
 * from before the loop but an invariant load), or NO_REF; *stored: a store
 * left it */
static _PyTraceRef
mem_lookup(_PyTraceEmitter *em, const _PyTraceAccess *a, int *stored)
{
    if (em->mem_cap == 0) {
        return _PyTRACE_NO_REF;
    }
    _PyTraceMemEntry *e = mem_slot(em, a);
    if (!e->used || e->dead) {
        return _PyTRACE_NO_REF;
    }
    if (em->loop != UINT32_MAX && e->at < em->loop &&
        !(em->inv != NULL && e->value == e->at && (em->inv[e->at] & _PyTRACE_INV_YES))) {
        e->dead = 1;
        return _PyTRACE_NO_REF;
    }
    /* Writes only accumulate, so the ones already checked need no repeat */
    const _PyTraceWrites *w = &em->writes;
    const _PyTraceWriteList *all = &w->field[a->field].all;
    uint32_t nw = all->n;
    uint32_t from = e->at;
    if (e->checked && all->pos[e->checked - 1] > from) {
        from = all->pos[e->checked - 1];
    }
    if (_PyTraceWrites_Between(w, a, from, UINT32_MAX, UINT32_MAX, NULL) != UINT32_MAX) {
        e->dead = 1;
        return _PyTRACE_NO_REF;
    }
    e->checked = nw;
    *stored = em->ir->ins[e->at].op != _PyTRACE_OP_obj_LoadField;
    return e->value;
}

static int
mem_grow(_PyTraceEmitter *em)
{
    uint32_t old_cap = em->mem_cap;
    _PyTraceMemEntry *old = em->mem;
    uint32_t cap = old_cap ? old_cap * 2 : 256;
    em->mem = _PyTraceZone_Alloc(em->ir->zone, cap * sizeof(_PyTraceMemEntry));
    if (em->mem == NULL) {
        em->mem = old;
        return -1;
    }
    em->mem_cap = cap;
    for (uint32_t i = 0; i < old_cap; i++) {
        if (old[i].used) {
            *mem_slot(em, &old[i].access) = old[i];
        }
    }
    return 0;
}

static int
mem_add(_PyTraceEmitter *em, const _PyTraceAccess *a, _PyTraceRef value, uint32_t at)
{
    if (em->mem_used * 2 >= em->mem_cap && mem_grow(em) < 0) {
        return -1;
    }
    _PyTraceMemEntry *e = mem_slot(em, a);
    em->mem_used += !e->used;
    *e = (_PyTraceMemEntry){*a, value, at, 0, 1, 0};
    return 0;
}

/* The access of load proto, as _PyTraceIR_Access() gives it once emitted */
static _PyTraceAccess
load_access(const _PyTraceIns *proto, const _PyTraceRef *args)
{
    _PyTraceV_obj_LoadField v = _PyTraceV_obj_LoadField_from(proto, args);
    return (_PyTraceAccess){v.field, v.obj, v.index, v.index != _PyTRACE_NO_REF ? 0 : v.at};
}

/* What the trace knows the field of load proto holds, and whether a store
 * left it; NO_REF for a load that takes the home's owner */
static _PyTraceRef
known_load(_PyTraceEmitter *em, const _PyTraceIns *proto, const _PyTraceRef *args,
           int *stored)
{
    if (proto->own == _PyTRACE_OWN_OWNED) {
        return _PyTRACE_NO_REF;
    }
    _PyTraceAccess a = load_access(proto, args);
    *stored = 0;
    return mem_lookup(em, &a, stored);
}

_PyTraceRef
_PyTraceRule_Forward(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    int stored;
    _PyTraceRef r = known_load(em, proto, args, &stored);
    if (r == _PyTRACE_NO_REF || !stored) {
        return _PyTRACE_RULE_NEXT;
    }
    em->stats.loads_forwarded++;
    return r;
}

_PyTraceRef
_PyTraceRule_LoadCse(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    int stored;
    _PyTraceRef r = known_load(em, proto, args, &stored);
    if (r != _PyTRACE_NO_REF) {
        if (stored || em->ir->ins[r].own == _PyTRACE_OWN_OWNED) {
            return _PyTRACE_RULE_NEXT;
        }
        em->stats.loads_cse++;
        return r;
    }
    /* An object with a proven exact static type never changes its ob_type,
     * even across calls or loop backedges that cleared the load cache. */
    _PyTraceV_obj_LoadField load = _PyTraceV_obj_LoadField_from(proto, args);
    if (load.field == _PyTRACE_FIELD_Object_type &&
        load.index == _PyTRACE_NO_REF && load.at == -1) {
        const _PyTraceIR *ir = em->ir;
        _PyTraceRef k = load.obj;
        if (ir->ins[k].op == _PyTRACE_OP_val_AsObject) {
            k = _PyTraceV_val_AsObject_of(ir, k).v;
        }
        const PyTypeObject *tp = (const PyTypeObject *)_PyTraceFacts_Type(
            &em->facts, k, ir->nins);
        if (tp != NULL && !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            em->stats.loads_cse++;
            return _PyTraceEmit_Const(em, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)tp);
        }
    }
    return _PyTRACE_RULE_NEXT;
}

/* A load of the field that the allocator of its object set from its size
 * operand (the op table's sets): that operand; a load of a new object's
 * type: the exact type that its allocator row ensures */
_PyTraceRef
_PyTraceRule_InitField(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    const _PyTraceIR *ir = em->ir;
    _PyTraceV_obj_LoadField load = _PyTraceV_obj_LoadField_from(proto, args);
    if (load.index != _PyTRACE_NO_REF || load.at != -1) {
        return _PyTRACE_RULE_NEXT;
    }
    _PyTraceRef k = load.obj;
    if (ir->ins[k].op == _PyTRACE_OP_val_AsObject) {
        k = _PyTraceV_val_AsObject_of(ir, k).v;
    }
    const _PyTraceIns *o = &ir->ins[k];
    if (!_PyTrace_Ops[o->op].fresh) {
        return _PyTRACE_RULE_NEXT;
    }
    if (load.field == _PyTRACE_FIELD_Object_type) {
        const _PyTraceOpInfo *info = &_PyTrace_Ops[o->op];
        for (int i = 0; i < info->nensures; i++) {
            if (info->ensures[i].ncase == 0 && info->ensures[i].fact == _PyTRACE_FACT_EXACT &&
                info->ensures[i].subject == _PyTRACE_FACT_RESULT &&
                info->ensures[i].type != NULL) {
                return _PyTraceEmit_Const(em, _PyTRACE_REP_PTR,
                                          (int64_t)(uintptr_t)info->ensures[i].type);
            }
        }
        return _PyTRACE_RULE_NEXT;
    }
    if (_PyTrace_Ops[o->op].sets != load.field || o->nargs < 1) {
        return _PyTRACE_RULE_NEXT;
    }
    /* The allocator row's size operand: the first, whatever its name */
    return _PyTraceIR_Operands(ir, o)[0];
}

void
_PyTraceMem_OldValue(_PyTraceEmitter *em, _PyTraceRef k)
{
    _PyTraceIns *ins = &em->ir->ins[k];
    if (!(em->passes & _PyTRACE_PASS_FORWARD) || ins->op != _PyTRACE_OP_obj_StoreField ||
        ins->rep != _PyTRACE_REP_WORD || ins->own != _PyTRACE_OWN_OWNED ||
        ins->keeper != _PyTRACE_NO_REF ||
        !_PyTrace_Fields[ins->field].owned) {
        return;
    }
    _PyTraceAccess a = _PyTraceIR_Access(em->ir, k);
    int stored = 0;
    _PyTraceRef v = mem_lookup(em, &a, &stored);
    if (v != _PyTRACE_NO_REF && !stored && em->ir->ins[v].op == _PyTRACE_OP_obj_LoadField) {
        ins->keeper = v;
    }
}

int
_PyTraceMem_Note(_PyTraceEmitter *em, _PyTraceRef k)
{
    const _PyTraceIns *ins = &em->ir->ins[k];
    switch (ins->op) {
        case _PyTRACE_OP_trace_Loop:
            em->loop = k;
            return 0;
        case _PyTRACE_OP_obj_LoadField: {
            _PyTraceAccess a = _PyTraceIR_Access(em->ir, k);
            if (ins->own == _PyTRACE_OWN_OWNED) {
                /* Taking the slot's count invalidates any prior borrowed load */
                if (em->mem_cap != 0) {
                    _PyTraceMemEntry *e = mem_slot(em, &a);
                    if (e->used) {
                        e->dead = 1;
                    }
                }
                return 0;
            }
            return mem_add(em, &a, k, k);
        }
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField: {
            _PyTraceRef value = _PyTraceIR_StoredValue(em->ir, k);
            if (!forwardable(em, ins->field, value, k)) {
                return 0;
            }
            _PyTraceAccess a = _PyTraceIR_Access(em->ir, k);
            return mem_add(em, &a, value, k);
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
