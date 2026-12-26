/*
 * Monotonic value-fact propagation, fact queries, and fact-consistency
 * verification implementing ir/api/jit_facts.h.
 *
 * Walks shared SSA instructions via _PyJitFacts_Add() or
 * _PyJitFacts_Build(), resolving own.Dup chains to value roots and
 * recording tag-class, exact-type, Type.version, non-NaN, inline-int,
 * immortal/NULL, and Bool-truth facts in zone-grown arrays.
 *
 * _PyJitFacts_Verify() fails closed with a diagnostic message whenever an
 * op's required facts, loop-phi back-value or not_nan preconditions, or
 * uncounted-ownership claims (including snapshot homes and releases) are
 * unproven. Heap-version CSE lives in trace/passes/.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_ir.h"              // IR_B(), _PyIRWord
#include "pycore_object.h"          // _Py_IsImmortal()
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#define PYJIT_ALLOW_FACTS_IMPL 1
#include "facts_impl.h"             // _PyJitFacts, _PyJitFactRoot, _PyTrace_Work
#include "pycore_value.h"

/* Tracing is compiled out where the JIT is not supported (the free-threaded
 * build) */
#ifdef _PY_JIT_SUPPORTED

#include <math.h>
#include <stdarg.h>
#include <string.h>

#define NEVER UINT32_MAX

/* The tag classes of a word, which exclude each other (pycore_value.h) */
#define CLASSES (_PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT) |      \
                 _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT) |    \
                 _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX) |    \
                 _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT))

/* The versioned facts (_PyJitFactInfo.versioned) */
static _PyJitFactSet
versioned_facts(void)
{
    _PyJitFactSet out = 0;
    for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
        if (_PyJit_Facts[b].versioned) {
            out |= _PyJIT_FACT_BIT(b);
        }
    }
    return out;
}

static int
grow_in_zone(_PyJitFacts *f, _PyJitZone *zone, uint32_t n)
{
    if (n <= f->cap) {
        return 0;
    }
    uint32_t cap = f->cap ? f->cap : 64;
    while (cap < n) {
        cap *= 2;
    }
    _PyJitRef *root = _PyJitZone_Grow(zone, f->root, (size_t)f->cap * sizeof(_PyJitRef),
                                          (size_t)cap * sizeof(_PyJitRef));
    if (root == NULL) {
        return -1;
    }
    f->root = root;
    _PyJitFactRoot *of = _PyJitZone_Grow(zone, f->of, (size_t)f->cap * sizeof(_PyJitFactRoot),
                                              (size_t)cap * sizeof(_PyJitFactRoot));
    if (of == NULL) {
        return -1;
    }
    f->of = of;
    f->cap = cap;
    return 0;
}

static int
grow(_PyJitFacts *f, uint32_t n)
{
    return grow_in_zone(f, f->ir->zone, n);
}

_PyJitFacts *
_PyJitFacts_New(const _PyJitIR *ir)
{
    if (ir == NULL || ir->zone == NULL) {
        return NULL;
    }
    _PyJitFacts *f = _PyJitZone_Alloc(ir->zone, sizeof(_PyJitFacts));
    if (f == NULL) {
        return NULL;
    }
    if (_PyJitFacts_Init(f, ir) < 0) {
        return NULL;
    }
    return f;
}

_PyJitFacts *
_PyJitFacts_BuildNew(const _PyJitIR *ir)
{
    if (ir == NULL || ir->zone == NULL) {
        return NULL;
    }
    _PyJitFacts *f = _PyJitZone_Alloc(ir->zone, sizeof(_PyJitFacts));
    if (f == NULL) {
        return NULL;
    }
    if (_PyJitFacts_Build(f, ir) < 0) {
        return NULL;
    }
    return f;
}

_PyJitFactsScratch *
_PyJitFactsScratch_New(_PyJitZone *zone)
{
    if (zone == NULL) {
        return NULL;
    }
    _PyJitFactsScratch *s = _PyJitZone_Alloc(zone, sizeof(_PyJitFactsScratch));
    if (s == NULL) {
        return NULL;
    }
    s->zone = zone;
    s->facts.loop = NEVER;
    return s;
}

_PyJitFacts *
_PyJitFactsScratch_Build(_PyJitFactsScratch *scratch, const _PyJitIR *ir)
{
    if (ir == NULL || ir->zone == NULL) {
        return NULL;
    }
    if (scratch == NULL || scratch->in_use) {
        return _PyJitFacts_BuildNew(ir);
    }
    scratch->in_use = 1;
    _PyJitFacts *f = &scratch->facts;
    f->ir = ir;
    f->n = 0;
    f->loop = NEVER;
    f->or_guard_n = 0;
    if (grow_in_zone(f, scratch->zone, ir->nins + 1) < 0) {
        f->ir = NULL;
        scratch->in_use = 0;
        return NULL;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTrace_Work.steps++;
        if (_PyJitFacts_Add(f, k) < 0) {
            f->ir = NULL;
            f->n = 0;
            scratch->in_use = 0;
            return NULL;
        }
    }
    return f;
}

void
_PyJitFactsScratch_Release(_PyJitFactsScratch *scratch, _PyJitFacts *f)
{
    if (scratch == NULL || f == NULL) {
        return;
    }
    if (f == &scratch->facts) {
        assert(scratch->in_use);
        f->ir = NULL;
        f->n = 0;
        scratch->in_use = 0;
    }
}

int
_PyJitFacts_Init(_PyJitFacts *f, const _PyJitIR *ir)
{
    *f = (_PyJitFacts){.ir = ir, .loop = NEVER};
    return grow(f, ir->nins + 1);
}

int
_PyJitFacts_Build(_PyJitFacts *f, const _PyJitIR *ir)
{
    if (_PyJitFacts_Init(f, ir) < 0) {
        return -1;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTrace_Work.steps++;
        if (_PyJitFacts_Add(f, k) < 0) {
            return -1;
        }
    }
    return 0;
}

int
_PyJitFacts_IsReady(const _PyJitFacts *f)
{
    return f != NULL && f->ir != NULL;
}

/* What obj.IsExact(v, type) implies (_PyJit_ExactTypes) */
static _PyJitFactSet
exact_implies(const void *type)
{
    for (int i = 0; i < _PyJIT_EXACT_TYPES; i++) {
        if (_PyJit_ExactTypes[i].type == type) {
            return _PyJit_ExactTypes[i].implies;
        }
    }
    return _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT) | _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT) |
           _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT);
}

/* Fact (of type, for EXACT) holds of v from instruction k on, with what it
 * implies */
static void
establish(_PyJitFacts *f, _PyJitRef v, int fact, const void *type, uint32_t k)
{
    _PyJitFactRoot *r = &f->of[f->root[v]];
    /* A versioned fact is of the type at a version, which a write may
     * change: the lattice, which never kills, does not hold it, so each
     * test of it runs (what it implies, an object, still holds) */
    _PyJitFactSet add = _PyJit_Facts[fact].implies & ~versioned_facts();
    if (fact != _PyJIT_FACT_EXACT) {
        type = _PyJit_Facts[fact].type;
    }
    if (type != NULL) {
        add |= exact_implies(type);
        if (r->type == NULL) {
            r->type = type;
        }
    }
    else {
        /* An exact fact names its type */
        add &= ~_PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
    }
    _PyJitFactSet fresh = add & ~r->facts;
    for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
        if (fresh & _PyJIT_FACT_BIT(b)) {
            r->at[b] = k;
        }
    }
    r->facts |= add;
}

void
_PyJitFacts_SeedFact(_PyJitFacts *f, _PyJitRef v, int fact)
{
    if (f == NULL || v >= f->n || fact < 0 || fact >= _PyJIT_FACT_COUNT) {
        return;
    }
    establish(f, v, fact, NULL, 0);
}

static void
establish_truth(_PyJitFacts *f, _PyJitRef v, int truth, uint32_t k)
{
    _PyJitFactRoot *r = &f->of[f->root[v]];
    if (r->truth == 0) {
        r->truth = truth ? 2 : 1;
        r->truth_at = k;
    }
}

/* Establish a constant word's facts on target value v at position k */
static void
word_facts_on(_PyJitFacts *f, _PyJitRef v, uint64_t bits, uint32_t k)
{
    PyValue w = {(uintptr_t)bits};
    if (PyValue_IsNull(w)) {
        establish(f, v, _PyJIT_FACT_IMMORTAL, NULL, k);
    }
    else if (PyValue_IsInlineInt(w)) {
        establish(f, v, _PyJIT_FACT_INLINE_INT, NULL, k);
    }
    else if (PyValue_IsInlineFloat(w)) {
        establish(f, v, _PyJIT_FACT_INLINE_FLOAT, NULL, k);
    }
    else if (PyValue_IsTaggedIndex(w)) {
        establish(f, v, _PyJIT_FACT_TAGGED_INDEX, NULL, k);
    }
    else if (PyValue_IsPointerSpace(w)) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        if (o != NULL) {
            PyTypeObject *tp = Py_TYPE(o);
            if (_PyJitType_HasImmutableClass(tp)) {
                establish(f, v, _PyJIT_FACT_EXACT, tp, k);
            }
            else {
                establish(f, v, _PyJIT_FACT_OBJECT, NULL, k);
            }
            if (_Py_IsImmortal(o)) {
                establish(f, v, _PyJIT_FACT_IMMORTAL, NULL, k);
            }
            else if (_PyValue_OwnsCountNotNull(w)) {
                establish(f, v, _PyJIT_FACT_COUNTED, NULL, k);
            }
        }
    }
}

/* A constant word's facts, from its bits: the compiler makes a word
 * constant only of NULL and of what a pure row gives on constants, an
 * inline number or an immortal object */
static void
word_facts(_PyJitFacts *f, uint32_t k, uint64_t bits)
{
    word_facts_on(f, (_PyJitRef)k, bits, k);
}

/* Collect leaves of a Bool arith.Or tree into out[0..cap-1]; returns count or -1
 * if more than cap leaves exist. */
static int
collect_bool_or_leaves(const _PyJitIR *ir, _PyJitRef r, _PyJitRef *out, int n, int cap)
{
    if (r < ir->nins && ir->ins[r].op == _PyJIT_OP_arith_Or &&
        ir->ins[r].rep == _PyJIT_REP_BOOL && ir->ins[r].nargs == 2)
    {
        const _PyJitRef *a = _PyJitIR_Operands(ir, &ir->ins[r]);
        n = collect_bool_or_leaves(ir, a[0], out, n, cap);
        if (n < 0) {
            return -1;
        }
        return collect_bool_or_leaves(ir, a[1], out, n, cap);
    }
    if (n >= cap) {
        return -1;
    }
    out[n++] = r;
    return n;
}

/* Extract cond from a masked nonzero constant term:
 *   arith.And(arith.Sub(Const 0, cond), Const nonzero) (in either And order). */
static int
match_poly_mask_term(const _PyJitIR *ir, _PyJitRef r, _PyJitRef *out_cond)
{
    if (r >= ir->nins || ir->ins[r].op != _PyJIT_OP_arith_And ||
        ir->ins[r].nargs != 2)
    {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, &ir->ins[r]);
    for (int side = 0; side < 2; side++) {
        _PyJitRef mref = a[side];
        _PyJitRef cref = a[1 - side];
        if (cref >= ir->nins || ir->ins[cref].op != _PyJIT_OP_core_Const ||
            _PyJitV_core_Const_of(ir, cref).value == 0)
        {
            continue;
        }
        if (mref < ir->nins && ir->ins[mref].op == _PyJIT_OP_arith_Sub &&
            ir->ins[mref].nargs == 2)
        {
            const _PyJitRef *sa = _PyJitIR_Operands(ir, &ir->ins[mref]);
            if (sa[0] < ir->nins && ir->ins[sa[0]].op == _PyJIT_OP_core_Const &&
                _PyJitV_core_Const_of(ir, sa[0]).value == 0)
            {
                *out_cond = sa[1];
                return 1;
            }
        }
    }
    return 0;
}

/* Collect conds from a WORD arith.Or tree of masked nonzero constant terms. */
static int
collect_poly_select_conds(const _PyJitIR *ir, _PyJitRef r, _PyJitRef *out, int n, int cap)
{
    if (r < ir->nins && ir->ins[r].op == _PyJIT_OP_arith_Or &&
        ir->ins[r].rep == _PyJIT_REP_WORD && ir->ins[r].nargs == 2)
    {
        const _PyJitRef *a = _PyJitIR_Operands(ir, &ir->ins[r]);
        n = collect_poly_select_conds(ir, a[0], out, n, cap);
        if (n < 0) {
            return -1;
        }
        return collect_poly_select_conds(ir, a[1], out, n, cap);
    }
    if (n >= cap) {
        return -1;
    }
    _PyJitRef cond = _PyJIT_NO_REF;
    if (!match_poly_mask_term(ir, r, &cond)) {
        return -1;
    }
    out[n++] = cond;
    return n;
}

/* A guard that cond is true: its truth, its row's test facts, and the
 * facts of the compares that lib/facts.rop defines them by */
static void
guarded(_PyJitFacts *f, _PyJitRef cond, uint32_t k)
{
    const _PyJitIR *ir = f->ir;
    establish_truth(f, cond, 1, k);
    const _PyJitIns *c = &ir->ins[cond];
    if (c->op == _PyJIT_OP_arith_Or && c->rep == _PyJIT_REP_BOOL) {
        int n = collect_bool_or_leaves(ir, cond, f->or_guard, 0, 8);
        f->or_guard_n = n > 0 ? (uint8_t)n : 0;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[c->op];
    /* A test fact names its operand by position, whatever the row */
    const _PyJitRef *args = _PyJitIR_Operands(ir, c);
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg < c->nargs) {
            establish(f, args[info->tests[i].arg], info->tests[i].fact, info->tests[i].type, k);
        }
    }
    /* val.Present(obj.UnicodeAsciiChar(...)): non-NULL result is always an
     * exact immortal compact-ASCII PyUnicode singleton */
    if (c->op == _PyJIT_OP_val_Present) {
        _PyJitRef v = _PyJitV_val_Present_in(ir, c).m;
        if (ir->ins[f->root[v]].op == _PyJIT_OP_obj_UnicodeAsciiChar) {
            establish(f, v, _PyJIT_FACT_COMPACT_ASCII, NULL, k);
        }
        return;
    }
    /* arith.SameBool(const 1, x) or (x, const 1) guarded true proves x true */
    if (c->op == _PyJIT_OP_arith_SameBool) {
        _PyJitV_arith_SameBool sb = _PyJitV_arith_SameBool_in(ir, c);
        if (ir->ins[sb.a].op == _PyJIT_OP_core_Const &&
            _PyJitV_core_Const_of(ir, sb.a).value != 0) {
            guarded(f, sb.b, k);
        }
        else if (ir->ins[sb.b].op == _PyJIT_OP_core_Const &&
                 _PyJitV_core_Const_of(ir, sb.b).value != 0) {
            guarded(f, sb.a, k);
        }
        return;
    }
    /* arith.Ne(word, 0) / arith.Ne(0, word) proves word is non-NULL (PRESENT). */
    if (c->op == _PyJIT_OP_arith_Ne) {
        _PyJitV_arith_Ne ne = _PyJitV_arith_Ne_in(ir, c);
        const _PyJitIns *na = &ir->ins[ne.a], *nb = &ir->ins[ne.b];
        if (na->rep == _PyJIT_REP_WORD && nb->op == _PyJIT_OP_core_Const &&
            _PyJitV_core_Const_in(ir, nb).value == 0) {
            establish(f, ne.a, _PyJIT_FACT_PRESENT, NULL, k);
        }
        else if (nb->rep == _PyJIT_REP_WORD && na->op == _PyJIT_OP_core_Const &&
                 _PyJitV_core_Const_in(ir, na).value == 0) {
            establish(f, ne.b, _PyJIT_FACT_PRESENT, NULL, k);
        }
        return;
    }
    if (c->op != _PyJIT_OP_arith_Eq) {
        return;
    }
    _PyJitV_arith_Eq eq = _PyJitV_arith_Eq_in(ir, c);
    const _PyJitIns *a = &ir->ins[eq.a], *b = &ir->ins[eq.b];
    /* arith.Eq(b, 0) of a Bool: b is false; if b is SameBool(0, x), x is true */
    if (b->op == _PyJIT_OP_core_Const && _PyJitV_core_Const_in(ir, b).value == 0 &&
        a->rep == _PyJIT_REP_BOOL) {
        establish_truth(f, eq.a, 0, k);
        if (a->op == _PyJIT_OP_arith_SameBool) {
            _PyJitV_arith_SameBool sb = _PyJitV_arith_SameBool_in(ir, a);
            if (ir->ins[sb.a].op == _PyJIT_OP_core_Const &&
                _PyJitV_core_Const_of(ir, sb.a).value == 0) {
                guarded(f, sb.b, k);
            }
            else if (ir->ins[sb.b].op == _PyJIT_OP_core_Const &&
                     _PyJitV_core_Const_of(ir, sb.b).value == 0) {
                guarded(f, sb.a, k);
            }
        }
        return;
    }
    /* arith.Eq(word, const_word): the word has the constant's facts */
    if (a->rep == _PyJIT_REP_WORD && b->op == _PyJIT_OP_core_Const &&
        b->rep == _PyJIT_REP_WORD) {
        word_facts_on(f, eq.a, (uint64_t)_PyJitV_core_Const_in(ir, b).value, k);
        return;
    }
    if (b->rep == _PyJIT_REP_WORD && a->op == _PyJIT_OP_core_Const &&
        a->rep == _PyJIT_REP_WORD) {
        word_facts_on(f, eq.b, (uint64_t)_PyJitV_core_Const_in(ir, a).value, k);
        return;
    }
    /* obj.IsExact(v, T) for a type T whose instances forbid __class__
     * assignment (excluding heap types and PyModule_Type subtypes): v's
     * Object.type remains T permanently. */
    if (a->op == _PyJIT_OP_obj_LoadField && a->field == _PyJIT_FIELD_Object_type &&
        a->nargs == 1 && b->op == _PyJIT_OP_core_Const &&
        _PyJitV_core_Const_in(ir, b).value != 0) {
        PyTypeObject *type = (PyTypeObject *)(uintptr_t)_PyJitV_core_Const_in(ir, b).value;
        if (_PyJitType_HasImmutableClass(type)) {
            _PyJitRef obj_ref = _PyJitV_obj_LoadField_of(ir, eq.a).obj;
            establish(f, obj_ref, _PyJIT_FACT_EXACT, type, k);
            const _PyJitIns *view = &ir->ins[obj_ref];
            if (view->op == _PyJIT_OP_val_AsObject) {
                establish(f, _PyJitV_val_AsObject_in(ir, view).v, _PyJIT_FACT_EXACT, type, k);
            }
        }
    }
    /* arith.Eq(obj.LoadField(tp, Type.version), imm32_tv): tp's unique
     * PyTypeObject identity is pinned to tv, so immutable init fields like
     * Type.basicsize can be folded to compile-time immediates. */
    if (a->op == _PyJIT_OP_obj_LoadField && a->field == _PyJIT_FIELD_Type_version &&
        a->nargs == 1 && b->op == _PyJIT_OP_core_Const)
    {
        int64_t tv = _PyJitV_core_Const_in(ir, b).value;
        if (tv > 0 && tv <= UINT32_MAX) {
            _PyJitRef tp_ref = _PyJitV_obj_LoadField_of(ir, eq.a).obj;
            _PyJitFactRoot *tr = &f->of[f->root[tp_ref]];
            if (tr->type_version == 0) {
                tr->type_version = (uint32_t)tv;
                tr->type_version_at = k;
            }
        }
    }
    else if (b->op == _PyJIT_OP_obj_LoadField && b->field == _PyJIT_FIELD_Type_version &&
             b->nargs == 1 && a->op == _PyJIT_OP_core_Const)
    {
        int64_t tv = _PyJitV_core_Const_in(ir, a).value;
        if (tv > 0 && tv <= UINT32_MAX) {
            _PyJitRef tp_ref = _PyJitV_obj_LoadField_of(ir, eq.b).obj;
            _PyJitFactRoot *tr = &f->of[f->root[tp_ref]];
            if (tr->type_version == 0) {
                tr->type_version = (uint32_t)tv;
                tr->type_version_at = k;
            }
        }
    }
}

/* Conditional return fact for call.Str1: unconditional extern return facts
 * come from `.rop` ensures(...), while str(x) returns exact str only when x's
 * type is a known builtin whose __str__ cannot return a str subclass. */
static void
establish_conditional_return_facts(_PyJitFacts *f, const _PyJitIns *ins,
                                   const _PyJitRef *args, uint32_t k, int ncase)
{
    if (ins->op == _PyJIT_OP_call_Str1 && ncase == 0 && ins->nargs >= 1) {
        _PyJitRef arg = args[0];
        _PyJitFactSet af = f->of[f->root[arg]].facts;
        const void *atp = f->of[f->root[arg]].type;
        if ((af & (_PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT) |
                   _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT))) ||
            atp == &PyLong_Type || atp == &PyFloat_Type ||
            atp == &PyUnicode_Type || atp == &PyBool_Type) {
            establish(f, (_PyJitRef)k, _PyJIT_FACT_EXACT, &PyUnicode_Type, k);
        }
    }
}

/* Return 1 when a mem.Load64 word reads a PyValue-aligned element from a
 * PyListObject or PyTupleObject element buffer whose entries are always
 * Present.  Other non-maybe pointer fields (e.g. Enumerate.result, Frame.slots,
 * DictKeys.entries) may point to structs or buffers containing NULL words. */
static int
mem_load64_proves_present(const _PyJitFacts *f, const _PyJitIns *ins, uint32_t k)
{
    if (ins->rep != _PyJIT_REP_WORD || ins->nargs < 1) {
        return 0;
    }
    if (ins->imm < 0 || (ins->imm % (int64_t)sizeof(PyValue)) != 0) {
        return 0;
    }
    const _PyJitIR *ir = f->ir;
    _PyJitRef base = _PyJitV_mem_Load64_in(ir, ins).base;
    if (base >= k) {
        return 0;
    }
    const _PyJitIns *bi = &ir->ins[base];
    if (bi->op == _PyJIT_OP_obj_LoadField &&
        bi->field == _PyJIT_FIELD_List_items)
    {
        return 1;
    }
    if (bi->op != _PyJIT_OP_obj_AddressAt) {
        return 0;
    }
    _PyJitV_obj_AddressAt aa = _PyJitV_obj_AddressAt_in(ir, bi);
    if (aa.obj >= k) {
        return 0;
    }
    const _PyJitIns *ao = &ir->ins[aa.obj];
    if (ao->op == _PyJIT_OP_obj_LoadField &&
        ao->field == _PyJIT_FIELD_List_items)
    {
        return 1;
    }
    return f->of[f->root[aa.obj]].type == (const void *)&PyTuple_Type &&
           aa.offset < k &&
           ir->ins[aa.offset].op == _PyJIT_OP_core_Const &&
           _PyJitV_core_Const_of(ir, aa.offset).value ==
               _PyJit_Fields[_PyJIT_FIELD_Tuple_items].offset;
}

/* Return 1 when a word arith.Or is provably non-NULL: either a non-null
 * normalization (arith.Or(x, arith.Eq(val.Present(x), 0)) or masked
 * arith.Or(x, arith.And(arith.Sub(0, arith.Eq(val.Present(x), 0)), Const nz))),
 * or a branchless poly-select whose mask conditions cover the active Bool Or guard. */
static int
arith_or_proves_present(const _PyJitFacts *f, const _PyJitIns *ins, uint32_t k)
{
    if (ins->rep != _PyJIT_REP_WORD || ins->nargs != 2) {
        return 0;
    }
    const _PyJitIR *ir = f->ir;
    const _PyJitRef *oa = _PyJitIR_Operands(ir, ins);
    for (int side = 0; side < 2; side++) {
        _PyJitRef wref = oa[side];
        _PyJitRef mref = oa[1 - side];
        _PyJitRef eq_ref = mref;
        _PyJitRef masked_cond = _PyJIT_NO_REF;
        if (mref < k && match_poly_mask_term(ir, mref, &masked_cond)) {
            eq_ref = masked_cond;
        }
        if (eq_ref >= k || ir->ins[eq_ref].op != _PyJIT_OP_arith_Eq ||
            ir->ins[eq_ref].nargs != 2)
        {
            continue;
        }
        const _PyJitRef *ea = _PyJitIR_Operands(ir, &ir->ins[eq_ref]);
        _PyJitRef pref = _PyJIT_NO_REF;
        if (ea[0] < k && ir->ins[ea[0]].op == _PyJIT_OP_val_Present &&
            ea[1] < k && ir->ins[ea[1]].op == _PyJIT_OP_core_Const &&
            _PyJitV_core_Const_of(ir, ea[1]).value == 0)
        {
            pref = ea[0];
        }
        else if (ea[1] < k && ir->ins[ea[1]].op == _PyJIT_OP_val_Present &&
                 ea[0] < k && ir->ins[ea[0]].op == _PyJIT_OP_core_Const &&
                 _PyJitV_core_Const_of(ir, ea[0]).value == 0)
        {
            pref = ea[1];
        }
        if (pref != _PyJIT_NO_REF &&
            f->root[_PyJitV_val_Present_of(ir, pref).m] == f->root[wref])
        {
            return 1;
        }
    }
    if (f->or_guard_n == 0) {
        return 0;
    }
    _PyJitRef conds[8];
    int nc = collect_poly_select_conds(ir, (_PyJitRef)k, conds, 0, 8);
    if (nc < (int)f->or_guard_n) {
        return 0;
    }
    for (uint8_t j = 0; j < f->or_guard_n; j++) {
        int found = 0;
        for (int i = 0; i < nc; i++) {
            if (conds[i] == f->or_guard[j]) {
                found = 1;
                break;
            }
        }
        if (!found) {
            return 0;
        }
    }
    return 1;
}

int
_PyJitFacts_Add(_PyJitFacts *f, uint32_t k)
{
    const _PyJitIR *ir = f->ir;
    assert(k == f->n && k < ir->nins);
    if (grow(f, k + 1) < 0) {
        return -1;
    }
    f->n = k + 1;
    const _PyJitIns *ins = &ir->ins[k];
    _PyJitFactRoot *r = &f->of[k];
    *r = (_PyJitFactRoot){.truth_at = NEVER, .type_version_at = NEVER};
    for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
        r->at[b] = NEVER;
    }
    f->root[k] = (_PyJitRef)k;
    switch (ins->op) {
        case _PyJIT_OP_own_Dup:
            f->root[k] = f->root[_PyJitV_own_Dup_of(ir, k).value];
            return 0;
        case _PyJIT_OP_obj_StoreField:
        case _PyJIT_OP_frame_WriteSlot:
            /* The old owner of a store whose field held a known load is
             * that load's word (_PyJitIR_Verify() checks the claim) */
            if (ins->keeper < k && ins->rep == _PyJIT_REP_WORD &&
                ins->own == _PyJIT_OWN_OWNED) {
                f->root[k] = f->root[ins->keeper];
            }
            break;
        case _PyJIT_OP_core_Const: {
            int64_t value = _PyJitV_core_Const_of(ir, k).value;
            if (ins->rep == _PyJIT_REP_WORD) {
                word_facts(f, k, (uint64_t)value);
            }
            else if (ins->rep == _PyJIT_REP_BOOL) {
                establish_truth(f, (_PyJitRef)k, value != 0, k);
            }
            else if (ins->rep == _PyJIT_REP_I64 && !_PyValue_IntFitsInline(value)) {
                establish(f, (_PyJitRef)k, _PyJIT_FACT_INT_OUTSIDE, NULL, k);
            }
            else if (ins->rep == _PyJIT_REP_F64) {
                double d;
                memcpy(&d, &value, sizeof(d));
                if (!isnan(d)) {
                    establish(f, (_PyJitRef)k, _PyJIT_FACT_NOT_NAN, NULL, k);
                }
            }
            return 0;
        }
        case _PyJIT_OP_trace_Loop:
            f->loop = k;
            return 0;
        case _PyJIT_OP_core_Phi: {
            /* Its entry value's tag class, which all of its facts hold by
             * trace.Loop, and which the back value must have (the compiler
             * guards it): a class and what it implies, an inline number;
             * and not NaN where a double phi claims it (its `not_nan`, which
             * the compiler sets on the double phis it selects: the entry's
             * unbox and FloatWord's guard on the back value prove it) */
            _PyJitV_core_Phi phi = _PyJitV_core_Phi_of(ir, k);
            _PyJitFactSet entry = f->of[f->root[phi.entry]].facts &
                                    (CLASSES | _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_NUMBER));
            if (phi.not_nan) {
                entry |= _PyJIT_FACT_BIT(_PyJIT_FACT_NOT_NAN);
            }
            if (ins->own == _PyJIT_OWN_UNCOUNTED &&
                (f->of[f->root[phi.entry]].facts & _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL))) {
                entry |= _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
            }
            for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
                if (entry & _PyJIT_FACT_BIT(b)) {
                    establish(f, (_PyJitRef)k, b, NULL, k);
                }
            }
            return 0;
        }
        case _PyJIT_OP_core_Guard:
            guarded(f, _PyJitV_core_Guard_of(ir, k).cond, k);
            return 0;
        case _PyJIT_OP_val_FromObject: {
            /* The word of a new object (an allocator's case 0) has no tag:
             * no new object is immortal.  A pointer with a proven exact type
             * other than int/float keeps that exact type when wrapped as a
             * word; an unknown PyObject* may unbox to an inline int/float. */
            _PyJitRef obj = _PyJitV_val_FromObject_of(ir, k).o;
            establish(f, (_PyJitRef)k, _PyJIT_FACT_PRESENT, NULL, k);
            const _PyJitIns *o = &ir->ins[obj];
            if (_PyJit_Ops[o->op].fresh && _PyJitIR_Case(o) == 0) {
                establish(f, (_PyJitRef)k, _PyJIT_FACT_COUNTED, NULL, k);
            }
            const _PyJitFactRoot *oroot = &f->of[f->root[obj]];
            if (oroot->type != NULL) {
                if (oroot->type != (const void *)&PyLong_Type &&
                    oroot->type != (const void *)&PyFloat_Type) {
                    establish(f, (_PyJitRef)k, _PyJIT_FACT_EXACT, oroot->type, k);
                }
            }
            break;
        }
        case _PyJIT_OP_obj_LoadField:
            if (ins->rep == _PyJIT_REP_WORD && ins->field < _PyJIT_FIELD_COUNT &&
                !_PyJit_Fields[ins->field].is_maybe)
            {
                establish(f, (_PyJitRef)k, _PyJIT_FACT_PRESENT, NULL, k);
            }
            break;
        case _PyJIT_OP_mem_Load64:
            if (mem_load64_proves_present(f, ins, k)) {
                establish(f, (_PyJitRef)k, _PyJIT_FACT_PRESENT, NULL, k);
            }
            break;
        case _PyJIT_OP_frame_LoadSlot:
            /* A frame-slot reload immediately after call.PushInit reads the
             * newly allocated instance placed in the callable home (IR_B(*head)).
             * call.ResidualInit (JIT_HOMES_TRANSFER_INIT) empties the callable
             * home instead of leaving the instance there, so only
             * JIT_HOMES_PUSH_INIT on its entered case proves PRESENT. */
            if (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_OWNED &&
                k > 0 &&
                _PyJitOp_CallHomesProtocol(ir->ins[k - 1].op) == JIT_HOMES_PUSH_INIT &&
                _PyJitIR_Case(&ir->ins[k - 1]) == 0)
            {
                _PyJitV_frame_LoadSlot ls = _PyJitV_frame_LoadSlot_in(ir, ins);
                _PyJitV_call_PushInit pi = _PyJitV_call_PushInit_in(ir, &ir->ins[k - 1]);
                if (ls.frame == pi.f &&
                    pi.a < k - 1 &&
                    ir->ins[pi.a].op == _PyJIT_OP_core_Const)
                {
                    const _PyIRWord *head = (const _PyIRWord *)(uintptr_t)
                        _PyJitV_core_Const_of(ir, pi.a).value;
                    if (head != NULL && ls.slot == (int64_t)IR_B(*head)) {
                        establish(f, (_PyJitRef)k, _PyJIT_FACT_PRESENT, NULL, k);
                    }
                }
            }
            break;
        case _PyJIT_OP_arith_And:
            if (ins->rep == _PyJIT_REP_WORD && ins->nargs == 2) {
                _PyJitRef cond = _PyJIT_NO_REF;
                if (match_poly_mask_term(ir, (_PyJitRef)k, &cond) &&
                    cond < k && _PyJitFacts_Truth(f, cond, k) == 1)
                {
                    establish(f, (_PyJitRef)k, _PyJIT_FACT_PRESENT, NULL, k);
                }
            }
            break;
        case _PyJIT_OP_arith_Or:
            if (arith_or_proves_present(f, ins, k)) {
                establish(f, (_PyJitRef)k, _PyJIT_FACT_PRESENT, NULL, k);
            }
            break;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    int ncase = (int)_PyJitIR_Case(ins);
    if (ncase >= 0 && ncase < 8 && (info->nonnull_results & (1u << ncase)) != 0) {
        establish(f, (_PyJitRef)k, _PyJIT_FACT_PRESENT, NULL, k);
    }
    /* An ensured fact names its operand by position, whatever the row */
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    for (int i = 0; i < info->nensures; i++) {
        if (info->ensures[i].ncase != ncase) {
            continue;
        }
        uint8_t subject = info->ensures[i].subject;
        if (subject == _PyJIT_FACT_RESULT) {
            establish(f, (_PyJitRef)k, info->ensures[i].fact, info->ensures[i].type, k);
        }
        else if (subject < ins->nargs) {
            establish(f, args[subject], info->ensures[i].fact, info->ensures[i].type, k);
        }
    }
    establish_conditional_return_facts(f, ins, args, k, ncase);
    return 0;
}

_PyJitRef
_PyJitFacts_Root(const _PyJitFacts *f, _PyJitRef v)
{
    return v < f->n ? f->root[v] : v;
}

/* The facts of v that hold at at */
static _PyJitFactSet
facts_at(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    _PyTrace_Work.queries++;
    if (v >= f->n) {
        return 0;
    }
    const _PyJitFactRoot *r = &f->of[f->root[v]];
    _PyJitFactSet out = 0;
    for (_PyJitFactSet bits = r->facts; bits != 0; bits &= bits - 1) {
        int b = __builtin_ctz(bits);
        if (r->at[b] < at) {
            out |= _PyJIT_FACT_BIT(b);
        }
    }
    return out;
}

_PyJitFactSet
_PyJitFacts_MaskAt(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    if (f == NULL) {
        return 0;
    }
    return facts_at(f, v, at) & ~_PyJIT_FACT_BIT(0);
}

int
_PyJitFacts_Has(const _PyJitFacts *f, _PyJitRef v, _PyJitFactSet facts, uint32_t at)
{
    return (facts_at(f, v, at) & facts) == facts;
}

int
_PyJitFacts_Uncounted(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    if (f->ir->ins[v].rep != _PyJIT_REP_WORD) {
        return 1;
    }
    return (facts_at(f, v, at) & _PyJIT_FACTS_UNCOUNTED) != 0;
}

uint32_t
_PyJitFacts_UncountedFrom(const _PyJitFacts *f, _PyJitRef v)
{
    _PyTrace_Work.queries++;
    if (f->ir->ins[v].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    if (v >= f->n) {
        return NEVER;
    }
    const _PyJitFactRoot *r = &f->of[f->root[v]];
    uint32_t from = NEVER;
    for (_PyJitFactSet bits = r->facts & _PyJIT_FACTS_UNCOUNTED; bits != 0; bits &= bits - 1) {
        uint32_t at = r->at[__builtin_ctz(bits)];
        if (at + 1 < from) {
            from = at + 1;
        }
    }
    return from;
}

const void *
_PyJitFacts_Type(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    _PyTrace_Work.queries++;
    if (v >= f->n) {
        return NULL;
    }
    const _PyJitFactRoot *r = &f->of[f->root[v]];
    return (r->facts & _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT)) &&
           r->at[_PyJIT_FACT_EXACT] < at ? r->type : NULL;
}

uint32_t
_PyJitFacts_TypeVersion(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    _PyTrace_Work.queries++;
    if (v >= f->n) {
        return 0;
    }
    const _PyJitFactRoot *r = &f->of[f->root[v]];
    return r->type_version != 0 && r->type_version_at < at ? r->type_version : 0;
}

int
_PyJitFacts_Truth(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    _PyTrace_Work.queries++;
    if (v >= f->n) {
        return -1;
    }
    const _PyJitFactRoot *r = &f->of[f->root[v]];
    return r->truth && r->truth_at < at ? r->truth - 1 : -1;
}

_PyJitKind
_PyJitFacts_Kind(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    _PyJitFactSet s = facts_at(f, v, at);
    if (s & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
        return _PyJIT_KIND_INT;
    }
    if (s & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
        return _PyJIT_KIND_FLOAT;
    }
    if (s & _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX)) {
        return _PyJIT_KIND_INDEX;
    }
    if (s & _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL)) {
        return _PyJIT_KIND_IMMORTAL;
    }
    if (s & _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT)) {
        return _PyJIT_KIND_OBJECT;
    }
    return _PyJIT_KIND_ANY;
}

int
_PyJitFacts_Decide(const _PyJitFacts *f, int fact, const void *type, _PyJitRef v,
                     uint32_t at)
{
    _PyJitFactSet s = facts_at(f, v, at);
    const void *have = _PyJitFacts_Type(f, v, at);
    if (fact == _PyJIT_FACT_EXACT) {
        if (have != NULL) {
            return have == type;
        }
        /* A tagged index is no object and no inline number */
        return (s & _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX)) ? 0 : -1;
    }
    _PyJitFactSet want = _PyJIT_FACT_BIT(fact);
    if (s & want) {
        return 1;
    }
    /* A fact that implies an exact type fails of a value of another one
     * (obj.CompactAscii of a list); obj.ExactAnySet and obj.ExactAnyDict
     * are of two types each */
    if (have != NULL && fact == _PyJIT_FACT_EXACT_ANY_SET) {
        return have == &PySet_Type || have == &PyFrozenSet_Type;
    }
    if (have != NULL && fact == _PyJIT_FACT_EXACT_ANY_DICT) {
        return have == &PyDict_Type || have == &PyFrozenDict_Type;
    }
    if (have != NULL && fact == _PyJIT_FACT_ITER_BY_INDEX &&
        (have == &PyBytes_Type || have == &PyUnicode_Type ||
         have == &PyList_Type || have == &PyTuple_Type)) {
        return 1;
    }
    if (have != NULL && _PyJit_Facts[fact].type != NULL && _PyJit_Facts[fact].type != have) {
        return 0;
    }
    _PyJitFactSet classes = s & CLASSES;
    if (classes == 0) {
        return -1;
    }
    /* A word of one tag class: what it implies holds, nothing else does */
    for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
        if ((classes & _PyJIT_FACT_BIT(b)) && (_PyJit_Facts[b].implies & want)) {
            return 1;
        }
    }
    if (want & (CLASSES | _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_NUMBER))) {
        return 0;
    }
    return -1;
}

int
_PyJitFacts_Test(const _PyJitFacts *f, _PyJitRef cond, uint32_t at)
{
    int truth = _PyJitFacts_Truth(f, cond, at);
    if (truth >= 0) {
        return truth;
    }
    const _PyJitIns *c = &f->ir->ins[cond];
    const _PyJitOpInfo *info = &_PyJit_Ops[c->op];
    /* A test fact names its operand by position, whatever the row */
    const _PyJitRef *args = _PyJitIR_Operands(f->ir, c);
    if (info->ntests == 0) {
        return -1;
    }
    int all = 1;
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg >= c->nargs) {
            return -1;
        }
        int v = _PyJitFacts_Decide(f, info->tests[i].fact, info->tests[i].type,
                                     args[info->tests[i].arg], at);
        if (v == 0) {
            return 0;
        }
        all &= v == 1;
    }
    if (all && info->tests_decide) {
        return 1;
    }
    /* The sufficient(...) sets: one that holds makes the row true; when
     * they decide it, every one failing makes it false */
    int none = info->nsufficient > 0;
    for (int i = 0; i < info->nsufficient;) {
        int set = info->sufficient[i].set, holds = 1, fails = 0;
        for (; i < info->nsufficient && info->sufficient[i].set == set; i++) {
            for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
                if (info->sufficient[i].facts & _PyJIT_FACT_BIT(b)) {
                    int v = _PyJitFacts_Decide(f, b, NULL, args[info->sufficient[i].arg], at);
                    holds &= v == 1;
                    fails |= v == 0;
                }
            }
        }
        if (holds) {
            return 1;
        }
        none &= fails;
    }
    return none && info->sufficient_decides ? 0 : -1;
}

/* ---- The verifier's proofs ---- */

static int
fail(char *msg, size_t size, const char *format, ...)
{
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(msg, size, format, va);
    va_end(va);
    return -1;
}

/* The first fact of set, by name */
static const char *
fact_name(_PyJitFactSet set)
{
    for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
        if (set & _PyJIT_FACT_BIT(b)) {
            return _PyJit_Facts[b].name;
        }
    }
    return "?";
}

int
_PyJitFacts_CheckOperands(const _PyJitFacts *f, const _PyJitOpInfo *info,
                          const _PyJitRef *args, uint32_t at,
                          char *msg, size_t size)
{
    for (int i = 0; i < info->nrequires; i++) {
        if (info->requires[i].home) {
            /* A fact of a home's value: trace/passes/verify.c tracks what the slot holds */
            continue;
        }
        int fact = info->requires[i].fact;
        if (f->ir->kernel && fact == _PyJIT_FACT_PRESENT) {
            /* Kernel test IR passes raw word args without val.Present guards
             * (matching ir/verify.c's !ir->kernel scope for Rule P1). */
            continue;
        }
        _PyJitRef v = args[info->requires[i].arg];
        int proved = fact == _PyJIT_FACT_EXACT
                     ? _PyJitFacts_Type(f, v, at) == info->requires[i].type
                     : _PyJitFacts_Has(f, v, _PyJIT_FACT_BIT(fact), at);
        if (!proved) {
            return fail(msg, size, "%%%u: %s needs %s(%%%u)%s%s, which nothing before it "
                        "proves", at, info->name, _PyJit_Facts[fact].name, v,
                        fact == _PyJIT_FACT_EXACT ? " of " : "",
                        fact == _PyJIT_FACT_EXACT
                        ? ((PyTypeObject *)info->requires[i].type)->tp_name : "");
        }
    }
    return 0;
}

static int
verify_requires(const _PyJitFacts *f, uint32_t k, char *msg, size_t size)
{
    const _PyJitIns *ins = &f->ir->ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    /* A required fact names its operand by position, whatever the row */
    const _PyJitRef *args = _PyJitIR_Operands(f->ir, ins);
    return _PyJitFacts_CheckOperands(f, info, args, k, msg, size);
}

/* A phi's facts, which its entry value gave it at the header, hold of its
 * back value at the backedge */
static int
verify_phi(const _PyJitFacts *f, uint32_t p, char *msg, size_t size)
{
    const _PyJitFactRoot *r = &f->of[p];
    _PyJitFactSet at_header = 0;
    for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
        if ((r->facts & _PyJIT_FACT_BIT(b)) && r->at[b] == p) {
            at_header |= _PyJIT_FACT_BIT(b);
        }
    }
    _PyJitV_core_Phi phi = _PyJitV_core_Phi_of(f->ir, p);
    _PyJitRef back = phi.back;
    if (phi.not_nan &&
        !_PyJitFacts_Has(f, phi.entry, _PyJIT_FACT_BIT(_PyJIT_FACT_NOT_NAN), p)) {
        return fail(msg, size, "the phi %%%u claims not NaN, which its entry value %%%u is "
                    "not", p, phi.entry);
    }
    _PyJitFactSet missing = at_header & ~facts_at(f, back, f->n);
    if (missing == 0 && (r->type == NULL || r->at[_PyJIT_FACT_EXACT] != p ||
                         _PyJitFacts_Type(f, back, f->n) == r->type)) {
        return 0;
    }
    return fail(msg, size, "the phi %%%u's back value %%%u is not %s at the backedge", p, back,
                missing ? fact_name(missing) : "of the phi's exact type");
}

/* Whether v owns no count at at: its facts prove it, or it is a kernel's
 * argument, whose caller supplies it */
static int
proven_uncounted(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    return v >= f->n || f->ir->ins[f->root[v]].op == _PyJIT_OP_trace_Arg ||
           _PyJitFacts_Uncounted(f, v, at);
}

/* Whether v's claim to own no count (own UNCOUNTED), if it makes one, holds
 * at at */
static int
claim_holds(const _PyJitFacts *f, _PyJitRef v, uint32_t at)
{
    return v >= f->n || f->ir->ins[v].own != _PyJIT_OWN_UNCOUNTED ||
           proven_uncounted(f, v, at);
}

static int
claim_fails(char *msg, size_t size, uint32_t k, _PyJitRef v, const char *where)
{
    return fail(msg, size, "%%%u: %%%u claims no count %s, which nothing before it proves",
                k, v, where);
}

/* Where a word's ownership matters (an own.Dup or own.Close, a spend, a
 * snapshot's homes and releases, a phi and its back value), its claim to
 * own no count is proven: the backend and the ownership verifier do not
 * count it */
static int
verify_claims(const _PyJitFacts *f, uint32_t k, char *msg, size_t size)
{
    const _PyJitIR *ir = f->ir;
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    /* A claim is made of each operand by position: every op alike */
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    int counts = ins->op == _PyJIT_OP_own_Dup || ins->op == _PyJIT_OP_own_Close;
    for (int i = 0; i < ins->nargs; i++) {
        if ((counts || (i < 8 && (info->spends & (1u << i)))) && !claim_holds(f, args[i], k)) {
            return claim_fails(msg, size, k, args[i], counts ? "where it is counted"
                                                             : "where it is spent");
        }
    }
    if (ins->op == _PyJIT_OP_core_Phi && ins->own == _PyJIT_OWN_UNCOUNTED) {
        if (!claim_holds(f, k, k + 1)) {
            return claim_fails(msg, size, k, k, "at the loop's head");
        }
        _PyJitRef back = _PyJitV_core_Phi_in(ir, ins).back;
        if (!proven_uncounted(f, back, f->n)) {
            return claim_fails(msg, size, k, back, "as the phi's back value");
        }
    }
    if (ins->snap == _PyJIT_NO_SNAP || ins->snap >= ir->nsnaps) {
        return 0;
    }
    const _PyJitSnap *s = &ir->snaps[ins->snap];
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyJitHome *home = &ir->homes[s->homes + h];
        if (home->restore != _PyJIT_RESTORE_KEEP && !claim_holds(f, home->value, k)) {
            return claim_fails(msg, size, k, home->value, "in a snapshot's home");
        }
    }
    for (uint32_t r = 0; r < s->nreleases; r++) {
        _PyJitRef v = ir->releases[s->releases + r];
        if (!claim_holds(f, v, k)) {
            return claim_fails(msg, size, k, v, "in a snapshot's releases");
        }
    }
    return 0;
}

int
_PyJitFacts_Verify(const _PyJitFacts *f, char *msg, size_t size)
{
    const _PyJitIR *ir = f->ir;
    for (uint32_t k = 0; k < f->n; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        /* A kernel (the test-only frameless form) takes its operands from
         * its caller, which meets the rows' requirements */
        if (!ir->kernel && verify_requires(f, k, msg, size) < 0) {
            return -1;
        }
        if (ins->op == _PyJIT_OP_core_Phi && verify_phi(f, k, msg, size) < 0) {
            return -1;
        }
        if (verify_claims(f, k, msg, size) < 0) {
            return -1;
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
