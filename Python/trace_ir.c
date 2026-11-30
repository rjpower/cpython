/* The trace IR: its op table, building and verification
 * (Include/internal/pycore_trace_ir.h). */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_floatobject.h"
#include "pycore_frame.h"
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_list.h"
#include "pycore_long.h"
#include "pycore_object.h"
#include "pycore_pystate.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_rop_rows.h"
#include "pycore_trace_facts.h"
#include "pycore_trace_ir.h"
#include "pycore_tuple.h"
#include "pycore_value.h"
#include "ceval_shared.h"           // the rows that the evaluator's leaves define

/* Tracing is compiled out where the JIT is not supported (the free-threaded
 * build) */
#ifdef _PY_JIT_SUPPORTED

#include <stdarg.h>
#include <string.h>

static inline uint64_t
_PyTrace_DoubleBits(double d)
{
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

/* The op table, the field table and the rows' out-of-line copies
 * (Tools/cases_generator/rop_trace_ops.py) */
#include "generated_trace_ops.c.h"

int
_PyTrace_OpNamed(const char *name)
{
    for (int op = 0; op < _PyTRACE_OP_COUNT; op++) {
        if (strcmp(_PyTrace_Ops[op].name, name) == 0) {
            return op;
        }
    }
    return -1;
}

int
_PyTrace_FieldNamed(const char *name)
{
    for (int f = 0; f < _PyTRACE_FIELD_COUNT; f++) {
        if (strcmp(_PyTrace_Fields[f].name, name) == 0) {
            return f;
        }
    }
    return -1;
}

_PyTraceIR *
_PyTraceIR_New(int kernel)
{
    _PyTraceIR *ir = PyMem_RawCalloc(1, sizeof(_PyTraceIR));
    if (ir != NULL) {
        ir->kernel = kernel;
    }
    return ir;
}

void
_PyTraceIR_Free(_PyTraceIR *ir)
{
    if (ir == NULL) {
        return;
    }
    PyMem_RawFree(ir->ins);
    PyMem_RawFree(ir->operands);
    PyMem_RawFree(ir->snaps);
    PyMem_RawFree(ir->homes);
    PyMem_RawFree(ir->releases);
    PyMem_RawFree(ir->conts);
    PyMem_RawFree(ir->cont_values);
    PyMem_RawFree(ir->elided);
    PyMem_RawFree(ir->locs);
    PyMem_RawFree(ir);
}

/* Make room for n more items of size bytes in *items; -1 on failure */
static int
grow(void **items, uint32_t *cap, uint32_t len, uint32_t n, size_t size)
{
    if (len + n <= *cap) {
        return 0;
    }
    uint32_t want = *cap ? *cap : 16;
    while (want < len + n) {
        want *= 2;
    }
    void *more = PyMem_RawRealloc(*items, (size_t)want * size);
    if (more == NULL) {
        return -1;
    }
    *items = more;
    *cap = want;
    return 0;
}

_PyTraceRef
_PyTraceIR_Emit(_PyTraceIR *ir, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    if (ir->error || ir->nins >= _PyTRACE_MAX_INS ||
        grow((void **)&ir->ins, &ir->ins_cap, ir->nins, 1, sizeof(_PyTraceIns)) < 0 ||
        grow((void **)&ir->locs, &ir->locs_cap, ir->nins, 1, sizeof(uint32_t)) < 0 ||
        grow((void **)&ir->operands, &ir->operands_cap, ir->noperands, proto->nargs,
             sizeof(_PyTraceRef)) < 0)
    {
        ir->error = 1;
        return _PyTRACE_NO_REF;
    }
    _PyTraceIns ins = *proto;
    ins.args = ir->noperands;
    memcpy(&ir->operands[ir->noperands], args, proto->nargs * sizeof(_PyTraceRef));
    ir->noperands += proto->nargs;
    if (ins.rep == _PyTRACE_REP_NONE && ins.op < _PyTRACE_OP_COUNT) {
        const _PyTraceOpInfo *info = &_PyTrace_Ops[ins.op];
        uint8_t rep = info->cases[info->ncases > 1 ? ins.imm : 0];
        if (ins.op == _PyTRACE_OP_obj_LoadField && ins.field < _PyTRACE_FIELD_COUNT) {
            const _PyTraceFieldInfo *f = &_PyTrace_Fields[ins.field];
            int member = f->shape != _PyTRACE_SHAPE_SCALAR && ins.nargs == 1 && ins.imm < 0;
            rep = member ? _PyTRACE_REP_PTR : f->rep;
        }
        else if (ins.op == _PyTRACE_OP_obj_StoreField && ins.field < _PyTRACE_FIELD_COUNT) {
            rep = _PyTrace_Fields[ins.field].owned ? _PyTRACE_REP_WORD : _PyTRACE_REP_NONE;
        }
        if (rep == _PyTRACE_REP_ANY) {
            /* An op of any rep (arith.Add, trace.Phi) has its first
             * operand's; a constant without one is an integer */
            rep = ins.nargs > 0 && args[0] < ir->nins ? ir->ins[args[0]].rep
                                                      : _PyTRACE_REP_I64;
        }
        ins.rep = rep;
    }
    ir->ins[ir->nins] = ins;
    ir->locs[ir->nins] = ir->loc;
    return (_PyTraceRef)ir->nins++;
}

uint16_t
_PyTraceIR_Snapshot(_PyTraceIR *ir, _PyTraceSnapKind kind, uint32_t word,
                    uint32_t raise_entry, const _PyTraceHome *homes, uint32_t nhomes,
                    const _PyTraceRef *releases, uint32_t nreleases)
{
    if (ir->error || ir->nsnaps >= _PyTRACE_NO_SNAP ||
        grow((void **)&ir->snaps, &ir->snaps_cap, ir->nsnaps, 1, sizeof(_PyTraceSnap)) < 0 ||
        grow((void **)&ir->homes, &ir->homes_cap, ir->nhomes, nhomes,
             sizeof(_PyTraceHome)) < 0 ||
        grow((void **)&ir->releases, &ir->releases_cap, ir->nreleases, nreleases,
             sizeof(_PyTraceRef)) < 0)
    {
        ir->error = 1;
        return _PyTRACE_NO_SNAP;
    }
    ir->snaps[ir->nsnaps] = (_PyTraceSnap){
        .kind = (uint8_t)kind, .word = word, .raise_entry = raise_entry,
        .homes = ir->nhomes, .nhomes = nhomes,
        .releases = ir->nreleases, .nreleases = nreleases};
    memcpy(&ir->homes[ir->nhomes], homes, nhomes * sizeof(_PyTraceHome));
    ir->nhomes += nhomes;
    memcpy(&ir->releases[ir->nreleases], releases, nreleases * sizeof(_PyTraceRef));
    ir->nreleases += nreleases;
    return (uint16_t)ir->nsnaps++;
}

int
_PyTraceIR_Continue(_PyTraceIR *ir, uint16_t snap, const _PyTraceCont *cont,
                    const _PyTraceContValue *values, uint32_t nvalues)
{
    if (ir->error || snap >= ir->nsnaps ||
        grow((void **)&ir->conts, &ir->conts_cap, ir->nconts, 1, sizeof(_PyTraceCont)) < 0 ||
        grow((void **)&ir->cont_values, &ir->cont_values_cap, ir->ncont_values, nvalues,
             sizeof(_PyTraceContValue)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    _PyTraceCont *c = &ir->conts[ir->nconts];
    *c = *cont;
    c->values = ir->ncont_values;
    c->nvalues = nvalues;
    memcpy(&ir->cont_values[ir->ncont_values], values, nvalues * sizeof(_PyTraceContValue));
    ir->ncont_values += nvalues;
    ir->snaps[snap].kind = _PyTRACE_SNAP_CONT;
    ir->snaps[snap].cont = ir->nconts++;
    return 0;
}

uint32_t
_PyTraceSnap_NRefs(const _PyTraceIR *ir, const _PyTraceSnap *s)
{
    uint32_t n = s->nhomes + s->nreleases;
    if (s->kind == _PyTRACE_SNAP_CONT) {
        n += 1 + ir->conts[s->cont].nvalues;
    }
    return n;
}

_PyTraceSnapRef
_PyTraceSnap_Ref(const _PyTraceIR *ir, const _PyTraceSnap *s, uint32_t i)
{
    if (i < s->nhomes) {
        const _PyTraceHome *h = &ir->homes[s->homes + i];
        return (_PyTraceSnapRef){h->value, h->flags & _PyTRACE_HOME_COMMITTED
                                           ? _PyTRACE_SREF_COMMITTED : _PyTRACE_SREF_HOME};
    }
    i -= s->nhomes;
    if (i < s->nreleases) {
        return (_PyTraceSnapRef){ir->releases[s->releases + i], _PyTRACE_SREF_RELEASE};
    }
    i -= s->nreleases;
    const _PyTraceCont *c = &ir->conts[s->cont];
    if (i == 0) {
        return (_PyTraceSnapRef){c->payload, _PyTRACE_SREF_PAYLOAD};
    }
    return (_PyTraceSnapRef){ir->cont_values[c->values + i - 1].value, _PyTRACE_SREF_CAPTURE};
}

int
_PyTraceIR_Elide(_PyTraceIR *ir, _PyTraceRef cond, int want)
{
    if (ir->error ||
        grow((void **)&ir->elided, &ir->elided_cap, ir->nelided, 1,
             sizeof(_PyTraceElided)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    ir->elided[ir->nelided++] = (_PyTraceElided){ir->nins, cond, (uint8_t)(want != 0)};
    return 0;
}

static int
fail(char *msg, size_t size, const char *format, ...)
{
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(msg, size, format, va);
    va_end(va);
    return -1;
}

/* The reps an operand of rep want accepts */
static int
rep_accepts(uint8_t want, uint8_t have)
{
    if (want == _PyTRACE_REP_ANY || want == have) {
        return 1;
    }
    /* An integer is an integer: a Size or Bool row takes an I64 constant */
    int want_int = want == _PyTRACE_REP_I64 || want == _PyTRACE_REP_SIZE ||
                   want == _PyTRACE_REP_BOOL;
    int have_int = have == _PyTRACE_REP_I64 || have == _PyTRACE_REP_SIZE ||
                   have == _PyTRACE_REP_BOOL;
    return want_int && have_int;
}

/* Whether a home or release of value v in snapshot s, used at position at,
 * can be written at an exit */
static int
verify_word(const _PyTraceIR *ir, _PyTraceRef v, uint32_t at, char *msg, size_t size,
            const char *what)
{
    if (v >= at) {
        return fail(msg, size, "%%%u: %s %%%u is not defined before it", at, what, v);
    }
    const _PyTraceIns *ins = &ir->ins[v];
    switch (ins->rep) {
        case _PyTRACE_REP_WORD:
            if (ins->own == _PyTRACE_OWN_NONE) {
                return fail(msg, size, "%%%u: %s %%%u has no ownership", at, what, v);
            }
            if (ins->own == _PyTRACE_OWN_BORROWED &&
                (ins->keeper == _PyTRACE_NO_REF ? 0 : ins->keeper >= at))
            {
                return fail(msg, size, "%%%u: the keeper of %s %%%u is not live", at, what, v);
            }
            return 0;
        case _PyTRACE_REP_SCALED:
        case _PyTRACE_REP_F64:
        case _PyTRACE_REP_SIZE:
        case _PyTRACE_REP_BOOL:
            return 0;
        default:
            return fail(msg, size, "%%%u: %s %%%u is not a word or a number", at, what, v);
    }
}

static int
runs_python(const _PyTraceIns *ins)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    return info->lowering == _PyTRACE_LOWER_CALL &&
           (info->effects & (_PyTRACE_EFFECT_runs_python | _PyTRACE_EFFECT_polls));
}

static int
is_call_ins(const _PyTraceIns *ins)
{
    return _PyTrace_Ops[ins->op].lowering == _PyTRACE_LOWER_CALL;
}

/* Whether the call at k that runs Python follows a trace.Flush with
 * nothing between that writes or has a snapshot, other than calls that run
 * Python (the drain after a call) */
static int
flushed(const _PyTraceIR *ir, uint32_t k)
{
    while (k-- > 0) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (ins->op == _PyTRACE_OP_trace_Flush) {
            return 1;
        }
        if (runs_python(ins)) {
            continue;
        }
        if (ins->snap != _PyTRACE_NO_SNAP ||
            (_PyTrace_Ops[ins->op].effects & (_PyTRACE_EFFECT_writes |
                                              _PyTRACE_EFFECT_releases))) {
            return 0;
        }
    }
    return 0;
}

/* A committed home of snapshot s at instruction k (pycore_trace_ir.h) is a
 * value that the last trace.Flush before k stored over its slot: that
 * flush's snapshot lists the home with the same value, and no trace.Loop
 * comes between (a phi makes the home dirty again) */
static int
check_committed(const _PyTraceIR *ir, uint32_t k, const _PyTraceSnap *s)
{
    uint32_t f = k;
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *home = &ir->homes[s->homes + h];
        if (!(home->flags & _PyTRACE_HOME_COMMITTED)) {
            continue;
        }
        if (f == k) {
            while (f-- > 0 && ir->ins[f].op != _PyTRACE_OP_trace_Flush) {
                if (ir->ins[f].op == _PyTRACE_OP_trace_Loop) {
                    return -1;
                }
            }
            if (f == UINT32_MAX || ir->ins[f].snap >= ir->nsnaps) {
                return -1;
            }
        }
        const _PyTraceSnap *fs = &ir->snaps[ir->ins[f].snap];
        int found = 0;
        for (uint32_t g = 0; g < fs->nhomes && !found; g++) {
            const _PyTraceHome *stored = &ir->homes[fs->homes + g];
            found = stored->slot == home->slot && stored->depth == home->depth &&
                    stored->value == home->value;
        }
        if (!found) {
            return -1;
        }
    }
    return 0;
}

int
_PyTraceIR_Verify(const _PyTraceIR *ir, char *msg, size_t size)
{
    if (ir->error) {
        return fail(msg, size, "the trace could not be built");
    }
    uint32_t loop = UINT32_MAX;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (ins->op >= _PyTRACE_OP_COUNT) {
            return fail(msg, size, "%%%u: no op %u", k, ins->op);
        }
        const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
        const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
        if (info->test_only && !ir->kernel) {
            return fail(msg, size, "%%%u: %s is test-only, an op of the kernel form", k, info->name);
        }
        if (ir->kernel && (ins->op == _PyTRACE_OP_trace_Thread ||
                           ins->op == _PyTRACE_OP_trace_Frame ||
                           ins->op == _PyTRACE_OP_trace_PollGuard)) {
            return fail(msg, size, "%%%u: %s needs a frame, which a kernel has not", k,
                        info->name);
        }
        int field_op = ins->op == _PyTRACE_OP_obj_LoadField ||
                       ins->op == _PyTRACE_OP_obj_StoreField ||
                       ins->op == _PyTRACE_OP_obj_InitField;
        if (field_op && ins->field >= _PyTRACE_FIELD_COUNT) {
            return fail(msg, size, "%%%u: no field %u", k, ins->field);
        }
        /* An element of an array field takes its index after the object,
         * unless the index is the constant imm */
        int indexed = field_op && ins->nargs == info->nargs + 1;
        if (indexed && _PyTrace_Fields[ins->field].shape == _PyTRACE_SHAPE_SCALAR) {
            return fail(msg, size, "%%%u: %s is not an array", k,
                        _PyTrace_Fields[ins->field].name);
        }
        if (ins->nargs != info->nargs && !indexed) {
            return fail(msg, size, "%%%u: %s takes %u operands", k, info->name, info->nargs);
        }
        for (int i = 0; i < ins->nargs; i++) {
            /* A phi's backedge value is defined later in the loop */
            int backedge = ins->op == _PyTRACE_OP_trace_Phi && i == 1;
            if (backedge ? args[i] >= ir->nins : args[i] >= k) {
                return fail(msg, size, "%%%u: operand %d is not defined before it", k, i);
            }
            uint8_t want = !indexed || i == 0 ? info->args[i]
                           : i == 1 ? _PyTRACE_REP_SIZE : info->args[i - 1];
            uint8_t have = ir->ins[args[i]].rep;
            if (ins->op == _PyTRACE_OP_trace_Phi) {
                want = ins->rep;
            }
            if (!rep_accepts(want, have)) {
                return fail(msg, size, "%%%u: operand %d of %s has rep %u, not %u",
                            k, i, info->name, have, want);
            }
        }
        if (info->ncases > 1 && (ins->imm < 0 || ins->imm >= info->ncases)) {
            return fail(msg, size, "%%%u: %s has no case %lld", k, info->name,
                        (long long)ins->imm);
        }
        int guards = ins->op == _PyTRACE_OP_trace_Guard ||
                     ins->op == _PyTRACE_OP_trace_PollGuard ||
                     ins->op == _PyTRACE_OP_trace_Flush ||
                     ins->op == _PyTRACE_OP_trace_Exit ||
                     ins->op == _PyTRACE_OP_trace_Link || info->ncases > 1;
        if (guards && ins->snap == _PyTRACE_NO_SNAP) {
            return fail(msg, size, "%%%u: %s needs a snapshot", k, info->name);
        }
        if (ins->op == _PyTRACE_OP_own_Close) {
            const _PyTraceIns *v = &ir->ins[args[0]];
            if (v->own == _PyTRACE_OWN_BORROWED) {
                return fail(msg, size, "%%%u: own.Close of a borrow", k);
            }
            if (v->own != _PyTRACE_OWN_UNCOUNTED && ins->snap == _PyTRACE_NO_SNAP) {
                return fail(msg, size, "%%%u: own.Close of a counted value needs a snapshot", k);
            }
        }
        if ((runs_python(ins) || info->frame_args) && !flushed(ir, k)) {
            return fail(msg, size, "%%%u: %s reads the frame with no trace.Flush before it",
                        k, info->name);
        }
        if (ins->op == _PyTRACE_OP_trace_Loop) {
            if (loop != UINT32_MAX) {
                return fail(msg, size, "%%%u: a second trace.Loop", k);
            }
            loop = k;
        }
        if (ins->op == _PyTRACE_OP_trace_Phi) {
            if (loop == UINT32_MAX || !(k == loop + 1 ||
                                        ir->ins[k - 1].op == _PyTRACE_OP_trace_Phi)) {
                return fail(msg, size, "%%%u: a phi not right after trace.Loop", k);
            }
            if (args[0] >= loop) {
                return fail(msg, size, "%%%u: a phi's entry value is defined in the loop", k);
            }
        }
        if (ins->snap != _PyTRACE_NO_SNAP) {
            if (ins->snap >= ir->nsnaps) {
                return fail(msg, size, "%%%u: no snapshot %u", k, ins->snap);
            }
            const _PyTraceSnap *s = &ir->snaps[ins->snap];
            if (s->kind == _PyTRACE_SNAP_CONT &&
                (s->cont >= ir->nconts || s->nreleases != 0)) {
                return fail(msg, size, "%%%u: a continuation with no entry or with "
                            "releases", k);
            }
            /* A call's own result is defined at the call, which its
             * continuation follows */
            uint32_t at = is_call_ins(ins) ? k + 1 : k;
            uint32_t nrefs = _PyTraceSnap_NRefs(ir, s);
            for (uint32_t i = 0; i < nrefs; i++) {
                _PyTraceSnapRef r = _PyTraceSnap_Ref(ir, s, i);
                switch (r.role) {
                    case _PyTRACE_SREF_HOME:
                    case _PyTRACE_SREF_COMMITTED:
                        if (verify_word(ir, r.value, k, msg, size, "home") < 0) {
                            return -1;
                        }
                        break;
                    case _PyTRACE_SREF_RELEASE:
                        if (verify_word(ir, r.value, k, msg, size, "release") < 0) {
                            return -1;
                        }
                        if (ir->ins[r.value].own != _PyTRACE_OWN_OWNED) {
                            return fail(msg, size, "%%%u: release %%%u is not owned", k,
                                        r.value);
                        }
                        break;
                    default:
                        if (r.value != _PyTRACE_NO_REF && r.value >= at) {
                            return fail(msg, size, "%%%u: continuation value %%%u is not "
                                        "defined before it", k, r.value);
                        }
                }
            }
            if (check_committed(ir, k, s) < 0) {
                return fail(msg, size, "%%%u: a committed home is not what the last "
                            "trace.Flush stored", k);
            }
        }
    }
    if (loop == UINT32_MAX && ir->nins > 0) {
        uint16_t last = ir->ins[ir->nins - 1].op;
        if (last != _PyTRACE_OP_trace_Exit && last != _PyTRACE_OP_trace_Link &&
            last != _PyTRACE_OP_trace_Return) {
            return fail(msg, size, "a trace without a loop ends with an exit");
        }
    }
    if (ir->nins == 0) {
        return fail(msg, size, "an empty trace");
    }
#ifndef NDEBUG
    return _PyTraceIR_VerifyPasses(ir, msg, size);
#else
    return 0;
#endif
}

/* ---- Fields and kinds -------------------------------------------------- */

static int
is_store(uint16_t op)
{
    return op == _PyTRACE_OP_obj_StoreField || op == _PyTRACE_OP_obj_InitField;
}

_PyTraceAccess
_PyTraceIR_Access(const _PyTraceIR *ir, uint32_t k)
{
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
    int indexed = ins->nargs == _PyTrace_Ops[ins->op].nargs + 1;
    return (_PyTraceAccess){ins->field, args[0], indexed ? args[1] : _PyTRACE_NO_REF,
                            indexed ? 0 : ins->imm};
}

/* The word an object pointer is a view of: through val.AsObject and
 * obj.AddressAt */
static _PyTraceRef
object_root(const _PyTraceIR *ir, _PyTraceRef p)
{
    while (p < ir->nins && (ir->ins[p].op == _PyTRACE_OP_val_AsObject ||
                            ir->ins[p].op == _PyTRACE_OP_obj_AddressAt)) {
        p = _PyTraceIR_Args(ir, &ir->ins[p])[0];
    }
    return p;
}

/* Whether value v is a new object: case 0 of an op whose result is one */
static int
is_fresh(const _PyTraceIR *ir, _PyTraceRef v)
{
    return v < ir->nins && _PyTrace_Ops[ir->ins[v].op].fresh && ir->ins[v].imm == 0;
}

int
_PyTraceIR_MayAlias(const _PyTraceIR *ir, const _PyTraceAccess *a, const _PyTraceAccess *b)
{
    if (a->field != b->field) {
        return 0;
    }
    if (a->obj == b->obj) {
        if (a->index == _PyTRACE_NO_REF && b->index == _PyTRACE_NO_REF) {
            return a->imm == b->imm;
        }
        return 1;
    }
    _PyTraceRef ra = object_root(ir, a->obj), rb = object_root(ir, b->obj);
    if (ra == rb) {
        return 1;
    }
    /* A new object is none that the trace held before it was made */
    if (is_fresh(ir, ra) && (is_fresh(ir, rb) || rb < ra)) {
        return 0;
    }
    if (is_fresh(ir, rb) && ra < rb) {
        return 0;
    }
    return 1;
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
    return writes_field(&_PyTrace_Ops[ins->op], a->field);
}

int
_PyTraceIR_Writes(const _PyTraceIR *ir, uint32_t k)
{
    const _PyTraceIns *ins = &ir->ins[k];
    if (is_store(ins->op)) {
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

void
_PyTraceWrites_Begin(_PyTraceWrites *w, const _PyTraceIR *ir)
{
    memset(w, 0, sizeof(*w));
    w->ir = ir;
}

void
_PyTraceWrites_Fini(_PyTraceWrites *w)
{
    for (int f = 0; f < _PyTRACE_FIELD_COUNT; f++) {
        PyMem_RawFree(w->pos[f]);
        w->pos[f] = NULL;
    }
}

static int
writes_append(_PyTraceWrites *w, int f, uint32_t k)
{
    if (grow((void **)&w->pos[f], &w->cap[f], w->n[f], 1, sizeof(uint32_t)) < 0) {
        return -1;
    }
    w->pos[f][w->n[f]++] = k;
    return 0;
}

int
_PyTraceWrites_Add(_PyTraceWrites *w, uint32_t k)
{
    const _PyTraceIns *ins = &w->ir->ins[k];
    if (is_store(ins->op)) {
        return writes_append(w, ins->field, k);
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    for (int i = 0; i < _PyTRACE_FIELD_WORDS; i++) {
        for (uint64_t bits = info->writes[i]; bits != 0; bits &= bits - 1) {
            int f = i * 64 + __builtin_ctzll(bits);
            if (f < _PyTRACE_FIELD_COUNT && writes_append(w, f, k) < 0) {
                return -1;
            }
        }
    }
    return 0;
}

int
_PyTraceWrites_Init(_PyTraceWrites *w, const _PyTraceIR *ir)
{
    _PyTraceWrites_Begin(w, ir);
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (_PyTraceWrites_Add(w, k) < 0) {
            _PyTraceWrites_Fini(w);
            return -1;
        }
    }
    return 0;
}

uint32_t
_PyTraceWrites_Between(const _PyTraceWrites *w, const _PyTraceAccess *a, uint32_t from,
                       uint32_t to, uint32_t loop, const uint8_t *removed)
{
    if (loop != UINT32_MAX && from < loop && loop <= to) {
        to = UINT32_MAX;
    }
    const uint32_t *pos = w->pos[a->field];
    uint32_t lo = 0, hi = w->n[a->field];
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (pos[mid] <= from) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    for (uint32_t i = lo; i < w->n[a->field] && pos[i] < to; i++) {
        if ((removed == NULL || !removed[pos[i]]) && _PyTraceIR_MayWrite(w->ir, pos[i], a)) {
            return pos[i];
        }
    }
    return UINT32_MAX;
}

int
_PyTraceIR_Spends(const _PyTraceIR *ir, uint32_t k, int i)
{
    const _PyTraceIns *ins = &ir->ins[k];
    if (is_store(ins->op)) {
        return i == ins->nargs - 1 && _PyTrace_Fields[ins->field].owned;
    }
    return i < 8 && (_PyTrace_Ops[ins->op].spends >> i) & 1;
}

/* A word's kinds, as bits */
enum {
    KIND_INT = 1 << 0,
    KIND_FLOAT = 1 << 1,
    KIND_INDEX = 1 << 2,
    KIND_OBJECT = 1 << 3,
    KIND_UNCOUNTED = 1 << 4,    // an inline number, an immortal or NULL
};

static uint8_t
kind_bits(uint8_t kind)
{
    switch (kind) {
        case _PyTRACE_KIND_INT: return KIND_INT;
        case _PyTRACE_KIND_FLOAT: return KIND_FLOAT;
        case _PyTRACE_KIND_INDEX: return KIND_INDEX;
        case _PyTRACE_KIND_OBJECT: return KIND_OBJECT;
        case _PyTRACE_KIND_IMMORTAL: return KIND_UNCOUNTED;
    }
    return 0;
}

static uint8_t
fact_bits(uint8_t fact)
{
    switch (fact) {
        case _PyTRACE_FACT_INLINE_INT: return KIND_INT;
        case _PyTRACE_FACT_INLINE_FLOAT: return KIND_FLOAT;
        case _PyTRACE_FACT_INLINE_NUMBER: return KIND_UNCOUNTED;
        case _PyTRACE_FACT_OBJECT: return KIND_OBJECT;
        case _PyTRACE_FACT_TAGGED_INDEX: return KIND_INDEX;
    }
    return 0;
}

int
_PyTraceKinds_Init(_PyTraceKinds *w, const _PyTraceIR *ir)
{
    w->ir = ir;
    w->word = PyMem_RawMalloc((ir->nins + 1) * sizeof(_PyTraceRef));
    w->kind = PyMem_RawCalloc(ir->nins + 1, 1);
    if (w->word == NULL || w->kind == NULL) {
        _PyTraceKinds_Fini(w);
        return -1;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        w->word[k] = (_PyTraceRef)k;
    }
    return 0;
}

void
_PyTraceKinds_Fini(_PyTraceKinds *w)
{
    PyMem_RawFree(w->word);
    PyMem_RawFree(w->kind);
    w->word = NULL;
    w->kind = NULL;
}

void
_PyTraceKinds_Step(_PyTraceKinds *w, uint32_t k)
{
    const _PyTraceIR *ir = w->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
    if (ins->op == _PyTRACE_OP_own_Dup) {
        w->word[k] = w->word[args[0]];
    }
    uint8_t bits = kind_bits(ins->kind);
    if (ins->rep == _PyTRACE_REP_WORD && ins->own == _PyTRACE_OWN_UNCOUNTED) {
        bits |= KIND_UNCOUNTED;
    }
    w->kind[w->word[k]] |= bits;
    if (ins->op != _PyTRACE_OP_trace_Guard) {
        return;
    }
    const _PyTraceIns *cond = &ir->ins[args[0]];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[cond->op];
    const _PyTraceRef *cargs = _PyTraceIR_Args(ir, cond);
    for (int i = 0; i < info->ntests; i++) {
        if (info->tests[i].arg < cond->nargs) {
            w->kind[w->word[cargs[info->tests[i].arg]]] |= fact_bits(info->tests[i].fact);
        }
    }
}

int
_PyTraceKinds_Uncounted(const _PyTraceKinds *w, _PyTraceRef v)
{
    const _PyTraceIns *ins = &w->ir->ins[v];
    if (ins->rep != _PyTRACE_REP_WORD) {
        return 1;
    }
    return (w->kind[w->word[v]] &
            (KIND_INT | KIND_FLOAT | KIND_INDEX | KIND_UNCOUNTED)) != 0;
}

/* Whether the facts of test cond hold of its operands as w knows them */
static int
test_holds(const _PyTraceKinds *w, _PyTraceRef cond)
{
    const _PyTraceIns *ins = &w->ir->ins[cond];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    const _PyTraceRef *args = _PyTraceIR_Args(w->ir, ins);
    if (info->ntests == 0) {
        return 0;
    }
    for (int i = 0; i < info->ntests; i++) {
        uint8_t want = fact_bits(info->tests[i].fact);
        if (want == 0 || info->tests[i].arg >= ins->nargs ||
            (w->kind[w->word[args[info->tests[i].arg]]] & want) == 0) {
            return 0;
        }
    }
    return 1;
}

/* ---- The checks behind the passes (pass 7) ----------------------------- */

typedef struct {
    const _PyTraceIR *ir;
    uint32_t loop;          // trace.Loop, or UINT32_MAX
    _PyTraceWrites writes;
    uint8_t *live;          // an owner the trace holds
    /* The owners the trace has held, in order of definition; a snapshot's
     * check drops those it no longer holds (live clear) */
    uint32_t *held;
    uint32_t nheld;
    uint8_t *guarded;       // bit 0: a guard proved it true; bit 1: false
    uint16_t *count;
    _PyTraceKinds kinds;
    /* check_elided's walk: the epoch at which each instruction was last
     * visited, and the instructions still to visit */
    uint32_t *seen;
    uint32_t epoch;
    _PyTraceRef *work;
    uint32_t work_cap;
    char *msg;
    size_t size;
} pass_check;

/* Whether write w leaves the home that access a reads by borrow: a home the
 * trace reads by borrow is not one it writes, and trace.Flush stores only
 * those; Python that a call runs writes a home only through f_locals, which
 * parks the old value until the frame's next poll (trace.PollGuard exits
 * for it) and disturbs the frame, which the guard after the call tests. */
static int
keeps_homes(const _PyTraceIR *ir, uint32_t w, const _PyTraceAccess *a)
{
    if (a->field != _PyTRACE_FIELD_Frame_slots) {
        return 0;
    }
    const _PyTraceIns *ins = &ir->ins[w];
    return ins->op == _PyTRACE_OP_trace_Flush || runs_python(ins);
}

/* The write that may reach access a after instruction from and before to,
 * or UINT32_MAX.  A value defined before the loop and used in it sees every
 * write of the loop's body, which runs again before the next use. */
static uint32_t
write_between(pass_check *pc, const _PyTraceAccess *a, uint32_t from, uint32_t to)
{
    if (pc->loop != UINT32_MAX && from < pc->loop && pc->loop <= to) {
        to = UINT32_MAX;
    }
    uint32_t w = from;
    while ((w = _PyTraceWrites_Between(&pc->writes, a, w, to, UINT32_MAX, NULL)) != UINT32_MAX &&
           keeps_homes(pc->ir, w, a)) {
    }
    return w;
}

/* Instruction k's owner: each k comes once, in trace order */
static void
hold(pass_check *pc, uint32_t k)
{
    pc->live[k] = 1;
    pc->held[pc->nheld++] = k;
}

/* Drops the owners the trace no longer holds from the held list */
static void
prune_held(pass_check *pc)
{
    uint32_t j = 0;
    for (uint32_t i = 0; i < pc->nheld; i++) {
        if (pc->live[pc->held[i]]) {
            pc->held[j++] = pc->held[i];
        }
    }
    pc->nheld = j;
}

/* A use of v at instruction k: an interior borrow must not have been
 * overwritten */
static int
check_borrow(pass_check *pc, _PyTraceRef v, uint32_t k)
{
    const _PyTraceIns *ins = &pc->ir->ins[v];
    while (ins->op == _PyTRACE_OP_val_FromObject) {
        v = _PyTraceIR_Args(pc->ir, ins)[0];
        ins = &pc->ir->ins[v];
    }
    if (ins->op != _PyTRACE_OP_obj_LoadField || ins->rep != _PyTRACE_REP_WORD ||
        ins->own != _PyTRACE_OWN_BORROWED) {
        return 0;
    }
    _PyTraceAccess a = _PyTraceIR_Access(pc->ir, v);
    uint32_t w = write_between(pc, &a, v, k);
    if (w != UINT32_MAX) {
        return fail(pc->msg, pc->size,
                    "%%%u: the borrow %%%u of %s is used after %%%u writes it",
                    k, v, _PyTrace_Fields[a.field].name, w);
    }
    return 0;
}

static int
owner(const _PyTraceIR *ir, _PyTraceRef v)
{
    return ir->ins[v].rep == _PyTRACE_REP_WORD && ir->ins[v].own == _PyTRACE_OWN_OWNED;
}

/* Whether owner v is the count of a home that snapshot s leaves alone: an
 * owned load of the root frame's slot, which stays in the frame until the
 * trace writes the home (the dirty homes, pycore_trace_ir.h) */
static int
home_keeps(const _PyTraceIR *ir, const _PyTraceSnap *s, _PyTraceRef v)
{
    const _PyTraceIns *ins = &ir->ins[v];
    if (ins->op != _PyTRACE_OP_obj_LoadField || ins->field != _PyTRACE_FIELD_Frame_slots ||
        ins->nargs != 1 || ir->ins[_PyTraceIR_Args(ir, ins)[0]].op != _PyTRACE_OP_trace_Frame) {
        return 0;
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *home = &ir->homes[s->homes + h];
        if (home->depth == 0 && home->slot == ins->imm) {
            return 0;
        }
    }
    return 1;
}

/* The snapshot of instruction k, after its operands are spent and before
 * its result: every owner the trace holds is written once, as a home or a
 * release, or stays in its home; nothing else that owns is written */
static int
check_snapshot(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    const _PyTraceSnap *s = &ir->snaps[ir->ins[k].snap];
    uint32_t nrefs = _PyTraceSnap_NRefs(ir, s);
    int rc = 0;
    /* A home holds its owner whether the exit stores it (dirty) or the
     * frame's slot already holds it (committed by a trace.Flush); a release
     * is closed by the exit */
    for (uint32_t i = 0; i < nrefs && rc == 0; i++) {
        _PyTraceSnapRef r = _PyTraceSnap_Ref(ir, s, i);
        int home = r.role == _PyTRACE_SREF_HOME || r.role == _PyTRACE_SREF_COMMITTED;
        if (!home && r.role != _PyTRACE_SREF_RELEASE) {
            continue;
        }
        if (home && check_borrow(pc, r.value, k) < 0) {
            return -1;
        }
        if (!owner(ir, r.value) || _PyTraceKinds_Uncounted(&pc->kinds, r.value)) {
            continue;
        }
        if (!pc->live[r.value]) {
            rc = fail(pc->msg, pc->size, "%%%u: snapshot %u writes %%%u, an owner the trace "
                      "no longer holds", k, ir->ins[k].snap, r.value);
        }
        pc->count[r.value]++;
    }
    /* A continuation's template disposes of the owners it captures (and of
     * its payload) that no home holds */
    for (uint32_t i = 0; i < nrefs && rc == 0; i++) {
        _PyTraceSnapRef r = _PyTraceSnap_Ref(ir, s, i);
        if ((r.role == _PyTRACE_SREF_PAYLOAD || r.role == _PyTRACE_SREF_CAPTURE) &&
            r.value != _PyTRACE_NO_REF && r.value < k && owner(ir, r.value) &&
            pc->live[r.value] && pc->count[r.value] == 0) {
            pc->count[r.value] = 1;
        }
    }
    prune_held(pc);
    for (uint32_t i = 0; i < pc->nheld && rc == 0; i++) {
        uint32_t v = pc->held[i];
        if (pc->count[v] != 1 && !_PyTraceKinds_Uncounted(&pc->kinds, v) &&
            !(pc->count[v] == 0 && home_keeps(ir, s, v))) {
            rc = fail(pc->msg, pc->size, pc->count[v] ? "%%%u: snapshot %u writes the owner "
                      "%%%u twice" : "%%%u: snapshot %u loses the owner %%%u",
                      k, ir->ins[k].snap, v);
        }
    }
    for (uint32_t i = 0; i < nrefs; i++) {
        _PyTraceSnapRef r = _PyTraceSnap_Ref(ir, s, i);
        if (r.value != _PyTRACE_NO_REF) {
            pc->count[r.value] = 0;
        }
    }
    return rc;
}

/* The guard on cond that the optimizer removed before instruction k: an
 * earlier guard, a test whose facts the kinds prove, or a constant proves
 * it, and none of the loads it reads has been overwritten since */
static int
check_elided(pass_check *pc, const _PyTraceElided *e, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    _PyTraceRef cond = e->cond;
    if (cond >= k) {
        return fail(pc->msg, pc->size, "%%%u: the elided guard's %%%u is defined after it",
                    k, cond);
    }
    const _PyTraceIns *c = &ir->ins[cond];
    if (c->op == _PyTRACE_OP_trace_Const) {
        if ((c->imm != 0) != e->want) {
            return fail(pc->msg, pc->size, "%%%u: an elided guard fails: %%%u is constant",
                        k, cond);
        }
        return 0;
    }
    int proved = (pc->guarded[cond] >> (e->want ? 0 : 1)) & 1;
    if (!proved && !(e->want && test_holds(&pc->kinds, cond))) {
        return fail(pc->msg, pc->size, "%%%u: nothing proves the elided guard on %%%u",
                    k, cond);
    }
    /* Each instruction is checked once however many paths reach it */
    pc->epoch++;
    uint32_t n = 0;
    pc->work[n++] = cond;
    pc->seen[cond] = pc->epoch;
    while (n > 0) {
        _PyTraceRef x = pc->work[--n];
        const _PyTraceIns *ins = &ir->ins[x];
        if (ins->op == _PyTRACE_OP_obj_LoadField) {
            _PyTraceAccess a = _PyTraceIR_Access(ir, x);
            uint32_t w = write_between(pc, &a, x, k);
            if (w != UINT32_MAX) {
                return fail(pc->msg, pc->size, "%%%u: the elided guard on %%%u reads %%%u "
                            "of %s, which %%%u writes before it", k, cond, x,
                            _PyTrace_Fields[a.field].name, w);
            }
        }
        if (ins->op == _PyTRACE_OP_trace_Phi) {
            continue;
        }
        const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (pc->seen[args[i]] == pc->epoch) {
                continue;
            }
            pc->seen[args[i]] = pc->epoch;
            if (n == pc->work_cap) {
                uint32_t cap = pc->work_cap * 2;
                _PyTraceRef *more = PyMem_RawRealloc(pc->work, cap * sizeof(_PyTraceRef));
                if (more == NULL) {
                    return fail(pc->msg, pc->size, "out of memory");
                }
                pc->work = more;
                pc->work_cap = cap;
            }
            pc->work[n++] = args[i];
        }
    }
    return 0;
}

static int
check_pass_ins(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceRef *args = _PyTraceIR_Args(ir, ins);
    int phi = ins->op == _PyTRACE_OP_trace_Phi;
    for (int i = 0; i < (phi ? 1 : ins->nargs); i++) {
        if (check_borrow(pc, args[i], k) < 0) {
            return -1;
        }
    }
    if (ins->keeper != _PyTRACE_NO_REF && ins->keeper < k &&
        check_borrow(pc, ins->keeper, k) < 0) {
        return -1;
    }
    /* A phi takes its entry value's owner at the header */
    for (int i = 0; i < (phi ? 1 : ins->nargs); i++) {
        _PyTraceRef v = args[i];
        if (!(phi || _PyTraceIR_Spends(ir, k, i)) || !owner(ir, v)) {
            continue;
        }
        if (!phi && pc->loop != UINT32_MAX && v < pc->loop && k > pc->loop &&
            !_PyTraceKinds_Uncounted(&pc->kinds, v)) {
            return fail(pc->msg, pc->size, "%%%u: %s takes the owner %%%u, defined before "
                        "the loop, on every iteration", k, _PyTrace_Ops[ins->op].name, v);
        }
        if (pc->live[v]) {
            pc->live[v] = 0;
        }
        else if (!_PyTraceKinds_Uncounted(&pc->kinds, v)) {
            return fail(pc->msg, pc->size, "%%%u: %s takes the owner %%%u, which the trace "
                        "no longer holds", k, _PyTrace_Ops[ins->op].name, v);
        }
    }
    if (ins->snap != _PyTRACE_NO_SNAP && check_snapshot(pc, k) < 0) {
        return -1;
    }
    if (owner(ir, k)) {
        hold(pc, k);
    }
    _PyTraceKinds_Step(&pc->kinds, k);
    if (ins->op == _PyTRACE_OP_trace_Guard) {
        const _PyTraceIns *c = &ir->ins[args[0]];
        pc->guarded[args[0]] |= 1;
        /* A guard that b is false tests arith.Eq(b, 0) */
        const _PyTraceRef *cargs = _PyTraceIR_Args(ir, c);
        if (c->op == _PyTRACE_OP_arith_Eq && ir->ins[cargs[1]].op == _PyTRACE_OP_trace_Const &&
            ir->ins[cargs[1]].imm == 0 && ir->ins[cargs[0]].rep == _PyTRACE_REP_BOOL) {
            pc->guarded[cargs[0]] |= 2;
        }
    }
    return 0;
}

/* At the backedge the owners the body made and still holds are its phis'
 * back values; an owner from before the loop that it still holds is held
 * round the loop */
static int
check_backedge(pass_check *pc)
{
    const _PyTraceIR *ir = pc->ir;
    uint32_t end = ir->nins;
    for (uint32_t p = pc->loop + 1; p < end && ir->ins[p].op == _PyTRACE_OP_trace_Phi; p++) {
        _PyTraceRef back = _PyTraceIR_Args(ir, &ir->ins[p])[1];
        if (check_borrow(pc, back, end) < 0) {
            return -1;
        }
        if (!owner(ir, back) || _PyTraceKinds_Uncounted(&pc->kinds, back)) {
            continue;
        }
        if (!pc->live[back] || back < pc->loop) {
            return fail(pc->msg, pc->size, "the phi %%%u carries %%%u, an owner the body "
                        "does not hold", p, back);
        }
        pc->live[back] = 0;
    }
    for (uint32_t v = pc->loop + 1; v < end; v++) {
        if (pc->live[v] && !_PyTraceKinds_Uncounted(&pc->kinds, v)) {
            return fail(pc->msg, pc->size, "the owner %%%u is neither spent nor carried "
                        "round the loop", v);
        }
    }
    return 0;
}

int
_PyTraceIR_VerifyPasses(const _PyTraceIR *ir, char *msg, size_t size)
{
    /* The facts the trace relies on are proven from the trace alone */
    _PyTraceFacts facts;
    if (_PyTraceFacts_Build(&facts, ir) < 0) {
        return fail(msg, size, "out of memory");
    }
    int proved = _PyTraceFacts_Verify(&facts, msg, size);
    _PyTraceFacts_Fini(&facts);
    if (proved < 0) {
        return -1;
    }
    pass_check pc = {.ir = ir, .loop = UINT32_MAX, .msg = msg, .size = size};
    uint32_t n = ir->nins;
    _PyTraceWrites_Begin(&pc.writes, ir);
    pc.live = PyMem_RawCalloc(n + 1, 1);
    pc.guarded = PyMem_RawCalloc(n + 1, 1);
    pc.count = PyMem_RawCalloc(n + 1, sizeof(uint16_t));
    pc.held = PyMem_RawMalloc((n + 1) * sizeof(uint32_t));
    pc.seen = PyMem_RawCalloc(n + 1, sizeof(uint32_t));
    pc.work_cap = 16;
    pc.work = PyMem_RawMalloc(pc.work_cap * sizeof(_PyTraceRef));
    int rc = -1;
    if (pc.seen == NULL || pc.work == NULL || pc.live == NULL || pc.guarded == NULL ||
        pc.count == NULL || pc.held == NULL ||
        _PyTraceWrites_Init(&pc.writes, ir) < 0 ||
        _PyTraceKinds_Init(&pc.kinds, ir) < 0) {
        fail(msg, size, "out of memory");
        goto done;
    }
    for (uint32_t k = 0; k < n; k++) {
        if (ir->ins[k].op == _PyTRACE_OP_trace_Loop) {
            pc.loop = k;
        }
    }
    uint32_t e = 0;
    for (uint32_t k = 0; k < n; k++) {
        for (; e < ir->nelided && ir->elided[e].at <= k; e++) {
            if (check_elided(&pc, &ir->elided[e], k) < 0) {
                goto done;
            }
        }
        if (check_pass_ins(&pc, k) < 0) {
            goto done;
        }
    }
    for (; e < ir->nelided; e++) {
        if (check_elided(&pc, &ir->elided[e], n) < 0) {
            goto done;
        }
    }
    if (pc.loop != UINT32_MAX && check_backedge(&pc) < 0) {
        goto done;
    }
    rc = 0;
done:
    _PyTraceKinds_Fini(&pc.kinds);
    _PyTraceWrites_Fini(&pc.writes);
    PyMem_RawFree(pc.held);
    PyMem_RawFree(pc.seen);
    PyMem_RawFree(pc.work);
    PyMem_RawFree(pc.live);
    PyMem_RawFree(pc.guarded);
    PyMem_RawFree(pc.count);
    return rc;
}

#endif  /* _PY_JIT_SUPPORTED */
