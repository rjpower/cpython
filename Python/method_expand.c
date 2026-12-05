/* Generic .rop template expander for the method JIT (Python/method_expand.c).
 *
 * Expands each lowerable IR word of a _PyCodeExec directly from its _PyTraceTpl
 * (Python/generated_trace_templates.h) into block-local _PyTraceIR blocks
 * connected by flat CFG edges (MJBlock).
 *
 * Canonical memory invariant:
 *   Every Python frame slot lives in frame->slots[s] at every block boundary,
 *   branch, C call, guard, and exit.  Writes (HOME_WRITE, HOME_CLEAR, TAKE,
 *   EVICT) update frame->slots[s] immediately, so guard misses and exceptions
 *   require zero snapshot reconstruction.  Template-internal cross-block SSA
 *   values travel in dedicated stack slots ([rsp + tpl_off + 8 * idx]) via
 *   trace.Slot(0). */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_finalizer_queue.h"
#include "pycore_frame.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_trace_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "method_jit_internal.h"
#include "trace_template.h"

#define MJ_MAX_TPL_BLOCKS 128
#define MJ_REF_RECIPE 0xF000u

typedef MJBlockEmit BlockEmit;

static void
ebb_init_slot(MJEbbState *ebb, int slot)
{
    if (ebb == NULL || slot < 0 || slot >= MJ_EBB_MAX_SLOTS) {
        return;
    }
    while (ebb->nslots_used <= (uint8_t)slot) {
        ebb->slot_val[ebb->nslots_used++] = _PyTRACE_NO_REF;
    }
}

static void
ebb_init_tpl(MJEbbState *ebb, uint16_t slot)
{
    if (ebb == NULL || slot >= MJ_EBB_MAX_TPL) {
        return;
    }
    while (ebb->ntpl_used <= (uint8_t)slot) {
        ebb->tpl_val[ebb->ntpl_used++] = _PyTRACE_NO_REF;
    }
}

static void
ebb_clear_tpl(MJEbbState *ebb)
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
}

void
_PyMethodJit_EbbInitRef(MJEbbState *ebb, _PyTraceRef r)
{
    if (ebb == NULL || r >= MJ_EBB_MAX_REFS) {
        return;
    }
    while (ebb->nrefs <= r) {
        uint32_t idx = ebb->nrefs++;
        ebb->flags[idx] = 0;
        ebb->known_true[idx] = 0;
        ebb->f64_of[idx] = _PyTRACE_NO_REF;
        ebb->int_of[idx] = _PyTRACE_NO_REF;
        ebb->as_obj[idx] = _PyTRACE_NO_REF;
    }
}

static int
ebb_field_is_cacheable(uint16_t field)
{
    switch (field) {
        case _PyTRACE_FIELD_Object_type:
        case _PyTRACE_FIELD_Type_version:
        case _PyTRACE_FIELD_Type_basicsize:
        case _PyTRACE_FIELD_Type_flags:
        case _PyTRACE_FIELD_InlineValues_shape:
        case _PyTRACE_FIELD_Frame_previous:
        case _PyTRACE_FIELD_Frame_globals:
        case _PyTRACE_FIELD_Frame_executable:
        case _PyTRACE_FIELD_Frame_depth:
        case _PyTRACE_FIELD_Function_globals:
        case _PyTRACE_FIELD_Function_code:
        case _PyTRACE_FIELD_Dict_keys:
        case _PyTRACE_FIELD_DictKeys_version:
        case _PyTRACE_FIELD_List_size:
        case _PyTRACE_FIELD_List_items:
        case _PyTRACE_FIELD_Tuple_size:
        case _PyTRACE_FIELD_AttrEntry_type_version:
        case _PyTRACE_FIELD_AttrEntry_kind:
        case _PyTRACE_FIELD_AttrEntry_shape:
        case _PyTRACE_FIELD_AttrEntry_offset:
        case _PyTRACE_FIELD_AttrRecipe_type_version:
        case _PyTRACE_FIELD_AttrRecipe_aux:
        case _PyTRACE_FIELD_AttrRecipe_offset:
        case _PyTRACE_FIELD_AttrRecipe_read_kind:
        case _PyTRACE_FIELD_AttrRecipe_values_layout:
        case _PyTRACE_FIELD_AttrRecipe_class_value:
            return 1;
        default:
            return 0;
    }
}

static int
ebb_field_is_immutable(uint16_t field)
{
    switch (field) {
        case _PyTRACE_FIELD_Frame_previous:
        case _PyTRACE_FIELD_Frame_globals:
        case _PyTRACE_FIELD_Frame_executable:
        case _PyTRACE_FIELD_Frame_depth:
        case _PyTRACE_FIELD_Type_basicsize:
        case _PyTRACE_FIELD_Tuple_size:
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
    uint16_t out = 0;
    for (uint16_t i = 0; i < ebb->nfields; i++) {
        if (ebb_field_is_immutable(ebb->fields[i].field)) {
            ebb->fields[out++] = ebb->fields[i];
        }
    }
    ebb->nfields = out;
}

static void
ebb_record_const(MJEbbState *ebb, _PyTraceRef r, uint8_t rep, int64_t val)
{
    if (ebb == NULL || r >= MJ_EBB_MAX_REFS || rep != _PyTRACE_REP_WORD) {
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
ebb_record_guard_true(MJEbbState *ebb, const _PyTraceIR *ir, _PyTraceRef cond)
{
    if (ebb == NULL || cond >= ir->nins) {
        return;
    }
    if (cond < MJ_EBB_MAX_REFS) {
        _PyMethodJit_EbbInitRef(ebb, cond);
        ebb->known_true[cond] = 1;
    }
    const _PyTraceIns *ci = &ir->ins[cond];
    const _PyTraceRef *ca = _PyTraceIR_Operands(ir, ci);
    switch (ci->op) {
        case _PyTRACE_OP_val_ExactInt:
        case _PyTRACE_OP_val_InlineIntKey:
            if (ci->nargs >= 1 && ca[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, ca[0]);
                ebb->flags[ca[0]] |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
            }
            break;
        case _PyTRACE_OP_val_BothInlineInt:
            if (ci->nargs >= 2) {
                for (int i = 0; i < 2; i++) {
                    if (ca[i] < MJ_EBB_MAX_REFS) {
                        _PyMethodJit_EbbInitRef(ebb, ca[i]);
                        ebb->flags[ca[i]] |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                    }
                }
            }
            break;
        case _PyTRACE_OP_val_BothInlineFloat:
            if (ci->nargs >= 2) {
                for (int i = 0; i < 2; i++) {
                    if (ca[i] < MJ_EBB_MAX_REFS) {
                        _PyMethodJit_EbbInitRef(ebb, ca[i]);
                        ebb->flags[ca[i]] |= MJ_FACT_FLOAT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                    }
                }
            }
            break;
        case _PyTRACE_OP_val_FloatOperands:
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
        case _PyTRACE_OP_val_IsNone:
        case _PyTRACE_OP_val_ExactNone:
        case _PyTRACE_OP_val_ExactBool:
            if (ci->nargs >= 1 && ca[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, ca[0]);
                ebb->flags[ca[0]] |= MJ_FACT_UNCOUNTED;
            }
            break;
        case _PyTRACE_OP_val_IsObject:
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
_PyMethodJit_EbbFlags(const MJEbbState *ebb, _PyTraceRef r)
{
    if (ebb == NULL || r >= ebb->nrefs) {
        return 0;
    }
    return ebb->flags[r];
}

/* ---- Block-local IR emission helpers ----------------------------------- */

static inline MJBlock *
be_block(BlockEmit *be)
{
    return &be->m->blocks[be->bid];
}

void
_PyMethodJit_BeInit(BlockEmit *be, MJMethod *m, int32_t bid, uint32_t py_word,
        uint8_t frame_retired, MJEbbState *ebb)
{
    be->m = m;
    be->bid = bid;
    be->thread = _PyTRACE_NO_REF;
    be->frame = _PyTRACE_NO_REF;
    be->tpl_base = _PyTRACE_NO_REF;
    be->ip_published = 0;
    be->frame_retired = frame_retired;
    be->py_word = py_word;
    be->ebb = ebb;
    if (ebb != NULL) {
        ebb_reset(ebb);
    }
}

_PyTraceRef
_PyMethodJit_BeEmit(BlockEmit *be, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    if (be->m->failed) {
        return _PyTRACE_NO_REF;
    }
    _PyTraceRef dummy = 0;
    _PyTraceIR *ir = be_block(be)->ir;
    _PyTraceRef r = _PyTraceIR_Emit(ir, proto, args != NULL ? args : &dummy);
    if (r == _PyTRACE_NO_REF || ir->error) {
        be->m->failed = 1;
        return _PyTRACE_NO_REF;
    }
    if (be->ebb != NULL) {
        _PyMethodJit_EbbInitRef(be->ebb, r);
        if (proto->op == _PyTRACE_OP_trace_Const) {
            ebb_record_const(be->ebb, r, proto->rep, proto->imm);
        }
        else if (proto->op == _PyTRACE_OP_trace_Guard && proto->nargs >= 1 && args != NULL) {
            ebb_record_guard_true(be->ebb, ir, args[0]);
        }
    }
    return r;
}

_PyTraceRef
_PyMethodJit_BeConst(BlockEmit *be, uint8_t rep, int64_t val)
{
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_trace_Const,
        .rep = rep,
        .nargs = 0,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .imm = val,
    };
    return _PyMethodJit_BeEmit(be, &ins, NULL);
}

_PyTraceRef
_PyMethodJit_BeThread(BlockEmit *be)
{
    if (be->thread == _PyTRACE_NO_REF) {
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_trace_Thread,
            .rep = _PyTRACE_REP_PTR,
            .nargs = 0,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
        };
        be->thread = _PyMethodJit_BeEmit(be, &ins, NULL);
    }
    return be->thread;
}

_PyTraceRef
_PyMethodJit_BeFrame(BlockEmit *be)
{
    if (be->frame == _PyTRACE_NO_REF) {
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_trace_Frame,
            .rep = _PyTRACE_REP_PTR,
            .nargs = 0,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
        };
        be->frame = _PyMethodJit_BeEmit(be, &ins, NULL);
    }
    return be->frame;
}

static _PyTraceRef
be_tpl_base(BlockEmit *be)
{
    if (be->tpl_base == _PyTRACE_NO_REF) {
        /* trace.Slot(0) in method_jit mode returns
         * rsp + tpl_off - offsetof(PyDictValues, values) */
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_trace_Slot,
            .rep = _PyTRACE_REP_PTR,
            .nargs = 0,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
            .imm = 0,
        };
        be->tpl_base = _PyMethodJit_BeEmit(be, &ins, NULL);
    }
    return be->tpl_base;
}

_PyTraceRef
_PyMethodJit_BeLoadTpl(BlockEmit *be, uint16_t slot, uint8_t rep)
{
    uint8_t want_rep = rep == _PyTRACE_REP_NONE ? _PyTRACE_REP_WORD : rep;
    if (be->ebb != NULL && slot < be->ebb->ntpl_used &&
        be->ebb->tpl_val[slot] != _PyTRACE_NO_REF) {
        _PyTraceRef cached = be->ebb->tpl_val[slot];
        if (cached < be_block(be)->ir->nins &&
            be_block(be)->ir->ins[cached].rep == want_rep) {
            return cached;
        }
    }
    _PyTraceRef base = be_tpl_base(be);
    _PyTraceRef args[1] = {base};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_LoadField,
        .rep = want_rep,
        .nargs = 1,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_InlineValues_values,
        .imm = (int64_t)slot,
    };
    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
    if (be->ebb != NULL && slot < MJ_EBB_MAX_TPL && r != _PyTRACE_NO_REF) {
        ebb_init_tpl(be->ebb, slot);
        be->ebb->tpl_val[slot] = r;
    }
    return r;
}

void
_PyMethodJit_BeStoreTpl(BlockEmit *be, uint16_t slot, _PyTraceRef val)
{
    if (val == _PyTRACE_NO_REF) {
        val = _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0);
    }
    _PyTraceRef base = be_tpl_base(be);
    _PyTraceRef args[2] = {base, val};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_InitField,
        .rep = _PyTRACE_REP_NONE,
        .nargs = 2,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_InlineValues_values,
        .imm = (int64_t)slot,
    };
    (void)_PyMethodJit_BeEmit(be, &ins, args);
    if (be->ebb != NULL && slot < MJ_EBB_MAX_TPL) {
        ebb_init_tpl(be->ebb, slot);
        be->ebb->tpl_val[slot] = val;
    }
}

_PyTraceRef
_PyMethodJit_BeLoadHome(BlockEmit *be, int slot)
{
    if (be->m->exec != NULL && be->m->exec->const_image != NULL &&
        slot >= (int)be->m->exec->const_first &&
        slot < (int)(be->m->exec->const_first + be->m->exec->nconst)) {
        PyValueBorrow cv = be->m->exec->const_image[slot - be->m->exec->const_first];
        return _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, (int64_t)_PyValue_Word(cv));
    }
    if (be->ebb != NULL && slot >= 0 && slot < (int)be->ebb->nslots_used &&
        be->ebb->slot_val[slot] != _PyTRACE_NO_REF) {
        return be->ebb->slot_val[slot];
    }
    _PyTraceRef frame = _PyMethodJit_BeFrame(be);
    _PyTraceRef args[1] = {frame};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_LoadField,
        .rep = _PyTRACE_REP_WORD,
        .nargs = 1,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Frame_slots,
        .imm = (int64_t)slot,
    };
    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
    if (be->ebb != NULL && slot >= 0 && slot < MJ_EBB_MAX_SLOTS && r != _PyTRACE_NO_REF) {
        ebb_init_slot(be->ebb, slot);
        be->ebb->slot_val[slot] = r;
    }
    return r;
}

void
_PyMethodJit_BeStoreHome(BlockEmit *be, int slot, _PyTraceRef val)
{
    _PyTraceRef frame = _PyMethodJit_BeFrame(be);
    _PyTraceRef args[2] = {frame, val};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_InitField,
        .rep = _PyTRACE_REP_NONE,
        .nargs = 2,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Frame_slots,
        .imm = (int64_t)slot,
    };
    (void)_PyMethodJit_BeEmit(be, &ins, args);
    if (be->ebb != NULL && slot >= 0 && slot < MJ_EBB_MAX_SLOTS) {
        ebb_init_slot(be->ebb, slot);
        be->ebb->slot_val[slot] = val;
    }
}

static void
be_publish_ip(BlockEmit *be)
{
    if (be->ip_published || be->frame_retired) {
        return;
    }
    _PyTraceRef frame = _PyMethodJit_BeFrame(be);
    _PyTraceRef ip = _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR,
                              (int64_t)(uintptr_t)&be->m->words[be->py_word]);
    _PyTraceRef args[2] = {frame, ip};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_StoreField,
        .rep = _PyTRACE_REP_NONE,
        .nargs = 2,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Frame_instr_ptr,
        .imm = -1,
    };
    (void)_PyMethodJit_BeEmit(be, &ins, args);
    be->ip_published = 1;
}

_PyTraceRef
_PyMethodJit_BeDup(BlockEmit *be, _PyTraceRef v)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return v;
    }
    _PyTraceRef args[1] = {v};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_own_Dup,
        .rep = _PyTRACE_REP_WORD,
        .nargs = 1,
        .own = _PyTRACE_OWN_OWNED,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
    if (be->ebb != NULL && v < be->ebb->nrefs && r < MJ_EBB_MAX_REFS) {
        _PyMethodJit_EbbInitRef(be->ebb, r);
        be->ebb->flags[r] = be->ebb->flags[v];
        be->ebb->f64_of[r] = be->ebb->f64_of[v];
        be->ebb->int_of[r] = be->ebb->int_of[v];
        be->ebb->as_obj[r] = be->ebb->as_obj[v];
    }
    return r;
}

static void
be_close_ex(BlockEmit *be, _PyTraceRef v, int nodrain)
{
    if (be->ebb != NULL && (_PyMethodJit_EbbFlags(be->ebb, v) & MJ_FACT_UNCOUNTED)) {
        return;
    }
    be_publish_ip(be);
    _PyTraceRef args[1] = {v};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_own_Close,
        .rep = _PyTRACE_REP_NONE,
        .nargs = 1,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .imm = nodrain ? 1 : 0,
    };
    (void)_PyMethodJit_BeEmit(be, &ins, args);
    if (be->ebb != NULL) {
        ebb_invalidate_memory(be->ebb, 1);
        be->ebb->had_effect = 1;
    }
}

void
_PyMethodJit_BeClose(BlockEmit *be, _PyTraceRef v)
{
    be_close_ex(be, v, 0);
}

/* Try to fold / CSE an op within the current EBB; returns _PyTRACE_NO_REF if not folded. */
_PyTraceRef
_PyMethodJit_BeTryFoldOp(BlockEmit *be, uint16_t op, uint8_t rep, uint16_t field, int64_t imm,
               const _PyTraceRef *args, int nargs)
{
    MJEbbState *ebb = be->ebb;
    if (ebb == NULL) {
        return _PyTRACE_NO_REF;
    }
    const _PyTraceIR *ir = be_block(be)->ir;

    switch (op) {
        case _PyTRACE_OP_val_ExactInt:
        case _PyTRACE_OP_val_InlineIntKey:
            if (nargs == 1 && (_PyMethodJit_EbbFlags(ebb, args[0]) & MJ_FACT_INT)) {
                return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1);
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_val_BothInlineInt:
            if (nargs == 2 &&
                (_PyMethodJit_EbbFlags(ebb, args[0]) & MJ_FACT_INT) &&
                (_PyMethodJit_EbbFlags(ebb, args[1]) & MJ_FACT_INT)) {
                return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1);
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_val_BothInlineFloat:
            if (nargs == 2 &&
                (_PyMethodJit_EbbFlags(ebb, args[0]) & MJ_FACT_FLOAT) &&
                (_PyMethodJit_EbbFlags(ebb, args[1]) & MJ_FACT_FLOAT)) {
                return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1);
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_val_FloatOperands:
            if (nargs == 2) {
                uint8_t f0 = _PyMethodJit_EbbFlags(ebb, args[0]);
                uint8_t f1 = _PyMethodJit_EbbFlags(ebb, args[1]);
                if ((f0 & MJ_FACT_NUMBER) && (f1 & MJ_FACT_NUMBER) &&
                    ((f0 & MJ_FACT_FLOAT) || (f1 & MJ_FACT_FLOAT))) {
                    return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1);
                }
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_val_IsObject:
            if (nargs == 1 && (_PyMethodJit_EbbFlags(ebb, args[0]) & MJ_FACT_OBJECT)) {
                return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1);
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_val_AsDouble:
            if (nargs == 1 && args[0] < ebb->nrefs &&
                ebb->f64_of[args[0]] != _PyTRACE_NO_REF) {
                return ebb->f64_of[args[0]];
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_val_IntScaled:
            if (nargs == 1 && args[0] < ebb->nrefs &&
                ebb->int_of[args[0]] != _PyTRACE_NO_REF) {
                return ebb->int_of[args[0]];
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_val_AsObject:
            if (nargs == 1 && args[0] < ebb->nrefs &&
                ebb->as_obj[args[0]] != _PyTRACE_NO_REF) {
                return ebb->as_obj[args[0]];
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_SameBool:
            if (nargs == 2) {
                int c0 = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int c1 = ir->ins[args[1]].op == _PyTRACE_OP_trace_Const;
                if (c0 && c1) {
                    int eq = (ir->ins[args[0]].imm != 0) == (ir->ins[args[1]].imm != 0);
                    return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, eq);
                }
                if (c0 && ir->ins[args[0]].imm != 0 &&
                    ir->ins[args[1]].rep == _PyTRACE_REP_BOOL) {
                    return args[1];
                }
                if (c1 && ir->ins[args[1]].imm != 0 &&
                    ir->ins[args[0]].rep == _PyTRACE_REP_BOOL) {
                    return args[0];
                }
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_Eq:
        case _PyTRACE_OP_arith_Ne:
            if (nargs == 2) {
                int c0 = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int c1 = ir->ins[args[1]].op == _PyTRACE_OP_trace_Const;
                if (c0 && c1) {
                    int res = (op == _PyTRACE_OP_arith_Eq)
                        ? (ir->ins[args[0]].imm == ir->ins[args[1]].imm)
                        : (ir->ins[args[0]].imm != ir->ins[args[1]].imm);
                    return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, res);
                }
                if (args[0] == args[1]) {
                    return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, op == _PyTRACE_OP_arith_Eq ? 1 : 0);
                }
                for (uint16_t i = 0; i < ebb->nexprs; i++) {
                    const MJEbbExpr *e = &ebb->exprs[i];
                    if (e->op != op) {
                        continue;
                    }
                    int m0 = (e->a0 == args[0]) || (c0 && e->has_c0 && e->c0 == ir->ins[args[0]].imm);
                    int m1 = (e->a1 == args[1]) || (c1 && e->has_c1 && e->c1 == ir->ins[args[1]].imm);
                    if (m0 && m1) {
                        if (e->val < ebb->nrefs && ebb->known_true[e->val]) {
                            return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1);
                        }
                        return e->val;
                    }
                }
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_Add:
            if (nargs == 2) {
                int c0 = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int c1 = ir->ins[args[1]].op == _PyTRACE_OP_trace_Const;
                if (c0 && c1) {
                    int64_t sum = (int64_t)((uint64_t)ir->ins[args[0]].imm +
                                            (uint64_t)ir->ins[args[1]].imm);
                    return _PyMethodJit_BeConst(be, rep, sum);
                }
                if (c1 && ir->ins[args[1]].imm == 0 && ir->ins[args[0]].rep == rep) {
                    return args[0];
                }
                if (c0 && ir->ins[args[0]].imm == 0 && ir->ins[args[1]].rep == rep) {
                    return args[1];
                }
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_Sub:
            if (nargs == 2) {
                int c0 = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int c1 = ir->ins[args[1]].op == _PyTRACE_OP_trace_Const;
                if (c0 && c1) {
                    int64_t diff = (int64_t)((uint64_t)ir->ins[args[0]].imm -
                                             (uint64_t)ir->ins[args[1]].imm);
                    return _PyMethodJit_BeConst(be, rep, diff);
                }
                if (c1 && ir->ins[args[1]].imm == 0 && ir->ins[args[0]].rep == rep) {
                    return args[0];
                }
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_val_IntIndex:
            if (nargs == 1 && ir->ins[args[0]].op == _PyTRACE_OP_trace_Const) {
                PyValue v = {.bits = (uint64_t)ir->ins[args[0]].imm};
                if (PyValue_IsInlineInt(v)) {
                    return _PyMethodJit_BeConst(be, _PyTRACE_REP_SIZE, PyValue_InlineInt64(v));
                }
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_FoldFromEnd:
            if (nargs == 2 && ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
                ir->ins[args[0]].imm >= 0) {
                if (ir->ins[args[0]].rep == rep) {
                    return args[0];
                }
                return _PyMethodJit_BeConst(be, rep, ir->ins[args[0]].imm);
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_Lt:
        case _PyTRACE_OP_arith_Le:
        case _PyTRACE_OP_arith_LtU:
            if (nargs == 2) {
                int c0 = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int c1 = ir->ins[args[1]].op == _PyTRACE_OP_trace_Const;
                if (c0 && c1) {
                    int64_t v0 = ir->ins[args[0]].imm;
                    int64_t v1 = ir->ins[args[1]].imm;
                    int res = 0;
                    if (op == _PyTRACE_OP_arith_Lt) res = v0 < v1;
                    else if (op == _PyTRACE_OP_arith_Le) res = v0 <= v1;
                    else res = (uint64_t)v0 < (uint64_t)v1;
                    return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, res);
                }
                if (op == _PyTRACE_OP_arith_Lt || op == _PyTRACE_OP_arith_Le) {
                    for (uint16_t i = 0; i < ebb->nexprs; i++) {
                        const MJEbbExpr *e = &ebb->exprs[i];
                        if (e->op != op) {
                            continue;
                        }
                        int m0 = (e->a0 == args[0]) ||
                                 (c0 && e->has_c0 && e->c0 == ir->ins[args[0]].imm);
                        int m1 = (e->a1 == args[1]) ||
                                 (c1 && e->has_c1 && e->c1 == ir->ins[args[1]].imm);
                        if (m0 && m1) {
                            if (e->val < ebb->nrefs && ebb->known_true[e->val]) {
                                return _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1);
                            }
                            return e->val;
                        }
                    }
                }
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_Or:
            if (nargs == 2 &&
                ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
                ir->ins[args[1]].op == _PyTRACE_OP_trace_Const) {
                return _PyMethodJit_BeConst(be, rep, ir->ins[args[0]].imm | ir->ins[args[1]].imm);
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_Shl:
            if (nargs == 2 &&
                ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
                ir->ins[args[1]].op == _PyTRACE_OP_trace_Const &&
                ir->ins[args[1]].imm >= 0 && ir->ins[args[1]].imm < 64) {
                return _PyMethodJit_BeConst(be, rep,
                    (int64_t)((uint64_t)ir->ins[args[0]].imm << ir->ins[args[1]].imm));
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_arith_And:
            if (nargs == 2 &&
                ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
                ir->ins[args[1]].op == _PyTRACE_OP_trace_Const) {
                return _PyMethodJit_BeConst(be, rep, ir->ins[args[0]].imm & ir->ins[args[1]].imm);
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_obj_AddressAt:
            if (nargs == 2) {
                int c0 = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int c1 = ir->ins[args[1]].op == _PyTRACE_OP_trace_Const;
                for (uint16_t i = 0; i < ebb->nexprs; i++) {
                    const MJEbbExpr *e = &ebb->exprs[i];
                    if (e->op != _PyTRACE_OP_obj_AddressAt) {
                        continue;
                    }
                    int m0 = (e->a0 == args[0]) || (c0 && e->has_c0 && e->c0 == ir->ins[args[0]].imm);
                    int m1 = (e->a1 == args[1]) || (c1 && e->has_c1 && e->c1 == ir->ins[args[1]].imm);
                    if (m0 && m1) {
                        return e->val;
                    }
                }
            }
            return _PyTRACE_NO_REF;
        case _PyTRACE_OP_obj_LoadField:
            if (nargs == 1 && ebb_field_is_cacheable(field)) {
                int oc = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int64_t ocv = oc ? ir->ins[args[0]].imm : 0;
                for (uint16_t i = 0; i < ebb->nfields; i++) {
                    const MJEbbField *f = &ebb->fields[i];
                    if (f->field == field && f->imm == imm &&
                        (f->obj == args[0] || (oc && f->obj_is_const && f->obj_const == ocv)) &&
                        ir->ins[f->val].rep == rep) {
                        return f->val;
                    }
                }
            }
            return _PyTRACE_NO_REF;
        default:
            return _PyTRACE_NO_REF;
    }
}

void
_PyMethodJit_BeRecordOpResult(BlockEmit *be, uint16_t op, uint8_t rep, uint16_t field, int64_t imm,
                    const _PyTraceRef *args, int nargs, _PyTraceRef r)
{
    MJEbbState *ebb = be->ebb;
    if (ebb == NULL || r == _PyTRACE_NO_REF) {
        return;
    }
    const _PyTraceIR *ir = be_block(be)->ir;
    switch (op) {
        case _PyTRACE_OP_val_AsDouble:
            if (nargs == 1 && args[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, args[0]);
                ebb->f64_of[args[0]] = r;
            }
            break;
        case _PyTRACE_OP_val_IntScaled:
            if (nargs == 1 && args[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, args[0]);
                ebb->int_of[args[0]] = r;
            }
            break;
        case _PyTRACE_OP_val_AsObject:
            if (nargs == 1 && args[0] < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, args[0]);
                ebb->as_obj[args[0]] = r;
            }
            break;
        case _PyTRACE_OP_val_FromIntScaled:
            if (r < MJ_EBB_MAX_REFS && nargs == 1) {
                _PyMethodJit_EbbInitRef(ebb, r);
                ebb->flags[r] |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
                ebb->int_of[r] = args[0];
            }
            break;
        case _PyTRACE_OP_val_FromInlineInt:
            if (r < MJ_EBB_MAX_REFS) {
                _PyMethodJit_EbbInitRef(ebb, r);
                ebb->flags[r] |= MJ_FACT_INT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
            }
            break;
        case _PyTRACE_OP_obj_LoadField:
            if (nargs == 1 && ebb_field_is_cacheable(field) &&
                ebb->nfields < MJ_EBB_MAX_FIELDS) {
                int oc = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                ebb->fields[ebb->nfields++] = (MJEbbField){
                    .field = field,
                    .obj = args[0],
                    .obj_const = oc ? ir->ins[args[0]].imm : 0,
                    .obj_is_const = (uint8_t)oc,
                    .imm = imm,
                    .val = r,
                };
            }
            break;
        case _PyTRACE_OP_obj_StoreField:
        case _PyTRACE_OP_obj_InitField:
            if (field == _PyTRACE_FIELD_Frame_slots && nargs >= 2 && args[0] == be->frame) {
                if (nargs == 2 && imm >= 0 && imm < MJ_EBB_MAX_SLOTS) {
                    ebb_init_slot(ebb, (int)imm);
                    ebb->slot_val[imm] = args[1];
                }
                else {
                    ebb->nslots_used = 0;
                }
            }
            else if (field == _PyTRACE_FIELD_InlineValues_values && nargs == 2 &&
                     args[0] == be->tpl_base && imm >= 0 && imm < MJ_EBB_MAX_TPL) {
                ebb_init_tpl(ebb, (uint16_t)imm);
                ebb->tpl_val[imm] = args[1];
            }
            else if (field == _PyTRACE_FIELD_InlineValues_shape ||
                     field == _PyTRACE_FIELD_Object_type ||
                     field == _PyTRACE_FIELD_List_size ||
                     field == _PyTRACE_FIELD_List_items) {
                ebb_invalidate_field(ebb, field);
            }
            else if (nargs == 2 && ebb_field_is_cacheable(field) &&
                     field >= _PyTRACE_FIELD_AttrRecipe_type_version &&
                     field <= _PyTRACE_FIELD_AttrRecipe_class_value) {
                /* Forward freshly initialized AttrRecipe fields in the same block */
                int oc = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int64_t ocv = oc ? ir->ins[args[0]].imm : 0;
                int replaced = 0;
                for (uint16_t i = 0; i < ebb->nfields; i++) {
                    MJEbbField *f = &ebb->fields[i];
                    if (f->field == field && f->imm == imm &&
                        (f->obj == args[0] || (oc && f->obj_is_const && f->obj_const == ocv))) {
                        f->val = args[1];
                        replaced = 1;
                        break;
                    }
                }
                if (!replaced && ebb->nfields < MJ_EBB_MAX_FIELDS) {
                    ebb->fields[ebb->nfields++] = (MJEbbField){
                        .field = field,
                        .obj = args[0],
                        .obj_const = ocv,
                        .obj_is_const = (uint8_t)oc,
                        .imm = imm,
                        .val = args[1],
                    };
                }
            }
            break;
        case _PyTRACE_OP_obj_AddressAt:
        case _PyTRACE_OP_arith_Eq:
        case _PyTRACE_OP_arith_Ne:
        case _PyTRACE_OP_arith_Lt:
        case _PyTRACE_OP_arith_Le:
            if (nargs == 2 && ebb->nexprs < MJ_EBB_MAX_EXPRS) {
                int c0 = ir->ins[args[0]].op == _PyTRACE_OP_trace_Const;
                int c1 = ir->ins[args[1]].op == _PyTRACE_OP_trace_Const;
                ebb->exprs[ebb->nexprs++] = (MJEbbExpr){
                    .op = op,
                    .rep = rep,
                    .a0 = args[0],
                    .a1 = args[1],
                    .c0 = c0 ? ir->ins[args[0]].imm : 0,
                    .c1 = c1 ? ir->ins[args[1]].imm : 0,
                    .has_c0 = (uint8_t)c0,
                    .has_c1 = (uint8_t)c1,
                    .val = r,
                };
            }
            break;
        default: {
            const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
            if (info->lowering == _PyTRACE_LOWER_CALL && !info->pure &&
                op != _PyTRACE_OP_fb_RecordCallTarget &&
                op != _PyTRACE_OP_frame_MarkDeparture) {
                ebb_invalidate_memory(ebb, 1);
                ebb->had_effect = 1;
            }
            break;
        }
    }
}

/* ---- Word-level template expansion state ------------------------------- */

typedef struct {
    uint16_t field[MAX_RECIPE_FIELDS];
    int16_t tpl_slot[MAX_RECIPE_FIELDS];  // -1 until lazily flushed cross-block
    _PyTraceRef cur_ref[MAX_RECIPE_FIELDS];
    int32_t cur_bid;
    uint8_t flushed;
    uint8_t rep[MAX_RECIPE_FIELDS];
    int n;
} MJRecipe;

typedef struct {
    MJMethod *m;
    uint32_t w;
    uint32_t wlen;
    const _PyTraceTpl *tpl;
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t is_return_arm;
    uint8_t had_effect;
    uint8_t force_cold;
    int32_t entry_bid;
    int32_t raw_miss_bid;  /* >= 0 when expanding a cold generic miss fallback */

    /* Per-template-block state */
    int32_t tb_block[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_reach[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_cold[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_pure_miss[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_retired[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_inline[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_taildup[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_no_standalone[MJ_MAX_TPL_BLOCKS];
    uint16_t tb_preds[MJ_MAX_TPL_BLOCKS];
    int16_t tb_inline_next[MJ_MAX_TPL_BLOCKS];
    int16_t tb_root[MJ_MAX_TPL_BLOCKS];

    /* Cross-block template value slots: -1 if local to one block, else 0.. */
    int16_t val_slot[_PyTRACE_TPL_MAX_VALUES];
    uint8_t val_rep[_PyTRACE_TPL_MAX_VALUES];
    /* Block-local SSA ref for each template value (reset per template block) */
    _PyTraceRef cur_val[_PyTRACE_TPL_MAX_VALUES];
    /* Which template value is a compile-time recipe (-1 or 0..nrecipes-1) */
    int8_t val_recipe[_PyTRACE_TPL_MAX_VALUES];

    MJRecipe recipes[MAX_RECIPES];
    int nrecipes;

    /* Pending old owners from PUBLISH_ITEMS / TAKE_HOMES for CLOSE_ITEMS */
    int16_t items_old_slot[MAX_PENDING];
    int nitems_old;

    uint16_t next_slot;

    /* Defer fb.RecordCallTarget past fb.Tick so a due tick that exits to
     * _PyEval_JitInterpret / _PyEval_JitMiss does not double-count the call. */
    uint8_t defer_record_call;
    uint8_t pending_record_call;
    int16_t record_fn_slot;
    int16_t record_fb_slot;
} WordCtx;

static int16_t
alloc_tpl_slot(WordCtx *wc)
{
    int16_t s = (int16_t)wc->next_slot++;
    if (wc->next_slot > wc->m->max_tpl_slots) {
        wc->m->max_tpl_slots = wc->next_slot;
    }
    return s;
}

static int
span_first(const WordCtx *wc, int i)
{
    int first = 0;
    for (int p = TPL_OPERAND(wc->tpl, i)->prior; p != _PyTRACE_TPL_NO_OPERAND;
         p = TPL_OPERAND(wc->tpl, p)->prior) {
        first += (int)wc->opd[p];
    }
    return first;
}

static int
span_slot(const WordCtx *wc, int i, int j)
{
    const _PyTraceTplOperand *o = TPL_OPERAND(wc->tpl, i);
    return _PyIR_SpanElementAt(&wc->m->words[wc->w], o->nhead, o->fixed,
                               span_first(wc, i) + j);
}

static const _PyFbHeader *
word_fb_entry(const WordCtx *wc)
{
    for (int i = 0; i < wc->tpl->noperands; i++) {
        if (TPL_OPERAND(wc->tpl, i)->kind == _PyTRACE_TPLOPD_FB) {
            return _PyIR_FbEntry(wc->m->words, (uint32_t)wc->opd[i]);
        }
    }
    return NULL;
}

int32_t
_PyMethodJit_TargetWordBlock(MJMethod *m, uint32_t target_w)
{
    if (target_w >= m->nwords) {
        return _PyMethodJit_GetInterpretBlock(m, target_w);
    }
    if (m->winfo[target_w].lowered && m->winfo[target_w].entry_block >= 0) {
        return m->winfo[target_w].entry_block;
    }
    return _PyMethodJit_GetInterpretBlock(m, target_w);
}

/* ---- Pre-check: can the method JIT lower word w natively? -------------- */

static int
tpl_arg_in_bounds(const MJMethod *m, const _PyTraceTplArg *a,
                  const uint64_t *opd)
{
    if (a->kind == _PyTRACE_TPLARG_NAME) {
        if (m->code->co_names == NULL || !PyTuple_Check(m->code->co_names) ||
            opd[a->index] >= (uint64_t)PyTuple_GET_SIZE(m->code->co_names)) {
            return 0;
        }
    }
    else if (a->kind == _PyTRACE_TPLARG_TARGET) {
        if (opd[a->index] >= m->nwords) {
            return 0;
        }
    }
    return 1;
}

static int
can_lower_template(const MJMethod *m, uint32_t w, int handler)
{
    const _PyTraceTpl *t = template_of(handler);
    if (t == NULL || t->backedge ||
        t->nblocks == 0 || t->nblocks > MJ_MAX_TPL_BLOCKS ||
        t->nvalues > _PyTRACE_TPL_MAX_VALUES) {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    if (wlen == 0 || w + wlen > m->nwords) {
        return 0;
    }
    if (t->size != 0 && t->size > wlen) {
        return 0;
    }
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS] = {0};
    const _PyIRWord *wp = &m->words[w];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyTRACE_TPLOPD_CALL_HOME) {
            continue;
        }
        if ((uint32_t)(o->offset + o->bits) > wlen * 64u) {
            return 0;
        }
        uint64_t v = field_bits(wp, o->offset, o->bits);
        if (o->kind == _PyTRACE_TPLOPD_TARGET) {
            int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                  64 - o->bits);
            int64_t tgt = (int64_t)w + 1 + d;
            if (tgt < 0 || (uint64_t)tgt >= m->nwords) {
                return 0;
            }
            opd[i] = (uint64_t)tgt;
        }
        else {
            opd[i] = v;
        }
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            for (int j = 0; j < op->nargs; j++) {
                if (!tpl_arg_in_bounds(m, TPL_ARG(t, op, j), opd)) {
                    return 0;
                }
            }
            switch (op->code) {
                case _PyTRACE_TPL_UNSUPPORTED:
                    return 0;
                case _PyTRACE_TPL_OP: {
                    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
                    if (info->lowering == _PyTRACE_LOWER_NONE || info->held != 0) {
                        return 0;
                    }
                    if (!is_field_op(op->op) && info->ncases > 1) {
                        return 0;
                    }
                    break;
                }
                case _PyTRACE_TPL_CASES: {
                    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
                    if (info->lowering == _PyTRACE_LOWER_NONE || info->held != 0) {
                        return 0;
                    }
                    if (info->lowering == _PyTRACE_LOWER_CALL) {
                        if (info->ncases == 0 || info->ncases > MJ_MAX_CASES ||
                            op->flags > info->ncases || info->outcomes == NULL) {
                            return 0;
                        }
                    }
                    else if (info->lowering == _PyTRACE_LOWER_MACHINE) {
                        /* Checked ALU/float machine ops: 2 cases (fits/cold)
                         * or 3 cases (FloorDivChecked/LshiftChecked, cold ->
                         * interpret) */
                        if (info->ncases < 2 || info->ncases > MJ_MAX_CASES) {
                            return 0;
                        }
                    }
                    else {
                        return 0;
                    }
                    for (int ei = 0; ei < op->flags; ei++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        for (int j = 0; j < e->nargs; j++) {
                            if (!tpl_arg_in_bounds(m, TPL_EDGE_ARG(t, e, j), opd)) {
                                return 0;
                            }
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_BRANCH:
                case _PyTRACE_TPL_GOTO: {
                    int nedges = op->code == _PyTRACE_TPL_BRANCH ? 2 : 1;
                    for (int ei = 0; ei < nedges; ei++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        for (int j = 0; j < e->nargs; j++) {
                            if (!tpl_arg_in_bounds(m, TPL_EDGE_ARG(t, e, j), opd)) {
                                return 0;
                            }
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_EXIT:
                    if (op->aux != 0 && op->aux != 1 &&
                        op->aux != _PyTRACE_TPL_EXIT_RAISE &&
                        op->aux != _PyTRACE_TPL_EXIT_REDIRECT &&
                        op->aux != _PyTRACE_TPL_EXIT_ENTER &&
                        op->aux != _PyTRACE_TPL_EXIT_RETURN) {
                        return 0;
                    }
                    if (op->aux == 1 && opd[TPL_ARG(t, op, 0)->index] >= m->nwords) {
                        return 0;
                    }
                    break;
                case _PyTRACE_TPL_TAKE_RANGE:
                    if (op->flags != _PyTRACE_TPL_NO_OPERAND) {
                        /* Span TakeRange needs constant first/count */
                        const _PyTraceTplArg *af = TPL_ARG(t, op, 2);
                        const _PyTraceTplArg *an = TPL_ARG(t, op, 3);
                        if ((af->kind != _PyTRACE_TPLARG_CONST &&
                             af->kind != _PyTRACE_TPLARG_IMM) ||
                            (an->kind != _PyTRACE_TPLARG_CONST &&
                             an->kind != _PyTRACE_TPLARG_IMM)) {
                            return 0;
                        }
                    }
                    break;
                default:
                    break;
            }
        }
    }
    return 1;
}

int
_PyMethodJit_CanLowerWord(const MJMethod *m, uint32_t w)
{
    int handler = IR_HANDLER(m->words[w]);
    if (handler == ROP_HANDLER_Jump_Warm) {
        int tgt = _PyMethodJit_StaticTarget(m->words, w);
        return tgt >= 0 && (uint32_t)tgt < m->nwords;
    }
    if (handler == ROP_HANDLER_Start_Frame) {
        int tgt = _PyMethodJit_StaticTarget(m->words, w);
        return tgt >= 0 && (uint32_t)tgt < m->nwords && w + 1 < m->nwords;
    }
    if (handler == ROP_HANDLER_Resume_Poll || handler == ROP_HANDLER_Resume_Warm) {
        return w + 1 < m->nwords;
    }
    if (handler == ROP_HANDLER_Call_PolyExact) {
        uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
        return wlen > 0 && w + wlen <= m->nwords;
    }
    if (handler == ROP_HANDLER_Unpack_Tuple ||
        handler == ROP_HANDLER_Unpack_List) {
        uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
        uint32_t count = IR_A(m->words[w]);
        return wlen > 0 && w + wlen <= m->nwords && count <= _PY_ROP_PARK;
    }
    return can_lower_template(m, w, handler);
}

/* ---- Special fast lowerings: Jump.Warm and Start.Frame ----------------- */

static int
expand_jump_warm(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyMethodJit_StaticTarget(m->words, w);
    assert(tgt >= 0 && (uint32_t)tgt < m->nwords);
    int32_t tgt_block = _PyMethodJit_TargetWordBlock(m, (uint32_t)tgt);
    if (tgt_block < 0) {
        return -1;
    }
    MJBlock *b = &m->blocks[bid];
    b->term = MJ_TERM_JUMP_WARM;
    b->warm_word = w;
    b->warm_target = (uint32_t)tgt;
    b->succ[0] = tgt_block;
    b->site_idx = m->winfo[w].site_idx;
    return 0;
}

/* Forward declaration for expand_start_frame */
static _PyTraceRef be_load_at_ptr(BlockEmit *be, _PyTraceRef ptr_ref, uint8_t rep);

static int
expand_start_frame(MJMethod *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyMethodJit_StaticTarget(m->words, w);
    int32_t entry_blk = _PyMethodJit_TargetWordBlock(m, (uint32_t)tgt);
    int32_t resume_blk = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t slow_blk = _PyMethodJit_GetInterpretBlock(m, w);
    if (entry_blk < 0 || resume_blk < 0 || slow_blk < 0) {
        return -1;
    }
    /* Single hot block: guard frame->depth <= tstate->depth_soft -> slow_blk,
     * then InitImage (inlined when nconst == 0), then StartEntry (inlined on
     * non-free-threaded non-emscripten builds). */
    BlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, 0, NULL);
    _PyTraceRef tstate = _PyMethodJit_BeThread(&be);
    _PyTraceRef frame = _PyMethodJit_BeFrame(&be);
    _PyTraceRef a_soft[1] = {tstate};
    _PyTraceIns ins_soft = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Thread_depth_soft, .imm = -1,
    };
    _PyTraceRef soft = _PyMethodJit_BeEmit(&be, &ins_soft, a_soft);
    _PyTraceRef a_depth[1] = {frame};
    _PyTraceIns ins_depth = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Frame_depth, .imm = -1,
    };
    _PyTraceRef depth = _PyMethodJit_BeEmit(&be, &ins_depth, a_depth);
    _PyTraceRef a_le[2] = {depth, soft};
    _PyTraceIns ins_le = {
        .op = _PyTRACE_OP_arith_Le, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef fast = _PyMethodJit_BeEmit(&be, &ins_le, a_le);

    int g = _PyMethodJit_AddGuard(m, be_block(&be), slow_blk);
    if (g < 0) {
        return -1;
    }
    _PyTraceRef ga[1] = {fast};
    _PyTraceIns gi = {
        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g,
    };
    (void)_PyMethodJit_BeEmit(&be, &gi, ga);

    /* Inline _PyRop_frame_InitImage when nconst <= 6 and there are no freevars */
    if (m->exec->nconst <= 6 && m->code->co_nfreevars == 0 &&
        (m->exec->nconst == 0 || m->exec->const_image != NULL)) {
        _PyTraceRef a_ip[1] = {frame};
        _PyTraceIns ins_ip = {
            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Frame_instr_ptr, .imm = -1,
        };
        _PyTraceRef ip = _PyMethodJit_BeEmit(&be, &ins_ip, a_ip);
        _PyTraceRef a_rp[2] = {frame, ip};
        _PyTraceIns ins_rp = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Frame_return_pc, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &ins_rp, a_rp);
        _PyTraceRef zero = _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64, 0);
        _PyTraceRef a_rs[2] = {frame, zero};
        _PyTraceIns ins_rs = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Frame_return_slot, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &ins_rs, a_rs);
        _PyTraceRef a_dist[2] = {frame, zero};
        _PyTraceIns ins_dist = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Frame_disturbed, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &ins_dist, a_dist);
        for (uint16_t ci = 0; ci < m->exec->nconst; ci++) {
            PyValueBorrow cv = m->exec->const_image[ci];
            _PyTraceRef v = _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, (int64_t)_PyValue_Word(cv));
            _PyMethodJit_BeStoreHome(&be, (int)(m->exec->const_first + ci), v);
        }
    }
    else {
        _PyTraceRef a_init[1] = {frame};
        _PyTraceIns ins_init = {
            .op = _PyTRACE_OP_frame_InitImage, .rep = _PyTRACE_REP_NONE, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        (void)_PyMethodJit_BeEmit(&be, &ins_init, a_init);
    }

    _PyTraceRef next_head = _PyMethodJit_BeConst(&be, _PyTRACE_REP_PTR,
                                     (int64_t)(uintptr_t)&m->words[w + 1]);
    /* Matches _PyRop_StartEntry: IR_HANDLER(words[w + 1]) == ROP_HANDLER_Resume_Poll */
    _PyTraceRef nw = be_load_at_ptr(&be, next_head, _PyTRACE_REP_I64);
    _PyTraceRef mask = _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64, IR_HANDLER_MASK);
    _PyTraceRef a_and[2] = {nw, mask};
    _PyTraceIns ins_and = {
        .op = _PyTRACE_OP_arith_And, .rep = _PyTRACE_REP_I64, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef h = _PyMethodJit_BeEmit(&be, &ins_and, a_and);
    _PyTraceRef want = _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64, ROP_HANDLER_Resume_Poll);
    _PyTraceRef a_eq[2] = {h, want};
    _PyTraceIns ins_eq = {
        .op = _PyTRACE_OP_arith_Eq, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef skips = _PyMethodJit_BeEmit(&be, &ins_eq, a_eq);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->cond = skips;
    be_block(&be)->succ[0] = entry_blk;
    be_block(&be)->succ[1] = resume_blk;
    return m->failed ? -1 : 0;
}

/* Load an 8-byte value with given rep from pointer ptr_ref via InlineValues.values[0] */
static _PyTraceRef
be_load_at_ptr(BlockEmit *be, _PyTraceRef ptr_ref, uint8_t rep)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    _PyTraceRef neg = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, -(int64_t)f->offset);
    _PyTraceRef a0[2] = {ptr_ref, neg};
    _PyTraceIns ins0 = {
        .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef base = _PyMethodJit_BeEmit(be, &ins0, a0);
    _PyTraceRef a1[1] = {base};
    _PyTraceIns ins1 = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = rep, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_InlineValues_values, .imm = 0,
    };
    return _PyMethodJit_BeEmit(be, &ins1, a1);
}

static _PyTraceRef
be_load_word_at_ptr(BlockEmit *be, _PyTraceRef ptr_ref)
{
    return be_load_at_ptr(be, ptr_ref, _PyTRACE_REP_WORD);
}

_PyTraceRef
_PyMethodJit_BeEmitBinop(BlockEmit *be, uint16_t op, uint8_t rep,
              _PyTraceRef a, _PyTraceRef b)
{
    _PyTraceRef args[2] = {a, b};
    _PyTraceRef folded = _PyMethodJit_BeTryFoldOp(be, op, rep, 0, 0, args, 2);
    if (folded != _PyTRACE_NO_REF) {
        return folded;
    }
    _PyTraceIns ins = {
        .op = op, .rep = rep, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
    _PyMethodJit_BeRecordOpResult(be, op, rep, 0, 0, args, 2, r);
    return r;
}

int
_PyMethodJit_BeEmitGuard(BlockEmit *be, _PyTraceRef cond, int32_t target_bid)
{
    if (be->m->failed || cond == _PyTRACE_NO_REF) {
        return -1;
    }
    const _PyTraceIR *ir = be_block(be)->ir;
    if (cond < ir->nins && ir->ins[cond].op == _PyTRACE_OP_trace_Const &&
        ir->ins[cond].imm != 0) {
        return 0;
    }
    int g = _PyMethodJit_AddGuard(be->m, be_block(be), target_bid);
    if (g < 0) {
        return -1;
    }
    _PyTraceRef ga[1] = {cond};
    _PyTraceIns gi = {
        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g,
    };
    (void)_PyMethodJit_BeEmit(be, &gi, ga);
    return be->m->failed ? -1 : 0;
}

_PyTraceRef
_PyMethodJit_BeLoadFieldCached(BlockEmit *be, _PyTraceRef obj, uint16_t field,
                     uint8_t rep, int64_t imm)
{
    _PyTraceRef args[1] = {obj};
    _PyTraceRef folded = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_obj_LoadField, rep,
                                        field, imm, args, 1);
    if (folded != _PyTRACE_NO_REF) {
        return folded;
    }
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = rep, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP, .field = field, .imm = imm,
    };
    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
    _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_obj_LoadField, rep, field, imm, args, 1, r);
    return r;
}

void
_PyMethodJit_BeInitField(BlockEmit *be, _PyTraceRef obj, uint16_t field,
              int64_t imm, _PyTraceRef val)
{
    _PyTraceRef args[2] = {obj, val};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP, .field = field, .imm = imm,
    };
    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
    _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_obj_InitField, _PyTRACE_REP_NONE,
                        field, imm, args, 2, r);
}

/* Load an 8-byte value at base_ptr + byte_off via InlineValues.values[0] */
_PyTraceRef
_PyMethodJit_BeLoadAtOff(BlockEmit *be, _PyTraceRef base_ptr, int64_t byte_off, uint8_t rep)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    int64_t delta = byte_off - (int64_t)f->offset;
    _PyTraceRef base = delta == 0
        ? base_ptr
        : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
                        base_ptr, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, delta));
    _PyTraceRef a1[1] = {base};
    _PyTraceIns ins1 = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = rep, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP, .field = _PyTRACE_FIELD_InlineValues_values,
        .imm = 0,
    };
    return _PyMethodJit_BeEmit(be, &ins1, a1);
}

/* Load an unsigned 32-bit value at base_ptr + byte_off via AttrEntry.type_version */
static _PyTraceRef
be_load_u32_at(BlockEmit *be, _PyTraceRef base_ptr, int64_t byte_off)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_AttrEntry_type_version];
    int64_t delta = byte_off - (int64_t)f->offset;
    _PyTraceRef base = delta == 0
        ? base_ptr
        : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
                        base_ptr, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, delta));
    _PyTraceRef a1[1] = {base};
    _PyTraceIns ins1 = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP, .field = _PyTRACE_FIELD_AttrEntry_type_version,
        .imm = -1,
    };
    return _PyMethodJit_BeEmit(be, &ins1, a1);
}

/* Load an unsigned 16-bit value at base_ptr + byte_off via Callee.operands */
static _PyTraceRef
be_load_u16_at(BlockEmit *be, _PyTraceRef base_ptr, int64_t byte_off)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_Callee_operands];
    int64_t delta = byte_off - (int64_t)f->offset;
    _PyTraceRef base = delta == 0
        ? base_ptr
        : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
                        base_ptr, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, delta));
    _PyTraceRef a1[1] = {base};
    _PyTraceIns ins1 = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP, .field = _PyTRACE_FIELD_Callee_operands,
        .imm = -1,
    };
    return _PyMethodJit_BeEmit(be, &ins1, a1);
}

/* Store an 8-byte value at base_ptr + byte_off via InlineValues.values[0] */
static void
be_store_at_off(BlockEmit *be, _PyTraceRef base_ptr, int64_t byte_off, _PyTraceRef val)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    int64_t delta = byte_off - (int64_t)f->offset;
    _PyTraceRef base = delta == 0
        ? base_ptr
        : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
                        base_ptr, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, delta));
    _PyMethodJit_BeInitField(be, base, _PyTRACE_FIELD_InlineValues_values, 0, val);
}

/* Store a 4-byte value at base_ptr + byte_off via AttrEntry.index */
static void
be_store_u32_at(BlockEmit *be, _PyTraceRef base_ptr, int64_t byte_off, _PyTraceRef val)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_AttrEntry_index];
    int64_t delta = byte_off - (int64_t)f->offset;
    _PyTraceRef base = delta == 0
        ? base_ptr
        : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
                        base_ptr, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, delta));
    _PyMethodJit_BeInitField(be, base, _PyTRACE_FIELD_AttrEntry_index, -1, val);
}

#ifdef Py_DEBUG
/* Store a 1-byte value at base_ptr + byte_off via Frame.disturbed */
static inline void
be_store_u8_at(BlockEmit *be, _PyTraceRef base_ptr, int64_t byte_off, _PyTraceRef val)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_Frame_disturbed];
    int64_t delta = byte_off - (int64_t)f->offset;
    _PyTraceRef base = delta == 0
        ? base_ptr
        : _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
                        base_ptr, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, delta));
    _PyMethodJit_BeInitField(be, base, _PyTRACE_FIELD_Frame_disturbed, -1, val);
}
#endif

/* Resume.Poll / Resume.Warm: check tstate->eval_breaker == code->_co_instrumentation_version.
 * Since _co_instrumentation_version always has (_PY_EVAL_EVENTS_MASK) bits clear,
 * equality proves BOTH instrumentation is current AND no eval-breaker events are
 * pending (matching _PyRop_InstrumentationCurrent + _PyFrame_CodeInstrumentationVersion).
 * On mismatch (stale instrumentation or pending event), exit cleanly to interpret. */
static int
expand_resume_poll(MJMethod *m, uint32_t w)
{
    static_assert(sizeof(m->code->_co_instrumentation_version) == sizeof(int64_t),
                  "_co_instrumentation_version must be 64-bit");
    int32_t bid = m->winfo[w].entry_block;
    int32_t next_blk = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t slow_blk = _PyMethodJit_GetInterpretBlock(m, w);
    if (next_blk < 0 || slow_blk < 0) {
        return -1;
    }
    BlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, 0, NULL);
    _PyTraceRef tstate = _PyMethodJit_BeThread(&be);
    _PyTraceRef a_brk[1] = {tstate};
    _PyTraceIns ins_brk = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Thread_eval_breaker, .imm = -1,
    };
    _PyTraceRef breaker = _PyMethodJit_BeEmit(&be, &ins_brk, a_brk);
    _PyTraceRef ver_ptr = _PyMethodJit_BeConst(&be, _PyTRACE_REP_PTR,
                                   (int64_t)(uintptr_t)&m->code->_co_instrumentation_version);
    _PyTraceRef version = be_load_at_ptr(&be, ver_ptr, _PyTRACE_REP_I64);
    _PyTraceRef a_eq[2] = {breaker, version};
    _PyTraceIns ins_eq = {
        .op = _PyTRACE_OP_arith_Eq, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef current = _PyMethodJit_BeEmit(&be, &ins_eq, a_eq);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->cond = current;
    be_block(&be)->succ[0] = next_blk;
    be_block(&be)->succ[1] = slow_blk;
    return m->failed ? -1 : 0;
}

/* Call.PolyExact: call.PolyProbe -> Exact (PushPolyExact) | Bound (PushPolyBoundExact) | Miss */
static int
expand_call_poly_exact(MJMethod *m, uint32_t w)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int fn_slot = (int)IR_B(head);
    int fn_local = (head & IR_F_LOCAL_B) != 0;
    const _PyFbHeader *fb = _PyIR_FbEntry(m->words, (uint32_t)IR_D(head));

    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t exact_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t bound_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    if (exact_bid < 0 || bound_bid < 0 || miss_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    /* Entry: call.PolyProbe(tstate, frame, fn_v, &words[w], fb) */
    BlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, 0, NULL);
    _PyTraceRef tstate = _PyMethodJit_BeThread(&be);
    _PyTraceRef frame = _PyMethodJit_BeFrame(&be);
    _PyTraceRef fn_v = _PyMethodJit_BeLoadHome(&be, fn_slot);
    _PyTraceRef site = _PyMethodJit_BeConst(&be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
    _PyTraceRef fb_ref = _PyMethodJit_BeConst(&be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)fb);
    MJBlock *eb = be_block(&be);
    eb->term = MJ_TERM_CASES;
    eb->call_op = _PyTRACE_OP_call_PolyProbe;
    eb->call_nargs = 5;
    eb->ncases = 3;
    eb->drain_after = 0;
    eb->call_out_slot = _PyTRACE_NO_REF;
    eb->call_args[0] = tstate;
    eb->call_args[1] = frame;
    eb->call_args[2] = fn_v;
    eb->call_args[3] = site;
    eb->call_args[4] = fb_ref;
    eb->succ[0] = exact_bid;
    eb->succ[1] = bound_bid;
    eb->succ[2] = miss_bid;
    eb->payload_slot[0] = 0;
    eb->payload_slot[1] = 0;
    eb->payload_slot[2] = -1;

    /* Exact & Bound paths: take fn, call PushPolyExact / PushPolyBoundExact, enter child */
    int32_t bids[2] = {exact_bid, bound_bid};
    uint16_t push_ops[2] = {
        _PyTRACE_OP_call_PushPolyExact,
        _PyTRACE_OP_call_PushPolyBoundExact,
    };
    for (int k = 0; k < 2; k++) {
        _PyMethodJit_BeInit(&be, m, bids[k], w, 0, NULL);
        tstate = _PyMethodJit_BeThread(&be);
        frame = _PyMethodJit_BeFrame(&be);
        _PyTraceRef func = _PyMethodJit_BeLoadHome(&be, fn_slot);
        if (fn_local) {
            func = _PyMethodJit_BeDup(&be, func);
        }
        else {
            _PyMethodJit_BeStoreHome(&be, fn_slot, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
        }
        _PyTraceRef ce = _PyMethodJit_BeLoadTpl(&be, 0, _PyTRACE_REP_PTR);
        site = _PyMethodJit_BeConst(&be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
        _PyTraceRef pa[5] = {tstate, frame, func, site, ce};
        _PyTraceIns pins = {
            .op = push_ops[k], .rep = _PyTRACE_REP_PTR, .nargs = 5,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        _PyTraceRef child = _PyMethodJit_BeEmit(&be, &pins, pa);

        _PyTraceRef rs_val = _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64, (int64_t)dst_slot);
        _PyTraceRef a_rs[2] = {frame, rs_val};
        _PyTraceIns i_rs = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Frame_return_slot, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &i_rs, a_rs);

        _PyTraceRef next_pc = _PyMethodJit_BeConst(&be, _PyTRACE_REP_PTR,
                                       (int64_t)(uintptr_t)&m->words[w + wlen]);
        _PyTraceRef a_rp[2] = {frame, next_pc};
        _PyTraceIns i_rp = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Frame_return_pc, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &i_rp, a_rp);

        _PyTraceRef a_cf[2] = {tstate, child};
        _PyTraceIns i_cf = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Thread_current_frame, .imm = -1,
        };
        (void)_PyMethodJit_BeEmit(&be, &i_cf, a_cf);

        be_publish_ip(&be);
        MJBlock *b = be_block(&be);
        b->term = MJ_TERM_EXIT_DISPATCH;
        b->disp_frame = child;
        b->disp_pc = _PyTRACE_NO_REF;
    }
    return m->failed ? -1 : 0;
}

/* Forward declaration used by expand_unpack_seq */
static void wc_decode_operands(WordCtx *wc);

/* Unpack.Tuple / Unpack.List (GIL, n <= _PY_ROP_PARK): single hot block */
static int
expand_unpack_seq(MJMethod *m, uint32_t w, int is_list)
{
    WordCtx wc;
    wc.m = m;
    wc.w = w;
    wc.tpl = template_of(m->winfo[w].handler);
    wc.wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    wc_decode_operands(&wc);

    int src_slot = (int)wc.opd[0];
    int src_local = wc.opd_local[0];
    int n = (int)wc.opd[1];
    assert(n >= 0 && n <= _PY_ROP_PARK);

    int32_t bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wc.wlen);
    if (miss_bid < 0 || next_bid < 0) {
        return -1;
    }

    BlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, 0, NULL);
    _PyTraceRef v = _PyMethodJit_BeLoadHome(&be, src_slot);

    /* Guard 1: val.IsObject(v) */
    _PyTraceRef a_iso[1] = {v};
    _PyTraceIns i_iso = {
        .op = _PyTRACE_OP_val_IsObject, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef is_obj = _PyMethodJit_BeEmit(&be, &i_iso, a_iso);
    int g0 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g0 < 0) {
        return -1;
    }
    _PyTraceRef ga0[1] = {is_obj};
    _PyTraceIns gi0 = {
        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g0,
    };
    (void)_PyMethodJit_BeEmit(&be, &gi0, ga0);

    /* Guard 2: ob_type == &PyList_Type / &PyTuple_Type */
    _PyTraceRef a_aso[1] = {v};
    _PyTraceIns i_aso = {
        .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef obj = _PyMethodJit_BeEmit(&be, &i_aso, a_aso);
    _PyTraceRef a_tp[1] = {obj};
    _PyTraceIns i_tp = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Object_type, .imm = -1,
    };
    _PyTraceRef tp = _PyMethodJit_BeEmit(&be, &i_tp, a_tp);
    _PyTraceRef want_tp = _PyMethodJit_BeConst(&be, _PyTRACE_REP_PTR,
        (int64_t)(uintptr_t)(is_list ? &PyList_Type : &PyTuple_Type));
    _PyTraceRef a_tpeq[2] = {tp, want_tp};
    _PyTraceIns i_tpeq = {
        .op = _PyTRACE_OP_arith_Eq, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef tp_ok = _PyMethodJit_BeEmit(&be, &i_tpeq, a_tpeq);
    int g1 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g1 < 0) {
        return -1;
    }
    _PyTraceRef ga1[1] = {tp_ok};
    _PyTraceIns gi1 = {
        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g1,
    };
    (void)_PyMethodJit_BeEmit(&be, &gi1, ga1);

    /* Guard 3: ob_size == n */
    _PyTraceRef a_sz[1] = {obj};
    _PyTraceIns i_sz = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_SIZE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = is_list ? _PyTRACE_FIELD_List_size : _PyTRACE_FIELD_Tuple_size,
        .imm = -1,
    };
    _PyTraceRef sz = _PyMethodJit_BeEmit(&be, &i_sz, a_sz);
    _PyTraceRef want_sz = _PyMethodJit_BeConst(&be, _PyTRACE_REP_SIZE, (int64_t)n);
    _PyTraceRef a_szeq[2] = {sz, want_sz};
    _PyTraceIns i_szeq = {
        .op = _PyTRACE_OP_arith_Eq, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef sz_ok = _PyMethodJit_BeEmit(&be, &i_szeq, a_szeq);
    int g2 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g2 < 0) {
        return -1;
    }
    _PyTraceRef ga2[1] = {sz_ok};
    _PyTraceIns gi2 = {
        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g2,
    };
    (void)_PyMethodJit_BeEmit(&be, &gi2, ga2);

    /* Items pointer: list->ob_item or &tuple->ob_item[0] */
    _PyTraceRef items;
    if (is_list) {
        _PyTraceRef a_it[1] = {obj};
        _PyTraceIns i_it = {
            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_List_items, .imm = -1,
        };
        items = _PyMethodJit_BeEmit(&be, &i_it, a_it);
    }
    else {
        _PyTraceRef off = _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64,
                                   (int64_t)offsetof(PyTupleObject, ob_item));
        _PyTraceRef a_it[2] = {obj, off};
        _PyTraceIns i_it = {
            .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        items = _PyMethodJit_BeEmit(&be, &i_it, a_it);
    }

    /* Take temporary source BEFORE writing destinations (matches HOME_TAKE order) */
    _PyTraceRef taken_src = _PyTRACE_NO_REF;
    if (!src_local) {
        taken_src = v;
        _PyMethodJit_BeStoreHome(&be, src_slot, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
    }

    /* Publish items into destination slots, saving old owners */
    const _PyTraceFieldInfo *ivf = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    _PyTraceRef neg = _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64, -(int64_t)ivf->offset);
    _PyTraceRef a_base[2] = {items, neg};
    _PyTraceIns i_base = {
        .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef base = _PyMethodJit_BeEmit(&be, &i_base, a_base);

    _PyTraceRef old_refs[_PY_ROP_PARK];
    for (int k = 0; k < n; k++) {
        int slot = span_slot(&wc, 1, k);
        old_refs[k] = _PyMethodJit_BeLoadHome(&be, slot);
        _PyTraceRef la[1] = {base};
        _PyTraceIns li = {
            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_WORD, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_InlineValues_values, .imm = k,
        };
        _PyTraceRef item = _PyMethodJit_BeEmit(&be, &li, la);
        _PyTraceRef dup = _PyMethodJit_BeDup(&be, item);
        _PyMethodJit_BeStoreHome(&be, slot, dup);
    }

    /* Close old destination owners, then temporary source */
    for (int k = 0; k < n; k++) {
        _PyMethodJit_BeClose(&be, old_refs[k]);
    }
    if (taken_src != _PyTRACE_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_src);
    }

    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

/* ---- Generic template expansion ---------------------------------------- */

static void
wc_decode_operands(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
    const _PyIRWord *w = &wc->m->words[wc->w];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        uint64_t v = field_bits(w, o->offset, o->bits);
        switch (o->kind) {
            case _PyTRACE_TPLOPD_HOME:
                wc->opd[i] = v + o->part;
                wc->opd_local[i] = o->local == 1 ||
                                   (o->local == 0 && ((w[0] >> o->flag) & 1));
                break;
            case _PyTRACE_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                      64 - o->bits);
                wc->opd[i] = (uint64_t)((int64_t)wc->w + 1 + d);
                break;
            }
            case _PyTRACE_TPLOPD_CALL_HOME:
                wc->opd[i] = (uint64_t)_PyIR_CallOperand(
                    w, _PyIR_CallHasSelf(w[0]) + (int)o->offset - 1);
                wc->opd_local[i] = 0;
                break;
            default:
                wc->opd[i] = v;
                break;
        }
    }
}

/* Read template value index v into the current block (reusing local SSA ref
 * if defined in this block, else loading from its tpl_slot). */
static _PyTraceRef
wc_read_val(WordCtx *wc, BlockEmit *be, uint16_t v)
{
    if (wc->cur_val[v] != _PyTRACE_NO_REF) {
        return wc->cur_val[v];
    }
    if (wc->val_recipe[v] >= 0) {
        return (_PyTraceRef)(MJ_REF_RECIPE + (uint32_t)wc->val_recipe[v]);
    }
    if (wc->val_slot[v] >= 0) {
        _PyTraceRef r = _PyMethodJit_BeLoadTpl(be, (uint16_t)wc->val_slot[v], wc->val_rep[v]);
        wc->cur_val[v] = r;
        return r;
    }
    /* Value was a local home that HOME_TAKE did not take -> NULL / unused */
    return _PyTRACE_NO_REF;
}

/* Record definition of template value v in current block; spills to tpl_slot
 * immediately if v is used across template blocks. */
static void
wc_def_val(WordCtx *wc, BlockEmit *be, uint16_t v, _PyTraceRef r)
{
    wc->cur_val[v] = r;
    if (wc->val_slot[v] >= 0 && r < MJ_REF_RECIPE) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)wc->val_slot[v], r);
    }
}

static _PyTraceRef
wc_arg_ref(WordCtx *wc, BlockEmit *be, const _PyTraceTplArg *a, uint8_t rep)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_VALUE:
            return wc_read_val(wc, be, a->index);
        case _PyTRACE_TPLARG_CONST:
            return _PyMethodJit_BeConst(be, rep == _PyTRACE_REP_NONE ? _PyTRACE_REP_I64 : rep,
                            wc->consts[a->index]);
        case _PyTRACE_TPLARG_IMM:
            return _PyMethodJit_BeConst(be, rep == _PyTRACE_REP_NONE ? _PyTRACE_REP_I64 : rep,
                            (int64_t)wc->opd[a->index]);
        case _PyTRACE_TPLARG_TARGET:
            return _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR,
                            (int64_t)(uintptr_t)&wc->m->words[wc->opd[a->index]]);
        case _PyTRACE_TPLARG_FB:
            return _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)word_fb_entry(wc));
        case _PyTRACE_TPLARG_THREAD:
            return _PyMethodJit_BeThread(be);
        case _PyTRACE_TPLARG_FRAME:
            return _PyMethodJit_BeFrame(be);
        case _PyTRACE_TPLARG_SITE:
            return _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR,
                            (int64_t)(uintptr_t)&wc->m->words[wc->w]);
        case _PyTRACE_TPLARG_NEXT:
            return _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR,
                            (int64_t)(uintptr_t)&wc->m->words[wc->w + wc->wlen]);
        case _PyTRACE_TPLARG_HOME: {
            _PyTraceRef frame = _PyMethodJit_BeFrame(be);
            _PyTraceRef a0[1] = {frame};
            _PyTraceIns ins0 = {
                .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                .field = _PyTRACE_FIELD_Frame_slots, .imm = -1,
            };
            _PyTraceRef base = _PyMethodJit_BeEmit(be, &ins0, a0);
            _PyTraceRef off = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64,
                                       (int64_t)(wc->opd[a->index] * sizeof(PyValue)));
            _PyTraceRef a1[2] = {base, off};
            _PyTraceIns ins1 = {
                .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            };
            return _PyMethodJit_BeEmit(be, &ins1, a1);
        }
        case _PyTRACE_TPLARG_NULL:
            return _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0);
        case _PyTRACE_TPLARG_NAME:
            if (wc->m->code->co_names == NULL ||
                !PyTuple_Check(wc->m->code->co_names) ||
                wc->opd[a->index] >= (uint64_t)PyTuple_GET_SIZE(wc->m->code->co_names)) {
                wc->m->failed = 1;
                return _PyTRACE_NO_REF;
            }
            return _PyMethodJit_BeConst(be, _PyTRACE_REP_PTR,
                            (int64_t)(uintptr_t)_PyTrace_NameAt(wc->m->code, wc->opd[a->index]));
    }
    wc->m->failed = 1;
    return _PyTRACE_NO_REF;
}

static _PyTraceRef
be_new_slot(BlockEmit *be, uint16_t size)
{
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_trace_Slot,
        .rep = _PyTRACE_REP_PTR,
        .nargs = 0,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .imm = size,
    };
    return _PyMethodJit_BeEmit(be, &ins, NULL);
}

/* Lazily spill any recipes created in be->bid to tpl_slots before leaving
 * the block via an intra-template edge or split. */
static void
wc_flush_recipes(WordCtx *wc, BlockEmit *be)
{
    for (int r = 0; r < wc->nrecipes; r++) {
        MJRecipe *rec = &wc->recipes[r];
        if (rec->flushed || rec->cur_bid != be->bid) {
            continue;
        }
        for (int i = 0; i < rec->n; i++) {
            int16_t slot = alloc_tpl_slot(wc);
            _PyMethodJit_BeStoreTpl(be, (uint16_t)slot, rec->cur_ref[i]);
            rec->tpl_slot[i] = slot;
        }
        rec->flushed = 1;
    }
}

static _PyTraceRef
wc_struct_arg(WordCtx *wc, BlockEmit *be, const _PyTraceTplArg *a, uint16_t size)
{
    if (a->kind == _PyTRACE_TPLARG_VALUE && wc->val_recipe[a->index] >= 0) {
        const MJRecipe *rec = &wc->recipes[wc->val_recipe[a->index]];
        _PyTraceRef slot = be_new_slot(be, size);
        for (int i = 0; i < rec->n; i++) {
            const _PyTraceFieldInfo *f = &_PyTrace_Fields[rec->field[i]];
            _PyTraceRef v = (rec->cur_bid == be->bid)
                ? rec->cur_ref[i]
                : _PyMethodJit_BeLoadTpl(be, (uint16_t)rec->tpl_slot[i], rec->rep[i]);
            if (f->rep == _PyTRACE_REP_WORD && f->shape == _PyTRACE_SHAPE_SCALAR &&
                rec->rep[i] == _PyTRACE_REP_PTR) {
                /* Guarded field holds address of fb word -> load dynamically */
                v = be_load_word_at_ptr(be, v);
            }
            _PyTraceRef sa[2] = {slot, v};
            _PyTraceIns si = {
                .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                .field = rec->field[i], .imm = -1,
            };
            (void)_PyMethodJit_BeEmit(be, &si, sa);
        }
        return slot;
    }
    return wc_arg_ref(wc, be, a, _PyTRACE_REP_PTR);
}

static int
wc_op_args(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op,
           _PyTraceRef *args, int64_t *imm, _PyTraceRef *out_slot)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    int n = 0;
    *imm = 0;
    *out_slot = _PyTRACE_NO_REF;
    for (int i = 0; i < op->nargs; i++) {
        const _PyTraceTplArg *a = TPL_ARG(wc->tpl, op, i);
        if (is_field_op(op->op) && i == 1) {
            if (a->kind == _PyTRACE_TPLARG_NOINDEX) {
                *imm = -1;
                continue;
            }
            if (a->kind == _PyTRACE_TPLARG_CONST) {
                *imm = wc->consts[a->index];
                continue;
            }
            if (a->kind == _PyTRACE_TPLARG_IMM) {
                *imm = (int64_t)wc->opd[a->index];
                continue;
            }
            args[n++] = wc_arg_ref(wc, be, a, _PyTRACE_REP_SIZE);
            continue;
        }
        int j = is_field_op(op->op) && i > 1 ? i - 1 : i;
        uint8_t rep = j < info->nargs ? info->args[j] : _PyTRACE_REP_I64;
        if (is_field_op(op->op) && i == 2) {
            rep = _PyTrace_Fields[op->aux].rep;
            if (_PyTrace_Fields[op->aux].owned && rep == _PyTRACE_REP_PTR &&
                a->kind == _PyTRACE_TPLARG_VALUE &&
                _PyTRACE_TPLV_REP(TPL_VALUE(wc->tpl, a->index)) == _PyTRACE_REP_WORD) {
                rep = _PyTRACE_REP_WORD;
            }
        }
        if (!is_field_op(op->op) && ((info->structs >> j) & 1)) {
            args[n++] = wc_struct_arg(wc, be, a, info->struct_size);
            continue;
        }
        args[n++] = wc_arg_ref(wc, be, a, rep);
    }
    if (!is_field_op(op->op) && info->out_size) {
        *out_slot = be_new_slot(be, info->out_size);
        args[n++] = *out_slot;
    }
    return wc->m->failed ? -1 : n;
}

static int
needs_drain_after(int op)
{
    if (op == _PyTRACE_OP_frame_DrainFinalizers ||
        op == _PyTRACE_OP_own_RetireFrame ||
        op == _PyTRACE_OP_own_RetireFixed) {
        return 0;
    }
    uint8_t re = _PyTrace_Ops[op].reentry;
    return re == _PyTRACE_REENTRY_DRAINS || re == _PyTRACE_REENTRY_PYTHON;
}

static int
needs_ip_before_call(int op)
{
    if (_PyTrace_Ops[op].pure) {
        return 0;
    }
    switch (op) {
        case _PyTRACE_OP_frame_Unobserved:
        case _PyTRACE_OP_frame_InitImage:
        case _PyTRACE_OP_frame_StartEntry:
        case _PyTRACE_OP_frame_PushHead:
        case _PyTRACE_OP_frame_DrainFinalizers:
        case _PyTRACE_OP_own_RetireFixed:
        case _PyTRACE_OP_fb_RecordCallTarget:
        case _PyTRACE_OP_fb_Tick:
            return 0;
        default:
            return 1;
    }
}

/* Return how many outgoing template edges op uses (excluding edges we redirect
 * to INTERPRET rather than lowering the template target). */
static int
tpl_op_active_edges(const _PyTraceTplOp *op)
{
    if (op->code == _PyTRACE_TPL_BRANCH) {
        return 2;
    }
    if (op->code == _PyTRACE_TPL_GOTO) {
        return 1;
    }
    if (op->code == _PyTRACE_TPL_CASES) {
        const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
        if (info->lowering == _PyTRACE_LOWER_MACHINE) {
            return (info->ncases == 2 && info->cases[1] == _PyTRACE_REP_NONE) ? 2 : 1;
        }
        return op->flags;
    }
    return 0;
}

/* Helper: whether edge ei of op in block bi is an inlineable hot-continuation
 * edge (either GOTO, machine-CASES case 0, frame.Unobserved case 0,
 * BRANCH(cond ? dst : pure_miss), or BRANCH(cond ? cold : hot)). */
static int
wc_is_inline_edge(const WordCtx *wc, const _PyTraceTplOp *op, int ei)
{
    const _PyTraceTpl *t = wc->tpl;
    if (op->code == _PyTRACE_TPL_GOTO) {
        return ei == 0;
    }
    if (op->code == _PyTRACE_TPL_CASES) {
        if (ei != 0) {
            return 0;
        }
        if (_PyTrace_Ops[op->op].lowering == _PyTRACE_LOWER_MACHINE) {
            return 1;
        }
        if ((op->op == _PyTRACE_OP_frame_Unobserved ||
             op->op == _PyTRACE_OP_fb_PolyMethod ||
             mj_is_poly_shape_op(op->op)) && op->flags == 2) {
            const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
            const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
            return e0->nargs == 0 && e1->nargs == 0;
        }
        return 0;
    }
    if (op->code == _PyTRACE_TPL_BRANCH) {
        const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
        const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
        int e0_miss = (e0->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e0->block]);
        int e1_miss = (e1->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e1->block]);
        if (ei == 0 && !e0_miss && e1_miss) {
            return 1;
        }
        if (ei == 1 && !e1_miss && e0_miss) {
            return 1;
        }
        if (ei == 1 && !e1_miss && !e0_miss &&
            (e0->freq == 2 || wc->tb_cold[e0->block]) &&
            !wc->tb_cold[e1->block] && e0->nargs == 0) {
            return 1;
        }
        return 0;
    }
    return 0;
}

/* Pre-pass over template t: compute reachability, hot/cold blocks, single-pred
 * inlineable chains, small tail-duplicable merge blocks, and cross-block value slots. */
static int
wc_analyze_template(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
    uint8_t tb_inline_cand[MJ_MAX_TPL_BLOCKS];
    int16_t tb_inline_pred[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_hot[MJ_MAX_TPL_BLOCKS];
    uint8_t tb_all_inline_preds[MJ_MAX_TPL_BLOCKS];

    for (int v = 0; v < t->nvalues; v++) {
        wc->val_slot[v] = -1;
        wc->val_rep[v] = _PyTRACE_TPLV_REP(TPL_VALUE(t, v));
        wc->val_recipe[v] = -1;
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        wc->tb_block[bi] = -1;
        wc->tb_reach[bi] = 0;
        wc->tb_cold[bi] = 1;
        wc->tb_pure_miss[bi] = (b->nops == 1 && TPL_OP(t, b->ops)->code == _PyTRACE_TPL_MISS);
        wc->tb_retired[bi] = 0;
        wc->tb_inline[bi] = 0;
        wc->tb_taildup[bi] = 0;
        wc->tb_no_standalone[bi] = 0;
        wc->tb_preds[bi] = 0;
        wc->tb_inline_next[bi] = -1;
        wc->tb_root[bi] = -1;
        tb_inline_cand[bi] = 0;
        tb_inline_pred[bi] = -1;
        tb_hot[bi] = 0;
        tb_all_inline_preds[bi] = 1;
    }

    /* 0. Propagate pure-miss blocks: a 1-op GOTO that unconditionally passes
     * a constant failing bool into a target block starting with CHECK or
     * BRANCH-to-miss (e.g. ^No in ExactList / ListInBounds / ExactFunc). */
    if (t->nblocks > 1) {
    for (int pass = 0; pass < 4; pass++) {
        int changed = 0;
        for (int bi = 1; bi < t->nblocks; bi++) {
            if (wc->tb_pure_miss[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            if (b->nops != 1) {
                continue;
            }
            const _PyTraceTplOp *op0 = TPL_OP(t, b->ops);
            if (op0->code != _PyTRACE_TPL_GOTO) {
                continue;
            }
            const _PyTraceTplEdge *ge = TPL_EDGE(t, op0->aux);
            if (ge->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[ge->block]) {
                wc->tb_pure_miss[bi] = 1;
                changed = 1;
                continue;
            }
            if (ge->block == bi) {
                continue;
            }
            const _PyTraceTplBlock *dst = TPL_BLOCK(t, ge->block);
            if (dst->nops == 0 || dst->nparams != ge->nargs) {
                continue;
            }
            const _PyTraceTplOp *dop = TPL_OP(t, dst->ops);
            if ((dop->code == _PyTRACE_TPL_CHECK || dop->code == _PyTRACE_TPL_BRANCH) &&
                dop->nargs >= 1) {
                const _PyTraceTplArg *da = TPL_ARG(t, dop, 0);
                if (da->kind != _PyTRACE_TPLARG_VALUE) {
                    continue;
                }
                int match_p = -1;
                for (int p = 0; p < dst->nparams; p++) {
                    if (TPL_PARAM(t, dst, p) == da->index) {
                        match_p = p;
                        break;
                    }
                }
                if (match_p < 0) {
                    continue;
                }
                const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, ge, match_p);
                if (ea->kind != _PyTRACE_TPLARG_CONST) {
                    continue;
                }
                int64_t cv = wc->consts[ea->index];
                if (dop->code == _PyTRACE_TPL_CHECK && cv == 0) {
                    wc->tb_pure_miss[bi] = 1;
                    changed = 1;
                }
                else if (dop->code == _PyTRACE_TPL_BRANCH) {
                    const _PyTraceTplEdge *be_taken = TPL_EDGE(t, dop->aux + (cv != 0 ? 0 : 1));
                    if (be_taken->block == _PyTRACE_TPL_NO_BLOCK ||
                        wc->tb_pure_miss[be_taken->block]) {
                        wc->tb_pure_miss[bi] = 1;
                        changed = 1;
                    }
                }
            }
        }
        if (!changed) {
            break;
        }
    }
    }

    /* 1. Reachability BFS from block 0 + predecessor counts */
    int16_t queue[MJ_MAX_TPL_BLOCKS];
    int qh = 0, qt = 0;
    wc->tb_reach[0] = 1;
    wc->tb_preds[0] = 1;
    queue[qt++] = 0;
    while (qh < qt) {
        int bi = queue[qh++];
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            int nedges = tpl_op_active_edges(op);
            for (int ei = 0; ei < nedges; ei++) {
                const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
                    continue;
                }
                int dst = e->block;
                wc->tb_preds[dst]++;
                if (!wc->tb_reach[dst]) {
                    wc->tb_reach[dst] = 1;
                    queue[qt++] = (int16_t)dst;
                }
            }
        }
    }

    /* 2. Hot-only BFS from block 0 (skipping freq==2 cold edges), unless forced cold */
    if (!wc->force_cold) {
        qh = qt = 0;
        tb_hot[0] = 1;
        wc->tb_cold[0] = 0;
        queue[qt++] = 0;
        while (qh < qt) {
            int bi = queue[qh++];
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = tpl_op_active_edges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->freq == 2 || e->block == _PyTRACE_TPL_NO_BLOCK ||
                        wc->tb_pure_miss[e->block]) {
                        continue;
                    }
                    int dst = e->block;
                    if (!tb_hot[dst]) {
                        tb_hot[dst] = 1;
                        wc->tb_cold[dst] = 0;
                        queue[qt++] = (int16_t)dst;
                    }
                }
            }
        }
    }

    /* 2b. For Return.* arms, mark every block reachable after own.Retire* as
     * frame-retired so subsequent _PyMethodJit_BeClose() calls never write a freed frame's
     * instr_ptr. */
    if (wc->is_return_arm) {
        qh = qt = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            int retires = 0;
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                if (op->code == _PyTRACE_TPL_OP &&
                    (op->op == _PyTRACE_OP_own_RetireFrame ||
                     op->op == _PyTRACE_OP_own_RetireFixed)) {
                    retires = 1;
                    break;
                }
            }
            if (!retires) {
                continue;
            }
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = tpl_op_active_edges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block] &&
                        !wc->tb_retired[e->block]) {
                        wc->tb_retired[e->block] = 1;
                        queue[qt++] = (int16_t)e->block;
                    }
                }
            }
        }
        while (qh < qt) {
            int bi = queue[qh++];
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = tpl_op_active_edges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block] &&
                        !wc->tb_retired[e->block]) {
                        wc->tb_retired[e->block] = 1;
                        queue[qt++] = (int16_t)e->block;
                    }
                }
            }
        }
    }

    /* 2c. Classify incoming edges for inline & tail-duplication eligibility */
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            int nedges = tpl_op_active_edges(op);
            for (int ei = 0; ei < nedges; ei++) {
                const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
                    continue;
                }
                int dst = e->block;
                if (wc_is_inline_edge(wc, op, ei)) {
                    tb_inline_cand[dst] = 1;
                    tb_inline_pred[dst] = (int16_t)bi;
                }
                else {
                    tb_all_inline_preds[dst] = 0;
                }
            }
        }
    }

    /* 3. Mark single-predecessor inlineable blocks (matching hot/cold class) */
    for (int bi = 1; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        if (wc->tb_preds[bi] == 1 && tb_inline_cand[bi] && tb_inline_pred[bi] >= 0 &&
            wc->tb_cold[bi] == wc->tb_cold[tb_inline_pred[bi]] &&
            wc->tb_inline_next[tb_inline_pred[bi]] < 0) {
            wc->tb_inline[bi] = 1;
            wc->tb_inline_next[tb_inline_pred[bi]] = (int16_t)bi;
        }
    }

    /* 3b. Mark small acyclic merge blocks (e.g. ^Publish, ^Finish) as
     * tail-duplicable into every inlineable predecessor edge. */
    uint16_t tb_tail_ops[MJ_MAX_TPL_BLOCKS];
    for (int bi = 0; bi < t->nblocks; bi++) {
        tb_tail_ops[bi] = 0;
    }
    if (t->nblocks > 2) {
    for (int pass = 0; pass < 4; pass++) {
        int changed = 0;
        for (int bi = 1; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
                wc->tb_inline[bi] || wc->tb_taildup[bi]) {
                continue;
            }
            if (!tb_inline_cand[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            if (b->nops > 24) {
                continue;
            }
            int ok = 1;
            int total_ops = b->nops;
            for (int i = 0; i < b->nops && ok; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                switch (op->code) {
                    case _PyTRACE_TPL_ARGS_SPEND:
                    case _PyTRACE_TPL_RECIPE:
                    case _PyTRACE_TPL_PUBLISH_ITEMS:
                    case _PyTRACE_TPL_TAKE_HOMES:
                    case _PyTRACE_TPL_CLOSE_ITEMS:
                    case _PyTRACE_TPL_CASES:
                        ok = 0;
                        break;
                    case _PyTRACE_TPL_TAKE_RANGE:
                        if (op->flags == _PyTRACE_TPL_NO_OPERAND) {
                            ok = 0;
                        }
                        break;
                    case _PyTRACE_TPL_OP:
                        if ((_PyTrace_Ops[op->op].lowering == _PyTRACE_LOWER_CALL &&
                             needs_drain_after(op->op)) ||
                            op->op == _PyTRACE_OP_fb_RecordCallTarget) {
                            ok = 0;
                        }
                        break;
                    case _PyTRACE_TPL_GOTO: {
                        const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                        if (ge->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[ge->block]) {
                            if (wc->tb_taildup[ge->block]) {
                                total_ops += tb_tail_ops[ge->block];
                                if (total_ops > 24) {
                                    ok = 0;
                                }
                            }
                            else if (wc->tb_inline[ge->block] &&
                                     wc->tb_inline_next[bi] == (int16_t)ge->block) {
                                /* Single-pred inlined continuation (e.g. ^Done -> EXIT):
                                 * verify it is small and terminates safely. */
                                int cur = ge->block;
                                int depth = 0;
                                while (cur >= 0 && ok && depth++ < 8) {
                                    const _PyTraceTplBlock *cb = TPL_BLOCK(t, cur);
                                    total_ops += cb->nops;
                                    if (total_ops > 24) {
                                        ok = 0;
                                        break;
                                    }
                                    int next_cur = -1;
                                    for (int k = 0; k < cb->nops && ok; k++) {
                                        const _PyTraceTplOp *cop = TPL_OP(t, cb->ops + k);
                                        if (cop->code == _PyTRACE_TPL_GOTO) {
                                            const _PyTraceTplEdge *ce = TPL_EDGE(t, cop->aux);
                                            if (ce->block != _PyTRACE_TPL_NO_BLOCK &&
                                                !wc->tb_pure_miss[ce->block]) {
                                                if (wc->tb_inline[ce->block] &&
                                                    wc->tb_inline_next[cur] == (int16_t)ce->block) {
                                                    next_cur = ce->block;
                                                }
                                                else if (wc->tb_taildup[ce->block]) {
                                                    total_ops += tb_tail_ops[ce->block];
                                                    if (total_ops > 24) {
                                                        ok = 0;
                                                    }
                                                }
                                                else {
                                                    ok = 0;
                                                }
                                            }
                                        }
                                        else if (tpl_op_active_edges(cop) > 0 ||
                                                 cop->code == _PyTRACE_TPL_ARGS_SPEND ||
                                                 cop->code == _PyTRACE_TPL_RECIPE ||
                                                 cop->code == _PyTRACE_TPL_PUBLISH_ITEMS ||
                                                 cop->code == _PyTRACE_TPL_TAKE_HOMES ||
                                                 cop->code == _PyTRACE_TPL_CLOSE_ITEMS ||
                                                 (cop->code == _PyTRACE_TPL_TAKE_RANGE &&
                                                  cop->flags == _PyTRACE_TPL_NO_OPERAND) ||
                                                 (cop->code == _PyTRACE_TPL_OP &&
                                                  _PyTrace_Ops[cop->op].lowering == _PyTRACE_LOWER_CALL &&
                                                  needs_drain_after(cop->op))) {
                                            ok = 0;
                                        }
                                    }
                                    cur = next_cur;
                                }
                                if (depth >= 8) {
                                    ok = 0;
                                }
                            }
                            else {
                                ok = 0;
                            }
                        }
                        break;
                    }
                    case _PyTRACE_TPL_BRANCH: {
                        /* Allow BRANCH inside taildup only if edges are pure_miss,
                         * standalone non-taildup, or already-inlined single-pred child. */
                        for (int ei = 0; ei < 2 && ok; ei++) {
                            const _PyTraceTplEdge *be_e = TPL_EDGE(t, op->aux + ei);
                            if (be_e->block == _PyTRACE_TPL_NO_BLOCK ||
                                wc->tb_pure_miss[be_e->block]) {
                                continue;
                            }
                            if (be_e->block == bi) {
                                ok = 0;
                                break;
                            }
                            if (wc->tb_inline[be_e->block] &&
                                wc->tb_inline_next[bi] == (int16_t)be_e->block) {
                                const _PyTraceTplBlock *cb = TPL_BLOCK(t, be_e->block);
                                total_ops += cb->nops;
                                if (total_ops > 24 || wc->tb_inline_next[be_e->block] >= 0) {
                                    ok = 0;
                                }
                                /* Child must terminate without further template edges */
                                for (int k = 0; k < cb->nops && ok; k++) {
                                    if (tpl_op_active_edges(TPL_OP(t, cb->ops + k)) > 0) {
                                        ok = 0;
                                    }
                                }
                            }
                            else if (wc->tb_taildup[be_e->block]) {
                                ok = 0;
                            }
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
            if (ok) {
                wc->tb_taildup[bi] = 1;
                tb_tail_ops[bi] = (uint16_t)total_ops;
                if (tb_all_inline_preds[bi]) {
                    wc->tb_no_standalone[bi] = 1;
                }
                changed = 1;
            }
        }
        if (!changed) {
            break;
        }
    }
    }

    /* 4. Map each reachable block to its inline-chain root */
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
            wc->tb_inline[bi] || wc->tb_no_standalone[bi]) {
            continue;
        }
        int cur = bi;
        while (cur >= 0) {
            wc->tb_root[cur] = (int16_t)bi;
            cur = wc->tb_inline_next[cur];
        }
    }

    /* 5. Allocate tpl_slots for params of non-inlined standalone reachable blocks. */
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
            wc->tb_inline[bi] || wc->tb_no_standalone[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int p = 0; p < b->nparams; p++) {
            uint16_t pv = TPL_PARAM(t, b, p);
            if (wc->val_slot[pv] < 0) {
                wc->val_slot[pv] = alloc_tpl_slot(wc);
            }
        }
    }

    /* 6. Walk each standalone root's inline + taildup chain to detect
     * cross-root or cross-split uses. */
    for (int root = 0; root < t->nblocks; root++) {
        if (!wc->tb_reach[root] || wc->tb_pure_miss[root] ||
            wc->tb_inline[root] || wc->tb_no_standalone[root]) {
            continue;
        }
        uint8_t split_seen = 0;
        int16_t def_seg[_PyTRACE_TPL_MAX_VALUES];
        uint8_t in_root[_PyTRACE_TPL_MAX_VALUES];
        for (int v = 0; v < t->nvalues; v++) {
            def_seg[v] = -1;
            in_root[v] = 0;
        }
        int seg = 0;
        int bi = root;
        int steps = 0;
        while (bi >= 0 && steps++ < MJ_MAX_TPL_BLOCKS) {
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int p = 0; p < b->nparams; p++) {
                uint16_t pv = TPL_PARAM(t, b, p);
                in_root[pv] = 1;
                def_seg[pv] = (int16_t)seg;
            }
            int next_bi = wc->tb_inline_next[bi];
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                for (int j = 0; j < op->nargs; j++) {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, j);
                    if (a->kind == _PyTRACE_TPLARG_VALUE) {
                        uint16_t v = a->index;
                        if (!in_root[v] || (split_seen && def_seg[v] != seg)) {
                            if (wc->val_slot[v] < 0) {
                                wc->val_slot[v] = alloc_tpl_slot(wc);
                            }
                        }
                    }
                }
                int nedges = tpl_op_active_edges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    int inlined = 0;
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block]) {
                        if (wc->tb_inline[e->block] &&
                            wc->tb_inline_next[bi] == (int16_t)e->block) {
                            inlined = 1;
                        }
                        else if (wc->tb_taildup[e->block] &&
                                 wc_is_inline_edge(wc, op, ei)) {
                            inlined = 1;
                            if (next_bi < 0) {
                                next_bi = e->block;
                            }
                        }
                    }
                    int eval_in_be = inlined || op->code == _PyTRACE_TPL_GOTO;
                    for (int j = 0; j < e->nargs; j++) {
                        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, j);
                        if (ea->kind == _PyTRACE_TPLARG_VALUE) {
                            uint16_t v = ea->index;
                            if (!eval_in_be || !in_root[v] ||
                                (split_seen && def_seg[v] != seg)) {
                                if (wc->val_slot[v] < 0) {
                                    wc->val_slot[v] = alloc_tpl_slot(wc);
                                }
                            }
                        }
                    }
                }
                if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                    in_root[op->dst] = 1;
                    def_seg[op->dst] = (int16_t)seg;
                }
                int splits = 0;
                if (op->code == _PyTRACE_TPL_ARGS_SPEND) {
                    splits = 1;
                }
                else if (op->code == _PyTRACE_TPL_TAKE_RANGE &&
                         op->flags == _PyTRACE_TPL_NO_OPERAND) {
                    splits = 1;
                }
                else if (op->code == _PyTRACE_TPL_OP &&
                         _PyTrace_Ops[op->op].lowering == _PyTRACE_LOWER_CALL &&
                         needs_drain_after(op->op)) {
                    splits = 1;
                }
                if (splits) {
                    split_seen = 1;
                    seg++;
                }
            }
            bi = next_bi;
        }
    }

    /* 7. Pre-allocate MJBlocks for reachable non-inlined standalone blocks */
    int has_record_call = 0, has_fb_tick = 0;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyTRACE_TPL_OP &&
                op->op == _PyTRACE_OP_fb_RecordCallTarget) {
                has_record_call = 1;
            }
            else if (op->code == _PyTRACE_TPL_CASES &&
                     op->op == _PyTRACE_OP_fb_Tick) {
                has_fb_tick = 1;
            }
        }
    }
    wc->defer_record_call = (uint8_t)(has_record_call && has_fb_tick);
    wc->pending_record_call = 0;
    wc->record_fn_slot = -1;
    wc->record_fb_slot = -1;

    wc->tb_block[0] = wc->entry_bid;
    for (int bi = 1; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] ||
            wc->tb_inline[bi] || wc->tb_no_standalone[bi]) {
            continue;
        }
        int32_t bid = _PyMethodJit_NewBlock(wc->m, -1, wc->tb_cold[bi]);
        if (bid < 0) {
            return -1;
        }
        wc->tb_block[bi] = bid;
    }
    return 0;
}

/* Bind edge arguments (and optional payload ref) directly into wc->cur_val[]
 * for an inlined target template block without leaving the current MJBlock. */
static void
wc_bind_inline_edge(WordCtx *wc, BlockEmit *be, int edge_idx, _PyTraceRef payload_ref)
{
    const _PyTraceTpl *t = wc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;

    _PyTraceRef vals[_PyTRACE_TPL_MAX_VALUES];
    int8_t rec[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && wc->val_recipe[ea->index] >= 0) {
            rec[i] = wc->val_recipe[ea->index];
            vals[i] = _PyTRACE_NO_REF;
        }
        else {
            rec[i] = -1;
            vals[i] = wc_arg_ref(wc, be, ea, wc->val_rep[pv]);
        }
    }
    if (npayload >= 1 && payload_ref != _PyTRACE_NO_REF) {
        uint16_t pv0 = TPL_PARAM(t, tb, 0);
        wc->val_recipe[pv0] = -1;
        wc_def_val(wc, be, pv0, payload_ref);
    }
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        if (rec[i] >= 0) {
            wc->val_recipe[pv] = rec[i];
        }
        else {
            wc->val_recipe[pv] = -1;
            wc_def_val(wc, be, pv, vals[i]);
        }
    }
}

/* Resolve a template edge to a target MJBlock id, creating a small edge-move
 * adapter block if the edge passes e->nargs > 0 arguments to target params.
 * If inline_in_be != NULL and e->nargs > 0, emits the edge moves directly into
 * inline_in_be (used for GOTO). */
static int32_t
wc_resolve_edge(WordCtx *wc, BlockEmit *inline_in_be, int edge_idx,
                int16_t *out_payload_slot, int16_t *out_second_slot)
{
    const _PyTraceTpl *t = wc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    if (out_payload_slot != NULL) {
        *out_payload_slot = -1;
    }
    if (out_second_slot != NULL) {
        *out_second_slot = -1;
    }
    if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
        /* Cold generic miss fallback: fb.Tick -> due must exit to raw _PyEval_JitMiss
         * (not back to itself and not to _PyEval_JitInterpret which would re-run the
         * specialized arm). */
        if (wc->raw_miss_bid >= 0) {
            return wc->raw_miss_bid;
        }
        /* Generic arms (ncands > 0) use a NO_BLOCK edge for fb.Tick -> due
         * (specialization warmup), NOT a specialization guard miss. */
        if (wc->tpl->ncands > 0) {
            return _PyMethodJit_GetInterpretBlock(wc->m, wc->w);
        }
        return _PyMethodJit_GetMissBlock(wc->m, wc->w);
    }
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;
    if (out_payload_slot != NULL && npayload >= 1) {
        *out_payload_slot = wc->val_slot[TPL_PARAM(t, tb, 0)];
    }
    if (out_second_slot != NULL && npayload >= 2) {
        *out_second_slot = wc->val_slot[TPL_PARAM(t, tb, 1)];
    }
    int32_t target_bid = wc->tb_block[e->block];
    if (e->nargs == 0) {
        return target_bid;
    }
    BlockEmit adapter;
    BlockEmit *dst_be = inline_in_be;
    int32_t adapter_bid = -1;
    if (dst_be == NULL) {
        adapter_bid = _PyMethodJit_NewBlock(wc->m, -1,
            wc->force_cold || e->freq == 2 || wc->tb_cold[e->block]);
        if (adapter_bid < 0) {
            return -1;
        }
        _PyMethodJit_BeInit(&adapter, wc->m, adapter_bid, wc->w, wc->tb_retired[e->block], NULL);
        /* In an adapter block, template values must be read from tpl_slots */
        dst_be = &adapter;
    }
    /* Evaluate all edge args before storing to avoid clobbering cycles */
    _PyTraceRef vals[_PyTRACE_TPL_MAX_VALUES];
    int16_t dst_slots[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && wc->val_recipe[ea->index] >= 0) {
            /* Recipe propagation via block param: copy recipe index */
            wc->val_recipe[pv] = wc->val_recipe[ea->index];
            vals[i] = _PyTRACE_NO_REF;
            dst_slots[i] = -1;
            continue;
        }
        if (dst_be == &adapter && ea->kind == _PyTRACE_TPLARG_VALUE) {
            vals[i] = _PyMethodJit_BeLoadTpl(dst_be, (uint16_t)wc->val_slot[ea->index],
                                  wc->val_rep[ea->index]);
        }
        else {
            vals[i] = wc_arg_ref(wc, dst_be, ea, wc->val_rep[pv]);
        }
        dst_slots[i] = wc->val_slot[pv];
    }
    for (int i = 0; i < e->nargs; i++) {
        if (dst_slots[i] >= 0) {
            _PyMethodJit_BeStoreTpl(dst_be, (uint16_t)dst_slots[i], vals[i]);
        }
    }
    if (adapter_bid >= 0) {
        wc->m->blocks[adapter_bid].term = MJ_TERM_JUMP;
        wc->m->blocks[adapter_bid].succ[0] = target_bid;
        return adapter_bid;
    }
    return target_bid;
}

static int
wc_expand_op(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op,
             const _PyTraceTplOp *next_op)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    /* Mark departure before frame retirement so _PyJit_Reclaim keeps unit live */
    if (op->op == _PyTRACE_OP_own_RetireFrame || op->op == _PyTRACE_OP_own_RetireFixed) {
        _PyTraceIns md = {
            .op = _PyTRACE_OP_frame_MarkDeparture, .rep = _PyTRACE_REP_NONE,
            .nargs = 0, .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
        };
        (void)_PyMethodJit_BeEmit(be, &md, NULL);
    }
    if (op->op == _PyTRACE_OP_own_Close) {
        _PyTraceRef v = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyTRACE_REP_WORD);
        if (v != _PyTRACE_NO_REF) {
            _PyMethodJit_BeClose(be, v);
        }
        return wc->m->failed ? -1 : 0;
    }
    if (op->op == _PyTRACE_OP_own_Dup) {
        _PyTraceRef v = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyTRACE_REP_WORD);
        _PyTraceRef r = _PyMethodJit_BeDup(be, v);
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            wc_def_val(wc, be, op->dst, r);
        }
        return wc->m->failed ? -1 : 0;
    }

    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
    int64_t imm;
    _PyTraceRef out_slot;
    int n = wc_op_args(wc, be, op, args, &imm, &out_slot);
    if (n < 0) {
        return -1;
    }

    if (op->op == _PyTRACE_OP_fb_RecordCallTarget && wc->defer_record_call && n == 2) {
        int16_t s_fn = alloc_tpl_slot(wc);
        int16_t s_fb = alloc_tpl_slot(wc);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)s_fn, args[0]);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)s_fb, args[1]);
        wc->pending_record_call = 1;
        wc->record_fn_slot = s_fn;
        wc->record_fb_slot = s_fb;
        return wc->m->failed ? -1 : 0;
    }

    /* Fold frame.HasSelf(site) and inline frame.SelfOperand(frame, site) */
    if (op->op == _PyTRACE_OP_frame_HasSelf && n == 1 &&
        op->dst != _PyTRACE_TPL_NO_VALUE) {
        const _PyTraceIR *ir = be_block(be)->ir;
        if (ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
            (uintptr_t)ir->ins[args[0]].imm == (uintptr_t)&wc->m->words[wc->w]) {
            wc_def_val(wc, be, op->dst,
                       _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL,
                                _PyIR_CallHasSelf(wc->m->words[wc->w])));
            return wc->m->failed ? -1 : 0;
        }
    }
    if (op->op == _PyTRACE_OP_frame_SelfOperand && n == 2 &&
        op->dst != _PyTRACE_TPL_NO_VALUE && args[0] == be->frame) {
        const _PyTraceIR *ir = be_block(be)->ir;
        if (ir->ins[args[1]].op == _PyTRACE_OP_trace_Const &&
            (uintptr_t)ir->ins[args[1]].imm == (uintptr_t)&wc->m->words[wc->w] &&
            _PyIR_CallHasSelf(wc->m->words[wc->w])) {
            int sslot = _PyIR_CallOperand(&wc->m->words[wc->w], 0);
            wc_def_val(wc, be, op->dst, _PyMethodJit_BeLoadHome(be, sslot));
            return wc->m->failed ? -1 : 0;
        }
    }

#ifndef Py_STATS
    /* Inline frame.PushHead(child, ce) (_PyRop_PushHead -> _PyFrame_InitPushHead):
     * 7 fixed-offset stores into child, avoiding a C call on every exact call. */
    if (op->op == _PyTRACE_OP_frame_PushHead && n == 2 && !be_block(be)->is_cold) {
        static_assert(offsetof(_PyInterpreterFrame, owner) ==
                      offsetof(_PyInterpreterFrame, pending_kwargs) + 2,
                      "PushHead inline requires owner immediately after pending_kwargs");
        static_assert(offsetof(_PyInterpreterFrame, disturbed) ==
                      offsetof(_PyInterpreterFrame, pending_kwargs) + 4,
                      "PushHead inline requires cold/owns_code byte between owner and disturbed");
        _PyTraceRef child = args[0];
        _PyTraceRef ce = args[1];
        _PyTraceRef func = _PyMethodJit_BeLoadFieldCached(
            be, child, _PyTRACE_FIELD_Frame_funcobj, _PyTRACE_REP_PTR, -1);
        _PyTraceRef globals = _PyMethodJit_BeLoadFieldCached(
            be, func, _PyTRACE_FIELD_Function_globals, _PyTRACE_REP_PTR, -1);
        _PyMethodJit_BeInitField(be, child, _PyTRACE_FIELD_Frame_globals, -1, globals);
        _PyTraceRef exec = _PyMethodJit_BeLoadAtOff(
            be, ce, (int64_t)offsetof(_PyFbCallee, exec), _PyTRACE_REP_PTR);
        _PyTraceRef code = _PyMethodJit_BeLoadAtOff(
            be, exec, (int64_t)offsetof(_PyCodeExec, code), _PyTRACE_REP_PTR);
        _PyTraceRef words = _PyMethodJit_BeLoadAtOff(
            be, exec, (int64_t)offsetof(_PyCodeExec, words), _PyTRACE_REP_PTR);
        _PyMethodJit_BeInitField(be, child, _PyTRACE_FIELD_Frame_executable, -1, code);
        _PyMethodJit_BeInitField(be, child, _PyTRACE_FIELD_Frame_instr_ptr, -1, words);
        be_store_at_off(be, child, (int64_t)offsetof(_PyInterpreterFrame, ir_words), words);
        /* pending_kwargs = IR_NO_DST (2B), owner = FRAME_OWNED_BY_THREAD (1B),
         * cold = 0 / owns_code = 0 (1B) in one 4-byte store. */
        uint32_t packed = (uint32_t)(uint16_t)IR_NO_DST |
                          ((uint32_t)(uint8_t)FRAME_OWNED_BY_THREAD << 16);
        be_store_u32_at(be, child,
                        (int64_t)offsetof(_PyInterpreterFrame, pending_kwargs),
                        _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)packed));
#ifdef Py_DEBUG
        _PyInterpreterFrame probe = {0};
        probe.lltrace = 1;
        for (int bi = (int)offsetof(_PyInterpreterFrame, disturbed) + 1;
             bi < (int)offsetof(_PyInterpreterFrame, slots); bi++) {
            if (((const uint8_t *)&probe)[bi] != 0) {
                be_store_u8_at(be, child, (int64_t)bi, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 0));
                break;
            }
        }
#endif
        wc->had_effect = 1;
        return wc->m->failed ? -1 : 0;
    }
#endif

    /* Inline own.RetireFixed for small frames (nlocals <= 8, any nconst in release,
     * nconst <= 8 in debug): guard non-chunk-head and mortal f_funcobj (else cold
     * _PyRop_RetireFixed), close discard + counted locals + f_funcobj without
     * draining finalizers (Return.Empty's ^Deliver drains after frame.Deliver),
     * then pop datastack_top. */
    if (op->op == _PyTRACE_OP_own_RetireFixed && n == 4 &&
        !be_block(be)->is_cold && args[1] == be->frame &&
        wc->m->exec != NULL &&
        wc->m->exec->const_first <= 8 &&
#ifndef NDEBUG
        wc->m->exec->nconst <= 8 &&
#endif
        wc->m->exec->const_first + wc->m->exec->nconst + 1 == _PyCode_IRFixed(wc->m->code)) {
        const _PyTraceIR *ir = be_block(be)->ir;
        if (ir->ins[args[2]].op == _PyTRACE_OP_trace_Const &&
            ir->ins[args[3]].op == _PyTRACE_OP_trace_Const) {
            int64_t c_nlocals = ir->ins[args[2]].imm;
            int64_t c_nconst = ir->ins[args[3]].imm;
            if (c_nlocals == (int64_t)wc->m->exec->const_first &&
                c_nconst == (int64_t)wc->m->exec->nconst &&
                next_op != NULL && next_op->code == _PyTRACE_TPL_GOTO) {
                /* Return.Empty: RetireFixed is immediately followed by
                 * GOTO ^Deliver(%caller, %r) where ^Deliver is standalone. */
                const _PyTraceTplEdge *ge = TPL_EDGE(wc->tpl, next_op->aux);
                int deliver_bi = ge->block;
                if (deliver_bi >= 0 && deliver_bi < wc->tpl->nblocks &&
                    wc->tb_block[deliver_bi] >= 0 && ge->nargs == 2) {
                    const _PyTraceTplBlock *db = TPL_BLOCK(wc->tpl, deliver_bi);
                    if (db->nparams == 2) {
                        int16_t p0 = wc->val_slot[TPL_PARAM(wc->tpl, db, 0)];
                        int16_t p1 = wc->val_slot[TPL_PARAM(wc->tpl, db, 1)];
                        if (p0 >= 0 && p1 >= 0) {
                            wc_flush_recipes(wc, be);
                            int32_t deliver_bid = wc->tb_block[deliver_bi];
                            int32_t cold_bid = _PyMethodJit_NewBlock(wc->m, -1, 1);
                            if (cold_bid < 0) {
                                return -1;
                            }
                            _PyTraceRef tstate_ref = args[0];
                            _PyTraceRef dying_ref = args[1];

                            /* Pre-store ^Deliver's args (caller, retval) into its
                             * param tpl_slots before the cold-retire guards so both
                             * cold and hot paths share them without a cont block. */
                            _PyTraceRef d_arg0 = wc_arg_ref(
                                wc, be, TPL_EDGE_ARG(wc->tpl, ge, 0),
                                wc->val_rep[TPL_PARAM(wc->tpl, db, 0)]);
                            _PyTraceRef d_arg1 = wc_arg_ref(
                                wc, be, TPL_EDGE_ARG(wc->tpl, ge, 1),
                                wc->val_rep[TPL_PARAM(wc->tpl, db, 1)]);
                            _PyMethodJit_BeStoreTpl(be, (uint16_t)p0, d_arg0);
                            _PyMethodJit_BeStoreTpl(be, (uint16_t)p1, d_arg1);

                            /* Cold fallback: call _PyRop_RetireFixed -> ^Deliver */
                            BlockEmit cbe;
                            _PyMethodJit_BeInit(&cbe, wc->m, cold_bid, wc->w, be->frame_retired, NULL);
                            _PyTraceRef c_ts = _PyMethodJit_BeThread(&cbe);
                            _PyTraceRef c_fr = _PyMethodJit_BeFrame(&cbe);
                            _PyTraceRef c_nl = _PyMethodJit_BeConst(&cbe, _PyTRACE_REP_I64, c_nlocals);
                            _PyTraceRef c_nc = _PyMethodJit_BeConst(&cbe, _PyTRACE_REP_I64, c_nconst);
                            _PyTraceRef c_args[4] = {c_ts, c_fr, c_nl, c_nc};
                            _PyTraceIns c_ins = {
                                .op = _PyTRACE_OP_own_RetireFixed, .rep = _PyTRACE_REP_NONE,
                                .nargs = 4, .own = _PyTRACE_OWN_NONE,
                                .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                            };
                            (void)_PyMethodJit_BeEmit(&cbe, &c_ins, c_args);
                            be_block(&cbe)->term = MJ_TERM_JUMP;
                            be_block(&cbe)->succ[0] = deliver_bid;

                            /* Guard 1: dying != &tstate->datastack_chunk->data[0] */
                            _PyTraceRef chunk = _PyMethodJit_BeLoadAtOff(
                                be, tstate_ref, (int64_t)offsetof(PyThreadState, datastack_chunk),
                                _PyTRACE_REP_PTR);
                            _PyTraceRef data0 = _PyMethodJit_BeEmitBinop(
                                be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
                                chunk, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64,
                                                (int64_t)offsetof(_PyStackChunk, data)));
                            _PyTraceRef not_head = _PyMethodJit_BeEmitBinop(
                                be, _PyTRACE_OP_arith_Ne, _PyTRACE_REP_BOOL, dying_ref, data0);
                            if (_PyMethodJit_BeEmitGuard(be, not_head, cold_bid) < 0) {
                                return -1;
                            }

                            /* Guard 2: !_Py_IsImmortal(dying->f_funcobj) */
                            static_assert(_Py_IMMORTAL_MINIMUM_REFCNT == (1ULL << 31),
                                          "immortal refcnt check assumes bit 31 in ob_refcnt");
                            _PyTraceRef funcobj = _PyMethodJit_BeLoadAtOff(
                                be, dying_ref, (int64_t)offsetof(_PyInterpreterFrame, f_funcobj),
                                _PyTRACE_REP_WORD);
                            _PyTraceRef rc32 = be_load_u32_at(
                                be, funcobj, (int64_t)offsetof(PyObject, ob_refcnt));
                            _PyTraceRef imm_bit = _PyMethodJit_BeEmitBinop(
                                be, _PyTRACE_OP_arith_And, _PyTRACE_REP_I64,
                                rc32, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64,
                                               (int64_t)_Py_IMMORTAL_MINIMUM_REFCNT));
                            _PyTraceRef is_mortal = _PyMethodJit_BeEmitBinop(
                                be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                                imm_bit, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 0));
                            if (_PyMethodJit_BeEmitGuard(be, is_mortal, cold_bid) < 0) {
                                return -1;
                            }

                            /* Snapshot uncounted slots before any _PyMethodJit_BeClose invalidation */
                            uint8_t skip_slot[8] = {0};
                            for (int s = 0; s < (int)c_nlocals; s++) {
                                if (be->ebb != NULL && s < (int)be->ebb->nslots_used &&
                                    be->ebb->slot_val[s] != _PyTRACE_NO_REF &&
                                    (_PyMethodJit_EbbFlags(be->ebb, be->ebb->slot_val[s]) & MJ_FACT_UNCOUNTED)) {
                                    skip_slot[s] = 1;
                                }
                            }
                            int discard = (int)(c_nlocals + c_nconst);
                            int skip_discard = 0;
                            if (be->ebb != NULL && discard < (int)be->ebb->nslots_used &&
                                be->ebb->slot_val[discard] != _PyTRACE_NO_REF &&
                                (_PyMethodJit_EbbFlags(be->ebb, be->ebb->slot_val[discard]) & MJ_FACT_UNCOUNTED)) {
                                skip_discard = 1;
                            }
                            be->frame_retired = 1;

                            if (!skip_discard) {
                                _PyTraceRef dv = _PyMethodJit_BeLoadHome(be, discard);
                                if (be->ebb == NULL || !(_PyMethodJit_EbbFlags(be->ebb, dv) & MJ_FACT_UNCOUNTED)) {
                                    _PyMethodJit_BeStoreHome(be, discard, _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0));
                                    be_close_ex(be, dv, 1);
                                }
                            }
#ifndef NDEBUG
                            if (c_nconst > 0) {
                                _PyTraceRef zword = _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0);
                                for (int ci = 0; ci < (int)c_nconst; ci++) {
                                    _PyMethodJit_BeStoreHome(be, (int)c_nlocals + ci, zword);
                                }
                                if (skip_discard) {
                                    _PyMethodJit_BeStoreHome(be, discard, zword);
                                }
                            }
#endif
                            for (int s = 0; s < (int)c_nlocals; s++) {
                                if (skip_slot[s]) {
                                    continue;
                                }
                                _PyTraceRef lv = _PyMethodJit_BeLoadHome(be, s);
                                if (be->ebb == NULL || !(_PyMethodJit_EbbFlags(be->ebb, lv) & MJ_FACT_UNCOUNTED)) {
                                    _PyMethodJit_BeStoreHome(be, s, _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0));
                                    be_close_ex(be, lv, 1);
                                }
                            }
                            be_close_ex(be, funcobj, 1);
                            _PyMethodJit_BeInitField(be, tstate_ref, _PyTRACE_FIELD_Thread_datastack_top,
                                          -1, dying_ref);

                            /* Hot block continues straight to the GOTO ^Deliver op,
                             * which jumps directly to deliver_bid (params already stored). */
                            be_block(be)->term = MJ_TERM_JUMP;
                            be_block(be)->succ[0] = deliver_bid;
                            wc->had_effect = 1;
                            return 1;  /* signal caller to skip the immediately-following GOTO */
                        }
                    }
                }
            }
        }
    }

    /* Fold constant int51 / small-int arithmetic directly into a trace.Const */
    if (op->op == _PyTRACE_OP_val_FromInlineInt && n == 1 &&
        op->dst != _PyTRACE_TPL_NO_VALUE) {
        const _PyTraceIR *ir = be_block(be)->ir;
        if (ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
            _PyValue_IntFitsInline(ir->ins[args[0]].imm)) {
            int64_t bits = (int64_t)PyValue_FromInlineInt(ir->ins[args[0]].imm).bits;
            wc_def_val(wc, be, op->dst, _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, bits));
            return wc->m->failed ? -1 : 0;
        }
    }

    uint8_t rep;
    if (op->dst == _PyTRACE_TPL_NO_VALUE) {
        rep = _PyTRACE_REP_NONE;
    }
    else if (is_field_op(op->op)) {
        rep = op->rep;
    }
    else {
        rep = info->cases[0];
        if (rep == _PyTRACE_REP_ANY) {
            rep = n > 0 ? be_block(be)->ir->ins[args[0]].rep : _PyTRACE_REP_I64;
        }
    }

    if (op->dst != _PyTRACE_TPL_NO_VALUE && info->lowering != _PyTRACE_LOWER_CALL) {
        _PyTraceRef folded = _PyMethodJit_BeTryFoldOp(
            be, op->op, rep, is_field_op(op->op) ? op->aux : 0,
            is_field_op(op->op) ? imm : 0, args, n);
        if (folded != _PyTRACE_NO_REF) {
            wc_def_val(wc, be, op->dst, folded);
            return wc->m->failed ? -1 : 0;
        }
    }

    if (info->lowering == _PyTRACE_LOWER_CALL && needs_ip_before_call(op->op)) {
        be_publish_ip(be);
    }

    /* Route 1-case calls that require finalizer draining through MJ_TERM_CASES */
    if (info->lowering == _PyTRACE_LOWER_CALL && needs_drain_after(op->op)) {
        wc_flush_recipes(wc, be);
        int32_t cont_bid = _PyMethodJit_NewBlock(wc->m, -1, be_block(be)->is_cold);
        if (cont_bid < 0) {
            return -1;
        }
        MJBlock *b = be_block(be);
        b->term = MJ_TERM_CASES;
        b->call_op = op->op;
        b->call_nargs = (uint8_t)n;
        b->ncases = 1;
        b->drain_after = 1;
        b->call_out_slot = out_slot;
        for (int i = 0; i < n; i++) {
            b->call_args[i] = args[i];
        }
        b->succ[0] = cont_bid;
        int16_t pslot = -1;
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            if (wc->val_slot[op->dst] < 0) {
                wc->val_slot[op->dst] = alloc_tpl_slot(wc);
            }
            pslot = wc->val_slot[op->dst];
        }
        b->payload_slot[0] = pslot;
        /* Switch to continuation block and clear block-local value cache */
        if (be->ebb != NULL) {
            be->ebb->had_effect = 1;
        }
        uint8_t ip_pub = be->ip_published;
        uint8_t retired = be->frame_retired;
        _PyMethodJit_BeInit(be, wc->m, cont_bid, wc->w, retired, NULL);
        be->ip_published = ip_pub;
        for (int v = 0; v < wc->tpl->nvalues; v++) {
            wc->cur_val[v] = _PyTRACE_NO_REF;
        }
        return 0;
    }

    uint16_t emit_op = op->op;
    if (emit_op == _PyTRACE_OP_obj_StoreField && op->dst == _PyTRACE_TPL_NO_VALUE) {
        emit_op = _PyTRACE_OP_obj_InitField;
    }
    _PyTraceIns ins = {
        .op = emit_op,
        .rep = rep,
        .nargs = (uint8_t)n,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = is_field_op(op->op) ? op->aux : 0,
        .imm = is_field_op(op->op) ? imm : 0,
    };
    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
    _PyMethodJit_BeRecordOpResult(be, emit_op, rep, ins.field, ins.imm, args, n, r);
    if (op->op == _PyTRACE_OP_own_RetireFrame || op->op == _PyTRACE_OP_own_RetireFixed) {
        be->frame_retired = 1;
    }
    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
        wc_def_val(wc, be, op->dst, r);
    }
    if (!info->pure) {
        wc->had_effect = 1;
    }
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_fb_load(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op)
{
    const _PyTraceTplArg *a = TPL_ARG(wc->tpl, op, 0);
    int guarded = (op->flags & _PyTRACE_TPL_FB_GUARDED) != 0;
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[op->aux];

    if (a->kind == _PyTRACE_TPLARG_VALUE && wc->val_recipe[a->index] >= 0) {
        const MJRecipe *rec = &wc->recipes[wc->val_recipe[a->index]];
        for (int i = 0; i < rec->n; i++) {
            if (rec->field[i] != op->aux) {
                continue;
            }
            _PyTraceRef r = (rec->cur_bid == be->bid)
                ? rec->cur_ref[i]
                : _PyMethodJit_BeLoadTpl(be, (uint16_t)rec->tpl_slot[i], rec->rep[i]);
            if (guarded && rec->rep[i] == _PyTRACE_REP_PTR) {
                r = be_load_word_at_ptr(be, r);
            }
            wc_def_val(wc, be, op->dst, r);
            return wc->m->failed ? -1 : 0;
        }
        wc->m->failed = 1;
        return -1;
    }

    _PyTraceRef base = wc_arg_ref(wc, be, a, _PyTRACE_REP_PTR);
    if (wc->m->failed) {
        return -1;
    }
    if (!guarded && f->shape == _PyTRACE_SHAPE_INLINE) {
        /* Inline field: address of base + f->offset */
        _PyTraceRef a0[1] = {base};
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = op->aux, .imm = -1,
        };
        wc_def_val(wc, be, op->dst, _PyMethodJit_BeEmit(be, &ins, a0));
        return wc->m->failed ? -1 : 0;
    }
    uint8_t rep = guarded ? _PyTRACE_REP_WORD : op->rep;
    int64_t fimm = f->shape == _PyTRACE_SHAPE_SCALAR ? -1 : 0;
    _PyTraceRef a0[1] = {base};
    _PyTraceRef folded = _PyMethodJit_BeTryFoldOp(be, _PyTRACE_OP_obj_LoadField, rep,
                                        op->aux, fimm, a0, 1);
    if (folded != _PyTRACE_NO_REF) {
        wc_def_val(wc, be, op->dst, folded);
        return wc->m->failed ? -1 : 0;
    }
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_LoadField,
        .rep = rep,
        .nargs = 1,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = op->aux,
        .imm = fimm,
    };
    _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, a0);
    _PyMethodJit_BeRecordOpResult(be, _PyTRACE_OP_obj_LoadField, rep, op->aux, fimm, a0, 1, r);
    wc_def_val(wc, be, op->dst, r);
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_recipe(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op)
{
    if (wc->nrecipes >= MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
        wc->m->failed = 1;
        return -1;
    }
    int ridx = wc->nrecipes++;
    MJRecipe *rec = &wc->recipes[ridx];
    rec->n = 0;
    rec->cur_bid = be->bid;
    rec->flushed = 0;
    for (int i = 0; i + 1 < op->nargs; i += 2) {
        int field = (int)wc->consts[TPL_ARG(wc->tpl, op, i)->index];
        const _PyTraceTplArg *va = TPL_ARG(wc->tpl, op, i + 1);
        uint8_t rep = _PyTrace_Fields[field].rep;
        if (va->kind == _PyTRACE_TPLARG_VALUE &&
            _PyTRACE_TPLV_REP(TPL_VALUE(wc->tpl, va->index)) == _PyTRACE_REP_PTR) {
            rep = _PyTRACE_REP_PTR;
        }
        _PyTraceRef v = wc_arg_ref(wc, be, va, rep);
        rec->field[rec->n] = (uint16_t)field;
        rec->tpl_slot[rec->n] = -1;
        rec->cur_ref[rec->n] = v;
        rec->rep[rec->n] = rep;
        rec->n++;
    }
    wc->val_recipe[op->dst] = (int8_t)ridx;
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_take_range(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op)
{
    _PyTraceRef obj = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyTRACE_REP_PTR);
    if (op->flags == _PyTRACE_TPL_NO_OPERAND) {
        /* Call arguments into child Frame.slots[dst_off..] */
        _PyTraceRef dst_off = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 1), _PyTRACE_REP_I64);
        _PyTraceRef first = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 2), _PyTRACE_REP_I64);
        _PyTraceRef count = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 3), _PyTRACE_REP_I64);
        const _PyTraceIR *ir = be_block(be)->ir;
        _PyIRWord head_word = wc->m->words[wc->w];
        uint32_t real_wlen = (uint32_t)_PyIR_WordLength(head_word);
        int can_unroll = 0;
        int need_guard = 0;
        int64_t c_dst = 0, c_first = 0, c_count = 0;
        const _PyFbCall *cfb = NULL;
        if (!be_block(be)->is_cold &&
            dst_off < ir->nins && ir->ins[dst_off].op == _PyTRACE_OP_trace_Const) {
            c_dst = ir->ins[dst_off].imm;
            if (first < ir->nins && count < ir->nins &&
                ir->ins[first].op == _PyTRACE_OP_trace_Const &&
                ir->ins[count].op == _PyTRACE_OP_trace_Const) {
                c_first = ir->ins[first].imm;
                c_count = ir->ins[count].imm;
                can_unroll = 1;
            }
            else if (first < ir->nins && count < ir->nins &&
                     ir->ins[first].op == _PyTRACE_OP_obj_LoadField &&
                     ir->ins[first].field == _PyTRACE_FIELD_Callee_first &&
                     ir->ins[count].op == _PyTRACE_OP_obj_LoadField &&
                     ir->ins[count].field == _PyTRACE_FIELD_Callee_operands) {
                const _PyFbHeader *fh = word_fb_entry(wc);
                if (fh != NULL && fh->kind == FB_CALL) {
                    cfb = (const _PyFbCall *)fh;
                    int has_self = _PyIR_CallHasSelf(head_word);
                    int64_t total = (int64_t)IR_C(head_word);
                    int h = wc->m->winfo[wc->w].handler;
                    if (!has_self) {
                        c_first = 0;
                        c_count = total;
                        can_unroll = 1;
                        need_guard = 0;
                    }
                    else if (h == ROP_HANDLER_Call_BoundExact ||
                             h == ROP_HANDLER_Call_Init) {
                        c_first = 1;
                        c_count = total - 1;
                        can_unroll = (c_count >= 0);
                        need_guard = 0;
                    }
                    else {
                        c_first = (int64_t)cfb->callee.first;
                        c_count = (int64_t)cfb->callee.operands;
                        if ((c_first == 0 || c_first == 1) &&
                            c_first + c_count == total) {
                            can_unroll = 1;
                            need_guard = 1;
                        }
                    }
                }
            }
        }
        if (can_unroll && c_dst >= 0 && c_first >= 0 &&
            c_count >= 0 && c_count <= 8 &&
            wc->w + real_wlen <= wc->m->nwords &&
            (c_count == 0 ||
             1u + (uint32_t)((c_first + c_count - 1) / IR_OPERANDS_PER_WORD) < real_wlen)) {
            int32_t cont_bid = -1;
            if (need_guard) {
                wc_flush_recipes(wc, be);
                const _PyTraceTplArg *a0 = TPL_ARG(wc->tpl, op, 0);
                int16_t child_slot = -1;
                if (a0->kind == _PyTRACE_TPLARG_VALUE && wc->val_slot[a0->index] >= 0) {
                    child_slot = wc->val_slot[a0->index];
                }
                else {
                    child_slot = alloc_tpl_slot(wc);
                    _PyMethodJit_BeStoreTpl(be, (uint16_t)child_slot, obj);
                }
                cont_bid = _PyMethodJit_NewBlock(wc->m, -1, be_block(be)->is_cold);
                int32_t cold_bid = _PyMethodJit_NewBlock(wc->m, -1, 1);
                if (cont_bid < 0 || cold_bid < 0) {
                    return -1;
                }
                _PyTraceRef f_eq = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                    first, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, c_first));
                if (_PyMethodJit_BeEmitGuard(be, f_eq, cold_bid) < 0) {
                    return -1;
                }
                _PyTraceRef c_eq = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                    count, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, c_count));
                if (_PyMethodJit_BeEmitGuard(be, c_eq, cold_bid) < 0) {
                    return -1;
                }
                BlockEmit cbe;
                _PyMethodJit_BeInit(&cbe, wc->m, cold_bid, wc->w, be->frame_retired, NULL);
                _PyTraceRef c_child = _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)child_slot,
                                                  _PyTRACE_REP_PTR);
                _PyTraceRef fb_ref = _PyMethodJit_BeConst(&cbe, _PyTRACE_REP_PTR,
                                              (int64_t)(uintptr_t)cfb);
                _PyTraceRef ce_ref = _PyMethodJit_BeLoadFieldCached(
                    &cbe, fb_ref, _PyTRACE_FIELD_CallEntry_callee, _PyTRACE_REP_PTR, -1);
                _PyTraceRef c_first_ref = _PyMethodJit_BeLoadFieldCached(
                    &cbe, ce_ref, _PyTRACE_FIELD_Callee_first, _PyTRACE_REP_I64, -1);
                _PyTraceRef c_count_ref = _PyMethodJit_BeLoadFieldCached(
                    &cbe, ce_ref, _PyTRACE_FIELD_Callee_operands, _PyTRACE_REP_I64, -1);
                _PyTraceRef c_dst_ref = _PyMethodJit_BeConst(&cbe, _PyTRACE_REP_I64, c_dst);
                MJBlock *cb = be_block(&cbe);
                cb->term = MJ_TERM_TAKE_ARGS;
                cb->helper_word = wc->w;
                cb->helper_child = c_child;
                cb->helper_dst_off = c_dst_ref;
                cb->helper_first = c_first_ref;
                cb->helper_count = c_count_ref;
                cb->succ[0] = cont_bid;
            }
            const _PyIRWord *head = &wc->m->words[wc->w];
            for (int64_t i = 0; i < c_count; i++) {
                int idx = (int)(c_first + i);
                _PyIRWord ops = head[1 + idx / IR_OPERANDS_PER_WORD];
                int k = idx % IR_OPERANDS_PER_WORD;
                int local = (ops & (IR_F_LOCAL_A << k)) != 0;
                int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
                _PyTraceRef v = _PyMethodJit_BeLoadHome(be, slot);
                if (local) {
                    v = _PyMethodJit_BeDup(be, v);
                }
                else {
                    _PyMethodJit_BeStoreHome(be, slot, _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0));
                }
                _PyMethodJit_BeInitField(be, obj, _PyTRACE_FIELD_Frame_slots, c_dst + i, v);
            }
            if (need_guard) {
                be_block(be)->term = MJ_TERM_JUMP;
                be_block(be)->succ[0] = cont_bid;
                if (be->ebb != NULL) {
                    be->ebb->had_effect = 1;
                }
                uint8_t ip_pub = be->ip_published;
                uint8_t retired = be->frame_retired;
                _PyMethodJit_BeInit(be, wc->m, cont_bid, wc->w, retired, NULL);
                be->ip_published = ip_pub;
                for (int v = 0; v < wc->tpl->nvalues; v++) {
                    wc->cur_val[v] = _PyTRACE_NO_REF;
                }
            }
            return wc->m->failed ? -1 : 0;
        }
        wc_flush_recipes(wc, be);
        int32_t cont_bid = _PyMethodJit_NewBlock(wc->m, -1, be_block(be)->is_cold);
        if (cont_bid < 0) {
            return -1;
        }
        MJBlock *b = be_block(be);
        b->term = MJ_TERM_TAKE_ARGS;
        b->helper_word = wc->w;
        b->helper_child = obj;
        b->helper_dst_off = dst_off;
        b->helper_first = first;
        b->helper_count = count;
        b->succ[0] = cont_bid;
        if (be->ebb != NULL) {
            be->ebb->had_effect = 1;
        }
        uint8_t ip_pub = be->ip_published;
        uint8_t retired = be->frame_retired;
        _PyMethodJit_BeInit(be, wc->m, cont_bid, wc->w, retired, NULL);
        be->ip_published = ip_pub;
        for (int v = 0; v < wc->tpl->nvalues; v++) {
            wc->cur_val[v] = _PyTRACE_NO_REF;
        }
        return 0;
    }
    /* Span TakeRange: constant first and n */
    const _PyTraceTplArg *ad = TPL_ARG(wc->tpl, op, 1);
    const _PyTraceTplArg *af = TPL_ARG(wc->tpl, op, 2);
    const _PyTraceTplArg *an = TPL_ARG(wc->tpl, op, 3);
    int64_t d = ad->kind == _PyTRACE_TPLARG_CONST ? wc->consts[ad->index]
                                                  : (int64_t)wc->opd[ad->index];
    int64_t first = af->kind == _PyTRACE_TPLARG_CONST ? wc->consts[af->index]
                                                      : (int64_t)wc->opd[af->index];
    int64_t n = an->kind == _PyTRACE_TPLARG_CONST ? wc->consts[an->index]
                                                  : (int64_t)wc->opd[an->index];
    int nfixed = _PyCode_IRFixed(wc->m->code);
    for (int64_t i = 0; i < n; i++) {
        int slot = span_slot(wc, op->flags, (int)(first + i));
        _PyTraceRef v = _PyMethodJit_BeLoadHome(be, slot);
        if (slot < nfixed) {
            v = _PyMethodJit_BeDup(be, v);
        }
        else {
            _PyMethodJit_BeStoreHome(be, slot, _PyMethodJit_BeConst(be, _PyTRACE_REP_WORD, 0));
        }
        _PyTraceRef ia[2] = {obj, v};
        _PyTraceIns ii = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = op->aux, .imm = d + i,
        };
        (void)_PyMethodJit_BeEmit(be, &ii, ia);
    }
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_cases(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op,
                int cur_bi, int *out_inline_next)
{
    *out_inline_next = -1;
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];

    /* Inline branchless 4-entry probe for fb.PolyShape and fb.PolyMethod.
     * Handled BEFORE wc_op_args so an inlined hit uses a compile-time MJRecipe
     * and avoids allocating & zero-initializing a 32-byte stack AttrRecipe slot! */
    if ((op->op == _PyTRACE_OP_fb_PolyMethod ||
         mj_is_poly_shape_op(op->op)) && op->flags == 2 && op->nargs == 3 &&
        word_fb_entry(wc) != NULL) {
        static_assert(FB_POLY_SIZE == 4, "inlined poly probe requires FB_POLY_SIZE == 4");
        static_assert(sizeof(_PyValueGuarded) == 8, "inlined poly probe requires 8-byte _PyValueGuarded");
        const _PyTraceTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
        const _PyTraceTplEdge *e1 = TPL_EDGE(wc->tpl, op->aux + 1);
        if (e0->nargs == 0 && e1->nargs == 0) {
            int32_t miss_bid = wc_resolve_edge(wc, NULL, op->aux + 1, NULL, NULL);
            if (miss_bid < 0) {
                return -1;
            }
            int inline_ok = (e0->block != _PyTRACE_TPL_NO_BLOCK &&
                             !wc->tb_pure_miss[e0->block] &&
                             ((wc->tb_inline[e0->block] &&
                               wc->tb_inline_next[cur_bi] == (int16_t)e0->block) ||
                              wc->tb_taildup[e0->block]));
            int use_recipe = inline_ok && wc->nrecipes < MAX_RECIPES;
            int16_t p0 = -1;
            int32_t ok_bid = -1;
            if (!inline_ok) {
                wc_flush_recipes(wc, be);
                ok_bid = wc_resolve_edge(wc, NULL, op->aux + 0, &p0, NULL);
                if (ok_bid < 0) {
                    return -1;
                }
            }
            _PyTraceRef fb_ref = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 1), _PyTRACE_REP_PTR);
            _PyTraceRef o_ref = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 2), _PyTRACE_REP_PTR);
            _PyTraceRef out_slot = use_recipe ? _PyTRACE_NO_REF : be_new_slot(be, info->out_size);
            if (wc->m->failed) {
                return -1;
            }
            _PyTraceRef tp = _PyMethodJit_BeLoadFieldCached(
                be, o_ref, _PyTRACE_FIELD_Object_type, _PyTRACE_REP_PTR, -1);
            _PyTraceRef ver = _PyMethodJit_BeLoadFieldCached(
                be, tp, _PyTRACE_FIELD_Type_version, _PyTRACE_REP_I64, -1);
            _PyTraceRef zero = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 0);
            _PyTraceRef ver_nz = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_Ne, _PyTRACE_REP_BOOL, ver, zero);
            if (_PyMethodJit_BeEmitGuard(be, ver_nz, miss_bid) < 0) {
                return -1;
            }
            _PyTraceRef poly_off = be_load_u32_at(
                be, fb_ref, (int64_t)offsetof(_PyFbHeader, poly));
            _PyTraceRef poly_nz = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_Ne, _PyTRACE_REP_BOOL, poly_off, zero);
            if (_PyMethodJit_BeEmitGuard(be, poly_nz, miss_bid) < 0) {
                return -1;
            }
            _PyFbBlock *fb_block = _PyIR_FbBlock(wc->m->words);
            _PyTraceRef poly_arr_slot = _PyMethodJit_BeConst(
                be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&fb_block->poly);
            _PyTraceRef poly_arr = be_load_at_ptr(be, poly_arr_slot, _PyTRACE_REP_PTR);
            _PyTraceRef poly_delta = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64,
                poly_off, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)sizeof(_PyFbPoly)));
            _PyTraceRef poly_ptr = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR,
                poly_arr, poly_delta);

            /* Probe all 4 type_version entries branchlessly with first-match priority */
            _PyTraceRef m[4];
            for (int i = 0; i < 4; i++) {
                _PyTraceRef tv = be_load_u32_at(
                    be, poly_ptr,
                    (int64_t)(offsetof(_PyFbPoly, type_version) + i * sizeof(uint32_t)));
                m[i] = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL, tv, ver);
            }
            _PyTraceRef m01 = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, m[0], m[1]);
            _PyTraceRef m23 = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, m[2], m[3]);
            _PyTraceRef any = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, m01, m23);
            _PyTraceRef any_hit = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_Ne, _PyTRACE_REP_BOOL, any, zero);
            if (_PyMethodJit_BeEmitGuard(be, any_hit, miss_bid) < 0) {
                return -1;
            }
            _PyTraceRef one = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 1);
            _PyTraceRef p1 = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_And, _PyTRACE_REP_I64,
                m[1], _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64, one, m[0]));
            _PyTraceRef p2 = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_And, _PyTRACE_REP_I64,
                m[2], _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64, one, m01));
            _PyTraceRef m012 = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, m01, m[2]);
            _PyTraceRef p3 = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_And, _PyTRACE_REP_I64,
                m[3], _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Sub, _PyTRACE_REP_I64, one, m012));
            _PyTraceRef bit0 = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, p1, p3);
            _PyTraceRef bit1_raw = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, p2, p3);
            _PyTraceRef bit1 = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Shl, _PyTRACE_REP_I64, bit1_raw, one);
            _PyTraceRef idx = _PyMethodJit_BeEmitBinop(be, _PyTRACE_OP_arith_Or, _PyTRACE_REP_I64, bit0, bit1);

            _PyTraceRef off16 = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_arith_Shl, _PyTRACE_REP_I64,
                idx, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 4));
            _PyTraceRef payload_base = _PyMethodJit_BeEmitBinop(
                be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, poly_ptr, off16);

            int ridx = -1;
            if (use_recipe) {
                ridx = wc->nrecipes++;
                MJRecipe *rec = &wc->recipes[ridx];
                rec->n = 0;
                rec->cur_bid = be->bid;
                rec->flushed = 0;
            }
#ifdef Py_SHAPES
            if (op->op == _PyTRACE_OP_fb_PolyShape) {
                _PyTraceRef rk = be_load_u32_at(
                    be, payload_base,
                    (int64_t)(offsetof(_PyFbPoly, payload) + offsetof(_PyFbPayload, read_kind)));
                _PyTraceRef rk_want = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, _Py_FB_READ_SHAPE);
                _PyTraceRef rk_ok = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL, rk, rk_want);
                if (_PyMethodJit_BeEmitGuard(be, rk_ok, miss_bid) < 0) {
                    return -1;
                }
                _PyTraceRef off4 = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_arith_Shl, _PyTRACE_REP_I64,
                    idx, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 2));
                _PyTraceRef row4_base = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, poly_ptr, off4);
                _PyTraceRef want_shape = be_load_u32_at(
                    be, row4_base, (int64_t)offsetof(_PyFbPoly, aux));
                _PyTraceRef bsize = _PyMethodJit_BeLoadFieldCached(
                    be, tp, _PyTRACE_FIELD_Type_basicsize, _PyTRACE_REP_SIZE, -1);
                _PyTraceRef iv = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, o_ref, bsize);
                _PyTraceRef obj_shape = _PyMethodJit_BeLoadFieldCached(
                    be, iv, _PyTRACE_FIELD_InlineValues_shape, _PyTRACE_REP_I64, -1);
                _PyTraceRef sh_ok = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL, obj_shape, want_shape);
                if (_PyMethodJit_BeEmitGuard(be, sh_ok, miss_bid) < 0) {
                    return -1;
                }
                _PyTraceRef slot_off = be_load_u32_at(
                    be, row4_base, (int64_t)offsetof(_PyFbPoly, index));
                if (use_recipe) {
                    MJRecipe *rec = &wc->recipes[ridx];
                    uint16_t fids[5] = {
                        _PyTRACE_FIELD_AttrRecipe_type_version,
                        _PyTRACE_FIELD_AttrRecipe_aux,
                        _PyTRACE_FIELD_AttrRecipe_offset,
                        _PyTRACE_FIELD_AttrRecipe_read_kind,
                        _PyTRACE_FIELD_AttrRecipe_values_layout,
                    };
                    _PyTraceRef fvals[5] = {
                        ver, want_shape, slot_off, rk_want,
                        _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1),
                    };
                    for (int fi = 0; fi < 5; fi++) {
                        rec->field[fi] = fids[fi];
                        rec->tpl_slot[fi] = -1;
                        rec->cur_ref[fi] = fvals[fi];
                        rec->rep[fi] = _PyTrace_Fields[fids[fi]].rep;
                    }
                    rec->n = 5;
                }
                else {
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_type_version, -1, ver);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_aux, -1, want_shape);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_offset, -1, slot_off);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_read_kind, -1, rk_want);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_values_layout,
                                  -1, _PyMethodJit_BeConst(be, _PyTRACE_REP_BOOL, 1));
                }
            }
            else
#endif
            {
                /* fb.PolyMethod */
                _PyTraceRef off2 = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_arith_Shl, _PyTRACE_REP_I64, idx, one);
                _PyTraceRef row2_base = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_obj_AddressAt, _PyTRACE_REP_PTR, poly_ptr, off2);
                _PyTraceRef h = be_load_u16_at(
                    be, row2_base, (int64_t)offsetof(_PyFbPoly, handler));
                _PyTraceRef vlayout = _PyMethodJit_BeEmitBinop(
                    be, _PyTRACE_OP_arith_Eq, _PyTRACE_REP_BOOL,
                    h, _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, ROP_HANDLER_GetMethod_MethodValues));
                _PyTraceRef cval = _PyMethodJit_BeLoadAtOff(
                    be, payload_base,
                    (int64_t)(offsetof(_PyFbPoly, payload) + offsetof(_PyFbPayload, class_value)),
                    _PyTRACE_REP_WORD);
                if (use_recipe) {
                    MJRecipe *rec = &wc->recipes[ridx];
                    uint16_t fids[6] = {
                        _PyTRACE_FIELD_AttrRecipe_type_version,
                        _PyTRACE_FIELD_AttrRecipe_aux,
                        _PyTRACE_FIELD_AttrRecipe_offset,
                        _PyTRACE_FIELD_AttrRecipe_read_kind,
                        _PyTRACE_FIELD_AttrRecipe_values_layout,
                        _PyTRACE_FIELD_AttrRecipe_class_value,
                    };
                    _PyTraceRef fvals[6] = {ver, zero, zero, zero, vlayout, cval};
                    for (int fi = 0; fi < 6; fi++) {
                        rec->field[fi] = fids[fi];
                        rec->tpl_slot[fi] = -1;
                        rec->cur_ref[fi] = fvals[fi];
                        rec->rep[fi] = _PyTrace_Fields[fids[fi]].rep;
                    }
                    rec->n = 6;
                }
                else {
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_type_version, -1, ver);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_aux, -1, zero);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_offset, -1, zero);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_read_kind, -1, zero);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_values_layout, -1, vlayout);
                    _PyMethodJit_BeInitField(be, out_slot, _PyTRACE_FIELD_AttrRecipe_class_value, -1, cval);
                }
            }
            if (inline_ok) {
                if (use_recipe) {
                    const _PyTraceTplBlock *tb = TPL_BLOCK(wc->tpl, e0->block);
                    if (tb->nparams >= 1) {
                        uint16_t pv0 = TPL_PARAM(wc->tpl, tb, 0);
                        wc->val_recipe[pv0] = (int8_t)ridx;
                        wc->cur_val[pv0] = _PyTRACE_NO_REF;
                    }
                }
                else {
                    wc_bind_inline_edge(wc, be, op->aux + 0, out_slot);
                }
                *out_inline_next = e0->block;
                return wc->m->failed ? -1 : 0;
            }
            if (p0 >= 0) {
                _PyMethodJit_BeStoreTpl(be, (uint16_t)p0, out_slot);
            }
            be_block(be)->term = MJ_TERM_JUMP;
            be_block(be)->succ[0] = ok_bid;
            return wc->m->failed ? -1 : 0;
        }
    }

    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
    int64_t imm;
    _PyTraceRef out_slot;
    int n = wc_op_args(wc, be, op, args, &imm, &out_slot);
    if (n < 0) {
        return -1;
    }

    if (info->lowering == _PyTRACE_LOWER_MACHINE) {
        /* Checked ALU / FloatWord machine op: case 0 continues, non-0 jumps
         * via guard exit to case 1 (or INTERPRET for 3-case FloorDiv/Lshift). */
        const _PyTraceTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
        int inline_ok = (e0->block != _PyTRACE_TPL_NO_BLOCK &&
                         !wc->tb_pure_miss[e0->block] &&
                         ((wc->tb_inline[e0->block] &&
                           wc->tb_inline_next[cur_bi] == (int16_t)e0->block) ||
                          wc->tb_taildup[e0->block]));
        int16_t p0 = -1, s0 = -1;
        int32_t ok_bid = -1;
        if (!inline_ok) {
            wc_flush_recipes(wc, be);
            ok_bid = wc_resolve_edge(wc, NULL, op->aux + 0, &p0, &s0);
            if (ok_bid < 0) {
                return -1;
            }
        }
        int32_t fail_bid;
        if (info->ncases == 2 && info->cases[1] == _PyTRACE_REP_NONE) {
            const _PyTraceTplEdge *e1 = TPL_EDGE(wc->tpl, op->aux + 1);
            if (e1->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e1->block]) {
                wc_flush_recipes(wc, be);
            }
            fail_bid = wc_resolve_edge(wc, NULL, op->aux + 1, NULL, NULL);
        }
        else {
            /* Machine ops with payload on case 1 (AddChecked/SubChecked/
             * NegChecked) or 3 cases (FloorDivChecked/LshiftChecked) execute
             * before any frame effect; fall back to the evaluator for the
             * cold overflow/zero-division path so the exact C handler runs. */
            fail_bid = wc->raw_miss_bid >= 0
                ? wc->raw_miss_bid
                : _PyMethodJit_GetInterpretBlock(wc->m, wc->w);
        }
        if (fail_bid < 0) {
            return -1;
        }
        int g = _PyMethodJit_AddGuard(wc->m, be_block(be), fail_bid);
        if (g < 0) {
            return -1;
        }
        _PyTraceIns ins = {
            .op = op->op,
            .rep = info->cases[0],
            .nargs = (uint8_t)n,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = (uint16_t)g,
            .imm = 0,
        };
        _PyTraceRef r = _PyMethodJit_BeEmit(be, &ins, args);
        if (op->op == _PyTRACE_OP_val_FloatWord && be->ebb != NULL &&
            r < MJ_EBB_MAX_REFS && n == 1) {
            _PyMethodJit_EbbInitRef(be->ebb, r);
            be->ebb->flags[r] |= MJ_FACT_FLOAT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED;
            be->ebb->f64_of[r] = args[0];
        }
        if (inline_ok) {
            wc_bind_inline_edge(wc, be, op->aux + 0, r);
            *out_inline_next = e0->block;
            return wc->m->failed ? -1 : 0;
        }
        if (p0 >= 0) {
            _PyMethodJit_BeStoreTpl(be, (uint16_t)p0, r);
        }
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return wc->m->failed ? -1 : 0;
    }

    /* Inline fast path for frame.Unobserved(tstate, dying):
     * !dying->cold && tstate->last_profiled_frame != dying. */
    if (op->op == _PyTRACE_OP_frame_Unobserved && op->flags == 2 && n == 2) {
        const _PyTraceTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
        const _PyTraceTplEdge *e1 = TPL_EDGE(wc->tpl, op->aux + 1);
        if (e0->nargs == 0 && e1->nargs == 0) {
            _PyInterpreterFrame probe = {0};
            probe.cold = 1;
            const int cold_off = (int)offsetof(_PyInterpreterFrame, owner) + 1;
            uint8_t cold_mask = ((const uint8_t *)&probe)[cold_off];
            if (cold_mask != 0) {
                int32_t cold_bid = wc_resolve_edge(wc, NULL, op->aux + 1, NULL, NULL);
                if (cold_bid < 0) {
                    return -1;
                }
                int inline_ok = (e0->block != _PyTRACE_TPL_NO_BLOCK &&
                                 !wc->tb_pure_miss[e0->block] &&
                                 ((wc->tb_inline[e0->block] &&
                                   wc->tb_inline_next[cur_bi] == (int16_t)e0->block) ||
                                  wc->tb_taildup[e0->block]));
                int32_t ok_bid = -1;
                if (!inline_ok) {
                    ok_bid = wc_resolve_edge(wc, NULL, op->aux + 0, NULL, NULL);
                    if (ok_bid < 0) {
                        return -1;
                    }
                }
                _PyTraceRef tstate_ref = args[0];
                _PyTraceRef dying_ref = args[1];
                /* Guard 1: (dying->cold_byte & cold_mask) == 0 */
                int64_t cold_delta = (int64_t)cold_off -
                    (int64_t)_PyTrace_Fields[_PyTRACE_FIELD_Frame_disturbed].offset;
                _PyTraceRef delta_ref = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, cold_delta);
                _PyTraceRef a_addr[2] = {dying_ref, delta_ref};
                _PyTraceIns i_addr = {
                    .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
                    .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                };
                _PyTraceRef cold_base = _PyMethodJit_BeEmit(be, &i_addr, a_addr);
                _PyTraceRef a_ld[1] = {cold_base};
                _PyTraceIns i_ld = {
                    .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
                    .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                    .field = _PyTRACE_FIELD_Frame_disturbed, .imm = -1,
                };
                _PyTraceRef byte_val = _PyMethodJit_BeEmit(be, &i_ld, a_ld);
                _PyTraceRef mask_ref = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, (int64_t)cold_mask);
                _PyTraceRef a_and[2] = {byte_val, mask_ref};
                _PyTraceIns i_and = {
                    .op = _PyTRACE_OP_arith_And, .rep = _PyTRACE_REP_I64, .nargs = 2,
                    .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                };
                _PyTraceRef masked = _PyMethodJit_BeEmit(be, &i_and, a_and);
                _PyTraceRef zero_ref = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64, 0);
                _PyTraceRef a_eq[2] = {masked, zero_ref};
                _PyTraceIns i_eq = {
                    .op = _PyTRACE_OP_arith_Eq, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
                    .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                };
                _PyTraceRef not_cold = _PyMethodJit_BeEmit(be, &i_eq, a_eq);
                int g0 = _PyMethodJit_AddGuard(wc->m, be_block(be), cold_bid);
                if (g0 < 0) {
                    return -1;
                }
                _PyTraceRef ga0[1] = {not_cold};
                _PyTraceIns gi0 = {
                    .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
                    .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g0,
                };
                (void)_PyMethodJit_BeEmit(be, &gi0, ga0);
                /* Guard 2: tstate->last_profiled_frame != dying */
                _PyTraceRef lpf_off = _PyMethodJit_BeConst(be, _PyTRACE_REP_I64,
                    (int64_t)offsetof(PyThreadState, last_profiled_frame));
                _PyTraceRef a_lpfp[2] = {tstate_ref, lpf_off};
                _PyTraceRef lpf_ptr = _PyMethodJit_BeEmit(be, &i_addr, a_lpfp);
                _PyTraceRef lpf = be_load_at_ptr(be, lpf_ptr, _PyTRACE_REP_PTR);
                _PyTraceRef a_ne[2] = {lpf, dying_ref};
                _PyTraceIns i_ne = {
                    .op = _PyTRACE_OP_arith_Ne, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
                    .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                };
                _PyTraceRef not_prof = _PyMethodJit_BeEmit(be, &i_ne, a_ne);
                int g1 = _PyMethodJit_AddGuard(wc->m, be_block(be), cold_bid);
                if (g1 < 0) {
                    return -1;
                }
                _PyTraceRef ga1[1] = {not_prof};
                _PyTraceIns gi1 = {
                    .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
                    .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g1,
                };
                (void)_PyMethodJit_BeEmit(be, &gi1, ga1);
                if (inline_ok) {
                    wc_bind_inline_edge(wc, be, op->aux + 0, _PyTRACE_NO_REF);
                    *out_inline_next = e0->block;
                    return wc->m->failed ? -1 : 0;
                }
                be_block(be)->term = MJ_TERM_JUMP;
                be_block(be)->succ[0] = ok_bid;
                return wc->m->failed ? -1 : 0;
            }
        }
    }

    /* Multi-way LOWER_CALL terminator (1..3 cases) */
    wc_flush_recipes(wc, be);
    if (needs_ip_before_call(op->op)) {
        be_publish_ip(be);
    }
    int32_t succ[MJ_MAX_CASES];
    int16_t pslot[MJ_MAX_CASES];
    int16_t sslot[MJ_MAX_CASES];
    for (int i = 0; i < MJ_MAX_CASES; i++) {
        succ[i] = -1;
        pslot[i] = -1;
        sslot[i] = -1;
    }
    int ncases = op->flags;
    for (int ci = 0; ci < ncases; ci++) {
        succ[ci] = wc_resolve_edge(wc, NULL, op->aux + ci, &pslot[ci], &sslot[ci]);
        if (succ[ci] < 0) {
            return -1;
        }
    }
    if (op->op == _PyTRACE_OP_fb_Tick && wc->pending_record_call) {
        wc->pending_record_call = 0;
        int32_t rec_bid = _PyMethodJit_NewBlock(wc->m, -1, be_block(be)->is_cold);
        if (rec_bid < 0) {
            return -1;
        }
        BlockEmit rec_be;
        _PyMethodJit_BeInit(&rec_be, wc->m, rec_bid, wc->w, be->frame_retired, NULL);
        _PyTraceRef r_fn = _PyMethodJit_BeLoadTpl(&rec_be, (uint16_t)wc->record_fn_slot, _PyTRACE_REP_WORD);
        _PyTraceRef r_fb = _PyMethodJit_BeLoadTpl(&rec_be, (uint16_t)wc->record_fb_slot, _PyTRACE_REP_PTR);
        _PyTraceRef r_args[2] = {r_fn, r_fb};
        _PyTraceIns r_ins = {
            .op = _PyTRACE_OP_fb_RecordCallTarget,
            .rep = _PyTRACE_REP_NONE,
            .nargs = 2,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
        };
        (void)_PyMethodJit_BeEmit(&rec_be, &r_ins, r_args);
        MJBlock *rb = be_block(&rec_be);
        rb->term = MJ_TERM_JUMP;
        rb->succ[0] = succ[0];
        succ[0] = rec_bid;
    }
    MJBlock *b = be_block(be);
    b->term = MJ_TERM_CASES;
    b->call_op = op->op;
    b->call_nargs = (uint8_t)n;
    b->ncases = (uint8_t)ncases;
    b->drain_after = (uint8_t)needs_drain_after(op->op);
    b->call_out_slot = out_slot;
    for (int i = 0; i < n; i++) {
        b->call_args[i] = args[i];
    }
    for (int ci = 0; ci < ncases; ci++) {
        b->succ[ci] = succ[ci];
        b->payload_slot[ci] = pslot[ci];
        b->second_slot[ci] = sslot[ci];
    }
    return wc->m->failed ? -1 : 0;
}

int
_PyMethodJit_ExpandTemplateWord(MJMethod *m, uint32_t w, int handler, int32_t entry_bid,
                        uint8_t force_cold, int32_t raw_miss_bid,
                        BlockEmit *ebb_be)
{
    WordCtx wc;
    wc.m = m;
    wc.w = w;
    wc.tpl = template_of(handler);
    wc.wlen = (raw_miss_bid < 0 && wc.tpl->size)
        ? wc.tpl->size : (uint32_t)_PyIR_WordLength(m->words[w]);
    wc.is_return_arm = (_PyIR_HandlerFamily[handler] == IR_FAMILY_Return);
    wc.had_effect = 0;
    wc.force_cold = force_cold;
    wc.entry_bid = entry_bid;
    wc.raw_miss_bid = raw_miss_bid;
    wc.nrecipes = 0;
    wc.nitems_old = 0;
    wc.next_slot = 0;
    wc.defer_record_call = 0;
    wc.pending_record_call = 0;
    wc.record_fn_slot = -1;
    wc.record_fb_slot = -1;
    tpl_init_consts(wc.consts);
    wc_decode_operands(&wc);

    if (wc_analyze_template(&wc) < 0) {
        return -1;
    }

    const _PyTraceTpl *t = wc.tpl;
    MJEbbState local_ebb;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc.tb_reach[bi] || wc.tb_pure_miss[bi] ||
            wc.tb_inline[bi] || wc.tb_no_standalone[bi]) {
            continue;
        }
        BlockEmit be;
        if (bi == 0 && ebb_be != NULL) {
            be = *ebb_be;
            be.py_word = w;
            be.ip_published = 0;
            be.frame_retired = wc.tb_retired[0];
            if (be.ebb != NULL) {
                ebb_clear_tpl(be.ebb);
            }
        }
        else {
            _PyMethodJit_BeInit(&be, m, wc.tb_block[bi], w, wc.tb_retired[bi], &local_ebb);
        }
        for (int v = 0; v < t->nvalues; v++) {
            wc.cur_val[v] = _PyTRACE_NO_REF;
        }

        int cur_bi = bi;
        int inline_steps = 0;
        while (cur_bi >= 0 && !m->failed) {
            const _PyTraceTplBlock *tb = TPL_BLOCK(t, cur_bi);
            int next_inline_bi = -1;
            for (int i = 0; i < tb->nops && !m->failed; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, tb->ops + i);
            switch (op->code) {
                case _PyTRACE_TPL_OP: {
                    const _PyTraceTplOp *next_op = (i + 1 < tb->nops)
                        ? TPL_OP(t, tb->ops + i + 1) : NULL;
                    int op_rc = wc_expand_op(&wc, &be, op, next_op);
                    if (op_rc < 0) {
                        return -1;
                    }
                    if (op_rc > 0) {
                        i++;  /* consumed immediately-following GOTO */
                    }
                    break;
                }
                case _PyTRACE_TPL_CONST:
                    wc_def_val(&wc, &be, op->dst,
                               wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), op->rep));
                    break;
                case _PyTRACE_TPL_VIEW: {
                    _PyTraceRef r = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_WORD);
                    if (r != _PyTRACE_NO_REF && op->rep == _PyTRACE_REP_PTR &&
                        be_block(&be)->ir->ins[r].rep == _PyTRACE_REP_WORD) {
                        _PyTraceRef a0[1] = {r};
                        _PyTraceRef folded = _PyMethodJit_BeTryFoldOp(
                            &be, _PyTRACE_OP_val_AsObject, _PyTRACE_REP_PTR, 0, 0, a0, 1);
                        if (folded != _PyTRACE_NO_REF) {
                            r = folded;
                        }
                        else {
                            _PyTraceIns ins = {
                                .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR,
                                .nargs = 1, .own = _PyTRACE_OWN_NONE,
                                .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                            };
                            r = _PyMethodJit_BeEmit(&be, &ins, a0);
                            _PyMethodJit_BeRecordOpResult(&be, _PyTRACE_OP_val_AsObject,
                                                _PyTRACE_REP_PTR, 0, 0, a0, 1, r);
                        }
                    }
                    wc_def_val(&wc, &be, op->dst, r);
                    break;
                }
                case _PyTRACE_TPL_USE:
                    wc_def_val(&wc, &be, op->dst, _PyMethodJit_BeLoadHome(&be, (int)wc.opd[op->aux]));
                    break;
                case _PyTRACE_TPL_TAKE: {
                    int slot = (int)wc.opd[op->aux];
                    _PyTraceRef v = _PyMethodJit_BeLoadHome(&be, slot);
                    if (wc.opd_local[op->aux]) {
                        v = _PyMethodJit_BeDup(&be, v);
                    }
                    else {
                        _PyMethodJit_BeStoreHome(&be, slot, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                    }
                    wc_def_val(&wc, &be, op->dst, v);
                    break;
                }
                case _PyTRACE_TPL_EVICT: {
                    int slot = (int)wc.opd[op->aux];
                    _PyTraceRef v = _PyMethodJit_BeLoadHome(&be, slot);
                    _PyMethodJit_BeStoreHome(&be, slot, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                    wc_def_val(&wc, &be, op->dst, v);
                    break;
                }
                case _PyTRACE_TPL_FB_LOAD:
                    if (wc_expand_fb_load(&wc, &be, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_RECIPE:
                    if (wc_expand_recipe(&wc, &be, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_HOME_WRITE: {
                    _PyTraceRef v = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_WORD);
                    _PyMethodJit_BeStoreHome(&be, (int)wc.opd[op->aux], v);
                    break;
                }
                case _PyTRACE_TPL_HOME_TAKE: {
                    if (!wc.opd_local[op->aux]) {
                        int slot = (int)wc.opd[op->aux];
                        _PyTraceRef v = _PyMethodJit_BeLoadHome(&be, slot);
                        _PyMethodJit_BeStoreHome(&be, slot, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                        wc_def_val(&wc, &be, op->dst, v);
                    }
                    else {
                        /* Local not taken: store 0 into tpl_slot if cross-block */
                        wc.cur_val[op->dst] = _PyTRACE_NO_REF;
                        if (wc.val_slot[op->dst] >= 0) {
                            _PyMethodJit_BeStoreTpl(&be, (uint16_t)wc.val_slot[op->dst],
                                         _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_HOME_CLEAR:
                    if (!wc.opd_local[op->aux]) {
                        _PyMethodJit_BeStoreHome(&be, (int)wc.opd[op->aux],
                                      _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                    }
                    break;
                case _PyTRACE_TPL_HOME_OLD:
                    wc_def_val(&wc, &be, op->dst, _PyMethodJit_BeLoadHome(&be, (int)wc.opd[op->aux]));
                    break;
                case _PyTRACE_TPL_POINT:
                    break;
                case _PyTRACE_TPL_CLOSE: {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                    _PyTraceRef v = wc_arg_ref(&wc, &be, a, _PyTRACE_REP_WORD);
                    if (v != _PyTRACE_NO_REF) {
                        _PyMethodJit_BeClose(&be, v);
                    }
                    break;
                }
                case _PyTRACE_TPL_COUNT:
                    wc_def_val(&wc, &be, op->dst,
                               _PyMethodJit_BeConst(&be, _PyTRACE_REP_SIZE, (int64_t)wc.opd[op->aux]));
                    break;
                case _PyTRACE_TPL_SLOT:
                    wc_def_val(&wc, &be, op->dst,
                               _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64, (int64_t)wc.opd[op->aux]));
                    break;
                case _PyTRACE_TPL_DISCARD:
                    wc_def_val(&wc, &be, op->dst,
                               _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64,
                                        (int64_t)_PyFrame_DiscardSlotForCodeObject(m->code)));
                    break;
                case _PyTRACE_TPL_TAKE_RANGE:
                    if (wc_expand_take_range(&wc, &be, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_PUBLISH_ITEMS: {
                    _PyTraceRef items = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_PTR);
                    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
                    _PyTraceRef neg = _PyMethodJit_BeConst(&be, _PyTRACE_REP_I64, -(int64_t)f->offset);
                    _PyTraceRef a0[2] = {items, neg};
                    _PyTraceIns i0 = {
                        .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                    };
                    _PyTraceRef base = _PyMethodJit_BeEmit(&be, &i0, a0);
                    int n = (int)wc.opd[op->aux];
                    for (int k = 0; k < n; k++) {
                        int slot = span_slot(&wc, op->aux, k);
                        _PyTraceRef old = _PyMethodJit_BeLoadHome(&be, slot);
                        if (wc.nitems_old >= MAX_PENDING) {
                            m->failed = 1;
                            return -1;
                        }
                        int16_t ts = alloc_tpl_slot(&wc);
                        _PyMethodJit_BeStoreTpl(&be, (uint16_t)ts, old);
                        wc.items_old_slot[wc.nitems_old++] = ts;
                        _PyTraceRef la[1] = {base};
                        _PyTraceIns li = {
                            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_WORD, .nargs = 1,
                            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                            .field = _PyTRACE_FIELD_InlineValues_values, .imm = k,
                        };
                        _PyTraceRef item = _PyMethodJit_BeEmit(&be, &li, la);
                        _PyTraceRef dup = _PyMethodJit_BeDup(&be, item);
                        _PyMethodJit_BeStoreHome(&be, slot, dup);
                    }
                    break;
                }
                case _PyTRACE_TPL_MOVE_HOMES:
                case _PyTRACE_TPL_COPY_HOMES: {
                    int copy = (op->code == _PyTRACE_TPL_COPY_HOMES);
                    int n = (int)wc.opd[op->aux];
                    for (int k = 0; k < n; k++) {
                        int from = span_slot(&wc, op->flags, k);
                        int to = span_slot(&wc, op->aux, k);
                        _PyTraceRef v = _PyMethodJit_BeLoadHome(&be, from);
                        if (copy) {
                            v = _PyMethodJit_BeDup(&be, v);
                        }
                        else {
                            _PyMethodJit_BeStoreHome(&be, from, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                        }
                        _PyMethodJit_BeStoreHome(&be, to, v);
                    }
                    break;
                }
                case _PyTRACE_TPL_TAKE_HOMES: {
                    int n = (int)wc.opd[op->aux];
                    for (int k = 0; k < n; k++) {
                        int slot = span_slot(&wc, op->aux, k);
                        _PyTraceRef v = _PyMethodJit_BeLoadHome(&be, slot);
                        _PyMethodJit_BeStoreHome(&be, slot, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                        if (wc.nitems_old >= MAX_PENDING) {
                            m->failed = 1;
                            return -1;
                        }
                        int16_t ts = alloc_tpl_slot(&wc);
                        _PyMethodJit_BeStoreTpl(&be, (uint16_t)ts, v);
                        wc.items_old_slot[wc.nitems_old++] = ts;
                    }
                    break;
                }
                case _PyTRACE_TPL_CLOSE_ITEMS:
                    for (int k = 0; k < wc.nitems_old; k++) {
                        _PyTraceRef old = _PyMethodJit_BeLoadTpl(&be, (uint16_t)wc.items_old_slot[k],
                                                      _PyTRACE_REP_WORD);
                        _PyMethodJit_BeClose(&be, old);
                    }
                    wc.nitems_old = 0;
                    break;
                case _PyTRACE_TPL_ARGS_SPEND: {
                    int64_t kept_slot = op->aux == _PyTRACE_TPL_NO_VALUE
                        ? -1 : (int64_t)wc.opd[op->aux];
                    const _PyIRWord *head = &m->words[w];
                    int operands = _PyIR_CallSlotOperands(head[0]);
                    uint32_t real_wlen = (uint32_t)_PyIR_WordLength(head[0]);
                    if (!be_block(&be)->is_cold && operands >= 0 && operands <= 8 &&
                        w + real_wlen <= m->nwords &&
                        (operands == 0 ||
                         1u + (uint32_t)((operands - 1) / IR_OPERANDS_PER_WORD) < real_wlen)) {
                        /* Unroll _PyRop_SpendArgs inline: clear all temporary
                         * operand homes (excluding kept_slot), then close in
                         * reverse order (matching _PyRop_SpendArgs). */
                        _PyTraceRef owners[8];
                        int taken = 0;
                        for (int oi = 0; oi < operands; oi++) {
                            _PyIRWord ops = head[1 + oi / IR_OPERANDS_PER_WORD];
                            int k = oi % IR_OPERANDS_PER_WORD;
                            int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
                            if (slot != kept_slot && !(ops & (IR_F_LOCAL_A << k))) {
                                owners[taken++] = _PyMethodJit_BeLoadHome(&be, slot);
                                _PyMethodJit_BeStoreHome(&be, slot, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                            }
                        }
                        while (taken > 0) {
                            _PyMethodJit_BeClose(&be, owners[--taken]);
                        }
                        break;
                    }
                    wc_flush_recipes(&wc, &be);
                    be_publish_ip(&be);
                    int32_t cont_bid = _PyMethodJit_NewBlock(m, -1, be_block(&be)->is_cold);
                    if (cont_bid < 0) {
                        return -1;
                    }
                    MJBlock *b = be_block(&be);
                    b->term = MJ_TERM_SPEND_ARGS;
                    b->helper_word = w;
                    b->helper_kept_slot = kept_slot;
                    b->succ[0] = cont_bid;
                    if (be.ebb != NULL) {
                        be.ebb->had_effect = 1;
                    }
                    uint8_t ip_pub = be.ip_published;
                    uint8_t retired = be.frame_retired;
                    _PyMethodJit_BeInit(&be, m, cont_bid, w, retired, NULL);
                    be.ip_published = ip_pub;
                    for (int v = 0; v < t->nvalues; v++) {
                        wc.cur_val[v] = _PyTRACE_NO_REF;
                    }
                    break;
                }
                case _PyTRACE_TPL_RETIRE: {
                    /* Clear all temporary source homes first, then close them */
                    _PyTraceRef to_close[_PyTRACE_MAX_ARGS];
                    int nc = 0;
                    for (int j = 0; j < op->nargs; j++) {
                        int oi = TPL_ARG(t, op, j)->index;
                        if (wc.opd_local[oi]) {
                            continue;
                        }
                        int slot = (int)wc.opd[oi];
                        to_close[nc++] = _PyMethodJit_BeLoadHome(&be, slot);
                        _PyMethodJit_BeStoreHome(&be, slot, _PyMethodJit_BeConst(&be, _PyTRACE_REP_WORD, 0));
                    }
                    for (int j = 0; j < nc; j++) {
                        _PyMethodJit_BeClose(&be, to_close[j]);
                    }
                    break;
                }
                case _PyTRACE_TPL_CHECK: {
                    _PyTraceRef cond = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_BOOL);
                    if (be_block(&be)->ir->ins[cond].op == _PyTRACE_OP_trace_Const &&
                        be_block(&be)->ir->ins[cond].imm != 0) {
                        break;  /* statically true guard */
                    }
                    int32_t miss_bid = wc.raw_miss_bid >= 0
                        ? wc.raw_miss_bid
                        : _PyMethodJit_GetMissBlock(m, w);
                    if (miss_bid < 0) {
                        return -1;
                    }
                    int g = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
                    if (g < 0) {
                        return -1;
                    }
                    _PyTraceRef ga[1] = {cond};
                    _PyTraceIns gi = {
                        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
                        .snap = (uint16_t)g,
                    };
                    (void)_PyMethodJit_BeEmit(&be, &gi, ga);
                    break;
                }
                case _PyTRACE_TPL_BRANCH: {
                    _PyTraceRef cond = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_BOOL);
                    if (be_block(&be)->ir->ins[cond].op == _PyTRACE_OP_trace_Const) {
                        int taken = be_block(&be)->ir->ins[cond].imm != 0 ? 0 : 1;
                        const _PyTraceTplEdge *te = TPL_EDGE(t, op->aux + taken);
                        if (te->block != _PyTRACE_TPL_NO_BLOCK &&
                            !wc.tb_pure_miss[te->block] &&
                            inline_steps < 32 &&
                            (wc.tb_inline[te->block] || wc.tb_taildup[te->block] ||
                             wc.tb_preds[te->block] == 1)) {
                            wc_bind_inline_edge(&wc, &be, op->aux + taken, _PyTRACE_NO_REF);
                            next_inline_bi = te->block;
                            break;
                        }
                        wc_flush_recipes(&wc, &be);
                        int32_t bid = wc_resolve_edge(&wc, &be, op->aux + taken, NULL, NULL);
                        if (bid < 0) {
                            return -1;
                        }
                        be_block(&be)->term = MJ_TERM_JUMP;
                        be_block(&be)->succ[0] = bid;
                        break;
                    }
                    const _PyTraceTplEdge *e0 = TPL_EDGE(t, op->aux + 0);
                    const _PyTraceTplEdge *e1 = TPL_EDGE(t, op->aux + 1);
                    if (wc_is_inline_edge(&wc, op, 0) &&
                        e0->block != _PyTRACE_TPL_NO_BLOCK && !wc.tb_pure_miss[e0->block] &&
                        ((wc.tb_inline[e0->block] && wc.tb_inline_next[cur_bi] == (int16_t)e0->block) ||
                         wc.tb_taildup[e0->block])) {
                        int32_t miss_bid = wc_resolve_edge(&wc, NULL, op->aux + 1, NULL, NULL);
                        if (miss_bid < 0) {
                            return -1;
                        }
                        int g = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
                        if (g < 0) {
                            return -1;
                        }
                        _PyTraceRef ga[1] = {cond};
                        _PyTraceIns gi = {
                            .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
                            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
                            .snap = (uint16_t)g,
                        };
                        (void)_PyMethodJit_BeEmit(&be, &gi, ga);
                        wc_bind_inline_edge(&wc, &be, op->aux + 0, _PyTRACE_NO_REF);
                        next_inline_bi = e0->block;
                        break;
                    }
                    if (wc_is_inline_edge(&wc, op, 1) &&
                        e1->block != _PyTRACE_TPL_NO_BLOCK && !wc.tb_pure_miss[e1->block] &&
                        ((wc.tb_inline[e1->block] && wc.tb_inline_next[cur_bi] == (int16_t)e1->block) ||
                         wc.tb_taildup[e1->block])) {
                        if (e0->block != _PyTRACE_TPL_NO_BLOCK && !wc.tb_pure_miss[e0->block]) {
                            wc_flush_recipes(&wc, &be);
                        }
                        int32_t cold_bid = wc_resolve_edge(&wc, NULL, op->aux + 0, NULL, NULL);
                        if (cold_bid < 0) {
                            return -1;
                        }
                        _PyTraceRef z = _PyMethodJit_BeConst(&be, _PyTRACE_REP_BOOL, 0);
                        _PyTraceRef a_sb[2] = {cond, z};
                        _PyTraceIns i_sb = {
                            .op = _PyTRACE_OP_arith_SameBool, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
                            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                        };
                        _PyTraceRef not_cond = _PyMethodJit_BeEmit(&be, &i_sb, a_sb);
                        int g = _PyMethodJit_AddGuard(m, be_block(&be), cold_bid);
                        if (g < 0) {
                            return -1;
                        }
                        _PyTraceRef ga[1] = {not_cond};
                        _PyTraceIns gi = {
                            .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
                            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
                            .snap = (uint16_t)g,
                        };
                        (void)_PyMethodJit_BeEmit(&be, &gi, ga);
                        wc_bind_inline_edge(&wc, &be, op->aux + 1, _PyTRACE_NO_REF);
                        next_inline_bi = e1->block;
                        break;
                    }
                    wc_flush_recipes(&wc, &be);
                    int32_t t_bid = wc_resolve_edge(&wc, NULL, op->aux + 0, NULL, NULL);
                    int32_t f_bid = wc_resolve_edge(&wc, NULL, op->aux + 1, NULL, NULL);
                    if (t_bid < 0 || f_bid < 0) {
                        return -1;
                    }
                    be_block(&be)->term = MJ_TERM_BRANCH;
                    be_block(&be)->cond = cond;
                    be_block(&be)->succ[0] = t_bid;
                    be_block(&be)->succ[1] = f_bid;
                    break;
                }
                case _PyTRACE_TPL_CASES:
                    if (wc_expand_cases(&wc, &be, op, cur_bi, &next_inline_bi) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_GOTO: {
                    const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                    if (ge->block != _PyTRACE_TPL_NO_BLOCK &&
                        !wc.tb_pure_miss[ge->block] &&
                        inline_steps < 32 &&
                        ((wc.tb_inline[ge->block] &&
                          wc.tb_inline_next[cur_bi] == (int16_t)ge->block) ||
                         wc.tb_taildup[ge->block])) {
                        wc_bind_inline_edge(&wc, &be, op->aux, _PyTRACE_NO_REF);
                        next_inline_bi = ge->block;
                        break;
                    }
                    wc_flush_recipes(&wc, &be);
                    int32_t tgt_bid = wc_resolve_edge(&wc, &be, op->aux, NULL, NULL);
                    if (tgt_bid < 0) {
                        return -1;
                    }
                    be_block(&be)->term = MJ_TERM_JUMP;
                    be_block(&be)->succ[0] = tgt_bid;
                    break;
                }
                case _PyTRACE_TPL_MISS:
                    be_block(&be)->term = (wc.raw_miss_bid < 0 && wc.tpl->ncands > 0)
                        ? MJ_TERM_EXIT_INTERPRET : MJ_TERM_EXIT_MISS;
                    be_block(&be)->exit_word = w;
                    break;
                case _PyTRACE_TPL_EXIT: {
                    switch (op->aux) {
                        case 0: {
                            int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wc.wlen);
                            if (next_bid < 0) {
                                return -1;
                            }
                            MJBlock *b = be_block(&be);
                            b->term = MJ_TERM_JUMP;
                            b->succ[0] = next_bid;
                            break;
                        }
                        case 1: {
                            uint32_t tw = (uint32_t)wc.opd[TPL_ARG(t, op, 0)->index];
                            int32_t tgt_bid = _PyMethodJit_TargetWordBlock(m, tw);
                            if (tgt_bid < 0) {
                                return -1;
                            }
                            MJBlock *b = be_block(&be);
                            b->term = MJ_TERM_JUMP;
                            b->succ[0] = tgt_bid;
                            break;
                        }
                        case _PyTRACE_TPL_EXIT_RAISE: {
                            const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                            const _PyTraceTplArg *a1 = TPL_ARG(t, op, 1);
                            uint32_t entry = (uint32_t)(a0->kind == _PyTRACE_TPLARG_CONST
                                ? wc.consts[a0->index] : (int64_t)wc.opd[a0->index]);
                            uint8_t use_ip = (uint8_t)((a1->kind == _PyTRACE_TPLARG_CONST
                                ? wc.consts[a1->index] : (int64_t)wc.opd[a1->index]) != 0);
                            MJBlock *b = be_block(&be);
                            b->term = MJ_TERM_EXIT_RAISE;
                            b->exit_word = w;
                            b->raise_entry = entry;
                            b->raise_use_frame_ip = use_ip;
                            break;
                        }
                        case _PyTRACE_TPL_EXIT_REDIRECT: {
                            MJBlock *b = be_block(&be);
                            b->term = MJ_TERM_EXIT_REDIRECT;
                            break;
                        }
                        case _PyTRACE_TPL_EXIT_ENTER: {
                            /* Publish caller's instr_ptr before switching to child frame */
                            be_publish_ip(&be);
                            _PyTraceRef child = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0),
                                                           _PyTRACE_REP_PTR);
                            MJBlock *b = be_block(&be);
                            b->term = MJ_TERM_EXIT_DISPATCH;
                            b->disp_frame = child;
                            b->disp_pc = _PyTRACE_NO_REF;  // load child->instr_ptr
                            break;
                        }
                        case _PyTRACE_TPL_EXIT_RETURN: {
                            _PyTraceRef to_frame = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0),
                                                              _PyTRACE_REP_PTR);
                            _PyTraceRef to_pc = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 1),
                                                           _PyTRACE_REP_PTR);
                            MJBlock *b = be_block(&be);
                            b->term = MJ_TERM_EXIT_DISPATCH;
                            b->disp_frame = to_frame;
                            b->disp_pc = to_pc;
                            break;
                        }
                        default:
                            m->failed = 1;
                            return -1;
                    }
                    break;
                }
                default:
                    m->failed = 1;
                    return -1;
            }
            }
            cur_bi = next_inline_bi;
            inline_steps++;
        }
        if (m->failed || be_block(&be)->term == MJ_TERM_NONE) {
            m->failed = 1;
            return -1;
        }
        if (bi == 0 && ebb_be != NULL) {
            *ebb_be = be;
        }
    }
    assert(!wc.pending_record_call);
    return 0;
}

/* Returns the family's generic handler if word w is a specialized arm whose
 * feedback shows misses since specialization, else 0. */
static int
word_has_missed(const MJMethod *m, uint32_t w)
{
    int handler = m->winfo[w].handler;
    int generic = _PyJit_GenericOf(handler);
    if (generic == handler) {
        return 0;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (h == NULL || h == _PyIR_FbEntry(m->words, IR_FB_SHARED)) {
        return 0;
    }
    int missed = h->state == FB_POLY || h->state == FB_MEGA || h->jit_missed ||
        h->counter.value_and_backoff != adaptive_counter_cooldown().value_and_backoff;
    return missed ? generic : 0;
}

static int
expand_miss_generic(MJMethod *m, uint32_t w, int generic)
{
    int32_t fallback_entry = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t raw_miss = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_entry < 0 || raw_miss < 0) {
        return -1;
    }
    m->blocks[raw_miss].term = MJ_TERM_EXIT_MISS;
    m->blocks[raw_miss].exit_word = w;
    if (_PyMethodJit_ExpandTemplateWord(m, w, generic, fallback_entry, 1, raw_miss, NULL) < 0) {
        return -1;
    }
    m->winfo[w].miss_block = fallback_entry;
    m->unit->miss_copies++;
    return 0;
}

static int
is_special_handler(int h)
{
    if (h == ROP_HANDLER_Jump_Warm ||
        h == ROP_HANDLER_Start_Frame ||
        h == ROP_HANDLER_Resume_Poll ||
        h == ROP_HANDLER_Resume_Warm ||
        h == ROP_HANDLER_Call_PolyExact ||
        h == ROP_HANDLER_Unpack_Tuple ||
        h == ROP_HANDLER_Unpack_List) {
        return 1;
    }
    return 0;
}

/* Whether word next_w can be merged into the currently active straight-line EBB. */
static int
can_merge_into_ebb(const MJMethod *m, int32_t ebb_bid, const BlockEmit *ebb_be,
                   const uint8_t *merged, uint32_t next_w)
{
    if (next_w >= m->nwords || !m->winfo[next_w].is_head ||
        !m->winfo[next_w].lowered || merged[next_w] ||
        m->winfo[next_w].is_leader) {
        return 0;
    }
    if (ebb_be->bid != ebb_bid || ebb_be->ebb == NULL) {
        return 0;
    }
    const MJBlock *b = &m->blocks[ebb_bid];
    if (b->py_word < 0 || b->term != MJ_TERM_JUMP ||
        b->succ[0] != m->winfo[next_w].entry_block) {
        return 0;
    }
    if (b->ir->nins >= 560 || b->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int nh = m->winfo[next_w].handler;
    if (is_special_handler(nh)) {
        return 0;
    }
    const _PyTraceTpl *ntpl = template_of(nh);
    if (ntpl == NULL || ntpl->ncands > 0) {
        return 0;
    }
    if ((_PyIR_FormatOf(nh)->effects & _PyIR_PUSHES_FRAME) != 0 &&
        nh != ROP_HANDLER_Return_Empty) {
        return 0;
    }
    return 1;
}

int
_PyMethodJit_ExpandMethod(MJMethod *m)
{
    uint8_t *merged = _PyTraceZone_Alloc(&m->zone, (size_t)m->nwords);
    if (merged == NULL) {
        m->failed = 1;
        return -1;
    }
    memset(merged, 0, (size_t)m->nwords);

    MJEbbState *ebb = _PyTraceZone_Alloc(&m->zone, sizeof(*ebb));
    if (ebb == NULL) {
        m->failed = 1;
        return -1;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered || merged[w]) {
            continue;
        }
        int h = m->winfo[w].handler;
        int generic = word_has_missed(m, w);
        if (generic != 0 && can_lower_template(m, w, generic)) {
            if (expand_miss_generic(m, w, generic) < 0) {
                return -1;
            }
        }
        int rc;
        if (h == ROP_HANDLER_Jump_Warm) {
            rc = expand_jump_warm(m, w);
        }
        else if (h == ROP_HANDLER_Start_Frame) {
            rc = expand_start_frame(m, w);
        }
        else if (h == ROP_HANDLER_Resume_Poll || h == ROP_HANDLER_Resume_Warm) {
            rc = expand_resume_poll(m, w);
        }
        else if (h == ROP_HANDLER_Call_PolyExact) {
            rc = expand_call_poly_exact(m, w);
        }
        else if (h == ROP_HANDLER_Unpack_Tuple) {
            rc = expand_unpack_seq(m, w, 0);
        }
        else if (h == ROP_HANDLER_Unpack_List) {
            rc = expand_unpack_seq(m, w, 1);
        }
        else {
            int32_t ebb_bid = m->winfo[w].entry_block;
            BlockEmit ebb_be;
            _PyMethodJit_BeInit(&ebb_be, m, ebb_bid, w, 0, ebb);
            int inlined = 0;
            if (h == ROP_HANDLER_Call_Exact || h == ROP_HANDLER_Call_BoundExact) {
                inlined = _PyMethodJit_TryInlineCall(m, w, h, &ebb_be);
                if (inlined < 0) {
                    return -1;
                }
            }
            if (inlined > 0) {
                rc = 0;
                ebb_bid = ebb_be.bid;
            }
            else {
                rc = _PyMethodJit_ExpandTemplateWord(m, w, h, ebb_bid, 0, -1, &ebb_be);
                if (rc < 0 || m->failed) {
                    return -1;
                }
            }
            /* Straight-line EBB merging: append consecutive non-leader,
             * non-generic, non-call words directly into ebb_bid.  Never merge
             * past a word with a cold generic miss fallback (miss_block >= 0)
             * because that fallback jumps directly to next_w's entry_block. */
            uint32_t cur_w = w;
            int ebb_words = 1;
            while (ebb_words < 64) {
                if (m->winfo[cur_w].miss_block >= 0) {
                    break;
                }
                const _PyTraceTpl *ctpl = template_of(m->winfo[cur_w].handler);
                uint32_t cwlen = (ctpl != NULL && ctpl->size)
                    ? ctpl->size : (uint32_t)_PyIR_WordLength(m->words[cur_w]);
                uint32_t next_w = cur_w + cwlen;
                if (!can_merge_into_ebb(m, ebb_bid, &ebb_be, merged, next_w)) {
                    break;
                }
                int nh = m->winfo[next_w].handler;
                int ngeneric = word_has_missed(m, next_w);
                if (ngeneric != 0 && can_lower_template(m, next_w, ngeneric)) {
                    if (expand_miss_generic(m, next_w, ngeneric) < 0) {
                        return -1;
                    }
                }
                merged[next_w] = 1;
                if (m->winfo[next_w].needs_gate) {
                    /* Ensure the EBB head carries a body gate and map next_w to
                     * it so diverting next_w diverts the EBB head cleanly. */
                    assert(m->blocks[ebb_bid].py_word >= 0);
                    m->blocks[ebb_bid].has_body_gate = 1;
                    m->winfo[next_w].gate_word = (uint32_t)m->blocks[ebb_bid].py_word;
                }
                /* Turn next_w's standalone entry block into a cold interpret
                 * fallback (reachable only from external entries[next_w] or
                 * cold side paths like NaN). */
                MJBlock *ne = &m->blocks[m->winfo[next_w].entry_block];
                ne->is_cold = 1;
                ne->has_body_gate = 0;
                ne->term = MJ_TERM_EXIT_INTERPRET;
                ne->exit_word = next_w;
                /* Continue emitting into ebb_bid */
                m->blocks[ebb_bid].term = MJ_TERM_NONE;
                m->blocks[ebb_bid].succ[0] = -1;
                rc = _PyMethodJit_ExpandTemplateWord(m, next_w, nh, ebb_bid, 0, -1, &ebb_be);
                if (rc < 0 || m->failed) {
                    return -1;
                }
                cur_w = next_w;
                ebb_words++;
            }
        }
        if (rc < 0 || m->failed) {
            return -1;
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
