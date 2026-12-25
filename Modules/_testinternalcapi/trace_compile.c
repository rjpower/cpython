/* Hooks for Lib/test/test_trace_compile.py: templates and compilation from
   the path log (Python/trace_compile.c). */

#include "parts.h"

#include "pycore_code.h"          // _PyCode_GetExec()
#include "pycore_jit.h"           // _PyJit_Compile()
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"  // _PyRop_Arms
#include "jit_trace.h"
#include "jit_ir.h"
#include "jit_loc.h"
#include "jit_rewrite.h"
#include "jit_annot.h"
#include "jit_zone.h"

#if _Py_TRACE_RECORDING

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
        for (int i = 0; i < e->nfacts; i++) {
            const _PyTraceFact *f = &e->facts[i];
            char name[16];
            PyObject *type = f->type ? (PyObject *)f->type : Py_None;
            PyObject *item = Py_BuildValue(
                "(iissO)", k, i, _PyTrace_FactOperandName(e->arm, f->operand, name, sizeof(name)),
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
    const _PyJitIR *ir;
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
lframes_of(const _PyJitIR *ir)
{
    static const char *const kinds[] = {"root", "call"};
    PyObject *list = PyList_New(0);
    uint32_t nlframes = _PyJitIR_NLFrames(ir);
    for (uint32_t i = 0; list != NULL && i < nlframes; i++) {
        const _PyTraceLFrame *lf = _PyJitIR_LFrameAt(ir, (uint16_t)i);
        PyCodeObject *code = (PyCodeObject *)_PyJitIR_CodeAt(ir, lf->code);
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
   (_PyJitIR_Count), "opt" (_PyTraceOptStats) and "lframes" (lframes_of)}:
   compile the thread's last log, or the saved log */
static PyObject *
trace_compile_last_in(_PyJitZone *zone, PyObject *module, PyObject *args)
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
    _PyJitIR *ir = _PyTrace_CompileLogEx(zone, log, full, why, sizeof(why));
    if (ir == NULL) {
        return Py_BuildValue("{s:O,s:s,s:i}", "trace", Py_None, "why", why,
                             "instructions", 0);
    }
    dump_args a = {log, ir, full};
    PyObject *text = text_of(write_dump, &a);
    unsigned nins = _PyJitIR_NIns(ir);
    _PyTraceCounts n;
    _PyJitIR_Count(ir, &n);
    _PyTraceOptStats zero_opt = {0};
    const _PyTraceOptStats *o = _PyJitIR_Opt(ir) != NULL ? _PyJitIR_Opt(ir) : &zero_opt;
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
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *result = trace_compile_last_in(&zone, module, args);
    _PyJitZone_Fini(&zone);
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
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *chunks = PyList_New(0), *bytes = PyList_New(0);
    char why[256] = "";
    for (unsigned i = 0; chunks != NULL && bytes != NULL && i < count; i++) {
        _PyJitIR *ir = _PyTrace_CompileLog(&zone, log, why, sizeof(why));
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
        _PyJitZone_Reset(&zone);
    }
    _PyJitZone_Fini(&zone);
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
trace_compile_run_in(_PyJitZone *zone, PyObject *module, PyObject *args)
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
    _PyJitIR *ir = _PyTrace_CompileLog(zone, log, why, sizeof(why));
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
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *result = trace_compile_run_in(&zone, module, args);
    _PyJitZone_Fini(&zone);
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

static int
write_ir_dump(FILE *out, void *arg)
{
    return _PyJitIR_Write(out, (const _PyJitIR *)arg);
}

/* trace_compile_locs(full=False, log=None) -> dict inspecting the compiled
 * trace IR's JitLocTable, _PyJitIR_Write() dump, and per-instruction locs. */
static PyObject *
trace_compile_locs_in(_PyJitZone *zone, PyObject *module, PyObject *args)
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
    _PyJitIR *ir = _PyTrace_CompileLogEx(zone, log, full, why, sizeof(why));
    if (ir == NULL) {
        return Py_BuildValue("{s:O,s:s}", "locs", Py_None, "why", why);
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    PyObject *ir_text = text_of(write_ir_dump, ir);
    PyObject *ins_locs = PyList_New((Py_ssize_t)sp.n);
    if (ir_text == NULL || ins_locs == NULL) {
        Py_XDECREF(ir_text);
        Py_XDECREF(ins_locs);
        return NULL;
    }
    const JitLocTable *lt = _PyJitIR_LocTab(ir);
    for (uint32_t k = 0; k < sp.n; k++) {
        JitLocId id = _PyJitIR_InsLoc(ir, k);
        const JitLocEntry *e = _PyJitLocTable_Get(lt, id);
        const char *opname = sp.ins[k].op < _PyJIT_OP_COUNT
            ? _PyJit_Ops[sp.ins[k].op].name : "";
        const char *kind = e != NULL ? _PyJitLocKind_Name((JitLocKind)e->kind) : "none";
        int cw = (e != NULL && e->cw != JIT_LOC_NO_CW) ? (int)e->cw : -1;
        int aux = (e != NULL && e->aux != JIT_LOC_NO_AUX) ? (int)e->aux : -1;
        unsigned int parent = e != NULL ? (unsigned int)e->parent : 0u;
        unsigned int flags = e != NULL ? (unsigned int)e->flags : 0u;
        const char *cname = "";
        PyCodeObject *co = (e != NULL)
            ? (PyCodeObject *)_PyJitLocTable_Code(lt, e->code) : NULL;
        if (co != NULL) {
            PyObject *qn = co->co_qualname != NULL ? co->co_qualname : co->co_name;
            if (qn != NULL && PyUnicode_Check(qn)) {
                const char *u = PyUnicode_AsUTF8(qn);
                if (u != NULL) {
                    cname = u;
                }
                else {
                    PyErr_Clear();
                }
            }
        }
        PyObject *row = Py_BuildValue("(sIsiisII)", opname, (unsigned int)id, kind,
                                      cw, aux, cname, parent, flags);
        if (row == NULL) {
            Py_DECREF(ir_text);
            Py_DECREF(ins_locs);
            return NULL;
        }
        PyList_SET_ITEM(ins_locs, (Py_ssize_t)k, row);
    }
    unsigned int nlocs = (unsigned int)_PyJitLocTable_Count(lt);
    unsigned int ncodes = (unsigned int)_PyJitLocTable_CodeCount(lt);
    return Py_BuildValue("{s:I,s:I,s:N,s:N,s:s}",
                         "nlocs", nlocs, "ncodes", ncodes,
                         "ir_text", ir_text, "locs", ins_locs, "why", "");
}

static PyObject *
trace_compile_locs(PyObject *module, PyObject *args)
{
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *result = trace_compile_locs_in(&zone, module, args);
    _PyJitZone_Fini(&zone);
    return result;
}

typedef struct {
    int fail_prepare;
    int prepared_count;
    int committed_count;
    uint32_t close_site;
    _PyJitRef term_val;
} test_boundary_owner;

typedef struct {
    uint32_t next_close_site;
    _PyJitRef next_term_val;
} test_boundary_prepared;

static int
test_boundary_prepare(const void *owner_v, const JitRemap *remap,
                      void **out_prepared)
{
    const test_boundary_owner *owner = (const test_boundary_owner *)owner_v;
    if (owner->fail_prepare) {
        return -1;
    }
    test_boundary_prepared *prep = PyMem_RawMalloc(sizeof(*prep));
    if (prep == NULL) {
        return -1;
    }
    prep->next_close_site = _PyJitRemap_Position(remap, owner->close_site);
    prep->next_term_val = _PyJitRemap_Value(remap, owner->term_val);
    *out_prepared = prep;
    return 0;
}

static void
test_boundary_commit(void *owner_v, void *prepared_v)
{
    test_boundary_owner *owner = (test_boundary_owner *)owner_v;
    test_boundary_prepared *prep = (test_boundary_prepared *)prepared_v;
    owner->close_site = prep->next_close_site;
    owner->term_val = prep->next_term_val;
    owner->committed_count++;
    PyMem_RawFree(prep);
}

/* jit_test_loc_table(code_a, code_b) -> dict exercising JitLocTable/Cursor
 * beyond the old 2048-entry / 512-template bit-packing limits. */
static PyObject *
jit_test_loc_table(PyObject *module, PyObject *args)
{
    PyObject *code_a, *code_b;
    if (!PyArg_ParseTuple(args, "O!O!", &PyCode_Type, &code_a, &PyCode_Type, &code_b)) {
        return NULL;
    }
    _PyJitZone zone;
    _PyJitZone_Init(&zone);

    /* 1. Exceed old 2,048-entry and 512-template ceilings + dedup + macros flag. */
    JitLocTable *tab = _PyJitLocTable_New(&zone, code_a, 0);
    if (tab == NULL) {
        _PyJitZone_Fini(&zone);
        return PyErr_NoMemory();
    }
    JitLocCursor cur;
    _PyJitLocCursor_Init(&cur, tab, 0, 0);
    for (uint32_t i = 0; i < 3000; i++) {
        _PyJitLoc_SetEntry(&cur, i, i, (uint16_t)(i % 700));
        JitLocId id1 = _PyJitLoc_Id(&cur);
        JitLocId id2 = _PyJitLoc_Id(&cur);
        if (id1 == JIT_LOC_NONE || id1 != id2) {
            _PyJitZone_Fini(&zone);
            PyErr_SetString(PyExc_AssertionError, "cursor dedup failed");
            return NULL;
        }
        /* macros=0: SetMacro must be a no-op and not append a new entry. */
        uint32_t n_before = _PyJitLocTable_Count(tab);
        _PyJitLoc_SetMacro(&cur, (uint16_t)(i % 700), 42);
        if (_PyJitLoc_Id(&cur) != id1 || _PyJitLocTable_Count(tab) != n_before) {
            _PyJitZone_Fini(&zone);
            PyErr_SetString(PyExc_AssertionError, "macros=0 recorded sub-word macro");
            return NULL;
        }
    }
    uint32_t high_n = _PyJitLocTable_Count(tab);
    const JitLocEntry *last = _PyJitLocTable_Get(tab, (JitLocId)(high_n - 1));
    if (last == NULL || last->aux != 2999 || last->tpl != (2999 % 700)) {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "high entry/template mismatch");
        return NULL;
    }

    /* 2. Inline stack + macros=1 + Derive(HOISTED/CLONED) + EmitLike. */
    JitLocTable *mtab = _PyJitLocTable_New(&zone, code_a, 1);
    uint16_t code_b_idx = _PyJitLocTable_AddCode(mtab, code_b);
    JitLocCursor mcur;
    _PyJitLocCursor_Init(&mcur, mtab, 0, 10);
    JitLocId caller_id = _PyJitLoc_Id(&mcur);
    JitLocScope inl = _PyJitLoc_PushInline(&mcur, code_b_idx, 3);
    _PyJitLoc_SetMacro(&mcur, 600, 7);
    JitLocId callee_id = _PyJitLoc_Id(&mcur);
    const JitLocEntry *ce = _PyJitLocTable_Get(mtab, callee_id);
    if (ce == NULL || ce->parent != caller_id || ce->code != code_b_idx ||
        ce->cw != 3 || ce->tpl != 600 || ce->macro != 7)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "PushInline/SetMacro mismatch");
        return NULL;
    }
    JitLocId hoisted = _PyJitLoc_Derive(mtab, callee_id, JIT_LOC_F_HOISTED);
    JitLocId hoisted2 = _PyJitLoc_Derive(mtab, hoisted, JIT_LOC_F_HOISTED);
    const JitLocEntry *he = _PyJitLocTable_Get(mtab, hoisted);
    if (he == NULL || hoisted2 != hoisted ||
        he->parent != caller_id || (he->flags & JIT_LOC_F_HOISTED) == 0)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "Derive(HOISTED) failed");
        return NULL;
    }
    _PyJitLoc_Leave(&mcur, inl);
    if (_PyJitLoc_Id(&mcur) != caller_id) {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "Leave did not restore caller loc");
        return NULL;
    }

    _PyJitZone_Fini(&zone);
    return Py_BuildValue("{s:I,s:I,s:I,s:I}",
                         "high_n", (unsigned int)high_n,
                         "caller_id", (unsigned int)caller_id,
                         "callee_id", (unsigned int)callee_id,
                         "hoisted_id", (unsigned int)hoisted);
}

/* jit_test_ir_rewrite(code) -> dict exercising JitRewriter, JitBoundaryOps,
 * _PyJitIR_CompactInPlace, and _PyJitIR_Split invariants. */
static PyObject *
jit_test_ir_rewrite(PyObject *module, PyObject *args)
{
    PyObject *code;
    if (!PyArg_ParseTuple(args, "O!", &PyCode_Type, &code)) {
        return NULL;
    }
    _PyJitZone zone;
    _PyJitZone_Init(&zone);

    JitLocTable *lt = _PyJitLocTable_New(&zone, code, 0);
    _PyJitIR *ir = _PyJitIR_New(&zone, 0);
    if (lt == NULL || ir == NULL) {
        _PyJitZone_Fini(&zone);
        return PyErr_NoMemory();
    }
    _PyJitIR_SetLocTab(ir, lt);
    JitLocCursor cur;
    _PyJitLocCursor_Init(&cur, lt, 0, 0);
    JitLocId locs[5];
    for (uint32_t i = 0; i < 5; i++) {
        _PyJitLoc_SetWord(&cur, i + 1);
        locs[i] = _PyJitLoc_Id(&cur);
    }

    _PyJitIns c_proto = {
        .op = _PyJIT_OP_core_Const, .rep = _PyJIT_REP_I64, .own = _PyJIT_OWN_NONE,
        .nargs = 0, .snap = _PyJIT_NO_SNAP, .keeper = _PyJIT_NO_REF, .imm = 10,
    };
    _PyJitIns add_proto = {
        .op = _PyJIT_OP_arith_Add, .rep = _PyJIT_REP_I64, .own = _PyJIT_OWN_NONE,
        .nargs = 2, .snap = _PyJIT_NO_SNAP, .keeper = _PyJIT_NO_REF,
    };
    _PyJitIR_SetCurLoc(ir, locs[0]);
    _PyJitRef r0 = _PyJitIR_Emit(ir, &c_proto, NULL);
    _PyJitIR_SetCurLoc(ir, locs[1]);
    _PyJitRef r1 = _PyJitIR_Emit(ir, &c_proto, NULL);
    _PyJitIR_SetCurLoc(ir, locs[2]);
    _PyJitRef a2[2] = {r0, r1};
    _PyJitRef r2 = _PyJitIR_Emit(ir, &add_proto, a2);
    _PyJitIR_SetCurLoc(ir, locs[3]);
    c_proto.imm = 99;
    _PyJitRef r3 = _PyJitIR_Emit(ir, &c_proto, NULL);
    (void)r3;
    _PyJitIR_SetCurLoc(ir, locs[4]);
    _PyJitRef a4[2] = {r2, r0};
    _PyJitRef r4 = _PyJitIR_Emit(ir, &add_proto, a4);
    (void)r4;

    /* 1. JitRewriter (JIT_RW_REBUILD): CSE alias r1 -> r0, verify values[] vs
     *    positions[] separation! */
    JitBoundaryOps bops = {
        .visit_roots = NULL,
        .prepare_remap = test_boundary_prepare,
        .commit_remap = test_boundary_commit,
        .abort_remap = NULL,
    };
    test_boundary_owner owner = {.fail_prepare = 1, .close_site = 1, .term_val = 4};
    _PyJitIR *committed = ir;
    JitRwHost host = {
        .boundary = &bops,
        .boundary_ctx = &owner,
        .zone = &zone,
        .target_ir = &committed,
    };
    JitRewriter *rw = _PyJitRw_Begin(ir, JIT_RW_REBUILD, &host);
    if (rw == NULL) {
        _PyJitZone_Fini(&zone);
        return PyErr_NoMemory();
    }
    _PyJitRef n0 = _PyJitRw_Clone(rw, 0);
    _PyJitRw_Alias(rw, 1, n0);
    _PyJitRef n2 = _PyJitRw_Clone(rw, 2);
    _PyJitRef n4 = _PyJitRw_Clone(rw, 4);
    const JitRemap *rw_map = _PyJitRw_Remap(rw);
    if (n0 != 0 || n2 != 1 || n4 != 2 ||
        rw_map->values[1] != 0 || rw_map->positions[1] != JIT_POS_ERASED ||
        rw_map->positions[3] != JIT_POS_ERASED ||
        rw_map->positions[2] != 1 || rw_map->positions[4] != 2)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "JitRewriter value vs position map mismatch");
        return NULL;
    }

    /* 2. Two-phase JitBoundaryOps atomicity: failing prepare must not touch owner/out_ir. */
    JitChange ch1 = _PyJitRw_Commit(rw);
    if (!(ch1 & JIT_CHANGE_ERROR) ||
        committed != ir || owner.committed_count != 0 || owner.term_val != 4)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "failed prepare_remap mutated state");
        return NULL;
    }
    owner.fail_prepare = 0;
    JitChange ch2 = _PyJitRw_Commit(rw);
    if ((ch2 & JIT_CHANGE_ERROR) ||
        committed == ir || owner.committed_count != 1 ||
        owner.close_site != JIT_POS_ERASED || owner.term_val != 2)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "commit_remap did not apply atomically");
        return NULL;
    }
    JitInsSpan csp = _PyJitIR_Span(committed);
    if (csp.n != 3 ||
        _PyJitIR_InsLoc(committed, 0) != locs[0] ||
        _PyJitIR_InsLoc(committed, 1) != locs[2] ||
        _PyJitIR_InsLoc(committed, 2) != locs[4] ||
        _PyJitSpan_Operands(csp, &csp.ins[1])[1] != 0)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "committed IR locs or remapped args mismatch");
        return NULL;
    }

    /* 3. CompactInPlaceWithBoundary: atomic fail then lockstep ins[] + locs[] compact. */
    uint8_t dead[5] = {0, 0, 0, 1, 0};
    test_boundary_owner cowner = {.fail_prepare = 1, .close_site = 4, .term_val = 4};
    JitRemap cremap = {0};
    if (_PyJitIR_CompactInPlaceWithBoundary(ir, dead, &bops, &cowner, &cremap) == 0 ||
        _PyJitIR_NIns(ir) != 5 || _PyJitIR_InsLoc(ir, 4) != locs[4] ||
        cowner.committed_count != 0)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "CompactInPlace failed prepare mutated IR");
        return NULL;
    }
    cowner.fail_prepare = 0;
    if (_PyJitIR_CompactInPlaceWithBoundary(ir, dead, &bops, &cowner, &cremap) < 0 ||
        _PyJitIR_NIns(ir) != 4 || _PyJitIR_InsLoc(ir, 0) != locs[0] ||
        _PyJitIR_InsLoc(ir, 1) != locs[1] || _PyJitIR_InsLoc(ir, 2) != locs[2] ||
        _PyJitIR_InsLoc(ir, 3) != locs[4] ||
        cremap.positions[3] != JIT_POS_ERASED || cremap.positions[4] != 3 ||
        cowner.close_site != 3 || cowner.term_val != 3)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "CompactInPlace locs/remap mismatch");
        return NULL;
    }

    /* 4. _PyJitIR_Split: reject cross-split ref, succeed on clean split preserving locs[]. */
    _PyJitIR *bad_head = NULL, *bad_tail = NULL;
    if (_PyJitIR_Split(&zone, ir, 2, &bad_head, &bad_tail, NULL) == 0) {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "Split accepted cross-boundary ref");
        return NULL;
    }
    _PyJitIR *sir = _PyJitIR_New(&zone, 0);
    _PyJitIR_SetLocTab(sir, lt);
    _PyJitIR_SetCurLoc(sir, locs[0]);
    (void)_PyJitIR_Emit(sir, &c_proto, NULL);
    _PyJitIR_SetCurLoc(sir, locs[1]);
    (void)_PyJitIR_Emit(sir, &c_proto, NULL);
    _PyJitIR_SetCurLoc(sir, locs[2]);
    _PyJitRef s2 = _PyJitIR_Emit(sir, &c_proto, NULL);
    _PyJitIR_SetCurLoc(sir, locs[3]);
    _PyJitRef sargs[2] = {s2, s2};
    (void)_PyJitIR_Emit(sir, &add_proto, sargs);
    _PyJitIR *head = NULL, *tail = NULL;
    JitRemap sremap = {0};
    if (_PyJitIR_Split(&zone, sir, 2, &head, &tail, &sremap) < 0) {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "Split failed unexpectedly");
        return NULL;
    }
    JitInsSpan hsp = _PyJitIR_Span(head);
    JitInsSpan tsp = _PyJitIR_Span(tail);
    if (hsp.n != 2 || tsp.n != 2 ||
        _PyJitIR_InsLoc(head, 0) != locs[0] || _PyJitIR_InsLoc(head, 1) != locs[1] ||
        _PyJitIR_InsLoc(tail, 0) != locs[2] || _PyJitIR_InsLoc(tail, 1) != locs[3] ||
        _PyJitSpan_Operands(tsp, &tsp.ins[1])[0] != 0 ||
        sremap.positions[0] != JIT_POS_ERASED || sremap.positions[2] != 0 ||
        sremap.positions[3] != 1)
    {
        _PyJitZone_Fini(&zone);
        PyErr_SetString(PyExc_AssertionError, "Split head/tail locs or remap mismatch");
        return NULL;
    }

    unsigned int copy_nins = _PyJitIR_NIns(committed);
    unsigned int compact_nins = _PyJitIR_NIns(ir);
    _PyJitZone_Fini(&zone);
    return Py_BuildValue("{s:O,s:I,s:I}",
                         "ok", Py_True,
                         "copy_nins", copy_nins,
                         "compact_nins", compact_nins);
}

static PyMethodDef trace_compile_methods[] = {
    {"trace_installed_exits", trace_installed_exits, METH_VARARGS},
    {"trace_template_info", trace_template_info, METH_O},
    {"trace_log_save", trace_log_save, METH_NOARGS},
    {"trace_compile_last", trace_compile_last, METH_VARARGS},
    {"trace_compile_locs", trace_compile_locs, METH_VARARGS},
    {"trace_compile_run", trace_compile_run, METH_VARARGS},
    {"trace_compile_repeat", trace_compile_repeat, METH_VARARGS},
    {"jit_test_loc_table", jit_test_loc_table, METH_VARARGS},
    {"jit_test_ir_rewrite", jit_test_ir_rewrite, METH_VARARGS},
    {NULL},
};

#endif

int
_PyTestInternalCapi_Init_TraceCompile(PyObject *module)
{
#if _Py_TRACE_RECORDING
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
