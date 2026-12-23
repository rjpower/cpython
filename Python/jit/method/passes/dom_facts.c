/*
 * Dominator fact lattice operations (MJDomFacts), immutable-field fact sets
 * (MJDomInitSet), provenance-aware constant fact queries, and type-epoch guard
 * rewriting helpers for the Method-JIT dominator pass.
 *
 * _PyMethodOpt_DomConstInsFacts inspects trace.Const operands strictly through
 * their MJConstOrigin provenance tag so borrowed feedback pointers are never
 * dereferenced or treated as immortal. Block stepping and the cyclic solver
 * live in dom_proofs.c, dom_transfer.c, and dom_opt.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_object.h"          // _Py_IsImmortal()
#include "pycore_tuple.h"           // PyTuple_GET_VALUE()
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "dom_internal.h"

MJSlotObjFact *
_PyMethodOpt_DomFindObj(MJDomFacts *f, int slot, int create)
{
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot == (int16_t)slot) {
            return &f->obj[i];
        }
    }
    if (!create || f->nobj >= MJ_DOM_MAX_TRACKED) {
        return NULL;
    }
    MJSlotObjFact *o = &f->obj[f->nobj++];
    *o = (MJSlotObjFact){.slot = (int16_t)slot};
    return o;
}

const MJSlotObjFact *
_PyMethodOpt_DomFindObjConst(const MJDomFacts *f, int slot)
{
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot == (int16_t)slot) {
            return &f->obj[i];
        }
    }
    return NULL;
}

void
mj_dom_clear_slot(MJDomFacts *f, int slot)
{
    if (slot < 0 || slot >= MJ_DOM_MAX_SLOTS) {
        return;
    }
    uint64_t mask = ~(1ULL << slot);
    f->slot_is_int &= mask;
    f->slot_is_float &= mask;
    f->slot_is_obj &= mask;
    f->slot_is_tagged_index &= mask;
    f->slot_is_uncounted &= mask;
    f->slot_epoch_tentative &= mask;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot == (int16_t)slot) {
            f->obj[i] = f->obj[--f->nobj];
            break;
        }
    }
}

void
mj_dom_clear_slots_mask(MJDomFacts *f, uint64_t written)
{
    uint64_t keep = ~written;
    f->slot_is_int &= keep;
    f->slot_is_float &= keep;
    f->slot_is_obj &= keep;
    f->slot_is_tagged_index &= keep;
    f->slot_is_uncounted &= keep;
    f->slot_epoch_tentative &= keep;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        if (f->obj[i].slot >= 0 && f->obj[i].slot < MJ_DOM_MAX_SLOTS &&
            (keep & (1ULL << f->obj[i].slot))) {
            f->obj[out++] = f->obj[i];
        }
    }
    f->nobj = out;
}

/* Across a Python/draining call that cannot directly overwrite Frame.slots,
 * preserve slot_is_obj / exact_tp / type_ver on read-only parameter slots
 * (clearing shape and all non-object/uncounted facts) and mark them
 * epoch_tentative so a single post-call (DISTURBED == 0 && type_epoch == saved)
 * check can re-establish them on demand. */
void
mj_dom_mark_call_tentative(MJDomFacts *f, uint64_t ro_slots,
                           uint64_t cmask, uint8_t heff)
{
    uint64_t preserve = ro_slots & cmask;
    uint64_t kill = cmask & ~preserve;
    f->slot_is_int &= ~cmask;
    f->slot_is_float &= ~cmask;
    f->slot_is_tagged_index &= ~cmask;
    f->slot_is_uncounted &= ~cmask;
    f->slot_is_obj &= ~kill;
    f->slot_epoch_tentative &= ~kill;
    if (heff & (MJ_HEAP_CONTAINERS | MJ_HEAP_PYTHON)) {
        f->globals_valid_ok = 0;
        f->builtins_valid_ok = 0;
    }
    int kill_py = (heff & MJ_HEAP_PYTHON) != 0;
    int kill_sh = (heff & (MJ_HEAP_SHAPES | MJ_HEAP_PYTHON)) != 0;
    uint64_t preserved_obj = f->slot_is_obj & preserve;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        MJSlotObjFact o = f->obj[i];
        if (o.slot < 0 || o.slot >= MJ_DOM_MAX_SLOTS) {
            continue;
        }
        uint64_t bit = 1ULL << o.slot;
        if (kill & bit) {
            continue;
        }
        if (preserve & bit) {
            if (!(f->slot_is_obj & bit)) {
                continue;
            }
            o.shape = 0;
            if (o.exact_tp != NULL || o.type_ver != 0) {
                f->obj[out++] = o;
                preserved_obj |= bit;
            }
            continue;
        }
        if (kill_sh) {
            o.shape = 0;
        }
        if (kill_py) {
            o.type_ver = 0;
            if (o.exact_tp != NULL && !_PyMethodOpt_TypeIsImmutableClass(o.exact_tp)) {
                o.exact_tp = NULL;
            }
        }
        if (o.exact_tp != NULL || o.type_ver != 0 || o.shape != 0) {
            f->obj[out++] = o;
        }
    }
    f->nobj = out;
    f->slot_epoch_tentative |= preserved_obj;
}

void
mj_dom_make_fc_tentative(MJDomFacts *f, uint64_t ro_slots)
{
    MJDomFacts out = {0};
    /* Frame.funcobj, Function.globals, and Function.builtins are immutable for
     * the lifetime of the live caller frame across any Python call; only dict
     * contents (globals_valid_ok / builtins_valid_ok) are invalidated. */
    out.globals_checked = f->globals_checked;
    out.builtins_checked = f->builtins_checked;
    out.slot_is_obj = f->slot_is_obj & ro_slots;
    uint64_t has = out.slot_is_obj;
    for (uint8_t i = 0; i < f->nobj; i++) {
        int sl = f->obj[i].slot;
        if (sl < 0 || sl >= MJ_DOM_MAX_SLOTS ||
            !(ro_slots & (1ULL << sl)) ||
            !(out.slot_is_obj & (1ULL << sl))) {
            continue;
        }
        MJSlotObjFact o = f->obj[i];
        o.shape = 0;
        if (o.exact_tp != NULL &&
            (((const PyTypeObject *)o.exact_tp)->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            o.exact_tp = NULL;
        }
        if (o.exact_tp != NULL &&
            (o.exact_tp == (const void *)&PyLong_Type ||
             o.exact_tp == (const void *)&PyFloat_Type) &&
            (o.slot < 0 || o.slot >= MJ_DOM_MAX_SLOTS ||
             !(f->slot_is_obj & (1ULL << o.slot))))
        {
            o.exact_tp = NULL;
        }
        if (o.exact_tp != NULL || o.type_ver != 0) {
            out.obj[out.nobj++] = o;
            has |= (1ULL << sl);
        }
    }
    out.slot_epoch_tentative = has;
    *f = out;
}

void
mj_dom_clear_heap(MJDomFacts *f, uint8_t eff)
{
    if (eff == MJ_HEAP_NONE) {
        return;
    }
    if (eff & (MJ_HEAP_CONTAINERS | MJ_HEAP_PYTHON)) {
        f->globals_valid_ok = 0;
        f->builtins_valid_ok = 0;
    }
    if ((eff & (MJ_HEAP_SHAPES | MJ_HEAP_PYTHON)) == 0) {
        return;
    }
    int kill_py = (eff & MJ_HEAP_PYTHON) != 0;
    uint8_t out = 0;
    for (uint8_t i = 0; i < f->nobj; i++) {
        MJSlotObjFact o = f->obj[i];
        o.shape = 0;
        if (kill_py) {
            o.type_ver = 0;
            if (o.exact_tp != NULL && !_PyMethodOpt_TypeIsImmutableClass(o.exact_tp)) {
                o.exact_tp = NULL;
            }
        }
        if (o.exact_tp != NULL || o.type_ver != 0 || o.shape != 0) {
            f->obj[out++] = o;
        }
    }
    f->nobj = out;
}

void
mj_dom_facts_meet(MJDomFacts *dst, const MJDomFacts *src)
{
    dst->slot_is_int &= src->slot_is_int;
    dst->slot_is_float &= src->slot_is_float;
    dst->slot_is_obj &= src->slot_is_obj;
    dst->slot_is_tagged_index &= src->slot_is_tagged_index;
    dst->slot_is_uncounted &= src->slot_is_uncounted;
    dst->tpl_is_int &= src->tpl_is_int;
    dst->tpl_is_float &= src->tpl_is_float;
    dst->tpl_is_uncounted &= src->tpl_is_uncounted;
    dst->globals_checked &= src->globals_checked;
    dst->builtins_checked &= src->builtins_checked;
    dst->globals_valid_ok &= src->globals_valid_ok;
    dst->builtins_valid_ok &= src->builtins_valid_ok;
    uint8_t out = 0;
    for (uint8_t i = 0; i < dst->nobj; i++) {
        const MJSlotObjFact *so = _PyMethodOpt_DomFindObjConst(src, dst->obj[i].slot);
        if (so == NULL) {
            continue;
        }
        MJSlotObjFact m = dst->obj[i];
        if (m.exact_tp != so->exact_tp) {
            m.exact_tp = NULL;
        }
        if (m.type_ver != so->type_ver) {
            m.type_ver = 0;
        }
        if (m.shape != so->shape) {
            m.shape = 0;
        }
        if (m.exact_tp != NULL || m.type_ver != 0 || m.shape != 0) {
            dst->obj[out++] = m;
        }
    }
    dst->nobj = out;
    uint64_t live_obj = dst->slot_is_obj;
    for (uint8_t i = 0; i < dst->nobj; i++) {
        if (dst->obj[i].slot >= 0 && dst->obj[i].slot < MJ_DOM_MAX_SLOTS) {
            live_obj |= (1ULL << dst->obj[i].slot);
        }
    }
    dst->slot_epoch_tentative =
        (dst->slot_epoch_tentative | src->slot_epoch_tentative) & live_obj;
}

int
mj_dom_facts_equal(const MJDomFacts *a, const MJDomFacts *b)
{
    if (a->slot_is_int != b->slot_is_int ||
        a->slot_is_float != b->slot_is_float ||
        a->slot_is_obj != b->slot_is_obj ||
        a->slot_is_tagged_index != b->slot_is_tagged_index ||
        a->slot_is_uncounted != b->slot_is_uncounted ||
        a->slot_epoch_tentative != b->slot_epoch_tentative ||
        a->tpl_is_int != b->tpl_is_int ||
        a->tpl_is_float != b->tpl_is_float ||
        a->tpl_is_uncounted != b->tpl_is_uncounted ||
        a->globals_checked != b->globals_checked ||
        a->builtins_checked != b->builtins_checked ||
        a->globals_valid_ok != b->globals_valid_ok ||
        a->builtins_valid_ok != b->builtins_valid_ok ||
        a->nobj != b->nobj) {
        return 0;
    }
    for (uint8_t i = 0; i < a->nobj; i++) {
        const MJSlotObjFact *ao = &a->obj[i];
        const MJSlotObjFact *bo = (b->obj[i].slot == ao->slot)
            ? &b->obj[i] : _PyMethodOpt_DomFindObjConst(b, ao->slot);
        if (bo == NULL ||
            bo->exact_tp != ao->exact_tp ||
            bo->type_ver != ao->type_ver ||
            bo->shape != ao->shape) {
            return 0;
        }
    }
    return 1;
}



static int
mj_dom_const_is_code_rooted(const MJMethod *m, PyValueBorrow w)
{
    if (m == NULL || PyValue_IsNull(w) || !PyValue_IsPointerSpace(w) ||
        PyValue_IsMalformed(w))
    {
        return 0;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(w);
    if (_Py_IsImmortal(o)) {
        return 1;
    }
    if (_PyMethodJit_KeepaliveContains(m, o)) {
        return 1;
    }
    if (m->exec != NULL && m->exec->const_image != NULL) {
        for (uint32_t i = 0; i < m->exec->nconst; i++) {
            if (_PyValue_Word(m->exec->const_image[i]) == _PyValue_Word(w)) {
                return 1;
            }
        }
    }
    if (m->code != NULL && m->code->co_consts != NULL &&
        PyTuple_CheckExact(m->code->co_consts))
    {
        Py_ssize_t n = PyTuple_GET_SIZE(m->code->co_consts);
        for (Py_ssize_t i = 0; i < n; i++) {
            if (_PyValue_Word(PyTuple_GET_VALUE(m->code->co_consts, i)) ==
                _PyValue_Word(w))
            {
                return 1;
            }
        }
    }
    return 0;
}

_PyJitFactSet
_PyMethodOpt_DomImmediateWordFacts(int64_t bits, const void **out_tp)
{
    PyValueBorrow w = {(uintptr_t)bits};
    *out_tp = NULL;
    if (PyValue_IsNull(w)) {
        return _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
    }
    if (PyValue_IsInlineInt(w)) {
        *out_tp = &PyLong_Type;
        return _PyJit_Facts[_PyJIT_FACT_INLINE_INT].implies;
    }
    if (PyValue_IsInlineFloat(w)) {
        *out_tp = &PyFloat_Type;
        return _PyJit_Facts[_PyJIT_FACT_INLINE_FLOAT].implies;
    }
    if (PyValue_IsTaggedIndex(w)) {
        return _PyJit_Facts[_PyJIT_FACT_TAGGED_INDEX].implies;
    }
    if (PyValue_IsPointerSpace(w) && !PyValue_IsMalformed(w)) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        if (_Py_IsImmortal(o)) {
            PyTypeObject *tp = Py_TYPE(o);
            _PyJitFactSet fs = _PyJit_Facts[_PyJIT_FACT_OBJECT].implies |
                               _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
            if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
                *out_tp = tp;
                fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
            }
            return fs;
        }
    }
    return 0;
}

_PyJitFactSet
_PyMethodOpt_DomConstInsFacts(const MJMethod *m, const _PyJitIns *ins,
                              const void **out_tp)
{
    *out_tp = NULL;
    if (ins == NULL || ins->op != _PyJIT_OP_core_Const ||
        ins->rep != _PyJIT_REP_WORD)
    {
        return 0;
    }
    MJConstOrigin origin = mj_const_origin(ins);
    PyValueBorrow w = {(uintptr_t)ins->imm};
    if (PyValue_IsNull(w)) {
        return _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
    }
    if (PyValue_IsInlineInt(w)) {
        *out_tp = &PyLong_Type;
        return _PyJit_Facts[_PyJIT_FACT_INLINE_INT].implies;
    }
    if (PyValue_IsInlineFloat(w)) {
        *out_tp = &PyFloat_Type;
        return _PyJit_Facts[_PyJIT_FACT_INLINE_FLOAT].implies;
    }
    if (PyValue_IsTaggedIndex(w)) {
        return _PyJit_Facts[_PyJIT_FACT_TAGGED_INDEX].implies;
    }
    if (!PyValue_IsPointerSpace(w) || PyValue_IsMalformed(w)) {
        return 0;
    }
    if (origin == MJ_CONST_IMMORTAL) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        assert(_Py_IsImmortal(o));
        PyTypeObject *tp = Py_TYPE(o);
        _PyJitFactSet fs = _PyJit_Facts[_PyJIT_FACT_OBJECT].implies |
                           _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            *out_tp = tp;
            fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
        }
        return fs;
    }
    if (origin == MJ_CONST_PINNED) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        PyTypeObject *tp = Py_TYPE(o);
        _PyJitFactSet fs = _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            *out_tp = tp;
            fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
        }
        /* Pinned non-immortal objects are never treated as uncounted/immortal. */
        return fs;
    }
    /* Legacy untagged constant from ebb.c / special_calls.c: only inspect the
     * object when proven immortal or rooted in code/keepalive. */
    if (mj_dom_const_is_code_rooted(m, w)) {
        PyObject *o = PyValue_AsKnownObjectBorrow(w);
        PyTypeObject *tp = Py_TYPE(o);
        _PyJitFactSet fs = _PyJit_Facts[_PyJIT_FACT_OBJECT].implies;
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            *out_tp = tp;
            fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT);
        }
        if (_Py_IsImmortal(o)) {
            fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL);
        }
        return fs;
    }
    return 0;
}

_PyJitFactSet
_PyMethodOpt_DomFactImplies(uint8_t fact, const void *type, const void **out_tp)
{
    _PyJitFactSet fs = _PyJit_Facts[fact].implies;
    if (fact != _PyJIT_FACT_EXACT) {
        type = _PyJit_Facts[fact].type;
    }
    if (type != NULL) {
        for (int i = 0; i < _PyJIT_EXACT_TYPES; i++) {
            if (_PyJit_ExactTypes[i].type == type) {
                fs |= _PyJit_ExactTypes[i].implies;
                break;
            }
        }
        fs |= _PyJIT_FACT_BIT(_PyJIT_FACT_EXACT) |
              _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT);
        if (!(((const PyTypeObject *)type)->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
            *out_tp = type;
        }
    }
    return fs;
}

void
mj_dom_sync_slot_from_ref(MJDomFacts *cur, int slot, _PyJitFactSet fs,
                          uint8_t uncounted, const void *exact_tp)
{
    if (slot < 0 || slot >= MJ_DOM_MAX_SLOTS) {
        return;
    }
    uint64_t bit = 1ULL << slot;
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT)) {
        cur->slot_is_int |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT)) {
        cur->slot_is_float |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT)) {
        cur->slot_is_obj |= bit;
    }
    if (fs & _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX)) {
        cur->slot_is_tagged_index |= bit;
        cur->slot_is_uncounted |= bit;
    }
    if (uncounted || (fs & _PyJIT_FACTS_UNCOUNTED)) {
        cur->slot_is_uncounted |= bit;
    }
    /* Only record exact_tp in MJSlotObjFact for heap PyObject* slots
     * (slot_is_obj).  Inline ints and inline floats are NOT PyValue_IsObject
     * and already restore &PyLong_Type / &PyFloat_Type via slot_is_int /
     * slot_is_float; storing them in cur->obj[] would cause tentative call
     * preservation to emit an always-failing IsObject guard in ext_H. */
    if (exact_tp != NULL && (cur->slot_is_obj & bit) != 0) {
        MJSlotObjFact *so = _PyMethodOpt_DomFindObj(cur, slot, 1);
        if (so != NULL) {
            so->exact_tp = exact_tp;
        }
    }
}

int
_PyMethodOpt_DomFieldIsInit(uint16_t field)
{
    return _PyJitField_IsImmutable(field) ||
           field == _PyJIT_FIELD_Frame_funcobj ||
           field == _PyJIT_FIELD_Frame_previous;
}

int
mj_dom_init_find(const MJDomInitSet *s, int16_t slot, uint16_t base_field,
                 uint16_t field, uint16_t cmp_op, uint64_t mask, uint64_t uval)
{
    if (s == NULL) {
        return -1;
    }
    for (uint8_t i = 0; i < s->n; i++) {
        const MJDomInitFact *f = &s->items[i];
        if (f->slot == slot && f->base_field == base_field &&
            f->field == field && f->cmp_op == cmp_op &&
            f->mask == mask && f->uval == uval) {
            return (int)i;
        }
    }
    return -1;
}

void
mj_dom_init_add(MJDomInitSet *s, int16_t slot, uint16_t base_field,
                uint16_t field, uint16_t cmp_op, uint64_t mask, uint64_t uval)
{
    if (s == NULL) {
        return;
    }
    int idx = mj_dom_init_find(s, slot, base_field, field, cmp_op, mask, uval);
    if (idx >= 0) {
        s->from_in_mask &= (uint16_t)~(1u << idx);
        return;
    }
    if (s->n < MJ_DOM_MAX_TRACKED) {
        uint8_t i = s->n++;
        s->items[i] = (MJDomInitFact){
            .slot = slot,
            .base_field = base_field,
            .field = field,
            .cmp_op = cmp_op,
            .mask = mask,
            .uval = uval,
        };
        s->from_in_mask &= (uint16_t)~(1u << i);
    }
}

void
mj_dom_init_clear_slot(MJDomInitSet *s, int slot)
{
    if (s == NULL || s->n == 0 || slot < 0 || slot >= MJ_DOM_MAX_SLOTS) {
        return;
    }
    uint8_t out = 0;
    uint16_t mask = 0;
    for (uint8_t i = 0; i < s->n; i++) {
        if (s->items[i].slot != (int16_t)slot) {
            if (s->from_in_mask & (1u << i)) {
                mask |= (uint16_t)(1u << out);
            }
            s->items[out++] = s->items[i];
        }
    }
    s->n = out;
    s->from_in_mask = mask;
}

void
mj_dom_init_clear_slots_mask(MJDomInitSet *s, uint64_t written)
{
    if (s == NULL || s->n == 0 || written == 0) {
        return;
    }
    uint8_t out = 0;
    uint16_t mask = 0;
    for (uint8_t i = 0; i < s->n; i++) {
        int16_t sl = s->items[i].slot;
        if (sl < 0 || sl >= MJ_DOM_MAX_SLOTS || !(written & (1ULL << sl))) {
            if (s->from_in_mask & (1u << i)) {
                mask |= (uint16_t)(1u << out);
            }
            s->items[out++] = s->items[i];
        }
    }
    s->n = out;
    s->from_in_mask = mask;
}

void
mj_dom_init_meet(MJDomInitSet *dst, const MJDomInitSet *src)
{
    uint8_t out = 0;
    for (uint8_t i = 0; i < dst->n; i++) {
        const MJDomInitFact *f = &dst->items[i];
        if (mj_dom_init_find(src, f->slot, f->base_field, f->field,
                             f->cmp_op, f->mask, f->uval) >= 0) {
            dst->items[out++] = *f;
        }
    }
    dst->n = out;
    dst->from_in_mask = 0;
}

int
mj_dom_init_equal(const MJDomInitSet *a, const MJDomInitSet *b)
{
    if (a->n != b->n) {
        return 0;
    }
    for (uint8_t i = 0; i < a->n; i++) {
        const MJDomInitFact *f = &a->items[i];
        if (mj_dom_init_find(b, f->slot, f->base_field, f->field,
                             f->cmp_op, f->mask, f->uval) < 0) {
            return 0;
        }
    }
    return 1;
}

static int
mj_dom_emit_one_epoch_check(MJMethod *m, MJBlock *b, _PyJitIR *nir,
                            uint16_t epoch_slot, int32_t guard_target)
{
    int snap1 = _PyMethodJit_AddGuard(m, b, guard_target);
    int snap2 = _PyMethodJit_AddGuard(m, b, guard_target);
    if (snap1 < 0 || snap2 < 0) {
        return -1;
    }
    _PyJitRef dummy = 0;
    _PyJitIns ins_fr = {
        .op = _PyJIT_OP_core_Frame, .rep = _PyJIT_REP_PTR,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef fr = _PyJitIR_Emit(nir, &ins_fr, &dummy);
    _PyJitIns ins_fl = {
        .op = _PyJIT_OP_frame_LoadHdr, .rep = _PyJIT_REP_I64,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Frame_flags, .imm = -1,
    };
    _PyJitRef fl = _PyJitIR_Emit(nir, &ins_fl, &fr);
    _PyJitIns ins_mk = {
        .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_I64,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = (int64_t)_PyFRAME_F_DISTURBED,
    };
    _PyJitRef mk = _PyJitIR_Emit(nir, &ins_mk, &dummy);
    _PyJitRef and_args[2] = {fl, mk};
    _PyJitIns ins_and = {
        .op = _PyJIT_OP_arith_And, .rep = _PyJIT_REP_I64,
        .nargs = 2, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef dbit = _PyJitIR_Emit(nir, &ins_and, and_args);
    _PyJitIns ins_z = {
        .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_I64,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = 0,
    };
    _PyJitRef zero = _PyJitIR_Emit(nir, &ins_z, &dummy);
    _PyJitRef eq1_args[2] = {dbit, zero};
    _PyJitIns ins_eq1 = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL,
        .nargs = 2, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ok1 = _PyJitIR_Emit(nir, &ins_eq1, eq1_args);
    _PyJitIns ins_g1 = {
        .op = _PyJIT_OP_core_Guard, .rep = _PyJIT_REP_NONE,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = (uint16_t)snap1,
        .field = _PyJIT_FIELD_COUNT,
    };
    (void)_PyJitIR_Emit(nir, &ins_g1, &ok1);

    _PyJitIns ins_ts = {
        .op = _PyJIT_OP_core_Thread, .rep = _PyJIT_REP_PTR,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ts = _PyJitIR_Emit(nir, &ins_ts, &dummy);
    _PyJitIns ins_ip = {
        .op = _PyJIT_OP_thread_Load, .rep = _PyJIT_REP_PTR,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_interp, .imm = -1,
    };
    _PyJitRef interp = _PyJitIR_Emit(nir, &ins_ip, &ts);
    _PyJitIns ins_ce = {
        .op = _PyJIT_OP_mem_Load64, .rep = _PyJIT_REP_I64,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)offsetof(PyInterpreterState, types.type_epoch),
    };
    _PyJitRef cur_e = _PyJitIR_Emit(nir, &ins_ce, &interp);
    _PyJitIns ins_se = {
        .op = _PyJIT_OP_tpl_Load, .rep = _PyJIT_REP_I64,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = (int64_t)epoch_slot,
    };
    _PyJitRef sav_e = _PyJitIR_Emit(nir, &ins_se, &dummy);
    _PyJitRef eq2_args[2] = {cur_e, sav_e};
    _PyJitIns ins_eq2 = {
        .op = _PyJIT_OP_arith_Eq, .rep = _PyJIT_REP_BOOL,
        .nargs = 2, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ok2 = _PyJitIR_Emit(nir, &ins_eq2, eq2_args);
    _PyJitIns ins_g2 = {
        .op = _PyJIT_OP_core_Guard, .rep = _PyJIT_REP_NONE,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = (uint16_t)snap2,
        .field = _PyJIT_FIELD_COUNT,
    };
    (void)_PyJitIR_Emit(nir, &ins_g2, &ok2);
    return nir->error ? -1 : 0;
}

int
mj_dom_insert_epoch_checks(MJMethod *m, MJBlock *b, uint16_t epoch_slot,
                           const MJEpochCheck *checks, uint8_t nchecks)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    _PyJitRef *map = _PyJitZone_Alloc(&m->zone, (size_t)old_n * sizeof(_PyJitRef));
    if (nir == NULL || map == NULL) {
        return -1;
    }
    uint8_t ci = 0;
    for (uint32_t k = 0; k < old_n; k++) {
        if (ci < nchecks && checks[ci].k == k) {
            if (mj_dom_emit_one_epoch_check(m, b, nir, epoch_slot,
                                            checks[ci].guard_target) < 0) {
                return -1;
            }
            ci++;
        }
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? map[oa[i]] : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = map[copy.keeper];
        }
        map[k] = _PyJitIR_Emit(nir, &copy, na);
        if (map[k] == _PyJIT_NO_REF || nir->error) {
            return -1;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = map[*trefs[i]];
        }
    }
    for (uint16_t idx = 0; idx < b->nclose_ips; idx++) {
        if (b->close_ips[idx].ins_idx < old_n) {
            b->close_ips[idx].ins_idx = (uint16_t)map[b->close_ips[idx].ins_idx];
        }
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps;
    nir->snaps_cap = old_ir->snaps_cap;
    b->ir = nir;
    return 0;
}

void
mj_dom_emit_save_epoch_be(MJBlockEmit *be, uint16_t epoch_slot)
{
    _PyJitRef ts = _PyMethodJit_BeThread(be);
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, ts, _PyJIT_FIELD_Thread_interp, _PyJIT_REP_PTR, -1);
    _PyJitRef cur_e = _PyMethodJit_BeLoadAtOff(
        be, interp, (int64_t)offsetof(PyInterpreterState, types.type_epoch),
        _PyJIT_REP_I64);
    _PyMethodJit_BeStoreTpl(be, epoch_slot, cur_e);
}

int
mj_dom_prepend_save_epoch(MJMethod *m, MJBlock *b, uint16_t epoch_slot)
{
    _PyJitIR *old_ir = b->ir;
    uint32_t old_n = old_ir->nins;
    if (old_n + 4u >= _PyJIT_MAX_INS) {
        return -1;
    }
    _PyJitIR *nir = _PyJitIR_New(&m->zone, 0);
    if (nir == NULL) {
        return -1;
    }
    _PyJitRef dummy = 0;
    _PyJitIns ins_ts = {
        .op = _PyJIT_OP_core_Thread, .rep = _PyJIT_REP_PTR,
        .nargs = 0, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
    };
    _PyJitRef ts = _PyJitIR_Emit(nir, &ins_ts, &dummy);
    _PyJitIns ins_ip = {
        .op = _PyJIT_OP_thread_Load, .rep = _PyJIT_REP_PTR,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_Thread_interp, .imm = -1,
    };
    _PyJitRef interp = _PyJitIR_Emit(nir, &ins_ip, &ts);
    _PyJitIns ins_ce = {
        .op = _PyJIT_OP_mem_Load64, .rep = _PyJIT_REP_I64,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT,
        .imm = (int64_t)offsetof(PyInterpreterState, types.type_epoch),
    };
    _PyJitRef cur_e = _PyJitIR_Emit(nir, &ins_ce, &interp);
    _PyJitIns ins_st = {
        .op = _PyJIT_OP_tpl_Store, .rep = _PyJIT_REP_NONE,
        .nargs = 1, .own = _PyJIT_OWN_NONE,
        .keeper = _PyJIT_NO_REF, .snap = _PyJIT_NO_SNAP,
        .field = _PyJIT_FIELD_COUNT, .imm = (int64_t)epoch_slot,
    };
    (void)_PyJitIR_Emit(nir, &ins_st, &cur_e);
    if (nir->error) {
        return -1;
    }
    const uint32_t shift = nir->nins;
    for (uint32_t k = 0; k < old_n; k++) {
        const _PyJitIns *ins = &old_ir->ins[k];
        const _PyJitRef *oa = _PyJitIR_Operands(old_ir, ins);
        _PyJitRef na[_PyJIT_MAX_ARGS];
        for (int i = 0; i < ins->nargs && i < _PyJIT_MAX_ARGS; i++) {
            na[i] = (oa[i] < old_n) ? (_PyJitRef)(oa[i] + shift) : oa[i];
        }
        _PyJitIns copy = *ins;
        if (copy.keeper < old_n) {
            copy.keeper = (_PyJitRef)(copy.keeper + shift);
        }
        if (_PyJitIR_Emit(nir, &copy, na) == _PyJIT_NO_REF || nir->error) {
            return -1;
        }
    }
    _PyJitRef *trefs[MJ_MAX_TERM_REFS];
    int nt = mj_block_term_refs(b, trefs);
    for (int i = 0; i < nt; i++) {
        if (*trefs[i] < old_n) {
            *trefs[i] = (_PyJitRef)(*trefs[i] + shift);
        }
    }
    for (uint16_t idx = 0; idx < b->nclose_ips; idx++) {
        if (b->close_ips[idx].ins_idx < old_n) {
            b->close_ips[idx].ins_idx = (uint16_t)(b->close_ips[idx].ins_idx + shift);
        }
    }
    nir->snaps = old_ir->snaps;
    nir->nsnaps = old_ir->nsnaps;
    nir->snaps_cap = old_ir->snaps_cap;
    b->ir = nir;
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
