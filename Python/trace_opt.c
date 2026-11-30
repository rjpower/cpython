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
   finished trace, in _PyTraceOpt_Run(), which compacts the trace once.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_ir.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* The passes compilation runs (a test hook sets it) */
static unsigned trace_passes = _PyTRACE_PASS_ALL;

unsigned
_PyTraceOpt_Passes(void)
{
    return trace_passes;
}

void
_PyTraceOpt_SetPasses(unsigned passes)
{
    trace_passes = passes & _PyTRACE_PASS_ALL;
}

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
    _PyTraceWrites_Begin(&opt->writes, ir);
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
    PyMem_RawFree(opt->guard_of);
    PyMem_RawFree(opt);
}

const _PyTraceOptStats *
_PyTraceOpt_Stats(const _PyTraceOpt *opt)
{
    return &opt->stats;
}

static int
grow(void **items, uint32_t *cap, uint32_t len, size_t size)
{
    if (len < *cap) {
        return 0;
    }
    uint32_t want = *cap ? *cap * 2 : 64;
    void *more = PyMem_RawRealloc(*items, want * size);
    if (more == NULL) {
        return -1;
    }
    *items = more;
    *cap = want;
    return 0;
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
    uint32_t nw = w->n[a->field];
    uint32_t from = e->at;
    if (e->checked && w->pos[a->field][e->checked - 1] > from) {
        from = w->pos[a->field][e->checked - 1];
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
    if (_PyTraceIR_Writes(opt->ir, r) && _PyTraceWrites_Add(&opt->writes, r) < 0) {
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

/* ---- The backward passes (5, 6 and snapshot sharing) -------------------- */

typedef struct {
    _PyTraceIR *ir;
    uint32_t n;
    uint32_t loop;
    unsigned passes;
    _PyTraceRef *subst;         // what each value becomes
    uint8_t *removed;
    uint8_t *live;
    uint16_t *snap_of;          // each instruction's snapshot after sharing
    _PyTraceWrites writes;
    /* By value, after the uncounted removals: the instructions that name it
     * or a value replaced by it (touch), and those that take its owner
     * (take), each in trace order; CSR offsets in *_at */
    uint32_t *touch, *touch_at;
    uint32_t *take, *take_at;
    _PyTraceOptStats *stats;
} backward;

static _PyTraceRef
resolve(const backward *b, _PyTraceRef v)
{
    while (v < b->n && b->subst[v] != v) {
        v = b->subst[v];
    }
    return v;
}

/* Whether instruction k takes the owner of value v (an operand it spends,
 * or a phi's operand) */
static int
consumes(const backward *b, uint32_t k, _PyTraceRef v)
{
    const _PyTraceIns *ins = &b->ir->ins[k];
    const _PyTraceRef *args = _PyTraceIR_Args(b->ir, ins);
    for (int i = 0; i < ins->nargs; i++) {
        if (resolve(b, args[i]) == v &&
            (ins->op == _PyTRACE_OP_trace_Phi || _PyTraceIR_Spends(b->ir, k, i))) {
            return 1;
        }
    }
    return 0;
}

/* Whether instruction k names v: as an operand, a keeper or in its
 * snapshot */
static int
names(const backward *b, uint32_t k, _PyTraceRef v)
{
    const _PyTraceIR *ir = b->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
    for (int i = 0; i < ins->nargs; i++) {
        if (resolve(b, args[i]) == v) {
            return 1;
        }
    }
    if (ins->keeper != _PyTRACE_NO_REF && resolve(b, ins->keeper) == v) {
        return 1;
    }
    if (ins->snap != _PyTRACE_NO_SNAP) {
        const _PyTraceSnap *s = &ir->snaps[ins->snap];
        uint32_t nrefs = _PyTraceSnap_NRefs(ir, s);
        for (uint32_t i = 0; i < nrefs; i++) {
            _PyTraceRef r = _PyTraceSnap_Ref(ir, s, i).value;
            if (r != _PyTRACE_NO_REF && resolve(b, r) == v) {
                return 1;
            }
        }
    }
    return 0;
}

static int
written_between(const backward *b, const _PyTraceAccess *a, uint32_t from, uint32_t to)
{
    return _PyTraceWrites_Between(&b->writes, a, from, to, b->loop, b->removed) != UINT32_MAX;
}

/* Calls each(b, k, v, take) for every value v that instruction k names, in
 * trace order; take says whether k takes v's owner */
typedef void (*naming_fn)(backward *b, uint32_t k, _PyTraceRef v, int take);

static void
for_each_naming(backward *b, naming_fn each)
{
    const _PyTraceIR *ir = b->ir;
    for (uint32_t k = 0; k < b->n; k++) {
        const _PyTraceIns *ins = &ir->ins[k];
        const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            each(b, k, args[i], ins->op == _PyTRACE_OP_trace_Phi || _PyTraceIR_Spends(ir, k, i));
        }
        if (ins->keeper != _PyTRACE_NO_REF) {
            each(b, k, ins->keeper, 0);
        }
        if (ins->snap != _PyTRACE_NO_SNAP) {
            const _PyTraceSnap *s = &ir->snaps[ins->snap];
            for (uint32_t h = 0; h < s->nhomes; h++) {
                each(b, k, ir->homes[s->homes + h].value, 0);
            }
            for (uint32_t r = 0; r < s->nreleases; r++) {
                each(b, k, ir->releases[s->releases + r], 0);
            }
        }
    }
}

static void
count_naming(backward *b, uint32_t k, _PyTraceRef v, int take)
{
    v = resolve(b, v);
    if (v < b->n) {
        b->touch_at[v + 1]++;
        b->take_at[v + 1] += take;
    }
}

/* Fills touch and take, the counts in touch_at and take_at having become
 * each list's end (so filling moves them back to the starts) */
static void
fill_naming(backward *b, uint32_t k, _PyTraceRef v, int take)
{
    v = resolve(b, v);
    if (v < b->n) {
        b->touch[b->touch_at[v]++] = k;
        if (take) {
            b->take[b->take_at[v]++] = k;
        }
    }
}

/* One walk counting each value's namings, one filling them: every later
 * query asks a value's list rather than scanning the trace */
static int
index_namings(backward *b)
{
    uint32_t n = b->n;
    b->touch_at = PyMem_RawCalloc(n + 2, sizeof(uint32_t));
    b->take_at = PyMem_RawCalloc(n + 2, sizeof(uint32_t));
    if (b->touch_at == NULL || b->take_at == NULL) {
        return -1;
    }
    for_each_naming(b, count_naming);
    for (uint32_t v = 0; v < n; v++) {
        b->touch_at[v + 1] += b->touch_at[v];
        b->take_at[v + 1] += b->take_at[v];
    }
    b->touch = PyMem_RawMalloc((b->touch_at[n] + 1) * sizeof(uint32_t));
    b->take = PyMem_RawMalloc((b->take_at[n] + 1) * sizeof(uint32_t));
    if (b->touch == NULL || b->take == NULL) {
        return -1;
    }
    for_each_naming(b, fill_naming);
    /* Filling advanced each start to the next one's: shift back */
    for (uint32_t v = n; v > 0; v--) {
        b->touch_at[v] = b->touch_at[v - 1];
        b->take_at[v] = b->take_at[v - 1];
    }
    b->touch_at[0] = b->take_at[0] = 0;
    return 0;
}

/* Whether the borrow v stays alive and unwritten from its definition to
 * instruction to: each link of its keeper chain is a load of a field that
 * nothing may write in between, and the chain ends at the frame or a
 * kernel's argument (whose homes the IR never writes), an uncounted value,
 * or an owner that nothing takes in between */
static int
borrow_holds(const backward *b, _PyTraceRef v, uint32_t from, uint32_t to)
{
    const _PyTraceIR *ir = b->ir;
    for (int depth = 0; depth < 16; depth++) {
        const _PyTraceIns *ins = &ir->ins[v];
        switch (ins->op) {
            case _PyTRACE_OP_trace_Frame:
            case _PyTRACE_OP_trace_Arg:
                return 1;
            case _PyTRACE_OP_val_AsObject:
            case _PyTRACE_OP_val_FromObject:
            case _PyTRACE_OP_obj_AddressAt:
                v = _PyTraceIR_Args(ir, ins)[0];
                continue;
        }
        if (ins->rep == _PyTRACE_REP_WORD && (ins->own == _PyTRACE_OWN_UNCOUNTED ||
                                              ins->kind == _PyTRACE_KIND_IMMORTAL)) {
            return 1;
        }
        if (ins->rep == _PyTRACE_REP_WORD && ins->own == _PyTRACE_OWN_OWNED) {
            /* A replaced value is nothing a later instruction takes */
            if (resolve(b, v) != v) {
                return 1;
            }
            for (uint32_t i = b->take_at[v]; i < b->take_at[v + 1] && b->take[i] < to; i++) {
                uint32_t k = b->take[i];
                if (k > v && !b->removed[k] && consumes(b, k, v)) {
                    return 0;
                }
            }
            return 1;
        }
        if (ins->op != _PyTRACE_OP_obj_LoadField) {
            return 0;
        }
        _PyTraceAccess a = _PyTraceIR_Access(ir, v);
        if (written_between(b, &a, v < from ? v : from, to)) {
            return 0;
        }
        v = a.obj;
    }
    return 0;
}

/* Whether instruction k's snapshot is a continuation that names v */
static int
cont_names(const backward *b, uint32_t k, _PyTraceRef v)
{
    const _PyTraceIR *ir = b->ir;
    uint16_t snap = ir->ins[k].snap;
    if (snap == _PyTRACE_NO_SNAP || ir->snaps[snap].kind != _PyTRACE_SNAP_CONT) {
        return 0;
    }
    const _PyTraceSnap *s = &ir->snaps[snap];
    uint32_t nrefs = _PyTraceSnap_NRefs(ir, s);
    for (uint32_t i = 0; i < nrefs; i++) {
        _PyTraceSnapRef r = _PyTraceSnap_Ref(ir, s, i);
        if ((r.role == _PyTRACE_SREF_PAYLOAD || r.role == _PyTRACE_SREF_CAPTURE) &&
            r.value != _PyTRACE_NO_REF && resolve(b, r.value) == v) {
            return 1;
        }
    }
    return 0;
}

/* A pair d = own.Dup s ... own.Close d whose borrowed s holds in between:
 * both go and d becomes s.  d must have no other consumer and no use after
 * the close, and the pair lies on one side of the loop header. */
static int
cancel_pair(backward *b, uint32_t dup)
{
    const _PyTraceIR *ir = b->ir;
    _PyTraceRef s = resolve(b, _PyTraceIR_Args(ir, &ir->ins[dup])[0]);
    const _PyTraceIns *src = &ir->ins[s];
    if (src->rep != _PyTRACE_REP_WORD || src->own != _PyTRACE_OWN_BORROWED) {
        return 0;
    }
    /* Only instructions that name dup can stop the pair or close it.  Pairs
     * cancelled earlier replace an owned dup by a borrow, so no value comes
     * to stand for dup after the lists were made. */
    uint32_t close = UINT32_MAX;
    for (uint32_t i = b->touch_at[dup]; i < b->touch_at[dup + 1]; i++) {
        uint32_t k = b->touch[i];
        if (k <= dup || b->removed[k] || (i > b->touch_at[dup] && k == b->touch[i - 1])) {
            continue;
        }
        if (close != UINT32_MAX) {
            if (names(b, k, dup)) {
                return 0;
            }
            continue;
        }
        if (cont_names(b, k, dup)) {
            /* A continuation there disposes of the duplicate itself */
            return 0;
        }
        if (!consumes(b, k, dup)) {
            continue;
        }
        if (ir->ins[k].op != _PyTRACE_OP_own_Close) {
            return 0;
        }
        close = k;
    }
    if (close == UINT32_MAX) {
        return 0;
    }
    if (b->loop != UINT32_MAX && dup < b->loop && close > b->loop) {
        return 0;
    }
    if (!borrow_holds(b, s, dup, close)) {
        return 0;
    }
    b->removed[dup] = 1;
    b->removed[close] = 1;
    b->subst[dup] = s;
    return 1;
}

static int
refcount_pass(backward *b, _PyTraceKinds *kinds)
{
    const _PyTraceIR *ir = b->ir;
    for (uint32_t k = 0; k < b->n; k++) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (!b->removed[k] && (ins->op == _PyTRACE_OP_own_Close ||
                               ins->op == _PyTRACE_OP_own_Dup)) {
            _PyTraceRef v = resolve(b, _PyTraceIR_Args(ir, ins)[0]);
            if (_PyTraceKinds_Uncounted(kinds, v)) {
                b->removed[k] = 1;
                if (ins->op == _PyTRACE_OP_own_Dup) {
                    b->subst[k] = v;
                    b->stats->dups++;
                }
                else {
                    b->stats->closes++;
                }
            }
        }
        _PyTraceKinds_Step(kinds, k);
    }
    if (index_namings(b) < 0) {
        return -1;
    }
    for (uint32_t k = 0; k < b->n; k++) {
        if (!b->removed[k] && ir->ins[k].op == _PyTRACE_OP_own_Dup && cancel_pair(b, k)) {
            b->stats->pairs++;
        }
    }
    return 0;
}

static int
is_root(const _PyTraceIns *ins)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    switch (ins->op) {
        case _PyTRACE_OP_trace_Guard:
        case _PyTRACE_OP_trace_Loop:
        case _PyTRACE_OP_trace_Phi:
        case _PyTRACE_OP_trace_Thread:
        case _PyTRACE_OP_trace_Frame:
        case _PyTRACE_OP_own_Dup:
            return 1;
    }
    return info->ncases > 1 || info->test_only || ins->snap != _PyTRACE_NO_SNAP ||
           (info->effects & ~_PyTRACE_EFFECT_reads) != 0;
}

static void
mark(backward *b, _PyTraceRef v)
{
    v = resolve(b, v);
    if (v < b->n) {
        b->live[v] = 1;
    }
}

static void
dce_pass(backward *b)
{
    const _PyTraceIR *ir = b->ir;
    for (uint32_t k = b->n; k-- > 0;) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (b->removed[k]) {
            continue;
        }
        if (is_root(ins)) {
            b->live[k] = 1;
        }
        /* A phi's backedge value is defined after it */
        if (ins->op == _PyTRACE_OP_trace_Phi) {
            mark(b, _PyTraceIR_Args(ir, ins)[1]);
        }
    }
    for (uint32_t k = b->n; k-- > 0;) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (b->removed[k]) {
            continue;
        }
        if (!b->live[k]) {
            b->removed[k] = 1;
            b->stats->dead++;
            b->stats->dead_loads += ins->op == _PyTRACE_OP_obj_LoadField;
            continue;
        }
        const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            mark(b, args[i]);
        }
        if (ins->keeper != _PyTRACE_NO_REF) {
            mark(b, ins->keeper);
        }
        if (ins->snap != _PyTRACE_NO_SNAP) {
            const _PyTraceSnap *s = &ir->snaps[ins->snap];
            uint32_t nrefs = _PyTraceSnap_NRefs(ir, s);
            for (uint32_t i = 0; i < nrefs; i++) {
                _PyTraceSnapRef r = _PyTraceSnap_Ref(ir, s, i);
                if (r.value == _PyTRACE_NO_REF) {
                    continue;
                }
                _PyTraceRef v = resolve(b, r.value);
                mark(b, v);
                /* A home's borrow needs its keeper where the exit stores it */
                if ((r.role == _PyTRACE_SREF_HOME || r.role == _PyTRACE_SREF_COMMITTED) &&
                    v < b->n && ir->ins[v].keeper != _PyTRACE_NO_REF) {
                    mark(b, ir->ins[v].keeper);
                }
            }
        }
    }
}

/* A release of a value that a pass replaced is a count the trace no longer
 * takes: the substitute is a borrow or uncounted */
static int
keeps_release(const backward *b, _PyTraceRef v)
{
    return resolve(b, v) == v;
}

static int
same_snapshot(const backward *b, uint16_t x, uint16_t y)
{
    const _PyTraceIR *ir = b->ir;
    const _PyTraceSnap *s = &ir->snaps[x], *t = &ir->snaps[y];
    if (s->kind != t->kind || s->word != t->word || s->raise_entry != t->raise_entry ||
        s->nhomes != t->nhomes || s->kind == _PyTRACE_SNAP_CONT) {
        return 0;
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *p = &ir->homes[s->homes + h], *q = &ir->homes[t->homes + h];
        if (p->slot != q->slot || p->depth != q->depth || p->flags != q->flags ||
            resolve(b, p->value) != resolve(b, q->value)) {
            return 0;
        }
    }
    uint32_t i = 0, j = 0;
    for (;;) {
        while (i < s->nreleases && !keeps_release(b, ir->releases[s->releases + i])) {
            i++;
        }
        while (j < t->nreleases && !keeps_release(b, ir->releases[t->releases + j])) {
            j++;
        }
        if (i == s->nreleases || j == t->nreleases) {
            return i == s->nreleases && j == t->nreleases;
        }
        if (ir->releases[s->releases + i] != ir->releases[t->releases + j]) {
            return 0;
        }
        i++;
        j++;
    }
}

static void
share_pass(backward *b)
{
    const _PyTraceIR *ir = b->ir;
    uint16_t last = _PyTRACE_NO_SNAP;
    for (uint32_t k = 0; k < b->n; k++) {
        uint16_t snap = ir->ins[k].snap;
        if (b->removed[k] || snap == _PyTRACE_NO_SNAP) {
            continue;
        }
        if (last != _PyTRACE_NO_SNAP && snap != last && same_snapshot(b, last, snap)) {
            b->snap_of[k] = last;
            b->stats->snaps_shared++;
            continue;
        }
        last = snap;
    }
}

/* The continuation of snapshot s, with its values replaced, as out's
 * snapshot snap.  A continuation's owners are its template's to dispose of:
 * the refcount pass leaves a pair alone whose value it names (names()). */
static int
copy_cont(const backward *b, _PyTraceIR *out, const _PyTraceSnap *s, uint16_t snap,
          const _PyTraceRef *to)
{
    const _PyTraceIR *ir = b->ir;
    _PyTraceCont cont = ir->conts[s->cont];
    _PyTraceContValue *values = PyMem_RawMalloc((cont.nvalues + 1) * sizeof(*values));
    if (values == NULL) {
        return -1;
    }
    for (uint32_t i = 0; i < cont.nvalues; i++) {
        values[i] = ir->cont_values[cont.values + i];
        values[i].value = to[resolve(b, values[i].value)];
    }
    if (cont.payload != _PyTRACE_NO_REF) {
        cont.payload = to[resolve(b, cont.payload)];
    }
    int rc = _PyTraceIR_Continue(out, snap, &cont, values, cont.nvalues);
    PyMem_RawFree(values);
    return rc;
}

/* The trace without the removed instructions, values replaced, and only
 * the snapshots its instructions use */
static _PyTraceIR *
compact(backward *b)
{
    const _PyTraceIR *ir = b->ir;
    _PyTraceIR *out = _PyTraceIR_New(ir->kernel);
    _PyTraceRef *to = PyMem_RawMalloc((b->n + 1) * sizeof(_PyTraceRef));
    uint16_t *snap_to = PyMem_RawMalloc((ir->nsnaps + 1) * sizeof(uint16_t));
    _PyTraceHome *homes = NULL;
    _PyTraceRef *releases = NULL;
    _PyTraceRef *next = NULL;
    uint32_t most = 1;
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        uint32_t m = ir->snaps[i].nhomes > ir->snaps[i].nreleases ? ir->snaps[i].nhomes
                                                                   : ir->snaps[i].nreleases;
        most = m > most ? m : most;
    }
    homes = PyMem_RawMalloc(most * sizeof(_PyTraceHome));
    releases = PyMem_RawMalloc(most * sizeof(_PyTraceRef));
    if (out == NULL || to == NULL || snap_to == NULL || homes == NULL || releases == NULL) {
        goto fail;
    }
    memset(snap_to, 0xFF, (ir->nsnaps + 1) * sizeof(uint16_t));
    for (uint32_t k = 0; k < b->n; k++) {
        to[k] = _PyTRACE_NO_REF;
        if (b->removed[k]) {
            continue;
        }
        _PyTraceIns proto = ir->ins[k];
        const _PyTraceRef *args = _PyTraceIR_Args(ir, &proto);
        _PyTraceRef nargs[_PyTRACE_MAX_ARGS + 2];
        for (int i = 0; i < proto.nargs; i++) {
            /* A phi's backedge value is set when it is emitted */
            int back = proto.op == _PyTRACE_OP_trace_Phi && i == 1;
            nargs[i] = back ? 0 : to[resolve(b, args[i])];
        }
        if (proto.keeper != _PyTRACE_NO_REF) {
            proto.keeper = to[resolve(b, proto.keeper)];
        }
        uint16_t snap = b->snap_of[k];
        if (snap != _PyTRACE_NO_SNAP && snap_to[snap] == _PyTRACE_NO_SNAP) {
            const _PyTraceSnap *s = &ir->snaps[snap];
            uint32_t nreleases = 0;
            for (uint32_t h = 0; h < s->nhomes; h++) {
                homes[h] = ir->homes[s->homes + h];
                homes[h].value = to[resolve(b, homes[h].value)];
            }
            for (uint32_t r = 0; r < s->nreleases; r++) {
                _PyTraceRef v = ir->releases[s->releases + r];
                if (keeps_release(b, v)) {
                    releases[nreleases++] = to[v];
                }
            }
            snap_to[snap] = _PyTraceIR_Snapshot(out, s->kind, s->word, s->raise_entry,
                                                homes, s->nhomes, releases, nreleases);
            if (s->kind == _PyTRACE_SNAP_CONT && snap_to[snap] != _PyTRACE_NO_SNAP &&
                copy_cont(b, out, s, snap_to[snap], to) < 0) {
                goto fail;
            }
        }
        proto.snap = snap == _PyTRACE_NO_SNAP ? _PyTRACE_NO_SNAP : snap_to[snap];
        out->loc = ir->locs != NULL ? ir->locs[k] : 0;
        to[k] = _PyTraceIR_Emit(out, &proto, nargs);
        if (to[k] == _PyTRACE_NO_REF) {
            goto fail;
        }
    }
    for (uint32_t k = 0; k < b->n; k++) {
        if (to[k] != _PyTRACE_NO_REF && ir->ins[k].op == _PyTRACE_OP_trace_Phi) {
            _PyTraceRef back = resolve(b, _PyTraceIR_Args(ir, &ir->ins[k])[1]);
            out->operands[out->ins[to[k]].args + 1] = to[back];
        }
    }
    /* next[k]: where instruction k, or the first kept one after it, went */
    next = PyMem_RawMalloc((b->n + 1) * sizeof(_PyTraceRef));
    if (next == NULL) {
        goto fail;
    }
    next[b->n] = out->nins;
    for (uint32_t k = b->n; k-- > 0;) {
        next[k] = to[k] != _PyTRACE_NO_REF ? to[k] : next[k + 1];
    }
    for (uint32_t i = 0; i < ir->nelided; i++) {
        const _PyTraceElided *e = &ir->elided[i];
        _PyTraceRef cond = resolve(b, e->cond);
        if (cond >= b->n || to[cond] == _PyTRACE_NO_REF) {
            continue;
        }
        if (out->error || grow((void **)&out->elided, &out->elided_cap, out->nelided,
                               sizeof(_PyTraceElided)) < 0) {
            goto fail;
        }
        out->elided[out->nelided++] = (_PyTraceElided){
            next[e->at < b->n ? e->at : b->n], to[cond], e->want};
    }
    if (out->error) {
        goto fail;
    }
    PyMem_RawFree(to);
    PyMem_RawFree(next);
    PyMem_RawFree(snap_to);
    PyMem_RawFree(homes);
    PyMem_RawFree(releases);
    return out;
fail:
    _PyTraceIR_Free(out);
    PyMem_RawFree(next);
    PyMem_RawFree(to);
    PyMem_RawFree(snap_to);
    PyMem_RawFree(homes);
    PyMem_RawFree(releases);
    return NULL;
}

int
_PyTraceOpt_Run(_PyTraceIR **pir, unsigned passes, _PyTraceOptStats *stats)
{
    _PyTraceIR *ir = *pir;
    backward b = {.ir = ir, .n = ir->nins, .loop = UINT32_MAX, .passes = passes,
                  .stats = stats};
    uint32_t n = ir->nins;
    b.subst = PyMem_RawMalloc((n + 1) * sizeof(_PyTraceRef));
    b.removed = PyMem_RawCalloc(n + 1, 1);
    b.live = PyMem_RawCalloc(n + 1, 1);
    b.snap_of = PyMem_RawMalloc((n + 1) * sizeof(uint16_t));
    _PyTraceWrites_Begin(&b.writes, ir);
    _PyTraceKinds kinds = {0};
    int rc = -1;
    if (b.subst == NULL || b.removed == NULL || b.live == NULL || b.snap_of == NULL ||
        _PyTraceWrites_Init(&b.writes, ir) < 0 || _PyTraceKinds_Init(&kinds, ir) < 0) {
        goto done;
    }
    for (uint32_t k = 0; k < n; k++) {
        b.subst[k] = (_PyTraceRef)k;
        b.snap_of[k] = ir->ins[k].snap;
        if (ir->ins[k].op == _PyTRACE_OP_trace_Loop) {
            b.loop = k;
        }
    }
    if ((passes & _PyTRACE_PASS_REFCOUNT) && refcount_pass(&b, &kinds) < 0) {
        goto done;
    }
    if (passes & _PyTRACE_PASS_DCE) {
        dce_pass(&b);
    }
    if (passes & _PyTRACE_PASS_SHARE) {
        share_pass(&b);
    }
    _PyTraceIR *out = compact(&b);
    if (out == NULL) {
        goto done;
    }
    out->opt = ir->opt;
    _PyTraceIR_Free(ir);
    *pir = out;
    rc = 0;
done:
    _PyTraceKinds_Fini(&kinds);
    PyMem_RawFree(b.subst);
    PyMem_RawFree(b.removed);
    PyMem_RawFree(b.live);
    PyMem_RawFree(b.snap_of);
    _PyTraceWrites_Fini(&b.writes);
    PyMem_RawFree(b.touch);
    PyMem_RawFree(b.touch_at);
    PyMem_RawFree(b.take);
    PyMem_RawFree(b.take_at);
    return rc;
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
