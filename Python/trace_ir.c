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
                     ins->op == _PyTRACE_OP_trace_Exit || info->ncases > 1;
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
        if (info->lowering == _PyTRACE_LOWER_CALL &&
            (info->effects & (_PyTRACE_EFFECT_runs_python | _PyTRACE_EFFECT_polls)))
        {
            return fail(msg, size, "%%%u: %s runs Python, which needs trace.Flush", k,
                        info->name);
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
            for (uint32_t h = 0; h < s->nhomes; h++) {
                if (verify_word(ir, ir->homes[s->homes + h].value, k, msg, size, "home") < 0) {
                    return -1;
                }
            }
            for (uint32_t r = 0; r < s->nreleases; r++) {
                _PyTraceRef v = ir->releases[s->releases + r];
                if (verify_word(ir, v, k, msg, size, "release") < 0) {
                    return -1;
                }
                if (ir->ins[v].own != _PyTRACE_OWN_OWNED) {
                    return fail(msg, size, "%%%u: release %%%u is not owned", k, v);
                }
            }
        }
    }
    if (loop == UINT32_MAX && ir->nins > 0) {
        uint16_t last = ir->ins[ir->nins - 1].op;
        if (last != _PyTRACE_OP_trace_Exit && last != _PyTRACE_OP_trace_Return) {
            return fail(msg, size, "a trace without a loop ends with an exit");
        }
    }
    if (ir->nins == 0) {
        return fail(msg, size, "an empty trace");
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
