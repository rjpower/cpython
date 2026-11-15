#ifndef Py_INTERNAL_IR_SUMMARY_H
#define Py_INTERNAL_IR_SUMMARY_H
#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_ir.h"
#include "pycore_object.h"

static inline int
_PyIR_TypeVersionMatches(PyTypeObject *type, uint32_t version)
{
    assert(version != 0);
    return FT_ATOMIC_LOAD_UINT_RELAXED(type->tp_version_tag) == version;
}

/* Shared with the owning LOAD_ATTR handlers. These operations neither acquire
 * nor release an owner. Their callers establish the type/layout guards. */
static inline PyValueBorrow
_PyIR_ReadField(PyObject *owner, uint32_t offset)
{
    return PyValue_Borrow(*(PyValue *)((char *)owner + offset));
}

static inline PyValueBorrow
_PyIR_ReadGlobalRaw(PyDictKeysObject *keys, uint32_t index)
{
    return PyValue_Borrow(DK_UNICODE_ENTRIES(keys)[index].me_value);
}

static inline PyValueBorrow
_PyIR_ReadGlobal(PyObject *mapping, uint32_t version, uint32_t index)
{
    if (!PyDict_CheckExact(mapping)) {
        return PyValue_Borrow(PyValue_NULL);
    }
    PyDictKeysObject *keys = FT_ATOMIC_LOAD_PTR_ACQUIRE(((PyDictObject *)mapping)->ma_keys);
    if (version == 0 || FT_ATOMIC_LOAD_UINT32_RELAXED(keys->dk_version) != version ||
        keys->dk_kind != DICT_KEYS_UNICODE ||
        index >= (size_t)FT_ATOMIC_LOAD_SSIZE_RELAXED(keys->dk_nentries))
    {
        return PyValue_Borrow(PyValue_NULL);
    }
    return _PyIR_ReadGlobalRaw(keys, index);
}

/* Every executable row was nominated by the checked managed-shape lookup.
 * No pointer from the bank escapes this callback-free selection. */
static inline int64_t
shape_read_offset(_PyFbBlock *block, _PyFbAttr *entry, PyObject *owner)
{
#ifdef Py_SHAPES
    assert(entry->h.poly != 0 && entry->h.poly <= block->npoly);
    const _PyFbPoly *poly = &block->poly[entry->h.poly - 1];
    uint32_t version = Py_TYPE(owner)->tp_version_tag;
    if (version == 0) {
        return -1;
    }
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        if (poly->type_version[i] == version) {
            if (poly->payload[i].read_kind != _Py_FB_READ_SHAPE ||
                _PyObject_Shape(owner) != poly->aux[i])
            {
                return -1;
            }
            return poly->index[i];
        }
    }
#else
    (void)block;
    (void)entry;
    (void)owner;
#endif
    return -1;
}

static inline _PyFbHeader *
_PyIR_SummaryFeedback(_PyCodeExec *exec, const _PyIRSummarySite *site,
                      int kind, size_t size)
{
    if (exec->feedback == NULL || exec->entries == NULL || site->feedback == 0 ||
        site->word >= exec->nwords)
    {
        return NULL;
    }
    size_t offset = (size_t)site->feedback << IR_FB_UNIT_SHIFT;
    size_t prefix = (size_t)(exec->entries - (char *)exec->feedback);
    if (prefix > exec->feedback->size || offset > exec->feedback->size - prefix ||
        size > exec->feedback->size - prefix - offset)
    {
        return NULL;
    }
    _PyFbHeader *h = (_PyFbHeader *)(exec->entries + offset);
    if (h->kind != kind || (h->state != FB_MONO && h->state != FB_POLY)) {
        return NULL;
    }
    return h;
}

static inline PyValueBorrow
_PyIR_SummaryProject(_PyCodeExec *exec, const _PyIRSummarySite *site,
                      PyValueBorrow owner)
{
    if (!PyValue_IsObject(owner)) {
        return PyValue_Borrow(PyValue_NULL);
    }
    _PyFbAttr *fb = (_PyFbAttr *)_PyIR_SummaryFeedback(exec, site, FB_ATTR, sizeof(*fb));
    if (fb == NULL) {
        return PyValue_Borrow(PyValue_NULL);
    }
    int handler = IR_HANDLER(exec->words[site->word]);
    PyObject *object = PyValue_AsKnownObjectBorrow(owner);
    if (handler == LOAD_ATTR_SHAPE || handler == LOAD_ATTR_SHAPE_LOCAL_TEMP ||
        handler == LOAD_ATTR_SHAPE_POLY || handler == LOAD_ATTR_SHAPE_POLY_LOCAL_TEMP)
    {
#ifdef Py_SHAPES
        int64_t offset;
        if (handler == LOAD_ATTR_SHAPE_POLY || handler == LOAD_ATTR_SHAPE_POLY_LOCAL_TEMP) {
            if (fb->h.poly == 0 || fb->h.poly > exec->feedback->npoly) {
                return PyValue_Borrow(PyValue_NULL);
            }
            offset = shape_read_offset(exec->feedback, fb, object);
        }
        else {
            if (fb->read_kind != _Py_FB_READ_SHAPE || fb->type_version == 0 ||
                !_PyIR_TypeVersionMatches(Py_TYPE(object), fb->type_version) ||
                _PyObject_Shape(object) != fb->shape)
            {
                return PyValue_Borrow(PyValue_NULL);
            }
            offset = fb->offset;
        }
        return offset < 0 ? PyValue_Borrow(PyValue_NULL) : _PyIR_ReadField(object, (uint32_t)offset);
#else
        return PyValue_Borrow(PyValue_NULL);
#endif
    }
    if (fb->type_version == 0 || !_PyIR_TypeVersionMatches(Py_TYPE(object), fb->type_version)) {
        return PyValue_Borrow(PyValue_NULL);
    }
    if (handler == LOAD_ATTR_SLOT) {
        return _PyIR_ReadField(object, fb->index);
    }
    if (handler == LOAD_ATTR_INSTANCE_VALUE &&
        _PyObject_InlineValues(object)->valid)
    {
        return _PyIR_ReadField(object, fb->offset);
    }
    return PyValue_Borrow(PyValue_NULL);
}

static inline PyValueBorrow
_PyIR_SummaryClass(_PyCodeExec *exec, const _PyIRSummarySite *site,
                    PyValueBorrow owner)
{
    if (!PyValue_IsObject(owner) || !PyType_Check(PyValue_AsKnownObjectBorrow(owner))) {
        return PyValue_Borrow(PyValue_NULL);
    }
    _PyFbAttr *fb = (_PyFbAttr *)_PyIR_SummaryFeedback(exec, site, FB_ATTR, sizeof(*fb));
    if (fb == NULL || fb->class_version == 0) {
        return PyValue_Borrow(PyValue_NULL);
    }
    int handler = IR_HANDLER(exec->words[site->word]);
    PyObject *object = PyValue_AsKnownObjectBorrow(owner);
    if (handler != LOAD_ATTR_CLASS && handler != LOAD_ATTR_CLASS_WITH_METACLASS_CHECK) {
        return PyValue_Borrow(PyValue_NULL);
    }
    if (!_PyIR_TypeVersionMatches((PyTypeObject *)object, fb->class_version) ||
        (handler == LOAD_ATTR_CLASS_WITH_METACLASS_CHECK &&
         (fb->type_version == 0 || !_PyIR_TypeVersionMatches(Py_TYPE(object), fb->type_version))))
    {
        return PyValue_Borrow(PyValue_NULL);
    }
    return _PyValueGuarded_Load(fb->class_value);
}

static inline PyValueBorrow
_PyIR_SummaryGlobal(PyFunctionObject *func, _PyCodeExec *exec,
                     const _PyIRSummarySite *site)
{
    _PyFbGlobal *fb = (_PyFbGlobal *)_PyIR_SummaryFeedback(exec, site, FB_GLOBAL, sizeof(*fb));
    if (fb == NULL) {
        return PyValue_Borrow(PyValue_NULL);
    }
    int handler = IR_HANDLER(exec->words[site->word]);
    if (handler == LOAD_GLOBAL_MODULE) {
        return _PyIR_ReadGlobal(func->func_globals, fb->globals_version, fb->index);
    }
    if (handler == LOAD_GLOBAL_BUILTIN && PyDict_CheckExact(func->func_globals) &&
        fb->globals_version != 0 &&
        ((PyDictObject *)func->func_globals)->ma_keys->dk_version == fb->globals_version)
    {
        return _PyIR_ReadGlobal(func->func_builtins, fb->builtins_version, fb->index);
    }
    return PyValue_Borrow(PyValue_NULL);
}

/* Nomination examines capabilities, not values. A stale value/type guard still
 * misses without effects in the consuming handler. Only cold specialization
 * calls this bounded scan. */
static inline int
_PyIR_SummaryReady(_PyCodeExec *exec, const _PyIRCallSummary *summary)
{
    if (summary == NULL || summary->arity > 3 || summary->nreads > 4) {
        return 0;
    }
    for (int i = 0; i < summary->nreads; i++) {
        const _PyIRSummarySite *site = &summary->reads[i];
        if (_PyIR_SummaryFeedback(exec, site, FB_ATTR, sizeof(_PyFbAttr)) == NULL) {
            return 0;
        }
        int h = IR_HANDLER(exec->words[site->word]);
        if (h != LOAD_ATTR_SLOT && h != LOAD_ATTR_INSTANCE_VALUE &&
            h != LOAD_ATTR_SHAPE && h != LOAD_ATTR_SHAPE_LOCAL_TEMP &&
            h != LOAD_ATTR_SHAPE_POLY && h != LOAD_ATTR_SHAPE_POLY_LOCAL_TEMP)
        {
            return 0;
        }
    }
    if (summary->global.kind != _PyIR_SUMMARY_SITE_NONE &&
        _PyIR_SummaryFeedback(exec, &summary->global, FB_GLOBAL, sizeof(_PyFbGlobal)) == NULL)
    {
        return 0;
    }
    if (summary->class_value.kind != _PyIR_SUMMARY_SITE_NONE &&
        _PyIR_SummaryFeedback(exec, &summary->class_value, FB_ATTR, sizeof(_PyFbAttr)) == NULL)
    {
        return 0;
    }
    if (summary->global.kind != _PyIR_SUMMARY_SITE_NONE) {
        int h = IR_HANDLER(exec->words[summary->global.word]);
        if (h != LOAD_GLOBAL_MODULE && h != LOAD_GLOBAL_BUILTIN) { return 0; }
    }
    if (summary->class_value.kind != _PyIR_SUMMARY_SITE_NONE) {
        int h = IR_HANDLER(exec->words[summary->class_value.word]);
        if (h != LOAD_ATTR_CLASS && h != LOAD_ATTR_CLASS_WITH_METACLASS_CHECK) { return 0; }
    }
    return 1;
}
#endif
