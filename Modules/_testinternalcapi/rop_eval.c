/* The build's side of the reference evaluator (Tools/cases_generator/rop_eval.py):
 * the numbers its models name, and a call of the C function of any row that
 * has one, through the generated table (rop_eval_table.c.h).  Words, integers
 * and addresses are Python ints taken modulo 2**64; a double is passed as its
 * bits. */

#include "parts.h"

#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_emscripten_signal.h"
#include "pycore_floatobject.h"
#include "pycore_frame.h"
#include "pycore_interpframe.h"
#include "pycore_list.h"
#include "pycore_long.h"
#include "pycore_object.h"
#include "pycore_pystate.h"
#include "pycore_enumobject.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_rop_rows.h"
#include "pycore_trace.h"          // _PyTrace_EvalTemplate()
#include "pycore_tuple.h"
#include "pycore_value.h"
#include "../../Python/ceval_shared.h"

#include <signal.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

static double
rop_double(uint64_t bits)
{
    double d;
    memcpy(&d, &bits, sizeof d);
    return d;
}

static uint64_t
rop_bits(double d)
{
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    return bits;
}

/* A struct that a row returns by value or writes through its last parameter
 * (a recipe, a span of items): its bytes are copied to a scratch slot and the
 * word is the slot's address, which the evaluator reads fields through or
 * hands on to the next row, which decodes the struct from it.  A slot lives
 * until the ring comes round again, which is longer than an arm runs. */
#define ROP_SCRATCH_SLOTS 64
#define ROP_SCRATCH_BYTES 256

static _Alignas(16) char rop_scratch[ROP_SCRATCH_SLOTS][ROP_SCRATCH_BYTES];
static unsigned rop_scratch_next;

static uint64_t
rop_struct_word(const void *p, size_t size)
{
    if (size > ROP_SCRATCH_BYTES) {
        Py_FatalError("rop_struct_word: a struct larger than a scratch slot");
    }
    char *slot = rop_scratch[rop_scratch_next++ % ROP_SCRATCH_SLOTS];
    memcpy(slot, p, size);
    return (uint64_t)(uintptr_t)slot;
}

#include "rop_eval_table.c.h"

static PyObject *
numbers(const _RopNumber *table, size_t n, bool word)
{
    PyObject *dict = PyDict_New();
    if (dict == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        PyObject *v = word ? PyLong_FromUnsignedLongLong((uint64_t)table[i].value)
                           : PyLong_FromLongLong(table[i].value);
        if (v == NULL || PyDict_SetItemString(dict, table[i].name, v) < 0) {
            Py_XDECREF(v);
            Py_DECREF(dict);
            return NULL;
        }
        Py_DECREF(v);
    }
    return dict;
}

/* rop_build() -> (constants, enums, symbols, offsets, sizes) */
static PyObject *
rop_build(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    PyObject *k = numbers(rop_constants, Py_ARRAY_LENGTH(rop_constants), true);
    PyObject *e = numbers(rop_enum_members, Py_ARRAY_LENGTH(rop_enum_members), false);
    PyObject *s = numbers(rop_symbols, Py_ARRAY_LENGTH(rop_symbols), true);
    PyObject *off = PyDict_New(), *size = PyDict_New();
    if (k == NULL || e == NULL || s == NULL || off == NULL || size == NULL) {
        goto error;
    }
    for (size_t i = 0; i < Py_ARRAY_LENGTH(rop_members); i++) {
        PyObject *o = PyLong_FromLongLong(rop_members[i].offset);
        PyObject *z = PyLong_FromLongLong(rop_members[i].size);
        int bad = o == NULL || z == NULL ||
                  PyDict_SetItemString(off, rop_members[i].name, o) < 0 ||
                  PyDict_SetItemString(size, rop_members[i].name, z) < 0;
        Py_XDECREF(o);
        Py_XDECREF(z);
        if (bad) {
            goto error;
        }
    }
    return Py_BuildValue("(NNNNN)", k, e, s, off, size);
error:
    Py_XDECREF(k);
    Py_XDECREF(e);
    Py_XDECREF(s);
    Py_XDECREF(off);
    Py_XDECREF(size);
    return NULL;
}

/* rop_leaf_names() -> the rows that rop_leaf() calls */
static PyObject *
rop_leaf_names(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    PyObject *list = PyList_New(0);
    for (size_t i = 0; list != NULL && i < Py_ARRAY_LENGTH(rop_leaves); i++) {
        PyObject *name = PyUnicode_FromString(rop_leaves[i].row);
        if (name == NULL || PyList_Append(list, name) < 0) {
            Py_XDECREF(name);
            Py_CLEAR(list);
            break;
        }
        Py_DECREF(name);
    }
    return list;
}

/* The exception that the last row raised, until rop_take_exception() */
static PyObject *pending;

/* rop_take_exception() -> the pending exception, or None */
static PyObject *
rop_take_exception(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    if (pending == NULL) {
        Py_RETURN_NONE;
    }
    PyObject *exc = pending;
    pending = NULL;
    return exc;
}

/* rop_leaf(row, args) -> (case index, payload): the C function of the row
 * called with the words in args, which has as many as the row passes */
static _PyInterpreterFrame *rop_open_frame;

static PyObject *
rop_leaf(PyObject *Py_UNUSED(module), PyObject *args)
{
    const char *row;
    PyObject *words;
    if (!PyArg_ParseTuple(args, "sO!", &row, &PyTuple_Type, &words)) {
        return NULL;
    }
    for (size_t i = 0; i < Py_ARRAY_LENGTH(rop_leaves); i++) {
        if (strcmp(rop_leaves[i].row, row) != 0) {
            continue;
        }
        if (PyTuple_GET_SIZE(words) != rop_leaves[i].nin) {
            PyErr_Format(PyExc_TypeError, "%s takes %d arguments", row, rop_leaves[i].nin);
            return NULL;
        }
        uint64_t in[16] = {0}, out[8] = {0};
        for (Py_ssize_t j = 0; j < rop_leaves[i].nin && j < 16; j++) {
            PyObject *item = PySequence_GetItem(words, j);
            if (item == NULL) {
                return NULL;
            }
            in[j] = PyLong_AsUnsignedLongLongMask(item);
            Py_DECREF(item);
            if (in[j] == (uint64_t)-1 && PyErr_Occurred()) {
                return NULL;
            }
        }
        /* The rows run as the arm's would: the opened frame is the thread's current one (the
         * Python frames of the evaluator between the calls are not) */
        PyThreadState *tstate = _PyThreadState_GET();
        _PyInterpreterFrame *saved = tstate->current_frame;
        if (rop_open_frame != NULL) {
            tstate->current_frame = rop_open_frame;
        }
        int c = rop_leaves[i].fn(in, out);
        tstate->current_frame = saved;
        if (PyErr_Occurred()) {
            /* The row raised: the evaluator's raise exit takes it from here */
            Py_XSETREF(pending, PyErr_GetRaisedException());
        }
        PyObject *payload = PyTuple_New(8);
        if (payload == NULL) {
            return NULL;
        }
        for (int j = 0; j < 8; j++) {
            PyTuple_SET_ITEM(payload, j, PyLong_FromUnsignedLongLong(out[j]));
        }
        return Py_BuildValue("(iN)", c, payload);
    }
    PyErr_Format(PyExc_KeyError, "no leaf %s", row);
    return NULL;
}

/* The arm harness.  rop_run() runs the interpreter's own arm on one word:
 * it makes a private executing copy of a template code's words (the words
 * given, with a feedback vector of its own), pushes a frame of the template
 * with chosen homes and runs it by the normal evaluator.  The caller ends
 * the words with words that return a marker, so the exit that the arm took
 * is the marker that comes back.  No compiled code is entered: the copy is
 * new, so it has no unit. */

static void
rop_die(int sig)
{
    _exit(128 + sig);
}

/* rop_die_quietly(): a fatal signal ends this process at once with the
 * status 128 + signal, with no core file and no report.  The differential's
 * children call it: a probe of a NULL home ends in SIGSEGV on purpose. */
static PyObject *
rop_die_quietly(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = rop_die;
    sigemptyset(&sa.sa_mask);
    int sigs[] = {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL};
    for (size_t i = 0; i < Py_ARRAY_LENGTH(sigs); i++) {
        sigaction(sigs[i], &sa, NULL);
    }
    Py_RETURN_NONE;
}

/* rop_arms() -> {arm name: handler id} */
static PyObject *
rop_arms(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    PyObject *dict = PyDict_New();
    for (int i = 0; dict != NULL && i < ROP_NUM_ARMS; i++) {
        PyObject *id = PyLong_FromLong(_PyRop_Arms[i].handler);
        if (id == NULL || PyDict_SetItemString(dict, _PyRop_Arms[i].name, id) < 0) {
            Py_XDECREF(id);
            Py_CLEAR(dict);
            break;
        }
        Py_DECREF(id);
    }
    return dict;
}

/* rop_shape(func) -> (nlocalsplus, nfixed, nslots, const_first, nconst) */
static PyObject *
rop_shape(PyObject *Py_UNUSED(module), PyObject *func)
{
    if (!PyFunction_Check(func)) {
        PyErr_SetString(PyExc_TypeError, "a function");
        return NULL;
    }
    PyCodeObject *code = (PyCodeObject *)PyFunction_GET_CODE(func);
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL) {
        return NULL;
    }
    const _PyCodeIR *ir = _PyCode_GetIR(code);
    return Py_BuildValue("(iIIHH)", code->co_nlocalsplus, ir->nfixed, ir->nslots,
                         exec->const_first, exec->nconst);
}

#define ROP_FB_BYTES (((size_t)IR_FB_SHARED) << IR_FB_UNIT_SHIFT)

/* An executing copy of a template code's words, with its frame.  rop_run()
 * runs the frame; rop_open() hands it to the evaluator, whose arm reads
 * the frame, the thread and the word's address as the build's arm does. */
typedef struct {
    char *mem;
    PyCodeObject *code;
    _PyCodeExec *orig;
    _PyCodeExec *copy;
    _PyInterpreterFrame *frame;
} RopCopy;

static void
rop_copy_release(RopCopy *c)
{
    c->code->_co_exec = c->orig;
    free(c->mem);
    c->mem = NULL;
}

/* Make the copy of func's code with the given words, the feedback bytes
 * written at the entries and a pushed, unlinked frame whose homes are NULL
 * but for the given slots.  Returns 0, or -1 with an exception set. */
static int
rop_copy_make(PyObject *func, PyObject *words, PyObject *slots, PyObject *fb, RopCopy *c)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyCodeObject *code = (PyCodeObject *)PyFunction_GET_CODE(func);
    _PyCodeExec *orig = _PyCode_GetExec(code);
    if (orig == NULL) {
        return -1;
    }
    Py_ssize_t nw = PyList_GET_SIZE(words);
    size_t before = ROP_FB_BYTES + sizeof(_PyFbHeader) + sizeof(_PyFbBlock);
    size_t total = before + sizeof(_PyCodeExec) + (size_t)(nw + 1) * sizeof(_PyIRWord);
    char *mem = calloc(1, total);
    if (mem == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    _PyFbBlock *block = (_PyFbBlock *)(mem + ROP_FB_BYTES + sizeof(_PyFbHeader));
    block->size = (uint32_t)(ROP_FB_BYTES + sizeof(_PyFbHeader) + sizeof(_PyFbBlock));
    _PyCodeExec *copy = (_PyCodeExec *)(block + 1);
    *copy = *orig;
    copy->words = (_PyIRWord *)(copy + 1);
    copy->nwords = (uint32_t)nw;
    copy->observe = NULL;
    copy->jit_unit = NULL;
    copy->jit_entries = NULL;
    copy->jit_heat = 0;
    /* A list boxes an inline int afresh at each read: each item is held
     * while it is read */
    for (Py_ssize_t i = 0; i < nw; i++) {
        PyObject *item = PyList_GetItemRef(words, i);
        if (item == NULL) {
            goto error;
        }
        copy->words[i] = PyLong_AsUnsignedLongLongMask(item);
        Py_DECREF(item);
    }
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(fb); i++) {
        unsigned long field;
        const char *data;
        Py_ssize_t n;
        PyObject *item = PyList_GetItemRef(fb, i);
        if (item == NULL || !PyArg_ParseTuple(item, "ky#", &field, &data, &n)) {
            Py_XDECREF(item);
            goto error;
        }
        if (field > IR_FB_SHARED || (field << IR_FB_UNIT_SHIFT) + n > ROP_FB_BYTES + sizeof(_PyFbHeader)) {
            Py_DECREF(item);
            PyErr_SetString(PyExc_ValueError, "feedback entry out of range");
            goto error;
        }
        memcpy((char *)_PyIR_FbEntry(copy->words, (uint32_t)field), data, n);
        Py_DECREF(item);
    }
    _PyInterpreterFrame *frame = _PyThreadState_PushFrame(tstate, code->co_framesize);
    if (frame == NULL) {
        PyErr_NoMemory();
        goto error;
    }
    /* The frame and the handlers find the executing copy through the code */
    code->_co_exec = copy;
    memset(frame->base, 0, (size_t)_PyCode_GetIR(code)->nslots * sizeof(PyValue));
    _PyFrame_Initialize(tstate, frame, PyValue_DUP(PyValue_FromObjectBorrow(func)),
                        NULL, code, frame->base, NULL);
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(slots); i++) {
        unsigned long index;
        unsigned long long word;
        PyObject *item = PyList_GetItemRef(slots, i);
        if (item == NULL || !PyArg_ParseTuple(item, "kK", &index, &word)) {
            PyErr_Clear();
            Py_FatalError("rop_run: bad slot");
        }
        Py_DECREF(item);
        frame->base[index].bits = word;
    }
    c->mem = mem;
    c->code = code;
    c->orig = orig;
    c->copy = copy;
    c->frame = frame;
    return 0;
error:
    free(mem);
    return -1;
}

/* What runs first in the frame of run_words(): 0 to go on in the evaluator
 * at frame->instr_ptr, or -1 to return *result (a reference) once the frame
 * has run to its end */
typedef int (*first_step)(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyCodeExec *copy, void *arg, PyObject **result);

static PyObject *
run_words(PyObject *args, first_step first, void *arg)
{
    PyObject *func, *words, *slots, *fb;
    if (!PyArg_ParseTuple(args, "O!O!O!O!", &PyFunction_Type, &func, &PyList_Type, &words,
                          &PyList_Type, &slots, &PyList_Type, &fb)) {
        return NULL;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    RopCopy c;
    if (rop_copy_make(func, words, slots, fb, &c) < 0) {
        return NULL;
    }
    PyObject *instead = NULL;
    if (first != NULL && first(tstate, c.frame, c.copy, arg, &instead) < 0) {
        c.frame->instr_ptr = c.copy->words + c.copy->nwords - 1;
    }
    PyValue r = _PyEval_EvalFrameValue(tstate, c.frame, 0);
    if (instead != NULL) {
        PyValue_XCLOSE(r);
        PyErr_Clear();
        rop_copy_release(&c);
        return instead;
    }
    PyObject *exc = NULL;
    if (r.bits == 0) {
        exc = PyErr_GetRaisedException();
        /* The traceback's frame objects own frames whose words are the
         * private copy: drop them while the code still points at it, as
         * clearing a frame reads it. */
        PyException_SetTraceback(exc, Py_None);
    }
    PyObject *result;
    if (exc != NULL) {
        result = Py_BuildValue("(iN)", 1, exc);
    }
    else {
        result = Py_BuildValue("(iK)", 0, (unsigned long long)r.bits);
    }
    rop_copy_release(&c);
    return result;
}

/* rop_run(func, words, slots, fb) -> (0, word) when the frame returns, with
 * the reference of an object word passed on, or (1, exception) when it
 * raises.  words are the code, slots a list of (index, word) for the frame's
 * homes and fb a list of (field, bytes) written at the feedback entries. */
static PyObject *
rop_run(PyObject *Py_UNUSED(module), PyObject *args)
{
    return run_words(args, NULL, NULL);
}

#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)
/* The template's evaluation mode runs word 0 (Python/trace_eval.c); the
 * evaluator goes on where it left, or runs the generic arm on the word */
static int
template_step(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyCodeExec *copy,
              void *Py_UNUSED(arg), PyObject **result)
{
    uint32_t next = 0;
    char why[256];
    int r = _PyTrace_EvalTemplate(tstate, frame, 0, &next, why, sizeof(why));
    if (r < 0) {
        /* An exit the mode does not model, such as a raise: the run is
           uncovered, and the frame returns through the sentinel without the
           exception a row set */
        PyErr_Clear();
        *result = Py_BuildValue("(is)", 2, why);
        return -1;
    }
    /* A guard that fails exits before the word, which has no effect yet: the
       interpreter runs the word itself */
    frame->instr_ptr = copy->words + (r == 1 ? 0 : next);
    return 0;
}

/* trace_template_run(func, words, slots, fb) -> rop_run()'s result, with
 * word 0 run by its arm's template, or (2, why) when the template cannot run
 * it */
static PyObject *
trace_template_run(PyObject *Py_UNUSED(module), PyObject *args)
{
    return run_words(args, template_step, NULL);
}
#endif

/* rop_open(func, words, slots, fb, field) -> (token, frame, base, head, entry, thread):
 * the copy and frame of rop_run(), left for the evaluator instead of run: the
 * addresses of the frame, its homes, the word at words[0] and the feedback
 * entry of the given field, and of the thread state.  rop_close(token) clears
 * the frame, whose homes the caller has emptied, and frees the copy. */
static PyObject *
rop_open(PyObject *Py_UNUSED(module), PyObject *args)
{
    PyObject *func, *words, *slots, *fb;
    unsigned long field;
    if (!PyArg_ParseTuple(args, "O!O!O!O!k", &PyFunction_Type, &func, &PyList_Type, &words,
                          &PyList_Type, &slots, &PyList_Type, &fb, &field)) {
        return NULL;
    }
    if (field > IR_FB_SHARED) {
        PyErr_SetString(PyExc_ValueError, "feedback field out of range");
        return NULL;
    }
    RopCopy *c = PyMem_Malloc(sizeof *c);
    if (c == NULL) {
        return PyErr_NoMemory();
    }
    if (rop_copy_make(func, words, slots, fb, c) < 0) {
        PyMem_Free(c);
        return NULL;
    }
    /* rop_leaf makes the frame the thread's current one for each row, as call preparation
     * checks; its caller is the evaluator's frame, which outlives it (rop_close unlinks) */
    c->frame->previous = _PyThreadState_GET()->current_frame;
    c->frame->depth = c->frame->previous->depth + 1;
    rop_open_frame = c->frame;
    return Py_BuildValue("(KKKKKK)", (unsigned long long)(uintptr_t)c,
                         (unsigned long long)(uintptr_t)c->frame,
                         (unsigned long long)(uintptr_t)c->frame->base,
                         (unsigned long long)(uintptr_t)c->copy->words,
                         (unsigned long long)(uintptr_t)_PyIR_FbEntry(c->copy->words, (uint32_t)field),
                         (unsigned long long)(uintptr_t)_PyThreadState_GET());
}

static PyObject *
rop_close(PyObject *Py_UNUSED(module), PyObject *token)
{
    RopCopy *c = (RopCopy *)(uintptr_t)PyLong_AsUnsignedLongLong(token);
    if (c == NULL && PyErr_Occurred()) {
        return NULL;
    }
    rop_open_frame = NULL;
    _PyEval_FrameClearAndPop(_PyThreadState_GET(), c->frame);
    rop_copy_release(c);
    PyMem_Free(c);
    Py_RETURN_NONE;
}

#ifdef Py_HONESTY_SCOPES
static void
dishonest_entry(PyObject *Py_UNUSED(a), PyObject *Py_UNUSED(b))
{
}

/* The body of a deliberately dishonest test extern: it does one thing an
 * extern declares or does not (pycore_honesty.h) */
static int
dishonest_body(const char *what, PyObject *obj)
{
    if (strcmp(what, "python") == 0) {
        return PyRun_SimpleString("pass");
    }
    if (strcmp(what, "alloc") == 0) {
        PyObject *list = PyList_New(0);
        Py_XDECREF(list);
        return list == NULL ? -1 : 0;
    }
    if (strcmp(what, "raise") == 0) {
        PyErr_SetString(PyExc_ValueError, "a dishonest extern");
        PyErr_Clear();
        return 0;
    }
    if (strcmp(what, "drain") == 0) {
        /* A release that drains: an entry waits, and the extern runs it */
        PyThreadState *tstate = _PyThreadState_GET();
        _PyFinalizerQueue_PushCall(tstate, dishonest_entry, Py_NewRef(obj), NULL);
        _PyFinalizerQueue_Drain(tstate);
        return 0;
    }
    PyErr_Format(PyExc_ValueError, "unknown behaviour %s", what);
    return -1;
}

/* honesty_run(forbid, behaviour[, obj]): call the test extern
 * `test.Dishonest` under a scope that forbids the events of the bit set
 * forbid (_PyHonesty_PYTHON 1, _ALLOC 2, _RAISE 4).  The process aborts
 * when the extern does what the scope forbids, naming the extern. */
static PyObject *
honesty_run(PyObject *Py_UNUSED(module), PyObject *args)
{
    unsigned int forbid;
    const char *what;
    PyObject *obj = Py_None;
    if (!PyArg_ParseTuple(args, "Is|O", &forbid, &what, &obj)) {
        return NULL;
    }
    int rc = _PyRop_Extern((uint8_t)forbid, "test.Dishonest",
                           dishonest_body(what, obj));
    if (rc < 0) {
        return NULL;
    }
    Py_RETURN_NONE;
}
#endif

static PyMethodDef test_methods[] = {
#ifdef Py_HONESTY_SCOPES
    {"honesty_run", honesty_run, METH_VARARGS},
#endif
    {"rop_arms", rop_arms, METH_NOARGS},
    {"rop_die_quietly", rop_die_quietly, METH_NOARGS},
    {"rop_shape", rop_shape, METH_O},
    {"rop_run", rop_run, METH_VARARGS},
    {"rop_open", rop_open, METH_VARARGS},
    {"rop_close", rop_close, METH_O},
#if _Py_TRACE_RECORDING && defined(_PY_JIT_SUPPORTED)
    {"trace_template_run", trace_template_run, METH_VARARGS},
#endif
    {"rop_build", rop_build, METH_NOARGS},
    {"rop_leaf_names", rop_leaf_names, METH_NOARGS},
    {"rop_leaf", rop_leaf, METH_VARARGS},
    {"rop_take_exception", rop_take_exception, METH_NOARGS},
    {NULL},
};

int
_PyTestInternalCapi_Init_RopEval(PyObject *mod)
{
    return PyModule_AddFunctions(mod, test_methods);
}
