/*
 * Read-only SSA IR field-access decoding, fresh-object aliasing,
 * instruction-sensitive effect/overwrite queries, raw-memory provenance
 * classification, and debug sink-ownership inference shared by Method and
 * Trace optimizers.
 *
 * _PyJitIR_Access(), _PyJitIR_ObjectRoot(), _PyJitIR_RootsMayAlias(),
 * _PyJitIR_MayAlias(), _PyJitIR_MayWrite(), _PyJitIR_InsEffects(), and
 * _PyJitIR_InsMayOverwrite() inspect field, raw-memory, and own.Close ops
 * without mutating IR; _PyJitOp_SinkOwn() computes expected word ownership
 * for debug verifier checks.
 *
 * Trace-pass ROOTS, USES, and WRITES indices live in
 * trace/passes/analysis.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_effects.h"
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Accesses and aliasing ---- */

_PyTraceAccess
_PyJitIR_Access(const _PyJitIR *ir, uint32_t k)
{
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    assert(info->mem_kind == _PyJIT_MEMKIND_FIELD);
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    int indexed = ins->nargs == info->nargs + 1;
    return (_PyTraceAccess){
        ins->field, args[0], indexed ? args[1] : _PyJIT_NO_REF,
        indexed ? 0 : ins->imm
    };
}

_PyJitRef
_PyJitIR_StoredValue(const _PyJitIR *ir, uint32_t k)
{
    const _PyJitIns *ins = &ir->ins[k];
    assert(_PyJitOp_IsFieldOp(ins->op) && _PyJitOp_IsStore(ins->op));
    return _PyJitIR_Operands(ir, ins)[ins->nargs - 1];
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

int
_PyJitIR_IsFreshRoot(const _PyJitIR *ir, _PyJitRef p)
{
    return is_fresh(ir, _PyJitIR_ObjectRoot(ir, p));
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

static int
ptr_may_alias_frame_slots(const _PyJitIR *ir, _PyJitRef r, int depth)
{
    if (depth > 8 || ir == NULL || r >= ir->nins) {
        return 1;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op == _PyJIT_OP_core_Frame) {
        return 1;
    }
    if (ins->op == _PyJIT_OP_frame_SlotAddr) {
        if (ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins &&
                _PyJit_Ops[ir->ins[base].op].new_frame != 0)
            {
                return 0;
            }
        }
        return 1;
    }
    if (ins->op == _PyJIT_OP_obj_AddressAt) {
        if (ins->field == _PyJIT_FIELD_Frame_slots) {
            return 1;
        }
        return ins->nargs >= 1
            ? ptr_may_alias_frame_slots(ir, _PyJitIR_Operands(ir, ins)[0], depth + 1)
            : 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->pure && ins->nargs == 2 &&
        (ins->rep == _PyJIT_REP_PTR ||
         ins->rep == _PyJIT_REP_I64 ||
         ins->rep == _PyJIT_REP_SIZE))
    {
        const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
        return ptr_may_alias_frame_slots(ir, a[0], depth + 1) ||
               ptr_may_alias_frame_slots(ir, a[1], depth + 1);
    }
    if (ins->rep != _PyJIT_REP_PTR ||
        info->new_frame != 0 ||
        info->fresh != 0 ||
        _PyJitOp_IsBlockPrelude(ins->op) ||
        ins->op == _PyJIT_OP_core_Slot ||
        ins->op == _PyJIT_OP_val_AsObject)
    {
        return 0;
    }
    if (_PyJitOp_IsLoad(ins->op)) {
        if (_PyJitOp_IsFieldOp(ins->op)) {
            if (ins->op == _PyJIT_OP_thread_Load &&
                ins->field == _PyJIT_FIELD_Thread_current_frame)
            {
                return 1;
            }
            return 0;
        }
        /* A raw pointer load from a PyObject* payload (e.g. deque->rightblock,
         * array->ob_item) cannot alias _PyInterpreterFrame.slots. */
        if (ins->op == _PyJIT_OP_mem_Load64 && ins->nargs == 1 &&
            ins->imm >= (int64_t)sizeof(PyObject))
        {
            _PyJitRef src = _PyJitIR_Operands(ir, ins)[0];
            if (src < ir->nins && ir->ins[src].op == _PyJIT_OP_val_AsObject) {
                return 0;
            }
        }
        /* Raw mem.Load* returning a pointer has unknown provenance. */
        return 1;
    }
    return 1;
}

int
_PyJitIR_PtrMayAliasFrameSlots(const _PyJitIR *ir, _PyJitRef r)
{
    return ptr_may_alias_frame_slots(ir, r, 0);
}

static int
is_array_header_load(const _PyJitIR *ir, _PyJitRef r, int64_t want_off,
                     uint8_t want_rep)
{
    if (r >= ir->nins) {
        return 0;
    }
    const _PyJitIns *ins = &ir->ins[r];
    if (ins->op != _PyJIT_OP_mem_Load64 || ins->rep != want_rep ||
        ins->own != _PyJIT_OWN_NONE || ins->imm != want_off || ins->nargs != 1)
    {
        return 0;
    }
    _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
    return base < ir->nins && ir->ins[base].op == _PyJIT_OP_val_AsObject;
}

int
_PyJitIR_ClassifyRawAccess(const _PyJitIR *ir, const _PyJitMemAccess *ma,
                           uint32_t ins_k)
{
    _PyJitRef base = ma->base;
    if (ir == NULL || base >= ir->nins) {
        return _PyJIT_RAWMEM_UNKNOWN;
    }
    const _PyJitIns *ins = &ir->ins[ins_k];
    /* Direct loads from a PyObject pointer: distinguish array.array header
     * fields (ob_size: SIZE@16, ob_item: PTR@24, ob_descr: PTR@40) from
     * __slots__ word accesses (which always have rep WORD). */
    if (ir->ins[base].op == _PyJIT_OP_val_AsObject && ma->role == _PyJIT_MEM_LOAD &&
        ins->op == _PyJIT_OP_mem_Load64 && ins->own == _PyJIT_OWN_NONE)
    {
        const int64_t off_size = (int64_t)offsetof(PyVarObject, ob_size);
        const int64_t off_item = (int64_t)sizeof(PyVarObject);
        const int64_t off_descr = (int64_t)(sizeof(PyVarObject) + 2 * sizeof(void *));
        if (ins->imm == off_descr && ins->rep == _PyJIT_REP_PTR) {
            return _PyJIT_RAWMEM_IMMUTABLE;
        }
        if ((ins->imm == off_size && ins->rep == _PyJIT_REP_SIZE) ||
            (ins->imm == off_item && ins->rep == _PyJIT_REP_PTR))
        {
            return _PyJIT_RAWMEM_CONTAINER_HDR;
        }
    }
    /* Strip AddressAt pointer arithmetic to find the buffer base. */
    _PyJitRef root = _PyJitIR_ObjectRoot(ir, base);
    if (root >= ir->nins) {
        return _PyJIT_RAWMEM_UNKNOWN;
    }
    const _PyJitIns *rins = &ir->ins[root];
    if (rins->op == _PyJIT_OP_obj_LoadField) {
        switch (rins->field) {
            case _PyJIT_FIELD_MemoryView_format:
            case _PyJIT_FIELD_MemoryView_shape:
            case _PyJIT_FIELD_MemoryView_strides:
                return _PyJIT_RAWMEM_IMMUTABLE;
            case _PyJIT_FIELD_MemoryView_buf:
            case _PyJIT_FIELD_ByteArray_start:
                return _PyJIT_RAWMEM_DATA_BUF;
            default:
                return _PyJIT_RAWMEM_UNKNOWN;
        }
    }
    const int64_t off_item = (int64_t)sizeof(PyVarObject);
    const int64_t off_descr = (int64_t)(sizeof(PyVarObject) + 2 * sizeof(void *));
    if (is_array_header_load(ir, root, off_descr, _PyJIT_REP_PTR)) {
        return _PyJIT_RAWMEM_IMMUTABLE;
    }
    if (is_array_header_load(ir, root, off_item, _PyJIT_REP_PTR)) {
        return _PyJIT_RAWMEM_DATA_BUF;
    }
    return _PyJIT_RAWMEM_UNKNOWN;
}

static int
raw_mem_may_touch_frame_slots(const _PyJitIR *ir, const _PyJitIns *ins,
                              int require_single_arg)
{
    if (ir != NULL && ins->nargs >= 1) {
        _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
        if ((!require_single_arg || ins->nargs == 1) &&
            base < ir->nins && ir->ins[base].op == _PyJIT_OP_core_Frame)
        {
            int64_t width = _PyJit_Ops[ins->op].mem_width
                ? (int64_t)_PyJit_Ops[ins->op].mem_width : 8;
            int64_t slots_off = (int64_t)_PyJit_Fields[_PyJIT_FIELD_Frame_slots].offset;
            return ins->imm < 0 || ins->imm + width > slots_off;
        }
        return ptr_may_alias_frame_slots(ir, base, 0);
    }
    return 1;
}

int
_PyJitIR_RawStoreMayTouchFrameSlots(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return raw_mem_may_touch_frame_slots(ir, ins, 0);
}

int
_PyJitIR_InsMayReadFrame(const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op)
            ? 0 : raw_mem_may_touch_frame_slots(ir, ins, 1);
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (!_PyJitOp_IsFrameSlotLoad(op)) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins && _PyJit_Ops[ir->ins[base].op].new_frame != 0) {
                return 0;
            }
        }
        return 1;
    }
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (op == _PyJIT_OP_own_DrainFence) {
        return 0;
    }
    if ((_PyJit_OpEffectAspects[op] & _PyJIT_EFF_READS_FRAME_SLOTS) == 0) {
        return 0;
    }
    if (ir != NULL) {
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        if (_PyJitOp_IsPureNoReentry(info) &&
            (info->effects & ~_PyJIT_EFFECT_reads) == 0 &&
            !info->frame_args && !info->binds_args && !info->dead_frame)
        {
            const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
            for (int i = 0; i < ins->nargs; i++) {
                if (ptr_may_alias_frame_slots(ir, args[i], 0)) {
                    return 1;
                }
            }
            return 0;
        }
    }
    return 1;
}

int
_PyJitIR_InsMayWriteFrame(const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op)
            ? raw_mem_may_touch_frame_slots(ir, ins, 0) : 0;
    }
    if (_PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (!_PyJitOp_IsFrameSlotWrite(op)) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef base = _PyJitIR_Operands(ir, ins)[0];
            if (base < ir->nins && _PyJit_Ops[ir->ins[base].op].new_frame != 0) {
                return 0;
            }
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->pure || info->effects == 0) {
        return 0;
    }
    if (_PyJitOp_IsLinkWriter(op) &&
        _PyJitOp_IsPureNoReentry(info) &&
        (info->effects & ~_PyJIT_EFFECT_writes) == 0)
    {
        return 0;
    }
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (op == _PyJIT_OP_own_DrainFence) {
        return 0;
    }
    if (_PyJitOp_MayRunPython(info) ||
        (info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame |
                          _PyJIT_EFFECT_releases)) != 0 ||
        info->binds_args || info->dead_frame)
    {
        return 1;
    }
    return (info->effects & _PyJIT_EFFECT_writes) != 0 &&
           _PyJitOp_WritesField(op, _PyJIT_FIELD_Frame_slots);
}

int
_PyJitIR_InsWritesNonFrame(const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_MayInvokeDealloc(ins);
    }
    if (_PyJitOp_MayRelease(op)) {
        return 1;
    }
    if (_PyJitOp_IsTplSlot(op)) {
        return 0;
    }
    if (_PyJitOp_IsRawMem(op)) {
        return _PyJitOp_IsStore(op);
    }
    if (_PyJitOp_IsFieldOp(op)) {
        return _PyJitOp_IsStore(op) && !_PyJitOp_IsFrameSlotWrite(op);
    }
    return (_PyJit_Ops[op].effects & _PyJIT_EFFECT_writes) != 0;
}

int
_PyJitIR_InsWritesRaw(const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    if (_PyJitOp_IsRawMem(op)) {
        if (!_PyJitOp_IsStore(op)) {
            return 0;
        }
        if (ir != NULL && ins->nargs >= 1) {
            _PyJitRef root = _PyJitIR_ObjectRoot(ir, _PyJitIR_Operands(ir, ins)[0]);
            if (root < ir->nins && ir->ins[root].op == _PyJIT_OP_core_Slot) {
                return 0;
            }
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if ((info->effects & _PyJIT_EFFECT_runs_python) != 0) {
        return 1;
    }
    return info->writes_through == 0 &&
           (_PyJitOp_WritesField(op, _PyJIT_FIELD_ByteArray_start) ||
            _PyJitOp_WritesField(op, _PyJIT_FIELD_MemoryView_buf));
}

int
_PyJitIR_IsCurFrameSlotStore(const _PyJitIR *ir, const _PyJitIns *ins,
                             int *out_slot)
{
    if (ir == NULL || ins == NULL ||
        ins->op != _PyJIT_OP_frame_WriteSlot ||
        ins->rep != _PyJIT_REP_NONE ||
        ins->nargs != 2 || ins->imm < 0 ||
        ins->imm >= (int64_t)_PyJIT_SLOTSET_MAX_EXACT)
    {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[0] >= ir->nins || ir->ins[a[0]].op != _PyJIT_OP_core_Frame) {
        return 0;
    }
    if (out_slot != NULL) {
        *out_slot = (int)ins->imm;
    }
    return 1;
}

int
_PyJitIR_IsCurFrameSlotLoad(const _PyJitIR *ir, const _PyJitIns *ins,
                            int *out_slot)
{
    if (ir == NULL || ins == NULL ||
        ins->op != _PyJIT_OP_frame_LoadSlot ||
        ins->nargs != 1 || ins->imm < 0 ||
        ins->imm >= (int64_t)_PyJIT_SLOTSET_MAX_EXACT)
    {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[0] >= ir->nins || ir->ins[a[0]].op != _PyJIT_OP_core_Frame) {
        return 0;
    }
    if (out_slot != NULL) {
        *out_slot = (int)ins->imm;
    }
    return 1;
}

int
_PyJitIR_InsMayObserveFrame(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (ins->snap != _PyJIT_NO_SNAP) {
        return 1;
    }
    return _PyJitIR_InsMayReadFrame(ir, ins);
}

uint8_t
_PyJitIR_InsHeapWrites(const _PyJitIR *ir, const _PyJitIns *ins)
{
    (void)ir;
    uint16_t op = ins->op;
    if (op == _PyJIT_OP_own_Close) {
        return _PyJitClose_ModeMayDealloc(_PyJitClose_Mode(ins))
            ? (uint8_t)_PyJIT_HEAP_ALL
            : (uint8_t)_PyJIT_HEAP_NONE;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        if (!_PyJitOp_IsStore(op) || ins->field >= _PyJIT_FIELD_COUNT) {
            return (uint8_t)_PyJIT_HEAP_NONE;
        }
        return _PyJit_Fields[ins->field].heap_class;
    }
    return _PyJit_Ops[op].writes_heap;
}

_PyJitInsnEffects
_PyJitIR_InsEffects(const _PyJitIR *ir, const _PyJitIns *ins)
{
    uint16_t op = ins->op;
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    uint8_t may_exit = (uint8_t)(ins->snap != _PyJIT_NO_SNAP);
    if (op == _PyJIT_OP_own_DrainFence) {
        /* Hot fallthrough is a read-only eval_breaker check; draining occurs
         * only on the cold guard exit via ins->snap. */
        return (_PyJitInsnEffects){0, 0, 0, may_exit, may_exit};
    }
    if (info->pure || (info->effects == 0 && !info->frame_args &&
                       !info->binds_args && !info->dead_frame &&
                       op != _PyJIT_OP_frame_DrainFinalizers))
    {
        return (_PyJitInsnEffects){0, 0, 0, may_exit, may_exit};
    }

    _PyJitInsnEffects out = {0, 0, 0, may_exit, may_exit};
    uint16_t flags = _PyJIT_IEFF_NONE;

    if (op == _PyJIT_OP_own_Close) {
        JitCloseMode cm = _PyJitClose_Mode(ins);
        out.may_dealloc = (uint8_t)(_PyJitClose_ModeMayDealloc(cm) != 0);
        out.may_drain = (uint8_t)(_PyJitClose_ModeDrains(cm) != 0);
    }
    else {
        out.may_dealloc = (uint8_t)((info->effects & _PyJIT_EFFECT_releases) != 0);
        out.may_drain = (uint8_t)(_PyJitOp_MayRunPython(info) ||
                                  op == _PyJIT_OP_frame_DrainFinalizers);
    }

    if ((info->effects & _PyJIT_EFFECT_raises) != 0) {
        flags |= _PyJIT_IEFF_RAISES;
    }
    if ((info->effects & _PyJIT_EFFECT_allocates) != 0) {
        flags |= _PyJIT_IEFF_ALLOCATES;
    }
    if ((info->effects & (_PyJIT_EFFECT_runs_python |
                          _PyJIT_EFFECT_polls |
                          _PyJIT_EFFECT_switches_frame)) != 0 ||
        out.may_drain || out.may_dealloc)
    {
        flags |= _PyJIT_IEFF_RUNS_PYTHON;
    }
    if (_PyJitIR_InsMayReadFrame(ir, ins)) {
        flags |= _PyJIT_IEFF_READS_FRAME;
        out.observes_frame = 1;
    }
    if (_PyJitIR_InsMayWriteFrame(ir, ins)) {
        flags |= _PyJIT_IEFF_WRITES_FRAME;
    }
    if (_PyJitIR_InsWritesNonFrame(ins)) {
        flags |= _PyJIT_IEFF_WRITES_NON_FRAME;
    }
    if (_PyJitIR_InsWritesRaw(ir, ins)) {
        flags |= _PyJIT_IEFF_WRITES_RAW;
    }

    out.flags = flags;
    return out;
}

void
_PyJitIR_SummarizeIns(const _PyJitIR *ir, const _PyJitIns *ins,
                      JitInsEffects *out)
{
    out->reads = jit_slotset_empty();
    out->writes = jit_slotset_empty();
    _PyJitInsnEffects ie = _PyJitIR_InsEffects(ir, ins);
    int may_write = (ie.flags & _PyJIT_IEFF_WRITES_FRAME) != 0;
    out->flags = ie.flags;
    out->heap_writes = _PyJitIR_InsHeapWrites(ir, ins);
    out->may_exit = ie.may_exit;
    out->observes_frame = ie.observes_frame;
    out->writes_frame = (uint8_t)may_write;
    out->may_dealloc = ie.may_dealloc;
    out->drains_finalizers = ie.may_drain;
    out->may_run_python = (uint8_t)((ie.flags & _PyJIT_IEFF_RUNS_PYTHON) != 0);

    int sl = -1;
    if (ir != NULL && _PyJitIR_IsCurFrameSlotStore(ir, ins, &sl)) {
        jit_slotset_add(&out->writes, jit_slot_from_int(sl));
        if (out->observes_frame) {
            out->reads = jit_slotset_all();
        }
    }
    else if (ins->op == _PyJIT_OP_frame_SlotAddr) {
        out->reads = jit_slotset_all();
        out->writes = jit_slotset_all();
    }
    else if (ins->op == _PyJIT_OP_obj_AddressAt &&
             ins->field == _PyJIT_FIELD_Frame_slots)
    {
        jit_slotset_add_i64(&out->reads, ins->imm);
        jit_slotset_add_i64(&out->writes, ins->imm);
    }
    else {
        if (ir != NULL && _PyJitIR_IsCurFrameSlotLoad(ir, ins, &sl)) {
            if (out->may_exit) {
                out->reads = jit_slotset_all();
            }
            else {
                jit_slotset_add(&out->reads, jit_slot_from_int(sl));
            }
        }
        else if (out->observes_frame) {
            out->reads = jit_slotset_all();
        }
        /* Raw memory stores that may touch frame slots set _PyJIT_IEFF_WRITES_FRAME
         * and saturate out->writes to jit_slotset_all() here, never narrowing. */
        if (may_write) {
            out->writes = jit_slotset_all();
        }
    }
}

const uint16_t _PyJit_RawAliasItemFields[_PyJIT_RAW_ALIAS_ITEM_FIELD_COUNT] = {
    _PyJIT_FIELD_List_items,
    _PyJIT_FIELD_Tuple_items,
    _PyJIT_FIELD_InlineValues_values,
};

static int
is_raw_alias_item_field(uint16_t field)
{
    for (int i = 0; i < _PyJIT_RAW_ALIAS_ITEM_FIELD_COUNT; i++) {
        if (_PyJit_RawAliasItemFields[i] == field) {
            return 1;
        }
    }
    return 0;
}

static int
ranges_may_overlap(int64_t off_a, uint8_t width_a, int64_t off_b, uint8_t width_b)
{
    if (width_a == 0 || width_b == 0) {
        return 1;
    }
    return off_a < off_b + (int64_t)width_b && off_b < off_a + (int64_t)width_a;
}

int
_PyJitIR_InsMayOverwrite(const _PyJitIR *ir, _PyJitRef ref,
                         const _PyJitMemAccess *access)
{
    if (ir == NULL || access == NULL || ref >= ir->nins) {
        return 1;
    }
    const _PyJitIns *ins = &ir->ins[ref];
    if (ins->op == _PyJIT_OP_own_Close && !_PyJitClose_MayInvokeDealloc(ins)) {
        return 0;
    }

    _PyJitMemAccess ma;
    int is_store = _PyJitIR_MemAccess(ir, ref, &ma) && ma.role >= _PyJIT_MEM_STORE;

    if (access->kind == _PyJIT_MEMKIND_FIELD) {
        if (_PyJitField_IsImmutable(access->field)) {
            return 0;
        }
        if (is_store) {
            if (ma.kind == _PyJIT_MEMKIND_FIELD) {
                if (ma.field != access->field) {
                    return 0;
                }
                if (ma.base == access->base) {
                    if (ma.index == _PyJIT_NO_REF && access->index == _PyJIT_NO_REF) {
                        if (ma.width == 0 || access->width == 0) {
                            return ma.offset == access->offset && ma.width == access->width;
                        }
                        return ranges_may_overlap(ma.offset, ma.width,
                                                  access->offset, access->width);
                    }
                    return 1;
                }
                return _PyJitIR_RootsMayAlias(ir, _PyJitIR_ObjectRoot(ir, ma.base),
                                              _PyJitIR_ObjectRoot(ir, access->base));
            }
            /* RAW store vs FIELD access */
            _PyJitRef root = _PyJitIR_ObjectRoot(ir, ma.base);
            if (root < ir->nins && ir->ins[root].op == _PyJIT_OP_core_Slot) {
                return 0;
            }
            if (_PyJitIR_ClassifyRawAccess(ir, &ma, ref) == _PyJIT_RAWMEM_DATA_BUF) {
                return 0;
            }
            if (access->field == _PyJIT_FIELD_Frame_slots) {
                return raw_mem_may_touch_frame_slots(ir, ins, 0);
            }
            return 1;
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        if (!writes_field(info, access->field) ||
            _PyJitOp_SkipsInitField(info, access->field))
        {
            return 0;
        }
        if (info->writes_through) {
            _PyJitRef obj = _PyJitIR_Operands(ir, ins)[info->writes_through - 1];
            return obj == access->base ||
                   _PyJitIR_RootsMayAlias(ir, _PyJitIR_ObjectRoot(ir, obj),
                                          _PyJitIR_ObjectRoot(ir, access->base));
        }
        return 1;
    }

    if (access->kind == _PyJIT_MEMKIND_RAW) {
        if (access->base < ir->nins &&
            ir->ins[access->base].op == _PyJIT_OP_core_Slot)
        {
            if (!is_store || ma.kind != _PyJIT_MEMKIND_RAW) {
                return 0;
            }
            _PyJitRef root = _PyJitIR_ObjectRoot(ir, ma.base);
            if (root != access->base) {
                return 0;
            }
            if (ma.base == access->base) {
                return ranges_may_overlap(ma.offset, ma.width,
                                          access->offset, access->width);
            }
            return 1;
        }
        if (is_store) {
            if (ma.kind == _PyJIT_MEMKIND_RAW) {
                _PyJitRef root = _PyJitIR_ObjectRoot(ir, ma.base);
                if (root < ir->nins && ir->ins[root].op == _PyJIT_OP_core_Slot) {
                    return 0;
                }
                if (ma.base == access->base) {
                    return ranges_may_overlap(ma.offset, ma.width,
                                              access->offset, access->width);
                }
                return 1;
            }
            /* FIELD store vs RAW access: only container item buffers can alias. */
            if (!is_raw_alias_item_field(ma.field)) {
                return 0;
            }
            return _PyJitIR_RootsMayAlias(ir, _PyJitIR_ObjectRoot(ir, ma.base),
                                          _PyJitIR_ObjectRoot(ir, access->base));
        }
        _PyJitInsnEffects ie = _PyJitIR_InsEffects(ir, ins);
        if ((ie.flags & _PyJIT_IEFF_WRITES_RAW) != 0) {
            return 1;
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        for (int i = 0; i < _PyJIT_RAW_ALIAS_ITEM_FIELD_COUNT; i++) {
            uint16_t f = _PyJit_RawAliasItemFields[i];
            if (writes_field(info, f) && !_PyJitOp_SkipsInitField(info, f)) {
                return 1;
            }
        }
        return 0;
    }

    return 1;
}

int
_PyJitIR_MayWrite(const _PyJitIR *ir, uint32_t k, const _PyTraceAccess *a)
{
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op == _PyJIT_OP_own_Close && !_PyJitClose_MayInvokeDealloc(ins)) {
        return 0;
    }
    _PyJitMemAccess ma;
    if (_PyJitIR_MemAccess(ir, (_PyJitRef)k, &ma) && ma.role >= _PyJIT_MEM_STORE) {
        if (ma.kind == _PyJIT_MEMKIND_FIELD) {
            _PyTraceAccess w = _PyJitIR_Access(ir, k);
            return _PyJitIR_MayAlias(ir, &w, a);
        }
        _PyJitRef root = _PyJitIR_ObjectRoot(ir, ma.base);
        if (root < ir->nins && ir->ins[root].op == _PyJIT_OP_core_Slot) {
            return 0;
        }
        if (_PyJitIR_ClassifyRawAccess(ir, &ma, k) == _PyJIT_RAWMEM_DATA_BUF) {
            return 0;
        }
        return 1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (!writes_field(info, a->field) || _PyJitOp_SkipsInitField(info, a->field)) {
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

/* ---- Shared monotone fixed-point dataflow solver ---- */

JitConvergence
_PyJitDataflow_Solve(const JitDataflowSpec *spec, JitBudget *budget)
{
    assert(spec != NULL && spec->sweep != NULL);
    if (budget != NULL) {
        budget->iters_used = 0;
    }
    for (uint32_t iter = 0; iter < spec->max_iters; iter++) {
        if (budget != NULL && !budget->suspended &&
            budget->work_per_iter > 0 && budget->work_left != NULL)
        {
            if ((budget->exhausted != NULL && *budget->exhausted) ||
                *budget->work_left < budget->work_per_iter)
            {
                *budget->work_left = 0;
                if (budget->exhausted != NULL) {
                    *budget->exhausted = 1;
                }
                return jit_convergence(false);
            }
            *budget->work_left -= budget->work_per_iter;
        }
        if (budget != NULL) {
            budget->iters_used = iter + 1u;
        }
        JitDataflowStep step = spec->sweep(spec->ctx, iter);
        if (step == JIT_DF_CONVERGED) {
            return jit_convergence(true);
        }
        if (step == JIT_DF_ABORT) {
            return jit_convergence(false);
        }
    }
    return jit_convergence(false);
}

#endif  /* _PY_JIT_SUPPORTED */
