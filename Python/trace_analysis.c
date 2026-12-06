/* The analyses that trace passes ask (Include/internal/pycore_trace_pass.h):
   accesses and aliasing, ROOTS, USES and WRITES.  Each is built in
   one or two linear walks, or kept by a builder as it emits, and answers
   in O(1) or O(log n).

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

/* ---- Accesses and aliasing --------------------------------------------- */

static int
is_store(uint16_t op)
{
    return op == _PyTRACE_OP_obj_StoreField || op == _PyTRACE_OP_obj_InitField;
}

static int
is_mem_store(uint16_t op)
{
    return op == _PyTRACE_OP_mem_Store8 || op == _PyTRACE_OP_mem_Store16 ||
           op == _PyTRACE_OP_mem_Store32 || op == _PyTRACE_OP_mem_Store64;
}

_PyTraceAccess
_PyTraceIR_Access(const _PyTraceIR *ir, uint32_t k)
{
    switch (ir->ins[k].op) {
        case _PyTRACE_OP_obj_LoadField: {
            _PyTraceV_obj_LoadField v = _PyTraceV_obj_LoadField_of(ir, k);
            return (_PyTraceAccess){v.field, v.obj, v.index, v.index != _PyTRACE_NO_REF ? 0 : v.at};
        }
        case _PyTRACE_OP_obj_StoreField: {
            _PyTraceV_obj_StoreField v = _PyTraceV_obj_StoreField_of(ir, k);
            return (_PyTraceAccess){v.field, v.obj, v.index, v.index != _PyTRACE_NO_REF ? 0 : v.at};
        }
        default: {
            _PyTraceV_obj_InitField v = _PyTraceV_obj_InitField_of(ir, k);
            return (_PyTraceAccess){v.field, v.obj, v.index, v.index != _PyTRACE_NO_REF ? 0 : v.at};
        }
    }
}

_PyTraceRef
_PyTraceIR_StoredValue(const _PyTraceIR *ir, uint32_t k)
{
    if (ir->ins[k].op == _PyTRACE_OP_obj_StoreField) {
        return _PyTraceV_obj_StoreField_of(ir, k).value;
    }
    return _PyTraceV_obj_InitField_of(ir, k).value;
}

/* The object a pointer is a view of: through val.AsObject and
 * obj.AddressAt (ROOTS' object root, for callers without the analysis) */
static _PyTraceRef
object_root(const _PyTraceIR *ir, _PyTraceRef p)
{
    while (p < ir->nins && (ir->ins[p].op == _PyTRACE_OP_val_AsObject ||
                            ir->ins[p].op == _PyTRACE_OP_obj_AddressAt)) {
        p = ir->ins[p].op == _PyTRACE_OP_val_AsObject
            ? _PyTraceV_val_AsObject_of(ir, p).v : _PyTraceV_obj_AddressAt_of(ir, p).obj;
    }
    return p;
}

/* Whether value v is a new object: case 0 of an op whose result is one, or
 * a frame the trace pushed (new_frame), which no earlier value points into */
static int
is_fresh(const _PyTraceIR *ir, _PyTraceRef v)
{
    if (v >= ir->nins) {
        return 0;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ir->ins[v].op];
    return (info->fresh || info->new_frame) && _PyTraceIR_Case(&ir->ins[v]) == 0;
}

/* Whether objects of roots ra and rb, which differ, may be one: a new
 * object is none that the trace held before it was made */
static int
roots_may_alias(const _PyTraceIR *ir, _PyTraceRef ra, _PyTraceRef rb)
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
_PyTraceIR_MayAlias(const _PyTraceIR *ir, const _PyTraceAccess *a, const _PyTraceAccess *b)
{
    if (a->field != b->field) {
        return 0;
    }
    if (a->obj == b->obj) {
        if (a->index == _PyTRACE_NO_REF && b->index == _PyTRACE_NO_REF) {
            return a->at == b->at;
        }
        return 1;
    }
    return roots_may_alias(ir, object_root(ir, a->obj), object_root(ir, b->obj));
}

static int
writes_field(const _PyTraceOpInfo *info, uint16_t field)
{
    return (info->writes[field / 64] >> (field % 64)) & 1;
}

int
_PyTraceIR_MayWrite(const _PyTraceIR *ir, uint32_t k, const _PyTraceAccess *a)
{
    const _PyTraceIns *ins = &ir->ins[k];
    if (is_store(ins->op)) {
        _PyTraceAccess w = _PyTraceIR_Access(ir, k);
        return _PyTraceIR_MayAlias(ir, &w, a);
    }
    if (is_mem_store(ins->op)) {
        _PyTraceRef base = _PyTraceIR_Operands(ir, ins)[0];
        _PyTraceRef root = object_root(ir, base);
        return root >= ir->nins || ir->ins[root].op != _PyTRACE_OP_trace_Slot;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    if (!writes_field(info, a->field)) {
        return 0;
    }
    if (info->writes_through) {
        _PyTraceRef obj = _PyTraceIR_Operands(ir, ins)[info->writes_through - 1];
        return obj == a->obj ||
               roots_may_alias(ir, object_root(ir, obj), object_root(ir, a->obj));
    }
    return 1;
}

int
_PyTraceIR_Writes(const _PyTraceIR *ir, uint32_t k)
{
    const _PyTraceIns *ins = &ir->ins[k];
    if (is_store(ins->op) || is_mem_store(ins->op)) {
        return 1;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    for (int i = 0; i < _PyTRACE_FIELD_WORDS; i++) {
        if (info->writes[i]) {
            return 1;
        }
    }
    return 0;
}

int
_PyTraceIR_Spends(const _PyTraceIR *ir, uint32_t k, int i)
{
    const _PyTraceIns *ins = &ir->ins[k];
    if (is_store(ins->op)) {
        return i == ins->nargs - 1 && _PyTrace_Fields[ins->field].owned;
    }
    if (ins->op == _PyTRACE_OP_mem_Store64) {
        return i == 1 && ins->own == _PyTRACE_OWN_OWNED;
    }
    return i < 8 && (_PyTrace_Ops[ins->op].spends >> i) & 1;
}

/* ---- ROOTS ------------------------------------------------------------- */

void
_PyTraceRoots_Begin(_PyTraceRoots *r, const _PyTraceIR *ir)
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
        _PyTraceZone *zone = r->ir->zone;
        size_t old = (size_t)r->cap * sizeof(_PyTraceRef);
        size_t new = (size_t)cap * sizeof(_PyTraceRef);
        _PyTraceRef *word = _PyTraceZone_Grow(zone, r->word, old, new);
        if (word == NULL) {
            return -1;
        }
        r->word = word;
        _PyTraceRef *object = _PyTraceZone_Grow(zone, r->object, old, new);
        if (object == NULL) {
            return -1;
        }
        r->object = object;
        _PyTraceRef *source = _PyTraceZone_Grow(zone, r->source, old, new);
        if (source == NULL) {
            return -1;
        }
        r->source = source;
        r->cap = cap;
    }
    const _PyTraceIR *ir = r->ir;
    r->word[k] = r->object[k] = r->source[k] = (_PyTraceRef)k;
    switch (ir->ins[k].op) {
        case _PyTRACE_OP_own_Dup: {
            _PyTraceRef v = _PyTraceV_own_Dup_of(ir, k).value;
            r->word[k] = v < k ? r->word[v] : (_PyTraceRef)k;
            /* The same word views the same object */
            r->object[k] = v < k ? r->object[v] : (_PyTraceRef)k;
            break;
        }
        case _PyTRACE_OP_obj_StoreField: {
            /* The old owner whose word is a known load (trace_mem.c) */
            _PyTraceRef v = ir->ins[k].keeper;
            if (v < k && ir->ins[k].rep == _PyTRACE_REP_WORD &&
                ir->ins[k].own == _PyTRACE_OWN_OWNED) {
                r->word[k] = r->word[v];
                r->object[k] = r->object[v];
            }
            break;
        }
        case _PyTRACE_OP_val_AsObject: {
            _PyTraceRef v = _PyTraceV_val_AsObject_of(ir, k).v;
            r->object[k] = v < k ? r->object[v] : (_PyTraceRef)k;
            break;
        }
        case _PyTRACE_OP_obj_AddressAt: {
            _PyTraceRef v = _PyTraceV_obj_AddressAt_of(ir, k).obj;
            r->object[k] = v < k ? r->object[v] : (_PyTraceRef)k;
            break;
        }
        case _PyTRACE_OP_val_FromObject: {
            _PyTraceRef v = _PyTraceV_val_FromObject_of(ir, k).o;
            r->source[k] = v < k ? r->source[v] : (_PyTraceRef)k;
            break;
        }
    }
    r->n = k + 1;
    return 0;
}

int
_PyTraceRoots_Build(_PyTraceRoots *r, const _PyTraceIR *ir)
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
_PyTraceDefUse_Build(_PyTraceDefUse *du, const _PyTraceIR *ir)
{
    uint32_t n = ir->nins;
    du->ir = ir;
    du->n = n;
    du->uses = NULL;
    du->start = _PyTraceZone_Alloc(ir->zone, (n + 2) * sizeof(uint32_t));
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
    du->uses = _PyTraceZone_Alloc(ir->zone, (du->start[n] + 1) * sizeof(_PyTraceUseOf));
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
    _PyTraceRef obj;
    int64_t at;
    _PyTraceWriteList list;
};

static uint32_t
hash_key(uint16_t field, uint8_t kind, _PyTraceRef obj, int64_t at)
{
    uint64_t h = ((uint64_t)field << 24 | (uint64_t)kind << 16 | obj) * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)at * 0xC2B2AE3D27D4EB4FULL;
    return (uint32_t)(h ^ (h >> 31));
}

static _PyTraceWriteKey *
key_slot(_PyTraceWriteKey *keys, uint32_t cap, uint16_t field, uint8_t kind,
         _PyTraceRef obj, int64_t at)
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
key_find(const _PyTraceWrites *w, uint16_t field, uint8_t kind, _PyTraceRef obj, int64_t at)
{
    if (w->keys_cap == 0) {
        return NULL;
    }
    _PyTraceWriteKey *e = key_slot(w->keys, w->keys_cap, field, kind, obj, at);
    return e->kind == KEY_EMPTY ? NULL : &e->list;
}

static int
list_append(_PyTraceZone *zone, _PyTraceWriteList *l, uint32_t k)
{
    if (_PyTraceZone_Reserve(zone, (void **)&l->pos, &l->cap, l->n, 1, sizeof(uint32_t)) < 0) {
        return -1;
    }
    l->pos[l->n++] = k;
    return 0;
}

static int
key_append(_PyTraceWrites *w, uint16_t field, uint8_t kind, _PyTraceRef obj, int64_t at,
           uint32_t k)
{
    if (2 * (w->nkeys + 1) > w->keys_cap) {
        uint32_t cap = w->keys_cap ? 2 * w->keys_cap : 64;
        _PyTraceWriteKey *keys = _PyTraceZone_Alloc(w->ir->zone, cap * sizeof(_PyTraceWriteKey));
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
_PyTraceWrites_Begin(_PyTraceWrites *w, const _PyTraceIR *ir, const _PyTraceRoots *roots,
                     int skip_home_keepers)
{
    memset(w, 0, sizeof(*w));
    w->ir = ir;
    w->roots = roots;
    w->skip_home_keepers = skip_home_keepers;
}

/* Field f is written at k, by the object obj (NO_REF: wholesale) */
static int
field_append(_PyTraceWrites *w, uint16_t f, uint32_t k, _PyTraceRef obj)
{
    _PyTraceFieldWrites *fw = &w->field[f];
    uint32_t i = fw->all.n;
    _PyTraceZone *zone = w->ir->zone;
    if (_PyTraceZone_Reserve(zone, (void **)&fw->obj, &fw->obj_cap, i, 1,
                             sizeof(_PyTraceRef)) < 0 ||
        list_append(zone, &fw->all, k) < 0) {
        return -1;
    }
    fw->obj[i] = obj;
    if (fw->nruns == 0 || fw->obj[fw->runs[fw->nruns - 1]] != obj) {
        if (_PyTraceZone_Reserve(zone, (void **)&fw->runs, &fw->runs_cap, fw->nruns, 1,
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
keeps_homes(const _PyTraceIns *ins)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    return ins->op == _PyTRACE_OP_trace_Flush ||
           (info->lowering == _PyTRACE_LOWER_CALL &&
            ((info->effects & (_PyTRACE_EFFECT_runs_python | _PyTRACE_EFFECT_polls)) ||
             info->frame_args));
}

int
_PyTraceWrites_Add(_PyTraceWrites *w, uint32_t k)
{
    const _PyTraceIns *ins = &w->ir->ins[k];
    if (is_store(ins->op)) {
        _PyTraceAccess a = _PyTraceIR_Access(w->ir, k);
        if (field_append(w, a.field, k, a.obj) < 0 ||
            key_append(w, a.field, KEY_ANY, a.obj, 0, k) < 0) {
            return -1;
        }
        if (a.index != _PyTRACE_NO_REF) {
            return key_append(w, a.field, KEY_VAR, a.obj, 0, k);
        }
        return key_append(w, a.field, KEY_IMM, a.obj, a.at, k);
    }
    if (is_mem_store(ins->op)) {
        _PyTraceRef base = _PyTraceIR_Operands(w->ir, ins)[0];
        _PyTraceRef root = object_root(w->ir, base);
        if (root < w->ir->nins && w->ir->ins[root].op == _PyTRACE_OP_trace_Slot) {
            return 0;
        }
        for (uint16_t f = 0; f < _PyTRACE_FIELD_COUNT; f++) {
            if (field_append(w, f, k, _PyTRACE_NO_REF) < 0) {
                return -1;
            }
        }
        return 0;
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    /* A row whose writes are of one operand's object writes any index of
     * its fields there; any other row's reach every object */
    _PyTraceRef obj = info->writes_through
                      ? _PyTraceIR_Operands(w->ir, ins)[info->writes_through - 1]
                      : _PyTRACE_NO_REF;
    for (int i = 0; i < _PyTRACE_FIELD_WORDS; i++) {
        for (uint64_t bits = info->writes[i]; bits != 0; bits &= bits - 1) {
            int f = i * 64 + __builtin_ctzll(bits);
            if (f >= _PyTRACE_FIELD_COUNT ||
                (w->skip_home_keepers && f == _PyTRACE_FIELD_Frame_slots && keeps_homes(ins))) {
                continue;
            }
            if (field_append(w, (uint16_t)f, k, obj) < 0 ||
                (obj != _PyTRACE_NO_REF &&
                 (key_append(w, (uint16_t)f, KEY_ANY, obj, 0, k) < 0 ||
                  key_append(w, (uint16_t)f, KEY_VAR, obj, 0, k) < 0))) {
                return -1;
            }
        }
    }
    return 0;
}

int
_PyTraceWrites_Build(_PyTraceWrites *w, const _PyTraceIR *ir, const _PyTraceRoots *roots,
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
    if (a->index != _PyTRACE_NO_REF) {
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
    _PyTraceRef ra = _PyTraceRoots_Object(w->roots, a->obj);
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
        _PyTraceRef obj = fw->obj[s];
        if (obj == a->obj) {
            continue;
        }
        if (obj != _PyTRACE_NO_REF &&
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

#endif  /* _PY_JIT_SUPPORTED */
