/* Hooks for Lib/test/test_trace_opt.py: the optimizer's passes
   (Python/trace_pass.c and its rules) on hand-built traces, and the passes that
   compilation runs.

   trace_optimize() replays a trace built as the backend's hooks build them
   (trace_backend.c) through the forward rules, instruction by instruction,
   as the log compiler emits, then the whole-trace passes.  It returns
   the result in the same form, with what each pass removed.

   trace_passes() lists the registry, and trace_pass_work() the work
   (_PyTraceWork) of one of its passes, or of the allocator, on a trace:
   Lib/test/test_trace_passes.py's scaling test. */

#include "parts.h"

#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace.h"           // _PyTrace_Compile()
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* The trace ir through the forward rules, into a new trace */
static _PyTraceIR *
replay(const _PyTraceIR *ir, unsigned passes, _PyTraceOptStats *stats)
{
    _PyTraceIR *out = _PyTraceIR_New(ir->kernel);
    _PyTraceRef *to = PyMem_RawMalloc((ir->nins + 1) * sizeof(_PyTraceRef));
    uint16_t *snap_to = PyMem_RawMalloc((ir->nsnaps + 1) * sizeof(uint16_t));
    _PyTraceEmitter *em = out == NULL ? NULL : _PyTraceEmit_New(out, passes);
    if (to == NULL || snap_to == NULL || em == NULL) {
        goto fail;
    }
    memset(snap_to, 0xFF, (ir->nsnaps + 1) * sizeof(uint16_t));
    for (uint32_t i = 0; i < ir->ncodes; i++) {
        if (_PyTraceIR_Code(out, ir->codes[i]) < 0) {
            goto fail;
        }
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTraceIns proto = ir->ins[k];
        const _PyTraceRef *args = _PyTraceIR_Operands(ir, &proto);
        _PyTraceRef nargs[_PyTRACE_MAX_ARGS + 2];
        for (int i = 0; i < proto.nargs; i++) {
            int back = proto.op == _PyTRACE_OP_trace_Phi && i == 1;
            nargs[i] = back ? 0 : to[args[i]];
        }
        if (proto.keeper != _PyTRACE_NO_REF) {
            proto.keeper = to[proto.keeper];
        }
        if (proto.snap != _PyTRACE_NO_SNAP) {
            uint16_t s = proto.snap;
            if (snap_to[s] == _PyTRACE_NO_SNAP) {
                const _PyTraceSnap *snap = &ir->snaps[s];
                _PyTraceSnapFrame frames[_PyTrace_MAX_DEPTH + 1];
                _PyTraceHome homes[256];
                _PyTraceRef releases[256];
                if (snap->nhomes > 256 || snap->nreleases > 256 ||
                    snap->nframes > Py_ARRAY_LENGTH(frames)) {
                    goto fail;
                }
                for (uint32_t i = 0; i < snap->nframes; i++) {
                    frames[i] = ir->frames[snap->frames + i];
                    frames[i].frame = to[frames[i].frame];
                }
                for (uint32_t h = 0; h < snap->nhomes; h++) {
                    homes[h] = ir->homes[snap->homes + h];
                    homes[h].value = to[homes[h].value];
                    if (homes[h].restore != _PyTRACE_RESTORE_KEEP &&
                        homes[h].value < out->nins) {
                        homes[h].restore = _PyTraceIR_RestoreOf(out, homes[h].value);
                    }
                }
                for (uint32_t r = 0; r < snap->nreleases; r++) {
                    releases[r] = to[ir->releases[snap->releases + r]];
                }
                snap_to[s] = _PyTraceIR_Snapshot(out, snap->kind, snap->word,
                                                 snap->raise_entry, frames, snap->nframes,
                                                 homes, snap->nhomes,
                                                 releases, snap->nreleases);
            }
            proto.snap = snap_to[s];
        }
        to[k] = _PyTraceEmit(em, &proto, nargs);
        if (to[k] == _PyTRACE_NO_REF) {
            goto fail;
        }
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (ir->ins[k].op == _PyTRACE_OP_trace_Phi) {
            _PyTraceIR_SetPhiBack(out, to[k], to[_PyTraceV_trace_Phi_of(ir, k).back]);
        }
    }
    *stats = em->stats;
    _PyTraceEmit_Free(em);
    PyMem_RawFree(to);
    PyMem_RawFree(snap_to);
    return out;
fail:
    _PyTraceEmit_Free(em);
    _PyTraceIR_Free(out);
    PyMem_RawFree(to);
    PyMem_RawFree(snap_to);
    return NULL;
}

static PyObject *
refs_tuple(const _PyTraceRef *refs, uint32_t n)
{
    PyObject *t = PyTuple_New(n);
    for (uint32_t i = 0; t != NULL && i < n; i++) {
        PyObject *v = PyLong_FromLong(refs[i] == _PyTRACE_NO_REF ? -1 : (long)refs[i]);
        if (v == NULL) {
            Py_CLEAR(t);
            break;
        }
        PyTuple_SET_ITEM(t, i, v);
    }
    return t;
}

static PyObject *
describe_ins(const _PyTraceIR *ir, uint32_t k)
{
    const _PyTraceIns *ins = &ir->ins[k];
    int field_op = ins->op == _PyTRACE_OP_obj_LoadField ||
                   ins->op == _PyTRACE_OP_obj_StoreField ||
                   ins->op == _PyTRACE_OP_obj_InitField;
    PyObject *args = refs_tuple(_PyTraceIR_Operands(ir, ins), ins->nargs);
    if (args == NULL) {
        return NULL;
    }
    return Py_BuildValue(
        "{s:s,s:N,s:L,s:i,s:z,s:s,s:s,s:i}",
        "op", _PyTrace_Ops[ins->op].name, "args", args, "imm", (long long)ins->imm,
        "snap", ins->snap == _PyTRACE_NO_SNAP ? -1 : (int)ins->snap,
        "field", field_op ? _PyTrace_Fields[ins->field].name : NULL,
        "rep", _PyTestCapi_TraceReps[ins->rep],
        "own", _PyTestCapi_TraceOwns[ins->own],
        "keeper", ins->keeper == _PyTRACE_NO_REF ? -1 : (int)ins->keeper);
}

static PyObject *
describe_snap(const _PyTraceIR *ir, uint32_t i)
{
    const _PyTraceSnap *s = &ir->snaps[i];
    PyObject *homes = PyTuple_New(s->nhomes);
    if (homes == NULL) {
        return NULL;
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *home = &ir->homes[s->homes + h];
        PyObject *t = Py_BuildValue("(iii)", home->slot, home->value, home->frame);
        if (t == NULL) {
            Py_DECREF(homes);
            return NULL;
        }
        PyTuple_SET_ITEM(homes, h, t);
    }
    PyObject *releases = refs_tuple(&ir->releases[s->releases], s->nreleases);
    if (releases == NULL) {
        Py_DECREF(homes);
        return NULL;
    }
    return Py_BuildValue("{s:s,s:I,s:I,s:N,s:N}", "kind", _PyTestCapi_TraceSnaps[s->kind],
                         "word", s->word, "raise_entry", s->raise_entry,
                         "homes", homes, "releases", releases);
}

static PyObject *
counts_dict(const _PyTraceIR *ir)
{
    _PyTraceCounts c;
    _PyTraceIR_Count(ir, &c);
    return Py_BuildValue("{s:I,s:I,s:I,s:I,s:I}", "instructions", c.instructions,
                         "guards", c.guards, "loads", c.loads, "refcounts", c.refcounts,
                         "snapshots", c.snapshots);
}

static PyObject *
work_dict(const _PyTraceOptStats *s)
{
    PyObject *d = Py_BuildValue("{s:I}", "emit", s->emit_work);
    for (int i = 0; d != NULL && i < _PyTrace_NPasses && i < _PyTRACE_MAX_PASSES; i++) {
        PyObject *w = PyLong_FromUnsignedLong(s->work[i]);
        if (w == NULL || PyDict_SetItemString(d, _PyTrace_Passes[i].name, w) < 0) {
            Py_XDECREF(w);
            Py_CLEAR(d);
            break;
        }
        Py_DECREF(w);
    }
    return d;
}

PyObject *
_PyTestCapi_TraceOptStats(const _PyTraceOptStats *s)
{
    return Py_BuildValue("{s:N,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I}",
                         "work", work_dict(s),
                         "folds", s->folds, "pure_cse", s->pure_cse,
                         "loads_cse", s->loads_cse, "loads_forwarded", s->loads_forwarded,
                         "guards_elided", s->guards_elided, "dups", s->dups,
                         "closes", s->closes, "pairs", s->pairs, "dead", s->dead,
                         "dead_loads", s->dead_loads, "snaps_shared", s->snaps_shared);
}

/* None, or the message of the verifier and its checks behind the passes */
static PyObject *
verify_text(const _PyTraceIR *ir)
{
    char msg[256];
    if (_PyTraceIR_Verify(ir, msg, sizeof(msg)) < 0 ||
        _PyTraceIR_VerifyPasses(ir, msg, sizeof(msg)) < 0) {
        return PyUnicode_FromString(msg);
    }
    Py_RETURN_NONE;
}

/* The instructions, snapshots and elided guards of ir, as lists */
static int
describe(const _PyTraceIR *ir, PyObject **pins, PyObject **psnaps, PyObject **pelided)
{
    PyObject *ins = PyList_New(ir->nins);
    PyObject *snaps = PyList_New(ir->nsnaps);
    PyObject *elided = PyList_New(ir->nelided);
    if (ins == NULL || snaps == NULL || elided == NULL) {
        goto fail;
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        PyObject *d = describe_ins(ir, k);
        if (d == NULL) {
            goto fail;
        }
        PyList_SET_ITEM(ins, k, d);
    }
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        PyObject *d = describe_snap(ir, i);
        if (d == NULL) {
            goto fail;
        }
        PyList_SET_ITEM(snaps, i, d);
    }
    for (uint32_t i = 0; i < ir->nelided; i++) {
        const _PyTraceElided *e = &ir->elided[i];
        PyObject *t = Py_BuildValue("(IIi)", e->at, (unsigned)e->cond, (int)e->want);
        if (t == NULL) {
            goto fail;
        }
        PyList_SET_ITEM(elided, i, t);
    }
    *pins = ins;
    *psnaps = snaps;
    *pelided = elided;
    return 0;
fail:
    Py_XDECREF(ins);
    Py_XDECREF(snaps);
    Py_XDECREF(elided);
    return -1;
}

/* trace_optimize(instructions, snapshots, passes=ALL, kernel=True) ->
   {"instructions", "snapshots", "elided": the optimized trace;
    "stats": what each pass removed; "before", "after": the counts;
    "verify_before", "verify_after": None or the verifier's message} */
static PyObject *
trace_optimize(PyObject *module, PyObject *args)
{
    PyObject *instructions, *snapshots;
    unsigned int passes = _PyTRACE_PASS_ALL;
    int kernel = 1;
    if (!PyArg_ParseTuple(args, "OO|Ip", &instructions, &snapshots, &passes, &kernel)) {
        return NULL;
    }
    _PyTraceIR *in = _PyTestCapi_TraceBuild(instructions, snapshots, kernel);
    if (in == NULL) {
        return NULL;
    }
    PyObject *before = counts_dict(in);
    PyObject *verify_before = verify_text(in);
    _PyTraceOptStats stats = {0};
    _PyTraceIR *out = replay(in, passes, &stats);
    _PyTraceIR_Free(in);
    if (out == NULL) {
        Py_XDECREF(before);
        Py_XDECREF(verify_before);
        return PyErr_NoMemory();
    }
    /* A refusal (the verifier's, after a pass) is the result's message */
    char why[256];
    int refused = _PyTracePasses_Run(&out, passes, &stats, NULL, why, sizeof(why)) < 0;
    PyObject *ins = NULL, *snaps = NULL, *elided = NULL;
    int described = describe(out, &ins, &snaps, &elided);
    PyObject *after = counts_dict(out);
    PyObject *verify_after = refused ? PyUnicode_FromString(why) : verify_text(out);
    _PyTraceIR_Free(out);
    if (described < 0 || before == NULL || after == NULL || verify_before == NULL ||
        verify_after == NULL) {
        Py_XDECREF(ins);
        Py_XDECREF(snaps);
        Py_XDECREF(elided);
        Py_XDECREF(before);
        Py_XDECREF(after);
        Py_XDECREF(verify_before);
        Py_XDECREF(verify_after);
        return NULL;
    }
    return Py_BuildValue(
        "{s:N,s:N,s:N,s:N,s:N,s:N,s:N,s:N}",
        "instructions", ins, "snapshots", snaps, "elided", elided,
        "stats", _PyTestCapi_TraceOptStats(&stats), "before", before, "after", after,
        "verify_before", verify_before, "verify_after", verify_after);
}

/* trace_set_passes(mask) -> the previous mask: the passes that compilation
   from the log runs (ALL, the default, or 0 for none) */
static PyObject *
trace_set_passes(PyObject *module, PyObject *arg)
{
    unsigned long mask = PyLong_AsUnsignedLong(arg);
    if (mask == (unsigned long)-1 && PyErr_Occurred()) {
        return NULL;
    }
    unsigned old = _PyTraceOpt_Passes();
    _PyTraceOpt_SetPasses((unsigned)mask);
    return PyLong_FromUnsignedLong(old);
}

/* trace_passes() -> [(name, bit, form, cost, counters)]: the registry, in
   its order; form "rules" or "trace", cost "linear" or "nlogn" */
static PyObject *
trace_passes(PyObject *module, PyObject *Py_UNUSED(arg))
{
    PyObject *list = PyList_New(0);
    for (int i = 0; list != NULL && i < _PyTrace_NPasses; i++) {
        const _PyTracePassInfo *p = &_PyTrace_Passes[i];
        PyObject *row = Py_BuildValue(
            "(sIsss)", p->name, p->bit, p->form == _PyTRACE_FORM_RULES ? "rules" : "trace",
            p->cost == _PyTRACE_COST_LINEAR ? "linear" : "nlogn", p->counters);
        if (row == NULL || PyList_Append(list, row) < 0) {
            Py_XDECREF(row);
            Py_CLEAR(list);
            break;
        }
        Py_DECREF(row);
    }
    return list;
}

static const _PyTracePassInfo *
pass_named(const char *name)
{
    for (int i = 0; i < _PyTrace_NPasses; i++) {
        if (strcmp(_PyTrace_Passes[i].name, name) == 0) {
            return &_PyTrace_Passes[i];
        }
    }
    return NULL;
}

/* trace_pass_work(instructions, snapshots, name, kernel=True) -> work: the
   trace through the emitter, and the work of name on it: a rules pass's
   work is the emission's with that pass alone, a whole-trace pass's (and
   "verify"'s, with pass 7) its run on the emitted trace, "allocate" the
   backend's compilation of it */
static PyObject *
trace_pass_work(PyObject *module, PyObject *args)
{
    PyObject *instructions, *snapshots;
    const char *name;
    int kernel = 1;
    if (!PyArg_ParseTuple(args, "OOs|p", &instructions, &snapshots, &name, &kernel)) {
        return NULL;
    }
    const _PyTracePassInfo *info = pass_named(name);
    if (info == NULL && strcmp(name, "allocate") != 0) {
        PyErr_Format(PyExc_ValueError, "no pass %s", name);
        return NULL;
    }
    _PyTraceIR *in = _PyTestCapi_TraceBuild(instructions, snapshots, kernel);
    if (in == NULL) {
        return NULL;
    }
    _PyTraceOptStats stats = {0};
    int rules = info != NULL && info->form == _PyTRACE_FORM_RULES;
    uint64_t before = _PyTraceWork_Total();
    _PyTraceIR *ir = replay(in, rules ? info->bit : _PyTRACE_PASS_ALL, &stats);
    uint64_t work = _PyTraceWork_Total() - before;
    _PyTraceIR_Free(in);
    if (ir == NULL) {
        return PyErr_NoMemory();
    }
    int rc = 0;
    if (!rules) {
        char why[256];
        before = _PyTraceWork_Total();
        if (info == NULL) {
            _PyCompiledTrace *t = _PyTrace_Compile(ir, NULL, 0);
            if (t == NULL) {
                rc = -1;
            }
            else {
                _PyCompiledTrace_Free(t);
            }
        }
        else if (strcmp(name, "verify") == 0) {
            (void)_PyTraceIR_Verify(ir, why, sizeof(why));
            (void)_PyTraceIR_VerifyPasses(ir, why, sizeof(why));
        }
        else {
            rc = _PyTracePasses_RunOne(&ir, name, &stats);
            if (rc < 0) {
                PyErr_NoMemory();
            }
        }
        work = _PyTraceWork_Total() - before;
    }
    _PyTraceIR_Free(ir);
    if (rc < 0) {
        return NULL;
    }
    return PyLong_FromUnsignedLongLong(work);
}

static PyObject *
view_dict(const _PyTraceIR *ir, uint32_t k, const char *name)
{
#define NO_REF_AS_MINUS(r) ((r) == _PyTRACE_NO_REF ? -1 : (long long)(r))
    if (strcmp(name, "trace.Const") == 0) {
        _PyTraceV_trace_Const v = _PyTraceV_trace_Const_of(ir, k);
        return Py_BuildValue("{s:L}", "value", (long long)v.value);
    }
    if (strcmp(name, "trace.Phi") == 0) {
        _PyTraceV_trace_Phi v = _PyTraceV_trace_Phi_of(ir, k);
        return Py_BuildValue("{s:L,s:L}", "entry", NO_REF_AS_MINUS(v.entry), "back",
                             NO_REF_AS_MINUS(v.back));
    }
    if (strcmp(name, "arith.AddChecked") == 0) {
        _PyTraceV_arith_AddChecked v = _PyTraceV_arith_AddChecked_of(ir, k);
        return Py_BuildValue("{s:L,s:L,s:L}", "a", NO_REF_AS_MINUS(v.a), "b",
                             NO_REF_AS_MINUS(v.b), "ncase", (long long)v.ncase);
    }
    if (strcmp(name, "obj.LoadField") == 0) {
        _PyTraceV_obj_LoadField v = _PyTraceV_obj_LoadField_of(ir, k);
        return Py_BuildValue("{s:L,s:L,s:s,s:L}", "obj", NO_REF_AS_MINUS(v.obj), "index",
                             NO_REF_AS_MINUS(v.index), "field", _PyTrace_Fields[v.field].name,
                             "at", (long long)v.at);
    }
    if (strcmp(name, "obj.StoreField") == 0) {
        _PyTraceV_obj_StoreField v = _PyTraceV_obj_StoreField_of(ir, k);
        return Py_BuildValue("{s:L,s:L,s:L,s:s,s:L}", "obj", NO_REF_AS_MINUS(v.obj), "index",
                             NO_REF_AS_MINUS(v.index), "value", NO_REF_AS_MINUS(v.value),
                             "field", _PyTrace_Fields[v.field].name, "at", (long long)v.at);
    }
#undef NO_REF_AS_MINUS
    PyErr_Format(PyExc_ValueError, "no view hook for %s", name);
    return NULL;
}

/* trace_view(instructions, k, op) -> the named operands and immediate of
   instruction k read through the view of op.  An instruction that is not op
   fails the view's assert in an assert build. */
static PyObject *
trace_view(PyObject *module, PyObject *args)
{
    PyObject *instructions;
    unsigned int k;
    const char *name;
    if (!PyArg_ParseTuple(args, "OIs", &instructions, &k, &name)) {
        return NULL;
    }
    PyObject *snapshots = PyList_New(0);
    if (snapshots == NULL) {
        return NULL;
    }
    _PyTraceIR *ir = _PyTestCapi_TraceBuild(instructions, snapshots, 1);
    Py_DECREF(snapshots);
    if (ir == NULL) {
        return NULL;
    }
    if (k >= ir->nins) {
        _PyTraceIR_Free(ir);
        PyErr_SetString(PyExc_IndexError, "no such instruction");
        return NULL;
    }
    PyObject *result = view_dict(ir, k, name);
    _PyTraceIR_Free(ir);
    return result;
}

static PyMethodDef test_methods[] = {
    {"trace_view", trace_view, METH_VARARGS},
    {"trace_optimize", trace_optimize, METH_VARARGS},
    {"trace_passes", trace_passes, METH_NOARGS},
    {"trace_pass_work", trace_pass_work, METH_VARARGS},
    {"trace_set_passes", trace_set_passes, METH_O},
    {NULL},
};

int
_PyTestInternalCapi_Init_TraceOpt(PyObject *module)
{
    if (PyModule_AddFunctions(module, test_methods) < 0) {
        return -1;
    }
    return PyModule_AddIntConstant(module, "TRACE_PASS_ALL", _PyTRACE_PASS_ALL);
}

#else

int
_PyTestInternalCapi_Init_TraceOpt(PyObject *module)
{
    return 0;
}

#endif  // _PY_JIT_SUPPORTED
