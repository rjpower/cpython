/* The facts of a trace's values (Include/internal/pycore_trace_facts.h). */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_object.h"          // _Py_IsImmortal()
#include "pycore_trace_pass.h"       // _PyTraceFacts, _PyTrace_Work
#include "pycore_value.h"

/* Tracing is compiled out where the JIT is not supported (the free-threaded
 * build) */
#ifdef _PY_JIT_SUPPORTED

#include <math.h>
#include <stdarg.h>
#include <string.h>

#define NEVER UINT32_MAX

/* The tag classes of a word, which exclude each other (pycore_value.h) */
#define CLASSES (_PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT) |      \
                 _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT) |    \
                 _PyTRACE_FACT_BIT(_PyTRACE_FACT_TAGGED_INDEX) |    \
                 _PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT))

/* The versioned facts (_PyTraceFactInfo.versioned) */
static _PyTraceFactSet
versioned_facts(void)
{
    _PyTraceFactSet out = 0;
    for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
        if (_PyTrace_Facts[b].versioned) {
            out |= _PyTRACE_FACT_BIT(b);
        }
    }
    return out;
}

static int
grow(_PyTraceFacts *f, uint32_t n)
{
    if (n <= f->cap) {
        return 0;
    }
    uint32_t cap = f->cap ? f->cap : 64;
    while (cap < n) {
        cap *= 2;
    }
    _PyTraceZone *zone = f->ir->zone;
    _PyTraceRef *root = _PyTraceZone_Grow(zone, f->root, (size_t)f->cap * sizeof(_PyTraceRef),
                                          (size_t)cap * sizeof(_PyTraceRef));
    if (root == NULL) {
        return -1;
    }
    f->root = root;
    _PyTraceFactRoot *of = _PyTraceZone_Grow(zone, f->of, (size_t)f->cap * sizeof(_PyTraceFactRoot),
                                              (size_t)cap * sizeof(_PyTraceFactRoot));
    if (of == NULL) {
        return -1;
    }
    f->of = of;
    f->cap = cap;
    return 0;
}

int
_PyTraceFacts_Init(_PyTraceFacts *f, const _PyTraceIR *ir)
{
    *f = (_PyTraceFacts){.ir = ir, .loop = NEVER};
    return grow(f, ir->nins + 1);
}

int
_PyTraceFacts_Build(_PyTraceFacts *f, const _PyTraceIR *ir)
{
    if (_PyTraceFacts_Init(f, ir) < 0) {
        return -1;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTrace_Work.steps++;
        if (_PyTraceFacts_Add(f, k) < 0) {
            return -1;
        }
    }
    return 0;
}

/* What obj.IsExact(v, type) implies (_PyTrace_ExactTypes) */
static _PyTraceFactSet
exact_implies(const void *type)
{
    for (int i = 0; i < _PyTRACE_EXACT_TYPES; i++) {
        if (_PyTrace_ExactTypes[i].type == type) {
            return _PyTrace_ExactTypes[i].implies;
        }
    }
    return _PyTRACE_FACT_BIT(_PyTRACE_FACT_EXACT) | _PyTRACE_FACT_BIT(_PyTRACE_FACT_PRESENT) |
           _PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT);
}

/* Fact (of type, for EXACT) holds of v from instruction k on, with what it
 * implies */
static void
establish(_PyTraceFacts *f, _PyTraceRef v, int fact, const void *type, uint32_t k)
{
    _PyTraceFactRoot *r = &f->of[f->root[v]];
    /* A versioned fact is of the type at a version, which a write may
     * change: the lattice, which never kills, does not hold it, so each
     * test of it runs (what it implies, an object, still holds) */
    _PyTraceFactSet add = _PyTrace_Facts[fact].implies & ~versioned_facts();
    if (fact != _PyTRACE_FACT_EXACT) {
        type = _PyTrace_Facts[fact].type;
    }
    if (type != NULL) {
        add |= exact_implies(type);
        if (r->type == NULL) {
            r->type = type;
        }
    }
    else {
        /* An exact fact names its type */
        add &= ~_PyTRACE_FACT_BIT(_PyTRACE_FACT_EXACT);
    }
    _PyTraceFactSet fresh = add & ~r->facts;
    for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
        if (fresh & _PyTRACE_FACT_BIT(b)) {
            r->at[b] = k;
        }
    }
    r->facts |= add;
}

static void
establish_truth(_PyTraceFacts *f, _PyTraceRef v, int truth, uint32_t k)
{
    _PyTraceFactRoot *r = &f->of[f->root[v]];
    if (r->truth == 0) {
        r->truth = truth ? 2 : 1;
        r->truth_at = k;
    }
}

/* Establish a constant word's facts on target value v at position k */
static void
word_facts_on(_PyTraceFacts *f, _PyTraceRef v, uint64_t bits, uint32_t k)
{
    PyValue w = {(uintptr_t)bits};
    if (PyValue_IsNull(w)) {
        establish(f, v, _PyTRACE_FACT_IMMORTAL, NULL, k);
    }
    else if (PyValue_IsInlineInt(w)) {
        establish(f, v, _PyTRACE_FACT_INLINE_INT, NULL, k);
    }
    else if (PyValue_IsInlineFloat(w)) {
        establish(f, v, _PyTRACE_FACT_INLINE_FLOAT, NULL, k);
    }
    else if (PyValue_IsTaggedIndex(w)) {
        establish(f, v, _PyTRACE_FACT_TAGGED_INDEX, NULL, k);
    }
    else if (PyValue_IsPointerSpace(w)) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        establish(f, v, _PyTRACE_FACT_EXACT, Py_TYPE(o), k);
        if (_Py_IsImmortal(o)) {
            establish(f, v, _PyTRACE_FACT_IMMORTAL, NULL, k);
        }
        else if (_PyValue_OwnsCountNotNull(w)) {
            establish(f, v, _PyTRACE_FACT_COUNTED, NULL, k);
        }
    }
}

/* A constant word's facts, from its bits: the compiler makes a word
 * constant only of NULL and of what a pure row gives on constants, an
 * inline number or an immortal object */
static void
word_facts(_PyTraceFacts *f, uint32_t k, uint64_t bits)
{
    word_facts_on(f, (_PyTraceRef)k, bits, k);
}

/* A guard that cond is true: its truth, its row's test facts, and the
 * facts of the compares that lib/facts.rop defines them by */
static void
guarded(_PyTraceFacts *f, _PyTraceRef cond, uint32_t k)
{
    const _PyTraceIR *ir = f->ir;
    establish_truth(f, cond, 1, k);
    const _PyTraceIns *c = &ir->ins[cond];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[c->op];
    /* A test fact names its operand by position, whatever the row */
    const _PyTraceRef *args = _PyTraceIR_Operands(ir, c);
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg < c->nargs) {
            establish(f, args[info->tests[i].arg], info->tests[i].fact, info->tests[i].type, k);
        }
    }
    /* arith.SameBool(const 1, x) or (x, const 1) guarded true proves x true */
    if (c->op == _PyTRACE_OP_arith_SameBool) {
        _PyTraceV_arith_SameBool sb = _PyTraceV_arith_SameBool_in(ir, c);
        if (ir->ins[sb.a].op == _PyTRACE_OP_trace_Const &&
            _PyTraceV_trace_Const_of(ir, sb.a).value != 0) {
            guarded(f, sb.b, k);
        }
        else if (ir->ins[sb.b].op == _PyTRACE_OP_trace_Const &&
                 _PyTraceV_trace_Const_of(ir, sb.b).value != 0) {
            guarded(f, sb.a, k);
        }
        return;
    }
    if (c->op != _PyTRACE_OP_arith_Eq) {
        return;
    }
    _PyTraceV_arith_Eq eq = _PyTraceV_arith_Eq_in(ir, c);
    const _PyTraceIns *a = &ir->ins[eq.a], *b = &ir->ins[eq.b];
    /* arith.Eq(b, 0) of a Bool: b is false; if b is SameBool(0, x), x is true */
    if (b->op == _PyTRACE_OP_trace_Const && _PyTraceV_trace_Const_in(ir, b).value == 0 &&
        a->rep == _PyTRACE_REP_BOOL) {
        establish_truth(f, eq.a, 0, k);
        if (a->op == _PyTRACE_OP_arith_SameBool) {
            _PyTraceV_arith_SameBool sb = _PyTraceV_arith_SameBool_in(ir, a);
            if (ir->ins[sb.a].op == _PyTRACE_OP_trace_Const &&
                _PyTraceV_trace_Const_of(ir, sb.a).value == 0) {
                guarded(f, sb.b, k);
            }
            else if (ir->ins[sb.b].op == _PyTRACE_OP_trace_Const &&
                     _PyTraceV_trace_Const_of(ir, sb.b).value == 0) {
                guarded(f, sb.a, k);
            }
        }
        return;
    }
    /* arith.Eq(word, const_word): the word has the constant's facts */
    if (a->rep == _PyTRACE_REP_WORD && b->op == _PyTRACE_OP_trace_Const &&
        b->rep == _PyTRACE_REP_WORD) {
        word_facts_on(f, eq.a, (uint64_t)_PyTraceV_trace_Const_in(ir, b).value, k);
        return;
    }
    if (b->rep == _PyTRACE_REP_WORD && a->op == _PyTRACE_OP_trace_Const &&
        a->rep == _PyTRACE_REP_WORD) {
        word_facts_on(f, eq.b, (uint64_t)_PyTraceV_trace_Const_in(ir, a).value, k);
        return;
    }
    /* obj.IsExact(v, T) of a static type T: v's Object.type is T, which
     * only __class__ assignment rewrites, and a static type refuses it */
    if (a->op == _PyTRACE_OP_obj_LoadField && a->field == _PyTRACE_FIELD_Object_type &&
        a->nargs == 1 && b->op == _PyTRACE_OP_trace_Const &&
        _PyTraceV_trace_Const_in(ir, b).value != 0) {
        PyTypeObject *type = (PyTypeObject *)(uintptr_t)_PyTraceV_trace_Const_in(ir, b).value;
        if (!(type->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            _PyTraceRef obj_ref = _PyTraceV_obj_LoadField_of(ir, eq.a).obj;
            establish(f, obj_ref, _PyTRACE_FACT_EXACT, type, k);
            const _PyTraceIns *view = &ir->ins[obj_ref];
            if (view->op == _PyTRACE_OP_val_AsObject) {
                establish(f, _PyTraceV_val_AsObject_in(ir, view).v, _PyTRACE_FACT_EXACT, type, k);
            }
        }
    }
}

int
_PyTraceFacts_Add(_PyTraceFacts *f, uint32_t k)
{
    const _PyTraceIR *ir = f->ir;
    assert(k == f->n && k < ir->nins);
    if (grow(f, k + 1) < 0) {
        return -1;
    }
    f->n = k + 1;
    const _PyTraceIns *ins = &ir->ins[k];
    _PyTraceFactRoot *r = &f->of[k];
    *r = (_PyTraceFactRoot){.truth_at = NEVER};
    for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
        r->at[b] = NEVER;
    }
    f->root[k] = (_PyTraceRef)k;
    switch (ins->op) {
        case _PyTRACE_OP_own_Dup:
            f->root[k] = f->root[_PyTraceV_own_Dup_of(ir, k).value];
            return 0;
        case _PyTRACE_OP_obj_StoreField:
            /* The old owner of a store whose field held a known load is
             * that load's word (pass 7 checks the claim) */
            if (ins->keeper < k && ins->rep == _PyTRACE_REP_WORD &&
                ins->own == _PyTRACE_OWN_OWNED) {
                f->root[k] = f->root[ins->keeper];
            }
            break;
        case _PyTRACE_OP_trace_Const: {
            int64_t value = _PyTraceV_trace_Const_of(ir, k).value;
            if (ins->rep == _PyTRACE_REP_WORD) {
                word_facts(f, k, (uint64_t)value);
            }
            else if (ins->rep == _PyTRACE_REP_BOOL) {
                establish_truth(f, (_PyTraceRef)k, value != 0, k);
            }
            else if (ins->rep == _PyTRACE_REP_I64 && !_PyValue_IntFitsInline(value)) {
                establish(f, (_PyTraceRef)k, _PyTRACE_FACT_INT_OUTSIDE, NULL, k);
            }
            else if (ins->rep == _PyTRACE_REP_F64) {
                double d;
                memcpy(&d, &value, sizeof(d));
                if (!isnan(d)) {
                    establish(f, (_PyTraceRef)k, _PyTRACE_FACT_NOT_NAN, NULL, k);
                }
            }
            return 0;
        }
        case _PyTRACE_OP_trace_Loop:
            f->loop = k;
            return 0;
        case _PyTRACE_OP_trace_Phi: {
            /* Its entry value's tag class, which all of its facts hold by
             * trace.Loop, and which the back value must have (the compiler
             * guards it): a class and what it implies, an inline number;
             * and not NaN where a double phi claims it (its `not_nan`, which
             * the compiler sets on the double phis it selects: the entry's
             * unbox and FloatWord's guard on the back value prove it) */
            _PyTraceV_trace_Phi phi = _PyTraceV_trace_Phi_of(ir, k);
            _PyTraceFactSet entry = f->of[f->root[phi.entry]].facts &
                                    (CLASSES | _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_NUMBER));
            if (phi.not_nan) {
                entry |= _PyTRACE_FACT_BIT(_PyTRACE_FACT_NOT_NAN);
            }
            for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
                if (entry & _PyTRACE_FACT_BIT(b)) {
                    establish(f, (_PyTraceRef)k, b, NULL, k);
                }
            }
            return 0;
        }
        case _PyTRACE_OP_trace_Guard:
            guarded(f, _PyTraceV_trace_Guard_of(ir, k).cond, k);
            return 0;
        case _PyTRACE_OP_val_FromObject: {
            /* The word of a new object (an allocator's case 0) has no tag:
             * no new object is immortal.  A pointer with a proven exact type
             * or object fact keeps that fact when wrapped as a word. */
            _PyTraceRef obj = _PyTraceV_val_FromObject_of(ir, k).o;
            const _PyTraceIns *o = &ir->ins[obj];
            if (_PyTrace_Ops[o->op].fresh && _PyTraceIR_Case(o) == 0) {
                establish(f, (_PyTraceRef)k, _PyTRACE_FACT_COUNTED, NULL, k);
            }
            const _PyTraceFactRoot *oroot = &f->of[f->root[obj]];
            if (oroot->type != NULL) {
                establish(f, (_PyTraceRef)k, _PyTRACE_FACT_EXACT, oroot->type, k);
            }
            else if (oroot->facts & _PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT)) {
                establish(f, (_PyTraceRef)k, _PyTRACE_FACT_OBJECT, NULL, k);
            }
            break;
        }
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    int ncase = (int)_PyTraceIR_Case(ins);
    /* An ensured fact names its operand by position, whatever the row */
    const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
    for (int i = 0; i < info->nensures; i++) {
        if (info->ensures[i].ncase != ncase) {
            continue;
        }
        uint8_t subject = info->ensures[i].subject;
        if (subject == _PyTRACE_FACT_RESULT) {
            establish(f, (_PyTraceRef)k, info->ensures[i].fact, info->ensures[i].type, k);
        }
        else if (subject < ins->nargs) {
            establish(f, args[subject], info->ensures[i].fact, info->ensures[i].type, k);
        }
    }
    return 0;
}

_PyTraceRef
_PyTraceFacts_Root(const _PyTraceFacts *f, _PyTraceRef v)
{
    return v < f->n ? f->root[v] : v;
}

/* The facts of v that hold at at */
static _PyTraceFactSet
facts_at(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    _PyTrace_Work.queries++;
    if (v >= f->n) {
        return 0;
    }
    const _PyTraceFactRoot *r = &f->of[f->root[v]];
    _PyTraceFactSet out = 0;
    for (_PyTraceFactSet bits = r->facts; bits != 0; bits &= bits - 1) {
        int b = __builtin_ctz(bits);
        if (r->at[b] < at) {
            out |= _PyTRACE_FACT_BIT(b);
        }
    }
    return out;
}

int
_PyTraceFacts_Has(const _PyTraceFacts *f, _PyTraceRef v, _PyTraceFactSet facts, uint32_t at)
{
    return (facts_at(f, v, at) & facts) == facts;
}

int
_PyTraceFacts_Uncounted(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    if (f->ir->ins[v].rep != _PyTRACE_REP_WORD) {
        return 1;
    }
    return (facts_at(f, v, at) & _PyTRACE_FACTS_UNCOUNTED) != 0;
}

uint32_t
_PyTraceFacts_UncountedFrom(const _PyTraceFacts *f, _PyTraceRef v)
{
    _PyTrace_Work.queries++;
    if (f->ir->ins[v].rep != _PyTRACE_REP_WORD) {
        return 0;
    }
    if (v >= f->n) {
        return NEVER;
    }
    const _PyTraceFactRoot *r = &f->of[f->root[v]];
    uint32_t from = NEVER;
    for (_PyTraceFactSet bits = r->facts & _PyTRACE_FACTS_UNCOUNTED; bits != 0; bits &= bits - 1) {
        uint32_t at = r->at[__builtin_ctz(bits)];
        if (at + 1 < from) {
            from = at + 1;
        }
    }
    return from;
}

const void *
_PyTraceFacts_Type(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    _PyTrace_Work.queries++;
    if (v >= f->n) {
        return NULL;
    }
    const _PyTraceFactRoot *r = &f->of[f->root[v]];
    return (r->facts & _PyTRACE_FACT_BIT(_PyTRACE_FACT_EXACT)) &&
           r->at[_PyTRACE_FACT_EXACT] < at ? r->type : NULL;
}

int
_PyTraceFacts_Truth(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    _PyTrace_Work.queries++;
    if (v >= f->n) {
        return -1;
    }
    const _PyTraceFactRoot *r = &f->of[f->root[v]];
    return r->truth && r->truth_at < at ? r->truth - 1 : -1;
}

_PyTraceKind
_PyTraceFacts_Kind(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    _PyTraceFactSet s = facts_at(f, v, at);
    if (s & _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT)) {
        return _PyTRACE_KIND_INT;
    }
    if (s & _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT)) {
        return _PyTRACE_KIND_FLOAT;
    }
    if (s & _PyTRACE_FACT_BIT(_PyTRACE_FACT_TAGGED_INDEX)) {
        return _PyTRACE_KIND_INDEX;
    }
    if (s & _PyTRACE_FACT_BIT(_PyTRACE_FACT_IMMORTAL)) {
        return _PyTRACE_KIND_IMMORTAL;
    }
    if (s & _PyTRACE_FACT_BIT(_PyTRACE_FACT_OBJECT)) {
        return _PyTRACE_KIND_OBJECT;
    }
    return _PyTRACE_KIND_ANY;
}

int
_PyTraceFacts_Decide(const _PyTraceFacts *f, int fact, const void *type, _PyTraceRef v,
                     uint32_t at)
{
    _PyTraceFactSet s = facts_at(f, v, at);
    const void *have = _PyTraceFacts_Type(f, v, at);
    if (fact == _PyTRACE_FACT_EXACT) {
        if (have != NULL) {
            return have == type;
        }
        /* A tagged index is no object and no inline number */
        return (s & _PyTRACE_FACT_BIT(_PyTRACE_FACT_TAGGED_INDEX)) ? 0 : -1;
    }
    _PyTraceFactSet want = _PyTRACE_FACT_BIT(fact);
    if (s & want) {
        return 1;
    }
    /* A fact that implies an exact type fails of a value of another one
     * (obj.CompactAscii of a list); obj.ExactAnySet and obj.ExactAnyDict
     * are of two types each */
    if (have != NULL && fact == _PyTRACE_FACT_EXACT_ANY_SET) {
        return have == &PySet_Type || have == &PyFrozenSet_Type;
    }
    if (have != NULL && fact == _PyTRACE_FACT_EXACT_ANY_DICT) {
        return have == &PyDict_Type || have == &PyFrozenDict_Type;
    }
    if (have != NULL && _PyTrace_Facts[fact].type != NULL && _PyTrace_Facts[fact].type != have) {
        return 0;
    }
    _PyTraceFactSet classes = s & CLASSES;
    if (classes == 0) {
        return -1;
    }
    /* A word of one tag class: what it implies holds, nothing else does */
    for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
        if ((classes & _PyTRACE_FACT_BIT(b)) && (_PyTrace_Facts[b].implies & want)) {
            return 1;
        }
    }
    if (want & (CLASSES | _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_NUMBER))) {
        return 0;
    }
    return -1;
}

int
_PyTraceFacts_Test(const _PyTraceFacts *f, _PyTraceRef cond, uint32_t at)
{
    int truth = _PyTraceFacts_Truth(f, cond, at);
    if (truth >= 0) {
        return truth;
    }
    const _PyTraceIns *c = &f->ir->ins[cond];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[c->op];
    /* A test fact names its operand by position, whatever the row */
    const _PyTraceRef *args = _PyTraceIR_Operands(f->ir, c);
    if (info->ntests == 0) {
        return -1;
    }
    int all = 1;
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg >= c->nargs) {
            return -1;
        }
        int v = _PyTraceFacts_Decide(f, info->tests[i].fact, info->tests[i].type,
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
            for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
                if (info->sufficient[i].facts & _PyTRACE_FACT_BIT(b)) {
                    int v = _PyTraceFacts_Decide(f, b, NULL, args[info->sufficient[i].arg], at);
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

/* ---- The verifier's proofs -------------------------------------------- */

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
fact_name(_PyTraceFactSet set)
{
    for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
        if (set & _PyTRACE_FACT_BIT(b)) {
            return _PyTrace_Facts[b].name;
        }
    }
    return "?";
}

static int
verify_requires(const _PyTraceFacts *f, uint32_t k, char *msg, size_t size)
{
    const _PyTraceIns *ins = &f->ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    /* A required fact names its operand by position, whatever the row */
    const _PyTraceRef *args = _PyTraceIR_Operands(f->ir, ins);
    for (int i = 0; i < info->nrequires; i++) {
        if (info->requires[i].home) {
            /* A fact of a home's value: pass 7 knows what the slot holds */
            continue;
        }
        int fact = info->requires[i].fact;
        _PyTraceRef v = args[info->requires[i].arg];
        int proved = fact == _PyTRACE_FACT_EXACT
                     ? _PyTraceFacts_Type(f, v, k) == info->requires[i].type
                     : _PyTraceFacts_Has(f, v, _PyTRACE_FACT_BIT(fact), k);
        if (!proved) {
            return fail(msg, size, "%%%u: %s needs %s(%%%u)%s%s, which nothing before it "
                        "proves", k, info->name, _PyTrace_Facts[fact].name, v,
                        fact == _PyTRACE_FACT_EXACT ? " of " : "",
                        fact == _PyTRACE_FACT_EXACT
                        ? ((PyTypeObject *)info->requires[i].type)->tp_name : "");
        }
    }
    return 0;
}

/* A phi's facts, which its entry value gave it at the header, hold of its
 * back value at the backedge */
static int
verify_phi(const _PyTraceFacts *f, uint32_t p, char *msg, size_t size)
{
    const _PyTraceFactRoot *r = &f->of[p];
    _PyTraceFactSet at_header = 0;
    for (int b = 0; b < _PyTRACE_FACT_COUNT; b++) {
        if ((r->facts & _PyTRACE_FACT_BIT(b)) && r->at[b] == p) {
            at_header |= _PyTRACE_FACT_BIT(b);
        }
    }
    _PyTraceV_trace_Phi phi = _PyTraceV_trace_Phi_of(f->ir, p);
    _PyTraceRef back = phi.back;
    if (phi.not_nan &&
        !_PyTraceFacts_Has(f, phi.entry, _PyTRACE_FACT_BIT(_PyTRACE_FACT_NOT_NAN), p)) {
        return fail(msg, size, "the phi %%%u claims not NaN, which its entry value %%%u is "
                    "not", p, phi.entry);
    }
    _PyTraceFactSet missing = at_header & ~facts_at(f, back, f->n);
    if (missing == 0 && (r->type == NULL || r->at[_PyTRACE_FACT_EXACT] != p ||
                         _PyTraceFacts_Type(f, back, f->n) == r->type)) {
        return 0;
    }
    return fail(msg, size, "the phi %%%u's back value %%%u is not %s at the backedge", p, back,
                missing ? fact_name(missing) : "of the phi's exact type");
}

/* Whether v owns no count at at: its facts prove it, or it is a kernel's
 * argument, whose caller supplies it */
static int
proven_uncounted(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    return v >= f->n || f->ir->ins[f->root[v]].op == _PyTRACE_OP_trace_Arg ||
           _PyTraceFacts_Uncounted(f, v, at);
}

/* Whether v's claim to own no count (own UNCOUNTED), if it makes one, holds
 * at at */
static int
claim_holds(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    return v >= f->n || f->ir->ins[v].own != _PyTRACE_OWN_UNCOUNTED ||
           proven_uncounted(f, v, at);
}

static int
claim_fails(char *msg, size_t size, uint32_t k, _PyTraceRef v, const char *where)
{
    return fail(msg, size, "%%%u: %%%u claims no count %s, which nothing before it proves",
                k, v, where);
}

/* Where a word's ownership matters (an own.Dup or own.Close, a spend, a
 * snapshot's homes and releases, a phi and its back value), its claim to
 * own no count is proven: the backend and pass 7 do not count it */
static int
verify_claims(const _PyTraceFacts *f, uint32_t k, char *msg, size_t size)
{
    const _PyTraceIR *ir = f->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    /* A claim is made of each operand by position: every op alike */
    const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
    int counts = ins->op == _PyTRACE_OP_own_Dup || ins->op == _PyTRACE_OP_own_Close;
    for (int i = 0; i < ins->nargs; i++) {
        if ((counts || (i < 8 && (info->spends & (1u << i)))) && !claim_holds(f, args[i], k)) {
            return claim_fails(msg, size, k, args[i], counts ? "where it is counted"
                                                             : "where it is spent");
        }
    }
    if (ins->op == _PyTRACE_OP_trace_Phi && ins->own == _PyTRACE_OWN_UNCOUNTED) {
        if (!claim_holds(f, k, k + 1)) {
            return claim_fails(msg, size, k, k, "at the loop's head");
        }
        _PyTraceRef back = _PyTraceV_trace_Phi_in(ir, ins).back;
        if (!proven_uncounted(f, back, f->n)) {
            return claim_fails(msg, size, k, back, "as the phi's back value");
        }
    }
    if (ins->snap == _PyTRACE_NO_SNAP || ins->snap >= ir->nsnaps) {
        return 0;
    }
    const _PyTraceSnap *s = &ir->snaps[ins->snap];
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *home = &ir->homes[s->homes + h];
        if (home->restore != _PyTRACE_RESTORE_KEEP && !claim_holds(f, home->value, k)) {
            return claim_fails(msg, size, k, home->value, "in a snapshot's home");
        }
    }
    for (uint32_t r = 0; r < s->nreleases; r++) {
        _PyTraceRef v = ir->releases[s->releases + r];
        if (!claim_holds(f, v, k)) {
            return claim_fails(msg, size, k, v, "in a snapshot's releases");
        }
    }
    return 0;
}

int
_PyTraceFacts_Verify(const _PyTraceFacts *f, char *msg, size_t size)
{
    const _PyTraceIR *ir = f->ir;
    for (uint32_t k = 0; k < f->n; k++) {
        const _PyTraceIns *ins = &ir->ins[k];
        /* A kernel (the test-only frameless form) takes its operands from
         * its caller, which meets the rows' requirements */
        if (!ir->kernel && verify_requires(f, k, msg, size) < 0) {
            return -1;
        }
        if (ins->op == _PyTRACE_OP_trace_Phi && verify_phi(f, k, msg, size) < 0) {
            return -1;
        }
        if (verify_claims(f, k, msg, size) < 0) {
            return -1;
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
