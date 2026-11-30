/* The optimizer's passes over a trace (pyjit/design/jit.md §6.8).

   Passes 3 and 4 are forward rules, and a trace is a line with one loop,
   so every earlier instruction dominates a later one: they run as the trace
   is emitted, as LuaJIT's FOLD, CSE and forwarding do.  The builder sends
   every instruction through _PyTraceOpt_Emit():
   - an op the op table declares pure is the earlier instruction that
     computes the same, if there is one;
   - obj.LoadField is the earlier load of the same field, object and index,
     or the value an earlier store put there, unless a write that may reach
     it came in between (load CSE and store-to-load forwarding, keyed on
     field ids; the alias rule is _PyTraceIR_MayAlias());
   - a trace.Guard on a Bool that an earlier guard proved is removed, and
     recorded for the verifier.  A guard is a compare over loads, so this is
     guard elimination as CSE of compares: a write to a field in a fact's
     definition makes the next load of it new, the compare new, and the
     guard stay.
   trace.Loop drops what the loads know: a store later in the body changes
   a field for the next iteration.  Pure values and tag facts survive.

   Passes 5 and 6 and snapshot sharing look forward, so they run on the
   finished trace (Python/trace_pass.c).

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* ---- The forward rules (passes 3 and 4, at emission) ------------------- */

/* What a load or a store left in a field: the value and where.  The table
 * keeps the latest per access; checked counts the writes of the access's
 * field that a lookup has found unable to reach it, and dead says one may. */
typedef struct {
    _PyTraceAccess access;
    _PyTraceRef value;
    uint32_t at;
    uint32_t checked;
    uint8_t used, dead;
} mem_entry;

struct _PyTraceOpt {
    _PyTraceIR *ir;
    unsigned passes;
    uint32_t loop;              // trace.Loop, or UINT32_MAX
    _PyTraceRef *cse;           // open addressing over pure instructions
    uint32_t cse_cap, cse_used;
    mem_entry *mem;             // open addressing by access
    uint32_t mem_cap, mem_used;
    _PyTraceRoots roots;
    _PyTraceWrites writes;
    _PyTraceRef *guard_of;      // by Bool: the guard that proved it, else NO_REF
    uint32_t guard_cap;
    _PyTraceOptStats stats;
};

_PyTraceOpt *
_PyTraceOpt_New(_PyTraceIR *ir, unsigned passes)
{
    _PyTraceOpt *opt = PyMem_RawCalloc(1, sizeof(_PyTraceOpt));
    if (opt == NULL) {
        return NULL;
    }
    opt->ir = ir;
    opt->passes = passes;
    opt->loop = UINT32_MAX;
    _PyTraceRoots_Begin(&opt->roots, ir);
    _PyTraceWrites_Begin(&opt->writes, ir, &opt->roots, 0);
    return opt;
}

void
_PyTraceOpt_Free(_PyTraceOpt *opt)
{
    if (opt == NULL) {
        return;
    }
    PyMem_RawFree(opt->cse);
    PyMem_RawFree(opt->mem);
    _PyTraceWrites_Fini(&opt->writes);
    _PyTraceRoots_Fini(&opt->roots);
    PyMem_RawFree(opt->guard_of);
    PyMem_RawFree(opt);
}

const _PyTraceOptStats *
_PyTraceOpt_Stats(const _PyTraceOpt *opt)
{
    return &opt->stats;
}

static int
cseable(const _PyTraceIns *ins)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    return info->pure || ins->op == _PyTRACE_OP_trace_Const ||
           ins->op == _PyTRACE_OP_trace_Thread || ins->op == _PyTRACE_OP_trace_Frame;
}

static uint32_t
hash_ins(const _PyTraceIns *ins, const _PyTraceRef *args)
{
    uint64_t h = (uint64_t)ins->op * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)ins->imm * 0xC2B2AE3D27D4EB4FULL;
    h ^= ((uint64_t)ins->field << 32) | ((uint64_t)ins->rep << 24) | ins->nargs;
    for (int i = 0; i < ins->nargs; i++) {
        h = (h ^ args[i]) * 0x100000001B3ULL;
    }
    return (uint32_t)(h ^ (h >> 29));
}

static int
same_ins(const _PyTraceIR *ir, _PyTraceRef r, const _PyTraceIns *ins, const _PyTraceRef *args)
{
    const _PyTraceIns *o = &ir->ins[r];
    if (o->op != ins->op || o->imm != ins->imm || o->field != ins->field ||
        o->nargs != ins->nargs || (ins->rep != _PyTRACE_REP_NONE && o->rep != ins->rep)) {
        return 0;
    }
    return memcmp(_PyTraceIR_Args(ir, o), args, ins->nargs * sizeof(_PyTraceRef)) == 0;
}

static int
cse_grow(_PyTraceOpt *opt)
{
    uint32_t cap = opt->cse_cap ? opt->cse_cap * 2 : 1024;
    _PyTraceRef *table = PyMem_RawMalloc(cap * sizeof(_PyTraceRef));
    if (table == NULL) {
        return -1;
    }
    memset(table, 0xFF, cap * sizeof(_PyTraceRef));
    for (uint32_t i = 0; i < opt->cse_cap; i++) {
        _PyTraceRef r = opt->cse[i];
        if (r == _PyTRACE_NO_REF) {
            continue;
        }
        const _PyTraceIns *ins = &opt->ir->ins[r];
        uint32_t h = hash_ins(ins, _PyTraceIR_Args(opt->ir, ins)) & (cap - 1);
        while (table[h] != _PyTRACE_NO_REF) {
            h = (h + 1) & (cap - 1);
        }
        table[h] = r;
    }
    PyMem_RawFree(opt->cse);
    opt->cse = table;
    opt->cse_cap = cap;
    return 0;
}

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
static mem_entry *
mem_slot(_PyTraceOpt *opt, const _PyTraceAccess *a)
{
    uint32_t h = hash_access(a) & (opt->mem_cap - 1);
    while (opt->mem[h].used && !same_access(&opt->mem[h].access, a)) {
        h = (h + 1) & (opt->mem_cap - 1);
    }
    return &opt->mem[h];
}

/* What the field of access a holds as the trace knows it: the value of the
 * last load or store of it with no write that may reach it since (and none
 * from before the loop), or NO_REF */
static _PyTraceRef
mem_lookup(_PyTraceOpt *opt, const _PyTraceAccess *a, int *stored)
{
    if (opt->mem_cap == 0) {
        return _PyTRACE_NO_REF;
    }
    mem_entry *e = mem_slot(opt, a);
    if (!e->used || e->dead) {
        return _PyTRACE_NO_REF;
    }
    if (opt->loop != UINT32_MAX && e->at < opt->loop) {
        e->dead = 1;
        return _PyTRACE_NO_REF;
    }
    /* Writes only accumulate, so the ones already checked need no repeat */
    const _PyTraceWrites *w = &opt->writes;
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
    *stored = opt->ir->ins[e->at].op != _PyTRACE_OP_obj_LoadField;
    return e->value;
}

static int
mem_grow(_PyTraceOpt *opt)
{
    uint32_t old_cap = opt->mem_cap;
    mem_entry *old = opt->mem;
    uint32_t cap = old_cap ? old_cap * 2 : 256;
    opt->mem = PyMem_RawCalloc(cap, sizeof(mem_entry));
    if (opt->mem == NULL) {
        opt->mem = old;
        return -1;
    }
    opt->mem_cap = cap;
    for (uint32_t i = 0; i < old_cap; i++) {
        if (old[i].used) {
            *mem_slot(opt, &old[i].access) = old[i];
        }
    }
    PyMem_RawFree(old);
    return 0;
}

static int
mem_add(_PyTraceOpt *opt, const _PyTraceAccess *a, _PyTraceRef value, uint32_t at)
{
    if (opt->mem_used * 2 >= opt->mem_cap && mem_grow(opt) < 0) {
        return -1;
    }
    mem_entry *e = mem_slot(opt, a);
    opt->mem_used += !e->used;
    *e = (mem_entry){*a, value, at, 0, 1, 0};
    return 0;
}

static _PyTraceRef
emit_raw(_PyTraceOpt *opt, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    _PyTraceRef r = _PyTraceIR_Emit(opt->ir, proto, args);
    if (r == _PyTRACE_NO_REF) {
        return r;
    }
    if (_PyTraceRoots_Add(&opt->roots, r) < 0 ||
        (_PyTraceIR_Writes(opt->ir, r) && _PyTraceWrites_Add(&opt->writes, r) < 0)) {
        opt->ir->error = 1;
        return _PyTRACE_NO_REF;
    }
    return r;
}

static _PyTraceRef
emit_pure(_PyTraceOpt *opt, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    if (opt->cse_used * 2 >= opt->cse_cap && cse_grow(opt) < 0) {
        opt->ir->error = 1;
        return _PyTRACE_NO_REF;
    }
    uint32_t h = hash_ins(proto, args) & (opt->cse_cap - 1);
    while (opt->cse[h] != _PyTRACE_NO_REF) {
        if (same_ins(opt->ir, opt->cse[h], proto, args)) {
            return opt->cse[h];
        }
        h = (h + 1) & (opt->cse_cap - 1);
    }
    _PyTraceRef r = emit_raw(opt, proto, args);
    if (r != _PyTRACE_NO_REF) {
        opt->cse[h] = r;
        opt->cse_used++;
    }
    return r;
}

static _PyTraceRef
emit_load(_PyTraceOpt *opt, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    _PyTraceIR *ir = opt->ir;
    /* The access as _PyTraceIR_Access() would give it once emitted */
    int indexed = proto->nargs == _PyTrace_Ops[proto->op].nargs + 1;
    _PyTraceAccess a = {proto->field, args[0], indexed ? args[1] : _PyTRACE_NO_REF,
                        indexed ? 0 : proto->imm};
    /* A load that takes the home's owner is the trace's one count */
    int counted = proto->own == _PyTRACE_OWN_OWNED;
    if (!counted) {
        int stored = 0;
        _PyTraceRef r = mem_lookup(opt, &a, &stored);
        if (r != _PyTRACE_NO_REF && stored && (opt->passes & _PyTRACE_PASS_FORWARD)) {
            opt->stats.loads_forwarded++;
            return r;
        }
        if (r != _PyTRACE_NO_REF && !stored && (opt->passes & _PyTRACE_PASS_LOAD_CSE) &&
            ir->ins[r].own != _PyTRACE_OWN_OWNED) {
            opt->stats.loads_cse++;
            return r;
        }
    }
    _PyTraceRef r = emit_raw(opt, proto, args);
    if (r != _PyTRACE_NO_REF && !counted && mem_add(opt, &a, r, r) < 0) {
        ir->error = 1;
        return _PyTRACE_NO_REF;
    }
    return r;
}

static _PyTraceRef
emit_guard(_PyTraceOpt *opt, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    _PyTraceIR *ir = opt->ir;
    _PyTraceRef cond = args[0];
    if (cond < opt->guard_cap && opt->guard_of[cond] != _PyTRACE_NO_REF) {
        if (_PyTraceIR_Elide(ir, cond, 1) < 0) {
            return _PyTRACE_NO_REF;
        }
        opt->stats.guards_elided++;
        return opt->guard_of[cond];
    }
    _PyTraceRef r = emit_raw(opt, proto, args);
    if (r == _PyTRACE_NO_REF) {
        return r;
    }
    if (cond >= opt->guard_cap) {
        uint32_t cap = opt->guard_cap ? opt->guard_cap : 256;
        while (cap <= cond) {
            cap *= 2;
        }
        _PyTraceRef *more = PyMem_RawRealloc(opt->guard_of, cap * sizeof(_PyTraceRef));
        if (more == NULL) {
            ir->error = 1;
            return _PyTRACE_NO_REF;
        }
        memset(more + opt->guard_cap, 0xFF, (cap - opt->guard_cap) * sizeof(_PyTraceRef));
        opt->guard_of = more;
        opt->guard_cap = cap;
    }
    opt->guard_of[cond] = r;
    return r;
}

_PyTraceRef
_PyTraceOpt_Emit(_PyTraceOpt *opt, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    if (opt->ir->error) {
        return _PyTRACE_NO_REF;
    }
    switch (proto->op) {
        case _PyTRACE_OP_trace_Loop:
            opt->loop = opt->ir->nins;
            return emit_raw(opt, proto, args);
        case _PyTRACE_OP_trace_Guard:
            return emit_guard(opt, proto, args);
        case _PyTRACE_OP_obj_LoadField:
            return emit_load(opt, proto, args);
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField: {
            _PyTraceRef r = emit_raw(opt, proto, args);
            if (r == _PyTRACE_NO_REF) {
                return r;
            }
            _PyTraceRef value = args[proto->nargs - 1];
            if (forwardable(opt->ir, proto->field, value)) {
                _PyTraceAccess a = _PyTraceIR_Access(opt->ir, r);
                if (mem_add(opt, &a, value, r) < 0) {
                    opt->ir->error = 1;
                    return _PyTRACE_NO_REF;
                }
            }
            return r;
        }
    }
    if (_PyTrace_Ops[proto->op].ncases == 1 && cseable(proto)) {
        return emit_pure(opt, proto, args);
    }
    return emit_raw(opt, proto, args);
}

void
_PyTraceIR_Count(const _PyTraceIR *ir, _PyTraceCounts *counts)
{
    memset(counts, 0, sizeof(*counts));
    counts->instructions = ir->nins;
    counts->snapshots = ir->nsnaps;
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t op = ir->ins[k].op;
        counts->guards += op == _PyTRACE_OP_trace_Guard || _PyTrace_Ops[op].ncases > 1;
        counts->loads += op == _PyTRACE_OP_obj_LoadField;
        counts->refcounts += op == _PyTRACE_OP_own_Dup || op == _PyTRACE_OP_own_Close;
    }
}

#endif  /* _PY_JIT_SUPPORTED */
