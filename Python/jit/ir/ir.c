/*
 * Shared SSA IR construction, snapshot/table helpers, generated op/field
 * metadata lookup, flush/restore queries, and IR dumps for Method and Trace
 * pipelines.
 *
 * _PyJitIR_New() allocates the IR state in a _PyJitZone (returning NULL on
 * OOM). On sticky ir->error, capacity overflow, or zone OOM: instruction
 * emission (_PyJitIR_Emit()) sets ir->error and returns _PyJIT_NO_REF;
 * snapshot allocation (_PyJitIR_Snapshot()) sets ir->error and returns
 * _PyJIT_NO_SNAP; and array-growth/table helpers (_PyJitIR_Code(),
 * _PyJitIR_LFrame(), _PyJitIR_CopyFrames(), _PyJitIR_Continue(),
 * _PyJitIR_Elide(), _PyJitIR_Depend()) set ir->error and return -1.
 *
 * Fact propagation, simplification, and structural verification live in
 * ir/facts.c, ir/simplify.c, and ir/verify.c.
 */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_floatobject.h"
#include "pycore_frame.h"
#include "pycore_ir.h"               // _PyIR_CallOperand()
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_list.h"
#include "pycore_long.h"
#include "pycore_object.h"
#include "pycore_pystate.h"
#include "pycore_enumobject.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_rop_rows.h"
#include "jit_facts.h"     // _PyJitFacts_Kind() for dumps
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "pycore_tuple.h"
#include "pycore_value.h"
#include "pycore_rop_leaves.h"      // the rows that the evaluator's leaves define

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

static inline double
_PyTrace_BitsDouble(uint64_t bits)
{
    double d;
    memcpy(&d, &bits, sizeof(d));
    return d;
}

/* The op table, the field table, the calls' evaluation adapters and
 * outcomes (Tools/cases_generator/rop_jit_ops.py) */
#include "generated_jit_ops.c.h"

/* Part word w at its C width: the bits above it are undefined */
static inline uint64_t
part_at_width(uint64_t w, int width, int is_signed)
{
    if (width >= 8) {
        return w;
    }
    int shift = 64 - 8 * width;
    return is_signed ? (uint64_t)((int64_t)(w << shift) >> shift) : (w << shift) >> shift;
}

static int
test_holds(const _PyTraceCTest *t, const uint64_t *parts, int ncase)
{
    uint64_t w = part_at_width(parts[t->part], t->width, t->is_signed);
    int64_t v = t->is_signed ? (int64_t)w : 0;
    switch (t->test) {
        case _PyTRACE_CT_TRUE:
        case _PyTRACE_CT_NONNULL:
        case _PyTRACE_CT_NONZERO:
            return w != 0;
        case _PyTRACE_CT_FALSE:
        case _PyTRACE_CT_NULL:
        case _PyTRACE_CT_ZERO:
            return w == 0;
        case _PyTRACE_CT_NEGATIVE:
            return v < 0;
        case _PyTRACE_CT_POSITIVE:
            return v > 0;
        case _PyTRACE_CT_NONNEGATIVE:
            return v >= 0;
        case _PyTRACE_CT_INDEX:
            return w == part_at_width((uint64_t)ncase, t->width, t->is_signed);
    }
    Py_UNREACHABLE();
}

int
_PyTrace_CallOutcome(int op, const uint64_t *parts, _PyTraceRet *ret)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    assert(info->outcomes != NULL);
    for (int i = 0; i < info->ncases; i++) {
        const _PyTraceCOutcome *o = &info->outcomes[i];
        int holds = 1;
        for (int t = 0; t < o->ntests && holds; t++) {
            holds = test_holds(&o->tests[t], parts, i);
        }
        if (!holds) {
            continue;
        }
        ret->index = i;
        ret->payload = o->payload == _PyTRACE_PART_NONE ? 0 :
            part_at_width(parts[o->payload], o->width, o->is_signed);
        return 0;
    }
    return -1;
}

int
_PyTrace_OpNamed(const char *name)
{
    for (int op = 0; op < _PyJIT_OP_COUNT; op++) {
        if (strcmp(_PyJit_Ops[op].name, name) == 0) {
            return op;
        }
    }
    return -1;
}

int
_PyTrace_FieldNamed(const char *name)
{
    for (int f = 0; f < _PyJIT_FIELD_COUNT; f++) {
        if (strcmp(_PyJit_Fields[f].name, name) == 0) {
            return f;
        }
    }
    return -1;
}

_PyJitIR *
_PyJitIR_New(_PyJitZone *zone, int kernel)
{
    _PyJitIR *ir = _PyJitZone_Alloc(zone, sizeof(_PyJitIR));
    if (ir != NULL) {
        ir->zone = zone;
        ir->kernel = kernel;
        ir->enum_sync_slot = -1;
    }
    return ir;
}

uint8_t
_PyJitIR_DeclaredRep(const _PyJitIR *ir, const _PyJitIns *ins, const _PyJitRef *args)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    uint8_t rep = info->cases[_PyJitIR_Case(ins)];
    if (_PyJitOp_IsFieldOp(ins->op) && ins->field < _PyJIT_FIELD_COUNT) {
        const _PyJitFieldInfo *f = &_PyJit_Fields[ins->field];
        if (_PyJitOp_IsLoad(ins->op)) {
            int member = f->shape != _PyJIT_SHAPE_SCALAR && ins->nargs == 1 && ins->imm < 0;
            rep = member ? _PyJIT_REP_PTR : f->rep;
        }
        else if (ins->op == _PyJIT_OP_obj_StoreField) {
            rep = f->owned ? f->rep : _PyJIT_REP_NONE;
        }
        else {
            rep = _PyJIT_REP_NONE;
        }
    }
    if (rep == _PyJIT_REP_ANY) {
        /* An op of any rep (arith.Add, core.Phi) has its first operand's;
         * a constant without one is an integer */
        rep = ins->nargs > 0 && args[0] < ir->nins ? ir->ins[args[0]].rep
                                                   : _PyJIT_REP_I64;
    }
    return rep;
}

_PyJitRef
_PyJitIR_Emit(_PyJitIR *ir, const _PyJitIns *proto, const _PyJitRef *args)
{
    if (ir->error || (ir->loctab != NULL && _PyJitLocTable_HasError(ir->loctab)) ||
        ir->nins >= _PyJIT_MAX_INS ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->ins, &ir->ins_cap, ir->nins, 1,
                             sizeof(_PyJitIns)) < 0 ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->locs, &ir->locs_cap, ir->nins, 1,
                             sizeof(uint32_t)) < 0 ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->operands, &ir->operands_cap,
                             ir->noperands, proto->nargs, sizeof(_PyJitRef)) < 0)
    {
        ir->error = 1;
        return _PyJIT_NO_REF;
    }
    _PyJitIns ins = *proto;
    if (!ir->unchecked) {
        assert(ins.keeper == _PyJIT_NO_REF || ins.keeper < ir->nins);
        for (int i = 0; i < ins.nargs; i++) {
            assert(args[i] < ir->nins || (ins.op == _PyJIT_OP_core_Phi && i == 1));
        }
        if (!ir->kernel && ir->loctab != NULL) {
            assert(ir->loc != JIT_LOC_NONE && ir->loc < _PyJitLocTable_Count(ir->loctab));
        }
    }
    ins.args = ir->noperands;
    memcpy(&ir->operands[ir->noperands], args, proto->nargs * sizeof(_PyJitRef));
    ir->noperands += proto->nargs;
    if (ins.rep == _PyJIT_REP_NONE && ins.op < _PyJIT_OP_COUNT) {
        ins.rep = _PyJitIR_DeclaredRep(ir, &ins, args);
    }
    ir->ins[ir->nins] = ins;
    ir->locs[ir->nins] = ir->loc;
    ir->epoch++;
    return (_PyJitRef)ir->nins++;
}

_PyJitRef
_PyJitIR_EmitLike(_PyJitIR *out, const _PyJitIR *in, uint32_t k,
                  const _PyJitIns *proto, const _PyJitRef *args)
{
    uint32_t saved_loc = out->loc;
    if (in != NULL && in->locs != NULL && in->nins > 0) {
        uint32_t src_k = k < in->nins ? k : in->nins - 1;
        out->loc = in->locs[src_k];
    }
    _PyJitRef r = _PyJitIR_Emit(out, proto, args);
    out->loc = saved_loc;
    return r;
}

int64_t
_PyJitClose_EncodeImm(JitCloseMode mode, uint8_t type_hint)
{
    assert(type_hint <= _PyJIT_CLOSE_TYPE_UNICODE);
    int64_t imm = ((int64_t)(type_hint & _PyJIT_CLOSE_TYPE_MASK))
                  << _PyJIT_CLOSE_TYPE_SHIFT;
    switch (mode) {
        case JIT_CLOSE_DRAINING:
            return imm;
        case JIT_CLOSE_NODRAIN:
            return imm | _PyJIT_CLOSE_NODRAIN;
        case JIT_CLOSE_SAFE_DEALLOC:
            return imm | _PyJIT_CLOSE_NODRAIN | _PyJIT_CLOSE_SAFE_DEALLOC;
    }
    Py_UNREACHABLE();
}

JitCloseMode
_PyJitClose_Mode(const _PyJitIns *ins)
{
    assert(ins != NULL && ins->op == _PyJIT_OP_own_Close);
    if ((ins->imm & _PyJIT_CLOSE_SAFE_DEALLOC) != 0) {
        assert((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0);
        return JIT_CLOSE_SAFE_DEALLOC;
    }
    if ((ins->imm & _PyJIT_CLOSE_NODRAIN) != 0) {
        return JIT_CLOSE_NODRAIN;
    }
    return JIT_CLOSE_DRAINING;
}

int
_PyJitClose_MayInvokeDealloc(const _PyJitIns *ins)
{
    assert(ins != NULL && ins->op == _PyJIT_OP_own_Close);
    return (ins->imm & _PyJIT_CLOSE_SAFE_DEALLOC) == 0;
}

/* ---- Opaque _PyJitIR span, metadata, and snapshot accessors ---- */

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
static_assert(_Py_IMMORTAL_FLAGS == 1,
              "JIT pointer tagging assumes _Py_IMMORTAL_FLAGS == 1");
#endif

JitInsSpan
_PyJitIR_Span(const _PyJitIR *ir)
{
    if (ir == NULL) {
        return (JitInsSpan){NULL, NULL, 0};
    }
    return (JitInsSpan){ir->ins, ir->operands, ir->nins};
}

const _PyJitRef *
_PyJitIR_Operands(const _PyJitIR *ir, const _PyJitIns *ins)
{
    return &ir->operands[ins->args];
}

void
_PyJitUseIter_Init(JitUseIter *it, const _PyJitIR *ir, uint32_t k)
{
    assert(ir != NULL && k < ir->nins);
    const _PyJitIns *ins = &ir->ins[k];
    *it = (JitUseIter){
        &ir->operands[ins->args], ins->keeper, ins->nargs, 0,
        (uint8_t)(ins->keeper == _PyJIT_NO_REF),
    };
}

void
_PyTraceUses_Ins(_PyTraceUses *it, const _PyJitIR *ir, uint32_t k, unsigned roles)
{
    const _PyJitIns *ins = &ir->ins[k];
    *it = (_PyTraceUses){
        ir, k,
        (roles & _PyTRACE_USES_SNAPSHOT) && ins->snap != _PyJIT_NO_SNAP
            ? &ir->snaps[ins->snap] : NULL,
        (uint8_t)((roles & _PyTRACE_USES_OPERANDS) ? _PyTRACE_USES_STAGE_ARGS
                                                   : _PyTRACE_USES_STAGE_FRAMES),
        0,
    };
}

void
_PyTraceUses_Snap(_PyTraceUses *it, const _PyJitIR *ir, uint16_t snap)
{
    *it = (_PyTraceUses){
        ir, UINT32_MAX, &ir->snaps[snap], _PyTRACE_USES_STAGE_FRAMES, 0
    };
}

static inline int
trace_uses_yield(_PyTraceUse *u, _PyJitRef val, uint8_t role,
                 uint32_t index, int takes)
{
    *u = (_PyTraceUse){val, role, (uint8_t)takes, index};
    _PyTrace_Work.visits++;
    return 1;
}

int
_PyTraceUses_Next(_PyTraceUses *it, _PyTraceUse *u)
{
    const _PyJitIR *ir = it->ir;
    const _PyJitSnap *s = it->snap;
    for (;;) {
        switch (it->stage) {
            case _PyTRACE_USES_STAGE_ARGS: {
                const _PyJitIns *ins = &ir->ins[it->k];
                if (it->i < ins->nargs) {
                    uint32_t i = it->i++;
                    return trace_uses_yield(
                        u, ir->operands[ins->args + i], _PyTRACE_USE_ARG, i,
                        ins->op == _PyJIT_OP_core_Phi ||
                            _PyJitIR_Spends(ir, it->k, (int)i));
                }
                it->stage = _PyTRACE_USES_STAGE_KEEPER;
                continue;
            }
            case _PyTRACE_USES_STAGE_KEEPER: {
                const _PyJitIns *ins = &ir->ins[it->k];
                it->stage = _PyTRACE_USES_STAGE_FRAMES;
                it->i = 0;
                if (ins->keeper != _PyJIT_NO_REF) {
                    return trace_uses_yield(u, ins->keeper, _PyTRACE_USE_KEEPER, 0, 0);
                }
                continue;
            }
            case _PyTRACE_USES_STAGE_FRAMES:
                if (s == NULL) {
                    it->stage = _PyTRACE_USES_STAGE_DONE;
                    return 0;
                }
                while (it->i < s->nframes) {
                    uint32_t i = it->i++;
                    if (ir->frames[s->frames + i].frame != _PyJIT_NO_REF) {
                        return trace_uses_yield(
                            u, ir->frames[s->frames + i].frame,
                            _PyTRACE_USE_FRAME, i, 0);
                    }
                }
                it->stage = _PyTRACE_USES_STAGE_HOMES;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_HOMES:
                if (it->i < s->nhomes) {
                    const _PyJitHome *h = &ir->homes[s->homes + it->i];
                    return trace_uses_yield(
                        u, h->value,
                        h->restore == _PyJIT_RESTORE_KEEP
                            ? _PyTRACE_USE_COMMITTED : _PyTRACE_USE_HOME,
                        it->i++, 0);
                }
                it->stage = _PyTRACE_USES_STAGE_RELEASES;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_RELEASES:
                if (it->i < s->nreleases) {
                    uint32_t i = it->i++;
                    return trace_uses_yield(
                        u, ir->releases[s->releases + i],
                        _PyTRACE_USE_RELEASE, i, 0);
                }
                it->stage = s->kind == _PyJIT_SNAP_CONT
                    ? _PyTRACE_USES_STAGE_PAYLOAD : _PyTRACE_USES_STAGE_DONE;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_PAYLOAD: {
                const _PyTraceCont *c = &ir->conts[s->cont];
                it->stage = _PyTRACE_USES_STAGE_OUT;
                if (c->payload != _PyJIT_NO_REF) {
                    return trace_uses_yield(u, c->payload, _PyTRACE_USE_PAYLOAD, 0, 0);
                }
                continue;
            }
            case _PyTRACE_USES_STAGE_OUT: {
                const _PyTraceCont *c = &ir->conts[s->cont];
                it->stage = _PyTRACE_USES_STAGE_CAPTURES;
                if (c->out != _PyJIT_NO_REF) {
                    return trace_uses_yield(u, c->out, _PyTRACE_USE_OUT, 0, 0);
                }
                continue;
            }
            case _PyTRACE_USES_STAGE_CAPTURES: {
                const _PyTraceCont *c = &ir->conts[s->cont];
                if (it->i < c->nvalues) {
                    uint32_t i = it->i++;
                    return trace_uses_yield(
                        u, ir->cont_values[c->values + i].value,
                        _PyTRACE_USE_CAPTURE, i, 0);
                }
                it->stage = _PyTRACE_USES_STAGE_DONE;
                return 0;
            }
            default:
                return 0;
        }
    }
}

void
_PyJitIR_SetPhiBack(_PyJitIR *ir, uint32_t k, _PyJitRef back)
{
    assert(ir->ins[k].op == _PyJIT_OP_core_Phi);
    ir->operands[ir->ins[k].args + 1] = back;
    ir->epoch++;
}

uint32_t
_PyJitIR_Epoch(const _PyJitIR *ir)
{
    return ir != NULL ? ir->epoch : 0u;
}

uint32_t
_PyJitIR_NIns(const _PyJitIR *ir)
{
    return ir != NULL ? ir->nins : 0;
}

_PyJitZone *
_PyJitIR_Zone(const _PyJitIR *ir)
{
    return ir != NULL ? ir->zone : NULL;
}

int
_PyJitIR_Error(const _PyJitIR *ir)
{
    return ir == NULL || ir->error;
}

void
_PyJitIR_SetError(_PyJitIR *ir)
{
    if (ir != NULL) {
        ir->error = 1;
    }
}

int
_PyJitIR_IsKernel(const _PyJitIR *ir)
{
    return ir != NULL && ir->kernel;
}

int
_PyJitIR_IsPeeled(const _PyJitIR *ir)
{
    return ir != NULL && ir->peeled;
}

void
_PyJitIR_SetPeeled(_PyJitIR *ir, int peeled)
{
    if (ir != NULL) {
        ir->peeled = peeled;
    }
}

int
_PyJitIR_EnumSyncSlot(const _PyJitIR *ir)
{
    return ir != NULL ? (int)ir->enum_sync_slot : -1;
}

void
_PyJitIR_SetEnumSyncSlot(_PyJitIR *ir, int slot)
{
    if (ir != NULL) {
        ir->enum_sync_slot = (int16_t)slot;
    }
}

void
_PyJitIR_SetUnchecked(_PyJitIR *ir, int unchecked)
{
    if (ir != NULL) {
        ir->unchecked = unchecked;
    }
}

JitLocTable *
_PyJitIR_LocTab(const _PyJitIR *ir)
{
    return ir != NULL ? ir->loctab : NULL;
}

void
_PyJitIR_SetLocTab(_PyJitIR *ir, JitLocTable *loctab)
{
    if (ir != NULL) {
        ir->loctab = loctab;
    }
}

JitLocId
_PyJitIR_CurLoc(const _PyJitIR *ir)
{
    return ir != NULL ? ir->loc : JIT_LOC_NONE;
}

void
_PyJitIR_SetCurLoc(_PyJitIR *ir, JitLocId loc)
{
    if (ir != NULL) {
        ir->loc = loc;
    }
}

JitLocId
_PyJitIR_InsLoc(const _PyJitIR *ir, uint32_t k)
{
    if (ir == NULL || ir->locs == NULL || k >= ir->nins) {
        return JIT_LOC_NONE;
    }
    return ir->locs[k];
}

void
_PyJitIR_SetInsLoc(_PyJitIR *ir, uint32_t k, JitLocId loc)
{
    if (ir != NULL && ir->locs != NULL && k < ir->nins) {
        ir->locs[k] = loc;
    }
}

int
_PyJitIR_HasLocs(const _PyJitIR *ir)
{
    return ir != NULL && ir->locs != NULL;
}

uint32_t
_PyJitIR_NSnaps(const _PyJitIR *ir)
{
    return ir != NULL ? ir->nsnaps : 0;
}

const _PyJitSnap *
_PyJitIR_Snap(const _PyJitIR *ir, uint16_t snap)
{
    assert(ir != NULL && snap < ir->nsnaps);
    return &ir->snaps[snap];
}

_PyJitSnap *
_PyJitIR_SnapMut(_PyJitIR *ir, uint16_t snap)
{
    assert(ir != NULL && snap < ir->nsnaps);
    return &ir->snaps[snap];
}

const _PyJitSnapFrame *
_PyJitIR_SnapFrames(const _PyJitIR *ir, uint16_t snap)
{
    assert(ir != NULL && snap < ir->nsnaps);
    return &ir->frames[ir->snaps[snap].frames];
}

const _PyJitHome *
_PyJitIR_SnapHomes(const _PyJitIR *ir, uint16_t snap)
{
    assert(ir != NULL && snap < ir->nsnaps);
    return &ir->homes[ir->snaps[snap].homes];
}

const _PyTraceCont *
_PyJitIR_SnapCont(const _PyJitIR *ir, uint16_t snap)
{
    assert(ir != NULL && snap < ir->nsnaps);
    return &ir->conts[ir->snaps[snap].cont];
}

const _PyTraceContValue *
_PyJitIR_ContValues(const _PyJitIR *ir, const _PyTraceCont *ct)
{
    assert(ir != NULL && ct != NULL);
    return &ir->cont_values[ct->values];
}

uint32_t
_PyJitIR_NHomes(const _PyJitIR *ir)
{
    return ir != NULL ? ir->nhomes : 0;
}

uint32_t
_PyJitIR_NReleases(const _PyJitIR *ir)
{
    return ir != NULL ? ir->nreleases : 0;
}

const _PyJitHome *
_PyJitIR_Homes(const _PyJitIR *ir, uint32_t *out_n)
{
    if (out_n != NULL) {
        *out_n = ir != NULL ? ir->nhomes : 0;
    }
    return ir != NULL ? ir->homes : NULL;
}

int
_PyJitIR_SetSnapHomes(_PyJitIR *ir, uint16_t snap,
                      const _PyJitHome *homes, uint32_t nhomes)
{
    if (ir == NULL || snap >= ir->nsnaps) {
        return -1;
    }
    if (nhomes == 0) {
        ir->snaps[snap].homes = ir->nhomes;
        ir->snaps[snap].nhomes = 0;
        return 0;
    }
    if (_PyJitZone_Reserve(ir->zone, (void **)&ir->homes, &ir->homes_cap,
                           ir->nhomes, nhomes, sizeof(_PyJitHome)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    uint32_t start = ir->nhomes;
    memcpy(&ir->homes[start], homes, (size_t)nhomes * sizeof(_PyJitHome));
    ir->snaps[snap].homes = start;
    ir->snaps[snap].nhomes = nhomes;
    ir->nhomes = start + nhomes;
    return 0;
}

int
_PyJitIR_AppendSnapHome(_PyJitIR *ir, uint16_t snap, _PyJitHome home)
{
    if (ir == NULL || snap >= ir->nsnaps) {
        return -1;
    }
    _PyJitSnap *s = &ir->snaps[snap];
    uint32_t add = s->nhomes + 1;
    if (_PyJitZone_Reserve(ir->zone, (void **)&ir->homes, &ir->homes_cap,
                           ir->nhomes, add, sizeof(_PyJitHome)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    uint32_t dst_off = ir->nhomes;
    if (s->nhomes > 0) {
        memcpy(&ir->homes[dst_off], &ir->homes[s->homes],
               (size_t)s->nhomes * sizeof(_PyJitHome));
    }
    ir->homes[dst_off + s->nhomes] = home;
    s->homes = dst_off;
    s->nhomes = add;
    ir->nhomes = dst_off + add;
    return 0;
}

void
_PyJitIR_SetHomeValue(_PyJitIR *ir, uint32_t home_idx, _PyJitRef value)
{
    assert(ir != NULL && home_idx < ir->nhomes);
    ir->homes[home_idx].value = value;
}

void
_PyJitIR_SetSnapRaiseEntry(_PyJitIR *ir, uint16_t snap, uint32_t raise_entry)
{
    assert(ir != NULL && snap < ir->nsnaps);
    ir->snaps[snap].raise_entry = raise_entry;
}

uint16_t
_PyJitIR_CloneSnapRemapped(_PyJitIR *out, const _PyJitIR *in, uint16_t snap,
                           const _PyJitRef *val_map, uint32_t val_map_n)
{
    if (out == NULL || in == NULL || snap >= in->nsnaps) {
        return _PyJIT_NO_SNAP;
    }
    const _PyJitSnap *s = &in->snaps[snap];
    uint16_t to_snap = _PyJitIR_SnapshotEx(
        out, s->kind, s->word, s->raise_entry,
        &in->frames[s->frames], s->nframes,
        &in->homes[s->homes], s->nhomes,
        _PyJitIR_SnapReleases(in, snap));
    if (to_snap == _PyJIT_NO_SNAP) {
        return _PyJIT_NO_SNAP;
    }
    if (s->kind == _PyJIT_SNAP_CONT) {
        const _PyTraceCont *ct = &in->conts[s->cont];
        if (_PyJitIR_Continue(out, to_snap, ct, &in->cont_values[ct->values],
                              ct->nvalues) < 0)
        {
            return _PyJIT_NO_SNAP;
        }
    }
    _PyTraceUsesMut it;
    _PyTraceUseMut u;
    _PyTraceUsesMut_Snap(&it, out, to_snap);
    while (_PyTraceUsesMut_Next(&it, &u)) {
        if (u.value < val_map_n) {
            *u.at = val_map[u.value];
        }
    }
    const _PyJitSnap *ns = &out->snaps[to_snap];
    for (uint32_t h = 0; h < ns->nhomes; h++) {
        _PyJitHome *home = &out->homes[ns->homes + h];
        if (home->restore != _PyJIT_RESTORE_KEEP &&
            home->value < out->nins &&
            !(home->restore == _PyJIT_RESTORE_DUP &&
              out->ins[home->value].rep == _PyJIT_REP_WORD &&
              out->ins[home->value].own == _PyJIT_OWN_OWNED))
        {
            home->restore = _PyJitIR_RestoreOf(out, home->value);
        }
    }
    return to_snap;
}

int
_PyJitIR_CopySnaps(_PyJitIR *dst, const _PyJitIR *src,
                   int include_homes_and_releases)
{
    if (dst == NULL || src == NULL) {
        return -1;
    }
    if (src->nsnaps > 0) {
        dst->snaps = _PyJitZone_Alloc(dst->zone, (size_t)src->nsnaps * sizeof(_PyJitSnap));
        if (dst->snaps == NULL) {
            dst->error = 1;
            return -1;
        }
        memcpy(dst->snaps, src->snaps, (size_t)src->nsnaps * sizeof(_PyJitSnap));
        dst->nsnaps = src->nsnaps;
        dst->snaps_cap = src->nsnaps;
    }
    else {
        dst->snaps = NULL;
        dst->nsnaps = 0;
        dst->snaps_cap = 0;
    }
    if (src->nframes > 0) {
        dst->frames = _PyJitZone_Alloc(dst->zone, (size_t)src->nframes * sizeof(_PyJitSnapFrame));
        if (dst->frames == NULL) {
            dst->error = 1;
            return -1;
        }
        memcpy(dst->frames, src->frames, (size_t)src->nframes * sizeof(_PyJitSnapFrame));
        dst->nframes = src->nframes;
        dst->frames_cap = src->nframes;
    }
    else {
        dst->frames = NULL;
        dst->nframes = 0;
        dst->frames_cap = 0;
    }
    if (include_homes_and_releases) {
        if (src->nhomes > 0) {
            dst->homes = _PyJitZone_Alloc(dst->zone, (size_t)src->nhomes * sizeof(_PyJitHome));
            if (dst->homes == NULL) {
                dst->error = 1;
                return -1;
            }
            memcpy(dst->homes, src->homes, (size_t)src->nhomes * sizeof(_PyJitHome));
            dst->nhomes = src->nhomes;
            dst->homes_cap = src->nhomes;
        }
        if (src->nreleases > 0) {
            dst->releases = _PyJitZone_Alloc(dst->zone, (size_t)src->nreleases * sizeof(_PyJitRef));
            if (dst->releases == NULL) {
                dst->error = 1;
                return -1;
            }
            memcpy(dst->releases, src->releases, (size_t)src->nreleases * sizeof(_PyJitRef));
            dst->nreleases = src->nreleases;
            dst->releases_cap = src->nreleases;
        }
    }
    return 0;
}

void
_PyJitIR_RemoveSnap(_PyJitIR *ir, uint16_t snap)
{
    if (ir == NULL || snap >= ir->nsnaps) {
        return;
    }
    for (uint32_t g = snap; g + 1u < ir->nsnaps; g++) {
        ir->snaps[g] = ir->snaps[g + 1u];
    }
    ir->nsnaps--;
    ir->epoch++;
}

void
_PyJitIR_CompactGuardSnaps(_PyJitIR *ir, uint32_t keep_nins,
                           uint16_t *out_new_ng, uint16_t *out_remap)
{
    assert(ir != NULL && keep_nins <= ir->nins);
    uint32_t old_ng = ir->nsnaps;
    _PyJitSnap *old_snaps = NULL;
    if (old_ng > 0) {
        old_snaps = _PyJitZone_Alloc(ir->zone, (size_t)old_ng * sizeof(_PyJitSnap));
        if (old_snaps == NULL) {
            ir->error = 1;
            for (uint32_t k = 0; k < keep_nins; k++) {
                ir->ins[k].snap = _PyJIT_NO_SNAP;
            }
            ir->nsnaps = 0;
            ir->nins = keep_nins;
            ir->epoch++;
            if (out_new_ng != NULL) {
                *out_new_ng = 0;
            }
            return;
        }
        memcpy(old_snaps, ir->snaps, (size_t)old_ng * sizeof(_PyJitSnap));
    }
    uint16_t new_ng = 0;
    for (uint32_t k = 0; k < keep_nins; k++) {
        uint16_t s = ir->ins[k].snap;
        if (s != _PyJIT_NO_SNAP && s < old_ng) {
            ir->snaps[new_ng] = old_snaps[s];
            if (out_remap != NULL) {
                out_remap[new_ng] = s;
            }
            ir->ins[k].snap = new_ng++;
        }
    }
    ir->nsnaps = new_ng;
    ir->nins = keep_nins;
    ir->epoch++;
    if (out_new_ng != NULL) {
        *out_new_ng = new_ng;
    }
}

void
_PyJitIR_RemapGuardSnaps(_PyJitIR *ir, const uint16_t *remap,
                         uint16_t remap_len, uint16_t new_n)
{
    if (ir == NULL) {
        return;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t s = ir->ins[k].snap;
        if (s != _PyJIT_NO_SNAP && s < remap_len && remap[s] != _PyJIT_NO_SNAP) {
            ir->ins[k].snap = remap[s];
        }
    }
    uint32_t limit = remap_len < ir->nsnaps ? remap_len : ir->nsnaps;
    for (uint32_t i = 0; i < limit; i++) {
        if (remap[i] != _PyJIT_NO_SNAP && remap[i] != i) {
            ir->snaps[remap[i]] = ir->snaps[i];
        }
    }
    ir->nsnaps = new_n;
    ir->epoch++;
}

void
_PyJitIR_Truncate(_PyJitIR *ir, uint32_t new_nins)
{
    assert(ir != NULL && new_nins <= ir->nins);
    if (new_nins != ir->nins) {
        ir->nins = new_nins;
        ir->epoch++;
    }
}

void
_PyJitIR_RemapTplSlots(_PyJitIR *ir, const int16_t *remap, uint32_t remap_len)
{
    if (ir == NULL || remap == NULL) {
        return;
    }
    int changed = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t op = ir->ins[k].op;
        if (op == _PyJIT_OP_tpl_Store || op == _PyJIT_OP_tpl_Load) {
            int16_t s = (int16_t)ir->ins[k].imm;
            if (s >= 0 && (uint32_t)s < remap_len && remap[s] >= 0 &&
                remap[s] != s)
            {
                ir->ins[k].imm = remap[s];
                changed = 1;
            }
        }
    }
    if (changed) {
        ir->epoch++;
    }
}

void
_PyJitIR_SetInsOwn(_PyJitIR *ir, uint32_t k, uint8_t own, _PyJitRef keeper)
{
    assert(ir != NULL && k < ir->nins);
    ir->ins[k].own = own;
    ir->ins[k].keeper = keeper;
    ir->epoch++;
}

uint32_t
_PyJitIR_NLFrames(const _PyJitIR *ir)
{
    return ir != NULL ? ir->nlframes : 0;
}

const _PyTraceLFrame *
_PyJitIR_LFrameAt(const _PyJitIR *ir, uint16_t lf)
{
    assert(ir != NULL && lf < ir->nlframes);
    return &ir->lframes[lf];
}

uint32_t
_PyJitIR_NCodes(const _PyJitIR *ir)
{
    return ir != NULL ? ir->ncodes : 0;
}

void *
_PyJitIR_CodeAt(const _PyJitIR *ir, uint16_t idx)
{
    assert(ir != NULL && idx < ir->ncodes);
    return ir->codes[idx];
}

_PyTraceOptStats *
_PyJitIR_Opt(const _PyJitIR *ir)
{
    return ir != NULL ? ir->opt : NULL;
}

void
_PyJitIR_SetOpt(_PyJitIR *ir, _PyTraceOptStats *opt)
{
    if (ir != NULL) {
        ir->opt = opt;
    }
}

void
_PyJitIR_SetCallees(_PyJitIR *ir, _PyFbCall *callees, uint32_t ncallees)
{
    if (ir != NULL) {
        ir->callees = callees;
        ir->ncallees = ncallees;
    }
}

const _PyTraceElided *
_PyJitIR_Elided(const _PyJitIR *ir, uint32_t *out_n)
{
    if (out_n != NULL) {
        *out_n = ir != NULL ? ir->nelided : 0;
    }
    return ir != NULL ? ir->elided : NULL;
}

int
_PyJitIR_AddElidedAt(_PyJitIR *ir, uint32_t at, _PyJitRef cond, uint8_t want)
{
    if (ir == NULL || ir->error) {
        return -1;
    }
    if (_PyJitZone_Reserve(ir->zone, (void **)&ir->elided, &ir->elided_cap,
                           ir->nelided, 1, sizeof(_PyTraceElided)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    ir->elided[ir->nelided++] = (_PyTraceElided){at, cond, want};
    return 0;
}

void
_PyJitIR_FilterElided(
    _PyJitIR *ir,
    int (*keep_fn)(const _PyJitIR *ir, const _PyTraceElided *e, void *ctx),
    void *ctx)
{
    if (ir == NULL || keep_fn == NULL || ir->nelided == 0) {
        return;
    }
    uint32_t dst = 0;
    for (uint32_t i = 0; i < ir->nelided; i++) {
        if (keep_fn(ir, &ir->elided[i], ctx)) {
            ir->elided[dst++] = ir->elided[i];
        }
    }
    ir->nelided = dst;
}

const _PyTraceDep *
_PyJitIR_Deps(const _PyJitIR *ir, uint32_t *out_n)
{
    if (out_n != NULL) {
        *out_n = ir != NULL ? ir->ndeps : 0;
    }
    return ir != NULL ? ir->deps : NULL;
}

void
_PyJitIR_FixupTestSnaps(_PyJitIR *ir, _PyJitRef root_frame)
{
    if (ir == NULL) {
        return;
    }
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        _PyJitSnap *s = &ir->snaps[i];
        if (s->nframes > 0 && ir->frames[s->frames].frame == _PyJIT_NO_REF) {
            if (root_frame == _PyJIT_NO_REF) {
                s->nframes = 0;
            }
            else {
                ir->frames[s->frames].frame = root_frame;
            }
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            _PyJitHome *home = &ir->homes[s->homes + h];
            if (home->restore == 0xFF) {
                home->restore = home->value < ir->nins
                    ? _PyJitIR_RestoreOf(ir, home->value)
                    : _PyJIT_RESTORE_STORE;
            }
        }
    }
}

void
_PyJitIR_SetCloseMode(_PyJitIR *ir, uint32_t k, JitCloseMode mode)
{
    assert(ir != NULL && k < ir->nins);
    _PyJitIns *ins = &ir->ins[k];
    assert(ins->op == _PyJIT_OP_own_Close);
    uint8_t type_hint = _PyJitClose_TypeHint(ins->imm);
    ins->imm = _PyJitClose_EncodeImm(mode, type_hint);
    ir->epoch++;
}

void
_PyJitIR_SetCloseTypeHint(_PyJitIR *ir, uint32_t k, uint8_t type_hint)
{
    assert(ir != NULL && k < ir->nins);
    _PyJitIns *ins = &ir->ins[k];
    assert(ins->op == _PyJIT_OP_own_Close);
    JitCloseMode mode = _PyJitClose_Mode(ins);
    ins->imm = _PyJitClose_EncodeImm(mode, type_hint);
    ir->epoch++;
}

static int
release_contains(const _PyJitRef *buf, uint32_t n, _PyJitRef v)
{
    for (uint32_t i = 0; i < n; i++) {
        if (buf[i] == v) {
            return 1;
        }
    }
    return 0;
}

uint16_t
_PyJitIR_SnapshotEx(_PyJitIR *ir, _PyJitSnapKind kind, uint32_t word,
                    uint32_t raise_entry, const _PyJitSnapFrame *frames, uint32_t nframes,
                    const _PyJitHome *homes, uint32_t nhomes,
                    JitReleaseList rel)
{
    if (ir->error || ir->nsnaps >= _PyJIT_NO_SNAP ||
        rel.npre > UINT32_MAX - rel.npost)
    {
        ir->error = 1;
        return _PyJIT_NO_SNAP;
    }
    uint32_t max_rel = rel.npre + rel.npost;
    if (_PyJitZone_Reserve(ir->zone, (void **)&ir->snaps, &ir->snaps_cap, ir->nsnaps, 1,
                           sizeof(_PyJitSnap)) < 0 ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->frames, &ir->frames_cap, ir->nframes,
                           nframes, sizeof(_PyJitSnapFrame)) < 0 ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->homes, &ir->homes_cap, ir->nhomes,
                           nhomes, sizeof(_PyJitHome)) < 0 ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->releases, &ir->releases_cap,
                           ir->nreleases, max_rel, sizeof(_PyJitRef)) < 0)
    {
        ir->error = 1;
        return _PyJIT_NO_SNAP;
    }
    uint32_t rel_start = ir->nreleases;
    _PyJitRef *dst = &ir->releases[rel_start];
    uint32_t ntotal = 0;
    for (uint32_t i = 0; i < rel.npre; i++) {
        _PyJitRef v = rel.pre[i];
        if (!release_contains(dst, ntotal, v)) {
            dst[ntotal++] = v;
        }
    }
    if (ntotal > UINT16_MAX) {
        ir->error = 1;
        return _PyJIT_NO_SNAP;
    }
    uint16_t npre = (uint16_t)ntotal;
    for (uint32_t i = 0; i < rel.npost; i++) {
        _PyJitRef v = rel.post[i];
        if (!release_contains(dst, ntotal, v)) {
            dst[ntotal++] = v;
        }
    }
    ir->snaps[ir->nsnaps] = (_PyJitSnap){
        .kind = (uint8_t)kind,
        .npre_releases = npre,
        .word = word,
        .raise_entry = raise_entry,
        .frames = ir->nframes,
        .nframes = nframes,
        .homes = ir->nhomes,
        .nhomes = nhomes,
        .releases = rel_start,
        .nreleases = ntotal,
    };
    if (nframes > 0) {
        memcpy(&ir->frames[ir->nframes], frames, nframes * sizeof(_PyJitSnapFrame));
        ir->nframes += nframes;
    }
    if (nhomes > 0) {
        memcpy(&ir->homes[ir->nhomes], homes, nhomes * sizeof(_PyJitHome));
        ir->nhomes += nhomes;
    }
    ir->nreleases += ntotal;
    return (uint16_t)ir->nsnaps++;
}

JitReleaseList
_PyJitIR_SnapReleases(const _PyJitIR *ir, uint16_t snap)
{
    assert(ir != NULL && snap < ir->nsnaps);
    const _PyJitSnap *s = &ir->snaps[snap];
    assert(s->npre_releases <= s->nreleases);
    const _PyJitRef *base = &ir->releases[s->releases];
    return (JitReleaseList){
        .pre = base,
        .npre = s->npre_releases,
        .post = base + s->npre_releases,
        .npost = s->nreleases - s->npre_releases,
    };
}

uint16_t
_PyJitIR_Snapshot(_PyJitIR *ir, _PyJitSnapKind kind, uint32_t word,
                    uint32_t raise_entry, const _PyJitSnapFrame *frames, uint32_t nframes,
                    const _PyJitHome *homes, uint32_t nhomes,
                    const _PyJitRef *releases, uint32_t nreleases)
{
    JitReleaseList rel = {
        .pre = NULL,
        .npre = 0,
        .post = releases,
        .npost = nreleases,
    };
    return _PyJitIR_SnapshotEx(ir, kind, word, raise_entry,
                               frames, nframes, homes, nhomes, rel);
}

int
_PyJitIR_Code(_PyJitIR *ir, void *code)
{
    for (uint32_t i = 0; i < ir->ncodes; i++) {
        if (ir->codes[i] == code) {
            return (int)i;
        }
    }
    if (ir->error || _PyJitZone_Reserve(ir->zone, (void **)&ir->codes, &ir->codes_cap,
                                          ir->ncodes, 1, sizeof(void *)) < 0) {
        ir->error = 1;
        return -1;
    }
    ir->codes[ir->ncodes] = code;
    return (int)ir->ncodes++;
}

int
_PyJitIR_LFrame(_PyJitIR *ir, const _PyTraceLFrame *lf)
{
    if (ir->error || ir->nlframes >= _PyTRACE_NO_LFRAME ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->lframes, &ir->lframes_cap,
                             ir->nlframes, 1, sizeof(_PyTraceLFrame)) < 0) {
        ir->error = 1;
        return -1;
    }
    ir->lframes[ir->nlframes] = *lf;
    return (int)ir->nlframes++;
}

int
_PyJitIR_CopyFrames(_PyJitIR *out, const _PyJitIR *ir)
{
    assert(out->ncodes == 0 && out->nlframes == 0);
    for (uint32_t i = 0; i < ir->ncodes; i++) {
        if (_PyJitIR_Code(out, ir->codes[i]) < 0) {
            return -1;
        }
    }
    for (uint32_t i = 0; i < ir->nlframes; i++) {
        if (_PyJitIR_LFrame(out, &ir->lframes[i]) < 0) {
            return -1;
        }
    }
    out->callees = ir->callees;
    out->ncallees = ir->ncallees;
    return 0;
}

int
_PyJitIR_InCallWindow(const _PyIRWord *head, int slot)
{
    if (slot == (int)IR_B(head[0])) {
        return 1;
    }
    int n = _PyIR_CallSlotOperands(head[0]);
    for (int i = 0; i < n; i++) {
        if (_PyIR_CallOperand(head, i) == slot) {
            return 1;
        }
    }
    return 0;
}

int
_PyJitIR_FlushStores(const _PyJitIR *ir, int kind, const _PyJitSnap *s,
                       const _PyJitHome *home)
{
    if (home->restore == _PyJIT_RESTORE_KEEP) {
        return 0;
    }
    if (kind == _PyTRACE_FLUSH_ALL) {
        return 1;
    }
    if (home->frame + 1u != s->nframes) {
        return 0;
    }
    if (kind == _PyTRACE_FLUSH_FRAME) {
        return 1;
    }
    const _PyJitSnapFrame *f = &ir->frames[s->frames + home->frame];
    PyCodeObject *code = (PyCodeObject *)ir->codes[ir->lframes[f->lframe].code];
    return _PyJitIR_InCallWindow(&code->_co_exec->words[f->word], home->slot);
}

uint8_t
_PyJitIR_RestoreOf(const _PyJitIR *ir, _PyJitRef v)
{
    const _PyJitIns *ins = &ir->ins[v];
    switch (ins->rep) {
        case _PyJIT_REP_SCALED:
            return _PyJIT_RESTORE_INT;
        case _PyJIT_REP_SIZE:
            return _PyJIT_RESTORE_INDEX;
        case _PyJIT_REP_BOOL:
            return _PyJIT_RESTORE_BOOL;
        case _PyJIT_REP_F64:
            return _PyJIT_RESTORE_DOUBLE;
    }
    return ins->own == _PyJIT_OWN_BORROWED ? _PyJIT_RESTORE_DUP : _PyJIT_RESTORE_STORE;
}

/* The unboxed reps (jit.md 4.6): the box rows are the reps' words as the
 * exit's restore actions make them (_PyTrace_Exit's home_word) */
static const _PyJitRepInfo rep_infos[] = {
    {_PyJIT_REP_SCALED, _PyJIT_RESTORE_INT, _PyJIT_OP_val_FromIntScaled,
     _PyJIT_OP_val_IntScaled, _PyJIT_KIND_INT},
    {_PyJIT_REP_F64, _PyJIT_RESTORE_DOUBLE, _PyJIT_OP_val_DoubleWord,
     _PyJIT_OP_val_AsDouble, _PyJIT_KIND_FLOAT},
    {_PyJIT_REP_SIZE, _PyJIT_RESTORE_INDEX, _PyJIT_OP_val_TagIndex,
     _PyJIT_OP_val_UntagIndex, _PyJIT_KIND_INDEX},
};

const _PyJitRepInfo *
_PyJitIR_RepInfo(uint8_t rep)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(rep_infos); i++) {
        if (rep_infos[i].rep == rep) {
            return &rep_infos[i];
        }
    }
    return NULL;
}

const _PyJitRepInfo *
_PyJitIR_RepOfKind(int kind)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(rep_infos); i++) {
        if (rep_infos[i].kind == kind) {
            return &rep_infos[i];
        }
    }
    return NULL;
}

_PyJitRef
_PyJitIR_Unboxed(const _PyJitIR *ir, _PyJitRef w)
{
    if (w >= ir->nins) {
        return _PyJIT_NO_REF;
    }
    const _PyJitIns *made = &ir->ins[w];
    for (size_t r = 0; r < Py_ARRAY_LENGTH(rep_infos); r++) {
        for (int i = 0; i < _PyTRACE_NIDENTITIES; i++) {
            if (_PyTrace_Identities[i].op == rep_infos[r].unbox &&
                made->op == _PyTrace_Identities[i].of &&
                (_PyTrace_Identities[i].ncase == 0xFF ||
                 made->imm == _PyTrace_Identities[i].ncase)) {
                return _PyJitIR_Operands(ir, made)[0];
            }
        }
    }
    return _PyJIT_NO_REF;
}

int
_PyJitIR_Continue(_PyJitIR *ir, uint16_t snap, const _PyTraceCont *cont,
                    const _PyTraceContValue *values, uint32_t nvalues)
{
    if (ir->error || snap >= ir->nsnaps ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->conts, &ir->conts_cap, ir->nconts, 1,
                             sizeof(_PyTraceCont)) < 0 ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->cont_values, &ir->cont_values_cap,
                             ir->ncont_values, nvalues,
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
    ir->snaps[snap].kind = _PyJIT_SNAP_CONT;
    ir->snaps[snap].cont = ir->nconts++;
    return 0;
}

_PyTraceWork _PyTrace_Work;

int
_PyJitIR_Elide(_PyJitIR *ir, _PyJitRef cond, int want)
{
    if (ir->error ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->elided, &ir->elided_cap, ir->nelided, 1,
             sizeof(_PyTraceElided)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    ir->elided[ir->nelided++] = (_PyTraceElided){ir->nins, cond, (uint8_t)(want != 0)};
    return 0;
}

int
_PyJitIR_Depend(_PyJitIR *ir, uint32_t at, _PyJitRef by, int want)
{
    if (ir->error ||
        _PyJitZone_Reserve(ir->zone, (void **)&ir->deps, &ir->deps_cap, ir->ndeps, 1,
             sizeof(_PyTraceDep)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    ir->deps[ir->ndeps++] = (_PyTraceDep){at, by, (uint8_t)(want != 0)};
    return 0;
}

void
_PyJitIR_Count(const _PyJitIR *ir, _PyTraceCounts *counts)
{
    memset(counts, 0, sizeof(*counts));
    counts->instructions = ir->nins;
    counts->snapshots = ir->nsnaps;
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t op = ir->ins[k].op;
        counts->guards += _PyJitOp_IsGuard(op);
        counts->loads += _PyJitOp_IsHeapLoad(op);
        counts->refcounts += _PyJitOp_IsRc(op);
    }
}

/* ---- Dumps ---- */

int
_PyJitIR_WriteInsEx(FILE *out, const _PyJitIR *ir, const _PyJitFacts *facts,
                      uint32_t k, int verbose)
{
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (ins->rep == _PyJIT_REP_NONE) {
        if (fputs(info->name, out) == EOF) {
            return -1;
        }
    }
    else {
        if (fprintf(out, "%%%u = %s", (unsigned)k, info->name) < 0) {
            return -1;
        }
    }
    int is_slot_op = _PyJitOp_IsFrameSlotOp(ins->op);
    int slot_inline = is_slot_op && ins->nargs == info->nargs && ins->imm >= 0;
    if (slot_inline) {
        if (fprintf(out, "[%lld]", (long long)ins->imm) < 0) {
            return -1;
        }
    }
    else if (_PyJitOp_IsFieldOp(ins->op) && !is_slot_op) {
        if (fprintf(out, " %s", _PyJit_Fields[ins->field].name) < 0) {
            return -1;
        }
    }
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    for (int i = 0; i < ins->nargs; i++) {
        if (fprintf(out, i ? ", %%%u" : " %%%u", (unsigned)args[i]) < 0) {
            return -1;
        }
    }
    int print_imm = !slot_inline &&
        (_PyJitOp_HasImm(ins->op) ||
         (ins->imm != 0 && ins->op != _PyJIT_OP_core_Guard));
    if (print_imm && _PyJitOp_IsFieldOp(ins->op) &&
        _PyJit_Fields[ins->field].shape == _PyJIT_SHAPE_SCALAR) {
        print_imm = 0;
    }
    if (print_imm && fprintf(out, " #%lld", (long long)ins->imm) < 0) {
        return -1;
    }
    /* A loop-carried value's kind at the loop's head and its ownership,
     * which the backedge's guards and the optimizer's elisions rest on */
    if (ins->op == _PyJIT_OP_core_Phi && ins->rep == _PyJIT_REP_WORD) {
        static const char *const kinds[] = {"any", "int", "float", "index", "object", "immortal"};
        static const char *const owns[] = {"", "owned", "borrowed", "uncounted"};
        int kind = facts == NULL ? _PyJIT_KIND_ANY : _PyJitFacts_Kind(facts, k, k + 1);
        if (fprintf(out, " : %s %s", kinds[kind % 6], owns[ins->own % 4]) < 0) {
            return -1;
        }
        if (ins->keeper != _PyJIT_NO_REF &&
            fprintf(out, "(k=%%%u)", (unsigned)ins->keeper) < 0) {
            return -1;
        }
    }
    else if (ins->op == _PyJIT_OP_core_Phi) {
        static const char *const reps[] = {
            [_PyJIT_REP_SCALED] = "scaled", [_PyJIT_REP_F64] = "f64",
            [_PyJIT_REP_SIZE] = "size", [_PyJIT_REP_BOOL] = "bool",
            [_PyJIT_REP_I64] = "i64", [_PyJIT_REP_PTR] = "ptr"};
        const char *rep = ins->rep < Py_ARRAY_LENGTH(reps) ? reps[ins->rep] : NULL;
        if (fprintf(out, " : %s", rep != NULL ? rep : "?") < 0) {
            return -1;
        }
    }
    else if (verbose && (ins->own != _PyJIT_OWN_NONE || ins->keeper != _PyJIT_NO_REF)) {
        static const char *const own_tag[] = {"", "O", "B", "U"};
        const char *tag = ins->own < Py_ARRAY_LENGTH(own_tag) ? own_tag[ins->own] : "?";
        if (ins->keeper != _PyJIT_NO_REF) {
            if (fprintf(out, " :%s(k=%%%u)", tag, (unsigned)ins->keeper) < 0) {
                return -1;
            }
        }
        else if (fprintf(out, " :%s", tag) < 0) {
            return -1;
        }
    }
    if (ins->snap != _PyJIT_NO_SNAP) {
        const _PyJitSnap *s = &ir->snaps[ins->snap];
        static const char *const kinds[] = {"before", "at", "raise", "cont", "complete"};
        if (fprintf(out, " [%s w%u", kinds[s->kind % 5], (unsigned)s->word) < 0) {
            return -1;
        }
        /* The frames past the root: f<i>:%frame@w<word>, or a virtual
         * frame's f<i>:virtual@w<word>; a home of frame i > 0 is
         * f<i>.s<slot>, a virtual frame's function f<i>.fn, and a committed
         * home (stored by a trace.Flush) is s<slot>~ */
        for (uint32_t i = 1; i < s->nframes; i++) {
            const _PyJitSnapFrame *f = &ir->frames[s->frames + i];
            int r = f->frame == _PyJIT_NO_REF
                    ? fprintf(out, " f%u:virtual@w%u", (unsigned)i, (unsigned)f->word)
                    : fprintf(out, " f%u:%%%u@w%u", (unsigned)i, (unsigned)f->frame,
                              (unsigned)f->word);
            if (r < 0) {
                return -1;
            }
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyJitHome *home = &ir->homes[s->homes + h];
            if (home->frame != 0 && fprintf(out, " f%u.", (unsigned)home->frame) < 0) {
                return -1;
            }
            if (home->slot == _PyTRACE_SLOT_FUNC) {
                if (fprintf(out, "fn=%%%u", (unsigned)home->value) < 0) {
                    return -1;
                }
                continue;
            }
            if (fprintf(out, "%ss%u%s%%%u", home->frame != 0 ? "" : " ",
                        (unsigned)home->slot,
                        home->restore == _PyJIT_RESTORE_KEEP ? "~" : "=",
                        (unsigned)home->value) < 0) {
                return -1;
            }
        }
        for (uint32_t r = 0; r < s->nreleases; r++) {
            if (fprintf(out, " close %%%u", (unsigned)ir->releases[s->releases + r]) < 0) {
                return -1;
            }
        }
        if (s->kind == _PyJIT_SNAP_CONT) {
            /* The template op it runs from, and its values: v<index>=%ref */
            const _PyTraceCont *ct = &ir->conts[s->cont];
            static const char *const starts[] = {"at", "case", "returned"};
            if (fprintf(out, " from %s b%u.%u", starts[ct->start % 3], (unsigned)ct->block,
                        (unsigned)ct->op) < 0 ||
                (ct->start == _PyTRACE_CONT_CASE &&
                 fprintf(out, " #%u", (unsigned)ct->ncase) < 0) ||
                (ct->payload != _PyJIT_NO_REF &&
                 fprintf(out, " payload %%%u", (unsigned)ct->payload) < 0) ||
                (ct->out != _PyJIT_NO_REF &&
                 fprintf(out, " out %%%u", (unsigned)ct->out) < 0)) {
                return -1;
            }
            for (uint32_t i = 0; i < ct->nvalues; i++) {
                const _PyTraceContValue *v = &ir->cont_values[ct->values + i];
                if (fprintf(out, " v%u=%%%u", (unsigned)v->index, (unsigned)v->value) < 0) {
                    return -1;
                }
            }
        }
        if (fputc(']', out) == EOF) {
            return -1;
        }
    }
    return 0;
}

int
_PyJitIR_WriteIns(FILE *out, const _PyJitIR *ir, const _PyJitFacts *facts, uint32_t k)
{
    return _PyJitIR_WriteInsEx(out, ir, facts, k, 0);
}

int
_PyJitIR_WriteEx(FILE *out, const _PyJitIR *ir, int verbose)
{
    /* Without memory for the facts, no kinds */
    const _PyJitFacts *known = _PyJitFacts_BuildNew(ir);
    int rc = 0;
    for (uint32_t k = 0; k < ir->nins && rc == 0; k++) {
        if (fputs("  ", out) == EOF || _PyJitIR_WriteInsEx(out, ir, known, k, verbose) < 0) {
            rc = -1;
            break;
        }
        if (ir->loctab != NULL && ir->locs != NULL && ir->locs[k] != JIT_LOC_NONE) {
            if (fputs("  ; ", out) == EOF ||
                _PyJitLoc_Format(out, ir->loctab, ir->locs[k]) < 0)
            {
                rc = -1;
                break;
            }
        }
        if (fputc('\n', out) == EOF) {
            rc = -1;
        }
    }
    return rc;
}

int
_PyJitIR_Write(FILE *out, const _PyJitIR *ir)
{
    return _PyJitIR_WriteEx(out, ir, 0);
}

static const _PyJitNumericBinop NUMERIC_BINOPS[ROP_NUMERIC_NB_INPLACE_XOR + 1] = {
    [ROP_NUMERIC_NB_ADD] = {
        .int_op = _PyJIT_OP_arith_AddChecked,
        .float_op = _PyJIT_OP_arith_AddDoubles,
        .float_handler = ROP_HANDLER_Add_Float,
        .int_checked = 1,
        .binary_int_admits = 0,
    },
    [ROP_NUMERIC_NB_INPLACE_ADD] = {
        .int_op = _PyJIT_OP_arith_AddChecked,
        .float_op = _PyJIT_OP_arith_AddDoubles,
        .float_handler = ROP_HANDLER_Binary_Float_NB_INPLACE_ADD,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_SUBTRACT] = {
        .int_op = _PyJIT_OP_arith_SubChecked,
        .float_op = _PyJIT_OP_arith_SubDoubles,
        .float_handler = ROP_HANDLER_Binary_Float_NB_SUBTRACT,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_SUBTRACT] = {
        .int_op = _PyJIT_OP_arith_SubChecked,
        .float_op = _PyJIT_OP_arith_SubDoubles,
        .float_handler = ROP_HANDLER_Binary_Float_NB_INPLACE_SUBTRACT,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_MULTIPLY] = {
        .int_op = _PyJIT_OP_arith_MulChecked,
        .float_op = _PyJIT_OP_arith_MulDoubles,
        .float_handler = ROP_HANDLER_Binary_Float_NB_MULTIPLY,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_MULTIPLY] = {
        .int_op = _PyJIT_OP_arith_MulChecked,
        .float_op = _PyJIT_OP_arith_MulDoubles,
        .float_handler = ROP_HANDLER_Binary_Float_NB_INPLACE_MULTIPLY,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_TRUE_DIVIDE] = {
        .float_op = _PyJIT_OP_arith_DivDoubles,
        .float_handler = ROP_HANDLER_Binary_Float_NB_TRUE_DIVIDE,
        .float_checked = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_TRUE_DIVIDE] = {
        .float_op = _PyJIT_OP_arith_DivDoubles,
        .float_handler = ROP_HANDLER_Binary_Float_NB_INPLACE_TRUE_DIVIDE,
        .float_checked = 1,
    },
    [ROP_NUMERIC_NB_FLOOR_DIVIDE] = {
        .int_op = _PyJIT_OP_arith_FloorDivChecked,
        .int_guard = 1,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_FLOOR_DIVIDE] = {
        .int_op = _PyJIT_OP_arith_FloorDivChecked,
        .int_guard = 1,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_REMAINDER] = {
        .int_op = _PyJIT_OP_arith_ModScaled,
        .int_guard = 1,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_REMAINDER] = {
        .int_op = _PyJIT_OP_arith_ModScaled,
        .int_guard = 1,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_AND] = {
        .int_op = _PyJIT_OP_arith_And,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_AND] = {
        .int_op = _PyJIT_OP_arith_And,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_OR] = {
        .int_op = _PyJIT_OP_arith_Or,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_OR] = {
        .int_op = _PyJIT_OP_arith_Or,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_XOR] = {
        .int_op = _PyJIT_OP_arith_Xor,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_XOR] = {
        .int_op = _PyJIT_OP_arith_Xor,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_LSHIFT] = {
        .int_op = _PyJIT_OP_arith_LshiftChecked,
        .int_guard = 2,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_LSHIFT] = {
        .int_op = _PyJIT_OP_arith_LshiftChecked,
        .int_guard = 2,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_RSHIFT] = {
        .int_op = _PyJIT_OP_arith_RshiftScaled,
        .int_guard = 2,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
    [ROP_NUMERIC_NB_INPLACE_RSHIFT] = {
        .int_op = _PyJIT_OP_arith_RshiftScaled,
        .int_guard = 2,
        .int_checked = 1,
        .binary_int_admits = 1,
    },
};

uint16_t
_PyJitOp_FieldLoadOp(uint16_t field)
{
    switch (_PyJit_Fields[field].domain) {
        case _PyJIT_DOMAIN_FRAME_SLOT: return _PyJIT_OP_frame_LoadSlot;
        case _PyJIT_DOMAIN_FRAME_HDR:  return _PyJIT_OP_frame_LoadHdr;
        case _PyJIT_DOMAIN_THREAD:     return _PyJIT_OP_thread_Load;
        case _PyJIT_DOMAIN_CACHE:      return _PyJIT_OP_cache_Load;
        default:                       return _PyJIT_OP_obj_LoadField;
    }
}

uint16_t
_PyJitOp_FieldStoreOp(uint16_t field)
{
    switch (_PyJit_Fields[field].domain) {
        case _PyJIT_DOMAIN_FRAME_SLOT: return _PyJIT_OP_frame_WriteSlot;
        case _PyJIT_DOMAIN_FRAME_HDR:  return _PyJIT_OP_frame_WriteHdr;
        case _PyJIT_DOMAIN_THREAD:     return _PyJIT_OP_thread_Write;
        case _PyJIT_DOMAIN_CACHE:      return _PyJIT_OP_cache_Store;
        default:                       return _PyJIT_OP_obj_StoreField;
    }
}

uint16_t
_PyJitOp_FieldInitOp(uint16_t field)
{
    switch (_PyJit_Fields[field].domain) {
        case _PyJIT_DOMAIN_FRAME_SLOT: return _PyJIT_OP_frame_WriteSlot;
        case _PyJIT_DOMAIN_FRAME_HDR:  return _PyJIT_OP_frame_InitHdr;
        case _PyJIT_DOMAIN_THREAD:     return _PyJIT_OP_thread_Write;
        case _PyJIT_DOMAIN_CACHE:      return _PyJIT_OP_cache_Store;
        default:                       return _PyJIT_OP_obj_InitField;
    }
}

_PyJitNode
_PyJitB_FieldLoad(_PyJitRef obj, _PyJitRef index, _PyJitFieldId field, int64_t at)
{
    assert(field.v < _PyJIT_FIELD_COUNT);
    uint16_t fid = field.v;
    switch (_PyJit_Fields[fid].domain) {
        case _PyJIT_DOMAIN_FRAME_SLOT:
            if (index == _PyJIT_NO_REF && at < 0) {
                return _PyJitB_frame_SlotAddr(obj);
            }
            return _PyJitB_frame_LoadSlot(obj, index, at);
        case _PyJIT_DOMAIN_FRAME_HDR:
            return _PyJitB_frame_LoadHdr(obj, index, fid, at);
        case _PyJIT_DOMAIN_THREAD:
            return _PyJitB_thread_Load(obj, index, fid, at);
        case _PyJIT_DOMAIN_CACHE:
            return _PyJitB_cache_Load(obj, index, fid, at);
        default:
            return _PyJitB_obj_LoadField(obj, index, fid, at);
    }
}

_PyJitNode
_PyJitB_FieldStore(_PyJitRef obj, _PyJitRef index, _PyJitRef value,
                   _PyJitFieldId field, int64_t at)
{
    assert(field.v < _PyJIT_FIELD_COUNT);
    uint16_t fid = field.v;
    switch (_PyJit_Fields[fid].domain) {
        case _PyJIT_DOMAIN_FRAME_SLOT:
            return _PyJitB_frame_WriteSlot(obj, index, value, at);
        case _PyJIT_DOMAIN_FRAME_HDR:
            return _PyJitB_frame_WriteHdr(obj, index, value, fid, at);
        case _PyJIT_DOMAIN_THREAD:
            return _PyJitB_thread_Write(obj, index, value, fid, at);
        case _PyJIT_DOMAIN_CACHE:
            return _PyJitB_cache_Store(obj, index, value, fid, at);
        default:
            return _PyJitB_obj_StoreField(obj, index, value, fid, at);
    }
}

_PyJitNode
_PyJitB_FieldInit(_PyJitRef obj, _PyJitRef index, _PyJitRef value,
                  _PyJitFieldId field, int64_t at)
{
    assert(field.v < _PyJIT_FIELD_COUNT);
    uint16_t fid = field.v;
    switch (_PyJit_Fields[fid].domain) {
        case _PyJIT_DOMAIN_FRAME_SLOT:
            return _PyJitB_frame_WriteSlot(obj, index, value, at);
        case _PyJIT_DOMAIN_FRAME_HDR:
            return _PyJitB_frame_InitHdr(obj, index, value, fid, at);
        case _PyJIT_DOMAIN_THREAD:
            return _PyJitB_thread_Write(obj, index, value, fid, at);
        case _PyJIT_DOMAIN_CACHE:
            return _PyJitB_cache_Store(obj, index, value, fid, at);
        default:
            return _PyJitB_obj_InitField(obj, index, value, fid, at);
    }
}

int
_PyJitIR_MemAccess(const _PyJitIR *ir, _PyJitRef k, _PyJitMemAccess *out)
{
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    uint8_t kind = info->mem_kind;
    if (kind != _PyJIT_MEMKIND_FIELD && kind != _PyJIT_MEMKIND_RAW) {
        return 0;
    }
    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
    out->role = info->mem_role;
    out->kind = kind;
    out->keeper = ins->keeper;
    out->base = args[0];
    if (kind == _PyJIT_MEMKIND_RAW) {
        out->width = info->mem_width;
        out->is_signed = 0;
        out->field = _PyJIT_FIELD_COUNT;
        out->index = _PyJIT_NO_REF;
        out->value = info->mem_role == _PyJIT_MEM_LOAD ? _PyJIT_NO_REF : args[1];
        out->owned = info->mem_role == _PyJIT_MEM_LOAD
            ? (ins->own == _PyJIT_OWN_OWNED)
            : (ins->op == _PyJIT_OP_mem_Store64 && ins->own == _PyJIT_OWN_OWNED);
        out->offset = ins->imm;
        return 1;
    }
    const _PyJitFieldInfo *f = &_PyJit_Fields[ins->field];
    int indexed = ins->nargs == info->nargs + 1;
    out->field = ins->field;
    out->index = indexed ? args[1] : _PyJIT_NO_REF;
    out->value = info->mem_role == _PyJIT_MEM_LOAD
        ? _PyJIT_NO_REF : args[ins->nargs - 1];
    out->is_signed = f->is_signed;
    out->owned = info->mem_role == _PyJIT_MEM_LOAD
        ? (ins->own == _PyJIT_OWN_OWNED) : f->owned;
    if (f->shape == _PyJIT_SHAPE_SCALAR) {
        out->width = f->size;
        out->offset = f->offset;
    }
    else if (!indexed && ins->imm < 0) {
        out->width = f->shape == _PyJIT_SHAPE_INLINE ? 0 : 8;
        out->offset = f->offset;
    }
    else {
        int64_t base_off = f->shape == _PyJIT_SHAPE_INLINE ? f->offset : 0;
        out->width = f->size;
        out->offset = indexed ? base_off : base_off + ins->imm * (int64_t)f->size;
    }
    return 1;
}

const _PyJitNumericBinop *
_PyJit_NumericBinopInfo(int nb_op)
{
    if (nb_op < 0 || (size_t)nb_op >= Py_ARRAY_LENGTH(NUMERIC_BINOPS)) {
        return NULL;
    }
    return &NUMERIC_BINOPS[nb_op];
}

int
_PyJitField_OwnerMatchesType(uint16_t field, const void *exact_tp)
{
    if (field == _PyJIT_FIELD_Object_type) {
        return 1;
    }
    if (exact_tp == NULL) {
        return 0;
    }
    if (field == _PyJIT_FIELD_VarObject_size) {
        return ((const PyTypeObject *)exact_tp)->tp_itemsize != 0;
    }
    static_assert(_PyJIT_FIELD_Tuple_items - _PyJIT_FIELD_Tuple_size == 1,
                  "Tuple layout fields must remain contiguous");
    static_assert(_PyJIT_FIELD_List_allocated - _PyJIT_FIELD_List_size == 2,
                  "List layout fields must remain contiguous");
    static_assert(_PyJIT_FIELD_Dict_watcher_tag - _PyJIT_FIELD_Dict_used == 3,
                  "Dict layout fields must remain contiguous");
    static_assert(_PyJIT_FIELD_Set_finger - _PyJIT_FIELD_Set_flags == 6,
                  "Set layout fields must remain contiguous");
    static_assert(_PyJIT_FIELD_Unicode_length - _PyJIT_FIELD_Unicode_flags == 1,
                  "Unicode layout fields must remain contiguous");
    static_assert(_PyJIT_FIELD_ByteArray_start - _PyJIT_FIELD_ByteArray_size == 1,
                  "ByteArray layout fields must remain contiguous");
    static_assert(_PyJIT_FIELD_MemoryView_buf - _PyJIT_FIELD_MemoryView_flags == 9,
                  "MemoryView layout fields must remain contiguous");
    static_assert(_PyJIT_FIELD_Function_builtins - _PyJIT_FIELD_Function_globals == 1,
                  "Function layout fields must remain contiguous");

    static const struct {
        uint16_t lo;
        uint16_t hi;
        const PyTypeObject *tp1;
        const PyTypeObject *tp2;
    } layout_owners[] = {
        {_PyJIT_FIELD_Tuple_size, _PyJIT_FIELD_Tuple_items, &PyTuple_Type, NULL},
        {_PyJIT_FIELD_List_size, _PyJIT_FIELD_List_allocated, &PyList_Type, NULL},
        {_PyJIT_FIELD_Dict_used, _PyJIT_FIELD_Dict_watcher_tag, &PyDict_Type, &PyFrozenDict_Type},
        {_PyJIT_FIELD_Set_flags, _PyJIT_FIELD_Set_finger, &PySet_Type, &PyFrozenSet_Type},
        {_PyJIT_FIELD_Unicode_flags, _PyJIT_FIELD_Unicode_length, &PyUnicode_Type, NULL},
        {_PyJIT_FIELD_Bytes_size, _PyJIT_FIELD_Bytes_size, &PyBytes_Type, NULL},
        {_PyJIT_FIELD_ByteArray_size, _PyJIT_FIELD_ByteArray_start, &PyByteArray_Type, NULL},
        {_PyJIT_FIELD_Long_lv_tag, _PyJIT_FIELD_Long_lv_tag, &PyLong_Type, NULL},
        {_PyJIT_FIELD_Float_fval, _PyJIT_FIELD_Float_fval, &PyFloat_Type, NULL},
        {_PyJIT_FIELD_MemoryView_flags, _PyJIT_FIELD_MemoryView_buf, &PyMemoryView_Type, NULL},
        {_PyJIT_FIELD_Module_dict, _PyJIT_FIELD_Module_dict, &PyModule_Type, NULL},
        {_PyJIT_FIELD_Function_globals, _PyJIT_FIELD_Function_builtins, &PyFunction_Type, NULL},
        {_PyJIT_FIELD_RangeIter_step, _PyJIT_FIELD_RangeIter_step, &PyRangeIter_Type, NULL},
    };
    for (size_t i = 0; i < Py_ARRAY_LENGTH(layout_owners); i++) {
        if (field >= layout_owners[i].lo && field <= layout_owners[i].hi) {
            return exact_tp == (const void *)layout_owners[i].tp1 ||
                   (layout_owners[i].tp2 != NULL &&
                    exact_tp == (const void *)layout_owners[i].tp2);
        }
    }
    return 0;
}

bool
_PyJitType_HasImmutableClass(const PyTypeObject *tp)
{
    return tp != NULL &&
           (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) != 0 &&
           !PyType_IsSubtype((PyTypeObject *)tp, &PyModule_Type);
}

bool
_PyJitType_IsMortalLeafType(const PyTypeObject *tp)
{
    return tp == &PyUnicode_Type ||
           tp == &PyBytes_Type ||
           tp == &PyLong_Type ||
           tp == &PyFloat_Type ||
           tp == &PyRange_Type ||
           tp == &PyRangeIter_Type;
}

bool
_PyJitType_IsSafeLeafType(const PyTypeObject *tp)
{
    return _PyJitType_IsMortalLeafType(tp) ||
           tp == &PyBool_Type ||
           tp == &_PyNone_Type;
}

#endif  /* _PY_JIT_SUPPORTED */
