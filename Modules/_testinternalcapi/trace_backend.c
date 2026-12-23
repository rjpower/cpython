/* Hooks for Lib/test/test_trace_backend.py: the trace IR, its verifier and
   the backend (Python/trace_ir.c, Python/trace_backend.c, Python/trace_alloc.c,
   Python/trace_x64.c, Python/trace_exit.c).

   A trace is given as a list of instructions and a list of snapshots, each a
   dict:

     instruction: {"op": "arith.Add", "args": (0, 1), "imm": 0, "snap": -1,
                   "field": "List.items", "rep": "word", "kind": "int",
                   "own": "owned", "keeper": 2}
     snapshot:    {"kind": "before" | "at" | "raise", "word": 7,
                   "raise_entry": 0, "homes": ((slot, value[, frame[, restore]]), ...),
                   "releases": (value, ...),
                   "frames": ((pointer, code, word), ...),
                   "cont": (arm, block, op)}

   A snapshot without "frames" in a trace of frames has one, the root's,
   whose pointer is the trace's trace.Frame (none if it has no trace.Frame).
   A frame's logical frame is its code's under the frame before it, which
   waits for it at its word (the root's has none).
   A home's restore action ("keep", "store", "dup", "int", "index", "bool",
   "double") is its value's (_PyJitIR_RestoreOf) unless it names one.

   A snapshot with "cont" is a continuation that runs the named arm's
   template from the start of op of block (_PyTRACE_CONT_AT, no values).

   Every key but "op" may be left out.  An entry {"elide": cond, "want": 1}
   in the instructions records a guard that cond is want, removed before
   the next instruction (_PyJitIR_Elide).  The optimizer's hooks
   (_testinternalcapi/trace_opt.c) build traces the same way
   (_PyTestCapi_TraceBuild). */

#include "parts.h"

#include "pycore_code.h"            // _PyCode_GetExec()
#include "pycore_jit.h"
#include "pycore_jit_memory.h"
#include "pycore_rop_metadata.h"    // _PyRop_Arms
#include "jit_trace.h"
#include "jit_simplify.h"  // _PyJitFold_CallRow()
#include "jit_target.h"    // _PyJitAbi_Classify()
#include "jit_zone.h"
#include "pycore_value.h"           // PyValue_AsObject()

#ifdef _PY_JIT_SUPPORTED

static int
name_index(PyObject *value, const char *const *names, const char *what)
{
    const char *s = PyUnicode_AsUTF8(value);
    if (s == NULL) {
        return -1;
    }
    for (int i = 0; names[i] != NULL; i++) {
        if (strcmp(names[i], s) == 0) {
            return i;
        }
    }
    PyErr_Format(PyExc_ValueError, "unknown %s %R", what, value);
    return -1;
}

const char *const _PyTestCapi_TraceReps[] = {
    "none", "word", "ptr", "i64", "bool", "scaled", "size", "f64", NULL};
const char *const _PyTestCapi_TraceOwns[] = {
    "none", "owned", "borrowed", "uncounted", NULL};
const char *const _PyTestCapi_TraceSnaps[] = {"before", "at", "raise", NULL};
/* _PyJitRestore's names; a home given none takes its value's */
const char *const _PyTestCapi_TraceRestores[] = {
    "keep", "store", "dup", "int", "index", "bool", "double", NULL};
#define RESTORE_OF_VALUE 0xFF
#define REPS _PyTestCapi_TraceReps
#define OWNS _PyTestCapi_TraceOwns
#define SNAPS _PyTestCapi_TraceSnaps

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

/* item key of dict d as a C long, or dflt when absent */
static int
dict_long(PyObject *d, const char *key, long dflt, long *out)
{
    PyObject *v;
    if (PyDict_GetItemStringRef(d, key, &v) < 0) {
        return -1;
    }
    if (v == NULL) {
        *out = dflt;
        return 0;
    }
    *out = PyLong_AsLong(v);
    Py_DECREF(v);
    return *out == -1 && PyErr_Occurred() ? -1 : 0;
}

static int
dict_name(PyObject *d, const char *key, const char *const *names, int dflt, int *out)
{
    PyObject *v;
    if (PyDict_GetItemStringRef(d, key, &v) < 0) {
        return -1;
    }
    if (v == NULL) {
        *out = dflt;
        return 0;
    }
    *out = name_index(v, names, key);
    Py_DECREF(v);
    return *out < 0 ? -1 : 0;
}

/* A sequence of ints as refs, at most cap of them */
static Py_ssize_t
refs_of(PyObject *seq, _PyJitRef *refs, Py_ssize_t cap)
{
    Py_ssize_t n = PySequence_Size(seq);
    if (n < 0) {
        return -1;
    }
    if (n > cap) {
        PyErr_SetString(PyExc_ValueError, "too many values");
        return -1;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject *item = PySequence_GetItem(seq, i);
        if (item == NULL) {
            return -1;
        }
        long v = PyLong_AsLong(item);
        Py_DECREF(item);
        if (v == -1 && PyErr_Occurred()) {
            return -1;
        }
        refs[i] = (_PyJitRef)v;
    }
    return n;
}

/* The logical frame of code under caller (_PyTRACE_NO_LFRAME: the root's),
 * which waits for it at call_word: an equal one the trace has, else a new
 * one */
static int
lframe_of(_PyJitIR *ir, uint16_t code, uint16_t caller, uint32_t call_word)
{
    for (uint32_t i = 0; i < ir->nlframes; i++) {
        const _PyTraceLFrame *lf = &ir->lframes[i];
        if (lf->code == code && lf->caller == caller && lf->call_word == call_word) {
            return (int)i;
        }
    }
    int root = caller == _PyTRACE_NO_LFRAME;
    return _PyJitIR_LFrame(ir, &(_PyTraceLFrame){
        .code = code, .caller = caller,
        .kind = root ? _PyTRACE_LFRAME_ROOT : _PyTRACE_LFRAME_CALL, .budget = !root,
        .exc = _PyTRACE_EXC_THREAD, .call_word = call_word});
}

static int
add_snapshot(_PyJitIR *ir, PyObject *d)
{
    int kind;
    long word, raise_entry;
    if (dict_name(d, "kind", SNAPS, _PyJIT_SNAP_BEFORE, &kind) < 0 ||
        dict_long(d, "word", 0, &word) < 0 ||
        dict_long(d, "raise_entry", 0, &raise_entry) < 0) {
        return -1;
    }
    _PyJitSnapFrame frames[_PyTrace_MAX_DEPTH + 1];
    _PyJitHome homes[256];
    _PyJitRef releases[256];
    Py_ssize_t nframes = 0, nhomes = 0, nreleases = 0;
    PyObject *v;
    if (PyDict_GetItemStringRef(d, "frames", &v) < 0) {
        return -1;
    }
    if (v != NULL) {
        nframes = PySequence_Size(v);
        if (nframes < 0 || nframes > (Py_ssize_t)Py_ARRAY_LENGTH(frames)) {
            Py_DECREF(v);
            if (!PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError, "too many frames");
            }
            return -1;
        }
        for (Py_ssize_t i = 0; i < nframes; i++) {
            int pointer, code;
            unsigned int fword;
            PyObject *f = PySequence_GetItem(v, i);
            if (f == NULL || !PyArg_ParseTuple(f, "iiI", &pointer, &code, &fword)) {
                Py_XDECREF(f);
                Py_DECREF(v);
                return -1;
            }
            Py_DECREF(f);
            int lframe = lframe_of(ir, (uint16_t)code,
                                   i ? frames[i - 1].lframe : _PyTRACE_NO_LFRAME,
                                   i ? frames[i - 1].word : 0);
            if (lframe < 0) {
                Py_DECREF(v);
                return -1;
            }
            frames[i] = (_PyJitSnapFrame){(_PyJitRef)pointer, (uint16_t)lframe, fword};
        }
        Py_DECREF(v);
    }
    else if (!ir->kernel) {
        /* The root's, whose pointer the build sets */
        int lframe = lframe_of(ir, 0, _PyTRACE_NO_LFRAME, 0);
        if (lframe < 0) {
            return -1;
        }
        frames[nframes++] = (_PyJitSnapFrame){_PyJIT_NO_REF, (uint16_t)lframe,
                                                (uint32_t)word};
    }
    if (PyDict_GetItemStringRef(d, "homes", &v) < 0) {
        return -1;
    }
    if (v != NULL) {
        nhomes = PySequence_Size(v);
        if (nhomes < 0 || nhomes > (Py_ssize_t)Py_ARRAY_LENGTH(homes)) {
            Py_DECREF(v);
            if (!PyErr_Occurred()) {
                PyErr_SetString(PyExc_ValueError, "too many homes");
            }
            return -1;
        }
        for (Py_ssize_t i = 0; i < nhomes; i++) {
            int slot, value, frame = 0, restore = RESTORE_OF_VALUE;
            PyObject *pair = PySequence_GetItem(v, i), *name = NULL;
            if (pair == NULL || !PyArg_ParseTuple(pair, "ii|iO", &slot, &value, &frame, &name) ||
                (name != NULL &&
                 (restore = name_index(name, _PyTestCapi_TraceRestores, "restore")) < 0)) {
                Py_XDECREF(pair);
                Py_DECREF(v);
                return -1;
            }
            Py_DECREF(pair);
            homes[i] = (_PyJitHome){.slot = (uint16_t)slot, .frame = (uint8_t)frame,
                                      .restore = (uint8_t)restore,
                                      .value = (_PyJitRef)value};
        }
        Py_DECREF(v);
    }
    if (PyDict_GetItemStringRef(d, "releases", &v) < 0) {
        return -1;
    }
    if (v != NULL) {
        nreleases = refs_of(v, releases, Py_ARRAY_LENGTH(releases));
        Py_DECREF(v);
        if (nreleases < 0) {
            return -1;
        }
    }
    uint16_t snap = _PyJitIR_Snapshot(ir, (_PyJitSnapKind)kind, (uint32_t)word,
                                        (uint32_t)raise_entry, frames, (uint32_t)nframes,
                                        homes, (uint32_t)nhomes, releases,
                                        (uint32_t)nreleases);
    if (ir->error) {
        return -1;
    }
    /* A continuation from the start of an op of the word's template */
    if (PyDict_GetItemStringRef(d, "cont", &v) < 0) {
        return -1;
    }
    if (v != NULL) {
        PyObject *arm;
        int block, op;
        int ok = PyArg_ParseTuple(v, "Oii", &arm, &block, &op);
        int handler = ok ? handler_named(arm) : -1;
        Py_DECREF(v);
        if (handler < 0) {
            return -1;
        }
        _PyTraceCont cont = {.handler = (uint16_t)handler, .block = (uint16_t)block,
                             .op = (uint16_t)op, .start = _PyTRACE_CONT_AT,
                             .payload = _PyJIT_NO_REF};
        if (_PyJitIR_Continue(ir, snap, &cont, NULL, 0) < 0) {
            return -1;
        }
    }
    return 0;
}

static int
add_instruction(_PyJitIR *ir, PyObject *d)
{
    PyObject *v;
    long cond, want;
    if (dict_long(d, "elide", -1, &cond) < 0 || dict_long(d, "want", 1, &want) < 0) {
        return -1;
    }
    if (cond >= 0) {
        return _PyJitIR_Elide(ir, (_PyJitRef)cond, (int)want);
    }
    if (PyDict_GetItemStringRef(d, "op", &v) <= 0) {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_KeyError, "op");
        }
        return -1;
    }
    const char *name = PyUnicode_AsUTF8(v);
    int op = name == NULL ? -1 : _PyTrace_OpNamed(name);
    if (op < 0) {
        if (!PyErr_Occurred()) {
            PyErr_Format(PyExc_ValueError, "no trace op %R", v);
        }
        Py_DECREF(v);
        return -1;
    }
    Py_DECREF(v);
    _PyJitIns ins = {.op = (uint16_t)op, .snap = _PyJIT_NO_SNAP,
                       .keeper = _PyJIT_NO_REF};
    long snap, keeper;
    int rep, own;
    PyObject *imm;
    if (dict_long(d, "snap", -1, &snap) < 0 || dict_long(d, "keeper", -1, &keeper) < 0 ||
        dict_name(d, "rep", REPS, 0, &rep) < 0 || dict_name(d, "own", OWNS, 0, &own) < 0) {
        return -1;
    }
    if (PyDict_GetItemStringRef(d, "imm", &imm) < 0) {
        return -1;
    }
    if (imm != NULL) {
        /* An int, or a float for a double constant */
        if (PyFloat_Check(imm)) {
            double dv = PyFloat_AS_DOUBLE(imm);
            memcpy(&ins.imm, &dv, sizeof(dv));
        }
        else {
            ins.imm = (int64_t)PyLong_AsUnsignedLongLongMask(imm);
            if (PyErr_Occurred()) {
                PyErr_Clear();
                ins.imm = PyLong_AsLongLong(imm);
            }
        }
        Py_DECREF(imm);
        if (PyErr_Occurred()) {
            return -1;
        }
    }
    if (snap >= 0) {
        ins.snap = (uint16_t)snap;
    }
    if (keeper >= 0) {
        ins.keeper = (_PyJitRef)keeper;
    }
    ins.rep = (uint8_t)rep;
    ins.own = (uint8_t)own;
    if (PyDict_GetItemStringRef(d, "field", &v) < 0) {
        return -1;
    }
    if (v != NULL) {
        const char *fname = PyUnicode_AsUTF8(v);
        int field = fname == NULL ? -1 : _PyTrace_FieldNamed(fname);
        if (field < 0) {
            if (!PyErr_Occurred()) {
                PyErr_Format(PyExc_ValueError, "no field %R", v);
            }
            Py_DECREF(v);
            return -1;
        }
        Py_DECREF(v);
        ins.field = (uint16_t)field;
    }
    else if (ins.op == _PyJIT_OP_frame_LoadSlot ||
             ins.op == _PyJIT_OP_frame_WriteSlot) {
        ins.field = _PyJIT_FIELD_Frame_slots;
    }
    _PyJitRef args[16];
    Py_ssize_t nargs = 0;
    if (PyDict_GetItemStringRef(d, "args", &v) < 0) {
        return -1;
    }
    if (v != NULL) {
        nargs = refs_of(v, args, Py_ARRAY_LENGTH(args));
        Py_DECREF(v);
        if (nargs < 0) {
            return -1;
        }
    }
    ins.nargs = (uint8_t)nargs;
    _PyJitIR_Emit(ir, &ins, args);
    return ir->error ? -1 : 0;
}

_PyJitIR *
_PyTestCapi_TraceBuild(_PyJitZone *zone, PyObject *instructions, PyObject *snapshots,
                       int kernel)
{
    _PyJitIR *ir = _PyJitIR_New(zone, kernel);
    if (ir == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    ir->unchecked = 1;
    PyObject *items[2] = {snapshots, instructions};
    for (int part = 0; part < 2; part++) {
        Py_ssize_t n = PySequence_Size(items[part]);
        if (n < 0) {
            goto fail;
        }
        for (Py_ssize_t i = 0; i < n; i++) {
            PyObject *d = PySequence_GetItem(items[part], i);
            if (d == NULL) {
                goto fail;
            }
            int rc = part == 0 ? add_snapshot(ir, d) : add_instruction(ir, d);
            Py_DECREF(d);
            if (rc < 0) {
                if (!PyErr_Occurred()) {
                    PyErr_SetString(PyExc_ValueError, "the trace does not build");
                }
                goto fail;
            }
        }
    }
    /* What the snapshots name, now that the instructions are built: the
     * root's pointer, and each home's action */
    _PyJitRef root = _PyJIT_NO_REF;
    for (uint32_t k = 0; k < ir->nins && root == _PyJIT_NO_REF; k++) {
        if (ir->ins[k].op == _PyJIT_OP_core_Frame) {
            root = (_PyJitRef)k;
        }
    }
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        _PyJitSnap *s = &ir->snaps[i];
        if (s->nframes > 0 && ir->frames[s->frames].frame == _PyJIT_NO_REF) {
            if (root == _PyJIT_NO_REF) {
                s->nframes = 0;
            }
            else {
                ir->frames[s->frames].frame = root;
            }
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            _PyJitHome *home = &ir->homes[s->homes + h];
            if (home->restore == RESTORE_OF_VALUE) {
                home->restore = home->value < ir->nins ? _PyJitIR_RestoreOf(ir, home->value)
                                                       : _PyJIT_RESTORE_STORE;
            }
        }
    }
    return ir;
fail:
    return NULL;
}

/* trace_verify(instructions, snapshots, kernel) -> None, or the verifier's
   message; the checks behind the passes run in every build */
/* trace_verify(instructions, snapshots, kernel, codes=()) -> None or the
   verifier's message; codes: the trace's codes, the root's first */
/* Append the code objects of seq to ir->codes, which borrows them: the
   caller's sequence holds them while the IR lives, and a compiled trace
   holds the codes it inlines */
static int
add_codes(_PyJitIR *ir, PyObject *seq)
{
    Py_ssize_t n = PySequence_Size(seq);
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject *c = PySequence_GetItem(seq, i);
        int ok = c != NULL && PyCode_Check(c) &&
                 _PyCode_GetExec((PyCodeObject *)c) != NULL && _PyJitIR_Code(ir, c) >= 0;
        if (!ok && c != NULL && !PyErr_Occurred()) {
            PyErr_SetString(PyExc_TypeError, "expected code objects");
        }
        Py_XDECREF(c);
        if (!ok) {
            return -1;
        }
    }
    return n < 0 ? -1 : 0;
}

static PyObject *
trace_verify_in(_PyJitZone *zone, PyObject *module, PyObject *args)
{
    PyObject *instructions, *snapshots, *codes = NULL;
    int kernel;
    if (!PyArg_ParseTuple(args, "OOp|O", &instructions, &snapshots, &kernel, &codes)) {
        return NULL;
    }
    _PyJitIR *ir = _PyTestCapi_TraceBuild(zone, instructions, snapshots, kernel);
    if (ir == NULL) {
        return NULL;
    }
    if (codes != NULL && add_codes(ir, codes) < 0) {
        return NULL;
    }
    char msg[256];
    int rc = _PyJitIR_Verify(ir, msg, sizeof(msg));
    if (rc == 0) {
        rc = _PyJitIR_VerifyPasses(ir, msg, sizeof(msg));
    }
    if (rc == 0) {
        Py_RETURN_NONE;
    }
    return PyUnicode_FromString(msg);
}

static PyObject *
trace_verify(PyObject *module, PyObject *args)
{
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *result = trace_verify_in(&zone, module, args);
    _PyJitZone_Fini(&zone);
    return result;
}

#define CAPSULE "_PyCompiledTrace"

static void
free_capsule(PyObject *capsule)
{
    _PyCompiledTrace_Free(PyCapsule_GetPointer(capsule, CAPSULE));
}

/* trace_compile(instructions, snapshots, code=None, anchor=0, inlined=())
   -> trace: a kernel when code is None, else a trace of code's frames;
   inlined lists the codes of its callee frames, which a snapshot's frame
   names as 1, 2, ... (code is 0) */
static PyObject *
trace_compile_in(_PyJitZone *zone, PyObject *module, PyObject *args)
{
    PyObject *instructions, *snapshots, *code = Py_None, *inlined = NULL;
    unsigned int anchor = 0;
    if (!PyArg_ParseTuple(args, "OO|OIO", &instructions, &snapshots, &code, &anchor,
                          &inlined)) {
        return NULL;
    }
    if (code != Py_None && !PyCode_Check(code)) {
        PyErr_SetString(PyExc_TypeError, "expected a code object or None");
        return NULL;
    }
    if (code != Py_None && _PyCode_GetExec((PyCodeObject *)code) == NULL) {
        return NULL;
    }
    _PyJitIR *ir = _PyTestCapi_TraceBuild(zone, instructions, snapshots, code == Py_None);
    if (ir == NULL) {
        return NULL;
    }
    if (code != Py_None && _PyJitIR_Code(ir, code) < 0) {
        return PyErr_NoMemory();
    }
    if (inlined != NULL && add_codes(ir, inlined) < 0) {
        return NULL;
    }
    _PyCompiledTrace *trace = _PyTrace_Compile(
        ir, code == Py_None ? NULL : (PyCodeObject *)code, anchor);
    if (trace == NULL) {
        return NULL;
    }
    PyObject *capsule = PyCapsule_New(trace, CAPSULE, free_capsule);
    if (capsule == NULL) {
        _PyCompiledTrace_Free(trace);
    }
    return capsule;
}

static PyObject *
trace_compile(PyObject *module, PyObject *args)
{
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *result = trace_compile_in(&zone, module, args);
    _PyJitZone_Fini(&zone);
    return result;
}

static _PyCompiledTrace *
trace_of(PyObject *capsule)
{
    return PyCapsule_GetPointer(capsule, CAPSULE);
}

/* trace_kernel_run(kernel, inputs) -> (status, outputs, exception): status
   0 for a trace.Return, else the number of the exit taken plus one; the
   exception a row raised, or None */
static PyObject *
trace_kernel_run(PyObject *module, PyObject *args)
{
    PyObject *capsule, *inputs;
    if (!PyArg_ParseTuple(args, "OO", &capsule, &inputs)) {
        return NULL;
    }
    _PyCompiledTrace *trace = trace_of(capsule);
    if (trace == NULL) {
        return NULL;
    }
    if (!trace->kernel) {
        PyErr_SetString(PyExc_ValueError, "not a kernel");
        return NULL;
    }
    uint64_t in[16] = {0}, out[16] = {0};
    Py_ssize_t n = PySequence_Size(inputs);
    if (n < 0) {
        return NULL;
    }
    for (Py_ssize_t i = 0; i < n && i < 16; i++) {
        PyObject *item = PySequence_GetItem(inputs, i);
        if (item == NULL) {
            return NULL;
        }
        if (PyFloat_Check(item)) {
            double d = PyFloat_AsDouble(item);
            memcpy(&in[i], &d, sizeof(d));
        }
        else {
            in[i] = PyLong_AsUnsignedLongLongMask(item);
        }
        Py_DECREF(item);
    }
    if (PyErr_Occurred()) {
        return NULL;
    }
    int (*fn)(const uint64_t *, uint64_t *) =
        (int (*)(const uint64_t *, uint64_t *))trace->base.entry;
    int status = fn(in, out);
    /* A row that raised: its exception is the caller's to see */
    PyObject *exc = PyErr_GetRaisedException();
    if (exc == NULL) {
        exc = Py_NewRef(Py_None);
    }
    PyObject *outputs = PyTuple_New(16);
    if (outputs == NULL) {
        Py_DECREF(exc);
        return NULL;
    }
    for (int i = 0; i < 16; i++) {
        PyTuple_SET_ITEM(outputs, i, PyLong_FromUnsignedLongLong(out[i]));
    }
    return Py_BuildValue("(iNN)", status, outputs, exc);
}

/* trace_run(trace, func, jump, args) -> (result, entered): compile func's
   code in the baseline JIT, make the next run of the backward jump at word
   jump enter the trace, and call func(*args) */
static PyObject *
trace_run(PyObject *module, PyObject *args)
{
    PyObject *capsule, *func, *call_args;
    unsigned int jump;
    if (!PyArg_ParseTuple(args, "OOIO!", &capsule, &func, &jump, &PyTuple_Type, &call_args)) {
        return NULL;
    }
    _PyCompiledTrace *trace = trace_of(capsule);
    if (trace == NULL) {
        return NULL;
    }
    if (!PyFunction_Check(func)) {
        PyErr_SetString(PyExc_TypeError, "expected a function");
        return NULL;
    }
    PyCodeObject *code = (PyCodeObject *)PyFunction_GET_CODE(func);
    if (!_PyJit_IsAvailable()) {
        PyErr_SetString(PyExc_RuntimeError, "the JIT cannot run");
        return NULL;
    }
    _PyJitUnit *unit = _PyJit_Compile(code);
    if (unit == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "the function does not compile");
        return NULL;
    }
    if (_PyTrace_TestArm(trace, unit, jump) < 0) {
        PyErr_SetString(PyExc_RuntimeError, "the jump's copy cannot be armed");
        return NULL;
    }
    PyObject *result = PyObject_Call(func, call_args, NULL);
    int entered = _PyTrace_TestDisarm();
    if (result == NULL) {
        return NULL;
    }
    return Py_BuildValue("(Ni)", result, entered);
}

/* The traces that trace_install() gave the manager: their exits are the
   entries into them, which outlive the traces in freed_exits */
#define MAX_INSTALLED 8
static _PyCompiledTrace *installed[MAX_INSTALLED];
static const _PyIRWord **installed_words[MAX_INSTALLED];
static Py_ssize_t freed_traces;
static uint64_t freed_exits;

static uint64_t
exits_of(const _PyCompiledTrace *trace)
{
    uint64_t total = 0;
    for (uint32_t e = 0; e < trace->nexits; e++) {
        total += trace->exits[e].count;
    }
    return total;
}

static void
free_installed(_PyTrace *base)
{
    _PyCompiledTrace *trace = (_PyCompiledTrace *)base;
    for (int i = 0; i < MAX_INSTALLED; i++) {
        if (installed[i] == trace) {
            installed[i] = NULL;
            PyMem_RawFree(installed_words[i]);
            installed_words[i] = NULL;
        }
    }
    freed_traces++;
    freed_exits += exits_of(trace);
    _PyCompiledTrace_Free(trace);
}

Py_ssize_t
_PyTestInternalCapi_TraceFreed(void)
{
    return freed_traces;
}

/* trace_install(trace, code, word, inlined=()) -> None: link the compiled
   frame trace at the table's entry of the backedge word of code, which the
   recorder has begun (trace_start()).  The manager owns the trace from now
   on; inlined lists more codes whose frames may run it, besides the root's
   and those its snapshots name. */
static PyObject *
trace_install(PyObject *module, PyObject *args)
{
    PyObject *capsule, *code, *word_obj, *inlined = NULL;
    if (!PyArg_ParseTuple(args, "OOO|O", &capsule, &code, &word_obj, &inlined)) {
        return NULL;
    }
    _PyCompiledTrace *trace = trace_of(capsule);
    if (trace == NULL) {
        return NULL;
    }
    unsigned long word = PyLong_AsUnsignedLong(word_obj);
    if (!PyCode_Check(code) || (word == (unsigned long)-1 && PyErr_Occurred())) {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_TypeError, "expected a code object");
        }
        return NULL;
    }
    PyInterpreterState *interp = PyInterpreterState_Get();
    _PyCodeExec *exec = _PyCode_GetExec((PyCodeObject *)code);
    _PyTraceEntry *entry = exec == NULL ? NULL : _PyTrace_Lookup(interp, exec, (uint32_t)word);
    if (entry == NULL || entry->state != _PyTRACE_RECORDING) {
        PyErr_SetString(PyExc_LookupError, "no recording entry for the word");
        return NULL;
    }
    if (trace->kernel) {
        PyErr_SetString(PyExc_ValueError, "not a frame trace");
        return NULL;
    }
    int slot = 0;
    while (slot < MAX_INSTALLED && installed[slot] != NULL) {
        slot++;
    }
    Py_ssize_t n = inlined == NULL ? 0 : PySequence_Size(inlined);
    if (n < 0 || slot == MAX_INSTALLED) {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_RuntimeError, "too many installed traces");
        }
        return NULL;
    }
    /* The trace's block holds its own codes' words: the extra inlined
       codes' go in an array of the hook's own, which the free function
       releases */
    Py_ssize_t nwords = trace->base.nwords;
    const _PyIRWord **words = PyMem_RawMalloc((nwords + n) * sizeof(*words));
    if (words == NULL) {
        return PyErr_NoMemory();
    }
    memcpy(words, trace->base.words, nwords * sizeof(*words));
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject *c = PySequence_GetItem(inlined, i);
        _PyCodeExec *e = c != NULL && PyCode_Check(c) ? _PyCode_GetExec((PyCodeObject *)c) : NULL;
        Py_XDECREF(c);
        if (e == NULL) {
            if (!PyErr_Occurred()) {
                PyErr_SetString(PyExc_TypeError, "inlined: expected code objects");
            }
            PyMem_RawFree(words);
            return NULL;
        }
        words[nwords + i] = e->words;
    }
    trace->base.words = words;
    trace->base.nwords = nwords + n;
    installed_words[slot] = words;
    trace->base.free = free_installed;
    installed[slot] = trace;
    /* The capsule no longer owns the trace */
    if (PyCapsule_SetDestructor(capsule, NULL) < 0) {
        return NULL;
    }
    _PyTrace_Install(interp, entry, &trace->base);
    Py_RETURN_NONE;
}

/* trace_entered() -> the exits taken from every trace that was installed:
   the entries into them, as the traces exit at once */
static PyObject *
trace_entered(PyObject *module, PyObject *Py_UNUSED(ignored))
{
    uint64_t total = freed_exits;
    for (int i = 0; i < MAX_INSTALLED; i++) {
        if (installed[i] != NULL) {
            total += exits_of(installed[i]);
        }
    }
    return PyLong_FromUnsignedLongLong(total);
}

/* trace_words(code) -> the address of code's words, which its frames'
   instr_ptr and return_pc point into: what a hand-built trace's enter
   stores in a caller's return_pc */
static PyObject *
trace_words(PyObject *module, PyObject *code)
{
    if (!PyCode_Check(code)) {
        PyErr_SetString(PyExc_TypeError, "expected a code object");
        return NULL;
    }
    _PyCodeExec *exec = _PyCode_GetExec((PyCodeObject *)code);
    if (exec == NULL) {
        return NULL;
    }
    return PyLong_FromVoidPtr((void *)exec->words);
}

/* trace_code_info(trace) -> dict of the compiled trace */
static PyObject *
trace_code_info(PyObject *module, PyObject *capsule)
{
    _PyCompiledTrace *trace = trace_of(capsule);
    if (trace == NULL) {
        return NULL;
    }
    PyObject *counts = PyList_New(trace->nexits);
    if (counts == NULL) {
        return NULL;
    }
    for (uint32_t e = 0; e < trace->nexits; e++) {
        PyList_SET_ITEM(counts, e, PyLong_FromUnsignedLongLong(trace->exits[e].count));
    }
    return Py_BuildValue(
        "{s:s,s:K,s:K,s:K,s:K,s:I,s:I,s:N,s:i,s:i}",
        "name", trace->name,
        "entry", (unsigned long long)(uintptr_t)trace->base.entry,
        "size", (unsigned long long)trace->code.size,
        "cold_entry", (unsigned long long)(uintptr_t)trace->cold_code.start,
        "cold_size", (unsigned long long)trace->cold_code.size,
        "code_size", trace->code_len,
        "frame_size", trace->frame_size,
        "exits", counts,
        "stress", (int)trace->stress,
        "kernel", (int)trace->kernel);
}

/* trace_op(name) -> (lowering, test_only, args reps, case reps, effects,
   written field names or None for every field, spends, fresh, pure, test
   facts as (fact, operand), required facts as (fact, operand, type), ensured
   facts as (case, fact, subject, type), whether the test facts decide it),
   or None for no such op */
static PyObject *
trace_op(PyObject *module, PyObject *arg)
{
    const char *name = PyUnicode_AsUTF8(arg);
    if (name == NULL) {
        return NULL;
    }
    int op = _PyTrace_OpNamed(name);
    if (op < 0) {
        Py_RETURN_NONE;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    PyObject *reps = PyTuple_New(info->nargs);
    PyObject *cases = PyTuple_New(info->ncases);
    if (reps == NULL || cases == NULL) {
        Py_XDECREF(reps);
        Py_XDECREF(cases);
        return NULL;
    }
    for (int i = 0; i < info->nargs; i++) {
        PyTuple_SET_ITEM(reps, i, PyUnicode_FromString(REPS[info->args[i]] ? REPS[info->args[i]] : "any"));
    }
    for (int i = 0; i < info->ncases; i++) {
        PyTuple_SET_ITEM(cases, i, PyUnicode_FromString(info->cases[i] <= _PyJIT_REP_F64 ? REPS[info->cases[i]] : "any"));
    }
    static const char *const LOWERINGS[] = {"none", "machine", "call"};
    int every = 1;
    for (int f = 0; f < _PyJIT_FIELD_COUNT; f++) {
        every &= (int)((info->writes[f / 64] >> (f % 64)) & 1);
    }
    PyObject *writes = every ? Py_NewRef(Py_None) : PyList_New(0);
    PyObject *tests = PyTuple_New(info->ntests);
    if (writes == NULL || tests == NULL) {
        Py_DECREF(reps);
        Py_DECREF(cases);
        Py_XDECREF(writes);
        Py_XDECREF(tests);
        return NULL;
    }
    for (int f = 0; f < _PyJIT_FIELD_COUNT && !every; f++) {
        if ((info->writes[f / 64] >> (f % 64)) & 1) {
            PyObject *name = PyUnicode_FromString(_PyJit_Fields[f].name);
            if (name == NULL || PyList_Append(writes, name) < 0) {
                Py_XDECREF(name);
                Py_DECREF(reps);
                Py_DECREF(cases);
                Py_DECREF(writes);
                Py_DECREF(tests);
                return NULL;
            }
            Py_DECREF(name);
        }
    }
    for (int i = 0; i < info->ntests; i++) {
        PyTuple_SET_ITEM(tests, i, Py_BuildValue("(ii)", info->tests[i].fact,
                                                 info->tests[i].arg));
    }
    PyObject *requires = PyTuple_New(info->nrequires);
    PyObject *ensures = PyTuple_New(info->nensures);
    if (requires == NULL || ensures == NULL) {
        Py_DECREF(reps);
        Py_DECREF(cases);
        Py_DECREF(writes);
        Py_DECREF(tests);
        Py_XDECREF(requires);
        Py_XDECREF(ensures);
        return NULL;
    }
    for (int i = 0; i < info->nrequires; i++) {
        PyObject *type = info->requires[i].type ? (PyObject *)info->requires[i].type : Py_None;
        PyTuple_SET_ITEM(requires, i, Py_BuildValue("(iiO)", info->requires[i].fact,
                                                    info->requires[i].arg, type));
    }
    for (int i = 0; i < info->nensures; i++) {
        PyObject *type = info->ensures[i].type ? (PyObject *)info->ensures[i].type : Py_None;
        PyTuple_SET_ITEM(ensures, i, Py_BuildValue("(iiiO)", info->ensures[i].ncase,
                                                   info->ensures[i].fact,
                                                   info->ensures[i].subject, type));
    }
    return Py_BuildValue("(siNNiNiiiNNNi)", LOWERINGS[info->lowering], (int)info->test_only,
                         reps, cases, (int)info->effects, writes, (int)info->spends,
                         (int)info->fresh, (int)info->pure, tests, requires, ensures,
                         (int)info->tests_decide);
}

/* trace_field(name) -> (offset, size, shape, rep, signed, owned), or None */
static PyObject *
trace_field(PyObject *module, PyObject *arg)
{
    const char *name = PyUnicode_AsUTF8(arg);
    if (name == NULL) {
        return NULL;
    }
    int field = _PyTrace_FieldNamed(name);
    if (field < 0) {
        Py_RETURN_NONE;
    }
    const _PyJitFieldInfo *f = &_PyJit_Fields[field];
    static const char *const SHAPES[] = {"scalar", "inline", "pointed"};
    return Py_BuildValue("(iisNii)", (int)f->offset, (int)f->size, SHAPES[f->shape],
                         PyUnicode_FromString(f->rep <= _PyJIT_REP_F64 ? REPS[f->rep] : "any"),
                         (int)f->is_signed, (int)f->owned);
}

/* trace_take_word(word) -> the object of an owned word, whose count the
   caller takes */
static PyObject *
trace_take_word(PyObject *module, PyObject *arg)
{
    uint64_t bits = PyLong_AsUnsignedLongLongMask(arg);
    if (bits == (uint64_t)-1 && PyErr_Occurred()) {
        return NULL;
    }
    PyValue v = {bits};
    PyObject *obj = PyValue_AsObject(v);
    PyValue_XCLOSE(v);
    return obj;
}

/* trace_borrow_word(obj) -> the canonical word of obj, borrowed: the
   caller keeps obj alive while it uses the word */
static PyObject *
trace_borrow_word(PyObject *module, PyObject *obj)
{
    return PyLong_FromUnsignedLongLong(PyValue_FromObjectBorrow(obj).bits);
}

/* trace_word_object(word) -> the object of a borrowed word, a new
   reference (a new box for an inline number) */
static PyObject *
trace_word_object(PyObject *module, PyObject *arg)
{
    uint64_t bits = PyLong_AsUnsignedLongLongMask(arg);
    if (bits == (uint64_t)-1 && PyErr_Occurred()) {
        return NULL;
    }
    if (bits == 0) {
        PyErr_SetString(PyExc_ValueError, "the NULL word has no object");
        return NULL;
    }
    PyValueBorrow v = {bits};
    return PyValue_AsObject(v);
}

/* trace_eval_row(name, words) -> (case, payload word, the exception it
   raised or None), or None if the row
   has no evaluation adapter: the row's C function called through the
   adapter the log compiler's fold uses (_PyJitFold_CallRow), on operand
   words the caller encodes.  An owned payload is the caller's to take
   (trace_take_word). */
static PyObject *
trace_eval_row(PyObject *module, PyObject *args)
{
    const char *name;
    PyObject *words;
    if (!PyArg_ParseTuple(args, "sO!", &name, &PyTuple_Type, &words)) {
        return NULL;
    }
    int op = _PyTrace_OpNamed(name);
    if (op < 0) {
        PyErr_Format(PyExc_ValueError, "unknown row %s", name);
        return NULL;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (PyTuple_Size(words) != info->nargs) {
        PyErr_Format(PyExc_ValueError, "%s takes %d operands", name, (int)info->nargs);
        return NULL;
    }
    uint64_t v[_PyJIT_MAX_ARGS] = {0};
    for (int i = 0; i < info->nargs; i++) {
        PyObject *word = PyTuple_GetItemRef(words, i);
        if (word == NULL) {
            return NULL;
        }
        v[i] = PyLong_AsUnsignedLongLongMask(word);
        Py_DECREF(word);
        if (v[i] == (uint64_t)-1 && PyErr_Occurred()) {
            return NULL;
        }
    }
    _PyTraceRet ret;
    if (info->structs || info->out_size || _PyJitFold_CallRow(op, v, &ret) < 0) {
        Py_RETURN_NONE;
    }
    PyObject *exc = PyErr_GetRaisedException();
    PyObject *res = Py_BuildValue("(LKO)", (long long)ret.index,
                                  (unsigned long long)ret.payload, exc ? exc : Py_None);
    Py_XDECREF(exc);
    return res;
}

/* A scalar of a C signature from ("int", width, signed), ("ptr",), ("f64",)
   or ("agg", size, f64_words) */
static int
c_scalar(PyObject *spec, _PyTraceCScalar *out)
{
    const char *kind;
    int a = 0, b = 0;
    if (!PyArg_ParseTuple(spec, "s|ii", &kind, &a, &b)) {
        return -1;
    }
    if (strcmp(kind, "int") == 0) {
        *out = (_PyTraceCScalar)_PyTRACE_CS_INT((uint8_t)a, (uint8_t)b);
    }
    else if (strcmp(kind, "ptr") == 0) {
        *out = (_PyTraceCScalar)_PyTRACE_CS_PTR;
    }
    else if (strcmp(kind, "f64") == 0) {
        *out = (_PyTraceCScalar)_PyTRACE_CS_F64;
    }
    else if (strcmp(kind, "agg") == 0) {
        *out = (_PyTraceCScalar)_PyTRACE_CS_AGG((uint16_t)a, (uint8_t)b);
    }
    else {
        PyErr_Format(PyExc_ValueError, "unknown C kind %s", kind);
        return -1;
    }
    return 0;
}

static int
c_scalars(PyObject *seq, _PyTraceCScalar *out, int max, uint8_t *n)
{
    Py_ssize_t len = PySequence_Size(seq);
    if (len < 0) {
        return -1;
    }
    if (len > max) {
        PyErr_Format(PyExc_ValueError, "more than %d C scalars", max);
        return -1;
    }
    for (Py_ssize_t i = 0; i < len; i++) {
        PyObject *item = PySequence_GetItem(seq, i);
        if (item == NULL) {
            return -1;
        }
        int r = c_scalar(item, &out[i]);
        Py_DECREF(item);
        if (r < 0) {
            return -1;
        }
    }
    *n = (uint8_t)len;
    return 0;
}

/* A part of a layout: (where, register or slot, class, argument, word,
   words); where is "gpr", "fpr", "stack" or "memory" (a result written
   through the caller's pointer) */
static PyObject *
c_part(const _PyTraceCPart *p)
{
    static const char *const WHERE[] = {"memory", "gpr", "fpr", "spill", "stack"};
    int n = p->at.where == _PyJIT_LOC_ARG ? p->at.spill : p->at.reg;
    return Py_BuildValue("(siiiii)", WHERE[p->at.where], n, (int)p->cls, (int)p->arg,
                         (int)p->word, (int)p->words);
}

/* trace_abi_classify(spec) -> {"args": parts, "result": parts, "memory":
   bool, "slots": n, "stack_bytes": n} or None if the C convention cannot
   pass it.  spec: an op's name, for the C signature of what the backend
   calls (its copy), or (args, result), each a sequence of C scalars */
static PyObject *
trace_abi_classify(PyObject *module, PyObject *spec)
{
    _PyTraceCSig sig = {0};
    if (PyUnicode_Check(spec)) {
        const char *name = PyUnicode_AsUTF8(spec);
        if (name == NULL) {
            return NULL;
        }
        int op = _PyTrace_OpNamed(name);
        if (op < 0) {
            PyErr_Format(PyExc_ValueError, "no op %s", name);
            return NULL;
        }
        sig = _PyJit_Ops[op].csig;
    }
    else {
        PyObject *args, *result;
        if (!PyArg_ParseTuple(spec, "OO", &args, &result) ||
            c_scalars(args, sig.args, _PyTRACE_MAX_C_ARGS, &sig.nargs) < 0 ||
            c_scalars(result, sig.result, 3, &sig.nresult) < 0) {
            return NULL;
        }
    }
    _PyTraceCallLayout layout;
    if (_PyJitAbi_Classify(&_PyJitTarget_CAbi, &sig, &layout) < 0) {
        Py_RETURN_NONE;
    }
    PyObject *args = PyTuple_New(layout.nparts);
    PyObject *result = PyTuple_New(layout.nresult);
    if (args == NULL || result == NULL) {
        Py_XDECREF(args);
        Py_XDECREF(result);
        return NULL;
    }
    for (int i = 0; i < layout.nparts; i++) {
        PyObject *part = c_part(&layout.args[i]);
        if (part == NULL) {
            Py_DECREF(args);
            Py_DECREF(result);
            return NULL;
        }
        PyTuple_SET_ITEM(args, i, part);
    }
    for (int i = 0; i < layout.nresult; i++) {
        PyObject *part = c_part(&layout.result[i]);
        if (part == NULL) {
            Py_DECREF(args);
            Py_DECREF(result);
            return NULL;
        }
        PyTuple_SET_ITEM(result, i, part);
    }
    return Py_BuildValue("{sNsNsOsisi}", "args", args, "result", result,
                         "memory", layout.result_in_memory ? Py_True : Py_False,
                         "slots", (int)layout.nslots, "stack_bytes", (int)layout.stack_bytes);
}

/* trace_stress_mode() -> the stress mode's name */
static PyObject *
trace_stress_mode(PyObject *module, PyObject *Py_UNUSED(ignored))
{
    static const char *const MODES[] = {"off", "on", "always", "exits", "deopt"};
    _PyTraceMode mode = _PyTrace_RequestedMode();
    return PyUnicode_FromString(_PyTrace_IsStress(mode) ? MODES[mode] : "off");
}

/* trace_summary() -> dict of trace manager stats and top active trees */
static PyObject *
trace_summary(PyObject *module, PyObject *Py_UNUSED(ignored))
{
    return _PyTrace_Summary(PyInterpreterState_Get());
}

static PyMethodDef test_methods[] = {
    {"trace_verify", trace_verify, METH_VARARGS},
    {"trace_compile", trace_compile, METH_VARARGS},
    {"trace_kernel_run", trace_kernel_run, METH_VARARGS},
    {"trace_run", trace_run, METH_VARARGS},
    {"trace_code_info", trace_code_info, METH_O},
    {"trace_words", trace_words, METH_O},
    {"trace_install", trace_install, METH_VARARGS},
    {"trace_entered", trace_entered, METH_NOARGS},
    {"trace_op", trace_op, METH_O},
    {"trace_field", trace_field, METH_O},
    {"trace_take_word", trace_take_word, METH_O},
    {"trace_borrow_word", trace_borrow_word, METH_O},
    {"trace_word_object", trace_word_object, METH_O},
    {"trace_eval_row", trace_eval_row, METH_VARARGS},
    {"trace_stress_mode", trace_stress_mode, METH_NOARGS},
    {"trace_abi_classify", trace_abi_classify, METH_O},
    {"trace_summary", trace_summary, METH_NOARGS},
    {NULL},
};

int
_PyTestInternalCapi_Init_TraceBackend(PyObject *module)
{
    return PyModule_AddFunctions(module, test_methods);
}

#else

int
_PyTestInternalCapi_Init_TraceBackend(PyObject *module)
{
    return 0;
}

#endif  // _PY_JIT_SUPPORTED
