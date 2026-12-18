/* The analyses that trace passes ask (Include/internal/pycore_jit_pass.h):
   accesses and aliasing, ROOTS, USES and WRITES.  Each is built in
   one or two linear walks, or kept by a builder as it emits, and answers
   in O(1) or O(log n).

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* ---- Accesses and aliasing --------------------------------------------- */

_PyTraceAccess
_PyJitIR_Access(const _PyJitIR *ir, uint32_t k)
{
    switch (ir->ins[k].op) {
        case _PyJIT_OP_obj_LoadField: {
            _PyJitV_obj_LoadField v = _PyJitV_obj_LoadField_of(ir, k);
            return (_PyTraceAccess){v.field, v.obj, v.index, v.index != _PyJIT_NO_REF ? 0 : v.at};
        }
        case _PyJIT_OP_obj_StoreField: {
            _PyJitV_obj_StoreField v = _PyJitV_obj_StoreField_of(ir, k);
            return (_PyTraceAccess){v.field, v.obj, v.index, v.index != _PyJIT_NO_REF ? 0 : v.at};
        }
        default: {
            _PyJitV_obj_InitField v = _PyJitV_obj_InitField_of(ir, k);
            return (_PyTraceAccess){v.field, v.obj, v.index, v.index != _PyJIT_NO_REF ? 0 : v.at};
        }
    }
}

_PyJitRef
_PyJitIR_StoredValue(const _PyJitIR *ir, uint32_t k)
{
    if (ir->ins[k].op == _PyJIT_OP_obj_StoreField) {
        return _PyJitV_obj_StoreField_of(ir, k).value;
    }
    return _PyJitV_obj_InitField_of(ir, k).value;
}

/* The object a pointer is a view of: through val.AsObject and
 * obj.AddressAt (ROOTS' object root, for callers without the analysis) */
static _PyJitRef
object_root(const _PyJitIR *ir, _PyJitRef p)
{
    while (p < ir->nins && (ir->ins[p].op == _PyJIT_OP_val_AsObject ||
                            ir->ins[p].op == _PyJIT_OP_obj_AddressAt)) {
        p = ir->ins[p].op == _PyJIT_OP_val_AsObject
            ? _PyJitV_val_AsObject_of(ir, p).v : _PyJitV_obj_AddressAt_of(ir, p).obj;
    }
    return p;
}

/* Whether value v is a new object: case 0 of an op whose result is one, or
 * a frame the trace pushed (new_frame), which no earlier value points into */
static int
is_fresh(const _PyJitIR *ir, _PyJitRef v)
{
    if (v >= ir->nins) {
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ir->ins[v].op];
    return (info->fresh || info->new_frame) && _PyJitIR_Case(&ir->ins[v]) == 0;
}

/* Whether objects of roots ra and rb, which differ, may be one: a new
 * object is none that the trace held before it was made */
static int
roots_may_alias(const _PyJitIR *ir, _PyJitRef ra, _PyJitRef rb)
{
    if (ra == rb) {
        return 1;
    }
    if (is_fresh(ir, ra) && (is_fresh(ir, rb) || rb < ra)) {
        return 0;
    }
    if (is_fresh(ir, rb) && ra < rb) {
        return 0;
    }
    return 1;
}

int
_PyJitIR_MayAlias(const _PyJitIR *ir, const _PyTraceAccess *a, const _PyTraceAccess *b)
{
    if (a->field != b->field) {
        return 0;
    }
    if (a->obj == b->obj) {
        if (a->index == _PyJIT_NO_REF && b->index == _PyJIT_NO_REF) {
            return a->at == b->at;
        }
        return 1;
    }
    return roots_may_alias(ir, object_root(ir, a->obj), object_root(ir, b->obj));
}

static int
writes_field(const _PyJitOpInfo *info, uint16_t field)
{
    if (_PyJitField_IsImmutable(field)) {
        return 0;
    }
    return (info->writes[field / 64] >> (field % 64)) & 1;
}

/* Scalar fields marked `init` in layouts.rop are immutable after object
 * publication, so wholesale runs_python calls (which conservatively set all
 * write bits) cannot mutate them on any already-live object. */
static inline int
skips_init_field(const _PyJitOpInfo *info, int f)
{
    return info->writes_through == 0 &&
           (info->effects & _PyJIT_EFFECT_runs_python) != 0 &&
           _PyJit_Fields[f].is_init &&
           _PyJit_Fields[f].shape == _PyJIT_SHAPE_SCALAR;
}

int
_PyJitIR_MayWrite(const _PyJitIR *ir, uint32_t k, const _PyTraceAccess *a)
{
    const _PyJitIns *ins = &ir->ins[k];
    _PyJitMemAccess ma;
    if (_PyJitIR_MemAccess(ir, (_PyJitRef)k, &ma) && ma.role >= _PyJIT_MEM_STORE) {
        if (ma.kind == _PyJIT_MEMKIND_FIELD) {
            _PyTraceAccess w = _PyJitIR_Access(ir, k);
            return _PyJitIR_MayAlias(ir, &w, a);
        }
        _PyJitRef root = object_root(ir, ma.base);
        return root >= ir->nins || ir->ins[root].op != _PyJIT_OP_trace_Slot;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (!writes_field(info, a->field) || skips_init_field(info, a->field)) {
        return 0;
    }
    if (info->writes_through) {
        _PyJitRef obj = _PyJitIR_Operands(ir, ins)[info->writes_through - 1];
        return obj == a->obj ||
               roots_may_alias(ir, object_root(ir, obj), object_root(ir, a->obj));
    }
    return 1;
}

int
_PyJitIR_Writes(const _PyJitIR *ir, uint32_t k)
{
    const _PyJitIns *ins = &ir->ins[k];
    if (_PyJitOp_IsHeapStore(ins->op)) {
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    for (int i = 0; i < _PyJIT_FIELD_WORDS; i++) {
        if (info->writes[i]) {
            return 1;
        }
    }
    return 0;
}

int
_PyJitIR_Spends(const _PyJitIR *ir, uint32_t k, int i)
{
    const _PyJitIns *ins = &ir->ins[k];
    _PyJitMemAccess ma;
    if (_PyJitIR_MemAccess(ir, (_PyJitRef)k, &ma) && ma.role >= _PyJIT_MEM_STORE) {
        return i == ins->nargs - 1 && ma.owned;
    }
    return i < 8 && (_PyJit_Ops[ins->op].spends >> i) & 1;
}

#ifndef NDEBUG
uint8_t
_PyJitOp_SinkOwn(uint16_t op, uint8_t rep, const _PyJitIR *ir,
                 const _PyJitRef *args, int nargs, _PyJitRef *out_keeper)
{
    *out_keeper = _PyJIT_NO_REF;
    if (rep != _PyJIT_REP_WORD) {
        return _PyJIT_OWN_NONE;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->mem_role == _PyJIT_MEM_LOAD && nargs >= 1) {
        *out_keeper = args[0];
        return _PyJIT_OWN_BORROWED;
    }
    for (int i = 0; i < info->nensures; i++) {
        if (info->ensures[i].subject != _PyTRACE_FACT_RESULT) {
            continue;
        }
        uint8_t f = info->ensures[i].fact;
        if ((_PyTrace_Facts[f].implies & _PyTRACE_FACTS_UNCOUNTED) != 0) {
            return _PyJIT_OWN_UNCOUNTED;
        }
        if (f == _PyTRACE_FACT_EXACT) {
            const void *tp = info->ensures[i].type;
            for (int t = 0; t < _PyJIT_EXACT_TYPES; t++) {
                if (_PyTrace_ExactTypes[t].type == tp &&
                    (_PyTrace_ExactTypes[t].implies & _PyTRACE_FACTS_UNCOUNTED) != 0)
                {
                    return _PyJIT_OWN_UNCOUNTED;
                }
            }
        }
    }
    if (op == _PyJIT_OP_arith_Xor && nargs == 2 && ir != NULL) {
        if (args[0] < ir->nins &&
            ir->ins[args[0]].own == _PyJIT_OWN_BORROWED)
        {
            *out_keeper = ir->ins[args[0]].keeper;
            return _PyJIT_OWN_BORROWED;
        }
        if (args[1] < ir->nins &&
            ir->ins[args[1]].own == _PyJIT_OWN_BORROWED)
        {
            *out_keeper = ir->ins[args[1]].keeper;
            return _PyJIT_OWN_BORROWED;
        }
    }
    return _PyJIT_OWN_NONE;
}
#endif

/* ---- ROOTS ------------------------------------------------------------- */

void
_PyTraceRoots_Begin(_PyTraceRoots *r, const _PyJitIR *ir)
{
    memset(r, 0, sizeof(*r));
    r->ir = ir;
}

int
_PyTraceRoots_Add(_PyTraceRoots *r, uint32_t k)
{
    if (k >= r->cap) {
        uint32_t cap = r->cap ? r->cap * 2 : 256;
        while (cap <= k) {
            cap *= 2;
        }
        _PyJitZone *zone = r->ir->zone;
        size_t old = (size_t)r->cap * sizeof(_PyJitRef);
        size_t new = (size_t)cap * sizeof(_PyJitRef);
        _PyJitRef *word = _PyJitZone_Grow(zone, r->word, old, new);
        if (word == NULL) {
            return -1;
        }
        r->word = word;
        _PyJitRef *object = _PyJitZone_Grow(zone, r->object, old, new);
        if (object == NULL) {
            return -1;
        }
        r->object = object;
        _PyJitRef *source = _PyJitZone_Grow(zone, r->source, old, new);
        if (source == NULL) {
            return -1;
        }
        r->source = source;
        r->cap = cap;
    }
    const _PyJitIR *ir = r->ir;
    r->word[k] = r->object[k] = r->source[k] = (_PyJitRef)k;
    switch (ir->ins[k].op) {
        case _PyJIT_OP_own_Dup: {
            _PyJitRef v = _PyJitV_own_Dup_of(ir, k).value;
            r->word[k] = v < k ? r->word[v] : (_PyJitRef)k;
            /* The same word views the same object */
            r->object[k] = v < k ? r->object[v] : (_PyJitRef)k;
            break;
        }
        case _PyJIT_OP_obj_StoreField: {
            /* The old owner whose word is a known load (trace_mem.c) */
            _PyJitRef v = ir->ins[k].keeper;
            if (v < k && ir->ins[k].rep == _PyJIT_REP_WORD &&
                ir->ins[k].own == _PyJIT_OWN_OWNED) {
                r->word[k] = r->word[v];
                r->object[k] = r->object[v];
            }
            break;
        }
        case _PyJIT_OP_val_AsObject: {
            _PyJitRef v = _PyJitV_val_AsObject_of(ir, k).v;
            r->object[k] = v < k ? r->object[v] : (_PyJitRef)k;
            break;
        }
        case _PyJIT_OP_obj_AddressAt: {
            _PyJitRef v = _PyJitV_obj_AddressAt_of(ir, k).obj;
            r->object[k] = v < k ? r->object[v] : (_PyJitRef)k;
            break;
        }
        case _PyJIT_OP_val_FromObject: {
            _PyJitRef v = _PyJitV_val_FromObject_of(ir, k).o;
            r->source[k] = v < k ? r->source[v] : (_PyJitRef)k;
            break;
        }
    }
    r->n = k + 1;
    return 0;
}

int
_PyTraceRoots_Build(_PyTraceRoots *r, const _PyJitIR *ir)
{
    _PyTraceRoots_Begin(r, ir);
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTrace_Work.steps++;
        if (_PyTraceRoots_Add(r, k) < 0) {
            return -1;
        }
    }
    return 0;
}

/* ---- USES -------------------------------------------------------------- */

int
_PyTraceDefUse_Build(_PyTraceDefUse *du, const _PyJitIR *ir)
{
    uint32_t n = ir->nins;
    du->ir = ir;
    du->n = n;
    du->uses = NULL;
    du->start = _PyJitZone_Alloc(ir->zone, (n + 2) * sizeof(uint32_t));
    if (du->start == NULL) {
        return -1;
    }
    _PyTraceUses it;
    _PyTraceUse u;
    /* Count each value's uses into start[v + 1], sum, then fill, which
     * moves each start to the next value's: shift back */
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            if (u.value < n) {
                du->start[u.value + 1]++;
            }
        }
    }
    for (uint32_t v = 0; v < n; v++) {
        du->start[v + 1] += du->start[v];
    }
    du->uses = _PyJitZone_Alloc(ir->zone, (du->start[n] + 1) * sizeof(_PyTraceUseOf));
    if (du->uses == NULL) {
        return -1;
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            if (u.value < n) {
                du->uses[du->start[u.value]++] = (_PyTraceUseOf){k, u.role, u.takes};
            }
        }
    }
    for (uint32_t v = n; v > 0; v--) {
        du->start[v] = du->start[v - 1];
    }
    du->start[0] = 0;
    return 0;
}

/* ---- WRITES ------------------------------------------------------------ */

/* The stores of one object of a field: by constant index, by variable
 * index, or all of them */
enum {
    KEY_EMPTY,
    KEY_IMM,
    KEY_VAR,
    KEY_ANY,
};

struct _PyTraceWriteKey {
    uint16_t field;
    uint8_t kind;
    _PyJitRef obj;
    int64_t at;
    _PyTraceWriteList list;
};

static uint32_t
hash_key(uint16_t field, uint8_t kind, _PyJitRef obj, int64_t at)
{
    uint64_t h = ((uint64_t)field << 24 | (uint64_t)kind << 16 | obj) * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)at * 0xC2B2AE3D27D4EB4FULL;
    return (uint32_t)(h ^ (h >> 31));
}

static _PyTraceWriteKey *
key_slot(_PyTraceWriteKey *keys, uint32_t cap, uint16_t field, uint8_t kind,
         _PyJitRef obj, int64_t at)
{
    uint32_t h = hash_key(field, kind, obj, at) & (cap - 1);
    for (;;) {
        _PyTraceWriteKey *e = &keys[h];
        if (e->kind == KEY_EMPTY ||
            (e->field == field && e->kind == kind && e->obj == obj && e->at == at)) {
            return e;
        }
        h = (h + 1) & (cap - 1);
    }
}

static const _PyTraceWriteList *
key_find(const _PyTraceWrites *w, uint16_t field, uint8_t kind, _PyJitRef obj, int64_t at)
{
    if (w->keys_cap == 0) {
        return NULL;
    }
    _PyTraceWriteKey *e = key_slot(w->keys, w->keys_cap, field, kind, obj, at);
    return e->kind == KEY_EMPTY ? NULL : &e->list;
}

static int
list_append(_PyJitZone *zone, _PyTraceWriteList *l, uint32_t k)
{
    if (_PyJitZone_Reserve(zone, (void **)&l->pos, &l->cap, l->n, 1, sizeof(uint32_t)) < 0) {
        return -1;
    }
    l->pos[l->n++] = k;
    return 0;
}

static int
key_append(_PyTraceWrites *w, uint16_t field, uint8_t kind, _PyJitRef obj, int64_t at,
           uint32_t k)
{
    if (2 * (w->nkeys + 1) > w->keys_cap) {
        uint32_t cap = w->keys_cap ? 2 * w->keys_cap : 64;
        _PyTraceWriteKey *keys = _PyJitZone_Alloc(w->ir->zone, cap * sizeof(_PyTraceWriteKey));
        if (keys == NULL) {
            return -1;
        }
        for (uint32_t i = 0; i < w->keys_cap; i++) {
            _PyTraceWriteKey *e = &w->keys[i];
            if (e->kind != KEY_EMPTY) {
                *key_slot(keys, cap, e->field, e->kind, e->obj, e->at) = *e;
            }
        }
        w->keys = keys;
        w->keys_cap = cap;
    }
    _PyTraceWriteKey *e = key_slot(w->keys, w->keys_cap, field, kind, obj, at);
    if (e->kind == KEY_EMPTY) {
        *e = (_PyTraceWriteKey){field, kind, obj, at, {NULL, 0, 0}};
        w->nkeys++;
    }
    return list_append(w->ir->zone, &e->list, k);
}

void
_PyTraceWrites_Begin(_PyTraceWrites *w, const _PyJitIR *ir, const _PyTraceRoots *roots,
                     int skip_home_keepers)
{
    memset(w, 0, sizeof(*w));
    w->ir = ir;
    w->roots = roots;
    w->skip_home_keepers = skip_home_keepers;
}

/* Field f is written at k, by the object obj (NO_REF: wholesale) */
static int
field_append(_PyTraceWrites *w, uint16_t f, uint32_t k, _PyJitRef obj)
{
    _PyTraceFieldWrites *fw = &w->field[f];
    uint32_t i = fw->all.n;
    _PyJitZone *zone = w->ir->zone;
    if (_PyJitZone_Reserve(zone, (void **)&fw->obj, &fw->obj_cap, i, 1,
                             sizeof(_PyJitRef)) < 0 ||
        list_append(zone, &fw->all, k) < 0) {
        return -1;
    }
    fw->obj[i] = obj;
    if (fw->nruns == 0 || fw->obj[fw->runs[fw->nruns - 1]] != obj) {
        if (_PyJitZone_Reserve(zone, (void **)&fw->runs, &fw->runs_cap, fw->nruns, 1,
                                 sizeof(uint32_t)) < 0) {
            return -1;
        }
        fw->runs[fw->nruns++] = i;
    }
    return 0;
}

/* Whether a write of Frame.slots at k leaves the homes a trace reads by
 * borrow (pass 7, keeps_homes()).  A row that reads the frame for its
 * call's operands (frame_args: a binder such as push_plan) moves the
 * temporaries the flush before it stored and counts the locals: the homes
 * read by borrow stay */
static int
keeps_homes(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    return ins->op == _PyJIT_OP_trace_Flush ||
           (info->lowering == _PyJIT_LOWER_CALL &&
            ((info->effects & (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_polls)) ||
             info->frame_args));
}

int
_PyTraceWrites_Add(_PyTraceWrites *w, uint32_t k)
{
    const _PyJitIns *ins = &w->ir->ins[k];
    _PyJitMemAccess ma;
    if (_PyJitIR_MemAccess(w->ir, (_PyJitRef)k, &ma) && ma.role >= _PyJIT_MEM_STORE) {
        if (ma.kind == _PyJIT_MEMKIND_FIELD) {
            _PyTraceAccess a = _PyJitIR_Access(w->ir, k);
            if (field_append(w, a.field, k, a.obj) < 0 ||
                key_append(w, a.field, KEY_ANY, a.obj, 0, k) < 0) {
                return -1;
            }
            if (a.index != _PyJIT_NO_REF) {
                return key_append(w, a.field, KEY_VAR, a.obj, 0, k);
            }
            return key_append(w, a.field, KEY_IMM, a.obj, a.at, k);
        }
        _PyJitRef root = object_root(w->ir, ma.base);
        if (root < w->ir->nins && w->ir->ins[root].op == _PyJIT_OP_trace_Slot) {
            return 0;
        }
        int may_be_frame = (root >= w->ir->nins ||
                            w->ir->ins[root].op == _PyJIT_OP_trace_Arg ||
                            w->ir->ins[root].op == _PyJIT_OP_frame_Materialize ||
                            (w->ir->ins[root].op == _PyJIT_OP_obj_LoadField &&
                             (w->ir->ins[root].field == _PyJIT_FIELD_Frame_previous ||
                              w->ir->ins[root].field == _PyJIT_FIELD_Thread_current_frame)));
        for (uint16_t f = 0; f < _PyJIT_FIELD_COUNT; f++) {
            if (_PyJitField_IsImmutable(f)) {
                continue;
            }
            if (f == _PyJIT_FIELD_Frame_slots && !may_be_frame) {
                continue;
            }
            if (field_append(w, f, k, _PyJIT_NO_REF) < 0) {
                return -1;
            }
        }
        return 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    /* A row whose writes are of one operand's object writes any index of
     * its fields there; any other row's reach every object */
    _PyJitRef obj = info->writes_through
                      ? _PyJitIR_Operands(w->ir, ins)[info->writes_through - 1]
                      : _PyJIT_NO_REF;
    for (int i = 0; i < _PyJIT_FIELD_WORDS; i++) {
        for (uint64_t bits = info->writes[i]; bits != 0; bits &= bits - 1) {
            int f = i * 64 + __builtin_ctzll(bits);
            if (f >= _PyJIT_FIELD_COUNT ||
                _PyJitField_IsImmutable((uint16_t)f) ||
                skips_init_field(info, f) ||
                (w->skip_home_keepers && f == _PyJIT_FIELD_Frame_slots && keeps_homes(ins))) {
                continue;
            }
            if (field_append(w, (uint16_t)f, k, obj) < 0 ||
                (obj != _PyJIT_NO_REF &&
                 (key_append(w, (uint16_t)f, KEY_ANY, obj, 0, k) < 0 ||
                  key_append(w, (uint16_t)f, KEY_VAR, obj, 0, k) < 0))) {
                return -1;
            }
        }
    }
    return 0;
}

int
_PyTraceWrites_Build(_PyTraceWrites *w, const _PyJitIR *ir, const _PyTraceRoots *roots,
                     int skip_home_keepers)
{
    _PyTraceWrites_Begin(w, ir, roots, skip_home_keepers);
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTrace_Work.steps++;
        if (_PyTraceWrites_Add(w, k) < 0) {
            return -1;
        }
    }
    return 0;
}

/* The index of the first position in pos[0:n] above from */
static uint32_t
first_above(const uint32_t *pos, uint32_t n, uint32_t from)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (pos[mid] <= from) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    return lo;
}

/* The first write of list l with from < w < to that is not removed */
static uint32_t
list_first(const _PyTraceWriteList *l, uint32_t from, uint32_t to, const uint8_t *removed)
{
    if (l == NULL) {
        return UINT32_MAX;
    }
    _PyTrace_Work.queries++;
    for (uint32_t i = first_above(l->pos, l->n, from); i < l->n && l->pos[i] < to; i++) {
        _PyTrace_Work.queries++;
        if (removed == NULL || !removed[l->pos[i]]) {
            return l->pos[i];
        }
    }
    return UINT32_MAX;
}

uint32_t
_PyTraceWrites_Between(const _PyTraceWrites *w, const _PyTraceAccess *a, uint32_t from,
                       uint32_t to, uint32_t loop, const uint8_t *removed)
{
    if (loop != UINT32_MAX && from < loop && loop <= to) {
        to = UINT32_MAX;
    }
    const _PyTraceFieldWrites *fw = &w->field[a->field];
    if (fw->all.n == 0) {
        return UINT32_MAX;
    }
    /* The stores of a's own object: those that may reach its index */
    uint32_t best;
    if (a->index != _PyJIT_NO_REF) {
        best = list_first(key_find(w, a->field, KEY_ANY, a->obj, 0), from, to, removed);
    }
    else {
        best = list_first(key_find(w, a->field, KEY_IMM, a->obj, a->at), from, to, removed);
        uint32_t var = list_first(key_find(w, a->field, KEY_VAR, a->obj, 0), from, to,
                                  removed);
        best = var < best ? var : best;
    }
    if (best < to) {
        to = best;
    }
    /* The writes of other objects, a run of one object at a time */
    uint32_t i0 = first_above(fw->all.pos, fw->all.n, from);
    if (i0 == fw->all.n || fw->all.pos[i0] >= to) {
        return best;
    }
    uint32_t r = first_above(fw->runs, fw->nruns, i0);
    r = r > 0 ? r - 1 : 0;
    _PyJitRef ra = _PyTraceRoots_Object(w->roots, a->obj);
    for (int budget = 0; r < fw->nruns; r++, budget++) {
        uint32_t s = fw->runs[r] > i0 ? fw->runs[r] : i0;
        uint32_t e = r + 1 < fw->nruns ? fw->runs[r + 1] : fw->all.n;
        if (fw->all.pos[s] >= to) {
            break;
        }
        _PyTrace_Work.queries++;
        if (budget == _PyTRACE_WRITES_BUDGET) {
            /* Unproven: this write may reach a */
            return fw->all.pos[s];
        }
        _PyJitRef obj = fw->obj[s];
        if (obj == a->obj) {
            continue;
        }
        if (obj != _PyJIT_NO_REF &&
            !roots_may_alias(w->ir, ra, _PyTraceRoots_Object(w->roots, obj))) {
            continue;
        }
        for (uint32_t j = s; j < e && fw->all.pos[j] < to; j++) {
            _PyTrace_Work.queries++;
            if (removed == NULL || !removed[fw->all.pos[j]]) {
                return fw->all.pos[j];
            }
        }
    }
    return best;
}

uint32_t
_PyTraceWrites_MemBetween(const _PyTraceWrites *w, const _PyJitMemAccess *ma, uint32_t ins,
                          uint32_t from, uint32_t to, uint32_t loop,
                          const uint8_t *removed)
{
    if (ma->kind == _PyJIT_MEMKIND_FIELD) {
        _PyTraceAccess a = _PyJitIR_Access(w->ir, ins);
        return _PyTraceWrites_Between(w, &a, from, to, loop, removed);
    }
    if (ma->base < w->ir->nins && w->ir->ins[ma->base].op == _PyJIT_OP_trace_Slot) {
        return UINT32_MAX;
    }
    static const uint16_t item_fields[3] = {
        _PyJIT_FIELD_List_items,
        _PyJIT_FIELD_Tuple_items,
        _PyJIT_FIELD_InlineValues_values,
    };
    uint32_t best = UINT32_MAX;
    for (int fi = 0; fi < 3; fi++) {
        _PyTraceAccess a = {item_fields[fi], ma->base, ma->base, -1};
        uint32_t pos = _PyTraceWrites_Between(w, &a, from, to, loop, removed);
        if (pos < best) {
            best = pos;
        }
    }
    return best;
}

#endif  /* _PY_JIT_SUPPORTED */
