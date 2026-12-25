/*
 * Emit-time load CSE (_PyTraceRule_LoadCse), store-to-load forwarding
 * (_PyTraceRule_Forward), and store-keeper tracking (_PyTraceRule_InitField,
 * _PyTraceMem_OldValue, _PyTraceMem_Note) keyed on (field, obj, index).
 *
 * Reuses prior loads or stores when WRITES and _PyJitIR_MayAlias() show no
 * intervening aliasing write, and names still-live borrowed or uncounted
 * loads as keepers (FACTS, ROOTS) for owned field stores. Owned home loads
 * preserve the trace's single count, stores never forward across trace.Loop,
 * and loop-invariant load hoisting lives in passes/fold.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

static int
same_access(const _PyTraceAccess *a, const _PyTraceAccess *b)
{
    return a->field == b->field && a->obj == b->obj && a->index == b->index &&
           (a->index != _PyJIT_NO_REF || a->at == b->at);
}

/* Whether a store's value may stand for later loads: the trace's ownership
 * of it stays as the IR states, because the field does not own or the
 * value is uncounted */
static int
forwardable(const _PyTraceEmitter *em, uint16_t field, _PyJitRef v, uint32_t at)
{
    JitInsSpan sp = _PyJitIR_Span(em->ir);
    const _PyJitIns *ins = &sp.ins[v];
    if (ins->rep != _PyJit_Fields[field].rep) {
        return 0;
    }
    if (!_PyJit_Fields[field].owned || ins->rep != _PyJIT_REP_WORD) {
        return 1;
    }
    return _PyJitFacts_Uncounted(&em->facts, v, at);
}

static uint32_t
hash_access(const _PyTraceAccess *a)
{
    uint64_t h = (uint64_t)a->field * 0x9E3779B97F4A7C15ULL;
    h = (h ^ a->obj) * 0x100000001B3ULL;
    h = (h ^ a->index) * 0x100000001B3ULL;
    if (a->index == _PyJIT_NO_REF) {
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
static _PyJitRef
mem_lookup(_PyTraceEmitter *em, const _PyTraceAccess *a, int *stored)
{
    if (em->mem_cap == 0) {
        return _PyJIT_NO_REF;
    }
    _PyTraceMemEntry *e = mem_slot(em, a);
    if (!e->used || e->dead) {
        return _PyJIT_NO_REF;
    }
    if (em->loop != UINT32_MAX && e->at < em->loop &&
        !(em->inv != NULL && e->value == e->at && (em->inv[e->at] & _PyTRACE_INV_YES))) {
        e->dead = 1;
        return _PyJIT_NO_REF;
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
        return _PyJIT_NO_REF;
    }
    e->checked = nw;
    *stored = !_PyJitOp_IsLoad(_PyJitIR_Span(em->ir).ins[e->at].op);
    return e->value;
}

static int
mem_grow(_PyTraceEmitter *em)
{
    uint32_t old_cap = em->mem_cap;
    _PyTraceMemEntry *old = em->mem;
    uint32_t cap = old_cap ? old_cap * 2 : 256;
    em->mem = _PyJitZone_Alloc(_PyJitIR_Zone(em->ir), cap * sizeof(_PyTraceMemEntry));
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
mem_add(_PyTraceEmitter *em, const _PyTraceAccess *a, _PyJitRef value, uint32_t at)
{
    if (em->mem_used * 2 >= em->mem_cap && mem_grow(em) < 0) {
        return -1;
    }
    _PyTraceMemEntry *e = mem_slot(em, a);
    em->mem_used += !e->used;
    *e = (_PyTraceMemEntry){*a, value, at, 0, 1, 0};
    return 0;
}

/* The access of load proto, as _PyJitIR_Access() gives it once emitted */
static _PyTraceAccess
load_access(const _PyJitIns *proto, const _PyJitRef *args)
{
    _PyJitRef index = proto->nargs == 2 ? args[1] : _PyJIT_NO_REF;
    return (_PyTraceAccess){
        proto->field, args[0], index,
        index != _PyJIT_NO_REF ? 0 : proto->imm,
    };
}

/* What the trace knows the field of load proto holds, and whether a store
 * left it; NO_REF for a load that takes the home's owner */
static _PyJitRef
known_load(_PyTraceEmitter *em, const _PyJitIns *proto, const _PyJitRef *args,
           int *stored)
{
    if (proto->own == _PyJIT_OWN_OWNED) {
        return _PyJIT_NO_REF;
    }
    _PyTraceAccess a = load_access(proto, args);
    *stored = 0;
    return mem_lookup(em, &a, stored);
}

_PyJitRef
_PyTraceRule_Forward(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    int stored;
    _PyJitRef r = known_load(em, proto, args, &stored);
    if (r == _PyJIT_NO_REF || !stored) {
        return _PyTRACE_RULE_NEXT;
    }
    em->stats.loads_forwarded++;
    return r;
}

_PyJitRef
_PyTraceRule_LoadCse(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    int stored;
    _PyJitRef r = known_load(em, proto, args, &stored);
    JitInsSpan sp = _PyJitIR_Span(em->ir);
    if (r != _PyJIT_NO_REF) {
        if (stored || sp.ins[r].own == _PyJIT_OWN_OWNED) {
            return _PyTRACE_RULE_NEXT;
        }
        em->stats.loads_cse++;
        return r;
    }
    /* An object with a proven exact type whose instances forbid __class__
     * assignment never changes its ob_type, even across calls or loop
     * backedges that cleared the load cache. */
    if (proto->op == _PyJIT_OP_obj_LoadField) {
        _PyJitV_obj_LoadField load = _PyJitV_obj_LoadField_from(proto, args);
        if (load.field == _PyJIT_FIELD_Object_type &&
            load.index == _PyJIT_NO_REF && load.at == -1) {
            _PyJitRef k = load.obj;
            if (sp.ins[k].op == _PyJIT_OP_val_AsObject) {
                k = _PyJitV_val_AsObject_sp(sp, k).v;
            }
            const PyTypeObject *tp = (const PyTypeObject *)_PyJitFacts_Type(
                &em->facts, k, sp.n);
            if (_PyJitType_HasImmutableClass(tp)) {
                em->stats.loads_cse++;
                return _PyTraceEmit_Const(em, _PyJIT_REP_PTR, (int64_t)(uintptr_t)tp);
            }
        }
    }
    return _PyTRACE_RULE_NEXT;
}

/* A load of the field that the allocator of its object set from its size
 * operand (the op table's sets): that operand; a load of a new object's
 * type: the exact type that its allocator row ensures */
_PyJitRef
_PyTraceRule_InitField(_PyTraceEmitter *em, _PyJitIns *proto, _PyJitRef *args)
{
    JitInsSpan sp = _PyJitIR_Span(em->ir);
    _PyJitV_obj_LoadField load = _PyJitV_obj_LoadField_from(proto, args);
    if (load.index != _PyJIT_NO_REF || load.at != -1) {
        return _PyTRACE_RULE_NEXT;
    }
    _PyJitRef k = load.obj;
    if (sp.ins[k].op == _PyJIT_OP_val_AsObject) {
        k = _PyJitV_val_AsObject_sp(sp, k).v;
    }
    const _PyJitIns *o = &sp.ins[k];
    if (!_PyJit_Ops[o->op].fresh) {
        return _PyTRACE_RULE_NEXT;
    }
    if (load.field == _PyJIT_FIELD_Object_type) {
        const _PyJitOpInfo *info = &_PyJit_Ops[o->op];
        for (int i = 0; i < info->nensures; i++) {
            if (info->ensures[i].ncase == 0 && info->ensures[i].fact == _PyJIT_FACT_EXACT &&
                info->ensures[i].subject == _PyJIT_FACT_RESULT &&
                _PyJitType_HasImmutableClass((const PyTypeObject *)info->ensures[i].type))
            {
                return _PyTraceEmit_Const(em, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)info->ensures[i].type);
            }
        }
        return _PyTRACE_RULE_NEXT;
    }
    if (_PyJit_Ops[o->op].sets != load.field || o->nargs < 1) {
        return _PyTRACE_RULE_NEXT;
    }
    /* The allocator row's size operand: the first, whatever its name */
    return _PyJitSpan_Operands(sp, o)[0];
}

void
_PyTraceMem_OldValue(_PyTraceEmitter *em, _PyJitRef k)
{
    JitInsSpan sp = _PyJitIR_Span(em->ir);
    const _PyJitIns *ins = &sp.ins[k];
    if (!(em->passes & _PyTRACE_PASS_FORWARD) ||
        (ins->op != _PyJIT_OP_obj_StoreField && ins->op != _PyJIT_OP_frame_WriteSlot) ||
        ins->rep != _PyJIT_REP_WORD || ins->own != _PyJIT_OWN_OWNED ||
        ins->keeper != _PyJIT_NO_REF ||
        !_PyJit_Fields[ins->field].owned) {
        return;
    }
    _PyTraceAccess a = _PyJitIR_Access(em->ir, k);
    int stored = 0;
    _PyJitRef v = mem_lookup(em, &a, &stored);
    if (v != _PyJIT_NO_REF && !stored &&
        _PyJitOp_IsFieldOp(sp.ins[v].op) &&
        _PyJitOp_IsLoad(sp.ins[v].op)) {
        _PyJitIR_SetInsOwn(em->ir, k, ins->own, v);
    }
}

static inline int
is_raw_load_op(uint16_t op)
{
    return _PyJit_Ops[op].mem_kind == _PyJIT_MEMKIND_RAW &&
           _PyJit_Ops[op].mem_role == _PyJIT_MEM_LOAD;
}

static uint32_t
hash_raw_load(uint16_t op, uint8_t rep, _PyJitRef base, int64_t offset)
{
    uint64_t h = ((uint64_t)op << 24 | (uint64_t)rep << 16 | base) * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)offset * 0xC2B2AE3D27D4EB4FULL;
    return (uint32_t)(h ^ (h >> 29));
}

static _PyTraceRawMemEntry *
raw_mem_slot(_PyTraceEmitter *em, uint16_t op, uint8_t rep, _PyJitRef base,
             int64_t offset)
{
    uint32_t h = hash_raw_load(op, rep, base, offset) & (em->raw_mem_cap - 1);
    while (em->raw_mem[h].used &&
           !(em->raw_mem[h].op == op && em->raw_mem[h].rep == rep &&
             em->raw_mem[h].base == base && em->raw_mem[h].offset == offset))
    {
        h = (h + 1) & (em->raw_mem_cap - 1);
    }
    return &em->raw_mem[h];
}

static int
raw_mem_grow(_PyTraceEmitter *em)
{
    uint32_t old_cap = em->raw_mem_cap;
    _PyTraceRawMemEntry *old = em->raw_mem;
    uint32_t cap = old_cap ? old_cap * 2 : 128;
    em->raw_mem = _PyJitZone_Alloc(_PyJitIR_Zone(em->ir), cap * sizeof(_PyTraceRawMemEntry));
    if (em->raw_mem == NULL) {
        em->raw_mem = old;
        return -1;
    }
    em->raw_mem_cap = cap;
    for (uint32_t i = 0; i < old_cap; i++) {
        if (old[i].used) {
            *raw_mem_slot(em, old[i].op, old[i].rep, old[i].base, old[i].offset) = old[i];
        }
    }
    return 0;
}

static int
raw_mem_add(_PyTraceEmitter *em, uint16_t op, uint8_t rep, _PyJitRef base,
            int64_t offset, _PyJitRef value, uint32_t at)
{
    if (em->raw_mem_used * 2 >= em->raw_mem_cap && raw_mem_grow(em) < 0) {
        return -1;
    }
    _PyTraceRawMemEntry *e = raw_mem_slot(em, op, rep, base, offset);
    em->raw_mem_used += !e->used;
    *e = (_PyTraceRawMemEntry){op, rep, 1, 0, base, offset, value, at};
    return 0;
}

_PyJitRef
_PyTraceMem_RawLoadCse(_PyTraceEmitter *em, const _PyJitIns *proto,
                       const _PyJitRef *args)
{
    if (!is_raw_load_op(proto->op) || proto->own == _PyJIT_OWN_OWNED ||
        proto->nargs != 1 || em->raw_mem_cap == 0)
    {
        return _PyTRACE_RULE_NEXT;
    }
    uint8_t rep = proto->rep != _PyJIT_REP_NONE
        ? proto->rep : _PyJitIR_DeclaredRep(em->ir, proto, args);
    _PyJitRef base = _PyTraceRoots_Word(&em->roots, args[0]);
    _PyTraceRawMemEntry *e = raw_mem_slot(em, proto->op, rep, base, proto->imm);
    if (!e->used || e->dead) {
        return _PyTRACE_RULE_NEXT;
    }
    if (em->loop != UINT32_MAX && e->at < em->loop &&
        !(em->inv != NULL && (em->inv[e->at] & _PyTRACE_INV_YES)))
    {
        e->dead = 1;
        return _PyTRACE_RULE_NEXT;
    }
    _PyJitMemAccess ma;
    if (!_PyJitIR_MemAccess(em->ir, e->at, &ma) || ma.role != _PyJIT_MEM_LOAD ||
        _PyTraceWrites_MemBetween(&em->writes, &ma, e->at, e->at, UINT32_MAX,
                                  UINT32_MAX, NULL) != UINT32_MAX)
    {
        e->dead = 1;
        return _PyTRACE_RULE_NEXT;
    }
    em->stats.loads_cse++;
    return e->value;
}

int
_PyTraceMem_Note(_PyTraceEmitter *em, _PyJitRef k)
{
    JitInsSpan sp = _PyJitIR_Span(em->ir);
    const _PyJitIns *ins = &sp.ins[k];
    if (is_raw_load_op(ins->op)) {
        if (ins->own == _PyJIT_OWN_OWNED || ins->nargs != 1) {
            return 0;
        }
        _PyJitRef base = _PyTraceRoots_Word(
            &em->roots, _PyJitSpan_Operands(sp, ins)[0]);
        return raw_mem_add(em, ins->op, ins->rep, base, ins->imm, k, k);
    }
    if (ins->op == _PyJIT_OP_trace_Loop) {
        em->loop = k;
        return 0;
    }
    if (_PyJitOp_IsFieldOp(ins->op)) {
        if (_PyJitOp_IsLoad(ins->op)) {
            _PyTraceAccess a = _PyJitIR_Access(em->ir, k);
            if (ins->own == _PyJIT_OWN_OWNED) {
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
        _PyJitRef value = _PyJitIR_StoredValue(em->ir, k);
        if (!forwardable(em, ins->field, value, k)) {
            return 0;
        }
        _PyTraceAccess a = _PyJitIR_Access(em->ir, k);
        return mem_add(em, &a, value, k);
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
