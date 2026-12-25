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
#include "jit_trace.h"           // _PyTrace_Compile()
#include "jit_trace_pass.h"
#include "jit_zone.h"

#ifdef _PY_JIT_SUPPORTED

/* The trace ir through the forward rules, into a new trace */
static _PyJitIR *
replay(const _PyJitIR *ir, unsigned passes, _PyTraceOptStats *stats)
{
    _PyJitZone *zone = _PyJitIR_Zone(ir);
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nsnaps = _PyJitIR_NSnaps(ir);
    _PyJitIR *out = _PyJitIR_New(zone, _PyJitIR_IsKernel(ir));
    _PyJitRef *to = _PyJitZone_Alloc(zone, (sp.n + 1) * sizeof(_PyJitRef));
    uint16_t *snap_to = _PyJitZone_Alloc(zone, (nsnaps + 1) * sizeof(uint16_t));
    _PyTraceEmitter *em = out == NULL ? NULL : _PyTraceEmit_New(out, passes);
    if (to == NULL || snap_to == NULL || em == NULL) {
        goto fail;
    }
    memset(snap_to, 0xFF, (nsnaps + 1) * sizeof(uint16_t));
    if (_PyJitIR_CopyFrames(out, ir) < 0) {
        goto fail;
    }
    _PyJitIR_SetLocTab(out, _PyJitIR_LocTab(ir));
    _PyJitIR_SetOpt(out, _PyJitIR_Opt(ir));
    for (uint32_t k = 0; k < sp.n; k++) {
        _PyJitIns proto = sp.ins[k];
        const _PyJitRef *args = _PyJitSpan_Operands(sp, &proto);
        _PyJitRef nargs[_PyJIT_MAX_ARGS + 2];
        for (int i = 0; i < proto.nargs; i++) {
            int back = proto.op == _PyJIT_OP_core_Phi && i == 1;
            nargs[i] = back ? 0 : to[args[i]];
        }
        if (proto.keeper != _PyJIT_NO_REF) {
            proto.keeper = to[proto.keeper];
        }
        if (proto.snap != _PyJIT_NO_SNAP) {
            uint16_t s = proto.snap;
            if (snap_to[s] == _PyJIT_NO_SNAP) {
                const _PyJitSnap *snap = _PyJitIR_Snap(ir, s);
                const _PyJitSnapFrame *in_frames = _PyJitIR_SnapFrames(ir, s);
                const _PyJitHome *in_homes = _PyJitIR_SnapHomes(ir, s);
                JitReleaseList in_rel = _PyJitIR_SnapReleases(ir, s);
                _PyJitSnapFrame frames[_PyTrace_MAX_DEPTH + 1];
                _PyJitHome homes[256];
                _PyJitRef pre_rel[256];
                _PyJitRef post_rel[256];
                if (snap->nhomes > 256 || in_rel.npre > 256 || in_rel.npost > 256 ||
                    snap->nframes > Py_ARRAY_LENGTH(frames)) {
                    goto fail;
                }
                for (uint32_t i = 0; i < snap->nframes; i++) {
                    frames[i] = in_frames[i];
                    frames[i].frame = to[frames[i].frame];
                }
                JitInsSpan out_sp = _PyJitIR_Span(out);
                for (uint32_t h = 0; h < snap->nhomes; h++) {
                    homes[h] = in_homes[h];
                    homes[h].value = to[homes[h].value];
                    /* A counted home of an owner stays counted */
                    if (homes[h].restore != _PyJIT_RESTORE_KEEP &&
                        homes[h].value < out_sp.n &&
                        !(homes[h].restore == _PyJIT_RESTORE_DUP &&
                          out_sp.ins[homes[h].value].own == _PyJIT_OWN_OWNED)) {
                        homes[h].restore = _PyJitIR_RestoreOf(out, homes[h].value);
                    }
                }
                for (uint32_t r = 0; r < in_rel.npre; r++) {
                    pre_rel[r] = to[in_rel.pre[r]];
                }
                for (uint32_t r = 0; r < in_rel.npost; r++) {
                    post_rel[r] = to[in_rel.post[r]];
                }
                JitReleaseList rel = {pre_rel, in_rel.npre, post_rel, in_rel.npost};
                snap_to[s] = _PyJitIR_SnapshotEx(out, snap->kind, snap->word,
                                                 snap->raise_entry, frames, snap->nframes,
                                                 homes, snap->nhomes, rel);
            }
            proto.snap = snap_to[s];
        }
        _PyJitIR_SetCurLoc(out, _PyJitIR_InsLoc(ir, k));
        to[k] = _PyTraceEmit(em, &proto, nargs);
        if (to[k] == _PyJIT_NO_REF) {
            goto fail;
        }
    }
    for (uint32_t k = 0; k < sp.n; k++) {
        if (sp.ins[k].op == _PyJIT_OP_core_Phi) {
            _PyJitIR_SetPhiBack(out, to[k], to[_PyJitV_core_Phi_sp(sp, k).back]);
        }
    }
    *stats = em->stats;
    return out;
fail:
    return NULL;
}

static PyObject *
refs_tuple(const _PyJitRef *refs, uint32_t n)
{
    PyObject *t = PyTuple_New(n);
    for (uint32_t i = 0; t != NULL && i < n; i++) {
        PyObject *v = PyLong_FromLong(refs[i] == _PyJIT_NO_REF ? -1 : (long)refs[i]);
        if (v == NULL) {
            Py_CLEAR(t);
            break;
        }
        PyTuple_SET_ITEM(t, i, v);
    }
    return t;
}

static PyObject *
describe_ins(JitInsSpan sp, uint32_t k)
{
    const _PyJitIns *ins = &sp.ins[k];
    int field_op = _PyJitOp_IsFieldOp(ins->op);
    PyObject *args = refs_tuple(_PyJitSpan_Operands(sp, ins), ins->nargs);
    if (args == NULL) {
        return NULL;
    }
    return Py_BuildValue(
        "{s:s,s:N,s:L,s:i,s:z,s:s,s:s,s:i}",
        "op", _PyJit_Ops[ins->op].name, "args", args, "imm", (long long)ins->imm,
        "snap", ins->snap == _PyJIT_NO_SNAP ? -1 : (int)ins->snap,
        "field", field_op ? _PyJit_Fields[ins->field].name : NULL,
        "rep", _PyTestCapi_TraceReps[ins->rep],
        "own", _PyTestCapi_TraceOwns[ins->own],
        "keeper", ins->keeper == _PyJIT_NO_REF ? -1 : (int)ins->keeper);
}

static PyObject *
releases_tuple(JitReleaseList rel)
{
    uint32_t total = rel.npre + rel.npost;
    PyObject *t = PyTuple_New(total);
    for (uint32_t i = 0; t != NULL && i < total; i++) {
        _PyJitRef r = i < rel.npre ? rel.pre[i] : rel.post[i - rel.npre];
        PyObject *v = PyLong_FromLong(r == _PyJIT_NO_REF ? -1 : (long)r);
        if (v == NULL) {
            Py_CLEAR(t);
            break;
        }
        PyTuple_SET_ITEM(t, i, v);
    }
    return t;
}

static PyObject *
describe_snap(const _PyJitIR *ir, uint32_t i)
{
    const _PyJitSnap *s = _PyJitIR_Snap(ir, (uint16_t)i);
    const _PyJitHome *shomes = _PyJitIR_SnapHomes(ir, (uint16_t)i);
    PyObject *homes = PyTuple_New(s->nhomes);
    if (homes == NULL) {
        return NULL;
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyJitHome *home = &shomes[h];
        PyObject *t = Py_BuildValue("(iiis)", home->slot, home->value, home->frame,
                                    _PyTestCapi_TraceRestores[home->restore]);
        if (t == NULL) {
            Py_DECREF(homes);
            return NULL;
        }
        PyTuple_SET_ITEM(homes, h, t);
    }
    PyObject *releases = releases_tuple(_PyJitIR_SnapReleases(ir, (uint16_t)i));
    if (releases == NULL) {
        Py_DECREF(homes);
        return NULL;
    }
    return Py_BuildValue("{s:s,s:I,s:I,s:N,s:N}", "kind", _PyTestCapi_TraceSnaps[s->kind],
                         "word", s->word, "raise_entry", s->raise_entry,
                         "homes", homes, "releases", releases);
}

static PyObject *
counts_dict(const _PyJitIR *ir)
{
    _PyTraceCounts c;
    _PyJitIR_Count(ir, &c);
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
        if (w == NULL || PyDict_SetItemString(d, _PyTrace_Passes[i].meta.name, w) < 0) {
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
    return Py_BuildValue("{s:N,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I,s:I}",
                         "work", work_dict(s),
                         "folds", s->folds, "pure_cse", s->pure_cse,
                         "loads_cse", s->loads_cse, "loads_forwarded", s->loads_forwarded,
                         "guards_elided", s->guards_elided, "hoisted", s->hoisted,
                         "dups", s->dups,
                         "closes", s->closes, "pairs", s->pairs, "dead", s->dead,
                         "dead_loads", s->dead_loads, "nan_checks", s->nan_checks,
                         "snaps_shared", s->snaps_shared, "sunk", s->sunk,
                         "materialized", s->materialized, "zone_bytes", s->zone_bytes);
}

/* None, or the message of the verifier and its checks behind the passes */
static PyObject *
verify_text(const _PyJitIR *ir)
{
    char msg[256];
    if (_PyJitIR_Verify(ir, msg, sizeof(msg)) < 0 ||
        _PyJitIR_VerifyPasses(ir, msg, sizeof(msg)) < 0) {
        return PyUnicode_FromString(msg);
    }
    Py_RETURN_NONE;
}

/* The instructions, snapshots and elided guards of ir, as lists */
static int
describe(const _PyJitIR *ir, PyObject **pins, PyObject **psnaps, PyObject **pelided)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t nsnaps = _PyJitIR_NSnaps(ir);
    uint32_t nelided = 0;
    const _PyTraceElided *elided_arr = _PyJitIR_Elided(ir, &nelided);
    PyObject *ins = PyList_New(sp.n);
    PyObject *snaps = PyList_New(nsnaps);
    PyObject *elided = PyList_New(nelided);
    if (ins == NULL || snaps == NULL || elided == NULL) {
        goto fail;
    }
    for (uint32_t k = 0; k < sp.n; k++) {
        PyObject *d = describe_ins(sp, k);
        if (d == NULL) {
            goto fail;
        }
        PyList_SET_ITEM(ins, k, d);
    }
    for (uint32_t i = 0; i < nsnaps; i++) {
        PyObject *d = describe_snap(ir, i);
        if (d == NULL) {
            goto fail;
        }
        PyList_SET_ITEM(snaps, i, d);
    }
    for (uint32_t i = 0; i < nelided; i++) {
        const _PyTraceElided *e = &elided_arr[i];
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
trace_optimize_in(_PyJitZone *zone, PyObject *module, PyObject *args)
{
    PyObject *instructions, *snapshots;
    unsigned int passes = _PyTRACE_PASS_ALL;
    int kernel = 1;
    if (!PyArg_ParseTuple(args, "OO|Ip", &instructions, &snapshots, &passes, &kernel)) {
        return NULL;
    }
    _PyJitIR *in = _PyTestCapi_TraceBuild(zone, instructions, snapshots, kernel);
    if (in == NULL) {
        return NULL;
    }
    PyObject *before = counts_dict(in);
    PyObject *verify_before = verify_text(in);
    _PyTraceOptStats stats = {0};
    _PyJitIR *out = replay(in, passes, &stats);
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



static PyObject *
trace_optimize(PyObject *module, PyObject *args)
{
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *result = trace_optimize_in(&zone, module, args);
    _PyJitZone_Fini(&zone);
    return result;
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
            "(sIsss)", p->meta.name, p->meta.bit,
            _PyJitPassMeta_IsRules(&p->meta) ? "rules" : "trace",
            _PyJitPassMeta_IsNLogN(&p->meta) ? "nlogn" : "linear",
            p->counters);
        if (row == NULL || PyList_Append(list, row) < 0) {
            Py_XDECREF(row);
            Py_CLEAR(list);
            break;
        }
        Py_DECREF(row);
    }
    return list;
}

/* trace_rules(op) -> [(name, pass bit, operands_only)]: the rules of an op
   (a name of the op table), in the order the emitter runs them */
static PyObject *
trace_rules(PyObject *module, PyObject *arg)
{
    const char *name = PyUnicode_AsUTF8(arg);
    if (name == NULL) {
        return NULL;
    }
    for (int op = 0; op < _PyJIT_OP_COUNT; op++) {
        if (strcmp(_PyJit_Ops[op].name, name) != 0) {
            continue;
        }
        PyObject *list = PyList_New(0);
        for (int i = 0; list != NULL && i < _PyTraceEmit_NRules(op); i++) {
            const _PyTraceRule *rule = _PyTraceEmit_Rule(op, i);
            PyObject *row = Py_BuildValue("(sIi)", rule->name, rule->pass, rule->operands_only);
            if (row == NULL || PyList_Append(list, row) < 0) {
                Py_XDECREF(row);
                Py_CLEAR(list);
                break;
            }
            Py_DECREF(row);
        }
        return list;
    }
    PyErr_Format(PyExc_LookupError, "no op %s", name);
    return NULL;
}

static const _PyTracePassInfo *
pass_named(const char *name)
{
    for (int i = 0; i < _PyTrace_NPasses; i++) {
        if (strcmp(_PyTrace_Passes[i].meta.name, name) == 0) {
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
trace_pass_work_in(_PyJitZone *zone, PyObject *module, PyObject *args)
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
    _PyJitIR *in = _PyTestCapi_TraceBuild(zone, instructions, snapshots, kernel);
    if (in == NULL) {
        return NULL;
    }
    _PyTraceOptStats stats = {0};
    int rules = info != NULL && _PyJitPassMeta_IsRules(&info->meta);
    uint64_t before = _PyTraceWork_Total();
    _PyJitIR *ir = replay(in, rules ? info->meta.bit : _PyTRACE_PASS_ALL, &stats);
    uint64_t work = _PyTraceWork_Total() - before;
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
            (void)_PyJitIR_Verify(ir, why, sizeof(why));
            (void)_PyJitIR_VerifyPasses(ir, why, sizeof(why));
        }
        else {
            rc = _PyTracePasses_RunOne(&ir, name, &stats);
            if (rc < 0) {
                PyErr_NoMemory();
            }
        }
        work = _PyTraceWork_Total() - before;
    }
    if (rc < 0) {
        return NULL;
    }
    return PyLong_FromUnsignedLongLong(work);
}

static PyObject *
trace_pass_work(PyObject *module, PyObject *args)
{
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *result = trace_pass_work_in(&zone, module, args);
    _PyJitZone_Fini(&zone);
    return result;
}

/* ---- The compile zone (Include/internal/pycore_jit_zone.h) ----------- */

static PyObject *
zone_state(const _PyJitZone *z)
{
    return Py_BuildValue("{s:n,s:I,s:n}", "used", (Py_ssize_t)z->used, "nchunks",
                         (unsigned)z->nchunks, "retained", (Py_ssize_t)z->retained);
}

typedef struct {
    uint32_t *items;
    uint32_t len, cap;
} zone_vector;

/* trace_zone_vectors(nvec, items) -> dict: grow nvec vectors in one zone to
   items entries each, round robin, so that each growth finds another
   vector's block after its own.  "ok": every vector holds what was written,
   is 16-byte aligned and zero past its length; "before", "after": the
   zone's state before and after Reset. */
static PyObject *
trace_zone_vectors(PyObject *module, PyObject *args)
{
    unsigned int nvec, items;
    if (!PyArg_ParseTuple(args, "II", &nvec, &items)) {
        return NULL;
    }
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    zone_vector *v = PyMem_RawCalloc(nvec ? nvec : 1, sizeof(*v));
    if (v == NULL) {
        return PyErr_NoMemory();
    }
    int ok = 1;
    for (unsigned i = 0; i < items && ok; i++) {
        for (unsigned j = 0; j < nvec; j++) {
            if (_PyJitZone_Reserve(&zone, (void **)&v[j].items, &v[j].cap, v[j].len, 1,
                                     sizeof(uint32_t)) < 0) {
                ok = 0;
                break;
            }
            v[j].items[v[j].len++] = i * nvec + j;
        }
    }
    for (unsigned j = 0; j < nvec && ok; j++) {
        ok = ((uintptr_t)v[j].items & 15) == 0;
        for (uint32_t i = 0; i < v[j].cap && ok; i++) {
            ok = v[j].items[i] == (i < v[j].len ? i * nvec + j : 0);
        }
    }
    PyMem_RawFree(v);
    PyObject *before = zone_state(&zone);
    _PyJitZone_Reset(&zone);
    PyObject *after = zone_state(&zone);
    _PyJitZone_Fini(&zone);
    return Py_BuildValue("{s:O,s:N,s:N}", "ok", ok ? Py_True : Py_False, "before", before,
                         "after", after);
}

/* trace_zone_alloc(size) -> dict: one allocation of size bytes, dirtied,
   then Reset and the same size again.  "zeroed", "aligned": of both;
   "before", "after": the state with the block and after Reset. */
static PyObject *
trace_zone_alloc(PyObject *module, PyObject *arg)
{
    Py_ssize_t size = PyLong_AsSsize_t(arg);
    if (size < 0) {
        return NULL;
    }
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    int zeroed = 1, aligned = 1;
    char *p = _PyJitZone_Alloc(&zone, size);
    if (p == NULL) {
        return PyErr_NoMemory();
    }
    for (int round = 0; round < 2; round++) {
        aligned &= ((uintptr_t)p & 15) == 0;
        for (Py_ssize_t i = 0; i < size; i++) {
            zeroed &= p[i] == 0;
        }
        memset(p, 0xA5, size);
        if (round == 0) {
            _PyJitZone_Reset(&zone);
            p = _PyJitZone_Alloc(&zone, size);
            if (p == NULL) {
                return PyErr_NoMemory();
            }
        }
    }
    PyObject *before = zone_state(&zone);
    _PyJitZone_Reset(&zone);
    PyObject *after = zone_state(&zone);
    _PyJitZone_Fini(&zone);
    return Py_BuildValue("{s:O,s:O,s:N,s:N}", "zeroed", zeroed ? Py_True : Py_False,
                         "aligned", aligned ? Py_True : Py_False, "before", before,
                         "after", after);
}

/* trace_zone_rounds(rounds, bytes) -> [nchunks]: in each round, take bytes
   in 1000-byte pieces, then Reset; the chunks each round ended with */
static PyObject *
trace_zone_rounds(PyObject *module, PyObject *args)
{
    unsigned int rounds;
    Py_ssize_t bytes;
    if (!PyArg_ParseTuple(args, "In", &rounds, &bytes)) {
        return NULL;
    }
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *list = PyList_New(0);
    for (unsigned r = 0; list != NULL && r < rounds; r++) {
        for (Py_ssize_t done = 0; done < bytes; done += 1000) {
            if (_PyJitZone_Alloc(&zone, 1000) == NULL) {
                Py_CLEAR(list);
                PyErr_NoMemory();
                break;
            }
        }
        PyObject *n = list == NULL ? NULL : PyLong_FromUnsignedLong(zone.nchunks);
        if (n == NULL || PyList_Append(list, n) < 0) {
            Py_XDECREF(n);
            Py_CLEAR(list);
            break;
        }
        Py_DECREF(n);
        _PyJitZone_Reset(&zone);
    }
    _PyJitZone_Fini(&zone);
    return list;
}

static PyObject *
view_dict(const _PyJitIR *ir, uint32_t k, const char *name)
{
#define NO_REF_AS_MINUS(r) ((r) == _PyJIT_NO_REF ? -1 : (long long)(r))
    if (strcmp(name, "core.Const") == 0) {
        _PyJitV_core_Const v = _PyJitV_core_Const_of(ir, k);
        return Py_BuildValue("{s:L}", "value", (long long)v.value);
    }
    if (strcmp(name, "core.Phi") == 0) {
        _PyJitV_core_Phi v = _PyJitV_core_Phi_of(ir, k);
        return Py_BuildValue("{s:L,s:L}", "entry", NO_REF_AS_MINUS(v.entry), "back",
                             NO_REF_AS_MINUS(v.back));
    }
    if (strcmp(name, "arith.AddChecked") == 0) {
        _PyJitV_arith_AddChecked v = _PyJitV_arith_AddChecked_of(ir, k);
        return Py_BuildValue("{s:L,s:L,s:L}", "a", NO_REF_AS_MINUS(v.a), "b",
                             NO_REF_AS_MINUS(v.b), "ncase", (long long)v.ncase);
    }
    if (strcmp(name, "obj.LoadField") == 0) {
        _PyJitV_obj_LoadField v = _PyJitV_obj_LoadField_of(ir, k);
        return Py_BuildValue("{s:L,s:L,s:s,s:L}", "obj", NO_REF_AS_MINUS(v.obj), "index",
                             NO_REF_AS_MINUS(v.index), "field", _PyJit_Fields[v.field].name,
                             "at", (long long)v.at);
    }
    if (strcmp(name, "obj.StoreField") == 0) {
        _PyJitV_obj_StoreField v = _PyJitV_obj_StoreField_of(ir, k);
        return Py_BuildValue("{s:L,s:L,s:L,s:s,s:L}", "obj", NO_REF_AS_MINUS(v.obj), "index",
                             NO_REF_AS_MINUS(v.index), "value", NO_REF_AS_MINUS(v.value),
                             "field", _PyJit_Fields[v.field].name, "at", (long long)v.at);
    }
    if (strcmp(name, "frame.LoadSlot") == 0) {
        _PyJitV_frame_LoadSlot v = _PyJitV_frame_LoadSlot_of(ir, k);
        return Py_BuildValue("{s:L,s:L,s:L}", "frame", NO_REF_AS_MINUS(v.frame),
                             "index", NO_REF_AS_MINUS(v.index),
                             "slot", (long long)v.slot);
    }
    if (strcmp(name, "frame.WriteSlot") == 0) {
        _PyJitV_frame_WriteSlot v = _PyJitV_frame_WriteSlot_of(ir, k);
        return Py_BuildValue("{s:L,s:L,s:L,s:L}", "frame", NO_REF_AS_MINUS(v.frame),
                             "index", NO_REF_AS_MINUS(v.index),
                             "value", NO_REF_AS_MINUS(v.value),
                             "slot", (long long)v.slot);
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
    _PyJitZone zone;
    _PyJitZone_Init(&zone);
    PyObject *result = NULL;
    _PyJitIR *ir = _PyTestCapi_TraceBuild(&zone, instructions, snapshots, 1);
    Py_DECREF(snapshots);
    if (ir == NULL) {
        _PyJitZone_Fini(&zone);
        return NULL;
    }
    if (k >= _PyJitIR_NIns(ir)) {
        PyErr_SetString(PyExc_IndexError, "no such instruction");
    }
    else {
        result = view_dict(ir, k, name);
    }
    _PyJitZone_Fini(&zone);
    return result;
}

static PyMethodDef test_methods[] = {
    {"trace_zone_vectors", trace_zone_vectors, METH_VARARGS},
    {"trace_zone_alloc", trace_zone_alloc, METH_O},
    {"trace_zone_rounds", trace_zone_rounds, METH_VARARGS},
    {"trace_view", trace_view, METH_VARARGS},
    {"trace_optimize", trace_optimize, METH_VARARGS},
    {"trace_passes", trace_passes, METH_NOARGS},
    {"trace_rules", trace_rules, METH_O},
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
