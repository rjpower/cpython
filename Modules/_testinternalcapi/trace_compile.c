/* Hooks for Lib/test/test_trace_compile.py: templates and compilation from
   the path log (Python/trace_compile.c). */

#include "parts.h"

#include "pycore_code.h"          // _PyCode_GetExec()
#include "pycore_jit.h"           // _PyJit_Compile()
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"  // _PyRop_Arms
#include "pycore_trace.h"
#include "pycore_trace_ir.h"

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

/* trace_compile_last(full=False) -> {"trace": the dump or None, "why": the
   cause of a refusal, "instructions": the count, and for a trace "counts"
   (_PyTraceIR_Count) and "opt" (_PyTraceOptStats)}: compile the thread's
   last log */
static PyObject *
trace_compile_last(PyObject *module, PyObject *args)
{
    int full = 0;
    if (!PyArg_ParseTuple(args, "|p", &full)) {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    const _PyTraceLog *log = _PyTrace_LastLog(tstate);
    if (log == NULL) {
        Py_RETURN_NONE;
    }
    char why[256];
    _PyTraceIR *ir = _PyTrace_CompileLog(tstate, log, why, sizeof(why));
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
    PyObject *opt = Py_BuildValue(
        "{s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I}", "loads_cse", o->loads_cse,
        "loads_forwarded", o->loads_forwarded, "guards_elided", o->guards_elided,
        "dups", o->dups, "closes", o->closes, "pairs", o->pairs, "dead", o->dead,
        "dead_loads", o->dead_loads, "snaps_shared", o->snaps_shared);
    _PyTraceIR_Free(ir);
    if (text == NULL || counts == NULL || opt == NULL) {
        Py_XDECREF(text);
        Py_XDECREF(counts);
        Py_XDECREF(opt);
        return NULL;
    }
    return Py_BuildValue("{s:N,s:s,s:I,s:N,s:N}", "trace", text, "why", "", "instructions",
                         nins, "counts", counts, "opt", opt);
}

/* trace_compile_run(func, args) -> (result, entered): compile the thread's
   last log, which a loop of func's code recorded, through the backend; make
   the next run of the loop's backward jump enter the trace once and call
   func(*args) */
static PyObject *
trace_compile_run(PyObject *module, PyObject *args)
{
    PyObject *func, *call_args;
    if (!PyArg_ParseTuple(args, "O!O!", &PyFunction_Type, &func, &PyTuple_Type, &call_args)) {
        return NULL;
    }
    PyThreadState *tstate = PyThreadState_Get();
    const _PyTraceLog *log = _PyTrace_LastLog(tstate);
    PyCodeObject *code = (PyCodeObject *)PyFunction_GET_CODE(func);
    if (log == NULL || log->ncodes < 1 || log->codes[0].code != code) {
        PyErr_SetString(PyExc_ValueError, "the last log is not of func's code");
        return NULL;
    }
    if (!_PyJit_IsAvailable()) {
        PyErr_SetString(PyExc_RuntimeError, "the JIT cannot run");
        return NULL;
    }
    char why[256];
    _PyTraceIR *ir = _PyTrace_CompileLog(tstate, log, why, sizeof(why));
    if (ir == NULL) {
        PyErr_Format(PyExc_RuntimeError, "refused: %s", why);
        return NULL;
    }
    uint32_t jump = log->entries[log->nentries - 1].word;
    _PyCompiledTrace *trace = _PyTrace_Compile(ir, code, log->header);
    _PyTraceIR_Free(ir);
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
    {"trace_compile_last", trace_compile_last, METH_VARARGS},
    {"trace_compile_run", trace_compile_run, METH_VARARGS},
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
#endif
    return 0;
}
