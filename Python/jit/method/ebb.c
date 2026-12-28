/*
 * Block-local IR builder (MJBlockEmit) and intra-EBB value, fact, and CSE
 * forwarding (MJEbbState) used by expand.c, special_*.c, and inline_*.c.
 *
 * Buffers known frame-slot SSA values, field/expression CSE entries, and type
 * facts across straight-line EBB blocks, and conservatively invalidates those
 * tables at aliasing stores, calls, deallocating closes, and any instruction
 * that can observe Frame.slots[]. Cross-block optimization lives in passes/.
 */

#include "Python.h"
#include "pycore_ceval.h"
#include "pycore_code.h"            // _PyCode_IRFixed()
#include "pycore_finalizer_queue.h"
#include "pycore_interpframe.h"
#include "jit_ir.h"
#include "jit_simplify.h"
#include "pycore_object.h"          // _PyNone_Type
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "expand.h"

static void
ebb_init_slot(MJEbbState *ebb, int slot)
{
    if (ebb == NULL || slot < 0 || slot >= MJ_EBB_MAX_SLOTS) {
        return;
    }
    while (ebb->nslots_used <= (uint8_t)slot) {
        ebb->slot_val[ebb->nslots_used++] = _PyJIT_NO_REF;
    }
}

static void
ebb_init_tpl(MJEbbState *ebb, uint16_t slot)
{
    if (ebb == NULL || slot >= MJ_EBB_MAX_TPL) {
        return;
    }
    while (ebb->ntpl_used <= (uint8_t)slot) {
        ebb->tpl_val[ebb->ntpl_used++] = _PyJIT_NO_REF;
    }
}

void
_PyMethodJit_EbbClearTpl(MJEbbState *ebb)
{
    ebb->ntpl_used = 0;
}

static void
ebb_reset(MJEbbState *ebb)
{
    ebb->nslots_used = 0;
    ebb->ntpl_used = 0;
    ebb->nrefs = 0;
    ebb->nfields = 0;
    ebb->nexprs = 0;
    ebb->had_effect = 0;
    ebb->globals_checked = 0;
    ebb->builtins_checked = 0;
    ebb->globals_valid_ok = 0;
    ebb->builtins_valid_ok = 0;
    ebb->baked_cold_bid = -1;
    ebb->baked_hint_mask = 0;
    ebb->cfunc_ml_mask = 0;
}

void
_PyMethodJit_EbbInitRef(MJEbbState *ebb, _PyJitRef r)
{
    if (ebb == NULL || r >= MJ_EBB_MAX_REFS) {
        return;
    }
    while (ebb->nrefs <= r) {
        uint32_t idx = ebb->nrefs++;
        ebb->flags[idx] = 0;
        ebb->known_true[idx] = 0;
        ebb->f64_of[idx] = _PyJIT_NO_REF;
        ebb->int_of[idx] = _PyJIT_NO_REF;
        ebb->as_obj[idx] = _PyJIT_NO_REF;
    }
}

static int
ebb_field_is_cacheable(uint16_t field, int64_t imm)
{
    if (field >= _PyJIT_FIELD_COUNT) {
        return 0;
    }
    /* List.items with imm == -1 loads the ob_item base pointer (not an owned
     * element); Frame.funcobj is an init-once scalar pointer per frame. */
    if (field == _PyJIT_FIELD_List_items) {
        return imm == -1;
    }
    if (field == _PyJIT_FIELD_Frame_funcobj) {
        return 1;
    }
    const _PyJitFieldInfo *f = &_PyJit_Fields[field];
    if (f->shape != _PyJIT_SHAPE_SCALAR || f->owned) {
        return 0;
    }
    /* Exclude frame-link, arena, and zero-derived mutable control fields plus
     * externally-mutated thread, eval-hook, generator-state, and call-counter fields. */
    if (f->derive == _PyJIT_DERIVE_LINK ||
        f->derive == _PyJIT_DERIVE_ARENA ||
        f->derive == _PyJIT_DERIVE_ZERO) {
        return 0;
    }
    switch (field) {
        case _PyJIT_FIELD_Thread_datastack_limit:
        case _PyJIT_FIELD_Thread_eval_breaker:
        case _PyJIT_FIELD_Thread_recursion_limit:
        case _PyJIT_FIELD_Thread_depth_soft:
        case _PyJIT_FIELD_Interp_eval_frame:
        case _PyJIT_FIELD_Gen_frame_state:
        case _PyJIT_FIELD_CallEntry_target:
        case _PyJIT_FIELD_CallEntry_count:
            return 0;
        default:
            return 1;
    }
}

static int
ebb_field_is_immutable(uint16_t field)
{
    if (_PyJitField_IsImmutable(field)) {
        return 1;
    }
    switch (field) {
        case _PyJIT_FIELD_Frame_previous:
        case _PyJIT_FIELD_Frame_funcobj:
            return 1;
        default:
            return 0;
    }
}

static void
ebb_invalidate_field(MJEbbState *ebb, uint16_t field)
{
    if (ebb == NULL) {
        return;
    }
    uint16_t out = 0;
    for (uint16_t i = 0; i < ebb->nfields; i++) {
        if (ebb->fields[i].field != field) {
            ebb->fields[out++] = ebb->fields[i];
        }
    }
    ebb->nfields = out;
}

static void
ebb_invalidate_memory(MJEbbState *ebb, int clear_slots)
{
    if (ebb == NULL) {
        return;
    }
    if (clear_slots) {
        ebb->nslots_used = 0;
    }
    ebb->globals_valid_ok = 0;
    ebb->builtins_valid_ok = 0;
    uint16_t out = 0;
    for (uint16_t i = 0; i < ebb->nfields; i++) {
        if (ebb_field_is_immutable(ebb->fields[i].field)) {
            ebb->fields[out++] = ebb->fields[i];
        }
    }
    ebb->nfields = out;
}

/* On own.Close, arbitrary __del__ / weakref callbacks can mutate fixed locals
 * (f_locals) and mutable heap fields, so clear all fixed locals and counted or
 * owned temporary slots while preserving constant and proven-uncounted private
 * temporary slots (never exposed to f_locals and never V66-owned). */
static void
ebb_invalidate_on_close(MJBlockEmit *be)
{
    MJEbbState *ebb = be->ebb;
    if (ebb == NULL) {
        return;
    }
    int nfixed = (be->m->code != NULL)
        ? _PyCode_IRFixed(be->m->code) : MJ_EBB_MAX_SLOTS;
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    uint8_t new_used = 0;
    for (uint8_t s = 0; s < ebb->nslots_used; s++) {
        _PyJitRef r = ebb->slot_val[s];
        if ((int)s >= nfixed && r != _PyJIT_NO_REF && r < sp.n &&
            (sp.ins[r].op == _PyJIT_OP_core_Const ||
             (sp.ins[r].own == _PyJIT_OWN_NONE &&
              (_PyMethodJit_EbbFlags(ebb, r) & MJ_FACT_UNCOUNTED) != 0)))
        {
            new_used = (uint8_t)(s + 1);
        }
        else {
            ebb->slot_val[s] = _PyJIT_NO_REF;
        }
    }
    ebb->nslots_used = new_used;
    ebb_invalidate_memory(ebb, 0);
}

static void
ebb_record_const(MJEbbState *ebb, _PyJitRef r, uint8_t rep, int64_t val)
{
    if (ebb == NULL || r >= MJ_EBB_MAX_REFS || rep != _PyJIT_REP_WORD) {
        return;
    }
    _PyMethodJit_EbbInitRef(ebb, r);
    PyValue v = {.bits = (uint64_t)val};
    if (PyValue_IsNull(v)) {
        ebb->flags[r] |= MJ_FACT_UNCOUNTED;
    }
    else if (PyValue_IsInlineInt(v)) {
        ebb->flags[r] |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
    }
    else if (PyValue_IsInlineFloat(v)) {
        ebb->flags[r] |= MJ_FACT_FLOAT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
    }
    else if (PyValue_IsObject(v)) {
        ebb->flags[r] |= MJ_FACT_OBJECT;
        if (!_PyValue_PointerOwnsCount(v)) {
            ebb->flags[r] |= MJ_FACT_UNCOUNTED;
        }
    }
}

static void
ebb_record_guard_true(MJEbbState *ebb, const _PyJitIR *ir, _PyJitRef cond)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (ebb == NULL || cond >= sp.n) {
        return;
    }
    if (cond < MJ_EBB_MAX_REFS) {
        _PyMethodJit_EbbInitRef(ebb, cond);
        ebb->known_true[cond] = 1;
    }
    const _PyJitIns *ci = &sp.ins[cond];
    const _PyJitRef *ca = _PyJitSpan_Operands(sp, ci);
    switch (ci->op) {
        case _PyJIT_OP_val_ExactInt:
            /* val.ExactInt accepts both inline int51 and mortal heap
             * PyLongObject, so it establishes neither inline MJ_FACT_INT /
             * MJ_FACT_NUMBER nor MJ_FACT_UNCOUNTED.  known_true[cond] above
             * still eliminates duplicate val.ExactInt guards in the EBB. */
            break;
        case _PyJIT_OP_val_BothInlineInt:
            if (ci->nargs >= 2) {
                for (int i = 0; i < 2; i++) {
                    if (ca[i] < MJ_EBB_MAX_REFS) {
                        _PyMethodJit_EbbInitRef(ebb, ca[i]);
                        ebb->flags[ca[i]] |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                    }
                }
            }
            break;
        case _PyJIT_OP_val_BothInlineFloat:
            if (ci->nargs >= 2) {
                for (int i = 0; i < 2; i++) {
                    if (ca[i] < MJ_EBB_MAX_REFS) {
                        _PyMethodJit_EbbInitRef(ebb, ca[i]);
                        ebb->flags[ca[i]] |= MJ_FACT_FLOAT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                    }
                }
            }
            break;
        case _PyJIT_OP_val_FloatOperands:
            if (ci->nargs >= 2) {
                for (int i = 0; i < 2; i++) {
                    if (ca[i] < MJ_EBB_MAX_REFS) {
                        _PyMethodJit_EbbInitRef(ebb, ca[i]);
                        ebb->flags[ca[i]] |= MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                    }
                }
                if (ca[0] == ca[1] && ca[0] < MJ_EBB_MAX_REFS) {
                    ebb->flags[ca[0]] |= MJ_FACT_FLOAT;
                }
            }
            break;
        case _PyJIT_OP_val_IsNone:
        case _PyJIT_OP_val_ExactNone:
        case _PyJIT_OP_val_ExactBool:
            if (ci->nargs >= 1 && ca[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, ca[0]);
                ebb->flags[ca[0]] |= MJ_FACT_UNCOUNTED;
            }
            break;
        case _PyJIT_OP_val_IsObject:
            if (ci->nargs >= 1 && ca[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, ca[0]);
                ebb->flags[ca[0]] |= MJ_FACT_OBJECT;
            }
            break;
        default:
            break;
    }
}

uint8_t
_PyMethodJit_EbbFlags(const MJEbbState *ebb, _PyJitRef r)
{
    if (ebb == NULL || r >= ebb->nrefs) {
        return 0;
    }
    return ebb->flags[r];
}

/* ---- Block-local IR emission helpers ---- */


void
_PyMethodJit_BeInit(MJBlockEmit *be, MJMethod *m, int32_t bid, uint32_t py_word,
                    MJFramePhase initial_phase, MJEbbState *ebb)
{
    be->m = m;
    be->bid = bid;
    be->thread = _PyJIT_NO_REF;
    be->frame = _PyJIT_NO_REF;
    be->frame_phase = initial_phase;
    be->py_word = py_word;
    be->ebb = ebb;
    if (py_word < m->nwords) {
        _PyJitLocCursor_Init(&be->loc, m->loctab, 0, py_word);
    }
    else {
        _PyJitLocCursor_Init(&be->loc, m->loctab, 0, JIT_LOC_NO_CW);
        be->loc.cur.kind = (uint8_t)JIT_LOC_SYNTHETIC;
    }
    if (ebb != NULL) {
        ebb_reset(ebb);
    }
}

_PyJitRef
_PyMethodJit_BeEmit(MJBlockEmit *be, const _PyJitIns *proto, const _PyJitRef *args)
{
    if (be->m->failed) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef dummy = 0;
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(be->m, jit_block_id(be->bid));
    if (_PyJitIR_LocTab(ir) != NULL) {
        JitLocId loc = _PyJitLoc_Id(&be->loc);
        _PyJitIR_SetCurLoc(ir, loc);
        if (loc == JIT_LOC_NONE) {
            be->m->failed = 1;
            return _PyJIT_NO_REF;
        }
    }
    _PyJitRef r = _PyJitIR_Emit(ir, proto, args != NULL ? args : &dummy);
    if (r == _PyJIT_NO_REF || _PyJitIR_Error(ir)) {
        be->m->failed = 1;
        return _PyJIT_NO_REF;
    }
    if (be->ebb != NULL) {
        _PyMethodJit_EbbInitRef(be->ebb, r);
        if (proto->op == _PyJIT_OP_core_Const) {
            ebb_record_const(be->ebb, r, proto->rep, proto->imm);
        }
        else if (proto->op == _PyJIT_OP_core_Guard && proto->nargs >= 1 && args != NULL) {
            ebb_record_guard_true(be->ebb, ir, args[0]);
        }
    }
    return r;
}

static inline _PyJitRef
ebb_emit_raw(MJBlockEmit *be, _PyJitNode node, uint8_t rep)
{
    node.ins.rep = rep;
    return _PyMethodJit_BeEmit(be, &node.ins,
                               node.ins.nargs ? node.args : NULL);
}

static inline _PyJitRef
ebb_emit_node(MJBlockEmit *be, _PyJitNode node, uint8_t rep)
{
    return _PyMethodJit_BeEmitOp(
        be, node.ins.op, rep, node.ins.field, node.ins.imm,
        node.ins.nargs ? node.args : NULL, (int)node.ins.nargs);
}

_PyJitRef
_PyMethodJit_BeConst(MJBlockEmit *be, uint8_t rep, int64_t val)
{
    if (rep == _PyJIT_REP_NONE || rep == _PyJIT_REP_ANY) {
        rep = _PyJIT_REP_I64;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    uint32_t n = sp.n;
    uint32_t lo = (n > 64u) ? (n - 64u) : 0u;
    for (uint32_t k = n; k-- > lo; ) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op == _PyJIT_OP_core_Const && ins->rep == rep &&
            ins->imm == val && ins->snap == _PyJIT_NO_SNAP &&
            mj_const_origin(ins) == MJ_CONST_IMMEDIATE)
        {
            return (_PyJitRef)k;
        }
    }
    return ebb_emit_raw(be, _PyJitB_core_Const(val), rep);
}

_PyJitRef
_PyMethodJit_BeThread(MJBlockEmit *be)
{
    if (be->thread == _PyJIT_NO_REF) {
        be->thread = ebb_emit_raw(be, _PyJitB_core_Thread(), _PyJIT_REP_PTR);
    }
    return be->thread;
}

_PyJitRef
_PyMethodJit_BeFrame(MJBlockEmit *be)
{
    if (be->frame == _PyJIT_NO_REF) {
        be->frame = ebb_emit_raw(be, _PyJitB_core_Frame(), _PyJIT_REP_PTR);
    }
    return be->frame;
}

_PyJitRef
_PyMethodJit_BeLoadTpl(MJBlockEmit *be, JitTplSlot slot, uint8_t rep)
{
    assert(slot.idx < MJ_EBB_MAX_TPL);
    uint16_t s = slot.idx;
    uint8_t want_rep = rep == _PyJIT_REP_NONE ? _PyJIT_REP_WORD : rep;
    if (be->ebb != NULL && s < be->ebb->ntpl_used &&
        be->ebb->tpl_val[s] != _PyJIT_NO_REF) {
        _PyJitRef cached = be->ebb->tpl_val[s];
        JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        if (cached < sp.n && sp.ins[cached].rep == want_rep) {
            return cached;
        }
    }
    _PyJitRef r = ebb_emit_raw(be, _PyJitB_tpl_Load((int64_t)s), want_rep);
    if (be->ebb != NULL && s < MJ_EBB_MAX_TPL && r != _PyJIT_NO_REF) {
        ebb_init_tpl(be->ebb, s);
        be->ebb->tpl_val[s] = r;
    }
    return r;
}

void
_PyMethodJit_BeStoreTpl(MJBlockEmit *be, JitTplSlot slot, _PyJitRef val)
{
    assert(slot.idx < MJ_EBB_MAX_TPL);
    uint16_t s = slot.idx;
    if (val == _PyJIT_NO_REF) {
        val = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    }
    (void)ebb_emit_raw(be, _PyJitB_tpl_Store(val, (int64_t)s),
                       _PyJIT_REP_NONE);
    if (be->ebb != NULL && s < MJ_EBB_MAX_TPL) {
        ebb_init_tpl(be->ebb, s);
        be->ebb->tpl_val[s] = val;
    }
}

_PyJitRef
_PyMethodJit_BeLoadHome(MJBlockEmit *be, int slot)
{
    if (be->m->exec != NULL && be->m->exec->const_image != NULL &&
        slot >= (int)be->m->exec->const_first &&
        slot < (int)(be->m->exec->const_first + be->m->exec->nconst)) {
        PyValueBorrow cv = be->m->exec->const_image[slot - be->m->exec->const_first];
        return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(cv));
    }
    if (be->ebb != NULL && slot >= 0 && slot < (int)be->ebb->nslots_used &&
        be->ebb->slot_val[slot] != _PyJIT_NO_REF) {
        return be->ebb->slot_val[slot];
    }
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef r = ebb_emit_raw(
        be,
        _PyJitB_frame_LoadSlot(frame, _PyJIT_NO_REF, (int64_t)slot),
        _PyJIT_REP_WORD);
    if (be->ebb != NULL && slot >= 0 && slot < MJ_EBB_MAX_SLOTS && r != _PyJIT_NO_REF) {
        ebb_init_slot(be->ebb, slot);
        be->ebb->slot_val[slot] = r;
    }
    return r;
}

void
_PyMethodJit_BeStoreHome(MJBlockEmit *be, int slot, _PyJitRef val)
{
    if (be->ebb != NULL && slot >= 0 && slot < (int)be->ebb->nslots_used &&
        be->ebb->slot_val[slot] != _PyJIT_NO_REF) {
        _PyJitRef prev = be->ebb->slot_val[slot];
        if (prev == val) {
            return;
        }
        JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
        if (prev < sp.n && val < sp.n &&
            sp.ins[prev].op == _PyJIT_OP_core_Const &&
            sp.ins[val].op == _PyJIT_OP_core_Const &&
            sp.ins[prev].imm == sp.ins[val].imm) {
            return;
        }
    }
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    (void)ebb_emit_raw(
        be,
        _PyJitB_frame_WriteSlot(frame, _PyJIT_NO_REF, val, (int64_t)slot),
        _PyJIT_REP_NONE);
    if (be->ebb != NULL && slot >= 0 && slot < MJ_EBB_MAX_SLOTS) {
        ebb_init_slot(be->ebb, slot);
        be->ebb->slot_val[slot] = val;
        be->ebb->baked_hint_mask &= ~(UINT64_C(1) << slot);
        be->ebb->cfunc_ml_mask &= ~(UINT64_C(1) << slot);
    }
}

void
_PyMethodJit_BePublishIp(MJBlockEmit *be)
{
    if (be->frame_phase != MJ_FRAME_LIVE) {
        return;
    }
    _PyJitRef frame = _PyMethodJit_BeFrame(be);
    _PyJitRef ip = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                              (int64_t)(uintptr_t)&be->m->words[be->py_word]);
    (void)ebb_emit_raw(
        be,
        _PyJitB_frame_WriteHdr(frame, _PyJIT_NO_REF, ip,
                               _PyJIT_FIELD_Frame_instr_ptr, -1),
        _PyJIT_REP_NONE);
    be->frame_phase = MJ_FRAME_IP_PUBLISHED;
}


_PyJitRef
_PyMethodJit_BeDup(MJBlockEmit *be, _PyJitRef v)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return v;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (v < sp.n) {
        const _PyJitIns *vi = &sp.ins[v];
        if (vi->op == _PyJIT_OP_thread_Load &&
            vi->field == _PyJIT_FIELD_Interp_common_consts) {
            return v;
        }
        if (vi->op == _PyJIT_OP_core_Const && vi->rep == _PyJIT_REP_WORD) {
            PyValue cv = {.bits = (uint64_t)vi->imm};
            if (!PyValue_IsObject(cv) || !_PyValue_PointerOwnsCount(cv)) {
                return v;
            }
        }
    }
    _PyJitNode node = _PyJitB_own_Dup(v);
    node.ins.own = _PyJIT_OWN_OWNED;
    _PyJitRef r = ebb_emit_raw(be, node, _PyJIT_REP_WORD);
    if (be->ebb != NULL && v < be->ebb->nrefs && r < MJ_EBB_MAX_REFS) {
        _PyMethodJit_EbbInitRef(be->ebb, r);
        be->ebb->flags[r] = be->ebb->flags[v];
        be->ebb->f64_of[r] = be->ebb->f64_of[v];
        be->ebb->int_of[r] = be->ebb->int_of[v];
        be->ebb->as_obj[r] = be->ebb->as_obj[v];
    }
    return r;
}

void
_PyMethodJit_BeCloseEx(MJBlockEmit *be, _PyJitRef v, int nodrain)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (v < sp.n) {
        const _PyJitIns *vi = &sp.ins[v];
        if (vi->op == _PyJIT_OP_thread_Load &&
            vi->field == _PyJIT_FIELD_Interp_common_consts) {
            return;
        }
        if (vi->op == _PyJIT_OP_core_Const && vi->rep == _PyJIT_REP_WORD) {
            PyValue cv = {.bits = (uint64_t)vi->imm};
            if (!PyValue_IsObject(cv) || !_PyValue_PointerOwnsCount(cv)) {
                return;
            }
        }
    }
    int need_ip = (be->frame_phase == MJ_FRAME_LIVE);
    _PyJitNode node = _PyJitB_own_Close(v);
    node.ins.imm = mj_close_imm_build(
        nodrain ? MJ_CLOSE_NODRAIN : MJ_CLOSE_DRAINING, 0, 0);
    if (need_ip) {
        JitLocScope sc = _PyJitLoc_Enter(&be->loc, JIT_LOC_CLOSE_TAIL,
                                         JIT_LOC_NO_AUX);
        (void)ebb_emit_raw(be, node, _PyJIT_REP_NONE);
        _PyJitLoc_Leave(&be->loc, sc);
    }
    else {
        (void)ebb_emit_raw(be, node, _PyJIT_REP_NONE);
    }
    if (be->ebb != NULL) {
        ebb_invalidate_on_close(be);
        be->ebb->had_effect = 1;
    }
}

void
_PyMethodJit_BeClose(MJBlockEmit *be, _PyJitRef v)
{
    _PyMethodJit_BeCloseEx(be, v, 0);
}

/* Constant-fold ops on compile-time constants or immutable co_consts loads
 * even when no EBB state is active. */
static _PyJitRef
be_try_fold_const_op(MJBlockEmit *be, uint16_t op, uint8_t rep, uint16_t field,
                     int64_t imm, const _PyJitRef *args, int nargs)
{
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    const _PyJitOpInfo *pinfo = &_PyJit_Ops[op];
    if (pinfo->pure && pinfo->ncases == 1 &&
        nargs > 0 && nargs <= _PyJIT_MAX_ARGS) {
        int all_const = 1;
        uint64_t cv[_PyJIT_MAX_ARGS] = {0};
        for (int i = 0; i < nargs; i++) {
            if (args[i] >= sp.n || sp.ins[args[i]].op != _PyJIT_OP_core_Const) {
                all_const = 0;
                break;
            }
            cv[i] = (uint64_t)sp.ins[args[i]].imm;
        }
        int64_t out = 0;
        if (all_const && _PyJitFold_EvalPureOp(op, cv, nargs, &out)) {
            return _PyMethodJit_BeConst(be, rep, out);
        }
        /* Reassociate integer Add(Add(x, c1), c2) -> Add(x, c1 + c2),
         * collapsing module/global dict-entry offset arithmetic into one op. */
        if (op == _PyJIT_OP_arith_Add && nargs == 2 &&
            (rep == _PyJIT_REP_I64 || rep == _PyJIT_REP_SIZE))
        {
            for (int ci = 0; ci < 2; ci++) {
                _PyJitRef cref = args[ci];
                _PyJitRef oref = args[1 - ci];
                if (cref < sp.n && oref < sp.n &&
                    sp.ins[cref].op == _PyJIT_OP_core_Const &&
                    sp.ins[oref].op == _PyJIT_OP_arith_Add &&
                    sp.ins[oref].nargs == 2 && sp.ins[oref].rep == rep)
                {
                    const _PyJitRef *oa = _PyJitSpan_Operands(sp, &sp.ins[oref]);
                    int inner_ci = -1;
                    if (oa[1] < oref && sp.ins[oa[1]].op == _PyJIT_OP_core_Const) {
                        inner_ci = 1;
                    }
                    else if (oa[0] < oref && sp.ins[oa[0]].op == _PyJIT_OP_core_Const) {
                        inner_ci = 0;
                    }
                    if (inner_ci >= 0) {
                        _PyJitRef base = oa[1 - inner_ci];
                        int64_t sum = (int64_t)((uint64_t)sp.ins[oa[inner_ci]].imm +
                                                (uint64_t)sp.ins[cref].imm);
                        if (sum == 0) {
                            return base;
                        }
                        _PyJitRef new_c = _PyMethodJit_BeConst(be, sp.ins[cref].rep, sum);
                        _PyJitRef na[2] = {base, new_c};
                        return _PyMethodJit_BeEmitOp(be, op, rep, field, imm, na, 2);
                    }
                }
            }
        }
    }

    if (_PyJitOp_IsFieldOp(op) && _PyJitOp_IsLoad(op) && be->m->code != NULL) {
        if (field == _PyJIT_FIELD_Frame_executable && nargs == 1 &&
            args[0] == be->frame) {
            return _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                        (int64_t)(uintptr_t)be->m->code);
        }
        if (field == _PyJIT_FIELD_Code_consts && nargs == 1 &&
            args[0] < sp.n && sp.ins[args[0]].op == _PyJIT_OP_core_Const &&
            (uintptr_t)sp.ins[args[0]].imm == (uintptr_t)be->m->code &&
            be->m->code->co_consts != NULL &&
            PyTuple_CheckExact(be->m->code->co_consts)) {
            return _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                        (int64_t)(uintptr_t)be->m->code->co_consts);
        }
        if (field == _PyJIT_FIELD_Tuple_items &&
            be->m->code->co_consts != NULL &&
            PyTuple_CheckExact(be->m->code->co_consts) &&
            nargs >= 1 && args[0] < sp.n &&
            sp.ins[args[0]].op == _PyJIT_OP_core_Const &&
            (uintptr_t)sp.ins[args[0]].imm == (uintptr_t)be->m->code->co_consts) {
            int64_t idx = -1;
            if (nargs == 2 && args[1] < sp.n &&
                sp.ins[args[1]].op == _PyJIT_OP_core_Const) {
                idx = sp.ins[args[1]].imm;
            }
            else if (nargs == 1 && imm >= 0) {
                idx = imm;
            }
            if (idx >= 0 && idx < PyTuple_GET_SIZE(be->m->code->co_consts)) {
                PyValue cv = ((PyTupleObject *)be->m->code->co_consts)->ob_item[idx];
                return _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)cv.bits);
            }
        }
    }
    return _PyJIT_NO_REF;
}

static int
mj_ebb_fact_query(const void *ctx, uint8_t fact, const void *type,
                  _PyJitRef ref, int *out_from_in)
{
    (void)out_from_in;
    const MJBlockEmit *be = (const MJBlockEmit *)ctx;
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    uint8_t f = (be->ebb != NULL) ? _PyMethodJit_EbbFlags(be->ebb, ref) : 0;
    int is_tagged_idx = 0;
    int not_nan = 0;
    const void *exact_tp = NULL;
    const _PyJitIns *ins = (ref < sp.n) ? &sp.ins[ref] : NULL;
    if (ins != NULL) {
        if (ins->op == _PyJIT_OP_core_Const && ins->rep == _PyJIT_REP_WORD) {
            PyValueBorrow cv = {.bits = (uint64_t)ins->imm};
            if (PyValue_IsInlineInt(cv)) {
                f |= MJ_FACT_INT | MJ_FACT_NUMBER;
                exact_tp = &PyLong_Type;
            }
            else if (PyValue_IsInlineFloat(cv)) {
                f |= MJ_FACT_FLOAT | MJ_FACT_NUMBER;
                exact_tp = &PyFloat_Type;
            }
            else if (PyValue_IsTaggedIndex(cv)) {
                is_tagged_idx = 1;
            }
            else if (PyValue_IsObject(cv)) {
                f |= MJ_FACT_OBJECT;
                PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(cv));
                if (_PyJitType_HasImmutableClass(tp)) {
                    exact_tp = tp;
                }
            }
        }
        else if (ins->op == _PyJIT_OP_core_Const &&
                 ins->rep == _PyJIT_REP_F64)
        {
            if (fact == _PyJIT_FACT_NOT_NAN) {
                double d;
                memcpy(&d, &ins->imm, sizeof(d));
                return (d == d) ? 1 : 0;
            }
            return -1;
        }
        else if (ins->op == _PyJIT_OP_val_None) {
            f |= MJ_FACT_OBJECT;
            exact_tp = &_PyNone_Type;
        }
        else if (ins->op == _PyJIT_OP_arith_IntToDouble) {
            not_nan = 1;
        }
        else {
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            int64_t ncase = _PyJitIR_Case(ins);
            for (int ei = 0; ei < info->nensures; ei++) {
                if (info->ensures[ei].ncase != ncase ||
                    info->ensures[ei].subject != _PyJIT_FACT_RESULT)
                {
                    continue;
                }
                switch (info->ensures[ei].fact) {
                    case _PyJIT_FACT_INLINE_INT:
                        f |= MJ_FACT_INT | MJ_FACT_NUMBER;
                        exact_tp = &PyLong_Type;
                        break;
                    case _PyJIT_FACT_INLINE_FLOAT:
                        f |= MJ_FACT_FLOAT | MJ_FACT_NUMBER;
                        exact_tp = &PyFloat_Type;
                        break;
                    case _PyJIT_FACT_TAGGED_INDEX:
                        is_tagged_idx = 1;
                        break;
                    case _PyJIT_FACT_OBJECT:
                    case _PyJIT_FACT_COMPACT_ASCII:
                        f |= MJ_FACT_OBJECT;
                        break;
                    case _PyJIT_FACT_NOT_NAN:
                        not_nan = 1;
                        break;
                    case _PyJIT_FACT_EXACT:
                        if (info->ensures[ei].type != NULL) {
                            exact_tp = info->ensures[ei].type;
                            if (exact_tp != (const void *)&PyLong_Type &&
                                exact_tp != (const void *)&PyFloat_Type)
                            {
                                f |= MJ_FACT_OBJECT;
                            }
                        }
                        break;
                    default:
                        break;
                }
            }
        }
    }
    switch (fact) {
        case _PyJIT_FACT_PRESENT:
            if ((f & (MJ_FACT_INT | MJ_FACT_FLOAT | MJ_FACT_NUMBER |
                      MJ_FACT_OBJECT)) || is_tagged_idx)
            {
                return 1;
            }
            if (ins != NULL && ins->op == _PyJIT_OP_core_Const &&
                ins->rep == _PyJIT_REP_WORD && ins->imm == 0)
            {
                return 0;
            }
            return -1;
        case _PyJIT_FACT_INLINE_INT:
            if (f & MJ_FACT_INT) {
                return 1;
            }
            if ((f & (MJ_FACT_FLOAT | MJ_FACT_OBJECT)) || is_tagged_idx) {
                return 0;
            }
            return -1;
        case _PyJIT_FACT_INLINE_FLOAT:
            if (f & MJ_FACT_FLOAT) {
                return 1;
            }
            if ((f & (MJ_FACT_INT | MJ_FACT_OBJECT)) || is_tagged_idx) {
                return 0;
            }
            return -1;
        case _PyJIT_FACT_INLINE_NUMBER:
            if (f & MJ_FACT_NUMBER) {
                return 1;
            }
            if ((f & MJ_FACT_OBJECT) || is_tagged_idx) {
                return 0;
            }
            return -1;
        case _PyJIT_FACT_OBJECT:
            if (f & MJ_FACT_OBJECT) {
                return 1;
            }
            if ((f & (MJ_FACT_INT | MJ_FACT_FLOAT | MJ_FACT_NUMBER)) ||
                is_tagged_idx)
            {
                return 0;
            }
            return -1;
        case _PyJIT_FACT_TAGGED_INDEX:
            if (is_tagged_idx) {
                return 1;
            }
            if (f & (MJ_FACT_INT | MJ_FACT_FLOAT | MJ_FACT_NUMBER |
                     MJ_FACT_OBJECT))
            {
                return 0;
            }
            return -1;
        case _PyJIT_FACT_NOT_NAN:
            return not_nan ? 1 : -1;
        case _PyJIT_FACT_EXACT:
            if (type == (const void *)&PyLong_Type && (f & MJ_FACT_INT)) {
                return 1;
            }
            if (type == (const void *)&PyFloat_Type && (f & MJ_FACT_FLOAT)) {
                return 1;
            }
            if (exact_tp != NULL && type != NULL) {
                return (exact_tp == type) ? 1 : 0;
            }
            return -1;
        default:
            return -1;
    }
}

static _PyJitRef
be_rewrite_const(void *ctx, uint8_t rep, int64_t val)
{
    return _PyMethodJit_BeConst((MJBlockEmit *)ctx, rep, val);
}

static _PyJitRef
be_rewrite_emit(void *ctx, const _PyJitIns *ins, const _PyJitRef *args)
{
    return _PyMethodJit_BeEmitOp((MJBlockEmit *)ctx, ins->op, ins->rep,
                                 ins->field, ins->imm, args, ins->nargs);
}

static int
be_rewrite_can_apply(void *ctx, const _PyJitRewrite *rw, uint32_t need_ins)
{
    (void)rw;
    MJBlockEmit *be = (MJBlockEmit *)ctx;
    if (be->m->failed) {
        return -1;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid));
    if (_PyJitIR_Error(ir)) {
        return -1;
    }
    if (need_ins > 0 && _PyJitIR_NIns(ir) + need_ins > _PyJIT_MAX_INS) {
        return 0;
    }
    return 1;
}

static int
be_apply_rewrite(MJBlockEmit *be, const _PyJitRewrite *rw, _PyJitRef *out_ref)
{
    const JitRewriteSink sink = {
        .ctx = be,
        .constant = be_rewrite_const,
        .emit = be_rewrite_emit,
        .can_apply = be_rewrite_can_apply,
        .allowed_mode = _PyJIT_MODE_METHOD,
        .allowed_stage = _PyJIT_STAGE_EXPANDED,
    };
    return _PyJitSimplify_ApplyRewriteInline(rw, &sink, out_ref);
}

/* Try to fold / CSE an op within the current EBB; returns _PyJIT_NO_REF if not folded. */
_PyJitRef
_PyMethodJit_BeTryFoldOp(MJBlockEmit *be, uint16_t op, uint8_t rep, uint16_t field, int64_t imm,
                         const _PyJitRef *args, int nargs)
{
    if (be->m->failed) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef cfold = be_try_fold_const_op(be, op, rep, field, imm, args, nargs);
    if (cfold != _PyJIT_NO_REF) {
        return cfold;
    }
    const _PyJitIR *ir = _PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid));

    if (_PyJitSimplify_OpHasPattern(op)) {
        _PyJitIns proto = {0};
        proto.op = op;
        proto.rep = rep;
        proto.field = field;
        proto.imm = imm;
        proto.nargs = (uint8_t)nargs;
        _PyJitFactQuery fq = {mj_ebb_fact_query, be, NULL};
        _PyJitRewrite rw;
        if (_PyJitSimplify_Pattern(ir, &proto, args, &fq, &rw)) {
            _PyJitRef out = _PyJIT_NO_REF;
            int rc = be_apply_rewrite(be, &rw, &out);
            if (rc == 1) {
                return out;
            }
            if (rc < 0) {
                return _PyJIT_NO_REF;
            }
        }
    }

    MJEbbState *ebb = be->ebb;
    if (ebb == NULL) {
        return _PyJIT_NO_REF;
    }

    if (nargs == 2 && (_PyJitFold_IsCompareOp(op) || op == _PyJIT_OP_obj_AddressAt)) {
        JitInsSpan sp = _PyJitIR_Span(ir);
        int is_cmp = _PyJitFold_IsCompareOp(op);
        int c0 = args[0] < sp.n && sp.ins[args[0]].op == _PyJIT_OP_core_Const;
        int c1 = args[1] < sp.n && sp.ins[args[1]].op == _PyJIT_OP_core_Const;
        for (uint16_t i = 0; i < ebb->nexprs; i++) {
            const MJEbbExpr *e = &ebb->exprs[i];
            if (e->op != op) {
                continue;
            }
            int m0 = (e->a0 == args[0]) || (c0 && e->has_c0 && e->c0 == sp.ins[args[0]].imm);
            int m1 = (e->a1 == args[1]) || (c1 && e->has_c1 && e->c1 == sp.ins[args[1]].imm);
            if (m0 && m1) {
                if (is_cmp && e->val < ebb->nrefs && ebb->known_true[e->val]) {
                    return _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 1);
                }
                return e->val;
            }
        }
        return _PyJIT_NO_REF;
    }

    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (info->ntests > 0 || info->nsufficient > 0) {
        int known_arg = -1;
        int tres = _PyJitFold_TestByFacts(info, args, nargs, mj_ebb_fact_query,
                                          be, NULL, &known_arg);
        if (tres == 0 || tres == 1) {
            return _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, tres);
        }
        if (known_arg >= 0 && nargs == 2) {
            _PyJitRef other = args[1 - known_arg];
            _PyJitRef narrowed[2] = {other, other};
            return _PyMethodJit_BeEmitOp(be, op, rep, field, imm, narrowed, 2);
        }
    }

    switch (op) {
        case _PyJIT_OP_val_AsDouble:
            if (nargs == 1 && args[0] < ebb->nrefs &&
                ebb->f64_of[args[0]] != _PyJIT_NO_REF) {
                return ebb->f64_of[args[0]];
            }
            return _PyJIT_NO_REF;
        case _PyJIT_OP_val_IntScaled:
            if (nargs == 1 && args[0] < ebb->nrefs &&
                ebb->int_of[args[0]] != _PyJIT_NO_REF) {
                return ebb->int_of[args[0]];
            }
            return _PyJIT_NO_REF;
        case _PyJIT_OP_val_AsObject:
            if (nargs == 1 && args[0] < ebb->nrefs &&
                ebb->as_obj[args[0]] != _PyJIT_NO_REF) {
                return ebb->as_obj[args[0]];
            }
            return _PyJIT_NO_REF;
        case _PyJIT_OP_val_IntIndex:
            if (nargs == 1 && args[0] < ebb->nrefs &&
                ebb->int_of[args[0]] != _PyJIT_NO_REF) {
                _PyJitRef s = ebb->int_of[args[0]];
                return ebb_emit_node(be, _PyJitB_val_ScaledIndex(s), _PyJIT_REP_SIZE);
            }
            return _PyJIT_NO_REF;
        default:
            if (_PyJitOp_IsFieldOp(op) && _PyJitOp_IsLoad(op) &&
                nargs == 1 && ebb_field_is_cacheable(field, imm))
            {
                JitInsSpan sp = _PyJitIR_Span(ir);
                int oc = args[0] < sp.n && sp.ins[args[0]].op == _PyJIT_OP_core_Const;
                int64_t ocv = oc ? sp.ins[args[0]].imm : 0;
                for (uint16_t i = 0; i < ebb->nfields; i++) {
                    const MJEbbField *f = &ebb->fields[i];
                    if (f->field == field && f->imm == imm &&
                        (f->obj == args[0] || (oc && f->obj_is_const && f->obj_const == ocv)) &&
                        sp.ins[f->val].rep == rep) {
                        return f->val;
                    }
                }
            }
            return _PyJIT_NO_REF;
    }
}

void
_PyMethodJit_BeRecordOpResult(MJBlockEmit *be, uint16_t op, uint8_t rep, uint16_t field, int64_t imm,
                              const _PyJitRef *args, int nargs, _PyJitRef r)
{
    MJEbbState *ebb = be->ebb;
    if (ebb == NULL || r == _PyJIT_NO_REF) {
        return;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (_PyJitOp_IsStore(op)) {
        if (_PyJitOp_IsTplSlot(op)) {
            if (nargs == 1 && imm >= 0 && imm < MJ_EBB_MAX_TPL) {
                ebb_init_tpl(ebb, (uint16_t)imm);
                ebb->tpl_val[imm] = args[0];
            }
            return;
        }
        if (_PyJitOp_IsRawMem(op)) {
            /* A raw-offset memory store may alias any mutable field. */
            ebb_invalidate_memory(ebb, 0);
            return;
        }
        if (_PyJitOp_IsFieldOp(op)) {
            if (op == _PyJIT_OP_frame_WriteSlot && nargs >= 2 && args[0] == be->frame) {
                if (nargs == 2 && imm >= 0 && imm < MJ_EBB_MAX_SLOTS) {
                    ebb_init_slot(ebb, (int)imm);
                    ebb->slot_val[imm] = args[1];
                }
                else {
                    ebb->nslots_used = 0;
                }
            }
            else if (nargs == 2 && ebb_field_is_cacheable(field, imm) &&
                     field >= _PyJIT_FIELD_AttrRecipe_type_version &&
                     field <= _PyJIT_FIELD_AttrRecipe_class_value) {
                /* Forward freshly initialized AttrRecipe fields in the same block,
                 * invalidating any other cached entries for this field on alias. */
                ebb_invalidate_field(ebb, field);
                if (ebb->nfields < MJ_EBB_MAX_FIELDS) {
                    int oc = sp.ins[args[0]].op == _PyJIT_OP_core_Const;
                    ebb->fields[ebb->nfields++] = (MJEbbField){
                        .field = field,
                        .obj = args[0],
                        .obj_const = oc ? sp.ins[args[0]].imm : 0,
                        .obj_is_const = (uint8_t)oc,
                        .imm = imm,
                        .val = args[1],
                    };
                }
            }
            else if (ebb_field_is_cacheable(field, imm)) {
                ebb_invalidate_field(ebb, field);
            }
            return;
        }
    }
    if (nargs == 2 && (_PyJitFold_IsCompareOp(op) || op == _PyJIT_OP_obj_AddressAt)) {
        if (ebb->nexprs < MJ_EBB_MAX_EXPRS) {
            int c0 = sp.ins[args[0]].op == _PyJIT_OP_core_Const;
            int c1 = sp.ins[args[1]].op == _PyJIT_OP_core_Const;
            ebb->exprs[ebb->nexprs++] = (MJEbbExpr){
                .op = op,
                .rep = rep,
                .a0 = args[0],
                .a1 = args[1],
                .c0 = c0 ? sp.ins[args[0]].imm : 0,
                .c1 = c1 ? sp.ins[args[1]].imm : 0,
                .has_c0 = (uint8_t)c0,
                .has_c1 = (uint8_t)c1,
                .val = r,
            };
        }
        return;
    }
    if (_PyJitOp_IsFieldOp(op) && _PyJitOp_IsLoad(op)) {
        if (field == _PyJIT_FIELD_Interp_common_consts && r < MJ_EBB_MAX_REFS) {
            _PyMethodJit_EbbInitRef(ebb, r);
            ebb->flags[r] |= MJ_FACT_UNCOUNTED;
        }
        if (nargs == 1 && ebb_field_is_cacheable(field, imm) &&
            ebb->nfields < MJ_EBB_MAX_FIELDS) {
            int oc = sp.ins[args[0]].op == _PyJIT_OP_core_Const;
            ebb->fields[ebb->nfields++] = (MJEbbField){
                .field = field,
                .obj = args[0],
                .obj_const = oc ? sp.ins[args[0]].imm : 0,
                .obj_is_const = (uint8_t)oc,
                .imm = imm,
                .val = r,
            };
        }
        return;
    }
    switch (op) {
        case _PyJIT_OP_val_AsDouble:
            if (nargs == 1 && args[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, args[0]);
                ebb->f64_of[args[0]] = r;
            }
            break;
        case _PyJIT_OP_val_IntScaled:
            if (nargs == 1 && args[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, args[0]);
                ebb->int_of[args[0]] = r;
            }
            break;
        case _PyJIT_OP_val_AsObject:
            if (nargs == 1 && args[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, args[0]);
                ebb->as_obj[args[0]] = r;
            }
            break;
        case _PyJIT_OP_val_FromIntScaled:
            if (r < MJ_EBB_MAX_REFS && nargs == 1) {
                _PyMethodJit_EbbInitRef(ebb, r);
                ebb->flags[r] |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                ebb->int_of[r] = args[0];
            }
            break;
        case _PyJIT_OP_val_FromInlineInt:
            if (r < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, r);
                ebb->flags[r] |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
            }
            break;
        case _PyJIT_OP_val_FloatWord:
            if (r < MJ_EBB_MAX_REFS && nargs == 1) {
                _PyMethodJit_EbbInitRef(ebb, r);
                ebb->flags[r] |= MJ_FACT_FLOAT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                ebb->f64_of[r] = args[0];
            }
            break;
        default: {
            const _PyJitOpInfo *info = &_PyJit_Ops[op];
            if (r < MJ_EBB_MAX_REFS && rep == _PyJIT_REP_WORD) {
                uint8_t add = 0;
                for (int ei = 0; ei < info->nensures; ei++) {
                    if (info->ensures[ei].ncase != 0 ||
                        info->ensures[ei].subject != _PyJIT_FACT_RESULT) {
                        continue;
                    }
                    switch (info->ensures[ei].fact) {
                        case _PyJIT_FACT_IMMORTAL:
                        case _PyJIT_FACT_TAGGED_INDEX:
                            add |= MJ_FACT_UNCOUNTED;
                            break;
                        case _PyJIT_FACT_INLINE_INT:
                            add |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                            break;
                        case _PyJIT_FACT_INLINE_FLOAT:
                            add |= MJ_FACT_FLOAT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                            break;
                        case _PyJIT_FACT_EXACT:
                            if (info->ensures[ei].type != (const void *)&PyLong_Type &&
                                info->ensures[ei].type != (const void *)&PyFloat_Type)
                            {
                                add |= MJ_FACT_OBJECT;
                            }
                            if (info->ensures[ei].type == &PyBool_Type ||
                                info->ensures[ei].type == &_PyNone_Type) {
                                add |= MJ_FACT_UNCOUNTED;
                            }
                            break;
                        case _PyJIT_FACT_OBJECT:
                        case _PyJIT_FACT_COMPACT_ASCII:
                            add |= MJ_FACT_OBJECT;
                            break;
                        default:
                            break;
                    }
                }
                if (add != 0) {
                    _PyMethodJit_EbbInitRef(ebb, r);
                    ebb->flags[r] |= add;
                }
            }
            if (!info->pure &&
                op != _PyJIT_OP_fb_RecordCallTarget &&
                op != _PyJIT_OP_frame_MarkDeparture &&
                op != _PyJIT_OP_own_DrainFence) {
                if (_PyJitOp_MayRunPython(info) ||
                    (info->effects & (_PyJIT_EFFECT_runs_python |
                                      _PyJIT_EFFECT_polls |
                                      _PyJIT_EFFECT_switches_frame |
                                      _PyJIT_EFFECT_releases)) != 0) {
                    ebb_invalidate_memory(ebb, 1);
                    ebb->had_effect = 1;
                }
                else if ((info->effects & _PyJIT_EFFECT_writes) != 0) {
                    int writes_slots =
                        (info->writes[_PyJIT_FIELD_Frame_slots / 64] &
                         (UINT64_C(1) << (_PyJIT_FIELD_Frame_slots % 64))) != 0;
                    if (writes_slots &&
                        (info->writes_through == 0 ||
                         (info->writes_through <= nargs &&
                          args[info->writes_through - 1] == be->frame))) {
                        ebb->nslots_used = 0;
                    }
                    uint16_t out = 0;
                    for (uint16_t i = 0; i < ebb->nfields; i++) {
                        uint16_t f = ebb->fields[i].field;
                        int written = (info->writes[f / 64] &
                                       (UINT64_C(1) << (f % 64))) != 0;
                        if (!written || ebb_field_is_immutable(f)) {
                            ebb->fields[out++] = ebb->fields[i];
                        }
                    }
                    ebb->nfields = out;
                    ebb->globals_valid_ok = 0;
                    ebb->builtins_valid_ok = 0;
                    ebb->had_effect = 1;
                }
            }
            break;
        }
    }
}

/* Single choke point: try fold/CSE -> emit -> record EBB facts/invalidation. */
_PyJitRef
_PyMethodJit_BeEmitOp(MJBlockEmit *be, uint16_t op, uint8_t rep,
                      uint16_t field, int64_t imm,
                      const _PyJitRef *args, int nargs)
{
    if (be->m->failed) {
        return _PyJIT_NO_REF;
    }
    if (rep != _PyJIT_REP_NONE &&
        (_PyJit_Ops[op].lowering != _PyJIT_LOWER_CALL || _PyJit_Ops[op].pure)) {
        _PyJitRef folded = _PyMethodJit_BeTryFoldOp(
            be, op, rep, field, imm, args, nargs);
        if (folded != _PyJIT_NO_REF) {
            return folded;
        }
    }
    _PyJitIns ins = {
        .op = op,
        .rep = rep,
        .nargs = (uint8_t)nargs,
        .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF,
        .snap = _PyJIT_NO_SNAP,
        .field = field,
        .imm = imm,
    };
    _PyJitRef r = _PyMethodJit_BeEmit(be, &ins, args);
    _PyMethodJit_BeRecordOpResult(be, op, rep, field, imm, args, nargs, r);
    return r;
}

_PyJitRef
_PyMethodJit_BeEmitUnary(MJBlockEmit *be, uint16_t op, uint8_t rep, _PyJitRef a)
{
    _PyJitRef args[1] = {a};
    return _PyMethodJit_BeEmitOp(be, op, rep, 0, 0, args, 1);
}

_PyJitRef
_PyMethodJit_BeEmitBinop(MJBlockEmit *be, uint16_t op, uint8_t rep,
                         _PyJitRef a, _PyJitRef b)
{
    _PyJitRef args[2] = {a, b};
    return _PyMethodJit_BeEmitOp(be, op, rep, 0, 0, args, 2);
}

int
_PyMethodJit_BeEmitGuard(MJBlockEmit *be, _PyJitRef cond, int32_t target_bid)
{
    if (be->m->failed || cond == _PyJIT_NO_REF) {
        return -1;
    }
    JitInsSpan sp = _PyJitIR_Span(_PyMethodCfg_BlockIR(be->m, jit_block_id(be->bid)));
    if (cond < sp.n && sp.ins[cond].op == _PyJIT_OP_core_Const &&
        sp.ins[cond].imm != 0) {
        be->m->stats.const_guards_folded++;
        _PyMethodCfg_OrAnnotFlags(be->m, jit_block_id(be->bid),
                                  MJ_ANNOT_F_CONST_GUARD_FOLD);
        return 0;
    }
    int g = _PyMethodCfg_AddGuard(be->m, jit_block_id(be->bid),
                                  jit_block_id(target_bid));
    if (g < 0) {
        return -1;
    }
    _PyJitNode gn = _PyJitB_core_Guard(cond);
    gn.ins.snap = (uint16_t)g;
    (void)ebb_emit_raw(be, gn, _PyJIT_REP_NONE);
    return be->m->failed ? -1 : 0;
}

int
_PyMethodJit_BeEmitDrainFence(MJBlockEmit *be, int32_t target_bid, int check_switch)
{
    if (be->m->failed) {
        return -1;
    }
    int g = _PyMethodCfg_AddGuard(be->m, jit_block_id(be->bid),
                                  jit_block_id(target_bid));
    if (g < 0) {
        return -1;
    }
    _PyJitNode fn = _PyJitB_own_DrainFence(
        check_switch ? _PyJIT_DRAIN_FENCE_SWITCH : _PyJIT_DRAIN_FENCE_FINALIZERS);
    fn.ins.snap = (uint16_t)g;
    (void)ebb_emit_raw(be, fn, _PyJIT_REP_NONE);
    return be->m->failed ? -1 : 0;
}

_PyJitRef
_PyMethodJit_BeLoadFieldCached(MJBlockEmit *be, _PyJitRef obj, _PyJitFieldId field,
                               uint8_t rep, int64_t imm)
{
    return ebb_emit_node(be, _PyJitB_FieldLoad(obj, _PyJIT_NO_REF, field, imm), rep);
}

_PyJitRef
_PyMethodJit_BeLoadFieldIndexed(MJBlockEmit *be, _PyJitRef obj, _PyJitRef idx,
                                _PyJitFieldId field, uint8_t rep)
{
    return ebb_emit_node(be, _PyJitB_FieldLoad(obj, idx, field, -1), rep);
}

void
_PyMethodJit_BeStoreField(MJBlockEmit *be, _PyJitRef obj, _PyJitFieldId field,
                          int64_t imm, _PyJitRef val)
{
    (void)ebb_emit_node(
        be, _PyJitB_FieldStore(obj, _PyJIT_NO_REF, val, field, imm),
        _PyJIT_REP_NONE);
}

void
_PyMethodJit_BeLoadCFunctionTarget(MJBlockEmit *be, _PyJitRef cf,
                                   _PyJitRef *meth_out, _PyJitRef *self_out)
{
    _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
        be, cf, JIT_FIELD(CFunction_ml), _PyJIT_REP_PTR, -1);
    *meth_out = _PyMethodJit_BeLoadFieldCached(
        be, ml, JIT_FIELD(MethodDef_meth), _PyJIT_REP_PTR, -1);
    *self_out = _PyMethodJit_BeLoadFieldCached(
        be, cf, JIT_FIELD(CFunction_self), _PyJIT_REP_WORD, -1);
}

void
_PyMethodJit_BeInitField(MJBlockEmit *be, _PyJitRef obj, _PyJitFieldId field,
                         int64_t imm, _PyJitRef val)
{
    (void)ebb_emit_node(
        be, _PyJitB_FieldInit(obj, _PyJIT_NO_REF, val, field, imm),
        _PyJIT_REP_NONE);
}

void
_PyMethodJit_BeInitFieldIndexed(MJBlockEmit *be, _PyJitRef obj, _PyJitRef idx,
                                _PyJitFieldId field, _PyJitRef val)
{
    (void)ebb_emit_node(
        be, _PyJitB_FieldInit(obj, idx, val, field, -1), _PyJIT_REP_NONE);
}

void
_PyMethodJit_BeInitChildFrameHeader(MJBlockEmit *be, _PyJitRef child,
                                    _PyJitRef parent, _PyJitRef code_ref,
                                    _PyJitRef words_ref, _PyJitRef func_val,
                                    int borrow_fn)
{
    static_assert(offsetof(_PyInterpreterFrame, depth) == 56 &&
                  offsetof(_PyInterpreterFrame, return_slot) == 60 &&
                  offsetof(_PyInterpreterFrame, owner) == 62 &&
                  offsetof(_PyInterpreterFrame, flags) == 63 &&
                  FRAME_OWNED_BY_THREAD == 0,
                  "BeInitChildFrameHeader assumes packed 64-byte frame header");
    if (code_ref != _PyJIT_NO_REF) {
        _PyMethodJit_BeInitField(be, child, JIT_FIELD(Frame_executable),
                                 -1, code_ref);
    }
    _PyMethodJit_BeInitField(be, child, JIT_FIELD(Frame_previous), -1, parent);
    _PyMethodJit_BeInitField(be, child, JIT_FIELD(Frame_funcobj), -1, func_val);
    _PyMethodJit_BeInitField(be, child, JIT_FIELD(Frame_frame_obj), -1,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0));
    if (words_ref != _PyJIT_NO_REF) {
        _PyMethodJit_BeInitField(be, child, JIT_FIELD(Frame_instr_ptr),
                                 -1, words_ref);
        _PyMethodJit_BeStoreAtOff(
            be, child, (int64_t)offsetof(_PyInterpreterFrame, ir_words), words_ref);
    }
    _PyJitRef depth = _PyMethodJit_BeLoadFieldCached(
        be, parent, JIT_FIELD(Frame_depth), _PyJIT_REP_I64, -1);
    _PyJitRef deeper = ebb_emit_node(
        be, _PyJitB_arith_Add(depth, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)),
        _PyJIT_REP_I64);
    /* Collapsed 64-bit store writes depth(4B), return_slot(2B=0),
     * owner(1B=FRAME_OWNED_BY_THREAD=0), flags(1B=0). */
    _PyMethodJit_BeStoreAtOff(
        be, child, (int64_t)offsetof(_PyInterpreterFrame, depth), deeper);
    if (borrow_fn) {
        _PyMethodJit_BeInitField(
            be, child, JIT_FIELD(Frame_flags), -1,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 (int64_t)_PyFRAME_F_BORROWED_FUNC));
    }
}

void
_PyMethodJit_BeLinkCalleeFrame(MJBlockEmit *be, _PyJitRef tstate,
                               _PyJitRef parent, _PyJitRef child,
                               int dst_slot, const _PyIRWord *ret_pc)
{
    if (dst_slot >= 0) {
        (void)ebb_emit_node(
            be,
            _PyJitB_frame_WriteHdr(
                parent, _PyJIT_NO_REF,
                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)dst_slot),
                _PyJIT_FIELD_Frame_return_slot, -1),
            _PyJIT_REP_NONE);
    }
    (void)ebb_emit_node(
        be,
        _PyJitB_frame_WriteHdr(
            parent, _PyJIT_NO_REF,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)ret_pc),
            _PyJIT_FIELD_Frame_return_pc, -1),
        _PyJIT_REP_NONE);
    (void)ebb_emit_node(
        be,
        _PyJitB_thread_Write(tstate, _PyJIT_NO_REF, child,
                             _PyJIT_FIELD_Thread_current_frame, -1),
        _PyJIT_REP_NONE);
}

/* Load an 8-byte value at base_ptr + byte_off */
_PyJitRef
_PyMethodJit_BeLoadAtOff(MJBlockEmit *be, _PyJitRef base_ptr, int64_t byte_off, uint8_t rep)
{
    return ebb_emit_node(be, _PyJitB_mem_Load64(base_ptr, byte_off), rep);
}

/* Load an unsigned 32-bit value at base_ptr + byte_off */
_PyJitRef
_PyMethodJit_BeLoadU32At(MJBlockEmit *be, _PyJitRef base_ptr, int64_t byte_off)
{
    return ebb_emit_node(be, _PyJitB_mem_Load32(base_ptr, byte_off), _PyJIT_REP_I64);
}

/* Load an unsigned 16-bit value at base_ptr + byte_off */
_PyJitRef
_PyMethodJit_BeLoadU16At(MJBlockEmit *be, _PyJitRef base_ptr, int64_t byte_off)
{
    return ebb_emit_node(be, _PyJitB_mem_Load16(base_ptr, byte_off), _PyJIT_REP_I64);
}

/* Load an unsigned 8-bit value at base_ptr + byte_off */
_PyJitRef
_PyMethodJit_BeLoadU8At(MJBlockEmit *be, _PyJitRef base_ptr, int64_t byte_off)
{
    return ebb_emit_node(be, _PyJitB_mem_Load8(base_ptr, byte_off), _PyJIT_REP_I64);
}

/* Store an 8-byte value at base_ptr + byte_off */
void
_PyMethodJit_BeStoreAtOff(MJBlockEmit *be, _PyJitRef base_ptr, int64_t byte_off, _PyJitRef val)
{
    (void)ebb_emit_node(be, _PyJitB_mem_Store64(base_ptr, val, byte_off), _PyJIT_REP_NONE);
}

/* Store an owned 8-byte value at base_ptr + byte_off, transferring ownership
 * of `val` into the destination slot in accordance with _PyJitIR_Spends(). */
void
_PyMethodJit_BeStoreOwnedAtOff(MJBlockEmit *be, _PyJitRef base_ptr, int64_t byte_off, _PyJitRef val)
{
    _PyJitRef ref = ebb_emit_node(
        be, _PyJitB_mem_Store64(base_ptr, val, byte_off), _PyJIT_REP_NONE);
    _PyJitIR *ir = _PyMethodCfg_BlockIRMut(be->m, jit_block_id(be->bid));
    if (ref < _PyJitIR_NIns(ir)) {
        _PyJitIR_SetInsOwn(ir, ref, _PyJIT_OWN_OWNED, _PyJIT_NO_REF);
    }
}

/* Store a 4-byte value at base_ptr + byte_off */
void
_PyMethodJit_BeStoreU32At(MJBlockEmit *be, _PyJitRef base_ptr, int64_t byte_off, _PyJitRef val)
{
    (void)ebb_emit_node(be, _PyJitB_mem_Store32(base_ptr, val, byte_off), _PyJIT_REP_NONE);
}

/* Guard strict datastack headroom matching _PyThreadState_HasStackSpace():
 * `need_bytes < (datastack_limit - datastack_top)`, preserving the strict
 * `datastack_top < datastack_limit` invariant after pushing the callee frame. */
int
_PyMethodJit_BeEmitFrameSpaceGuard(MJBlockEmit *be, _PyJitRef tstate,
                                   int64_t need_bytes, int32_t fallback_bid)
{
    _PyJitRef top = _PyMethodJit_BeLoadFieldCached(
        be, tstate, JIT_FIELD(Thread_datastack_top), _PyJIT_REP_PTR, -1);
    _PyJitRef lim = _PyMethodJit_BeLoadFieldCached(
        be, tstate, JIT_FIELD(Thread_datastack_limit), _PyJIT_REP_PTR, -1);
    _PyJitRef avail = ebb_emit_node(be, _PyJitB_arith_Sub(lim, top), _PyJIT_REP_PTR);
    _PyJitRef fits = ebb_emit_node(
        be, _PyJitB_arith_LtU(_PyMethodJit_BeConst(be, _PyJIT_REP_I64, need_bytes), avail),
        _PyJIT_REP_BOOL);
    return _PyMethodJit_BeEmitGuard(be, fits, fallback_bid);
}

/* Guard that frame slot `slot` holds NULL, an inline scalar, None, or a bool
 * so closing it cannot drop a heap refcount or run __del__/weakref callbacks. */
int
_PyMethodJit_BeEmitSlotNoObjectCloseGuard(MJBlockEmit *be, int slot,
                                          int32_t bail_bid)
{
    _PyJitRef v = _PyMethodJit_BeLoadHome(be, slot);
    _PyJitRef is_zero = ebb_emit_node(
        be, _PyJitB_arith_Eq(v, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0)),
        _PyJIT_REP_BOOL);
    _PyJitRef is_obj = ebb_emit_node(be, _PyJitB_val_IsObject(v), _PyJIT_REP_BOOL);
    _PyJitRef not_obj = ebb_emit_node(
        be, _PyJitB_arith_Eq(is_obj, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0)),
        _PyJIT_REP_BOOL);
    _PyJitRef is_none = ebb_emit_node(be, _PyJitB_val_ExactNone(v), _PyJIT_REP_BOOL);
    _PyJitRef is_bool = ebb_emit_node(be, _PyJitB_val_ExactBool(v), _PyJIT_REP_BOOL);
    _PyJitRef safe0 = ebb_emit_node(be, _PyJitB_arith_Or(is_zero, not_obj), _PyJIT_REP_BOOL);
    _PyJitRef safe1 = ebb_emit_node(be, _PyJitB_arith_Or(is_none, is_bool), _PyJIT_REP_BOOL);
    _PyJitRef safe = ebb_emit_node(be, _PyJitB_arith_Or(safe0, safe1), _PyJIT_REP_BOOL);
    return _PyMethodJit_BeEmitGuard(be, safe, bail_bid);
}

#endif  /* _PY_JIT_SUPPORTED */
