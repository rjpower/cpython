/* The facts of a trace's values (Include/internal/pycore_trace_pass.h,
   FACTS): one forward analysis that the log compiler keeps as it emits and
   the passes and the verifier build from a finished trace.

   Each value names its root (own.Dup chains); each root keeps, per fact,
   the instruction that first established it, its exact type, and, for a
   Bool, its truth and where that was established.  A query at position at
   sees what instructions before at established.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#define NONE UINT32_MAX

/* The facts that mean a word owns no count */
#define UNCOUNTED_FACTS (_PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_INT) | \
                         _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_FLOAT) | \
                         _PyTRACE_FACT_BIT(_PyTRACE_FACT_INLINE_NUMBER) | \
                         _PyTRACE_FACT_BIT(_PyTRACE_FACT_TAGGED_INDEX))

/* The tag classes, which are disjoint, and the kind each is */
static const struct {
    int fact;
    _PyTraceKind kind;
} kinds[] = {
    {_PyTRACE_FACT_INLINE_INT, _PyTRACE_KIND_INT},
    {_PyTRACE_FACT_INLINE_FLOAT, _PyTRACE_KIND_FLOAT},
    {_PyTRACE_FACT_TAGGED_INDEX, _PyTRACE_KIND_INDEX},
    {_PyTRACE_FACT_OBJECT, _PyTRACE_KIND_OBJECT},
};

static int
kind_fact(uint8_t kind)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(kinds); i++) {
        if (kinds[i].kind == kind) {
            return kinds[i].fact;
        }
    }
    return 0;
}

int
_PyTraceFacts_Init(_PyTraceFacts *f, const _PyTraceIR *ir)
{
    memset(f, 0, sizeof(*f));
    f->ir = ir;
    f->loop = NONE;
    return 0;
}

void
_PyTraceFacts_Fini(_PyTraceFacts *f)
{
    PyMem_RawFree(f->root);
    PyMem_RawFree(f->of);
    f->root = NULL;
    f->of = NULL;
    f->n = f->cap = 0;
}

static int
grow(_PyTraceFacts *f, uint32_t need)
{
    if (need <= f->cap) {
        return 0;
    }
    uint32_t cap = f->cap ? f->cap : 256;
    while (cap < need) {
        cap *= 2;
    }
    _PyTraceRef *root = PyMem_RawRealloc(f->root, cap * sizeof(*root));
    if (root == NULL) {
        return -1;
    }
    f->root = root;
    _PyTraceFactRoot *of = PyMem_RawRealloc(f->of, cap * sizeof(*of));
    if (of == NULL) {
        return -1;
    }
    f->of = of;
    f->cap = cap;
    return 0;
}

/* Fact holds of root r from instruction k on */
static void
establish(_PyTraceFacts *f, _PyTraceRef r, int fact, uint32_t k)
{
    _PyTraceFactRoot *of = &f->of[r];
    if (!(of->facts & _PyTRACE_FACT_BIT(fact))) {
        of->facts |= _PyTRACE_FACT_BIT(fact);
        of->at[fact] = k;
    }
}

static void
establish_truth(_PyTraceFacts *f, _PyTraceRef v, int truth, uint32_t k)
{
    _PyTraceFactRoot *of = &f->of[v];
    if (of->truth == 0) {
        of->truth = truth ? 2 : 1;
        of->truth_at = k;
    }
}

int
_PyTraceFacts_Add(_PyTraceFacts *f, uint32_t k)
{
    assert(k == f->n);
    if (grow(f, k + 1) < 0) {
        return -1;
    }
    const _PyTraceIR *ir = f->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
    f->n = k + 1;
    f->root[k] = ins->op == _PyTRACE_OP_own_Dup ? f->root[args[0]] : (_PyTraceRef)k;
    _PyTraceFactRoot *of = &f->of[k];
    memset(of, 0, sizeof(*of));
    for (int i = 0; i < _PyTRACE_FACT_SLOTS; i++) {
        of->at[i] = NONE;
    }
    of->truth_at = NONE;
    int fact = kind_fact(ins->kind);
    if (fact) {
        establish(f, f->root[k], fact, k);
    }
    switch (ins->op) {
        case _PyTRACE_OP_trace_Loop:
            f->loop = k;
            break;
        case _PyTRACE_OP_trace_Phi:
            /* The entry value's kind, which the back value must prove */
            fact = kind_fact(_PyTraceFacts_Kind(f, args[0], k));
            if (fact) {
                establish(f, k, fact, k);
            }
            break;
        case _PyTRACE_OP_trace_Guard: {
            _PyTraceRef t = args[0];
            establish_truth(f, t, 1, k);
            const _PyTraceIns *test = &ir->ins[t];
            const _PyTraceRef *targs = _PyTraceIR_Args(ir, test);
            if (test->op == _PyTRACE_OP_arith_Eq && test->nargs == 2 &&
                ir->ins[targs[0]].rep == _PyTRACE_REP_BOOL &&
                ir->ins[targs[1]].op == _PyTRACE_OP_trace_Const && ir->ins[targs[1]].imm == 0) {
                establish_truth(f, targs[0], 0, k);
            }
            /* What a test row's truth says of its operands */
            const _PyTraceOpInfo *info = &_PyTrace_Ops[test->op];
            for (int i = 0; i < info->ntests; i++) {
                if (info->tests[i].arg >= test->nargs) {
                    continue;
                }
                _PyTraceRef r = f->root[targs[info->tests[i].arg]];
                if (info->tests[i].fact == _PyTRACE_FACT_EXACT && f->of[r].type == NULL) {
                    f->of[r].type = info->tests[i].type;
                }
                establish(f, r, info->tests[i].fact, k);
            }
            break;
        }
    }
    return 0;
}

int
_PyTraceFacts_Build(_PyTraceFacts *f, const _PyTraceIR *ir)
{
    _PyTraceFacts_Init(f, ir);
    if (grow(f, ir->nins) < 0) {
        _PyTraceFacts_Fini(f);
        return -1;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTrace_Work.steps++;
        (void)_PyTraceFacts_Add(f, k);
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
    const _PyTraceFactRoot *of = &f->of[f->root[v]];
    _PyTraceFactSet set = 0;
    for (_PyTraceFactSet bits = of->facts; bits != 0; bits &= bits - 1) {
        int fact = __builtin_ctz(bits);
        if (of->at[fact] < at) {
            set |= _PyTRACE_FACT_BIT(fact);
        }
    }
    return set;
}

int
_PyTraceFacts_Has(const _PyTraceFacts *f, _PyTraceRef v, _PyTraceFactSet facts, uint32_t at)
{
    return (facts_at(f, v, at) & facts) == facts;
}

/* Whether v's root is a word that declares it owns no count */
static int
declared_uncounted(const _PyTraceFacts *f, _PyTraceRef v)
{
    const _PyTraceIns *ins = &f->ir->ins[v];
    if (ins->rep != _PyTRACE_REP_WORD || ins->own == _PyTRACE_OWN_UNCOUNTED) {
        return 1;
    }
    const _PyTraceIns *root = &f->ir->ins[_PyTraceFacts_Root(f, v)];
    return root->own == _PyTRACE_OWN_UNCOUNTED || root->kind == _PyTRACE_KIND_IMMORTAL;
}

int
_PyTraceFacts_Uncounted(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    return declared_uncounted(f, v) || (facts_at(f, v, at) & UNCOUNTED_FACTS) != 0;
}

uint32_t
_PyTraceFacts_UncountedFrom(const _PyTraceFacts *f, _PyTraceRef v)
{
    _PyTrace_Work.queries++;
    if (declared_uncounted(f, v)) {
        return 0;
    }
    const _PyTraceFactRoot *of = &f->of[f->root[v]];
    uint32_t from = NONE;
    for (_PyTraceFactSet bits = of->facts & UNCOUNTED_FACTS; bits != 0; bits &= bits - 1) {
        uint32_t at = of->at[__builtin_ctz(bits)];
        if (at + 1 < from) {
            from = at + 1;
        }
    }
    return from;
}

const void *
_PyTraceFacts_Type(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    if (!(facts_at(f, v, at) & _PyTRACE_FACT_BIT(_PyTRACE_FACT_EXACT))) {
        return NULL;
    }
    return f->of[f->root[v]].type;
}

int
_PyTraceFacts_Truth(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    _PyTrace_Work.queries++;
    if (v >= f->n || f->of[v].truth == 0 || f->of[v].truth_at >= at) {
        return -1;
    }
    return f->of[v].truth == 2;
}

_PyTraceKind
_PyTraceFacts_Kind(const _PyTraceFacts *f, _PyTraceRef v, uint32_t at)
{
    _PyTraceFactSet set = facts_at(f, v, at);
    /* The tag class established last, should a trace prove two */
    _PyTraceKind kind = _PyTRACE_KIND_ANY;
    uint32_t last = 0;
    const _PyTraceFactRoot *of = v < f->n ? &f->of[f->root[v]] : NULL;
    for (size_t i = 0; i < Py_ARRAY_LENGTH(kinds); i++) {
        if ((set & _PyTRACE_FACT_BIT(kinds[i].fact)) &&
            (kind == _PyTRACE_KIND_ANY || of->at[kinds[i].fact] >= last)) {
            kind = kinds[i].kind;
            last = of->at[kinds[i].fact];
        }
    }
    if (kind == _PyTRACE_KIND_ANY && v < f->n &&
        f->ir->ins[f->root[v]].kind == _PyTRACE_KIND_IMMORTAL && f->root[v] < at) {
        return _PyTRACE_KIND_IMMORTAL;
    }
    return kind;
}

int
_PyTraceFacts_Decide(const _PyTraceFacts *f, int fact, const void *type, _PyTraceRef v,
                     uint32_t at)
{
    _PyTraceKind k = _PyTraceFacts_Kind(f, v, at);
    const void *known = _PyTraceFacts_Type(f, v, at);
    if (k == _PyTRACE_KIND_ANY || k == _PyTRACE_KIND_IMMORTAL) {
        if (fact == _PyTRACE_FACT_EXACT && known != NULL) {
            return known == type;
        }
        return -1;
    }
    switch (fact) {
        case _PyTRACE_FACT_INLINE_INT: return k == _PyTRACE_KIND_INT;
        case _PyTRACE_FACT_INLINE_FLOAT: return k == _PyTRACE_KIND_FLOAT;
        case _PyTRACE_FACT_INLINE_NUMBER:
            return k == _PyTRACE_KIND_INT || k == _PyTRACE_KIND_FLOAT;
        case _PyTRACE_FACT_OBJECT: return k == _PyTRACE_KIND_OBJECT;
        case _PyTRACE_FACT_TAGGED_INDEX: return k == _PyTRACE_KIND_INDEX;
        case _PyTRACE_FACT_PRESENT: return 1;
        case _PyTRACE_FACT_EXACT:
            if (k == _PyTRACE_KIND_INT) {
                return type == (const void *)&PyLong_Type;
            }
            if (k == _PyTRACE_KIND_FLOAT) {
                return type == (const void *)&PyFloat_Type;
            }
            if (known != NULL) {
                return known == type;
            }
            return -1;
    }
    return -1;
}

int
_PyTraceFacts_Test(const _PyTraceFacts *f, _PyTraceRef cond, uint32_t at)
{
    const _PyTraceIns *ins = &f->ir->ins[cond];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    if (info->ntests == 0) {
        return -1;
    }
    const _PyTraceRef *args = _PyTraceIR_Args(f->ir, ins);
    int all = 1;
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg >= ins->nargs) {
            return -1;
        }
        int v = _PyTraceFacts_Decide(f, info->tests[i].fact, info->tests[i].type,
                                     args[info->tests[i].arg], at);
        if (v == 0) {
            return 0;
        }
        all &= v == 1;
    }
    return all ? 1 : -1;
}

#endif  /* _PY_JIT_SUPPORTED */
