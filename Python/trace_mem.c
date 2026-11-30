/* The emitter's memory rules (Include/internal/pycore_trace_pass.h; passes
   5 and 6 of jit.md 6.8): load CSE and store-to-load forwarding, keyed on
   field ids.

   The emitter notes each load and store it appends: per access (field,
   object, index), the value the last one left there and where.  A later
   load of the same access is that value unless a write that may reach it
   came in between (WRITES, whose alias rule is _PyTraceIR_MayAlias()).  A
   load that takes the home's owner is the trace's one count and is never
   replaced.  trace.Loop drops what the loads know: a store later in the
   body changes a field for the next iteration.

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
           (a->index != _PyTRACE_NO_REF || a->imm == b->imm);
}

/* Whether a store's value may stand for later loads: the trace's ownership
 * of it stays as the IR states, because the field does not own or the
 * value is uncounted */
static int
forwardable(const _PyTraceIR *ir, uint16_t field, _PyTraceRef v)
{
    const _PyTraceIns *ins = &ir->ins[v];
    if (ins->rep != _PyTrace_Fields[field].rep) {
        return 0;
    }
    if (!_PyTrace_Fields[field].owned || ins->rep != _PyTRACE_REP_WORD) {
        return 1;
    }
    return ins->own == _PyTRACE_OWN_UNCOUNTED || ins->kind == _PyTRACE_KIND_INT ||
           ins->kind == _PyTRACE_KIND_FLOAT || ins->kind == _PyTRACE_KIND_INDEX ||
           ins->kind == _PyTRACE_KIND_IMMORTAL;
}

static uint32_t
hash_access(const _PyTraceAccess *a)
{
    uint64_t h = (uint64_t)a->field * 0x9E3779B97F4A7C15ULL;
    h = (h ^ a->obj) * 0x100000001B3ULL;
    h = (h ^ a->index) * 0x100000001B3ULL;
    if (a->index == _PyTRACE_NO_REF) {
        h = (h ^ (uint64_t)a->imm) * 0x100000001B3ULL;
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
 * from before the loop), or NO_REF; *stored: a store left it */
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
    if (em->loop != UINT32_MAX && e->at < em->loop) {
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
    em->mem = PyMem_RawCalloc(cap, sizeof(_PyTraceMemEntry));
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
    PyMem_RawFree(old);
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
    int indexed = proto->nargs == _PyTrace_Ops[proto->op].nargs + 1;
    return (_PyTraceAccess){proto->field, args[0], indexed ? args[1] : _PyTRACE_NO_REF,
                            indexed ? 0 : proto->imm};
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
    if (r == _PyTRACE_NO_REF || stored || em->ir->ins[r].own == _PyTRACE_OWN_OWNED) {
        return _PyTRACE_RULE_NEXT;
    }
    em->stats.loads_cse++;
    return r;
}

/* A load of the field that the allocator of its object set from its size
 * operand (the op table's sets): that operand */
_PyTraceRef
_PyTraceRule_InitField(_PyTraceEmitter *em, _PyTraceIns *proto, _PyTraceRef *args)
{
    const _PyTraceIR *ir = em->ir;
    if (proto->nargs != 1 || proto->imm != -1) {
        return _PyTRACE_RULE_NEXT;
    }
    const _PyTraceIns *o = &ir->ins[args[0]];
    if (o->op == _PyTRACE_OP_val_AsObject) {
        o = &ir->ins[_PyTraceIR_Args(ir, o)[0]];
    }
    if (_PyTrace_Ops[o->op].sets != proto->field || o->nargs < 1) {
        return _PyTRACE_RULE_NEXT;
    }
    return _PyTraceIR_Args(ir, o)[0];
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
            if (ins->own == _PyTRACE_OWN_OWNED) {
                return 0;
            }
            _PyTraceAccess a = _PyTraceIR_Access(em->ir, k);
            return mem_add(em, &a, k, k);
        }
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField: {
            _PyTraceRef value = _PyTraceIR_Args(em->ir, ins)[ins->nargs - 1];
            if (!forwardable(em->ir, ins->field, value)) {
                return 0;
            }
            _PyTraceAccess a = _PyTraceIR_Access(em->ir, k);
            return mem_add(em, &a, value, k);
        }
    }
    return 0;
}

void
_PyTraceMem_Fini(_PyTraceEmitter *em)
{
    PyMem_RawFree(em->mem);
    em->mem = NULL;
    em->mem_cap = em->mem_used = 0;
}

#endif  /* _PY_JIT_SUPPORTED */
