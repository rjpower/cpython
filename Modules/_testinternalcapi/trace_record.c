/* Hooks for Lib/test/test_trace_record.py: trace recording and the path log
   (Python/trace_record.c). */

#include "parts.h"

#include "pycore_rop_metadata.h"  // _PyRop_Arms
#include "pycore_trace.h"
#include "pycore_trace_zone.h"

#if _Py_TRACE_RECORDING

static const char *const event_names[] = {"none", "enter", "return", "residual"};
static const char *const tag_names[] = {
    "absent", "null", "int", "float", "index", "immortal", "object"};

static PyObject *
fact_tuple(int handler, const _PyTraceFact *f)
{
    const _PyRopFamily *family =
        &_PyRop_Families[_PyRop_Arms[handler - ROP_FIRST_HANDLER].family];
    PyObject *type = f->type ? (PyObject *)f->type : Py_None;
    PyObject *shape = f->shape ? PyLong_FromLong(f->shape - 1) : Py_NewRef(Py_None);
    if (shape == NULL) {
        return NULL;
    }
    return Py_BuildValue("(ssOkN)", family->operands[f->operand].name,
                         tag_names[f->tag], type, (unsigned long)f->type_version,
                         shape);
}

static PyObject *
entry_tuple(const _PyTraceLogEntry *e)
{
    PyObject *facts = PyTuple_New(e->nfacts);
    if (facts == NULL) {
        return NULL;
    }
    for (int i = 0; i < e->nfacts; i++) {
        PyObject *f = fact_tuple(e->arm, &e->facts[i]);
        if (f == NULL) {
            Py_DECREF(facts);
            return NULL;
        }
        PyTuple_SET_ITEM(facts, i, f);
    }
    PyObject *cases = PyTuple_New(e->ncases);
    if (cases == NULL) {
        Py_DECREF(facts);
        return NULL;
    }
    for (int i = 0; i < e->ncases; i++) {
        PyTuple_SET_ITEM(cases, i, PyLong_FromLong(e->cases[i]));
    }
    const char *arm = "?";
    if (e->arm >= ROP_FIRST_HANDLER && e->arm < ROP_FIRST_HANDLER + ROP_NUM_HANDLERS) {
        arm = _PyRop_Arms[e->arm - ROP_FIRST_HANDLER].name;
    }
    return Py_BuildValue("{s:i,s:I,s:s,s:I,s:i,s:s,s:N,s:N}",
                         "code", e->code, "word", (unsigned)e->word,
                         "arm", arm, "next", (unsigned)e->next,
                         "depth", e->depth, "event", event_names[e->event],
                         "facts", facts, "cases", cases);
}

/* trace_last_log() -> the thread's last log as a dict (status, header, codes,
   entries), or None */
static PyObject *
trace_last_log(PyObject *module, PyObject *Py_UNUSED(ignored))
{
    const _PyTraceLog *log = _PyTrace_LastLog(PyThreadState_Get());
    if (log == NULL) {
        Py_RETURN_NONE;
    }
    PyObject *codes = PyList_New(log->ncodes);
    if (codes == NULL) {
        return NULL;
    }
    for (int i = 0; i < log->ncodes; i++) {
        PyObject *c = Py_BuildValue("(Ok)", (PyObject *)log->codes[i].code,
                                    (unsigned long)log->codes[i].func_version);
        if (c == NULL) {
            Py_DECREF(codes);
            return NULL;
        }
        PyList_SET_ITEM(codes, i, c);
    }
    PyObject *entries = PyList_New(log->nentries);
    if (entries == NULL) {
        Py_DECREF(codes);
        return NULL;
    }
    for (int i = 0; i < log->nentries; i++) {
        PyObject *e = entry_tuple(&log->entries[i]);
        if (e == NULL) {
            Py_DECREF(codes);
            Py_DECREF(entries);
            return NULL;
        }
        PyList_SET_ITEM(entries, i, e);
    }
    return Py_BuildValue("{s:s,s:I,s:I,s:N,s:N}",
                         "status", _PyTrace_StatusName(log->status),
                         "header", (unsigned)log->header,
                         "backedge", (unsigned)log->backedge,
                         "codes", codes, "entries", entries);
}

/* trace_arm_cases(arm) -> the number of the arm's case-trail edges */
static PyObject *
trace_arm_cases(PyObject *module, PyObject *name)
{
    const char *s = PyUnicode_AsUTF8(name);
    if (s == NULL) {
        return NULL;
    }
    for (int i = 0; i < ROP_NUM_ARMS; i++) {
        if (strcmp(_PyRop_Arms[i].name, s) == 0) {
            return PyLong_FromLong(_PyRop_ArmLog[i].ncases);
        }
    }
    PyErr_Format(PyExc_KeyError, "no arm %R", name);
    return NULL;
}

/* trace_zone_state() -> (chunks, retained bytes) of the thread's recorder's
   compile zone, or None */
static PyObject *
trace_zone_state(PyObject *module, PyObject *Py_UNUSED(ignored))
{
    const _PyTraceZone *z = _PyTrace_Zone(PyThreadState_Get());
    if (z == NULL) {
        Py_RETURN_NONE;
    }
    return Py_BuildValue("(In)", (unsigned)z->nchunks, (Py_ssize_t)z->retained);
}

static PyMethodDef trace_record_methods[] = {
    {"trace_zone_state", trace_zone_state, METH_NOARGS},
    {"trace_last_log", trace_last_log, METH_NOARGS},
    {"trace_arm_cases", trace_arm_cases, METH_O},
    {NULL},
};

#endif  /* _Py_TRACE_RECORDING */

int
_PyTestInternalCapi_Init_TraceRecord(PyObject *module)
{
#if _Py_TRACE_RECORDING
    if (PyModule_AddFunctions(module, trace_record_methods) < 0) {
        return -1;
    }
#endif
    return 0;
}
