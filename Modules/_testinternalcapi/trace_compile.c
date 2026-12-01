/* Hooks for Lib/test/test_trace_compile.py: templates and compilation from
   the path log (Python/trace_compile.c). */

#include "parts.h"

#include "pycore_code.h"          // _PyCode_GetExec()
#include "pycore_jit.h"           // _PyJit_Compile()
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"  // _PyRop_Arms
#include "pycore_trace.h"
#include "pycore_trace_ir.h"
#include "pycore_trace_zone.h"

#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)

static int
handler_named(PyObject *name)
{
    const char *s = PyUnicode_AsUTF8(name);
    if (s == NULL) {
        return -1;
    }
    for (int i = 0; i < ROP_NUM_ARMS; i++) {
        if (strcmp(_PyRop_Arms[i].name, s) == 0) {
            return ROP_FIRST_HANDLER + i;
        }
    }
    PyErr_Format(PyExc_KeyError, "no arm %R", name);
    return -1;
}

/* trace_template_info(arm) -> {"calls", "reason"}: reason is "" for a
   traceable template */
static PyObject *
trace_template_info(PyObject *module, PyObject *name)
{
    int handler = handler_named(name);
    if (handler < 0) {
        return NULL;
    }
    int calls;
    const char *reason = _PyTrace_TemplateReason(handler, &calls);
    return Py_BuildValue("{s:O,s:s}", "calls", calls ? Py_True : Py_False,
                         "reason", reason);
}

/* A saved log: a copy of a thread's log that holds its codes, so that a test
   compiles it again, and perturbed copies of it, in the same process */
typedef struct {
    PyObject_HEAD
    _PyTraceLog *log;
} SavedLog;

static PyTypeObject *SavedLog_Type;

static const char *const tag_names[] = {
    "absent", "null", "int", "float", "index", "immortal", "object"};

static PyObject *
saved_from(const _PyTraceLog *log, int nentries)
{
    SavedLog *self = PyObject_New(SavedLog, SavedLog_Type);
    if (self == NULL) {
        return NULL;
    }
    self->log = PyMem_RawMalloc(sizeof(_PyTraceLog));
    if (self->log == NULL) {
        Py_DECREF(self);
        return PyErr_NoMemory();
    }
    memcpy(self->log, log, sizeof(_PyTraceLog));
    self->log->nentries = nentries;
    /* A side log's parent may be freed while the copy lives: the copy
     * compiles as the side log it is, and names no parent */
    self->log->side_parent = NULL;
    for (int i = 0; i < log->ncodes; i++) {
        Py_INCREF(log->codes[i].code);
    }
    return (PyObject *)self;
}

static void
saved_dealloc(PyObject *op)
{
    SavedLog *self = (SavedLog *)op;
    PyTypeObject *tp = Py_TYPE(self);
    if (self->log != NULL) {
        for (int i = 0; i < self->log->ncodes; i++) {
            Py_DECREF(self->log->codes[i].code);
        }
        PyMem_RawFree(self->log);
    }
    PyObject_Free(self);
    Py_DECREF(tp);
}

static Py_ssize_t
saved_length(PyObject *op)
{
    return ((SavedLog *)op)->log->nentries;
}

/* Which entry and fact of the log, as the indexes of a perturbation */
static _PyTraceLogEntry *
entry_at(SavedLog *self, int k)
{
    if (k < 0 || k >= self->log->nentries) {
        PyErr_Format(PyExc_IndexError, "no entry %d", k);
        return NULL;
    }
    return &self->log->entries[k];
}

static _PyTraceFact *
fact_at(SavedLog *self, int k, int i)
{
    _PyTraceLogEntry *e = entry_at(self, k);
    if (e == NULL) {
        return NULL;
    }
    if (i < 0 || i >= e->nfacts) {
        PyErr_Format(PyExc_IndexError, "entry %d has no fact %d", k, i);
        return NULL;
    }
    return &e->facts[i];
}

static int
tag_named(const char *name)
{
    for (int i = 0; i < (int)Py_ARRAY_LENGTH(tag_names); i++) {
        if (strcmp(tag_names[i], name) == 0) {
            return i;
        }
    }
    PyErr_Format(PyExc_ValueError, "no tag class %s", name);
    return -1;
}

static int
is_arm(int handler)
{
    return handler >= ROP_FIRST_HANDLER && handler < ROP_FIRST_HANDLER + ROP_NUM_HANDLERS;
}

static int
is_object_tag(int tag)
{
    return tag == _PyTrace_TAG_IMMORTAL || tag == _PyTrace_TAG_OBJECT;
}

/* log.facts() -> [(entry, fact, operand, tag, type or None)] */
static PyObject *
saved_facts(PyObject *op, PyObject *Py_UNUSED(ignored))
{
    SavedLog *self = (SavedLog *)op;
    PyObject *list = PyList_New(0);
    for (int k = 0; list != NULL && k < self->log->nentries; k++) {
        const _PyTraceLogEntry *e = &self->log->entries[k];
        if (!is_arm(e->arm)) {
            continue;
        }
        const _PyRopFamily *family =
            &_PyRop_Families[_PyRop_Arms[e->arm - ROP_FIRST_HANDLER].family];
        for (int i = 0; i < e->nfacts; i++) {
            const _PyTraceFact *f = &e->facts[i];
            PyObject *type = f->type ? (PyObject *)f->type : Py_None;
            PyObject *item = Py_BuildValue("(iissO)", k, i, family->operands[f->operand].name,
                                           tag_names[f->tag], type);
            if (item == NULL || PyList_Append(list, item) < 0) {
                Py_XDECREF(item);
                Py_CLEAR(list);
                break;
            }
            Py_DECREF(item);
        }
    }
    return list;
}

/* log.cases() -> [(entry, index, case, ncases)] over the case trails;
   ncases is the arm's number of case-trail edges */
static PyObject *
saved_cases(PyObject *op, PyObject *Py_UNUSED(ignored))
{
    SavedLog *self = (SavedLog *)op;
    PyObject *list = PyList_New(0);
    for (int k = 0; list != NULL && k < self->log->nentries; k++) {
        const _PyTraceLogEntry *e = &self->log->entries[k];
        if (!is_arm(e->arm)) {
            continue;
        }
        int ncases = _PyRop_ArmLog[e->arm - ROP_FIRST_HANDLER].ncases;
        for (int j = 0; j < e->ncases; j++) {
            PyObject *item = Py_BuildValue("(iiii)", k, j, e->cases[j], ncases);
            if (item == NULL || PyList_Append(list, item) < 0) {
                Py_XDECREF(item);
                Py_CLEAR(list);
                break;
            }
            Py_DECREF(item);
        }
    }
    return list;
}

/* log.with_fact(entry, fact, tag=None, type=None) -> a copy with the fact's
   tag class or exact type replaced.  A non-object tag drops the type; an
   object tag needs a type, the fact's or the given one.  The type's version
   is its current one; the shape and the versioned facts are dropped. */
static PyObject *
saved_with_fact(PyObject *op, PyObject *args, PyObject *kwargs)
{
    SavedLog *self = (SavedLog *)op;
    static char *kwlist[] = {"entry", "fact", "tag", "type", NULL};
    int k, i;
    const char *tag_name = NULL;
    PyObject *type = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "ii|zO", kwlist, &k, &i, &tag_name, &type)) {
        return NULL;
    }
    if (fact_at(self, k, i) == NULL) {
        return NULL;
    }
    PyObject *copy = saved_from(self->log, self->log->nentries);
    if (copy == NULL) {
        return NULL;
    }
    _PyTraceFact *f = fact_at((SavedLog *)copy, k, i);
    int tag = f->tag;
    if (tag_name != NULL && (tag = tag_named(tag_name)) < 0) {
        goto error;
    }
    if (type != Py_None) {
        if (!PyType_Check(type)) {
            PyErr_SetString(PyExc_TypeError, "type must be a type");
            goto error;
        }
        f->type = (uintptr_t)type;
        f->type_version = ((PyTypeObject *)type)->tp_version_tag;
        f->shape = 0;
        /* The recorder decided them of the old type's instance */
        f->versioned = 0;
    }
    if (is_object_tag(tag)) {
        if (f->type == 0) {
            PyErr_SetString(PyExc_ValueError, "an object tag needs a type");
            goto error;
        }
    }
    else {
        f->type = 0;
        f->type_version = 0;
        f->shape = 0;
        f->versioned = 0;
    }
    f->tag = tag;
    return copy;
error:
    Py_DECREF(copy);
    return NULL;
}

/* log.with_case(entry, index, case) -> a copy with one case of the entry's
   trail replaced by another case of the same word */
static PyObject *
saved_with_case(PyObject *op, PyObject *args)
{
    SavedLog *self = (SavedLog *)op;
    int k, j, value;
    if (!PyArg_ParseTuple(args, "iii", &k, &j, &value)) {
        return NULL;
    }
    const _PyTraceLogEntry *e = entry_at(self, k);
    if (e == NULL) {
        return NULL;
    }
    int ncases = is_arm(e->arm) ? _PyRop_ArmLog[e->arm - ROP_FIRST_HANDLER].ncases : 0;
    if (j < 0 || j >= e->ncases || value < 0 || value >= ncases) {
        PyErr_SetString(PyExc_ValueError, "no such case of the word's trail");
        return NULL;
    }
    PyObject *copy = saved_from(self->log, self->log->nentries);
    if (copy != NULL) {
        ((SavedLog *)copy)->log->entries[k].cases[j] = (uint8_t)value;
    }
    return copy;
}

/* log.with_arm(entry, arm) -> a copy whose entry ran arm instead: a word
   of the same family (its generic arm, so that the compiler chooses among
   its candidates by the logged facts) */
static PyObject *
saved_with_arm(PyObject *op, PyObject *args)
{
    SavedLog *self = (SavedLog *)op;
    int k;
    PyObject *name;
    if (!PyArg_ParseTuple(args, "iU", &k, &name)) {
        return NULL;
    }
    const _PyTraceLogEntry *e = entry_at(self, k);
    if (e == NULL) {
        return NULL;
    }
    int handler = handler_named(name);
    if (handler < 0) {
        return NULL;
    }
    if (!is_arm(e->arm) || _PyRop_Arms[handler - ROP_FIRST_HANDLER].family !=
                           _PyRop_Arms[e->arm - ROP_FIRST_HANDLER].family) {
        PyErr_SetString(PyExc_ValueError, "the arm is not of the entry's family");
        return NULL;
    }
    PyObject *copy = saved_from(self->log, self->log->nentries);
    if (copy != NULL) {
        ((SavedLog *)copy)->log->entries[k].arm = (uint16_t)handler;
    }
    return copy;
}

/* log.cut(k) -> a copy holding entries 0..k only: it no longer closes */
static PyObject *
saved_cut(PyObject *op, PyObject *arg)
{
    SavedLog *self = (SavedLog *)op;
    int k = PyLong_AsInt(arg);
    if (k == -1 && PyErr_Occurred()) {
        return NULL;
    }
    if (entry_at(self, k) == NULL) {
        return NULL;
    }
    return saved_from(self->log, k + 1);
}

static PyMethodDef saved_methods[] = {
    {"facts", saved_facts, METH_NOARGS},
    {"cases", saved_cases, METH_NOARGS},
    {"with_fact", (PyCFunction)(void (*)(void))saved_with_fact, METH_VARARGS | METH_KEYWORDS},
    {"with_case", saved_with_case, METH_VARARGS},
    {"with_arm", saved_with_arm, METH_VARARGS},
    {"cut", saved_cut, METH_O},
    {NULL},
};

static PyType_Slot saved_slots[] = {
    {Py_tp_dealloc, saved_dealloc},
    {Py_tp_methods, saved_methods},
    {Py_sq_length, saved_length},
    {0, NULL},
};

static PyType_Spec saved_spec = {
    .name = "_testinternalcapi.TraceLog",
    .basicsize = sizeof(SavedLog),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION
             | Py_TPFLAGS_IMMUTABLETYPE,
    .slots = saved_slots,
};

/* trace_log_save() -> a saved copy of the thread's last log, or None */
static PyObject *
trace_log_save(PyObject *module, PyObject *Py_UNUSED(ignored))
{
    const _PyTraceLog *log = _PyTrace_LastLog(PyThreadState_Get());
    if (log == NULL) {
        Py_RETURN_NONE;
    }
    return saved_from(log, log->nentries);
}

/* The log of an optional saved-log argument, or the thread's last; NULL
   with no exception for no log */
static const _PyTraceLog *
log_argument(PyThreadState *tstate, PyObject *saved)
{
    if (saved == Py_None) {
        return _PyTrace_LastLog(tstate);
    }
    return ((SavedLog *)saved)->log;
}

static int
saved_argument(PyObject *saved)
{
    if (saved != Py_None && !PyObject_TypeCheck(saved, SavedLog_Type)) {
        PyErr_SetString(PyExc_TypeError, "log must be a saved log or None");
        return -1;
    }
    return 0;
}

/* The text that write(out) writes to a temporary file */
static PyObject *
text_of(int (*write)(FILE *, void *), void *arg)
{
    FILE *out = tmpfile();
    if (out == NULL) {
        return PyErr_SetFromErrno(PyExc_OSError);
    }
    if (write(out, arg) < 0 || fflush(out) != 0) {
        fclose(out);
        PyErr_SetString(PyExc_OSError, "could not write the dump");
        return NULL;
    }
    long size = ftell(out);
    rewind(out);
    PyObject *bytes = PyBytes_FromStringAndSize(NULL, size);
    if (bytes != NULL && fread(PyBytes_AS_STRING(bytes), 1, size, out) != (size_t)size) {
        Py_CLEAR(bytes);
        PyErr_SetString(PyExc_OSError, "could not read the dump");
    }
    fclose(out);
    if (bytes == NULL) {
        return NULL;
    }
    PyObject *text = PyUnicode_DecodeUTF8(PyBytes_AS_STRING(bytes), size, "replace");
    Py_DECREF(bytes);
    return text;
}

typedef struct {
    const _PyTraceLog *log;
    const _PyTraceIR *ir;
    int full;
} dump_args;

static int
write_dump(FILE *out, void *arg)
{
    dump_args *a = arg;
    return _PyTrace_WriteTrace(out, a->log, a->ir, a->full);
}

/* The trace's logical frames: (code name, caller or -1, kind, budget,
   return slot, call word, return word, locals) each */
static PyObject *
lframes_of(const _PyTraceIR *ir)
{
    static const char *const kinds[] = {"root", "call", "shim"};
    PyObject *list = PyList_New(0);
    for (uint32_t i = 0; list != NULL && i < ir->nlframes; i++) {
        const _PyTraceLFrame *lf = &ir->lframes[i];
        PyCodeObject *code = (PyCodeObject *)ir->codes[lf->code];
        PyObject *item = Py_BuildValue(
            "(OisIIIII)", code->co_qualname,
            lf->caller == _PyTRACE_NO_LFRAME ? -1 : (int)lf->caller, kinds[lf->kind],
            (unsigned)lf->budget, (unsigned)lf->return_slot, (unsigned)lf->call_word,
            (unsigned)lf->ret_word, (unsigned)lf->nlocals);
        if (item == NULL || PyList_Append(list, item) < 0) {
            Py_XDECREF(item);
            Py_CLEAR(list);
            break;
        }
        Py_DECREF(item);
    }
    return list;
}

/* trace_compile_last(full=False, log=None) -> {"trace": the dump or None, "why": the
   cause of a refusal, "instructions": the count, and for a trace "counts"
   (_PyTraceIR_Count), "opt" (_PyTraceOptStats) and "lframes" (lframes_of)}:
   compile the thread's last log, or the saved log */
static PyObject *
trace_compile_last_in(_PyTraceZone *zone, PyObject *module, PyObject *args)
{
    int full = 0;
    PyObject *saved = Py_None;
    if (!PyArg_ParseTuple(args, "|pO", &full, &saved) || saved_argument(saved) < 0) {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    const _PyTraceLog *log = log_argument(tstate, saved);
    if (log == NULL) {
        Py_RETURN_NONE;
    }
    char why[256];
    _PyTraceIR *ir = _PyTrace_CompileLog(zone, log, why, sizeof(why));
    if (ir == NULL) {
        return Py_BuildValue("{s:O,s:s,s:i}", "trace", Py_None, "why", why,
                             "instructions", 0);
    }
    dump_args a = {log, ir, full};
    PyObject *text = text_of(write_dump, &a);
    unsigned nins = ir->nins;
    _PyTraceCounts n;
    _PyTraceIR_Count(ir, &n);
    const _PyTraceOptStats *o = &ir->opt;
    PyObject *counts = Py_BuildValue(
        "{s:I,s:I,s:I,s:I,s:I}", "instructions", n.instructions, "guards", n.guards,
        "loads", n.loads, "refcounts", n.refcounts, "snapshots", n.snapshots);
    PyObject *opt = _PyTestCapi_TraceOptStats(o);
    PyObject *lframes = lframes_of(ir);
    if (text == NULL || counts == NULL || opt == NULL || lframes == NULL) {
        Py_XDECREF(text);
        Py_XDECREF(counts);
        Py_XDECREF(opt);
        Py_XDECREF(lframes);
        return NULL;
    }
    return Py_BuildValue("{s:N,s:s,s:I,s:N,s:N,s:N}", "trace", text, "why", "",
                         "instructions", nins, "counts", counts, "opt", opt,
                         "lframes", lframes);
}

static PyObject *
trace_compile_last(PyObject *module, PyObject *args)
{
    _PyTraceZone zone;
    _PyTraceZone_Init(&zone);
    PyObject *result = trace_compile_last_in(&zone, module, args);
    _PyTraceZone_Fini(&zone);
    return result;
}

/* trace_compile_repeat(count, log=None) -> dict: compile the thread's last
   log or the saved log count times in one zone, resetting it after each, as
   the recorder does.  "chunks": the zone's chunks at the end of each
   compile; "bytes": the compilation's high water; "why": a refusal. */
static PyObject *
trace_compile_repeat(PyObject *module, PyObject *args)
{
    unsigned int count;
    PyObject *saved = Py_None;
    if (!PyArg_ParseTuple(args, "I|O", &count, &saved) || saved_argument(saved) < 0) {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    const _PyTraceLog *log = log_argument(tstate, saved);
    if (log == NULL) {
        Py_RETURN_NONE;
    }
    _PyTraceZone zone;
    _PyTraceZone_Init(&zone);
    PyObject *chunks = PyList_New(0), *bytes = PyList_New(0);
    char why[256] = "";
    for (unsigned i = 0; chunks != NULL && bytes != NULL && i < count; i++) {
        _PyTraceIR *ir = _PyTrace_CompileLog(&zone, log, why, sizeof(why));
        if (ir == NULL) {
            break;
        }
        PyObject *n = PyLong_FromUnsignedLong(zone.nchunks);
        PyObject *b = PyLong_FromSize_t(zone.used);
        if (n == NULL || b == NULL || PyList_Append(chunks, n) < 0 ||
            PyList_Append(bytes, b) < 0) {
            Py_CLEAR(chunks);
        }
        Py_XDECREF(n);
        Py_XDECREF(b);
        _PyTraceZone_Reset(&zone);
    }
    _PyTraceZone_Fini(&zone);
    if (chunks == NULL || bytes == NULL) {
        Py_XDECREF(chunks);
        Py_XDECREF(bytes);
        return NULL;
    }
    return Py_BuildValue("{s:N,s:N,s:s}", "chunks", chunks, "bytes", bytes, "why", why);
}

/* trace_compile_run(func, args, log=None) -> (result, entered): compile the
   thread's last log or the saved log, which a loop of func's code recorded, through the backend; make
   the next run of the loop's backward jump enter the trace once and call
   func(*args) */
static PyObject *
trace_compile_run_in(_PyTraceZone *zone, PyObject *module, PyObject *args)
{
    PyObject *func, *call_args, *saved = Py_None;
    if (!PyArg_ParseTuple(args, "O!O!|O", &PyFunction_Type, &func, &PyTuple_Type, &call_args,
                          &saved)
        || saved_argument(saved) < 0)
    {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    const _PyTraceLog *log = log_argument(tstate, saved);
    PyCodeObject *code = (PyCodeObject *)PyFunction_GET_CODE(func);
    if (log == NULL || log->ncodes < 1 || log->codes[0].code != code) {
        PyErr_SetString(PyExc_ValueError, "the log is not of func's code");
        return NULL;
    }
    if (!_PyJit_IsAvailable()) {
        PyErr_SetString(PyExc_RuntimeError, "the JIT cannot run");
        return NULL;
    }
    char why[256];
    _PyTraceIR *ir = _PyTrace_CompileLog(zone, log, why, sizeof(why));
    if (ir == NULL) {
        PyErr_Format(PyExc_RuntimeError, "refused: %s", why);
        return NULL;
    }
    uint32_t jump = log->entries[log->nentries - 1].word;
    _PyCompiledTrace *trace = _PyTrace_Compile(ir, code, log->header);
    if (trace == NULL) {
        return NULL;
    }
    PyObject *result = NULL;
    _PyJitUnit *unit = _PyJit_Compile(code);
    if (unit == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "the function does not compile");
    }
    else if (_PyTrace_TestArm(trace, unit, jump) < 0) {
        PyErr_SetString(PyExc_RuntimeError, "the jump's copy cannot be armed");
    }
    else {
        result = PyObject_Call(func, call_args, NULL);
        int entered = _PyTrace_TestDisarm();
        if (result != NULL) {
            result = Py_BuildValue("(Ni)", result, entered);
        }
    }
    /* No frame runs the trace once func has returned */
    _PyCompiledTrace_Free(trace);
    return result;
}

static PyObject *
trace_compile_run(PyObject *module, PyObject *args)
{
    _PyTraceZone zone;
    _PyTraceZone_Init(&zone);
    PyObject *result = trace_compile_run_in(&zone, module, args);
    _PyTraceZone_Fini(&zone);
    return result;
}

/* trace_installed_exits(code, word) -> the exits taken from each exit of
   the trace installed at the backedge word of code, or None: a trace that
   the end of a recording compiled and installed (Python/trace_record.c) */
static PyObject *
trace_installed_exits(PyObject *module, PyObject *args)
{
    PyObject *code;
    unsigned int word;
    if (!PyArg_ParseTuple(args, "O!I", &PyCode_Type, &code, &word)) {
        return NULL;
    }
    _PyCodeExec *exec = _PyCode_GetExec((PyCodeObject *)code);
    if (exec == NULL) {
        return NULL;
    }
    _PyTraceEntry *entry = _PyTrace_Lookup(_PyInterpreterState_GET(), exec, word);
    if (entry == NULL || entry->trace == NULL) {
        Py_RETURN_NONE;
    }
    const _PyCompiledTrace *trace = (const _PyCompiledTrace *)entry->trace;
    PyObject *counts = PyList_New(trace->nexits);
    for (uint32_t e = 0; counts != NULL && e < trace->nexits; e++) {
        PyObject *n = PyLong_FromUnsignedLongLong(trace->exits[e].count);
        if (n == NULL) {
            Py_CLEAR(counts);
            break;
        }
        PyList_SET_ITEM(counts, e, n);
    }
    return counts;
}

static PyMethodDef trace_compile_methods[] = {
    {"trace_installed_exits", trace_installed_exits, METH_VARARGS},
    {"trace_template_info", trace_template_info, METH_O},
    {"trace_log_save", trace_log_save, METH_NOARGS},
    {"trace_compile_last", trace_compile_last, METH_VARARGS},
    {"trace_compile_run", trace_compile_run, METH_VARARGS},
    {"trace_compile_repeat", trace_compile_repeat, METH_VARARGS},
    {NULL},
};

#endif

int
_PyTestInternalCapi_Init_TraceCompile(PyObject *module)
{
#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)
    if (PyModule_AddFunctions(module, trace_compile_methods) < 0) {
        return -1;
    }
    SavedLog_Type = (PyTypeObject *)PyType_FromSpec(&saved_spec);
    if (SavedLog_Type == NULL
        || PyModule_AddType(module, SavedLog_Type) < 0)
    {
        return -1;
    }
#endif
    return 0;
}
