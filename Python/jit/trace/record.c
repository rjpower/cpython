/*
 * Per-thread path recorder (_PyTrace_StartRecording, _PyTrace_StartSide,
 * _PyTrace_RecordWord) capturing executed IR words, ROP arms, inlined frame
 * transitions, residual calls, case trails, and operand type/tag facts into
 * _PyTraceLog.
 *
 * _PyTrace_StartRecording() arms the thread's recorder on a hot backedge
 * and enables the observing evaluator bit; nested C activations run outside
 * the recorder. Recording stays bound to root_caller (checked by pointer
 * identity to detect fiber switches) and closes when the root frame reaches
 * header at depth 0, passing the log to _PyTrace_Recorded(). Admission
 * thresholds and backoff policy live in policy.c.
 */

#include "Python.h"
#include "pycore_ceval.h"         // _Py_set_eval_breaker_bit()
#include "pycore_code.h"          // _PyCode_IsObserved()
#include "pycore_dict.h"          // PyDictValues
#include "pycore_interpframe.h"   // _PyFrame_GetCode()
#include "pycore_ir.h"            // IR_HANDLER()
#include "pycore_jit.h"           // _PyJitUnit_CanRejoin()
#include "pycore_object.h"        // _PyObject_InlineValues()
#include "pycore_pyerrors.h"      // _PyErr_GetRaisedException()
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_rop_metadata.h"  // _PyRop_ArmLog
#include "pycore_tstate.h"        // _PyThreadStateImpl
#include "pycore_typeobject.h"    // _PyType_LookupByVersion()
#include "pycore_value.h"         // PyValue
#include "jit_log.h"       // _PyJitLog_*, JIT_LOG_CONT()
#include "jit_trace.h"
#include "internal.h"
#include "jit_ir.h"       // _PyJitIR
#include "jit_intrinsic_emit.h" // _PyJitIntrinsic_ClassifyMemViewFormat()
#include "jit_simplify.h"  // _PyJitFold_CallRow()
#include "jit_zone.h"     // _PyJitZone

#include <stdio.h>

#if _Py_TRACE_RECORDING

static_assert(ROP_LOG_OPERANDS == _PyTrace_FACTS,
              "the generator logs the operands an entry holds");

/* The recorder of one thread: the frames of the recorded stack and the log */
typedef struct _PyTraceRecorder {
    _PyInstr *header;
    /* The frames entered in place, stack[0] the root, and the code index of
     * each; root_caller is stack[0]->previous at start (compared by pointer
     * identity only, never dereferenced) to distinguish a normal return from
     * a C-level fiber/greenlet stack switch. */
    _PyInterpreterFrame *stack[_PyTrace_MAX_DEPTH + 1];
    _PyInterpreterFrame *root_caller;
    uint8_t root_owner;
    uint8_t stack_code[_PyTrace_MAX_DEPTH + 1];
    int depth;
    /* A residual callee entered from stack[depth] runs unrecorded until
     * control is back in stack[depth] */
    int residual;
    uint8_t residual_code;
    /* The word that runs was logged: IR_LOG_CASE writes its trail */
    int logging;
    /* The callee of the generic call word just logged, if its classification
     * (classify_callee) found one that the log compiler can inline: the exact
     * arm that stands for the word and the entry it describes */
    uint16_t callee_arm;
    _PyFbCall callee;
    /* Root-local call words demoted to residual on thrash for the active loop
     * entry, copied at recording start so depth-0 call checks stay O(1). */
    uint32_t residual_words[_PyTRACE_MAX_RESIDUAL_SITES];
    uint8_t nresidual_words;
    /* Number of nested inner-loop backedges taken at depth 0 during this
     * recording without returning to rec->header. */
    uint32_t inner_backedges;
    /* The instrumentation version (the eval breaker's high bits) at start */
    uintptr_t version;
    /* Monotonic timestamp when recording started (nanoseconds) */
    PyTime_t start_ns;
    /* Whether log.codes[0..ncodes-1] currently hold strong references (1 while
     * recording and compiling, 0 after end_recording() drops them).  When 0,
     * _PyTrace_LastLog() validates the borrowed pointers against
     * interp->_code_object_generation == code_gen before returning &log. */
    uint8_t codes_owned;
    uint64_t code_gen;
    uint64_t log_seq;
    /* The memory of the compilation of a closed log, kept between
     * compilations: its first chunk stays, so that a steady state does not
     * call malloc */
    _PyJitZone zone;
    _PyTraceLog log;
} _PyTraceRecorder;

static const char *const status_names[_PyTrace_STATUS_COUNT] = {
    [_PyTrace_RECORDING] = "recording",
    [_PyTrace_CLOSED] = "closed",
    [_PyTrace_ABORT_RETURN] = "return",
    [_PyTrace_ABORT_RAISE] = "raise",
    [_PyTrace_ABORT_GENERATOR] = "generator",
    [_PyTrace_ABORT_OBSERVED] = "observed",
    [_PyTrace_ABORT_LENGTH] = "length",
    [_PyTrace_ABORT_MONITORING] = "monitoring",
    [_PyTrace_ABORT_PENDING] = "pending",
    [_PyTrace_ABORT_CASES] = "cases",
    [_PyTrace_ABORT_LEAVES] = "leaves",
    [_PyTrace_ABORT_DECLINED] = "declined",
    [_PyTrace_ABORT_REFUSED] = "refused",
    [_PyTrace_ABORT_BACKEND] = "backend",
    [_PyTrace_ABORT_FRAME] = "frame",
    [_PyTrace_ABORT_THRASH] = "thrash",
    [_PyTrace_ABORT_FIBER_SWITCH] = "fiber_switch",
};

static const char *const event_names[] = {
    [_PyTrace_EVENT_NONE] = "none",
    [_PyTrace_EVENT_ENTER] = "enter",
    [_PyTrace_EVENT_RETURN] = "return",
    [_PyTrace_EVENT_RESIDUAL] = "residual",
};

static const char *const tag_names[] = {
    [_PyTrace_TAG_ABSENT] = "absent",
    [_PyTrace_TAG_NULL] = "null",
    [_PyTrace_TAG_INT] = "int",
    [_PyTrace_TAG_FLOAT] = "float",
    [_PyTrace_TAG_INDEX] = "index",
    [_PyTrace_TAG_IMMORTAL] = "immortal",
    [_PyTrace_TAG_OBJECT] = "object",
};

const char *
_PyTrace_StatusName(int status)
{
    if (status < 0 || status >= _PyTrace_STATUS_COUNT) {
        return "?";
    }
    return status_names[status];
}

static void
release_codes(_PyTraceRecorder *rec)
{
    _PyTraceLog *log = &rec->log;
    if (rec->codes_owned) {
        rec->codes_owned = 0;
        for (int i = 0; i < log->ncodes; i++) {
            Py_CLEAR(log->codes[i].code);
        }
    }
    else {
        for (int i = 0; i < log->ncodes; i++) {
            log->codes[i].code = NULL;
        }
    }
    log->ncodes = 0;
}

/* Drop strong references to recorded code objects once _PyTrace_Recorded()
 * finishes so dead code objects are not retained by the thread's recorder.
 * Keep the borrowed code pointers readable by _PyTrace_LastLog() as long as
 * interp->_code_object_generation has not advanced (no code object destroyed). */
static void
unown_codes(PyThreadState *tstate, _PyTraceRecorder *rec)
{
    if (!rec->codes_owned) {
        return;
    }
    int n = rec->log.ncodes;
    PyCodeObject *refs[_PyTrace_MAX_CODES];
    for (int i = 0; i < n; i++) {
        refs[i] = rec->log.codes[i].code;
    }
    rec->codes_owned = 0;
    uint64_t seq = rec->log_seq;
    uint64_t gen = _Py_atomic_load_uint64_relaxed(
        &tstate->interp->_code_object_generation);
    rec->code_gen = gen;
    PyObject *saved_exc = _PyErr_GetRaisedException(tstate);
    for (int i = 0; i < n; i++) {
        Py_XDECREF(refs[i]);
    }
    if (saved_exc != NULL) {
        _PyErr_SetRaisedException(tstate, saved_exc);
    }
    if (rec->log_seq == seq && !rec->codes_owned &&
        _Py_atomic_load_uint64_relaxed(
            &tstate->interp->_code_object_generation) != gen)
    {
        release_codes(rec);
    }
}

/* The index of code in the log's code table, added with a strong reference
 * if new; -1 when the table is full */
static int
code_index(_PyTraceLog *log, PyCodeObject *code, uint32_t func_version)
{
    for (int i = 0; i < log->ncodes; i++) {
        if (log->codes[i].code == code) {
            return i;
        }
    }
    if (log->ncodes == _PyTrace_MAX_CODES) {
        return -1;
    }
    log->codes[log->ncodes] = (_PyTraceCode){
        (PyCodeObject *)Py_NewRef(code), func_version};
    return log->ncodes++;
}

static uint32_t
frame_func_version(_PyInterpreterFrame *frame)
{
    PyObject *func = (PyObject *)frame->f_funcobj;
    if (func == NULL || !PyFunction_Check(func)) {
        return 0;
    }
    return ((PyFunctionObject *)func)->func_version;
}

/* Arm the recorder for a recording over stack frames[0..nframes-1] that closes
 * at header in frames[0] (a loop's or a side trace's), or NULL when refused */
static _PyTraceRecorder *
start(PyThreadState *tstate, _PyInterpreterFrame *const *frames, uint32_t nframes,
      _PyInstr *header, uint32_t backedge)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    if (impl->trace_recording || nframes < 1 || nframes > _PyTrace_MAX_DEPTH + 1) {
        return NULL;
    }
    for (uint32_t i = 0; i < nframes; i++) {
        if (frames[i]->owner == FRAME_OWNED_BY_INTERPRETER) {
            return NULL;
        }
        if (_PyCode_IsObserved(_PyFrame_GetCode(frames[i]))) {
            return NULL;
        }
    }
    _PyTraceRecorder *rec = impl->trace_recorder;
    if (rec == NULL) {
        rec = PyMem_RawCalloc(1, sizeof(*rec));
        if (rec == NULL) {
            return NULL;
        }
        impl->trace_recorder = rec;
    }
    release_codes(rec);
    rec->log_seq++;
    rec->codes_owned = 1;
    rec->log.status = _PyTrace_RECORDING;
    rec->log.nentries = 0;
    rec->log.side = 0;
    rec->log.side_depth = (uint8_t)(nframes - 1);
    rec->log.side_parent = NULL;
    rec->log.nkinds = 0;
    rec->log.header = (uint32_t)(header - frames[0]->ir_words);
    rec->log.backedge = backedge;
    rec->log.record_ns = 0;
    rec->start_ns = 0;
    (void)PyTime_MonotonicRaw(&rec->start_ns);
    for (uint32_t i = 0; i < nframes; i++) {
        PyCodeObject *code = _PyFrame_GetCode(frames[i]);
        int ci = code_index(&rec->log, code, frame_func_version(frames[i]));
        assert(ci >= 0);
        rec->stack[i] = frames[i];
        rec->stack_code[i] = (uint8_t)ci;
        if (i > 0) {
            rec->log.side_frames[i - 1] = (_PyTraceSideFrame){.code = (uint8_t)ci};
        }
    }
    rec->header = header;
    rec->root_caller = frames[0]->previous;
    rec->root_owner = (uint8_t)frames[0]->owner;
    rec->depth = (int)(nframes - 1);
    rec->residual = 0;
    rec->logging = 0;
    rec->callee_arm = 0;
    rec->log.ncallees = 0;
    rec->nresidual_words = 0;
    rec->inner_backedges = 0;
    if (tstate->interp->ceval.trace != NULL) {
        _PyTraceEntry *entry = _PyTrace_Lookup(tstate->interp,
                                               _PyFrame_Exec(frames[0]), backedge);
        if (entry != NULL && entry->nresidual_words > 0) {
            rec->nresidual_words = entry->nresidual_words;
            memcpy(rec->residual_words, entry->residual_words,
                   (size_t)entry->nresidual_words * sizeof(rec->residual_words[0]));
        }
    }
    rec->version = _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker)
                   & ~_PY_EVAL_EVENTS_MASK;
    impl->trace_activation = impl->eval_activation;
    impl->trace_recording = 1;
    return rec;
}

int
_PyTrace_StartRecording(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        _PyInstr *header, uint32_t backedge)
{
    return start(tstate, &frame, 1, header, backedge) != NULL ? 0 : -1;
}

_PyTraceLog *
_PyTrace_StartSide(PyThreadState *tstate, _PyInterpreterFrame *const *frames,
                   uint32_t nframes, _PyInstr *header, uint32_t backedge)
{
    _PyTraceRecorder *rec = start(tstate, frames, nframes, header, backedge);
    return rec != NULL ? &rec->log : NULL;
}

/* Recording ends with status: the bit clears, the log takes its final form
 * and goes to _PyTrace_Recorded().  Redirect the thread's frame stack back
 * out of the observing evaluator unconditionally so neither generator frames,
 * ancestor frames, nor fiber/coroutine stacks (e.g. greenlet.switch()) can
 * remain trapped in observing mode after recording aborts or closes. */
static int
end_recording(PyThreadState *tstate, _PyTraceRecorder *rec, int status)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    impl->trace_recording = 0;
    impl->trace_activation = NULL;
    rec->logging = 0;
    rec->log.status = status;
    PyTime_t end_ns = 0;
    if (rec->start_ns > 0 && PyTime_MonotonicRaw(&end_ns) == 0 &&
        end_ns > rec->start_ns)
    {
        rec->log.record_ns = (uint64_t)(end_ns - rec->start_ns);
    }
    PyObject *saved_exc = _PyErr_GetRaisedException(tstate);
    if (_PyEval_RedirectThread(tstate) < 0) {
        /* Out of memory: the frames stay where they are, which is
         * slow but correct */
        PyErr_Clear();
    }
    if (saved_exc != NULL) {
        _PyErr_SetRaisedException(tstate, saved_exc);
    }
    _PyTrace_Recorded(tstate, &rec->log);
    unown_codes(tstate, rec);
    return 1;
}

static uint8_t
tag_of(PyValue v)
{
    if (PyValue_IsNull(v)) {
        return _PyTrace_TAG_NULL;
    }
    if (PyValue_IsInlineInt(v)) {
        return _PyTrace_TAG_INT;
    }
    if (PyValue_IsInlineFloat(v)) {
        return _PyTrace_TAG_FLOAT;
    }
    if (PyValue_IsTaggedIndex(v)) {
        return _PyTrace_TAG_INDEX;
    }
    return _PyValue_PointerOwnsCount(v) ? _PyTrace_TAG_OBJECT : _PyTrace_TAG_IMMORTAL;
}

const char *
_PyTrace_FactOperandName(int handler, int position, char *buf, size_t size)
{
    if (position >= ROP_LOG_CALL_SELF) {
        PyOS_snprintf(buf, size, "args[%d]", position - ROP_LOG_CALL_ELEMENT);
        return buf;
    }
    const _PyRopFamily *family =
        &_PyRop_Families[_PyRop_Arms[handler - ROP_FIRST_HANDLER].family];
    return family->operands[position].name;
}

/* The facts of the operands that the arm at word logs (_PyRop_ArmLog) */
static void
log_facts(_PyTraceLogEntry *e, _PyInterpreterFrame *frame, const _PyInstr *word)
{
    e->nfacts = 0;
    int handler = e->arm;
    if (handler < ROP_FIRST_HANDLER || handler >= ROP_FIRST_HANDLER + ROP_NUM_HANDLERS) {
        return;
    }
    const _PyRopArmLog *spec = &_PyRop_ArmLog[handler - ROP_FIRST_HANDLER];
    if (spec->noperands == 0) {
        /* Nothing to read: the frame may be unstarted (py.Start) */
        return;
    }
    int nslots = _PyFrame_NumSlots(frame);
    for (int i = 0; i < spec->noperands; i++) {
        const _PyRopLogOperand *op = &spec->operands[i];
        _PyTraceFact *f = &e->facts[e->nfacts++];
        *f = (_PyTraceFact){0};
        f->operand = op->position;
        int slot;
        if (op->position >= ROP_LOG_CALL_SELF) {
            slot = _PyIR_CallOperand(word, _PyIR_CallHasSelf(word[0]) +
                                           op->position - ROP_LOG_CALL_ELEMENT);
        }
        else {
            uint64_t bits = word[op->offset / 64] >> (op->offset % 64);
            slot = (int)(bits & ((UINT64_C(1) << op->bits) - 1));
        }
        if (slot >= nslots) {
            /* An optional operand that the word leaves out */
            f->tag = _PyTrace_TAG_ABSENT;
            continue;
        }
        PyValue v = frame->slots[slot];
        f->tag = tag_of(v);
        if (f->tag != _PyTrace_TAG_IMMORTAL && f->tag != _PyTrace_TAG_OBJECT) {
            continue;
        }
        PyObject *o = PyValue_AsKnownObjectBorrow(v);
        PyTypeObject *type = Py_TYPE(o);
        f->type = (uintptr_t)type;
        f->type_version = FT_ATOMIC_LOAD_UINT32_RELAXED(type->tp_version_tag);
        if (!(type->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
            _Py_IsImmortal((PyObject *)type))
        {
            f->type_flags |= _PyTrace_TF_STATIC;
        }
        if (type != &PyDict_Type &&
            (type->tp_flags & Py_TPFLAGS_DICT_SUBCLASS) != 0)
        {
            f->type_flags |= _PyTrace_TF_DICT_SUBCLASS;
        }
        /* The facts of the type at that version: the rows that decide them
         * (lib/facts.rop), run on the operand */
        uint64_t bits = v.bits;
        for (int b = 0; b < _PyJIT_FACT_COUNT; b++) {
            const _PyJitFactInfo *info = &_PyJit_Facts[b];
            _PyTraceRet ret;
            if (info->versioned && _PyJitFold_CallRow(info->decider, &bits, &ret) == 0 &&
                (ret.payload & 1)) {
                f->versioned |= UINT32_C(1) << b;
            }
        }
        if (op->shape && (type->tp_flags & Py_TPFLAGS_INLINE_VALUES)) {
            PyDictValues *values = _PyObject_InlineValues(o);
            if (values->valid) {
                f->shape = (uint16_t)(values->shape + 1);
            }
        }
        if (type == &PyUnicode_Type) {
            if (PyUnicode_IS_COMPACT_ASCII(o)) {
                f->aux = _PyTrace_AUX_ASCII_STR;
            }
        }
        else if (type == &PyMemoryView_Type) {
            switch (_PyJitIntrinsic_ClassifyMemViewFormat(o, 0)) {
                case _PyJIT_BUF_FMT_F64: f->aux = _PyTrace_AUX_MV_F64; break;
                case _PyJIT_BUF_FMT_I64: f->aux = _PyTrace_AUX_MV_I64; break;
                case _PyJIT_BUF_FMT_I32: f->aux = _PyTrace_AUX_MV_I32; break;
                case _PyJIT_BUF_FMT_U8:  f->aux = _PyTrace_AUX_MV_U8;  break;
                default: break;
            }
        }
    }
}

static int
arm_inlines(int arm)
{
    return _PyRop_Arms[arm - ROP_FIRST_HANDLER].inlines ||
           arm == ROP_HANDLER_GetItem_Getitem;
}

static int
is_residual_word(const _PyTraceRecorder *rec, uint32_t word)
{
    for (uint8_t i = 0; i < rec->nresidual_words; i++) {
        if (rec->residual_words[i] == word) {
            return 1;
        }
    }
    return 0;
}

/* Return 1 if word is the header of another loop in exec that does not enclose
 * own_header (a sibling or nested inner loop).  Enclosing outer loops remain
 * open so a bridging side trace can step through one outer iteration and close
 * directly back to own_header. */
static int
is_sibling_loop_header(const _PyCodeExec *exec, uint32_t word,
                       uint32_t own_header)
{
    if (exec == NULL || word == own_header) {
        return 0;
    }
    int is_header = 0;
    int encloses = 0;
    for (const _PyTraceEntry *e = exec->trace_entries;
         e != NULL; e = e->code_next)
    {
        uint32_t eh = e->header;
        if (eh == UINT32_MAX && e->site.slot != NULL) {
            eh = e->site.slot->header;
        }
        if (eh == word) {
            is_header = 1;
            if (word < own_header && e->word >= own_header) {
                encloses = 1;
            }
        }
    }
    return is_header && !encloses;
}

/* The frame event of the word at next_instr of frame against the recorded
 * stack, which it updates.  Returns the status that ends recording, or
 * _PyTrace_RECORDING with *event and *code set; *code is -1 for a word that
 * a residual callee runs, which is not logged. */
static int
frame_event(PyThreadState *tstate, _PyTraceRecorder *rec, _PyInterpreterFrame *frame,
            int *event, int *code)
{
    int d = rec->depth;
    if (frame == rec->stack[d]) {
        *code = rec->stack_code[d];
        *event = _PyTrace_EVENT_NONE;
        if (rec->residual) {
            rec->residual = 0;
            *code = rec->residual_code;
            *event = _PyTrace_EVENT_RESIDUAL;
        }
        return _PyTrace_RECORDING;
    }
    if (rec->residual) {
        /* Still in the residual callee, or deeper; a return below the
         * recorded frame is caught when control reaches a recorded frame */
        for (int j = d - 1; j >= 0; j--) {
            if (frame == rec->stack[j]) {
                return _PyTrace_ABORT_RAISE;
            }
        }
        *code = -1;
        return _PyTrace_RECORDING;
    }
    /* A return of one level, or of several, which an unwind makes */
    for (int j = d - 1; j >= 0; j--) {
        if (frame == rec->stack[j]) {
            rec->depth = j;
            *code = rec->stack_code[j];
            *event = _PyTrace_EVENT_RETURN;
            return _PyTrace_RECORDING;
        }
    }
    /* An entry of a level in place */
    int levels = 0;
    for (_PyInterpreterFrame *f = frame; f != NULL; f = f->previous) {
        if (f == rec->stack[d]) {
            break;
        }
        if (f->owner == FRAME_OWNED_BY_INTERPRETER) {
            levels = -1;
            break;
        }
        levels++;
    }
    if (levels <= 0) {
        /* Below the root: it returned, yielded, or switched to an unrelated
         * fiber/greenlet stack via a C stack-switching call. */
        if (rec->root_owner == FRAME_OWNED_BY_GENERATOR) {
            return _PyTrace_ABORT_GENERATOR;
        }
        if (frame != rec->root_caller && rec->log.nentries > 0) {
            int last_fam = _PyIR_HandlerFamily[
                rec->log.entries[rec->log.nentries - 1].arm];
            if (last_fam != IR_FAMILY_Return &&
                last_fam != IR_FAMILY_Yield &&
                last_fam != IR_FAMILY_Raise &&
                last_fam != IR_FAMILY_Reraise)
            {
                return _PyTrace_ABORT_FIBER_SWITCH;
            }
        }
        return _PyTrace_ABORT_RETURN;
    }
    if (frame->owner == FRAME_OWNED_BY_GENERATOR) {
        return _PyTrace_ABORT_GENERATOR;
    }
    /* The exec's code: the callee is at its Start word, unstarted */
    PyCodeObject *callee = _PyFrame_Exec(frame)->code;
    if (_PyCode_IsObserved(callee)) {
        return _PyTrace_ABORT_OBSERVED;
    }
    int recursive = 0;
    for (int j = 0; j <= d; j++) {
        if (rec->log.codes[rec->stack_code[j]].code == callee) {
            recursive = 1;
        }
    }
    /* Policy decides whether a callee marked residual stays opaque, whether
     * non-inlinable callees are skipped during recording, and the inline
     * depth / distinct-code bounds for the current mode. */
    _PyCodeExec *exec = _PyCode_GetExec(callee);
    /* A recorded trace captures exec->words by pointer: pin any FAST exec so
     * it cannot be replaced while a trace references it. */
    _PyCode_PinExecImage(exec);
    int marked = _PyTracePolicy_CalleeMarkedResidual(tstate->interp, exec);
    int keep_opaque = _PyTracePolicy_KeepOpaqueUninlinable(tstate->interp);
    int max_depth = _PyTracePolicy_MaxInlineDepth(tstate->interp);
    int max_codes = _PyTracePolicy_MaxInlineCodes(tstate->interp);
    int seen_code = 0;
    for (int i = 0; i < rec->log.ncodes; i++) {
        if (rec->log.codes[i].code == callee) {
            seen_code = 1;
            break;
        }
    }
    /* A generic call word enters the callee that its classification found
     * (_PyTrace_ClassifyLogged): the log then holds the word as the exact
     * arm's, with the entry that describes the callee, and the callee is
     * inlined as any exact call's */
    int logged = levels == 1 && rec->log.nentries > 0 && rec->callee_arm != 0 &&
                 rec->callee.func_version == frame_func_version(frame) &&
                 rec->log.ncallees < _PyTrace_MAX_CALLEES;
    int site_residual = d == 0 && rec->log.nentries > 0 &&
                        is_residual_word(rec, rec->log.entries[rec->log.nentries - 1].word);
    /* A call that the log compiler inlines: one level entered from an inlining
     * arm (or GetItem.Getitem), or a generic word with a callee record, within
     * the depth and code caps, not recursive, not marked. */
    int inlinable = levels == 1 && rec->log.nentries > 0 &&
                    (logged || arm_inlines(rec->log.entries[rec->log.nentries - 1].arm)) &&
                    !recursive && !marked && !site_residual && d + levels <= max_depth &&
                    (seen_code || rec->log.ncodes < max_codes);
    /* A callee whose code the table has no room for is opaque too, and
     * its entry names no code */
    int k = code_index(&rec->log, callee, frame_func_version(frame));
    if (k < 0 || recursive || site_residual || d + levels > _PyTrace_MAX_DEPTH ||
        (keep_opaque && !inlinable)) {
        rec->residual = 1;
        rec->residual_code = k < 0 ? _PyTrace_NO_CODE : (uint8_t)k;
        *code = -1;
        return _PyTrace_RECORDING;
    }
    if (logged && inlinable) {
        _PyTraceLogEntry *call = &rec->log.entries[rec->log.nentries - 1];
        call->arm = rec->callee_arm;
        rec->log.callees[rec->log.ncallees++] = rec->callee;
        call->callee = (uint8_t)rec->log.ncallees;
    }
    rec->stack[d + 1] = frame;
    rec->stack_code[d + 1] = (uint8_t)k;
    rec->depth = d + 1;
    *code = k;
    *event = _PyTrace_EVENT_ENTER;
    return _PyTrace_RECORDING;
}

int
_PyTrace_RecordWord(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    _PyInstr *next_instr)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    if (impl->eval_activation != impl->trace_activation) {
        return 0;
    }
    _PyTraceRecorder *rec = impl->trace_recorder;
    rec->logging = 0;
    uintptr_t breaker = _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker);
    if ((breaker & ~_PY_EVAL_EVENTS_MASK) != rec->version) {
        return end_recording(tstate, rec, _PyTrace_ABORT_MONITORING);
    }
    if (breaker & (_PY_GIL_DROP_REQUEST_BIT | _PY_SIGNALS_PENDING_BIT |
                   _PY_EVAL_LOOP_SWITCH_BIT)) {
        return end_recording(tstate, rec, _PyTrace_ABORT_PENDING);
    }
    int event = _PyTrace_EVENT_NONE, code = 0;
    int status = frame_event(tstate, rec, frame, &event, &code);
    if (status != _PyTrace_RECORDING) {
        return end_recording(tstate, rec, status);
    }
    if (code < 0) {
        return 0;
    }
    _PyTraceLog *log = &rec->log;
    uint32_t word = (uint32_t)(next_instr - frame->ir_words);
    if (log->nentries > 0 && rec->depth == 0 && next_instr == rec->header) {
        log->entries[log->nentries - 1].next = word;
        return end_recording(tstate, rec, _PyTrace_CLOSED);
    }
    /* When a side trace leaves its loop and reaches a non-enclosing sibling or
     * nested loop header (or repeats a backedge), close cleanly at that header
     * so SideInstall links directly to its Method-JIT entry instead of
     * unrolling a sibling loop.  An enclosing outer loop is allowed one
     * iteration so a bridging side trace can close back to log->header. */
    if (log->side && log->nentries > 0 && rec->depth == 0 &&
        _PyTracePolicy_ForbidInnerLoopUnroll(tstate->interp))
    {
        const _PyTraceLogEntry *prev = &log->entries[log->nentries - 1];
        int is_backedge = (prev->depth == 0 && prev->code == code &&
                           word <= prev->word);
        _PyCodeExec *exec = _PyFrame_Exec(frame);
        int stitch = 0;
        if (word != log->header && word != log->entries[0].word) {
            if (is_sibling_loop_header(exec, word, log->header)) {
                stitch = 1;
            }
            else if (is_backedge) {
                int enclosing = (word < log->header && prev->word >= log->header);
                if (!enclosing || ++rec->inner_backedges > 1) {
                    stitch = 1;
                }
            }
        }
        if (stitch) {
            if (exec != NULL && exec->jit_entries != NULL &&
                exec->jit_unit != NULL &&
                _PyJitUnit_CanRejoin(exec->jit_unit, word) &&
                exec->jit_entries[word] != NULL)
            {
                log->entries[log->nentries - 1].next = word;
                log->header = word;
                return end_recording(tstate, rec, _PyTrace_CLOSED);
            }
            if (is_backedge) {
                return end_recording(tstate, rec, _PyTrace_ABORT_LEAVES);
            }
        }
    }
    /* Abort outer-loop root recordings that unroll a nested inner loop (> 1
     * inner backedge strictly inside the loop without returning to header). */
    if (!log->side && log->nentries > 0 && rec->depth == 0) {
        const _PyTraceLogEntry *prev = &log->entries[log->nentries - 1];
        if (prev->depth == 0 && prev->code == code &&
            word > log->header && word <= prev->word &&
            _PyTracePolicy_ForbidInnerLoopUnroll(tstate->interp))
        {
            if (++rec->inner_backedges > 1) {
                return end_recording(tstate, rec, _PyTrace_ABORT_DECLINED);
            }
        }
    }
    /* A loop's recording that leaves the loop (its trigger met the exit
     * iteration, or a break) goes on through the enclosing code until
     * control returns to the header, which it reaches by a word that is no
     * backedge: the log compiler refuses it after up to 2000 entries.  A
     * word before the header is outside the loop: the loop's own trace is
     * an iteration that stays in it, which the manager tries again */
    if (log->nentries > 0 && rec->depth == 0 && !log->side && word < log->header) {
        return end_recording(tstate, rec, _PyTrace_ABORT_LEAVES);
    }
    if (log->nentries == _PyTrace_MAX_ENTRIES) {
        return end_recording(tstate, rec, _PyTrace_ABORT_LENGTH);
    }
    if (log->nentries > 0) {
        log->entries[log->nentries - 1].next = word;
    }
    _PyTraceLogEntry *e = &log->entries[log->nentries++];
    e->word = word;
    e->next = word;
    e->arm = (uint16_t)IR_HANDLER(*next_instr);
    e->event = (uint8_t)event;
    e->code = (uint8_t)code;
    e->depth = (uint8_t)rec->depth;
    e->ncases = 0;
    e->missed = 0;
    e->callee = 0;
    log_facts(e, frame, next_instr);
    rec->callee_arm = (!(rec->depth == 0 && is_residual_word(rec, word)) &&
                       _PyTracePolicy_ShouldInlineCall(
                           tstate->interp, e->arm, frame->ir_words,
                           next_instr, rec->depth))
                      ? _PyTrace_ClassifyLogged(e->arm, frame, next_instr, &rec->callee)
                      : 0;
    rec->logging = 1;
    return 0;
}

void
_PyTrace_LogCase(PyThreadState *tstate, int k)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    _PyTraceRecorder *rec = impl->trace_recorder;
    if (impl->eval_activation != impl->trace_activation || !rec->logging) {
        return;
    }
    _PyTraceLogEntry *e = &rec->log.entries[rec->log.nentries - 1];
    if (e->ncases == _PyTrace_CASES) {
        (void)end_recording(tstate, rec, _PyTrace_ABORT_CASES);
        return;
    }
    e->cases[e->ncases++] = (uint8_t)k;
}

void
_PyTrace_RecordMiss(PyThreadState *tstate, _PyInterpreterFrame *frame, const _PyInstr *word,
                    int arm)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    _PyTraceRecorder *rec = impl->trace_recorder;
    if (impl->eval_activation != impl->trace_activation || !rec->logging) {
        return;
    }
    _PyTraceLogEntry *e = &rec->log.entries[rec->log.nentries - 1];
    assert(e->word == (uint32_t)(word - frame->ir_words));
    /* The trail and the facts are the generic arm's; the missed arm's
     * guards ran before any case was logged */
    e->arm = (uint16_t)arm;
    e->ncases = 0;
    e->missed = 1;
    log_facts(e, frame, word);
    rec->callee_arm = (!(rec->depth == 0 && is_residual_word(rec, e->word)) &&
                       _PyTracePolicy_ShouldInlineCall(
                           tstate->interp, arm, frame->ir_words, word, rec->depth))
                      ? _PyTrace_ClassifyLogged(arm, frame, word, &rec->callee)
                      : 0;
}

void
_PyTrace_RecordRaise(PyThreadState *tstate, int handled)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    if (impl->eval_activation != impl->trace_activation) {
        return;
    }
    _PyTraceRecorder *rec = impl->trace_recorder;
    if (handled && rec->residual) {
        /* Handled inside the residual callee: the recorded frames see no
         * raise.  Only suppress the abort when rec->stack[rec->depth] is a
         * strict ancestor of handler on the live frame chain; an unwind past
         * the recording root into an enclosing caller frame has already
         * popped rec->stack[0..rec->depth] and must abort immediately. */
        _PyInterpreterFrame *handler = tstate->current_frame;
        _PyInterpreterFrame *top = rec->stack[rec->depth];
        if (handler != NULL && handler->owner != FRAME_OWNED_BY_INTERPRETER) {
            for (_PyInterpreterFrame *f = handler->previous;
                 f != NULL && f->owner != FRAME_OWNED_BY_INTERPRETER;
                 f = f->previous)
            {
                if (f == top) {
                    return;
                }
            }
        }
    }
    (void)end_recording(tstate, rec, _PyTrace_ABORT_RAISE);
}

void
_PyTrace_RecordExit(PyThreadState *tstate)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    if (impl->eval_activation != impl->trace_activation) {
        return;
    }
    _PyTraceRecorder *rec = impl->trace_recorder;
    (void)end_recording(tstate, rec,
                        rec->root_owner == FRAME_OWNED_BY_GENERATOR
                        ? _PyTrace_ABORT_GENERATOR : _PyTrace_ABORT_RETURN);
}

const _PyTraceLog *
_PyTrace_LastLog(PyThreadState *tstate)
{
    _PyTraceRecorder *rec = ((_PyThreadStateImpl *)tstate)->trace_recorder;
    if (rec == NULL || rec->log.status == _PyTrace_RECORDING) {
        return NULL;
    }
    if (!rec->codes_owned &&
        _Py_atomic_load_uint64_relaxed(
            &tstate->interp->_code_object_generation) != rec->code_gen)
    {
        release_codes(rec);
        return NULL;
    }
    return &rec->log;
}

const _PyJitZone *
_PyTrace_Zone(PyThreadState *tstate)
{
    _PyTraceRecorder *rec = ((_PyThreadStateImpl *)tstate)->trace_recorder;
    return rec == NULL ? NULL : &rec->zone;
}

void
_PyTrace_ClearThread(PyThreadState *tstate)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    _PyTraceRecorder *rec = impl->trace_recorder;
    if (rec == NULL) {
        return;
    }
    if (impl->trace_recording) {
        /* The thread ends mid-recording: the activation is over, which
         * leaves no entry in the RECORDING state */
        impl->trace_recording = 0;
        impl->trace_activation = NULL;
        rec->logging = 0;
        rec->log.status = _PyTrace_ABORT_RETURN;
        _PyTrace_Recorded(tstate, &rec->log);
    }
    impl->trace_activation = NULL;
    impl->trace_recorder = NULL;
    release_codes(rec);
    _PyJitZone_Fini(&rec->zone);
    PyMem_RawFree(rec);
}

/* The text form: one header block, then one line per entry (§4.4's style).
 * It is the -X trace_log file format and the -X trace_dump output. */

PyTypeObject *
_PyTrace_ResolveFactType(const _PyTraceFact *f)
{
    if (f == NULL || f->type == 0) {
        return NULL;
    }
    if ((f->type_flags & _PyTrace_TF_STATIC) != 0) {
        return (PyTypeObject *)f->type;
    }
    if (f->type_version != 0) {
        PyTypeObject *tp = _PyType_LookupByVersion(f->type_version);
        if (tp != NULL && (uintptr_t)tp == f->type &&
            FT_ATOMIC_LOAD_UINT32_RELAXED(tp->tp_version_tag) == f->type_version)
        {
            return tp;
        }
    }
    return NULL;
}

static const char *
arm_name(int handler)
{
    if (handler < ROP_FIRST_HANDLER || handler >= ROP_FIRST_HANDLER + ROP_NUM_HANDLERS) {
        return "?";
    }
    return _PyRop_Arms[handler - ROP_FIRST_HANDLER].name;
}

static int
write_code(FILE *out, int i, const _PyTraceCode *c)
{
    if (fprintf(out, "code c%d version %u %p ", i,
                (unsigned)c->func_version, (void *)c->code) < 0) {
        return -1;
    }
    if (_PyJitLog_WriteCodeName(out, c->code) < 0 || fputc(' ', out) == EOF) {
        return -1;
    }
    if (_PyJitLog_WriteCodeFile(out, c->code) < 0) {
        return -1;
    }
    return fprintf(out, ":%d\n", c->code->co_firstlineno);
}

int
_PyTrace_WriteLog(FILE *out, const _PyTraceLog *log)
{
    if (fprintf(out, "pytrace-log 1\nstatus %s header w%u backedge w%u entries %d codes %d\n",
                _PyTrace_StatusName(log->status), (unsigned)log->header,
                (unsigned)log->backedge,
                log->nentries, log->ncodes) < 0) {
        return -1;
    }
    for (int i = 0; i < log->ncodes; i++) {
        if (write_code(out, i, &log->codes[i]) < 0) {
            return -1;
        }
    }
    for (int i = 0; i < log->nentries; i++) {
        const _PyTraceLogEntry *e = &log->entries[i];
        if (fprintf(out, "e c%u w%u py.%s next=w%u d%u %s", (unsigned)e->code,
                    (unsigned)e->word, arm_name(e->arm), (unsigned)e->next,
                    (unsigned)e->depth, event_names[e->event]) < 0) {
            return -1;
        }
        for (int j = 0; j < e->nfacts; j++) {
            const _PyTraceFact *f = &e->facts[j];
            char name[16];
            if (fprintf(out, " %s=%s",
                        _PyTrace_FactOperandName(e->arm, f->operand, name, sizeof(name)),
                        tag_names[f->tag]) < 0) {
                return -1;
            }
            if (f->type != 0) {
                PyTypeObject *tp = _PyTrace_ResolveFactType(f);
                const char *tname = tp != NULL ? tp->tp_name : "<type>";
                if (fprintf(out, ":%s@%u", tname,
                            (unsigned)f->type_version) < 0) {
                    return -1;
                }
            }
            if (f->shape != 0 && fprintf(out, "/%u", (unsigned)(f->shape - 1)) < 0) {
                return -1;
            }
        }
        if (e->ncases) {
            if (fprintf(out, " cases=") < 0) {
                return -1;
            }
            for (int j = 0; j < e->ncases; j++) {
                if (fprintf(out, j ? ",%u" : "%u", (unsigned)e->cases[j]) < 0) {
                    return -1;
                }
            }
        }
        if (fputc('\n', out) == EOF) {
            return -1;
        }
    }
    if (log->side) {
        static const char *const kinds[] = {"any", "int", "float", "index", "object",
                                            "immortal"};
        if (fprintf(out, "side parent %p exit %u tree %u depth %u kinds",
                    (void *)log->side_parent, (unsigned)log->side_exit,
                    (unsigned)log->side_tree, (unsigned)log->side_depth) < 0) {
            return -1;
        }
        for (int i = 0; i < log->nkinds; i++) {
            int rc = log->kinds[i].frame > 0
                ? fprintf(out, " f%u.s%u=%s", (unsigned)log->kinds[i].frame,
                          (unsigned)log->kinds[i].slot, kinds[log->kinds[i].kind % 6])
                : fprintf(out, " s%u=%s", (unsigned)log->kinds[i].slot,
                          kinds[log->kinds[i].kind % 6]);
            if (rc < 0) {
                return -1;
            }
        }
        if (fputc('\n', out) == EOF) {
            return -1;
        }
    }
    return 0;
}

/* -X trace_dump / PYTHON_TRACE_DUMP trace output: what a closed log compiled
 * to (ir), or why it did not. */
static void
write_trace(const PyInterpreterState *interp, const _PyTraceLog *log,
            const _PyJitIR *ir, const char *why, int full)
{
    if (log->status != _PyTrace_CLOSED) {
        return;
    }
    if (ir == NULL) {
        JIT_LOG_CONT(interp, _PyJIT_LOG_TRACE_BASIC,
                     "pytrace-trace refused: %s\n", why);
        return;
    }
    (void)_PyTrace_WriteTrace(_PyJitLog_Sink(interp), log, ir, full);
}

/* The outputs of -X trace_dump / PYTHON_TRACE_DUMP and -X trace_log /
 * PYTHON_TRACE_LOG, which keep any pending exception (a raise ends recording
 * in process_error). */
static void
write_outputs(PyThreadState *tstate, const _PyTraceLog *log, const _PyJitIR *ir,
              const char *why)
{
    PyInterpreterState *interp = tstate->interp;
    const PyCodeObject *root = log->ncodes > 0 ? log->codes[0].code : NULL;
    if (_PyJitLog_Enabled(interp, _PyJIT_LOG_TRACE_BASIC, root)) {
        FILE *sink = _PyJitLog_Sink(interp);
        (void)_PyTrace_WriteLog(sink, log);
        write_trace(interp, log, ir, why,
                    _PyJitLog_ChannelOn(interp, _PyJIT_LOG_TRACE_FULL));
        fflush(sink);
    }
    const char *dir = interp->ceval.jit_config.trace_log_dir;
    if (dir[0] == '\0') {
        return;
    }
    /* The log's file: DIR/trace-<pid>-<tid>-<n>.log, n counting the thread's
     * logs */
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    char path[_PyJIT_LOG_PATH_MAX + 64];
    int n = snprintf(path, sizeof(path), "%s/trace-%ld-%lu-%d.log", dir,
                     (long)getpid(),
                     (unsigned long)tstate->thread_id,
                     impl->trace_logs++);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return;
    }
    FILE *out = fopen(path, "w");
    if (out != NULL) {
        (void)_PyTrace_WriteLog(out, log);
        fclose(out);
    }
}

/* The callee that dominates a log that grew too long: the code, other than
 * the root's, with more than half of the entries, or NULL.  The manager
 * marks it residual, so the next recording skips it. */
static _PyCodeExec *
dominating_callee(const _PyTraceLog *log)
{
    int counts[_PyTrace_MAX_CODES] = {0};
    for (int i = 0; i < log->nentries; i++) {
        /* A residual entry names _PyTrace_NO_CODE when the table was full */
        if (log->entries[i].code < log->ncodes) {
            counts[log->entries[i].code]++;
        }
    }
    for (int k = 1; k < log->ncodes; k++) {
        if (2 * counts[k] > log->nentries) {
            return _PyCode_GetExec(log->codes[k].code);
        }
    }
    return NULL;
}

/* Tell the manager how the recording of the loop at the log's header ended.
 * The entry is found by the root code's exec, which the log's code table
 * keeps alive, and the backedge word that started the recording; one that
 * is not RECORDING (it was superseded or freed meanwhile) has nothing to
 * hear.  A closed log's trace (ir, compiled from it, or NULL when the log
 * compiler refused it) is compiled by the backend and installed. */
/* A side log's end: its trace is linked into the parent's tree, or the
 * parent's exit is charged.  Nothing when the tree changed meanwhile. */
static void
report_side_end(PyInterpreterState *interp, const _PyTraceLog *log, const _PyJitIR *ir)
{
    _PyCompiledTrace *parent = _PyTrace_SideParent(interp, log);
    if (parent == NULL) {
        return;
    }
    if (log->status != _PyTrace_CLOSED) {
        _PyTrace_SideAbort(interp, parent, log->side_exit, (_PyTraceStatus)log->status);
        return;
    }
    if (ir == NULL) {
        _PyTrace_SideAbort(interp, parent, log->side_exit, _PyTrace_ABORT_REFUSED);
        return;
    }
    _PyCompiledTrace *side = _PyTrace_Compile(ir, log->codes[0].code, log->entries[0].word);
    if (side == NULL) {
        _PyTrace_SideAbort(interp, parent, log->side_exit,
                           _PyTracePolicy_ClassifyCompileError());
        return;
    }
    _PyTrace_SideInstall(interp, parent, log->side_exit, side);
}

static void
report_end(PyInterpreterState *interp, const _PyTraceLog *log, const _PyJitIR *ir)
{
    if (interp->ceval.trace == NULL) {
        return;
    }
    if (ir != NULL && _PyInterpreterState_CallsHooked(interp)) {
        /* A PEP 523 hook was installed while the log was recorded: its
         * in-place calls may not run */
        ir = NULL;
    }
    if (log->side) {
        report_side_end(interp, log, ir);
        return;
    }
    _PyCodeExec *exec = _PyCode_GetExec(log->codes[0].code);
    if (exec == NULL) {
        return;
    }
    _PyTraceEntry *entry = _PyTrace_Lookup(interp, exec, log->backedge);
    if (entry == NULL || entry->state != _PyTRACE_RECORDING) {
        return;
    }
    if (log->status == _PyTrace_CLOSED) {
        if (ir == NULL) {
            _PyTrace_Abort(interp, entry, _PyTrace_ABORT_REFUSED, NULL);
            return;
        }
        /* Evaluate IR-level positive-signal Tier-ROI profitability BEFORE
         * native register allocation and code emission so declined traces
         * spend zero backend compile time and allocate zero RX code bytes. */
        _PyTraceTierROI roi;
        if (!_PyTracePolicy_AcceptRootIR(interp, entry, log, ir, &roi)) {
            _PyTracePolicy_OnRootUnprofitable(interp, entry);
            return;
        }
        _PyCompiledTrace *trace = _PyTrace_Compile(ir, log->codes[0].code, log->header);
        if (trace == NULL) {
            /* An op the backend does not lower, frame overflow, or no code
             * memory: the caller restores the exception it had */
            _PyTrace_Abort(interp, entry,
                           _PyTracePolicy_ClassifyCompileError(), NULL);
            return;
        }
        if (!_PyTracePolicy_AcceptCompiledRoot(interp, entry, trace, &roi)) {
            _PyCompiledTrace_Free(trace);
            _PyTracePolicy_OnRootUnprofitable(interp, entry);
            return;
        }
        trace->base.record_ns = log->record_ns;
        _PyTrace_Install(interp, entry, &trace->base);
        return;
    }
    if (log->status == _PyTrace_ABORT_DECLINED &&
        _PyTrace_Mode(interp->ceval.trace) == _PyTRACE_ON)
    {
        /* A started recording only ends with _PyTrace_ABORT_DECLINED when an
         * outer loop dynamically unrolls an inner loop (>1 inner backedge).
         * Retire immediately instead of re-entering the observing evaluator
         * multiple times on the same structural outer loop. */
        _PyTracePolicy_OnRootUnprofitable(interp, entry);
        return;
    }
    _PyCodeExec *residual = log->status == _PyTrace_ABORT_LENGTH
                            ? dominating_callee(log) : NULL;
    _PyTrace_Abort(interp, entry, (_PyTraceStatus)log->status, residual);
}

void
_PyTrace_Recorded(PyThreadState *tstate, const _PyTraceLog *log)
{
    PyObject *exc = _PyErr_GetRaisedException(tstate);
    char why[256] = "";
    _PyJitIR *ir = NULL;
    _PyJitZone *zone = &((_PyThreadStateImpl *)tstate)->trace_recorder->zone;
    if (log->status == _PyTrace_CLOSED) {
        ir = _PyTrace_CompileLog(zone, log, why, sizeof(why));
    }
    write_outputs(tstate, log, ir, why);
    report_end(tstate->interp, log, ir);
    _PyJitZone_Reset(zone);
    _PyErr_SetRaisedException(tstate, exc);
}

#endif  /* _Py_TRACE_RECORDING */
