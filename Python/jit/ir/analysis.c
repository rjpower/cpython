/*
 * Read-only SSA IR field-access decoding, fresh-object aliasing, write/spend
 * effect queries, and debug sink-ownership inference shared by Method and
 * Trace optimizers.
 *
 * _PyJitIR_Access(), _PyJitIR_ObjectRoot(), _PyJitIR_RootsMayAlias(),
 * _PyJitIR_MayAlias(), and _PyJitIR_MayWrite() inspect field ops and
 * trace.Slot bases without mutating IR; _PyJitOp_SinkOwn() computes
 * expected word ownership for debug verifier checks.
 *
 * Trace-pass ROOTS, USES, and WRITES indices live in
 * trace/passes/analysis.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_ir.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Accesses and aliasing ---- */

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
 * obj.AddressAt (ROOTS' object root, for callers without the analysis). */
_PyJitRef
_PyJitIR_ObjectRoot(const _PyJitIR *ir, _PyJitRef p)
{
    while (p < ir->nins && (ir->ins[p].op == _PyJIT_OP_val_AsObject ||
                            ir->ins[p].op == _PyJIT_OP_obj_AddressAt)) {
        p = ir->ins[p].op == _PyJIT_OP_val_AsObject
            ? _PyJitV_val_AsObject_of(ir, p).v : _PyJitV_obj_AddressAt_of(ir, p).obj;
    }
    return p;
}

/* Whether value v is a new object: case 0 of an op whose result is one, or
 * a frame the trace pushed (new_frame), which no earlier value points into. */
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
 * object is none that the trace held before it was made. */
int
_PyJitIR_RootsMayAlias(const _PyJitIR *ir, _PyJitRef ra, _PyJitRef rb)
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
    return _PyJitIR_RootsMayAlias(ir, _PyJitIR_ObjectRoot(ir, a->obj),
                                  _PyJitIR_ObjectRoot(ir, b->obj));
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
        _PyJitRef root = _PyJitIR_ObjectRoot(ir, ma.base);
        return root >= ir->nins || ir->ins[root].op != _PyJIT_OP_trace_Slot;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (!writes_field(info, a->field) || skips_init_field(info, a->field)) {
        return 0;
    }
    if (info->writes_through) {
        _PyJitRef obj = _PyJitIR_Operands(ir, ins)[info->writes_through - 1];
        return obj == a->obj ||
               _PyJitIR_RootsMayAlias(ir, _PyJitIR_ObjectRoot(ir, obj),
                                      _PyJitIR_ObjectRoot(ir, a->obj));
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
        if (info->ensures[i].subject != _PyJIT_FACT_RESULT) {
            continue;
        }
        uint8_t f = info->ensures[i].fact;
        if ((_PyJit_Facts[f].implies & _PyJIT_FACTS_UNCOUNTED) != 0) {
            return _PyJIT_OWN_UNCOUNTED;
        }
        if (f == _PyJIT_FACT_EXACT) {
            const void *tp = info->ensures[i].type;
            for (int t = 0; t < _PyJIT_EXACT_TYPES; t++) {
                if (_PyJit_ExactTypes[t].type == tp &&
                    (_PyJit_ExactTypes[t].implies & _PyJIT_FACTS_UNCOUNTED) != 0)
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

#endif  /* _PY_JIT_SUPPORTED */
