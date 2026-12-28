#include "Python.h"
#include "pycore_bitutils.h"      // _Py_popcount32()
#include "pycore_bytecode_source.h" // _PyBcFacts, _PyBc_*()
#include "pycore_call.h"          // _PyObject_VectorcallTstate()
#include "pycore_ceval.h"         // _PY_EVAL_EVENTS_BITS
#include "pycore_code.h"          // _PyCode_InitAddressRange()
#include "pycore_critical_section.h" // _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED()
#include "pycore_dict.h"          // PyDict_SetValueString()
#include "pycore_finalizer_queue.h" // _PyObject_DecRefDraining()
#include "pycore_frame.h"         // PyFrameObject
#include "pycore_genobject.h"     // _PyGen_SetStopIterationValue()
#include "pycore_interpframe.h"   // _PyFrame_GetBytecode()
#include "pycore_ir_source.h"
#include "pycore_jit.h"           // _PyJit_Retire()
#include "pycore_jit_trace.h"     // _PyTrace_CodeObserved()
#include "pycore_long.h"          // _PyLong_GetZero()
#include "pycore_long_value.h"    // _PyValue_AsInt()
#include "pycore_modsupport.h"    // _PyModule_CreateInitialized()
#include "pycore_namespace.h"     // _PyNamespace_New()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_STORE_UINTPTR_RELEASE()
#include "pycore_pystate.h"       // _PyInterpreterState_GET()
#include "pycore_runtime_structs.h" // _PyCoMonitoringData
#include "pycore_tuple.h"         // _PyTuple_FromArraySteal()
#include "pycore_value_call.h"    // _PyValue_VectorcallTstate()


/* Uncomment this to dump debugging output when assertions fail */
// #define INSTRUMENT_DEBUG 1

#if defined(Py_DEBUG) && defined(Py_GIL_DISABLED)

#define ASSERT_WORLD_STOPPED_OR_LOCKED(obj)                         \
    if (!_PyInterpreterState_GET()->stoptheworld.world_stopped) {   \
        _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(obj);             \
    }
#define ASSERT_WORLD_STOPPED() assert(_PyInterpreterState_GET()->stoptheworld.world_stopped);

#else

#define ASSERT_WORLD_STOPPED_OR_LOCKED(obj)
#define ASSERT_WORLD_STOPPED()

#endif

#ifdef Py_GIL_DISABLED

#define LOCK_CODE(code)                                             \
    assert(!_PyInterpreterState_GET()->stoptheworld.world_stopped); \
    Py_BEGIN_CRITICAL_SECTION(code)

#define UNLOCK_CODE()   Py_END_CRITICAL_SECTION()

#else

#define LOCK_CODE(code)
#define UNLOCK_CODE()

#endif

/* Instrumentation keeps per-word tool tables for the executing copy of a
 * code object, which force_instrument_lock_held() makes sure exists, and
 * what they observe at each word in the copy's observe bits
 * (_PyIR_OBSERVE_*).  The code is marked observed (_PyCode_OBSERVED_MARK)
 * while a tool listens at some word.  Observed code runs in the observing
 * evaluator, which tests the bits before each word: it runs the word's LINE
 * and INSTRUCTION events, and runs the word's family observer in place of
 * its arm where a tool listens.  Monitoring never rewrites a word, so the
 * words keep their specialisation.  Every build has one executing copy per
 * code object.
 * Relaxation helpers share logical LINE/branch grouping with their step;
 * every dispatched real helper still receives INSTRUCTION observation. */

/* What monitoring observes at word i: the bit, while set_observed() holds
 * the world stopped or the code locked */
static inline bool
is_observed_as(PyCodeObject *code, int i, uint8_t bit)
{
    const uint8_t *observe = code->_co_exec->observe;
    return observe != NULL && (observe[i] & bit) != 0;
}

static inline void
set_observed(PyCodeObject *code, int i, uint8_t bit, bool on)
{
    uint8_t *observe = code->_co_exec->observe;
    assert(observe != NULL);
    uint8_t old = observe[i];
    FT_ATOMIC_STORE_UINT8_RELAXED(observe[i], on ? (old | bit) : (old & ~bit));
}

/* The local events, PY_START to STOP_ITERATION, whose tools are per word */
#define _PY_OBSERVING_EVENTS (PY_MONITORING_EVENT_STOP_ITERATION + 1)

/* The handler that the word at index i starts with, without instrumentation
 * or specialisation: the one that lowering chose, which monitoring and
 * adaptation never rewrite. */
static inline int
base_handler(PyCodeObject *code, int i)
{
    return _PyCode_InstrHandler(code, i);
}

/* Whether the family of the handler declares events(...), so that its
 * words run the family's observer in the observing evaluator */
static inline bool
has_events(int handler)
{
    return _PyIR_PrimaryEvent[handler] >= 0;
}

static inline const _PyBcFacts *
code_bc_facts(PyCodeObject *code)
{
    return code->_co_monitoring != NULL ? code->_co_monitoring->bc_facts : NULL;
}

static inline void
word_bc_span(PyCodeObject *code, int word, PyBcPC *start_out, PyBcPC *end_out)
{
    int start_off = _PyCode_WordOffset(code, word);
    int nunits = (int)Py_SIZE(code);
    if (start_off < 0) {
        *start_out = _PyBc_NO_PC;
        *end_out = _PyBc_NO_PC;
        return;
    }
    PyBcPC start = _PyBc_FromBytes(start_off);
    int next_word = word + _PyCode_InstrLength(code, word);
    int end_off = next_word < (int)_PyCode_IRSize(code)
        ? _PyCode_WordOffset(code, next_word) : -1;
    PyBcPC end = (end_off > start_off)
        ? _PyBc_FromBytes(end_off) : (PyBcPC){nunits};
    if (end.unit > nunits) {
        end.unit = nunits;
    }
    *start_out = start;
    *end_out = end;
}

static inline bool
is_monitored_jump(PyCodeObject *code, int i)
{
    PyBcPC start = _PyBc_FromBytes(_PyCode_WordOffset(code, i));
    return _PyBc_IsMonitoredJump(code, code_bc_facts(code), start);
}

static inline bool
word_has_events(PyCodeObject *code, int i)
{
    int handler = base_handler(code, i);
    if (!has_events(handler)) {
        return false;
    }
    if (_PyIR_PrimaryEvent[handler] == PY_MONITORING_EVENT_JUMP) {
        return is_monitored_jump(code, i);
    }
    return true;
}

/* The event of the word's tools[] slot (the one local event of its family),
 * or -1.  A Resume's two events are told apart by its operand. */
static inline int
primary_event(PyCodeObject *code, int i)
{
    int event = _PyIR_PrimaryEvent[base_handler(code, i)];
    if (event == PY_MONITORING_EVENT_PY_START) {
        return _PyCode_InstrOparg(code, i) > 0 ? PY_MONITORING_EVENT_PY_RESUME
                                               : PY_MONITORING_EVENT_PY_START;
    }
    return event;
}

/* Whether a tool listens at the word at index i, which has events: the
 * per-location tables that DISABLE clears */
static inline bool
location_observed(_PyCoMonitoringData *m, int i)
{
    return (m->tools != NULL && m->tools[i] != 0) ||
           (m->left_tools != NULL && m->left_tools[i] != 0) ||
           (m->stop_tools != NULL && m->stop_tools[i] != 0);
}

static inline bool
has_left(int handler)
{
    return (_PyIR_HandlerFlags[handler] & _PyIR_H_BRANCH_LEFT) != 0;
}

/* Whether the word is a branch with both of its events: its BRANCH_LEFT is its own, not
 * the SEND of an `async for`'s, whose END_ASYNC_FOR fires it */
static inline bool
is_branch(int handler)
{
    return has_left(handler) && _PyIR_HandlerFamily[handler] != IR_FAMILY_Send;
}

static inline bool
has_stop_slot(int handler)
{
    return (_PyIR_HandlerFlags[handler] & _PyIR_H_STOP_SLOT) != 0;
}

/* The number of words of the instruction at index i, which tables keyed by
 * word index give one entry and one event: a head with its operand words
 * (_PyIR_WordLength()), or the assembler's relaxation of a FOR_ITER, SEND or
 * conditional branch, which adds two jumps after the head and its operand
 * words (_PyIR_H_TRAILING): the first jumps over the second, which goes to
 * the target.  The jumps share LINE/branch grouping with their step; each
 * still has INSTRUCTION events. */
static inline int
instr_length(PyCodeObject *code, int i)
{
    int length = _PyCode_InstrLength(code, i);
    if (!_PyCode_IsTrailing(code, i) && i + length + 1 < _PyCode_IRSize(code) &&
        _PyCode_IsTrailing(code, i + length) &&
        _PyCode_IsTrailing(code, i + length + 1) &&
        _PyCode_InstrTarget(code, i) == i + length + 1 &&
        _PyCode_InstrTarget(code, i + length) == i + length + 2)
    {
        return length + 2;
    }
    return length;
}

/* Whether the word at index i is one of the two jumps that relax the
 * instruction at index head */
static inline bool
is_relaxation_jump(PyCodeObject *code, int head, int i)
{
    int length = _PyCode_InstrLength(code, head);
    return instr_length(code, head) == length + 2 &&
           (i == head + length || i == head + length + 1);
}

static inline int
line_landing(PyCodeObject *code, int dest)
{
    if (!_PyCode_IsTrailing(code, dest)) {
        return dest;
    }
    // The head is up to a head with one operand word and a jump before
    for (int back = 1; back <= 3 && back <= dest; back++) {
        if (is_relaxation_jump(code, dest - back, dest)) {
            return _PyCode_InstrTarget(code, dest);
        }
    }
    return dest;
}

/* Whether the handler jumps to a target that its operand names: a jump or
 * branch, not the END_ASYNC_FOR that names the SEND of its loop */
static inline bool
is_jump_to_target(int handler)
{
    unsigned flags = _PyIR_FormatOf(handler)->flags;
    return (flags & (_PyIR_JUMPS | _PyIR_FORWARD)) && !(flags & _PyIR_NAMES_TARGET);
}

/* The word index that the jump at index i lands on, through the jump that
 * a relaxed FOR_ITER or SEND adds */
static int
jump_dest(PyCodeObject *code, int i)
{
    int dest = _PyCode_InstrTarget(code, i);
    assert(dest >= 0);
    return line_landing(code, dest);
}

/* The word index of the instruction at instr, an instruction pointer of
 * frame, and of the instruction that a jump to dest lands on. */
static inline int
instr_offset(_PyInterpreterFrame *frame, _PyInstr *instr)
{
    return _PyFrame_InstrOffset(frame, instr);
}

static inline int
dest_offset(_PyInterpreterFrame *frame, _PyInstr *dest)
{
    int i = _PyFrame_InstrOffset(frame, dest);
    PyCodeObject *code = _PyFrame_GetCode(frame);
    return line_landing(code, i);
}

PyObject _PyInstrumentation_DISABLE = _PyObject_HEAD_INIT(&PyBaseObject_Type);

PyObject _PyInstrumentation_MISSING = _PyObject_HEAD_INIT(&PyBaseObject_Type);

/* A conditional jump fires BRANCH_RIGHT where it jumps and BRANCH_LEFT where
 * it falls through, both with its own location.  The SEND of an `async for`
 * fires BRANCH_LEFT too, after its STOP_ITERATION, from the END_ASYNC_FOR
 * that names it.  The primary event of a family is the first of the two, and
 * its tools are in monitoring->tools; the BRANCH_LEFT tools of these
 * instructions (_PyIR_H_BRANCH_LEFT) are in monitoring->left_tools, so that a
 * tool can disable one event of a location and keep the other.
 * FOR_ITER's STOP_ITERATION has its own slot (_PyIR_H_STOP_SLOT). */

/* Resolve the static bytecode branch triple owned by IR word `word` through
 * pure immutable _PyBcFacts so co_branches() and runtime events agree. */
static bool
word_branch(PyCodeObject *code, int word, _PyBcBranch *out)
{
    PyBcPC start, end;
    word_bc_span(code, word, &start, &end);
    int family = _PyIR_HandlerFamily[base_handler(code, word)];
    return _PyBc_ResolveBranchInSpan(
        code, code_bc_facts(code), start, end,
        family == IR_FAMILY_Send, family == IR_FAMILY_EndAsyncFor, out);
}

/* The byte offset in co_code that an event of the word at index `word`
 * reports.  Under DIV-MON-001, exception-class events report the register-IR
 * word's clean co_code offset without sub-word scans; branch events query
 * _PyBcFacts so fused branch words match co_branches() exactly. */
static inline int
event_offset(PyCodeObject *code, int word, int event)
{
    if (Py_UNLIKELY(event == PY_MONITORING_EVENT_BRANCH_LEFT ||
                    event == PY_MONITORING_EVENT_BRANCH_RIGHT))
    {
        _PyBcBranch br;
        if (word_branch(code, word, &br) && _PyBc_IsValid(br.src)) {
            return _PyBc_ToBytes(br.src);
        }
    }
    return _PyCode_WordOffset(code, word);
}

/* Preserve the original CPython bytecode destination offset for JUMP and
 * BRANCH_LEFT/BRANCH_RIGHT from _PyBcFacts even when register-IR lowering
 * elides a target load/store or loop-cleanup instruction. */
static int
event_dest_offset(PyCodeObject *code, int src_word, int dest_word, int event)
{
    if (event == PY_MONITORING_EVENT_JUMP) {
        PyBcPC start = _PyBc_FromBytes(_PyCode_WordOffset(code, src_word));
        PyBcPC dst = _PyBc_JumpDest(code, code_bc_facts(code), start);
        if (_PyBc_IsValid(dst)) {
            return _PyBc_ToBytes(dst);
        }
    }
    else if (event == PY_MONITORING_EVENT_BRANCH_LEFT ||
             event == PY_MONITORING_EVENT_BRANCH_RIGHT)
    {
        _PyBcBranch br;
        if (word_branch(code, src_word, &br)) {
            PyBcPC dst = (event == PY_MONITORING_EVENT_BRANCH_RIGHT)
                ? br.right : br.left;
            if (_PyBc_IsValid(dst)) {
                return _PyBc_ToBytes(dst);
            }
        }
    }
    return _PyCode_WordOffset(code, dest_word);
}

/* Does `event` at word index i of code live in monitoring->left_tools? */
static inline bool
in_left_tools(PyCodeObject *code, int i, int event)
{
    return event == PY_MONITORING_EVENT_BRANCH_LEFT;
}

static inline bool
in_stop_tools(PyCodeObject *code, int i, int event)
{
    return event == PY_MONITORING_EVENT_STOP_ITERATION &&
           has_stop_slot(base_handler(code, i));
}

/* The word index of the instruction that fires BRANCH_LEFT for the
 * instruction at index i: itself if it is a branch that declares it, or
 * for the END_ASYNC_FOR of an `async for` the SEND that it names.  -1 if the
 * instruction names no such site. */
static int
left_site(PyCodeObject *code, int i, int handler)
{
    if (is_branch(handler)) {
        return i;
    }
    if (_PyIR_HandlerFamily[handler] == IR_FAMILY_EndAsyncFor) {
        _PyBcBranch br;
        if (word_branch(code, i, &br) && !br.has_left) {
            /* Async comprehensions emit no NOT_TAKEN after END_SEND and
             * therefore never fire BRANCH_LEFT in upstream CPython. */
            return -1;
        }
        int send = _PyCode_InstrTarget(code, i);
        assert(has_left(base_handler(code, send)));
        return send;
    }
    return -1;
}

#ifndef NDEBUG
static inline bool
monitors_equals(_Py_LocalMonitors a, _Py_LocalMonitors b)
{
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; i++) {
        if (a.tools[i] != b.tools[i]) {
            return false;
        }
    }
    return true;
}
#endif

static inline _Py_LocalMonitors
monitors_sub(_Py_LocalMonitors a, _Py_LocalMonitors b)
{
    _Py_LocalMonitors res;
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; i++) {
        res.tools[i] = a.tools[i] & ~b.tools[i];
    }
    return res;
}

#ifndef NDEBUG
static inline _Py_LocalMonitors
monitors_and(_Py_LocalMonitors a, _Py_LocalMonitors b)
{
    _Py_LocalMonitors res;
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; i++) {
        res.tools[i] = a.tools[i] & b.tools[i];
    }
    return res;
}
#endif

/* The union of the *local* events in a and b.
 * Global events like RAISE are ignored.
 * Used for instrumentation, as only local
 * events get instrumented.
 */
static inline _Py_LocalMonitors
local_union(_Py_GlobalMonitors a, _Py_LocalMonitors b)
{
    _Py_LocalMonitors res;
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; i++) {
        res.tools[i] = a.tools[i] | b.tools[i];
    }
    return res;
}

static inline bool
monitors_are_empty(_Py_LocalMonitors m)
{
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; i++) {
        if (m.tools[i]) {
            return false;
        }
    }
    return true;
}

static inline _PyMonitoringEventSet
get_local_events(_Py_LocalMonitors *m, int tool_id)
{
    _PyMonitoringEventSet result = 0;
    for (int e = 0; e < _PY_MONITORING_UNGROUPED_EVENTS; e++) {
        if ((m->tools[e] >> tool_id) & 1) {
            result |= (1 << e);
        }
    }
    return result;
}

static inline _PyMonitoringEventSet
get_events(_Py_GlobalMonitors *m, int tool_id)
{
    _PyMonitoringEventSet result = 0;
    for (int e = 0; e < _PY_MONITORING_UNGROUPED_EVENTS; e++) {
        if ((m->tools[e] >> tool_id) & 1) {
            result |= (1 << e);
        }
    }
    return result;
}

/* Module code can have line 0, even though modules start at line 1,
 * so -1 is a legal delta. */
#define NO_LINE (-2)

/* Returns the line delta. Defined as:
 * if line is None:
 *     line_delta = NO_LINE
 * else:
 *     line_delta = line - first_line
 */
static int
compute_line_delta(PyCodeObject *code, int line)
{
    if (line < 0) {
        assert(line == -1);
        return NO_LINE;
    }
    int delta = line - code->co_firstlineno;
    assert(delta > NO_LINE);
    return delta;
}

static int
compute_line(PyCodeObject *code, int line_delta)
{
    if (line_delta == NO_LINE) {
        return -1;
    }
    assert(line_delta > NO_LINE);
    return code->co_firstlineno + line_delta;
}

/* The flags (_PyCo_LINE_STARTS) of word `index` */
static inline uint8_t *
get_line_flags_ptr(_PyCoLineInstrumentationData *line_data, int index)
{
    return &line_data->data[index*line_data->bytes_per_entry];
}

static inline bool
line_starts(_PyCoLineInstrumentationData *line_data, int index)
{
    return (FT_ATOMIC_LOAD_UINT8_RELAXED(*get_line_flags_ptr(line_data, index)) &
            _PyCo_LINE_STARTS) != 0;
}

static inline void
set_line_starts(_PyCoLineInstrumentationData *line_data, int index, bool starts)
{
    *get_line_flags_ptr(line_data, index) = starts ? _PyCo_LINE_STARTS : 0;
}

static inline bool
resume_was_quickened(PyCodeObject *code, int index)
{
    return index >= 0 && _PyCode_ResumeWasQuickened(code->_co_exec, (uint32_t)index);
}

static inline void
mark_resume_quickened(PyCodeObject *code, int index)
{
    if (index >= 0) {
        _PyCode_MarkResumeQuickenedWord(code->_co_exec, (uint32_t)index);
    }
}

static inline void
clear_resume_quickened(PyCodeObject *code, int index)
{
    if (index >= 0) {
        _PyCode_ClearResumeQuickenedWord(code->_co_exec, (uint32_t)index);
    }
}

static inline int
get_line_delta(_PyCoLineInstrumentationData *line_data, int index)
{
    assert(line_data->bytes_per_entry >= 2);
    if (!Py_UNLIKELY(line_data->bytes_per_entry != 2)) {
        return (int)line_data->data[index * 2 + 1] + NO_LINE;
    }
    uint8_t *ptr = &line_data->data[index*line_data->bytes_per_entry+1];
    uint32_t value = *ptr;
    for (int idx = 2; idx < line_data->bytes_per_entry; idx++) {
        ptr++;
        int shift = (idx-1)*8;
        value |= ((uint32_t)(*ptr)) << shift;
    }
    assert(value < INT_MAX);
    /* NO_LINE is stored as zero. */
    return ((int)value) + NO_LINE;
}

static inline int
get_line_inline(PyCodeObject *code, _PyCoLineInstrumentationData *line_data, int index)
{
    assert(line_data != NULL);
    assert(index < _PyCode_IRSize(code));
    int line_delta = get_line_delta(line_data, index);
    return compute_line(code, line_delta);
}

static inline void
set_line_delta(_PyCoLineInstrumentationData *line_data, int index, int line_delta)
{
    /* Store line_delta + 2 as we need -2 to represent no line number */
    assert(line_delta >= NO_LINE);
    uint32_t adjusted = line_delta - NO_LINE;
    uint8_t *ptr = &line_data->data[index*line_data->bytes_per_entry+1];
    assert(adjusted < (1ULL << ((line_data->bytes_per_entry-1)*8)));
    assert(line_data->bytes_per_entry >= 2);
    *ptr = adjusted & 0xff;
    for (int idx = 2; idx < line_data->bytes_per_entry; idx++) {
        ptr++;
        adjusted >>= 8;
        *ptr = adjusted & 0xff;
    }
}

#ifdef INSTRUMENT_DEBUG

static void
dump_instrumentation_data_tools(PyCodeObject *code, uint8_t *tools, int i, FILE*out)
{
    if (tools == NULL) {
        fprintf(out, "tools = NULL");
    }
    else {
        fprintf(out, "tools = %d", tools[i]);
    }
}

static void
dump_instrumentation_data_lines(PyCodeObject *code, _PyCoLineInstrumentationData *lines, int i, FILE*out)
{
    if (lines == NULL) {
        fprintf(out, ", lines = NULL");
    }
    else {
        int flags = *get_line_flags_ptr(lines, i);
        int line_delta = get_line_delta(lines, i);
        fprintf(out, ", lines = {flags = %d, line_delta = %d)", flags, line_delta);
    }
}

static void
dump_instrumentation_data_line_tools(PyCodeObject *code, uint8_t *line_tools, int i, FILE*out)
{
    if (line_tools == NULL) {
        fprintf(out, ", line_tools = NULL");
    }
    else {
        fprintf(out, ", line_tools = %d", line_tools[i]);
    }
}

static void
dump_instrumentation_data_per_instruction(PyCodeObject *code, _PyCoMonitoringData *data, int i, FILE*out)
{
    const uint8_t *observe = code->_co_exec ? code->_co_exec->observe : NULL;
    if (observe == NULL) {
        fprintf(out, ", observe = NULL");
    }
    else {
        fprintf(out, ", observe = %d", observe[i]);
    }
    if (data->per_instruction_tools == NULL) {
        fprintf(out, ", per-inst tools = NULL");
    }
    else {
        fprintf(out, ", per-inst tools = %d", data->per_instruction_tools[i]);
    }
}

static void
dump_global_monitors(const char *prefix, _Py_GlobalMonitors monitors, FILE*out)
{
    fprintf(out, "%s monitors:\n", prefix);
    for (int event = 0; event < _PY_MONITORING_UNGROUPED_EVENTS; event++) {
        fprintf(out, "    Event %d: Tools %x\n", event, monitors.tools[event]);
    }
}

static void
dump_local_monitors(const char *prefix, _Py_LocalMonitors monitors, FILE*out)
{
    fprintf(out, "%s monitors:\n", prefix);
    for (int event = 0; event < _PY_MONITORING_UNGROUPED_EVENTS; event++) {
        fprintf(out, "    Event %d: Tools %x\n", event, monitors.tools[event]);
    }
}

/** NOTE:
 * Do not use PyCode_Addr2Line to determine the line number in instrumentation,
 * as `PyCode_Addr2Line` uses the monitoring data if it is available.
 */


/* No error checking -- Don't use this for anything but experimental debugging */
static void
dump_instrumentation_data(PyCodeObject *code, int star, FILE*out)
{
    _PyCoMonitoringData *data = code->_co_monitoring;
    fprintf(out, "\n");
    PyObject_Print(code->co_name, out, Py_PRINT_RAW);
    fprintf(out, "\n");
    if (data == NULL) {
        fprintf(out, "NULL\n");
        return;
    }
    dump_global_monitors("Global", _PyInterpreterState_GET()->monitors, out);
    dump_local_monitors("Code", data->local_monitors, out);
    dump_local_monitors("Active", data->active_monitors, out);
    int code_len = (int)_PyCode_IRSize(code);
    bool starred = false;
    PyCodeAddressRange range;
    _PyCode_InitAddressRange(code, &range);
    for (int i = 0; i < code_len; i += instr_length(code, i)) {
        int handler = code->_co_exec
            ? IR_HANDLER(code->_co_exec->words[i]) : base_handler(code, i);
        if (i == star) {
            fprintf(out, "**  ");
            starred = true;
        }
        fprintf(out, "Offset: %d, line: %d %s: ", i, _PyCode_CheckLineNumber(_PyCode_WordOffset(code, i), &range), _PyIR_HandlerName(handler));
        dump_instrumentation_data_tools(code, data->tools, i, out);
        dump_instrumentation_data_lines(code, data->lines, i, out);
        dump_instrumentation_data_line_tools(code, data->line_tools, i, out);
        dump_instrumentation_data_per_instruction(code, data, i, out);
        fprintf(out, "\n");
        ;
    }
    if (!starred && star >= 0) {
        fprintf(out, "Error offset not at valid instruction offset: %d\n", star);
        fprintf(out, "    ");
        dump_instrumentation_data_tools(code, data->tools, star, out);
        dump_instrumentation_data_lines(code, data->lines, star, out);
        dump_instrumentation_data_line_tools(code, data->line_tools, star, out);
        dump_instrumentation_data_per_instruction(code, data, star, out);
        fprintf(out, "\n");
    }
}

#define CHECK(test) do { \
    if (!(test)) { \
        dump_instrumentation_data(code, i, stderr); \
    } \
    assert(test); \
} while (0)

static void
sanity_check_instrumentation(PyCodeObject *code)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    _PyCoMonitoringData *data = code->_co_monitoring;
    if (data == NULL) {
        return;
    }
    _Py_GlobalMonitors global_monitors = _PyInterpreterState_GET()->monitors;
    _Py_LocalMonitors active_monitors;
    if (code->_co_monitoring) {
        _Py_LocalMonitors local_monitors = code->_co_monitoring->local_monitors;
        active_monitors = local_union(global_monitors, local_monitors);
    }
    else {
        _Py_LocalMonitors empty = (_Py_LocalMonitors) { 0 };
        active_monitors = local_union(global_monitors, empty);
    }
    assert(monitors_equals(
        code->_co_monitoring->active_monitors,
        active_monitors));
    int code_len = (int)_PyCode_IRSize(code);
    PyCodeAddressRange range;
    _PyCode_InitAddressRange(code, &range);
    for (int i = 0; i < code_len;) {
        int base = base_handler(code, i);
        if (is_observed_as(code, i, _PyIR_OBSERVE_LINE)) {
            CHECK(data->lines);
            CHECK(data->line_tools);
            CHECK(line_starts(data->lines, i) ||
                  (data->source_forced &&
                   (data->source_forced[i] & _PyIR_SOURCE_FORCE_LINE)));
            CHECK(i >= _PyCode_FirstTraceable(code));
            CHECK(_PyIR_HandlerFamily[base] != IR_FAMILY_Resume);
        }
        if (is_observed_as(code, i, _PyIR_OBSERVE_INSTRUCTION)) {
            CHECK(data->per_instruction_tools);
        }
        if (data->left_tools) {
            uint8_t left = data->left_tools[i];
            CHECK((active_monitors.tools[PY_MONITORING_EVENT_BRANCH_LEFT] & left) == left);
        }
        if (data->stop_tools) {
            uint8_t stop = data->stop_tools[i];
            CHECK((active_monitors.tools[PY_MONITORING_EVENT_STOP_ITERATION] & stop) == stop);
        }
        if (data->lines && line_starts(data->lines, i)) {
            int line1 = compute_line(code, get_line_delta(data->lines, i));
            int line2 = _PyCode_CheckLineNumber(_PyCode_WordOffset(code, i), &range);
            CHECK(line1 == line2);
        }
        if (data->tools) {
            uint8_t local_tools = data->tools[i];
            if (word_has_events(code, i)) {
                int event = primary_event(code, i);
                CHECK((active_monitors.tools[event] & local_tools) == local_tools);
            }
            else {
                CHECK(local_tools == 0xff);
            }
        }
        i += instr_length(code, i);
        assert(i <= code_len);
    }
}
#else

#define CHECK(test) assert(test)

#endif

static void
de_instrument_line(PyCodeObject *code, int i)
{
    set_observed(code, i, _PyIR_OBSERVE_LINE, false);
}

static void
de_instrument_per_instruction(PyCodeObject *code, int i)
{
    set_observed(code, i, _PyIR_OBSERVE_INSTRUCTION, false);
}

static void
instrument_line(PyCodeObject *code, int i)
{
    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    (void)monitoring;
    /* Entry instrumentation must refresh the code before any observer. */
    assert(_PyIR_HandlerFamily[base_handler(code, i)] != IR_FAMILY_Resume);
    CHECK(get_line_delta(monitoring->lines, i) > NO_LINE ||
          (monitoring->source_forced && (monitoring->source_forced[i] & _PyIR_SOURCE_FORCE_LINE)));
    set_observed(code, i, _PyIR_OBSERVE_LINE, true);
}

static void
instrument_per_instruction(PyCodeObject *code, int i)
{
    assert(_PyIR_HandlerFamily[base_handler(code, i)] != IR_FAMILY_Resume);
    set_observed(code, i, _PyIR_OBSERVE_INSTRUCTION, true);
}

/* Whether a tool listens at word i, in any per-location table.  The LINE
 * and INSTRUCTION tables count where the word is observed for them; the
 * other entries of the line table hold the tools of the code. */
static bool
location_has_tools(PyCodeObject *code, int i)
{
    _PyCoMonitoringData *m = code->_co_monitoring;
    return (word_has_events(code, i) && location_observed(m, i)) ||
           (m->line_tools && m->line_tools[i] &&
            is_observed_as(code, i, _PyIR_OBSERVE_LINE)) ||
           (m->per_instruction_tools && m->per_instruction_tools[i] &&
            is_observed_as(code, i, _PyIR_OBSERVE_INSTRUCTION));
}

/* Whether word i runs its family's observer in the observing evaluator: a
 * tool listens there for an event of its family, or a LINE source edge
 * leaves the branch (_PyIR_SOURCE_FORCE_BRANCH) */
static void
refresh_events_bit(PyCodeObject *code, int i)
{
    _PyCoMonitoringData *m = code->_co_monitoring;
    bool events = word_has_events(code, i) &&
        (location_observed(m, i) ||
         (m->source_forced && (m->source_forced[i] & _PyIR_SOURCE_FORCE_BRANCH)));
    set_observed(code, i, _PyIR_OBSERVE_EVENTS, events);
}

/* The observed mark of code follows its tools: set while a tool listens at
 * some word or source edge (observed_tools), and cleared once DISABLE has
 * removed the last one.  Its frames then go back to the normal evaluator at
 * their next RESUME or switch. */
static void
set_observed_mark(PyCodeObject *code, bool observed)
{
    uintptr_t version = code->_co_instrumentation_version;
    if (observed) {
        version |= _PyCode_OBSERVED_MARK;
        _PyJit_Retire(code->_co_exec);
        _PyTrace_CodeObserved(_PyInterpreterState_GET(), code->_co_exec);
    }
    else {
        version &= ~_PyCode_OBSERVED_MARK;
    }
    FT_ATOMIC_STORE_UINTPTR_RELEASE(code->_co_instrumentation_version, version);
    /* Word 0 follows the code's version and its observed mark */
    if (code->_co_exec != NULL) {
        _PyIR_SetStartWord(code->_co_exec, _PyInterpreterState_GET());
    }
    if (!observed) {
        _PyTrace_CodeUnobserved(_PyInterpreterState_GET());
    }
}

/* After DISABLE removed tools at word i, where a tool listened before if
 * `had` is set: the word's observer bit, and the mark once nothing listens */
static void
observation_disabled(PyCodeObject *code, int i, bool had)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    _PyCoMonitoringData *m = code->_co_monitoring;
    refresh_events_bit(code, i);
    if (had && !location_has_tools(code, i)) {
        assert(m->observed_tools > 0);
        if (--m->observed_tools == 0) {
            set_observed_mark(code, false);
        }
    }
}

/* The same for a source edge record j, whose LINE tools DISABLE cleared */
static void
source_observation_disabled(PyCodeObject *code, uint32_t j, bool had)
{
    _PyCoMonitoringData *m = code->_co_monitoring;
    if (had && m->source_line_tools[j] == 0) {
        assert(m->observed_tools > 0);
        if (--m->observed_tools == 0) {
            set_observed_mark(code, false);
        }
    }
}

/* Every word with events has its tools in the per-location tables while an
 * instrumented event is active (update_instrumentation_data()), so DISABLE
 * clears a bit there and rewrites no word. */
static void
remove_tools(PyCodeObject * code, int offset, int event, int tools)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    assert(event != PY_MONITORING_EVENT_LINE);
    assert(event != PY_MONITORING_EVENT_INSTRUCTION);
    assert(PY_MONITORING_IS_INSTRUMENTED_EVENT(event));
    assert(word_has_events(code, offset));
    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    assert(monitoring && monitoring->tools);
    if (in_stop_tools(code, offset, event)) {
        if (monitoring->stop_tools != NULL) {
            monitoring->stop_tools[offset] &= ~tools;
        }
    }
    else if (in_left_tools(code, offset, event)) {
        if (monitoring->left_tools != NULL) {
            monitoring->left_tools[offset] &= ~tools;
        }
    }
    else {
        monitoring->tools[offset] &= ~tools;
    }
    if (event == PY_MONITORING_EVENT_PY_RESUME) {
        clear_resume_quickened(code, offset);
    }
}

#ifndef NDEBUG
static bool
tools_is_subset_for_event(PyCodeObject * code, int event, int tools)
{
    int global_tools = _PyInterpreterState_GET()->monitors.tools[event];
    int local_tools = code->_co_monitoring->local_monitors.tools[event];
    return tools == ((global_tools | local_tools) & tools);
}
#endif

static void
remove_line_tools(PyCodeObject * code, int offset, int tools)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    assert(monitoring && monitoring->line_tools);
    monitoring->line_tools[offset] &= ~tools;
    if (monitoring->line_tools[offset] == 0 &&
        !(monitoring->source_forced && (monitoring->source_forced[offset] & _PyIR_SOURCE_FORCE_LINE)))
    {
        de_instrument_line(code, offset);
    }
}

static void
add_tools(PyCodeObject * code, int offset, int event, int tools)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    assert(event != PY_MONITORING_EVENT_LINE);
    assert(event != PY_MONITORING_EVENT_INSTRUCTION);
    assert(PY_MONITORING_IS_INSTRUMENTED_EVENT(event));
    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    assert(monitoring && monitoring->tools);
    assert(tools_is_subset_for_event(code, event, tools));
    if (in_stop_tools(code, offset, event)) {
        assert(monitoring->stop_tools);
        monitoring->stop_tools[offset] |= tools;
    }
    else if (in_left_tools(code, offset, event)) {
        assert(monitoring->left_tools);
        monitoring->left_tools[offset] |= tools;
    }
    else {
        monitoring->tools[offset] |= tools;
    }
    if (event == PY_MONITORING_EVENT_PY_RESUME) {
        clear_resume_quickened(code, offset);
    }
}

static void
add_line_tools(PyCodeObject * code, int offset, int tools)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    assert(tools_is_subset_for_event(code, PY_MONITORING_EVENT_LINE, tools));
    assert(code->_co_monitoring && code->_co_monitoring->line_tools);
    code->_co_monitoring->line_tools[offset] |= tools;
    instrument_line(code, offset);
}


static void
add_per_instruction_tools(PyCodeObject * code, int offset, int tools)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    assert(tools_is_subset_for_event(code, PY_MONITORING_EVENT_INSTRUCTION, tools));
    assert(code->_co_monitoring && code->_co_monitoring->per_instruction_tools);
    code->_co_monitoring->per_instruction_tools[offset] |= tools;
    instrument_per_instruction(code, offset);
}


static void
remove_per_instruction_tools(PyCodeObject * code, int offset, int tools)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    assert(monitoring && monitoring->per_instruction_tools);
    monitoring->per_instruction_tools[offset] &= ~tools;
    if (monitoring->per_instruction_tools[offset] == 0 &&
        !(monitoring->source_forced && (monitoring->source_forced[offset] & _PyIR_SOURCE_FORCE_INGRESS)))
    {
        de_instrument_per_instruction(code, offset);
    }
}


/* A borrowed object as a word of a vectorcall window: the window's owner
 * (the caller) keeps the object alive and nothing closes the word. */
static inline PyValue
_borrowed_word_impl(PyObject *obj)
{
    PyValue word;
    _PyValue_WindowPut(&word, PyValue_FromObjectBorrow(obj));
    return word;
}
#define _borrowed_word(obj) _borrowed_word_impl(_PyObject_CAST(obj))

/* Return 1 if DISABLE returned, -1 if error, 0 otherwise */
static int
call_one_instrument(
    PyInterpreterState *interp, PyThreadState *tstate, const PyValue *args,
    size_t nargsf, int8_t tool, int event, const _PyIRObserverSpec *context)
{
    assert(0 <= tool && tool < 8);
    assert(tstate->tracing == 0);
    PyObject *instrument = Py_XNewRef(interp->monitoring_callables[tool][event]);
    if (instrument == NULL) {
        return 0;
    }
    int old_what = tstate->what_event;
    tstate->what_event = event;
    tstate->tracing++;
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    _PyInterpreterFrame *old_observed = impl->observed_frame;
    impl->observed_frame = tstate->current_frame;
    _PyIRObserverSpec unsupported = {.phase = _PY_IR_OBSERVER_UNSUPPORTED};
    _PyIRObserverScope scope;
    _PyEval_EnterObserverContext(tstate, context ? context : &unsupported, &scope);
    PyValue res = _PyValue_VectorcallTstate(
        tstate, _borrowed_word(instrument), args, nargsf, NULL);
    _PyEval_LeaveObserverContext(tstate, &scope);
    impl->observed_frame = old_observed;
    /* Drop instrument and drain any finalizer queued by its release while
     * tstate->tracing is still incremented so a self-unregistering callback's
     * __del__ is not spuriously monitored (matching upstream). */
    _PyObject_DecRefDraining(instrument);
    tstate->tracing--;
    tstate->what_event = old_what;
    if (PyValue_IsNull(res)) {
        return -1;
    }
    if (PyValue_IsObject(res) &&
        PyValue_AsKnownObjectBorrow(res) == &_PyInstrumentation_DISABLE) {
        assert(_Py_IsImmortal(&_PyInstrumentation_DISABLE));
        return 1;
    }
    PyValue_CLOSE(res);
    return 0;
}

static const int8_t MOST_SIGNIFICANT_BITS[16] = {
    -1, 0, 1, 1,
    2, 2, 2, 2,
    3, 3, 3, 3,
    3, 3, 3, 3,
};

/* We could use _Py_bit_length here, but that is designed for larger (32/64)
 * bit ints, and can perform relatively poorly on platforms without the
 * necessary intrinsics. */
static inline int most_significant_bit(uint8_t bits) {
    assert(bits != 0);
    if (bits > 15) {
        return MOST_SIGNIFICANT_BITS[bits>>4]+4;
    }
    return MOST_SIGNIFICANT_BITS[bits];
}

static uint32_t
global_version(PyInterpreterState *interp)
{
    uint32_t version = (uint32_t)_Py_atomic_load_uintptr_relaxed(
        &interp->ceval.instrumentation_version);
#ifdef Py_DEBUG
    PyThreadState *tstate = _PyThreadState_GET();
    uint32_t thread_version =
        (uint32_t)(_Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) &
                   ~_PY_EVAL_EVENTS_MASK);
    assert(thread_version == version);
#endif
    return version;
}

/* Atomically set the given version in the given location, without touching
   anything in _PY_EVAL_EVENTS_MASK. */
static void
set_version_raw(uintptr_t *ptr, uint32_t version)
{
    uintptr_t old = _Py_atomic_load_uintptr_relaxed(ptr);
    uintptr_t new;
    do {
        new = (old & _PY_EVAL_EVENTS_MASK) | version;
    } while (!_Py_atomic_compare_exchange_uintptr(ptr, &old, new));
}

static void
set_global_version(PyThreadState *tstate, uint32_t version)
{
    ASSERT_WORLD_STOPPED();

    assert((version & _PY_EVAL_EVENTS_MASK) == 0);
    /* The eval breaker never holds the observed mark of a code's version */
    assert(((uintptr_t)version & _PyCode_OBSERVED_MARK) == 0);
    PyInterpreterState *interp = tstate->interp;
    set_version_raw(&interp->ceval.instrumentation_version, version);
    _PyEval_BumpObserverEpoch();
    _PyIR_StartsStale(interp);

#ifdef Py_GIL_DISABLED
    // Set the version on all threads in free-threaded builds.
    _Py_FOR_EACH_TSTATE_BEGIN(interp, tstate) {
        set_version_raw(&tstate->eval_breaker, version);
    };
    _Py_FOR_EACH_TSTATE_END(interp);
#else
    // Normal builds take the current version from instrumentation_version when
    // attaching a thread, so we only have to set the current thread's version.
    set_version_raw(&tstate->eval_breaker, version);
#endif
}

static bool
is_version_up_to_date(PyCodeObject *code, PyInterpreterState *interp)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    return global_version(interp) ==
           (code->_co_instrumentation_version & ~_PyCode_OBSERVED_MARK);
}

#ifndef NDEBUG
static bool
instrumentation_cross_checks(PyInterpreterState *interp, PyCodeObject *code)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    _Py_LocalMonitors expected = local_union(
        interp->monitors,
        code->_co_monitoring->local_monitors);
    return monitors_equals(code->_co_monitoring->active_monitors, expected);
}

static int
debug_check_sanity(PyInterpreterState *interp, PyCodeObject *code)
{
    int res;
    LOCK_CODE(code);
    res = is_version_up_to_date(code, interp) &&
          instrumentation_cross_checks(interp, code);
    UNLOCK_CODE();
    return res;
}

#endif

static inline uint8_t
get_tools_for_instruction(PyCodeObject *code, PyInterpreterState *interp, int i, int event)
{
    uint8_t tools;
    assert(event != PY_MONITORING_EVENT_LINE);
    assert(event != PY_MONITORING_EVENT_INSTRUCTION);
    if (event >= _PY_MONITORING_UNGROUPED_EVENTS) {
        assert(event == PY_MONITORING_EVENT_C_RAISE ||
                event == PY_MONITORING_EVENT_C_RETURN);
        event = PY_MONITORING_EVENT_CALL;
    }
    assert(_PY_MONITORING_IS_UNGROUPED_EVENT(event));
    /* An observer may run for code that no tool observes: a frame that has
     * not yet left the observing evaluator after monitoring ended */
    if (code->_co_monitoring == NULL) {
        return 0;
    }
    CHECK(debug_check_sanity(interp, code));
    if (PY_MONITORING_IS_INSTRUMENTED_EVENT(event)) {
        /* Instrumented events use per-instruction tool bitmaps, which exist
         * while any instrumented event is active */
        if (code->_co_monitoring->tools == NULL) {
            return 0;
        }
        if (in_stop_tools(code, i, event)) {
            uint8_t *stop_tools = code->_co_monitoring->stop_tools;
            return stop_tools ? stop_tools[i] : 0;
        }
        if (in_left_tools(code, i, event)) {
            uint8_t *left_tools = code->_co_monitoring->left_tools;
            return left_tools ? left_tools[i] : 0;
        }
        tools = code->_co_monitoring->tools[i];
    }
    else {
        /* Other (non-instrumented) events are not tied to specific instructions;
         * use the code-object-level active_monitors bitmap instead. */
        tools = code->_co_monitoring->active_monitors.tools[event];
    }
    return tools;
}

static const char *const event_names [] = {
    [PY_MONITORING_EVENT_PY_START] = "PY_START",
    [PY_MONITORING_EVENT_PY_RESUME] = "PY_RESUME",
    [PY_MONITORING_EVENT_PY_RETURN] = "PY_RETURN",
    [PY_MONITORING_EVENT_PY_YIELD] = "PY_YIELD",
    [PY_MONITORING_EVENT_CALL] = "CALL",
    [PY_MONITORING_EVENT_LINE] = "LINE",
    [PY_MONITORING_EVENT_INSTRUCTION] = "INSTRUCTION",
    [PY_MONITORING_EVENT_JUMP] = "JUMP",
    [PY_MONITORING_EVENT_BRANCH] = "BRANCH",
    [PY_MONITORING_EVENT_BRANCH_LEFT] = "BRANCH_LEFT",
    [PY_MONITORING_EVENT_BRANCH_RIGHT] = "BRANCH_RIGHT",
    [PY_MONITORING_EVENT_C_RETURN] = "C_RETURN",
    [PY_MONITORING_EVENT_PY_THROW] = "PY_THROW",
    [PY_MONITORING_EVENT_RAISE] = "RAISE",
    [PY_MONITORING_EVENT_RERAISE] = "RERAISE",
    [PY_MONITORING_EVENT_EXCEPTION_HANDLED] = "EXCEPTION_HANDLED",
    [PY_MONITORING_EVENT_C_RAISE] = "C_RAISE",
    [PY_MONITORING_EVENT_PY_UNWIND] = "PY_UNWIND",
    [PY_MONITORING_EVENT_STOP_ITERATION] = "STOP_ITERATION",
};

/* Disable an "other" (non-instrumented) event (e.g. PY_UNWIND) for a single
 * tool on this code object.  Must be called with the world stopped or the
 * code lock held. */
static void
remove_local_tool(PyCodeObject *code, PyInterpreterState *interp,
                  int event, int tool)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    assert(_PY_MONITORING_IS_UNGROUPED_EVENT(event));
    assert(!PY_MONITORING_IS_INSTRUMENTED_EVENT(event));
    assert(code->_co_monitoring);
    code->_co_monitoring->local_monitors.tools[event] &= ~(1 << tool);
    /* Recompute active_monitors for this event as the union of global and
     * (now updated) local monitors. */
    code->_co_monitoring->active_monitors.tools[event] =
        interp->monitors.tools[event] |
        code->_co_monitoring->local_monitors.tools[event];
}

static inline _PyPendingCallDisable *
pending_call_disable_data(_PyThreadStateImpl *impl)
{
    return impl->pending_call_disables.heap_entries != NULL
        ? impl->pending_call_disables.heap_entries
        : impl->pending_call_disables.inline_entries;
}

static inline void
pending_call_disable_maybe_shrink(_PyThreadStateImpl *impl)
{
    if (impl->pending_call_disables.count == 0 &&
        impl->pending_call_disables.heap_entries != NULL)
    {
        PyMem_RawFree(impl->pending_call_disables.heap_entries);
        impl->pending_call_disables.heap_entries = NULL;
        impl->pending_call_disables.cap = 0;
    }
}

static void
pending_call_disable_clear(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    _PyPendingCallDisable *entries = pending_call_disable_data(impl);
    for (int i = 0; i < impl->pending_call_disables.count; ) {
        _PyPendingCallDisable *e = &entries[i];
        if (e->frame == frame) {
            entries[i] = entries[--impl->pending_call_disables.count];
        }
        else {
            i++;
        }
    }
    pending_call_disable_maybe_shrink(impl);
}

static bool
frame_on_tstate_chain(PyThreadState *tstate, _PyInterpreterFrame *target)
{
    for (_PyInterpreterFrame *f = tstate->current_frame; f != NULL; f = f->previous) {
        if (f == target) {
            return true;
        }
    }
    return false;
}

static void
pending_call_disable_record(PyThreadState *tstate, _PyInterpreterFrame *frame,
                            _PyInstr *instr, uint8_t tools)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    pending_call_disable_clear(tstate, frame);
    int cap = impl->pending_call_disables.heap_entries != NULL
        ? impl->pending_call_disables.cap
        : _Py_PENDING_CALL_DISABLE_INLINE_CAP;
    if (impl->pending_call_disables.count == cap) {
        _PyPendingCallDisable *entries = pending_call_disable_data(impl);
        for (int i = 0; i < impl->pending_call_disables.count; ) {
            _PyPendingCallDisable *e = &entries[i];
            if (!frame_on_tstate_chain(tstate, e->frame)) {
                entries[i] = entries[--impl->pending_call_disables.count];
            }
            else {
                i++;
            }
        }
    }
    if (impl->pending_call_disables.count == cap) {
        int new_cap = cap <= INT_MAX / 2 ? cap * 2 : 0;
        _PyPendingCallDisable *grown = NULL;
        if (new_cap > cap &&
            (size_t)new_cap <= SIZE_MAX / sizeof(_PyPendingCallDisable))
        {
            if (impl->pending_call_disables.heap_entries == NULL) {
                grown = PyMem_RawMalloc((size_t)new_cap * sizeof(_PyPendingCallDisable));
                if (grown != NULL) {
                    memcpy(grown, impl->pending_call_disables.inline_entries,
                           (size_t)impl->pending_call_disables.count * sizeof(_PyPendingCallDisable));
                }
            }
            else {
                grown = PyMem_RawRealloc(
                    impl->pending_call_disables.heap_entries,
                    (size_t)new_cap * sizeof(_PyPendingCallDisable));
            }
        }
        if (grown != NULL) {
            impl->pending_call_disables.heap_entries = grown;
            impl->pending_call_disables.cap = new_cap;
        }
        else {
            _PyPendingCallDisable *entries = pending_call_disable_data(impl);
            memmove(&entries[0], &entries[1],
                    (size_t)(cap - 1) * sizeof(_PyPendingCallDisable));
            impl->pending_call_disables.count = cap - 1;
        }
    }
    _PyPendingCallDisable *entries = pending_call_disable_data(impl);
    entries[impl->pending_call_disables.count++] =
        (_PyPendingCallDisable){frame, instr, tools};
}

static uint8_t
pending_call_disable_take(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyInstr *instr)
{
    _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
    _PyPendingCallDisable *entries = pending_call_disable_data(impl);
    for (int i = 0; i < impl->pending_call_disables.count; i++) {
        _PyPendingCallDisable *e = &entries[i];
        if (e->frame == frame && e->instr == instr) {
            uint8_t tools = e->tools;
            entries[i] = entries[--impl->pending_call_disables.count];
            pending_call_disable_maybe_shrink(impl);
            return tools;
        }
    }
    return 0;
}

static int
call_instrumentation_vector_offset(
    _PyInstr *instr, PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *arg2,
    Py_ssize_t nargs, PyValue args[],
    const _PyIRObserverSpec *context)
{
    if (tstate->tracing) {
        return 0;
    }
    assert(!_PyErr_Occurred(tstate));
    assert(PyValue_IsNull(args[0]));
    _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
    if (event == PY_MONITORING_EVENT_CALL &&
        tstate_impl->pending_call_disables.count > 0)
    {
        pending_call_disable_clear(tstate, frame);
    }
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int offset = instr_offset(frame, instr);
    PyInterpreterState *interp = tstate->interp;
    /* An observer runs wherever a tool listens to any event of its family:
     * the arguments are made only for an event that a tool listens to */
    uint8_t tools = get_tools_for_instruction(code, interp, offset, event);
    if ((event == PY_MONITORING_EVENT_C_RETURN ||
         event == PY_MONITORING_EVENT_C_RAISE) &&
        tstate_impl->pending_call_disables.count > 0)
    {
        uint8_t extra = pending_call_disable_take(tstate, frame, instr);
        if (extra && code->_co_monitoring != NULL &&
            !code->_co_monitoring->multitools)
        {
            tools |= extra & code->_co_monitoring->active_monitors.tools[PY_MONITORING_EVENT_CALL];
        }
    }
    if (tools == 0) {
        return 0;
    }
    /* Fast path for sys.settrace on PY_START/PY_RESUME/PY_RETURN (mirroring
     * _Py_call_instrumentation_line): PY_MONITORING_SYS_TRACE_ID is bit 7
     * (highest tool id, so callback order matches the loop below) and its
     * legacy handlers never return DISABLE. */
    if ((tools & (1 << PY_MONITORING_SYS_TRACE_ID)) &&
        (event == PY_MONITORING_EVENT_PY_START ||
         event == PY_MONITORING_EVENT_PY_RESUME ||
         event == PY_MONITORING_EVENT_PY_RETURN) &&
        frame == tstate->current_frame &&
        !_PyFrame_IsIncomplete(frame))
    {
        _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
        _Py_valuetracefunc tracefunc = impl->value_tracefunc;
        if (tracefunc != NULL &&
            interp->monitoring_callables[PY_MONITORING_SYS_TRACE_ID][event] != NULL)
        {
            int trace_what = event == PY_MONITORING_EVENT_PY_RETURN
                ? PyTrace_RETURN : PyTrace_CALL;
            PyValueBorrow trace_arg = event == PY_MONITORING_EVENT_PY_RETURN
                ? PyValue_Borrow(args[3]) : PyValue_Borrow(PyValue_None);
            int old_what = tstate->what_event;
            tstate->what_event = event;
            tstate->tracing++;
            _PyInterpreterFrame *old_observed = impl->observed_frame;
            impl->observed_frame = tstate->current_frame;
            _PyIRObserverSpec unsupported = {.phase = _PY_IR_OBSERVER_UNSUPPORTED};
            _PyIRObserverScope scope;
            _PyEval_EnterObserverContext(tstate, context ? context : &unsupported, &scope);
            int err = 0;
            PyFrameObject *frame_obj = _PyFrame_GetFrameObject(frame);
            if (frame_obj == NULL) {
                err = -1;
            }
            else {
                if (Py_UNLIKELY(frame_obj->f_trace_opcodes)) {
                    err = _PyEval_SetOpcodeTrace(frame_obj, true);
                }
                if (err == 0) {
                    Py_INCREF(frame_obj);
                    err = tracefunc(tstate->c_traceobj, frame_obj, trace_what, trace_arg);
                    if (frame_obj->f_line_next < 0) {
                        frame_obj->f_lineno = 0;
                    }
                    Py_DECREF(frame_obj);
                }
            }
            _PyEval_LeaveObserverContext(tstate, &scope);
            impl->observed_frame = old_observed;
            tstate->tracing--;
            tstate->what_event = old_what;
            if (err) {
                return -1;
            }
        }
        tools &= (uint8_t)~(1u << PY_MONITORING_SYS_TRACE_ID);
        if (tools == 0) {
            return 0;
        }
    }
    assert(PyValue_IsNull(args[1]));
    /* A borrowed word: the frame owns the code for the call. */
    args[1] = _borrowed_word(code);
    /* Offsets visible to users are byte offsets into co_code, like those of
     * dis and of the line and exception tables. They are inline ints: no
     * allocation. A site with _PY_IR_LOC_EVENT supplies the exact reported
     * bytecode coordinate (e.g. END_ASYNC_FOR BRANCH_RIGHT or committed-branch
     * RAISE/PY_UNWIND). */
    if (PyValue_IsNull(args[2])) {
        int reported_offset = (context != NULL && _PyIRBcLoc_HasEvent(&context->loc))
            ? _PyBc_ToBytes((PyBcPC){context->loc.event_bc})
            : event_offset(code, instr_offset(frame, arg2), event);
        args[2] = PyValue_FromInt64(reported_offset);
    }
    size_t nargsf = (size_t) nargs | PY_VECTORCALL_ARGUMENTS_OFFSET;
    PyValue *callargs = &args[1];
    int err = 0;
    uint8_t disabled_call_tools = 0;
    while (tools) {
        int tool = most_significant_bit(tools);
        assert(tool >= 0 && tool < 8);
        assert(tools & (1 << tool));
        tools ^= (1 << tool);
        PyValue saved_arg2 = PyValue_NULL;
        bool swapped_arg2 = false;
        if (tool == PY_MONITORING_SYS_TRACE_ID &&
            event == PY_MONITORING_EVENT_JUMP &&
            nargs >= 3 && PyValue_IsInlineInt(PyValue_Borrow(callargs[2])))
        {
            int bc_to = (int)PyValue_InlineInt64(PyValue_Borrow(callargs[2]));
            int w = _PyCode_OffsetWord(code, bc_to);
            if (w >= 0 && w < (int)_PyCode_IRSize(code)) {
                int word_to = _PyCode_WordOffset(code, w);
                if (word_to != bc_to) {
                    saved_arg2 = callargs[2];
                    callargs[2] = PyValue_FromInt64(word_to);
                    swapped_arg2 = true;
                }
            }
        }
        int res = call_one_instrument(interp, tstate, callargs, nargsf, tool, event, context);
        if (swapped_arg2) {
            callargs[2] = saved_arg2;
        }
        if (res == 0) {
            /* Nothing to do */
        }
        else if (res < 0) {
            /* error */
            err = -1;
            break;
        }
        else {
            /* DISABLE */
            if (PY_MONITORING_IS_INSTRUMENTED_EVENT(event)) {
                _PyEval_StopTheWorld(interp);
                bool had = location_has_tools(code, offset);
                remove_tools(code, offset, event, 1 << tool);
                observation_disabled(code, offset, had);
                _PyEval_StartTheWorld(interp);
                if (event == PY_MONITORING_EVENT_CALL &&
                    (code->_co_monitoring == NULL || !code->_co_monitoring->multitools))
                {
                    disabled_call_tools |= (uint8_t)(1u << tool);
                }
            }
            else if (_PY_MONITORING_IS_UNGROUPED_EVENT(event)) {
                /* Other (non-instrumented) event: disable for this code object. */
                _PyEval_StopTheWorld(interp);
                remove_local_tool(code, interp, event, tool);
                _PyEval_StartTheWorld(interp);
            }
            else {
                PyErr_Format(PyExc_ValueError,
                              "Cannot disable %s events. Callback removed.",
                             event_names[event]);
                /* Clear tool to prevent infinite loop */
                Py_CLEAR(interp->monitoring_callables[tool][event]);
                err = -1;
                break;
            }
        }
    }
    if (err == 0 && disabled_call_tools != 0) {
        pending_call_disable_record(tstate, frame, instr, disabled_call_tools);
    }
    return err;
}

static inline int
call_instrumentation_vector_context(
    _PyInstr *instr, PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *arg2, Py_ssize_t nargs, PyValue args[],
    const _PyIRObserverSpec *context)
{
    return call_instrumentation_vector_offset(
        instr, tstate, event, frame, arg2, nargs, args, context);
}

static inline int
call_instrumentation_vector(
    _PyInstr *instr, PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *arg2, Py_ssize_t nargs, PyValue args[])
{
    return call_instrumentation_vector_offset(
        instr, tstate, event, frame, arg2, nargs, args, NULL);
}

/* A successful debugger commit can select the same physical word. The
 * generation distinguishes that intent from frameobject creation or a lazy
 * public line-cache update. This state is used only around observed callbacks. */
typedef struct {
    _PyInstr *instruction;
    uint64_t generation;
    uint64_t unwind_generation;
    int prev_min_unwound_slot;
} ObserverRedirectState;

static ObserverRedirectState
observer_redirect_state(_PyInterpreterFrame *frame)
{
    PyFrameObject *obj = frame->frame_obj;
    return (ObserverRedirectState){
        frame->instr_ptr,
        obj ? obj->f_lineno_generation : 0,
        obj ? obj->f_lineno_unwind_generation : 0,
        INT_MAX,
    };
}

static ObserverRedirectState
observer_redirect_begin(_PyInterpreterFrame *frame)
{
    PyFrameObject *obj = frame->frame_obj;
    int prev_min = INT_MAX;
    if (obj != NULL) {
        prev_min = obj->f_lineno_min_unwound_slot;
        obj->f_lineno_min_unwound_slot = INT_MAX;
    }
    return (ObserverRedirectState){
        frame->instr_ptr,
        obj ? obj->f_lineno_generation : 0,
        obj ? obj->f_lineno_unwind_generation : 0,
        prev_min,
    };
}

static void
observer_redirect_end(_PyInterpreterFrame *frame, ObserverRedirectState before)
{
    PyFrameObject *obj = frame->frame_obj;
    if (obj == NULL) {
        return;
    }
    if (before.prev_min_unwound_slot < 0 || obj->f_lineno_min_unwound_slot < 0) {
        obj->f_lineno_min_unwound_slot = -1;
    }
    else if (before.prev_min_unwound_slot < obj->f_lineno_min_unwound_slot) {
        obj->f_lineno_min_unwound_slot = before.prev_min_unwound_slot;
    }
}

static bool
observer_redirected(_PyInterpreterFrame *frame, ObserverRedirectState before)
{
    ObserverRedirectState after = observer_redirect_state(frame);
    return after.instruction != before.instruction ||
           after.generation != before.generation;
}

static _PyExceptionHandler find_exception_handler_at(PyCodeObject *code, int index);
static _PyIRObservationMap observation_map(PyCodeObject *code);

/* Resolve the enclosing exception handler for an elided source-only target
 * bytecode unit (e.g. `pass` or `try:` preceding a different `try:` block). */
static _PyExceptionHandler
find_exception_handler_for_bc(PyCodeObject *code, int best_addr, int bc_unit)
{
    _PyIRObservationMap map = observation_map(code);
    for (uint32_t j = 0; j < map.nrecords; j++) {
        _PyIRObservationEvent ev;
        _PyIRObservation_Event(&map, j, &ev);
        if (ev.to == best_addr && ev.offset == bc_unit) {
            return (_PyExceptionHandler){
                .exc_slot = ev.exc_slot,
                .handler = ev.handler,
                .recipe = ev.recipe,
                .handled = ev.handler >= 0,
                .lasti = ev.lasti,
            };
        }
    }
    unsigned char *scan = (unsigned char *)PyBytes_AS_STRING(code->co_exceptiontable);
    unsigned char *end = scan + PyBytes_GET_SIZE(code->co_exceptiontable);
    int bc_handler = -1;
    while (scan < end) {
        int start_offset, size, handler, depth_and_lasti;
        scan = parse_varint(scan, &start_offset);
        scan = parse_varint(scan, &size);
        scan = parse_varint(scan, &handler);
        scan = parse_varint(scan, &depth_and_lasti);
        if (start_offset > bc_unit) {
            break;
        }
        if (bc_unit < start_offset + size) {
            bc_handler = handler;
            break;
        }
    }
    if (bc_handler < 0) {
        return (_PyExceptionHandler){0};
    }
    int target_word = _PyCode_OffsetWord(code, bc_handler * (int)sizeof(_Py_CODEUNIT));
    _PyExceptionHandler landing = find_exception_handler_at(code, best_addr);
    if (landing.handled && landing.handler == target_word) {
        return landing;
    }
    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(code);
    const unsigned char *sscan = semantic.exceptions;
    const unsigned char *send = sscan + semantic.exceptions_size;
    while (sscan < send) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&sscan, send, &entry) < 0) {
            break;
        }
        if (entry.target == target_word) {
            return (_PyExceptionHandler){
                .exc_slot = entry.slot,
                .handler = entry.target,
                .recipe = entry.recipe,
                .handled = 1,
                .lasti = entry.lasti,
            };
        }
    }
    return (_PyExceptionHandler){0};
}

/* Exception handler valid for the post-redirect continuation published by
 * frame_lineno_set_impl().  Used whenever a redirect unwound enclosing
 * except/saved-local/temp state that invalidates the pre-redirect handler. */
static _PyExceptionHandler
post_redirect_handler(PyCodeObject *code, _PyInterpreterFrame *frame)
{
    PyFrameObject *obj = frame->frame_obj;
    if (obj != NULL && obj->f_line_next >= 0) {
        if (obj->f_line_previous <= -2) {
            uint32_t start_idx = (uint32_t)(-(obj->f_line_previous + 2));
            _PyIRObservationMap map = observation_map(code);
            if (start_idx < map.nrecords) {
                _PyIRObservationEvent ev;
                _PyIRObservation_Event(&map, start_idx, &ev);
                return (_PyExceptionHandler){
                    .exc_slot = ev.exc_slot,
                    .handler = ev.handler,
                    .recipe = ev.recipe,
                    .handled = ev.handler >= 0,
                    .lasti = ev.lasti,
                };
            }
        }
        else if (obj->f_lineno_redirect_bc >= 0) {
            return find_exception_handler_for_bc(code, obj->f_line_next,
                                                 obj->f_lineno_redirect_bc);
        }
    }
    return find_exception_handler_at(code, instr_offset(frame, frame->instr_ptr));
}

/* Decide whether `preferred` (the upstream-faithful pre-redirect exception
 * handler: source site for LINE/PY_YIELD/PY_RESUME/STOP_ITERATION/INSTRUCTION,
 * or branch destination for BRANCH/JUMP) remains structurally compatible with
 * the frame's live slots after a callback's f_lineno redirect.
 *
 * When frame_lineno_set_impl() did not unwind any enclosing except/saved-local
 * or temp slot below `preferred.exc_slot - preferred.lasti`, `preferred` is
 * completely memory-safe and matches upstream CPython.  When it did unwind
 * such state (e.g. exiting an outer `except:` block or `for` loop), entering
 * `preferred` would read a cleared PyValue_NULL home (SIGABRT/SIGSEGV; also
 * stack-underflow UB in upstream CPython), so we select the post-redirect
 * handler valid for the unwound frame state instead. */
static _PyExceptionHandler
resolve_redirect_error_handler(PyCodeObject *code, _PyInterpreterFrame *frame,
                               ObserverRedirectState before,
                               _PyExceptionHandler preferred)
{
    if (!preferred.handled || !observer_redirected(frame, before)) {
        return preferred;
    }
    ObserverRedirectState after = observer_redirect_state(frame);
    if (after.unwind_generation == before.unwind_generation) {
        return preferred;
    }
    int first = preferred.exc_slot - preferred.lasti;
    PyFrameObject *obj = frame->frame_obj;
    int min_slot = (obj != NULL && obj->f_lineno_min_unwound_slot != INT_MAX)
        ? obj->f_lineno_min_unwound_slot
        : -1;
    if (min_slot < 0 || min_slot < first || preferred.recipe != 0) {
        return post_redirect_handler(code, frame);
    }
    return preferred;
}

/* Unified redirect+raise attribution for non-branch observer callbacks
 * (LINE, PY_YIELD, PY_RESUME, PY_START, STOP_ITERATION, INSTRUCTION).
 *
 * Whenever a callback redirected frame.f_lineno before raising (whether to a
 * real word or an elided source line), record an explicit _PyObserverErrorSite:
 *   - Uses `site`'s pre-redirect handler when safe (unifying real and elided
 *     LINE/PY_YIELD/PY_RESUME redirects with upstream CPython), or falls back
 *     to the post-redirect handler if f_lineno unwound enclosing dynamic state.
 *   - Preserves an elided target line via f_source_event_error = 0 so
 *     PyTraceBack_Here and direct unwind report the redirected line, while
 *     consume_frame_source_error clears it before entering a caught handler. */
static void
record_observer_redirect_error(PyThreadState *tstate, _PyInterpreterFrame *frame,
                               _PyInstr *site, ObserverRedirectState before)
{
    if (!observer_redirected(frame, before)) {
        return;
    }
    PyFrameObject *obj = frame->frame_obj;
    if (obj != NULL && obj->f_lineno > 0 && obj->f_line_next >= 0 &&
        obj->f_source_event_error < 0)
    {
        obj->f_source_event_error = 0;
    }
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int site_word = instr_offset(frame, site);
    _PyExceptionHandler preferred = find_exception_handler_at(code, site_word);
    _PyExceptionHandler found = resolve_redirect_error_handler(
        code, frame, before, preferred);
    _PyObserverErrorSite err_site = {
        .frame = frame,
        .loc = _PyIR_NO_BC_LOC,
        .exc_slot = found.exc_slot,
        .handler = found.handler,
        .recipe = found.recipe,
        .handled = found.handled,
        .lasti = found.lasti,
    };
    _PyEval_RecordObserverError(tstate, &err_site);
}

Py_NO_INLINE int
_Py_call_instrumentation(
    PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *instr)
{
    ObserverRedirectState before = observer_redirect_begin(frame);
    PyValue args[3] = { PyValue_NULL, PyValue_NULL, PyValue_NULL };
    int err = call_instrumentation_vector(instr, tstate, event, frame, instr, 2, args);
    if (err) {
        record_observer_redirect_error(tstate, frame, instr, before);
    }
    observer_redirect_end(frame, before);
    return err;
}

Py_NO_INLINE int
(_Py_call_instrumentation_arg)(
    PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *instr, PyValueBorrow arg)
{
    ObserverRedirectState before = observer_redirect_begin(frame);
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL,
                        PyValue_XDUP(arg) };
    int err;
    if (event == PY_MONITORING_EVENT_PY_YIELD) {
        /* Yield.Observed / YieldFrom.Observed snapshot the yielded value
         * before firing PY_YIELD while keeping frame homes intact, placing
         * the frame in the explicit YIELD_READY (captured) phase anchored on
         * YIELD_VALUE from _PyBcFacts for debugger f_lineno jumps. */
        PyCodeObject *code = _PyFrame_GetCode(frame);
        int word = instr_offset(frame, instr);
        PyBcPC span_start, span_end;
        word_bc_span(code, word, &span_start, &span_end);
        PyBcPC yield_pc = _PyBc_FindYieldInSpan(
            code, code_bc_facts(code), span_start, span_end);
        int32_t word_u = _PyBc_IsValid(span_start) ? span_start.unit : -1;
        _PyIRBcLoc loc = {
            .event_bc = word_u,
            .handler_bc = word_u,
            .tb_bc = word_u,
            .anchor_bc = _PyBc_IsValid(yield_pc) ? yield_pc.unit : word_u,
            .flags = (_PyBc_IsValid(span_start)
                          ? (_PY_IR_LOC_EVENT | _PY_IR_LOC_HANDLER | _PY_IR_LOC_TB)
                          : 0) |
                     ((_PyBc_IsValid(yield_pc) || _PyBc_IsValid(span_start))
                          ? _PY_IR_LOC_ANCHOR : 0),
        };
        _PyIRObserverSite context = {
            .frame = frame,
            .site = instr,
            .next = instr,
            .generation = before.generation,
            .event = PY_MONITORING_EVENT_PY_YIELD,
            .phase = _PY_IR_OBSERVER_YIELD_READY,
            .homes = _PY_IR_OBSERVER_HOMES_PRE,
            .edge = -1,
            .source_record = UINT32_MAX,
            .loc = loc,
        };
        err = call_instrumentation_vector_context(
            instr, tstate, event, frame, instr, 3, args, &context);
    }
    else {
        err = call_instrumentation_vector(instr, tstate, event, frame, instr, 3, args);
    }
    PyValue_XCLOSE(args[3]);
    if (err) {
        record_observer_redirect_error(tstate, frame, instr, before);
    }
    observer_redirect_end(frame, before);
    return err;
}

Py_NO_INLINE int
_Py_call_instrumentation_arg_site(
    PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *instr, PyValueBorrow arg,
    const _PyIRObserverSite *site)
{
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL,
                        PyValue_XDUP(arg) };
    int err = call_instrumentation_vector_context(
        instr, tstate, event, frame, instr, 3, args, site);
    PyValue_XCLOSE(args[3]);
    return err;
}

Py_NO_INLINE int
(_Py_call_instrumentation_2args)(
    PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *instr,
    PyValueBorrow arg0, PyValueBorrow arg1)
{
    PyValue args[5] = { PyValue_NULL, PyValue_NULL, PyValue_NULL,
                        PyValue_XDUP(arg0), PyValue_XDUP(arg1) };
    int err = call_instrumentation_vector(instr, tstate, event, frame, instr, 4, args);
    PyValue_XCLOSE(args[4]);
    PyValue_XCLOSE(args[3]);
    return err;
}

static _PyIRObservationMap
observation_map(PyCodeObject *code)
{
    return _PyIRObservation_Stored(code);
}

/* Whether the LINE events of the source edge from word `from` to word `to`
 * are observed: a source edge leaves the branch
 * (_PyIR_SOURCE_FORCE_BRANCH), or a tool listens to the LINE event of the
 * landing.  Otherwise a branch's observer computes no line. */
static bool
source_edge_observed(PyCodeObject *code, int from, int to)
{
    _PyCoMonitoringData *m = code->_co_monitoring;
    if (!m->active_monitors.tools[PY_MONITORING_EVENT_LINE] || m->lines == NULL) {
        return false;
    }
    return (m->source_forced && (m->source_forced[from] & _PyIR_SOURCE_FORCE_BRANCH)) ||
           (m->line_tools && to >= 0 && to < (int)_PyCode_IRSize(code) &&
            m->line_tools[to] && is_observed_as(code, to, _PyIR_OBSERVE_LINE));
}

static int
source_line_event(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  const _PyIRObservationMap *map, uint32_t index,
                  _PyInstr *physical_next, bool committed)
{
    _PyIRObservationEvent event;
    _PyIRObservation_Event(map, index, &event);
    if (event.line < 0) {
        return 0;
    }
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    uint8_t tools = monitoring->source_line_tools[index];
    if (!tools) {
        return 0;
    }
    ObserverRedirectState before = observer_redirect_begin(frame);
    _PyIRBcLoc loc = event.offset >= 0
        ? (_PyIRBcLoc){
              .event_bc = event.offset,
              .handler_bc = event.offset,
              .tb_bc = event.offset,
              .anchor_bc = event.offset,
              .flags = _PY_IR_LOC_EVENT | _PY_IR_LOC_HANDLER |
                       _PY_IR_LOC_TB | _PY_IR_LOC_ANCHOR,
          }
        : _PyIR_NO_BC_LOC;
    _PyIRObserverSite context = {
        .frame = frame,
        .site = _PyFrame_InstrAt(frame, event.from),
        .next = physical_next,
        .generation = before.generation,
        .event = PY_MONITORING_EVENT_LINE,
        .phase = committed ? _PY_IR_OBSERVER_SOURCE_POST : _PY_IR_OBSERVER_UNSUPPORTED,
        .homes = _PY_IR_OBSERVER_HOMES_POST,
        .edge = event.edge,
        .source_record = index,
        .loc = loc,
    };
    PyFrameObject *object = _PyFrame_GetFrameObject(frame);
    if (object == NULL) {
        goto error;
    }
    int old_cursor = object->f_source_event;
    int old_line = object->f_lineno;
    object->f_source_event = (int)index;
    object->f_lineno = event.line;
    if (tools & (1 << PY_MONITORING_SYS_TRACE_ID)) {
        tools &= ~(1 << PY_MONITORING_SYS_TRACE_ID);
        if (((_PyThreadStateImpl *)tstate)->value_tracefunc && object->f_trace_lines) {
            int old_what = tstate->what_event;
            tstate->what_event = PY_MONITORING_EVENT_LINE;
            tstate->tracing++;
            _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
            _PyInterpreterFrame *old_observed = impl->observed_frame;
            impl->observed_frame = frame;
            _PyIRObserverScope scope;
            _PyEval_EnterObserverContext(tstate, &context, &scope);
            int err = impl->value_tracefunc(
                tstate->c_traceobj, object, PyTrace_LINE, PyValue_Borrow(PyValue_None));
            _PyEval_LeaveObserverContext(tstate, &scope);
            impl->observed_frame = old_observed;
            tstate->tracing--;
            tstate->what_event = old_what;
            if (err) {
                goto error;
            }
        }
    }
    PyValue args[] = {PyValue_NULL, _borrowed_word(code), PyValue_FromInt64(event.line)};
    while (tools) {
        int tool = most_significant_bit(tools);
        tools &= ~(1 << tool);
        int res = call_one_instrument(tstate->interp, tstate, &args[1],
                                     2 | PY_VECTORCALL_ARGUMENTS_OFFSET,
                                     tool, PY_MONITORING_EVENT_LINE, &context);
        if (res < 0) {
            goto error;
        }
        if (res > 0) {
            PyInterpreterState *interp = tstate->interp;
            _PyEval_StopTheWorld(interp);
            _PyCoMonitoringData *m = code->_co_monitoring;
            if (m != NULL && m->source_line_tools != NULL) {
                for (uint32_t j = 0; j < map->nrecords; j++) {
                    if (j != index) {
                        _PyIRObservationEvent other;
                        _PyIRObservation_Event(map, j, &other);
                        if (other.line != event.line ||
                            event.offset < 0 || other.offset != event.offset)
                        {
                            continue;
                        }
                    }
                    bool had = m->source_line_tools[j] != 0;
                    m->source_line_tools[j] &= ~(1 << tool);
                    source_observation_disabled(code, j, had);
                }
            }
            _PyEval_StartTheWorld(interp);
        }
    }
    if (observer_redirected(frame, before)) {
        if (object->f_line_next < 0) {
            object->f_lineno = 0;
        }
        observer_redirect_end(frame, before);
        return 1;
    }
    object->f_source_event = old_cursor;
    object->f_lineno = old_line;
    observer_redirect_end(frame, before);
    return 0;
error:
    {
        _PyExceptionHandler preferred = {
            .exc_slot = event.exc_slot,
            .handler = event.handler,
            .recipe = event.recipe,
            .handled = event.handler >= 0,
            .lasti = event.lasti,
        };
        if (!observer_redirected(frame, before)) {
            _PyObserverErrorSite err_site = {
                .frame = frame,
                .loc = _PyIR_NO_BC_LOC,
                .exc_slot = preferred.exc_slot,
                .handler = preferred.handler,
                .recipe = preferred.recipe,
                .handled = preferred.handled,
                .lasti = preferred.lasti,
            };
            _PyEval_RecordObserverError(tstate, &err_site);
            if (frame->frame_obj) {
                frame->frame_obj->f_source_event_error = (int)index;
                frame->frame_obj->f_lineno = event.line;
            }
        }
        else {
            if (frame->frame_obj != NULL &&
                frame->frame_obj->f_lineno > 0 &&
                frame->frame_obj->f_line_next >= 0 &&
                frame->frame_obj->f_source_event_error < 0)
            {
                frame->frame_obj->f_source_event_error = 0;
            }
            _PyExceptionHandler found = resolve_redirect_error_handler(
                code, frame, before, preferred);
            _PyObserverErrorSite err_site = {
                .frame = frame,
                .loc = _PyIR_NO_BC_LOC,
                .exc_slot = found.exc_slot,
                .handler = found.handler,
                .recipe = found.recipe,
                .handled = found.handled,
                .lasti = found.lasti,
            };
            _PyEval_RecordObserverError(tstate, &err_site);
        }
    }
    observer_redirect_end(frame, before);
    return -1;
}

/* Ordinary dispatch neither loads the source map nor updates a source cursor.
 * Only a completed provider grants SOURCE_POST authority. */
static int
source_edge_events_range(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         int to, int edge, _PyInstr *physical_next,
                         bool committed, uint32_t start, uint32_t end,
                         int *last_line, bool *advanced, uint64_t *epoch)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    const _PyCoSourceEdge *edges = monitoring->source_edges;
    _PyIRObservationMap map;
    bool map_loaded = false;
    for (uint32_t k = start; k < end; k++) {
        const _PyCoSourceEdge *entry = &edges[k];
        if (entry->to != to || entry->edge != edge) {
            continue;
        }
        if (entry->line == *last_line) {
            continue;
        }
        if (!map_loaded) {
            map = observation_map(code);
            map_loaded = true;
        }
        *advanced = true;
        /* A callback can reconfigure monitoring. Associate this line with
         * the configuration whose callback snapshot is about to observe it. */
        *epoch = monitoring->line_epoch;
        int err = source_line_event(tstate, frame, &map, entry->record_index,
                                    physical_next, committed);
        if (err) {
            return err;
        }
        *last_line = entry->line;
    }
    return 0;
}

static int
source_edge_events(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   int from, int to, int edge, _PyInstr *physical_next,
                   bool committed, int *last_line, bool *advanced,
                   uint64_t *epoch)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    if (monitoring->source_line_tools == NULL ||
        monitoring->source_edge_offsets == NULL ||
        (uint32_t)from >= monitoring->source_edge_nwords)
    {
        return 0;
    }
    uint32_t start = monitoring->source_edge_offsets[from];
    uint32_t end = monitoring->source_edge_offsets[from + 1];
    if (start == end) {
        return 0;
    }
    return source_edge_events_range(tstate, frame, to, edge, physical_next,
                                    committed, start, end, last_line,
                                    advanced, epoch);
}

/* Kept on the frame object: public f_lineno remains a lazy/display cache. */
static int
record_line_landing(_PyInterpreterFrame *frame, _PyInstr *next, int previous_line,
                    uint64_t epoch)
{
    PyFrameObject *object = _PyFrame_GetFrameObject(frame);
    if (object == NULL) {
        return -1;
    }
    object->f_line_previous = previous_line;
    object->f_line_epoch = epoch;
    object->f_line_next = dest_offset(frame, next);
    return 0;
}

/* The STOP_ITERATION event of a loop or delegation word whose receiver is a
 * generator or coroutine, for the completion value.  Returns 0 (nothing
 * reported, or reported), 1 when a callback moved the frame, and -1 with an
 * exception set. */
int
_PyIR_ObserveStopIteration(PyThreadState *tstate, _PyInterpreterFrame *frame,
                           _PyInstr *site, _PyInstr *next,
                           PyValueBorrow receiver, PyValueBorrow value)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    if (code->_co_monitoring == NULL || tstate->tracing ||
        (code->co_flags & CO_NO_MONITORING_EVENTS))
    {
        return 0;
    }
    int from = instr_offset(frame, site);
    if (!get_tools_for_instruction(code, tstate->interp, from,
                                   PY_MONITORING_EVENT_STOP_ITERATION))
    {
        return 0;
    }
    if (!PyValue_GenCheck(receiver) &&
        !(PyValue_IsObject(receiver) &&
          PyCoro_CheckExact(PyValue_AsKnownObjectBorrow(receiver))))
    {
        return 0;
    }
    ObserverRedirectState before = observer_redirect_begin(frame);
    assert(before.instruction == site);
    PyObject *val;
    if (PyValue_IsNull(value) || PyValue_IsNone(value)) {
        val = Py_NewRef(Py_None);
    }
    else {
        val = _PyValue_AsObjectAt(value, BOX_SITE_CALL);
        if (val == NULL) {
            observer_redirect_end(frame, before);
            return -1;
        }
    }
    _PyErr_SetObject(tstate, PyExc_StopIteration, val);
    Py_DECREF(val);
    PyObject *exc = _PyErr_GetRaisedException(tstate);
    if (exc == NULL) {
        PyErr_SetString(PyExc_SystemError, "missing completion exception");
        observer_redirect_end(frame, before);
        return -1;
    }
    if (!PyErr_GivenExceptionMatches(exc, PyExc_StopIteration)) {
        _PyErr_SetRaisedException(tstate, exc);
        observer_redirect_end(frame, before);
        return -1;
    }
    _PyIRObserverSite context = {
        .frame = frame,
        .site = site,
        .next = next,
        .generation = before.generation,
        .event = PY_MONITORING_EVENT_STOP_ITERATION,
        .phase = _PY_IR_OBSERVER_STEP_READY,
        .homes = _PY_IR_OBSERVER_HOMES_DEFERRED,
        .edge = _PyIR_EDGE_TAKEN,
        .source_record = UINT32_MAX,
        .loc = _PyIR_NO_BC_LOC,
    };
    PyValue args[4] = {PyValue_NULL, PyValue_NULL, PyValue_NULL,
                      PyValue_DUP(PyValue_FromObjectBorrow(exc))};
    int err = call_instrumentation_vector_context(site, tstate,
        PY_MONITORING_EVENT_STOP_ITERATION, frame, site, 3, args, &context);
    PyValue_XCLOSE(args[3]);
    Py_DECREF(exc);
    if (err < 0) {
        record_observer_redirect_error(tstate, frame, site, before);
        observer_redirect_end(frame, before);
        return -1;
    }
    int redirected = observer_redirected(frame, before) ? 1 : 0;
    observer_redirect_end(frame, before);
    return redirected;
}

static _PyExceptionHandler
find_exception_handler_at(PyCodeObject *code, int index)
{
    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(code);
    const unsigned char *scan = semantic.exceptions;
    const unsigned char *end = scan + semantic.exceptions_size;
    while (scan < end) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&scan, end, &entry) < 0) {
            break;
        }
        if (entry.start > index) {
            break;
        }
        if (entry.end > index) {
            return (_PyExceptionHandler){
                .exc_slot = entry.slot,
                .handler = entry.target,
                .recipe = entry.recipe,
                .handled = 1,
                .lasti = entry.lasti,
            };
        }
    }
    return (_PyExceptionHandler){0};
}

/* Single canonical error-attribution helper for committed branch and jump
 * callbacks (BRANCH_LEFT, BRANCH_RIGHT, JUMP, END_ASYNC_FOR, and SEND exit).
 *
 * Matches upstream INSTRUMENTED_JUMP by storing one 4-coordinate
 * _PyObserverErrorSite on the activation:
 *   1. Exception-handler lookup: uses the branch/jump destination's handler
 *      (FOR_ITER BRANCH_LEFT targets STORE_FAST i fused into `site`; other
 *      branches match an elided source event at `dest_bc`, else `next`),
 *      even if the callback redirected `frame.f_lineno` before raising.
 *   2. RAISE / PY_UNWIND monitoring event offset: records `loc.event_bc` =
 *      destination unit so RAISE and PY_UNWIND report the destination line.
 *   3. Traceback / frame location: leaves `frame->instr_ptr` untouched at
 *      the branch/jump source (or at the callback's redirected PC) and does
 *      NOT overwrite `f_source_event_error` / `f_lineno`, so `tb_lineno` and
 *      `tb_frame.f_lineno` report the source (or redirected) line. */
static void
record_branch_dest_error_handler(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                 _PyInstr *site, _PyInstr *next, int edge,
                                 int event, int src_bc_off, int dest_bc_off,
                                 ObserverRedirectState before)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int from = instr_offset(frame, site);
    int to = dest_offset(frame, next);
    int base = base_handler(code, from);
    PyBcPC src_pc = _PyBc_FromBytes(src_bc_off);
    PyBcPC dest_pc = _PyBc_FromBytes(dest_bc_off);
    PyBcPC tb_pc = src_pc;
    if (frame->instr_ptr != site) {
        tb_pc = _PyBc_FromBytes(_PyCode_WordOffset(code, instr_offset(frame, frame->instr_ptr)));
    }
    if (frame->frame_obj != NULL &&
        frame->frame_obj->f_lineno > 0 &&
        frame->frame_obj->f_line_next >= 0 &&
        frame->frame_obj->f_source_event_error < 0)
    {
        /* A callback redirected frame.f_lineno onto an elided source line
         * before raising; keep the redirected line authoritative for
         * PyTraceBack_Here and PY_UNWIND instead of the physical landing PC. */
        frame->frame_obj->f_source_event_error = 0;
    }
    _PyIRBcLoc loc = {
        .event_bc = dest_pc.unit,
        .handler_bc = dest_pc.unit,
        .tb_bc = tb_pc.unit,
        .anchor_bc = -1,
        .flags = (_PyBc_IsValid(dest_pc) ? (_PY_IR_LOC_EVENT | _PY_IR_LOC_HANDLER) : 0) |
                 (_PyBc_IsValid(tb_pc) ? _PY_IR_LOC_TB : 0),
    };
    _PyExceptionHandler found = {0};
    if (event == PY_MONITORING_EVENT_BRANCH_LEFT &&
        _PyIR_HandlerFamily[base] == IR_FAMILY_ForIter)
    {
        /* FOR_ITER's fallthrough targets the loop variable store fused into
         * the ForIter word itself; elided source events (e.g. a body-opening
         * `try:` NOP) and `to` lie past that store in the loop body. */
        found = find_exception_handler_at(code, from);
    }
    else {
        bool matched_source = false;
        _PyIRObservationMap map = observation_map(code);
        for (uint32_t j = 0; j < map.nrecords; j++) {
            _PyIRObservationEvent ev;
            _PyIRObservation_Event(&map, j, &ev);
            if (ev.from == from && ev.to == to && ev.edge == edge &&
                (!_PyBc_IsValid(dest_pc) || ev.offset < 0 || ev.offset == dest_pc.unit))
            {
                found = (_PyExceptionHandler){
                    .exc_slot = ev.exc_slot,
                    .handler = ev.handler,
                    .recipe = ev.recipe,
                    .handled = ev.handler >= 0,
                    .lasti = ev.lasti,
                };
                matched_source = true;
                break;
            }
        }
        if (!matched_source) {
            found = find_exception_handler_at(code, to);
        }
    }
    found = resolve_redirect_error_handler(code, frame, before, found);
    _PyObserverErrorSite err_site = {
        .frame = frame,
        .loc = loc,
        .exc_slot = found.exc_slot,
        .handler = found.handler,
        .recipe = found.recipe,
        .handled = found.handled,
        .lasti = found.lasti,
    };
    _PyEval_RecordObserverError(tstate, &err_site);
}

/* Resolve the Send word that owns BRANCH_LEFT for a CleanupThrow recovering
 * an `async for` iteration onto `dest_word`.  Returns -1 for non-`async for`
 * delegations and for async comprehensions without a NOT_TAKEN branch. */
static int
cleanup_throw_async_for_send_word(PyCodeObject *code, int dest_word)
{
    int code_len = (int)_PyCode_IRSize(code);
    for (int i = 0; i < code_len; i += instr_length(code, i)) {
        int h = base_handler(code, i);
        if (_PyIR_HandlerFamily[h] != IR_FAMILY_EndAsyncFor) {
            continue;
        }
        int send_word = left_site(code, i, h);
        if (send_word >= 0 && jump_dest(code, send_word) == dest_word) {
            return send_word;
        }
    }
    return -1;
}

_PyIRStepResult
_PyIR_ObserveStep(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  _PyInstr *site, _PyInstr *next, PyValueBorrow value,
                  enum _PyIRStepKind kind, int phase)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyIRStepResult result = {next, _PY_IR_STEP_EXIT};
    if (code->_co_monitoring == NULL || tstate->tracing ||
        (code->co_flags & CO_NO_MONITORING_EVENTS))
    {
        return result;
    }
    int from = instr_offset(frame, site);
    ObserverRedirectState before = observer_redirect_begin(frame);
    assert(before.instruction == site);
    if (phase == 0) {
        PyValueBorrow receiver = PyValue_Borrow(frame->slots[IR_B(*site)]);
        if (_PyIR_ObserveStopIteration(tstate, frame, site, next, receiver,
                                       value) < 0) {
            goto error;
        }
    }
    else {
        int event = kind == _PY_IR_FOR_ITER
            ? PY_MONITORING_EVENT_BRANCH_RIGHT : PY_MONITORING_EVENT_BRANCH_LEFT;
        int dest_word = dest_offset(frame, next);
        int report_word = from;
        _PyInstr *report_site = site;
        if (kind == _PY_IR_SEND &&
            _PyIR_HandlerFamily[base_handler(code, from)] == IR_FAMILY_CleanupThrow)
        {
            report_word = cleanup_throw_async_for_send_word(code, dest_word);
            report_site = report_word >= 0 ? frame->ir_words + report_word : NULL;
        }
        if (report_site != NULL &&
            get_tools_for_instruction(code, tstate->interp, report_word, event))
        {
            int src_bc = event_offset(code, report_word, event);
            int dest_bc = event_dest_offset(code, report_word, dest_word, event);
            PyValue args[4] = {PyValue_NULL, PyValue_NULL, PyValue_NULL,
                              PyValue_FromInt64(dest_bc)};
            PyBcPC src_pc = _PyBc_FromBytes(src_bc);
            PyBcPC dest_pc = _PyBc_FromBytes(dest_bc);
            _PyIRObserverSite context = {
                .frame = frame,
                .site = site,
                .next = next,
                .generation = before.generation,
                .event = event,
                .phase = _PY_IR_OBSERVER_POST_COMMITTED,
                .homes = _PY_IR_OBSERVER_HOMES_POST,
                .edge = _PyIR_EDGE_TAKEN,
                .source_record = UINT32_MAX,
                .loc = {
                    .event_bc = src_pc.unit,
                    .handler_bc = dest_pc.unit,
                    .tb_bc = src_pc.unit,
                    .anchor_bc = -1,
                    .flags = (_PyBc_IsValid(src_pc) ? (_PY_IR_LOC_EVENT | _PY_IR_LOC_TB) : 0) |
                             (_PyBc_IsValid(dest_pc) ? _PY_IR_LOC_HANDLER : 0),
                },
            };
            if (call_instrumentation_vector_context(
                    report_site, tstate, event, frame, report_site, 3, args, &context)) {
                record_branch_dest_error_handler(tstate, frame, site, next,
                                                 _PyIR_EDGE_TAKEN, event,
                                                 src_bc, dest_bc, before);
                goto error;
            }
        }
        if (observer_redirected(frame, before)) {
            goto redirected;
        }
        if (!source_edge_observed(code, from, dest_offset(frame, next))) {
            observer_redirect_end(frame, before);
            return result;
        }
        int line = get_line_inline(code, code->_co_monitoring->lines, from);
        bool advanced = false;
        uint64_t epoch = code->_co_monitoring->line_epoch;
        int edge = _PyIR_EDGE_TAKEN;
        int err = source_edge_events(tstate, frame, from, dest_offset(frame, next),
                                    edge, next, true, &line, &advanced, &epoch);
        if (err < 0) {
            goto error;
        }
        if (err > 0) {
            goto redirected;
        }
        if (code->_co_monitoring->active_monitors.tools[PY_MONITORING_EVENT_LINE] &&
            record_line_landing(frame, next, line, epoch) < 0)
        {
            goto error;
        }
    }
    if (!observer_redirected(frame, before)) {
        observer_redirect_end(frame, before);
        return result;
    }
redirected:
    observer_redirect_end(frame, before);
    return (_PyIRStepResult){frame->instr_ptr, _PY_IR_STEP_REDIRECT};
error:
    observer_redirect_end(frame, before);
    /* Generated JUMP(error) uses next_instr - 1 for attribution. Preserve
     * the published semantic PC, or a callback's committed redirect. The
     * activation's _PyObserverErrorSite retains the destination handler recipe. */
    return (_PyIRStepResult){frame->instr_ptr + 1,
        phase == 0 ? _PY_IR_STEP_ERROR_PRE : _PY_IR_STEP_ERROR_POST};
}

_PyIRObserverResult
_PyIR_ObserveCommittedBranch(PyThreadState *tstate, _PyInterpreterFrame *frame,
    _PyInstr *site, _PyInstr *reported_source, _PyInstr *next, int event, int edge)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyIRObserverHomes homes =
        ((event == PY_MONITORING_EVENT_BRANCH_LEFT ||
          event == PY_MONITORING_EVENT_BRANCH_RIGHT) &&
         has_stop_slot(base_handler(code, instr_offset(frame, site))))
        ? _PY_IR_OBSERVER_HOMES_DEFERRED
        : _PY_IR_OBSERVER_HOMES_POST;
    if (tstate->tracing || code->_co_monitoring == NULL ||
        (code->co_flags & CO_NO_MONITORING_EVENTS)) {
        return (_PyIRObserverResult){
            0, homes == _PY_IR_OBSERVER_HOMES_DEFERRED ? site : next};
    }
    ObserverRedirectState before = observer_redirect_begin(frame);
    int src_word = instr_offset(frame, reported_source);
    int src_bc = event_offset(code, src_word, event);
    int dest_bc = event_dest_offset(code, src_word, dest_offset(frame, next), event);
    PyBcPC src_pc = _PyBc_FromBytes(src_bc);
    PyBcPC dest_pc = _PyBc_FromBytes(dest_bc);
    _PyIRObserverSite context = {
        .frame = frame,
        .site = site,
        .next = next,
        .generation = before.generation,
        .event = event,
        .phase = _PY_IR_OBSERVER_POST_COMMITTED,
        .homes = homes,
        .edge = edge,
        .source_record = UINT32_MAX,
        .loc = {
            .event_bc = src_pc.unit,
            .handler_bc = dest_pc.unit,
            .tb_bc = src_pc.unit,
            .anchor_bc = -1,
            .flags = (_PyBc_IsValid(src_pc) ? (_PY_IR_LOC_EVENT | _PY_IR_LOC_TB) : 0) |
                     (_PyBc_IsValid(dest_pc) ? _PY_IR_LOC_HANDLER : 0),
        },
    };
    PyValue args[4] = {PyValue_NULL, PyValue_NULL, PyValue_NULL,
                      PyValue_FromInt64(dest_bc)};
    if (call_instrumentation_vector_context(site, tstate, event, frame,
                                            reported_source, 3, args, &context)) {
        record_branch_dest_error_handler(tstate, frame, site, next, edge,
                                         event, src_bc, dest_bc, before);
        observer_redirect_end(frame, before);
        return (_PyIRObserverResult){-1, frame->instr_ptr};
    }
    if (observer_redirected(frame, before)) {
        observer_redirect_end(frame, before);
        return (_PyIRObserverResult){1, frame->instr_ptr};
    }
    observer_redirect_end(frame, before);
    if (context.homes == _PY_IR_OBSERVER_HOMES_DEFERRED) {
        /* ForIter.Observed publishes the loop item (BRANCH_LEFT) or retires
         * the exhausted iterator pair (BRANCH_RIGHT) after its branch event;
         * defer edge source LINE events until the landing word so they run
         * after those finalizers and observe the updated frame state. */
        return (_PyIRObserverResult){0, site};
    }
    if (source_edge_observed(code, instr_offset(frame, site), dest_offset(frame, next))) {
        int line = get_line_inline(code, code->_co_monitoring->lines,
                                   instr_offset(frame, site));
        bool advanced = false;
        uint64_t epoch = code->_co_monitoring->line_epoch;
        int status = source_edge_events(tstate, frame, instr_offset(frame, site),
            dest_offset(frame, next), edge, next, true, &line, &advanced, &epoch);
        if (status < 0) {
            return (_PyIRObserverResult){-1, frame->instr_ptr};
        }
        if (status > 0) {
            return (_PyIRObserverResult){1, frame->instr_ptr};
        }
        if (record_line_landing(frame, next, line, epoch) < 0) {
            return (_PyIRObserverResult){-1, frame->instr_ptr};
        }
    }
    return (_PyIRObserverResult){0, next};
}

_PyIRObserverResult
_PyIR_ObserveSwitchBranch(PyThreadState *tstate, _PyInterpreterFrame *frame,
                          _PyInstr *site, _PyInstr *next, int taken)
{
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    if (site < frame->ir_words || site >= frame->ir_words + exec->nwords) {
        return (_PyIRObserverResult){0, next};
    }
    PyCodeObject *code = exec->code;
    int offset = (int)(site - frame->ir_words);
    int base = base_handler(code, offset);
    if (!is_observed_as(code, offset, _PyIR_OBSERVE_EVENTS)) {
        return (_PyIRObserverResult){0, next};
    }
    if (_PyIR_HandlerFamily[base] == IR_FAMILY_Send) {
        /* An initially unobserved Send whose Python step (e.g. a custom
         * awaitable's __next__) dynamically armed BRANCH_LEFT completes with
         * frame->instr_ptr still at `site` and `taken != 0`.  Send.Observed
         * already ran SendExitEvent and advanced frame->instr_ptr to `next`. */
        if (!taken || frame->instr_ptr != site) {
            return (_PyIRObserverResult){0, next};
        }
        const _PyIRFormat *fmt = _PyIR_FormatOf(base);
        _PyInstr *expected = site + 1 + _PyIR_FormatDistance(fmt, *site);
        if (next != expected) {
            return (_PyIRObserverResult){0, next};
        }
        frame->instr_ptr = site;
        frame->return_pc = next;
        _PyIRStepResult observed = _PyIR_ObserveStep(
            tstate, frame, site, next, PyValue_Borrow(PyValue_None), _PY_IR_SEND, 1);
        if (observed.status < 0) {
            return (_PyIRObserverResult){-1, frame->instr_ptr};
        }
        if (observed.status == _PY_IR_STEP_REDIRECT) {
            return (_PyIRObserverResult){1, observed.next};
        }
        frame->instr_ptr = next;
        return (_PyIRObserverResult){0, next};
    }
    /* Fused two-opcode branches (compare/contains/truth + conditional jump)
     * have a pending jump event after their Python-reentrant first half
     * enables monitoring.  For FOR_ITER, fallthrough is a single opcode and
     * all Python-reentrant exhaustion paths (ROP arms and Method-JIT
     * ForIter.Generic) already fire STOP_ITERATION and BRANCH_RIGHT before
     * retiring the iterator pair via _PyRop_ForIterLateExit. */
    if (!is_branch(base) ||
        _PyIR_HandlerFamily[base] == IR_FAMILY_ForIter)
    {
        return (_PyIRObserverResult){0, next};
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(base);
    _PyInstr *expected = taken
        ? site + 1 + _PyIR_FormatDistance(fmt, *site)
        : site + _PyIR_WordLength(*site);
    if (next != expected) {
        return (_PyIRObserverResult){0, next};
    }
    int event = taken ? PY_MONITORING_EVENT_BRANCH_RIGHT
                      : PY_MONITORING_EVENT_BRANCH_LEFT;
    int edge = taken ? _PyIR_EDGE_TAKEN : _PyIR_EDGE_FALLTHROUGH;
    frame->instr_ptr = site;
    frame->return_pc = next;
    _PyIRObserverResult result = _PyIR_ObserveCommittedBranch(
        tstate, frame, site, site, next, event, edge);
    PyObject *exception = result.status < 0 ? PyErr_GetRaisedException() : NULL;
    if (result.status != 0) {
        frame->instr_ptr = result.next;
    }
    if (result.status < 0) {
        PyErr_SetRaisedException(exception);
    }
    if (result.status == 0) {
        result.next = next;
    }
    return result;
}

Py_NO_INLINE _PyIRObserverResult
_Py_call_instrumentation_jump(
    _PyInstr *instr, PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *src, _PyInstr *dest)
{
    assert(event == PY_MONITORING_EVENT_JUMP ||
           event == PY_MONITORING_EVENT_BRANCH_RIGHT ||
           event == PY_MONITORING_EVENT_BRANCH_LEFT);
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int site_word = instr_offset(frame, instr);
    bool is_end_async_for =
        _PyIR_HandlerFamily[base_handler(code, site_word)] == IR_FAMILY_EndAsyncFor;
    int edge = (is_end_async_for || event == PY_MONITORING_EVENT_BRANCH_LEFT)
        ? _PyIR_EDGE_FALLTHROUGH : _PyIR_EDGE_TAKEN;
    if (get_tools_for_instruction(code, tstate->interp, site_word, event))
    {
        int src_bc;
        int to;
        _PyBcBranch eaf_br;
        if (is_end_async_for && event == PY_MONITORING_EVENT_BRANCH_RIGHT &&
            word_branch(code, site_word, &eaf_br) &&
            _PyBc_IsValid(eaf_br.src) && _PyBc_IsValid(eaf_br.right))
        {
            src_bc = _PyBc_ToBytes(eaf_br.src);
            to = _PyBc_ToBytes(eaf_br.right);
        }
        else {
            int src_word = instr_offset(frame, src);
            src_bc = event_offset(code, src_word, event);
            to = event_dest_offset(code, src_word, dest_offset(frame, dest), event);
        }
        PyBcPC src_pc = _PyBc_FromBytes(src_bc);
        PyBcPC dest_pc = _PyBc_FromBytes(to);
        _PyIRObserverSite site_ctx = {
            .frame = frame,
            .site = instr,
            .next = dest,
            .event = event,
            .phase = _PY_IR_OBSERVER_UNSUPPORTED,
            .homes = _PY_IR_OBSERVER_HOMES_POST,
            .edge = edge,
            .source_record = UINT32_MAX,
            .loc = {
                .event_bc = src_pc.unit,
                .handler_bc = dest_pc.unit,
                .tb_bc = src_pc.unit,
                .anchor_bc = -1,
                .flags = (_PyBc_IsValid(src_pc) ? (_PY_IR_LOC_EVENT | _PY_IR_LOC_TB) : 0) |
                         (_PyBc_IsValid(dest_pc) ? _PY_IR_LOC_HANDLER : 0),
            },
        };
        PyValue args[4] = {
            PyValue_NULL,
            PyValue_NULL,
            PyValue_NULL,
            PyValue_FromInt64(to),
        };
        ObserverRedirectState before = observer_redirect_begin(frame);
        int err = call_instrumentation_vector_context(
            instr, tstate, event, frame, src, 3, args, &site_ctx);
        if (err) {
            record_branch_dest_error_handler(tstate, frame, instr, dest, edge,
                                             event, src_bc, to, before);
            observer_redirect_end(frame, before);
            return (_PyIRObserverResult){-1, frame->instr_ptr};
        }
        if (observer_redirected(frame, before)) {
            observer_redirect_end(frame, before);
            return (_PyIRObserverResult){1, frame->instr_ptr};
        }
        observer_redirect_end(frame, before);
    }
    if (!code->_co_monitoring->source_line_tools ||
        !source_edge_observed(code, site_word, dest_offset(frame, dest)))
    {
        return (_PyIRObserverResult){0, dest};
    }
    int source_line = get_line_inline(code, code->_co_monitoring->lines, site_word);
    bool source_advanced = false;
    uint64_t source_epoch = code->_co_monitoring->line_epoch;
    int source_result = source_edge_events(tstate, frame,
        site_word, dest_offset(frame, dest), edge,
        dest, false, &source_line, &source_advanced, &source_epoch);
    if (source_result < 0) {
        return (_PyIRObserverResult){-1, frame->instr_ptr};
    }
    if (source_result > 0) {
        return (_PyIRObserverResult){1, frame->instr_ptr};
    }
    if (source_advanced &&
        code->_co_monitoring->active_monitors.tools[PY_MONITORING_EVENT_LINE] &&
        record_line_landing(frame, dest, source_line, source_epoch) < 0)
    {
        return (_PyIRObserverResult){-1, frame->instr_ptr};
    }
    return (_PyIRObserverResult){0, dest};
}

static void
call_instrumentation_vector_protected(
    PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *instr, Py_ssize_t nargs, PyValue args[])
{
    assert(_PyErr_Occurred(tstate));
    PyObject *exc = _PyErr_GetRaisedException(tstate);
    int err = call_instrumentation_vector(instr, tstate, event, frame, instr, nargs, args);
    if (err) {
        Py_XDECREF(exc);
    }
    else {
        _PyErr_SetRaisedException(tstate, exc);
    }
    assert(_PyErr_Occurred(tstate));
}

Py_NO_INLINE void
(_Py_call_instrumentation_exc2)(
    PyThreadState *tstate, int event,
    _PyInterpreterFrame *frame, _PyInstr *instr,
    PyValueBorrow arg0, PyValueBorrow arg1)
{
    assert(_PyErr_Occurred(tstate));
    PyValue args[5] = { PyValue_NULL, PyValue_NULL, PyValue_NULL,
                        PyValue_XDUP(arg0), PyValue_XDUP(arg1) };
    call_instrumentation_vector_protected(tstate, event, frame, instr, 4, args);
    PyValue_XCLOSE(args[4]);
    PyValue_XCLOSE(args[3]);
}

int
_Py_Instrumentation_GetLine(PyCodeObject *code, _PyCoLineInstrumentationData *line_data, int index)
{
    return get_line_inline(code, line_data, index);
}

Py_NO_INLINE int
_Py_call_instrumentation_line(PyThreadState *tstate, _PyInterpreterFrame* frame, _PyInstr *instr, _PyInstr *prev)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    assert(tstate->tracing == 0);
    assert(debug_check_sanity(tstate->interp, code));
    int i = instr_offset(frame, instr);

    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    _PyCoLineInstrumentationData *line_data = monitoring->lines;
    PyInterpreterState *interp = tstate->interp;
    int line = get_line_inline(code, line_data, i);
    assert(prev != NULL);
    int prev_index = instr_offset(frame, prev);
    int prev_line = get_line_inline(code, line_data, prev_index);
    bool source_advanced = false;
    if (frame->frame_obj && frame->frame_obj->f_line_next >= 0) {
        PyFrameObject *object = frame->frame_obj;
        int expected = object->f_line_next;
        object->f_line_next = -1;
        object->f_lineno_redirect_bc = -1;
        object->f_lineno = 0;
        if (expected == i) {
            if (object->f_line_previous <= -2) {
                /* A debugger jump past elided END_FOR/POP_ITER landed on a
                 * source-only line (e.g. bare `try:`) preceding word `i`.
                 * Fire source events on that edge starting from that record,
                 * then fall through to word `i`'s own LINE event. */
                uint32_t start_idx = (uint32_t)(-(object->f_line_previous + 2));
                object->f_line_previous = -1;
                prev_line = -1;
                source_advanced = true;
                if (monitoring->source_line_tools != NULL) {
                    _PyIRObservationMap map = observation_map(code);
                    if (start_idx < map.nrecords) {
                        _PyIRObservationEvent first;
                        _PyIRObservation_Event(&map, start_idx, &first);
                        frame->instr_ptr = _PyFrame_InstrAt(frame, first.from);
                        uint64_t source_epoch = monitoring->line_epoch;
                        if (monitoring->source_edge_offsets != NULL &&
                            (uint32_t)first.from < monitoring->source_edge_nwords)
                        {
                            uint32_t estart = monitoring->source_edge_offsets[first.from];
                            uint32_t eend = monitoring->source_edge_offsets[first.from + 1];
                            const _PyCoSourceEdge *edges = monitoring->source_edges;
                            for (uint32_t k = estart; k < eend; k++) {
                                const _PyCoSourceEdge *entry = &edges[k];
                                if (entry->record_index < start_idx ||
                                    entry->to != i || entry->edge != first.edge)
                                {
                                    continue;
                                }
                                if (entry->line == prev_line) {
                                    continue;
                                }
                                source_epoch = monitoring->line_epoch;
                                int err = source_line_event(tstate, frame, &map,
                                                            entry->record_index,
                                                            instr, true);
                                if (err < 0) {
                                    return -1;
                                }
                                if (err > 0) {
                                    return 0;
                                }
                                prev_line = entry->line;
                            }
                        }
                        else {
                            for (uint32_t r = start_idx; r < map.nrecords; r++) {
                                _PyIRObservationEvent ev;
                                _PyIRObservation_Event(&map, r, &ev);
                                if (ev.line < 0 || ev.from != first.from ||
                                    ev.to != i || ev.edge != first.edge)
                                {
                                    continue;
                                }
                                if (ev.line == prev_line) {
                                    continue;
                                }
                                source_epoch = monitoring->line_epoch;
                                int err = source_line_event(tstate, frame, &map, r,
                                                            instr, true);
                                if (err < 0) {
                                    return -1;
                                }
                                if (err > 0) {
                                    return 0;
                                }
                                prev_line = ev.line;
                            }
                        }
                        if (source_epoch != monitoring->line_epoch) {
                            prev_line = -1;
                        }
                        frame->instr_ptr = instr;
                    }
                }
            }
            else {
                /* A new epoch gets a fresh landing LINE, without replaying the
                 * source edge that preceded reconfiguration. */
                prev_line = object->f_line_epoch == monitoring->line_epoch
                    ? object->f_line_previous : -1;
                source_advanced = true;
            }
        }
    }
    if (!source_advanced &&
        monitoring->source_line_tools != NULL &&
        monitoring->source_edge_offsets != NULL &&
        (uint32_t)prev_index < monitoring->source_edge_nwords)
    {
        uint32_t edge_start = monitoring->source_edge_offsets[prev_index];
        uint32_t edge_end = monitoring->source_edge_offsets[prev_index + 1];
        if (edge_start < edge_end) {
            const _PyIRFormat *prev_format = _PyIR_FormatOf(_PyCode_InstrHandler(code, prev_index));
            bool branch = (prev_format->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) &&
                          !(prev_format->flags & _PyIR_NAMES_TARGET);
            int edge = branch &&
                       ((prev_format->flags & _PyIR_JUMP_ALWAYS) ||
                        i == jump_dest(code, prev_index))
                ? _PyIR_EDGE_TAKEN : _PyIR_EDGE_FALLTHROUGH;
            bool is_foriter = branch && has_stop_slot(base_handler(code, prev_index));
            bool source_branch_wrapper = branch && !is_foriter &&
                                         monitoring->source_forced &&
                                         (monitoring->source_forced[prev_index] & _PyIR_SOURCE_FORCE_BRANCH);
            if (!source_branch_wrapper) {
                /* Handlers with no events, and noninterrupting jumps, have no
                 * observer: their actual landing identifies the observed outcome. */
                frame->instr_ptr = prev;
                uint64_t source_epoch = monitoring->line_epoch;
                int source_result = source_edge_events_range(
                    tstate, frame, i, edge, instr, true, edge_start, edge_end,
                    &prev_line, &source_advanced, &source_epoch);
                if (source_result < 0) {
                    return -1;
                }
                if (source_result > 0) {
                    return 0;
                }
                if (source_advanced && source_epoch != monitoring->line_epoch) {
                    prev_line = -1;
                }
                frame->instr_ptr = instr;
            }
        }
    }
    if (line < 0 || (source_advanced && prev_line == line)) {
        /* The source edge already accounts for this landing line. RESUME
         * and backward-edge repeat rules apply only to an unhandled line. */
        goto done;
    }
    /* Record that an unobserved post-yield RESUME has executed (matching
     * upstream _Py_Specialize_Resume quickening RESUME -> RESUME_CHECK):
     * either directly (sequential fallthrough `i == prev_index + 1` or line
     * change from RESUME) or via the immediate `JUMP_BACKWARD_NO_INTERRUPT`
     * back to `SEND` in `yield from` / `await` / `async for`. */
    if (prev_index > 0 &&
        _PyIR_HandlerFamily[base_handler(code, prev_index)] == IR_FAMILY_Jump &&
        get_line_delta(line_data, prev_index - 1) != NO_LINE &&
        _PyIR_HandlerFamily[base_handler(code, prev_index - 1)] == IR_FAMILY_Resume &&
        instr_length(code, prev_index - 1) == 1 &&
        !is_observed_as(code, prev_index - 1, _PyIR_OBSERVE_EVENTS))
    {
        mark_resume_quickened(code, prev_index - 1);
    }
    if (_PyIR_HandlerFamily[base_handler(code, prev_index)] == IR_FAMILY_Resume &&
        !is_observed_as(code, prev_index, _PyIR_OBSERVE_EVENTS) &&
        (i == prev_index + instr_length(code, prev_index) || prev_line != line))
    {
        mark_resume_quickened(code, prev_index);
    }
    if (prev_line == line) {
        /* Upstream quickens every uninstrumented RESUME (entry and post-yield)
         * to RESUME_CHECK on its first execution, suppressing redundant
         * same-line LINE events unless RESUME is observed (PY_START /
         * PY_RESUME / sys.settrace) or is a cold post-yield RESUME that has
         * never executed yet (e.g. closing or throwing into a suspended
         * delegation before its first resumption). */
        if (_PyIR_HandlerFamily[base_handler(code, prev_index)] != IR_FAMILY_Resume ||
            (!is_observed_as(code, prev_index, _PyIR_OBSERVE_EVENTS) &&
             (_PyCode_InstrOparg(code, prev_index) == 0 ||
              resume_was_quickened(code, prev_index))))
        {
            goto done;
        }
    }

    ObserverRedirectState line_before = observer_redirect_begin(frame);
    PyBcPC line_pc = _PyBc_FromBytes(_PyCode_WordOffset(code, i));
    _PyIRObserverSite context = {
        .frame = frame,
        .site = instr,
        .next = instr,
        .generation = line_before.generation,
        .event = PY_MONITORING_EVENT_LINE,
        .phase = _PY_IR_OBSERVER_PRE_WORD,
        .homes = _PY_IR_OBSERVER_HOMES_PRE,
        .edge = -1,
        .source_record = UINT32_MAX,
        .loc = {
            .event_bc = line_pc.unit,
            .handler_bc = line_pc.unit,
            .tb_bc = line_pc.unit,
            .anchor_bc = -1,
            .flags = _PyBc_IsValid(line_pc)
                ? (_PY_IR_LOC_EVENT | _PY_IR_LOC_HANDLER | _PY_IR_LOC_TB) : 0,
        },
    };
    uint8_t tools = code->_co_monitoring->line_tools[i];
    /* Special case sys.settrace to avoid boxing the line number,
     * only to immediately unbox it. */
    if (tools & (1 << PY_MONITORING_SYS_TRACE_ID)) {
        if (((_PyThreadStateImpl *)tstate)->value_tracefunc != NULL) {
            PyFrameObject *frame_obj = _PyFrame_GetFrameObject(frame);
            if (frame_obj == NULL) {
                observer_redirect_end(frame, line_before);
                return -1;
            }
            if (frame_obj->f_trace_lines) {
                /* Need to set tracing and what_event as if using
                 * the instrumentation call. */
                int old_what = tstate->what_event;
                tstate->what_event = PY_MONITORING_EVENT_LINE;
                tstate->tracing++;
                /* Call value_tracefunc directly, having set the line number. */
                Py_INCREF(frame_obj);
                ObserverRedirectState before = observer_redirect_state(frame);
                frame_obj->f_lineno = line;
                _PyThreadStateImpl *impl = (_PyThreadStateImpl *)tstate;
                _PyInterpreterFrame *old_observed = impl->observed_frame;
                impl->observed_frame = frame;
                _PyIRObserverScope scope;
                _PyEval_EnterObserverContext(tstate, &context, &scope);
                int err = impl->value_tracefunc(
                    tstate->c_traceobj, frame_obj, PyTrace_LINE,
                    PyValue_Borrow(PyValue_None));
                _PyEval_LeaveObserverContext(tstate, &scope);
                impl->observed_frame = old_observed;
                if (!observer_redirected(frame, before)) {
                    frame_obj->f_lineno = 0;
                }
                tstate->tracing--;
                tstate->what_event = old_what;
                Py_DECREF(frame_obj);
                if (err) {
                    record_observer_redirect_error(tstate, frame, instr, line_before);
                    observer_redirect_end(frame, line_before);
                    return -1;
                }
            }
        }
        tools &= (255 - (1 << PY_MONITORING_SYS_TRACE_ID));
    }
    if (tools == 0) {
        observer_redirect_end(frame, line_before);
        goto done;
    }
    PyValue args[3] = { PyValue_NULL, _borrowed_word(code),
                        PyValue_FromInt64(line) };
    do {
        int tool = most_significant_bit(tools);
        assert(tool >= 0 && tool < PY_MONITORING_SYS_PROFILE_ID);
        assert(tools & (1 << tool));
        tools &= ~(1 << tool);
        int res = call_one_instrument(interp, tstate, &args[1],
                                      2 | PY_VECTORCALL_ARGUMENTS_OFFSET,
                                      tool, PY_MONITORING_EVENT_LINE, &context);
        if (res == 0) {
            /* Nothing to do */
        }
        else if (res < 0) {
            /* error */
            record_observer_redirect_error(tstate, frame, instr, line_before);
            observer_redirect_end(frame, line_before);
            return -1;
        }
        else {
            /* DISABLE  */
            PyInterpreterState *interp = tstate->interp;
            _PyEval_StopTheWorld(interp);
            int off = _PyCode_WordOffset(code, i);
            int code_len = (int)_PyCode_IRSize(code);
            _PyCoLineInstrumentationData *ld = code->_co_monitoring->lines;
            for (int j = _PyCode_FirstTraceable(code); j < code_len; ) {
                int length = instr_length(code, j);
                if (j == i || (off >= 0 && ld != NULL && line_starts(ld, j) &&
                               _PyCode_WordOffset(code, j) == off))
                {
                    bool had = location_has_tools(code, j);
                    remove_line_tools(code, j, 1 << tool);
                    observation_disabled(code, j, had);
                }
                j += length;
            }
            _PyEval_StartTheWorld(interp);
        }
    } while (tools);
    observer_redirect_end(frame, line_before);
done:
    return 0;
}

Py_NO_INLINE int
_Py_call_instrumentation_instruction(PyThreadState *tstate, _PyInterpreterFrame* frame, _PyInstr *instr)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int offset = instr_offset(frame, instr);
    _PyCoMonitoringData *instrumentation_data = code->_co_monitoring;
    assert(instrumentation_data->per_instruction_tools);
    if (tstate->tracing) {
        return 0;
    }
    assert(debug_check_sanity(tstate->interp, code));
    const _PyCodeExec *exec = _PyFrame_Exec(frame);
    const uint8_t *opt_mask = (const uint8_t *)FT_ATOMIC_LOAD_PTR_ACQUIRE(exec->opt_instr_mask);
    uint8_t reps = (opt_mask != NULL && (uint32_t)offset < exec->nwords)
        ? opt_mask[offset]
        : 1;
    if (reps == 0) {
        return 0;
    }
    PyInterpreterState *interp = tstate->interp;
    ObserverRedirectState before = observer_redirect_begin(frame);
    int bc_off = _PyCode_WordOffset(code, offset);
    PyValue args[3] = { PyValue_NULL, _borrowed_word(code),
                        PyValue_FromInt64(bc_off) };
    for (uint8_t rep = 0; rep < reps; rep++) {
        uint8_t tools = instrumentation_data->per_instruction_tools[offset];
        if (tools == 0) {
            break;
        }
        while (tools) {
            int tool = most_significant_bit(tools);
            assert(tool >= 0 && tool < 8);
            assert(tools & (1 << tool));
            tools &= ~(1 << tool);
            int res = call_one_instrument(interp, tstate, &args[1],
                                          2 | PY_VECTORCALL_ARGUMENTS_OFFSET,
                                          tool, PY_MONITORING_EVENT_INSTRUCTION, NULL);
            if (res == 0) {
                /* Nothing to do */
            }
            else if (res < 0) {
                /* error */
                record_observer_redirect_error(tstate, frame, instr, before);
                observer_redirect_end(frame, before);
                return -1;
            }
            else {
                /* DISABLE: clear this tool on every register-IR word lowered
                 * from the same bytecode offset so multi-word lowerings and
                 * opt_instr_mask reps stop firing immediately. */
                _PyEval_StopTheWorld(interp);
                int code_len = (int)_PyCode_IRSize(code);
                for (int j = _PyCode_FirstTraceable(code); j < code_len; ) {
                    int length = _PyCode_InstrLength(code, j);
                    if (j == offset ||
                        (bc_off >= 0 &&
                         _PyIR_HandlerFamily[base_handler(code, j)] != IR_FAMILY_Resume &&
                         _PyCode_WordOffset(code, j) == bc_off))
                    {
                        bool had = location_has_tools(code, j);
                        remove_per_instruction_tools(code, j, 1 << tool);
                        observation_disabled(code, j, had);
                    }
                    j += length;
                }
                _PyEval_StartTheWorld(interp);
            }
        }
        if (observer_redirected(frame, before)) {
            break;
        }
    }
    observer_redirect_end(frame, before);
    return 0;
}

static void
initialize_tools(PyCodeObject *code)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    uint8_t* tools = code->_co_monitoring->tools;

    assert(tools != NULL);
    int code_len = (int)_PyCode_IRSize(code);
    for (int i = 0; i < code_len; i++) {
        int length = instr_length(code, i);
        if (word_has_events(code, i)) {
            tools[i] = 0;
        }
#ifdef Py_DEBUG
        /* Initialize tools for invalid locations to all ones to try to catch errors */
        else {
            tools[i] = 0xff;
        }
        for (int j = 1; j < length; j++) {
            tools[i+j] = 0xff;
        }
#endif
        i += length - 1;
    }
}

static void
initialize_lines(_PyCoLineInstrumentationData *line_data, PyCodeObject *code, int bytes_per_entry)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    assert(line_data != NULL);
    line_data->bytes_per_entry = bytes_per_entry;
    int code_len = (int)_PyCode_IRSize(code);
    PyCodeAddressRange range;
    _PyCode_InitAddressRange(code, &range);
    int current_line = -1;
    for (int i = 0; i < code_len; ) {
        int family = _PyIR_HandlerFamily[base_handler(code, i)];
        int line = _PyCode_CheckLineNumber(_PyCode_WordOffset(code, i), &range);
        set_line_delta(line_data, i, compute_line_delta(code, line));
        int length = instr_length(code, i);
        if (i < _PyCode_FirstTraceable(code)) {
            set_line_starts(line_data, i, false);
        }
        else {
            switch (family) {
                case IR_FAMILY_EndAsyncFor:
                case IR_FAMILY_IterClose:
                case IR_FAMILY_Resume:
                    /* END_ASYNC_FOR does not start a line;
                     * a Resume and an IterClose must not be wrapped by LINE */
                    set_line_starts(line_data, i, false);
                    break;
                default:
                    /* Mark the instruction iff it starts a line, and thus
                     * should be instrumented.  This saves having to perform
                     * this check every time we turn instrumentation on or
                     * off, and serves as a sanity check when debugging. */
                    if (line != current_line && line >= 0) {
                        set_line_starts(line_data, i, true);
                        CHECK(get_line_delta(line_data, i) != NO_LINE);
                    }
                    else {
                        set_line_starts(line_data, i, false);
                    }
                    current_line = line;
            }
        }
        for (int j = 1; j < length; j++) {
            set_line_starts(line_data, i+j, false);
            set_line_delta(line_data, i+j, NO_LINE);
        }
        i += length;
    }
    for (int i = _PyCode_FirstTraceable(code); i < code_len; ) {
        int src = i;
        i += instr_length(code, i);
        /* A jump or branch that names its target: the target starts a line
         * for the edge that lands there, unless it is an IterClose */
        if (!is_jump_to_target(base_handler(code, src))) {
            continue;
        }
        int target = jump_dest(code, src);
        assert(target >= 0);
        if (get_line_delta(line_data, target) != NO_LINE &&
            _PyIR_HandlerFamily[base_handler(code, target)] != IR_FAMILY_IterClose) {
            set_line_starts(line_data, target, true);
        }
    }
    /* Scan exception table */
    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(code);
    const unsigned char *scan = semantic.exceptions;
    const unsigned char *end = scan + semantic.exceptions_size;
    while (scan < end) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&scan, end, &entry) < 0) {
            Py_FatalError("invalid admitted instrumentation exception table");
        }
        int target = entry.target;
        /* Skip if not the start of a line.  END_ASYNC_FOR marks the end of
         * an `async for` loop, which should not generate its own line
         * event. */
        if (get_line_delta(line_data, target) != NO_LINE &&
            _PyIR_HandlerFamily[base_handler(code, target)] != IR_FAMILY_EndAsyncFor) {
            set_line_starts(line_data, target, true);
        }
    }
}

static void
initialize_line_tools(PyCodeObject *code, _Py_LocalMonitors *all_events)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);
    uint8_t *line_tools = code->_co_monitoring->line_tools;

    assert(line_tools != NULL);
    int code_len = (int)_PyCode_IRSize(code);
    for (int i = 0; i < code_len; i++) {
        line_tools[i] = all_events->tools[PY_MONITORING_EVENT_LINE];
    }
}

static int
allocate_instrumentation_data(PyCodeObject *code)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    if (code->_co_monitoring == NULL) {
        size_t facts_size = 0;
        if (_PyBc_FactsMeasure(code, &facts_size) < 0) {
            PyErr_NoMemory();
            return -1;
        }
        size_t align_facts = _Alignof(_PyBcFacts);
        size_t facts_off = (sizeof(_PyCoMonitoringData) + align_facts - 1) &
                           ~(align_facts - 1);
        if (facts_size > SIZE_MAX - facts_off) {
            PyErr_NoMemory();
            return -1;
        }
        _PyCoMonitoringData *monitoring = PyMem_Malloc(facts_off + facts_size);
        if (monitoring == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        monitoring->local_monitors = (_Py_LocalMonitors){ 0 };
        monitoring->active_monitors = (_Py_LocalMonitors){ 0 };
        memset(monitoring->tool_versions, 0, sizeof(monitoring->tool_versions));
        monitoring->tools = NULL;
        monitoring->left_tools = NULL;
        monitoring->stop_tools = NULL;
        monitoring->lines = NULL;
        monitoring->line_tools = NULL;
        monitoring->source_line_tools = NULL;
        monitoring->line_epoch = 1;
        monitoring->source_forced = NULL;
        monitoring->source_edge_offsets = NULL;
        monitoring->source_edges = NULL;
        monitoring->source_edge_nwords = 0;
        monitoring->per_instruction_tools = NULL;
        monitoring->observed_tools = 0;
        monitoring->bc_facts = _PyBc_FactsInitInPlace(
            code, (char *)monitoring + facts_off, facts_size);
        if (monitoring->bc_facts == NULL) {
            PyMem_Free(monitoring);
            PyErr_NoMemory();
            return -1;
        }
        monitoring->multitools = 0;
        _Py_atomic_store_ptr_release(&code->_co_monitoring, monitoring);
    }
    return 0;
}

/* Allocate source_forced[0..code_len) together with a CSR index over all
 * source-only line edge records (event.line >= 0, 0 <= event.from < code_len)
 * in a single allocation owned by monitoring->source_forced.
 * Preserves ascending record_index order within each source-word bucket. */
static int
allocate_source_forced_and_index(_PyCoMonitoringData *monitoring,
                                 const _PyIRObservationMap *map,
                                 int code_len)
{
    uint32_t total_edges = 0;
    for (uint32_t j = 0; j < map->nrecords; j++) {
        _PyIRObservationEvent ev;
        _PyIRObservation_Event(map, j, &ev);
        if (ev.line >= 0 && ev.from >= 0 && ev.from < code_len) {
            total_edges++;
        }
    }
    if (total_edges == 0) {
        uint8_t *buf = PyMem_Calloc((size_t)code_len, 1);
        if (buf == NULL) {
            return -1;
        }
        monitoring->source_edge_offsets = NULL;
        monitoring->source_edges = NULL;
        monitoring->source_edge_nwords = 0;
        monitoring->source_forced = buf;
        return 0;
    }

    size_t align_u32 = _Alignof(uint32_t);
    size_t align_edge = _Alignof(_PyCoSourceEdge);
    size_t forced_bytes = (size_t)code_len;
    if (forced_bytes > SIZE_MAX - align_u32) {
        return -1;
    }
    size_t offsets_off = (forced_bytes + align_u32 - 1) & ~(align_u32 - 1);
    if ((size_t)code_len >= SIZE_MAX / sizeof(uint32_t)) {
        return -1;
    }
    size_t offsets_bytes = ((size_t)code_len + 1) * sizeof(uint32_t);
    if (offsets_off > SIZE_MAX - offsets_bytes ||
        offsets_off + offsets_bytes > SIZE_MAX - align_edge)
    {
        return -1;
    }
    size_t edges_off = (offsets_off + offsets_bytes + align_edge - 1) & ~(align_edge - 1);
    if ((size_t)total_edges > (SIZE_MAX - edges_off) / sizeof(_PyCoSourceEdge)) {
        return -1;
    }
    size_t total_bytes = edges_off + (size_t)total_edges * sizeof(_PyCoSourceEdge);
    uint8_t *buf = PyMem_Calloc(1, total_bytes);
    if (buf == NULL) {
        return -1;
    }

    uint32_t *offsets = (uint32_t *)(buf + offsets_off);
    _PyCoSourceEdge *edges = (_PyCoSourceEdge *)(buf + edges_off);

    for (uint32_t j = 0; j < map->nrecords; j++) {
        _PyIRObservationEvent ev;
        _PyIRObservation_Event(map, j, &ev);
        if (ev.line >= 0 && ev.from >= 0 && ev.from < code_len) {
            offsets[ev.from + 1]++;
        }
    }
    for (int w = 0; w < code_len; w++) {
        offsets[w + 1] += offsets[w];
    }
    assert(offsets[code_len] == total_edges);

    for (uint32_t j = 0; j < map->nrecords; j++) {
        _PyIRObservationEvent ev;
        _PyIRObservation_Event(map, j, &ev);
        if (ev.line >= 0 && ev.from >= 0 && ev.from < code_len) {
            uint32_t pos = offsets[ev.from]++;
            edges[pos] = (_PyCoSourceEdge){
                .record_index = j,
                .to = ev.to,
                .line = ev.line,
                .edge = ev.edge,
            };
        }
    }
    memmove(&offsets[1], &offsets[0], (size_t)code_len * sizeof(uint32_t));
    offsets[0] = 0;
    assert(offsets[code_len] == total_edges);

    monitoring->source_edge_offsets = offsets;
    monitoring->source_edges = edges;
    monitoring->source_edge_nwords = (uint32_t)code_len;
    monitoring->source_forced = buf;
    return 0;
}

static bool
multiple_tools(const _Py_LocalMonitors *m)
{
    for (int i = 0; i < _PY_MONITORING_UNGROUPED_EVENTS; i++) {
        if (_Py_popcount32(m->tools[i]) > 1) {
            return true;
        }
    }
    return false;
}

static int
update_instrumentation_data(PyCodeObject *code, PyInterpreterState *interp)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    int code_len = (int)_PyCode_IRSize(code);
    if (allocate_instrumentation_data(code)) {
        return -1;
    }
    // If the local monitors are out of date, clear them up
    _Py_LocalMonitors *local_monitors = &code->_co_monitoring->local_monitors;
    for (int i = 0; i < PY_MONITORING_TOOL_IDS; i++) {
        if (code->_co_monitoring->tool_versions[i] != interp->monitoring_tool_versions[i]) {
            for (int j = 0; j < _PY_MONITORING_UNGROUPED_EVENTS; j++) {
                local_monitors->tools[j] &= ~(1 << i);
            }
        }
    }

    _Py_LocalMonitors all_events = local_union(
        interp->monitors,
        code->_co_monitoring->local_monitors);
    if (multiple_tools(&all_events)) {
        code->_co_monitoring->multitools = 1;
    }
    /* The tools of the instrumented events are always per location: DISABLE
     * clears a location's bit, and the observers read it. */
    bool instrumented = false;
    for (int e = 0; e < _PY_OBSERVING_EVENTS; e++) {
        if (PY_MONITORING_IS_INSTRUMENTED_EVENT(e) && all_events.tools[e]) {
            instrumented = true;
        }
    }
    bool left = all_events.tools[PY_MONITORING_EVENT_BRANCH_LEFT] != 0;
    bool stop = all_events.tools[PY_MONITORING_EVENT_STOP_ITERATION] != 0;
    bool source_lines = all_events.tools[PY_MONITORING_EVENT_LINE] &&
                        observation_map(code).positions.nrecords;
    if (code->_co_monitoring->tools == NULL && (instrumented || source_lines)) {
        code->_co_monitoring->tools = PyMem_Malloc(code_len);
        if (code->_co_monitoring->tools == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        initialize_tools(code);
    }
    if (code->_co_exec->observe == NULL && (instrumented || source_lines)) {
        code->_co_exec->observe = PyMem_Calloc(code_len, 1);
        if (code->_co_exec->observe == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        code->_co_exec->jit_entry0 = NULL;
    }
    if (code->_co_monitoring->left_tools == NULL && left) {
        code->_co_monitoring->left_tools = PyMem_Calloc(code_len, 1);
        if (code->_co_monitoring->left_tools == NULL) {
            PyErr_NoMemory();
            return -1;
        }
    }
    if (code->_co_monitoring->stop_tools == NULL && stop) {
        code->_co_monitoring->stop_tools = PyMem_Calloc(code_len, 1);
        if (code->_co_monitoring->stop_tools == NULL) {
            PyErr_NoMemory();
            return -1;
        }
    }
    if (all_events.tools[PY_MONITORING_EVENT_LINE]) {
        if (code->_co_monitoring->lines == NULL) {
            PyCodeAddressRange range;
            _PyCode_InitAddressRange(code, &range);
            int max_line = code->co_firstlineno + 1;
            _PyCode_InitAddressRange(code, &range);
            for (int i = _PyCode_FirstTraceable(code); i < code_len; ) {
                int line = _PyCode_CheckLineNumber(_PyCode_WordOffset(code, i), &range);
                if (line > max_line) {
                    max_line = line;
                }
                i += instr_length(code, i);
            }
            int bytes_per_entry;
            int max_delta = max_line - code->co_firstlineno;
            /* We store delta+2 in the table, so 253 is max for one byte */
            if (max_delta < 256+NO_LINE) {
                bytes_per_entry = 2;
            }
            else if (max_delta < (1 << 16)+NO_LINE) {
                bytes_per_entry = 3;
            }
            else if (max_delta < (1 << 24)+NO_LINE) {
                bytes_per_entry = 4;
            }
            else {
                bytes_per_entry = 5;
            }
            _PyCoLineInstrumentationData *lines = PyMem_Malloc(1 + code_len * bytes_per_entry);
            if (lines == NULL) {
                PyErr_NoMemory();
                return -1;
            }
            initialize_lines(lines, code, bytes_per_entry);
            _Py_atomic_store_ptr_release(&code->_co_monitoring->lines, lines);
        }
        _PyIRObservationMap map = observation_map(code);
        if (map.positions.nrecords && (code->_co_monitoring->source_line_tools == NULL ||
                             code->_co_monitoring->source_forced == NULL)) {
            if (code->_co_monitoring->source_line_tools == NULL) {
                code->_co_monitoring->source_line_tools = PyMem_Calloc(map.nrecords, 1);
            }
            if (code->_co_monitoring->source_forced == NULL) {
                if (allocate_source_forced_and_index(code->_co_monitoring, &map, code_len) < 0) {
                    PyErr_NoMemory();
                    return -1;
                }
            }
            if (code->_co_monitoring->source_line_tools == NULL ||
                code->_co_monitoring->source_forced == NULL)
            {
                PyErr_NoMemory();
                return -1;
            }
        }
        if (code->_co_monitoring->line_tools == NULL) {
            code->_co_monitoring->line_tools = PyMem_Malloc(code_len);
            if (code->_co_monitoring->line_tools == NULL) {
                PyErr_NoMemory();
                return -1;
            }
            initialize_line_tools(code, &all_events);
        }
    }
    bool source_ingress = false;
    if (all_events.tools[PY_MONITORING_EVENT_LINE]) {
        _PyIRObservationMap map = observation_map(code);
        for (uint32_t j = 0; j < map.nrecords; j++) {
            _PyIRObservationEvent event;
            _PyIRObservation_Event(&map, j, &event);
            if (event.line < 0) {
                continue;
            }
            int handler = _PyCode_InstrHandler(code, event.from);
            const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
            if ((fmt->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) &&
                !(fmt->flags & _PyIR_NAMES_TARGET) &&
                !word_has_events(code, event.from) &&
                !(_PyIR_HandlerFlags[handler] & _PyIR_H_SAVES_IP))
            {
                source_ingress = true;
                break;
            }
        }
    }
    if ((all_events.tools[PY_MONITORING_EVENT_INSTRUCTION] || source_ingress) &&
        code->_co_monitoring->per_instruction_tools == NULL)
    {
        code->_co_monitoring->per_instruction_tools = PyMem_Calloc(code_len, 1);
        if (code->_co_monitoring->per_instruction_tools == NULL) {
            PyErr_NoMemory();
            return -1;
        }
    }
    return 0;
}

static int
force_instrument_lock_held(PyCodeObject *code, PyInterpreterState *interp)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    /* Exit early to avoid creating instrumentation
     * data for potential statically allocated code
     * objects.
     * See https://github.com/python/cpython/issues/108390 */
    if (code->co_flags & CO_NO_MONITORING_EVENTS) {
        return 0;
    }
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL) {
        return -1;
    }
    _PyCode_PinExecImage(exec);
    int code_len = (int)_PyCode_IRSize(code);
    /* Source edges force branch observers only while LINE observation is
     * enabled. Remove that private forcing before updating ordinary tools. */
    _PyCoMonitoringData *old = code->_co_monitoring;
    uintptr_t code_version = code->_co_instrumentation_version & ~_PyCode_OBSERVED_MARK;
    bool restarted = interp->last_restart_version > code_version;
    uint8_t old_line = old ? old->active_monitors.tools[PY_MONITORING_EVENT_LINE] : 0;
    uint8_t local_line = old ? old->local_monitors.tools[PY_MONITORING_EVENT_LINE] : 0;
    for (int tool = 0; old && tool < PY_MONITORING_TOOL_IDS; tool++) {
        if (old->tool_versions[tool] != interp->monitoring_tool_versions[tool]) {
            local_line &= ~(1 << tool);
        }
    }
    uint8_t new_line = interp->monitors.tools[PY_MONITORING_EVENT_LINE] | local_line;
    uint8_t relevant_line = old_line | new_line;
    uint8_t stale_line = 0;
    for (int tool = 0; tool < PY_MONITORING_TOOL_IDS; tool++) {
        /* Tool identities advance the global version. Unlike local versions,
         * this successful-code snapshot is not overwritten by SetLocalEvents. */
        if ((relevant_line & (1 << tool)) &&
            interp->monitoring_tool_versions[tool] > code_version)
        {
            stale_line |= 1 << tool;
        }
    }
    if (old && (old_line != new_line || stale_line || (restarted && relevant_line))) {
        if (old->line_epoch == UINT64_MAX) {
            PyErr_SetString(PyExc_OverflowError, "LINE configuration changed too many times");
            return -1;
        }
        /* An unrelated INSTRUCTION change must not replay an observed LINE. */
        old->line_epoch++;
    }
    if (old && old->source_forced) {
        for (int i = 0; i < code_len; i++) {
            if ((old->source_forced[i] & _PyIR_SOURCE_FORCE_INGRESS) &&
                (!old->per_instruction_tools || !old->per_instruction_tools[i]))
            {
                de_instrument_per_instruction(code, i);
            }
            if ((old->source_forced[i] & _PyIR_SOURCE_FORCE_LINE) &&
                (!old->line_tools || !old->line_tools[i]))
            {
                de_instrument_line(code, i);
            }
            old->source_forced[i] = 0;
        }
    }
    if (update_instrumentation_data(code, interp)) {
        return -1;
    }
    _Py_LocalMonitors active_events = local_union(
        interp->monitors,
        code->_co_monitoring->local_monitors);
    _Py_LocalMonitors new_events;
    _Py_LocalMonitors removed_events;

    if (restarted) {
        removed_events = code->_co_monitoring->active_monitors;
        new_events = active_events;
    }
    else {
        removed_events = monitors_sub(code->_co_monitoring->active_monitors, active_events);
        new_events = monitors_sub(active_events, code->_co_monitoring->active_monitors);
        assert(monitors_are_empty(monitors_and(new_events, removed_events)));
    }
    /* A reused LINE tool must not inherit its predecessor's DISABLE masks,
     * even when both identities select the same event bit. */
    removed_events.tools[PY_MONITORING_EVENT_LINE] |= old_line & stale_line;
    new_events.tools[PY_MONITORING_EVENT_LINE] |= new_line & stale_line;
    /* Acquire the OPT instruction mask before committing active_monitors so
     * an OOM here leaves active_monitors unchanged and retryable. */
    uint8_t new_per_instruction_tools = new_events.tools[PY_MONITORING_EVENT_INSTRUCTION];
    const uint8_t *opt_mask = NULL;
    if (new_per_instruction_tools &&
        (exec->jit_lower_flags & _PyEXEC_F_FAST_LOWERED) != 0)
    {
        opt_mask = _PyCode_GetOptInstrMask(code, exec);
        if (opt_mask == NULL && PyErr_Occurred()) {
            return -1;
        }
    }
    code->_co_monitoring->active_monitors = active_events;
    if (monitors_are_empty(new_events) && monitors_are_empty(removed_events)) {
        goto done;
    }
    /* Insert instrumentation */
    for (int i = _PyCode_FirstTraceable(code), length; i < code_len; i += length) {
        length = instr_length(code, i);
        int base = base_handler(code, i);
        if (word_has_events(code, i)) {
            int event = primary_event(code, i);
            assert(event >= 0);
            uint8_t removed_tools = removed_events.tools[event];
            if (removed_tools) {
                remove_tools(code, i, event, removed_tools);
            }
            uint8_t new_tools = new_events.tools[event];
            if (new_tools) {
                add_tools(code, i, event, new_tools);
            }
        }
        int left = left_site(code, i, base);
        if (left >= 0) {
            uint8_t removed_left = removed_events.tools[PY_MONITORING_EVENT_BRANCH_LEFT];
            if (removed_left) {
                remove_tools(code, left, PY_MONITORING_EVENT_BRANCH_LEFT, removed_left);
            }
            uint8_t new_left = new_events.tools[PY_MONITORING_EVENT_BRANCH_LEFT];
            if (new_left) {
                add_tools(code, left, PY_MONITORING_EVENT_BRANCH_LEFT, new_left);
            }
        }
        if (has_stop_slot(base)) {
            uint8_t removed_stop = removed_events.tools[PY_MONITORING_EVENT_STOP_ITERATION];
            if (removed_stop) {
                remove_tools(code, i, PY_MONITORING_EVENT_STOP_ITERATION, removed_stop);
            }
            uint8_t new_stop = new_events.tools[PY_MONITORING_EVENT_STOP_ITERATION];
            if (new_stop) {
                add_tools(code, i, PY_MONITORING_EVENT_STOP_ITERATION, new_stop);
            }
        }
    }

    // GH-103845: We need to remove both the line and instruction instrumentation before
    // adding new ones, otherwise we may remove the newly added instrumentation.
    uint8_t removed_line_tools = removed_events.tools[PY_MONITORING_EVENT_LINE];
    uint8_t removed_per_instruction_tools = removed_events.tools[PY_MONITORING_EVENT_INSTRUCTION];

    if (removed_line_tools) {
        _PyCoLineInstrumentationData *line_data = code->_co_monitoring->lines;
        for (int i = _PyCode_FirstTraceable(code); i < code_len;) {
            int length = instr_length(code, i);
            if (line_starts(line_data, i)) {
                remove_line_tools(code, i, removed_line_tools);
            }
            i += length;
        }
    }
    if (removed_per_instruction_tools) {
        for (int i = _PyCode_FirstTraceable(code), length; i < code_len; i += length) {
            length = _PyCode_InstrLength(code, i);
            if (_PyIR_HandlerFamily[base_handler(code, i)] == IR_FAMILY_Resume) {
                continue;
            }
            remove_per_instruction_tools(code, i, removed_per_instruction_tools);
        }
    }
#ifdef INSTRUMENT_DEBUG
    sanity_check_instrumentation(code);
#endif

    uint8_t new_line_tools = new_events.tools[PY_MONITORING_EVENT_LINE];

    if (new_line_tools) {
        _PyCoLineInstrumentationData *line_data = code->_co_monitoring->lines;
        for (int i = _PyCode_FirstTraceable(code); i < code_len;) {
            int length = instr_length(code, i);
            if (line_starts(line_data, i)) {
                add_line_tools(code, i, new_line_tools);
            }
            i += length;
        }
    }
    if (new_per_instruction_tools) {
        for (int i = _PyCode_FirstTraceable(code), length; i < code_len; i += length) {
            length = _PyCode_InstrLength(code, i);
            if (_PyIR_HandlerFamily[base_handler(code, i)] == IR_FAMILY_Resume) {
                continue;
            }
            if (opt_mask != NULL && opt_mask[i] == 0) {
                continue;
            }
            add_per_instruction_tools(code, i, new_per_instruction_tools);
        }
    }

done:;
    /* No source metadata is read by ordinary dispatch. Instrument only real
     * predecessor branches and landing instructions needed by source edges. */
    _PyCoMonitoringData *monitoring = code->_co_monitoring;
    _PyIRObservationMap map = observation_map(code);
    uint8_t line_tools = active_events.tools[PY_MONITORING_EVENT_LINE];
    if (monitoring->source_line_tools) {
        uint8_t removed_line = removed_events.tools[PY_MONITORING_EVENT_LINE];
        uint8_t added_line = new_events.tools[PY_MONITORING_EVENT_LINE];
        for (uint32_t j = 0; j < map.nrecords; j++) {
            _PyIRObservationEvent event;
            _PyIRObservation_Event(&map, j, &event);
            if (event.line < 0) {
                monitoring->source_line_tools[j] = 0;
                continue;
            }
            monitoring->source_line_tools[j] &= ~removed_line;
            monitoring->source_line_tools[j] |= added_line;
            int to = event.to;
            if (monitoring->lines && monitoring->line_tools &&
                !line_starts(monitoring->lines, to))
            {
                if (removed_line) {
                    remove_line_tools(code, to, removed_line);
                }
                if (added_line) {
                    monitoring->line_tools[to] |= added_line;
                }
            }
            if (!line_tools) {
                continue;
            }
            int from = event.from;
            if (from >= 0) {
                const _PyIRFormat *fmt = _PyIR_FormatOf(_PyCode_InstrHandler(code, from));
                if ((fmt->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) &&
                    !(fmt->flags & _PyIR_NAMES_TARGET) &&
                    word_has_events(code, from))
                {
                    monitoring->source_forced[from] |= _PyIR_SOURCE_FORCE_BRANCH;
                }
                else if ((fmt->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) &&
                         !(fmt->flags & _PyIR_NAMES_TARGET) &&
                         !(_PyIR_HandlerFlags[_PyCode_InstrHandler(code, from)] & _PyIR_H_SAVES_IP))
                {
                    monitoring->source_forced[from] |= _PyIR_SOURCE_FORCE_INGRESS;
                    instrument_per_instruction(code, from);
                }
            }
            monitoring->source_forced[to] |= _PyIR_SOURCE_FORCE_LINE;
            instrument_line(code, to);
        }
    }
    /* Which words run their family's observer, and the words and source
     * edges where a tool listens: while there is one, the code runs in the
     * observing evaluator, and not in a compiled unit */
    uint32_t observed = 0;
    if (exec->observe != NULL) {
        for (int i = 0; i < code_len; i += _PyCode_InstrLength(code, i)) {
            refresh_events_bit(code, i);
            observed += location_has_tools(code, i);
        }
    }
    for (uint32_t j = 0; monitoring->source_line_tools && j < map.nrecords; j++) {
        observed += monitoring->source_line_tools[j] != 0;
    }
    monitoring->observed_tools = observed;
    bool was_observed = (code->_co_instrumentation_version & _PyCode_OBSERVED_MARK) != 0;
    FT_ATOMIC_STORE_UINTPTR_RELEASE(code->_co_instrumentation_version,
                                    global_version(interp));
    if (observed) {
        set_observed_mark(code, true);
    }
    _PyIR_SetStartWord(exec, interp);
    if (!observed && was_observed) {
        _PyTrace_CodeUnobserved(interp);
    }

#ifdef INSTRUMENT_DEBUG
    sanity_check_instrumentation(code);
#endif
    return 0;
}

static int
instrument_lock_held(PyCodeObject *code, PyInterpreterState *interp)
{
    ASSERT_WORLD_STOPPED_OR_LOCKED(code);

    if (is_version_up_to_date(code, interp)) {
        assert(
            interp->ceval.instrumentation_version == 0 ||
            instrumentation_cross_checks(interp, code)
        );
        return 0;
    }

    return force_instrument_lock_held(code, interp);
}

int
_Py_Instrument(PyCodeObject *code, PyInterpreterState *interp)
{
    int res;
    /* Upgrade an unpinned FAST-lowered image before pinning for monitoring;
     * callers of instrument_lock_held() under _Py_FOR_EACH_TSTATE_BEGIN hold
     * HEAD_LOCK and must not call _PyCode_TryUpgradeToOpt(). */
    (void)_PyCode_TryUpgradeToOpt(interp, code);
    LOCK_CODE(code);
    res = instrument_lock_held(code, interp);
    UNLOCK_CODE();
    return res;
}

#define C_RETURN_EVENTS \
    ((1 << PY_MONITORING_EVENT_C_RETURN) | \
     (1 << PY_MONITORING_EVENT_C_RAISE))

#define C_CALL_EVENTS \
    (C_RETURN_EVENTS | (1 << PY_MONITORING_EVENT_CALL))


static int
instrument_all_executing_code_objects(PyInterpreterState *interp)
{
    ASSERT_WORLD_STOPPED();

    int err = 0;
    _Py_FOR_EACH_TSTATE_BEGIN(interp, ts) {
        _PyInterpreterFrame *frame = ts->current_frame;
        while (frame) {
            if (frame->owner < FRAME_OWNED_BY_INTERPRETER) {
                err = instrument_lock_held(_PyFrame_GetCode(frame), interp);
                if (err) {
                    goto done;
                }
            }
            frame = frame->previous;
        }
    }
done:
    _Py_FOR_EACH_TSTATE_END(interp);
    if (err == 0) {
        err = _PyEval_RedirectFrames(interp);
    }
    /* After a failure, the frames not yet reached run older code until their
     * next RESUME; a complete walk brings every executing code object up to
     * the version.  Debug builds check this (ceval.c,
     * instrumentation_is_current). */
    uintptr_t failed = err ? _Py_atomic_load_uintptr_relaxed(
                                 &interp->ceval.instrumentation_version) : 0;
    FT_ATOMIC_STORE_UINTPTR_RELEASE(interp->ceval.instrumentation_failed_version,
                                    failed);
    return err;
}

static void
set_events(_Py_GlobalMonitors *m, int tool_id, _PyMonitoringEventSet events)
{
    assert(0 <= tool_id && tool_id < PY_MONITORING_TOOL_IDS);
    for (int e = 0; e < _PY_MONITORING_UNGROUPED_EVENTS; e++) {
        uint8_t *tools = &m->tools[e];
        int active = (events >> e) & 1;
        *tools &= ~(1 << tool_id);
        *tools |= (active << tool_id);
    }
}

static void
set_local_events(_Py_LocalMonitors *m, int tool_id, _PyMonitoringEventSet events)
{
    assert(0 <= tool_id && tool_id < PY_MONITORING_TOOL_IDS);
    for (int e = 0; e < _PY_MONITORING_UNGROUPED_EVENTS; e++) {
        uint8_t *tools = &m->tools[e];
        int val = (events >> e) & 1;
        *tools &= ~(1 << tool_id);
        *tools |= (val << tool_id);
    }
}

static int
check_tool(PyInterpreterState *interp, int tool_id)
{
    if (tool_id < PY_MONITORING_SYS_PROFILE_ID &&
        interp->monitoring_tool_names[tool_id] == NULL)
    {
        PyErr_Format(PyExc_ValueError, "tool %d is not in use", tool_id);
        return -1;
    }
    return 0;
}

/* We share the eval-breaker with flags, so the monitoring
 * version goes in the top 24 bits */
#define MONITORING_VERSION_INCREMENT (1 << _PY_EVAL_EVENTS_BITS)

int
_PyMonitoring_SetEvents(int tool_id, _PyMonitoringEventSet events)
{
    ASSERT_WORLD_STOPPED();
    assert(0 <= tool_id && tool_id < PY_MONITORING_TOOL_IDS);
    PyThreadState *tstate = _PyThreadState_GET();
    PyInterpreterState *interp = tstate->interp;
    assert(events < (1 << _PY_MONITORING_UNGROUPED_EVENTS));
    if (check_tool(interp, tool_id)) {
        return -1;
    }

    uint32_t existing_events = get_events(&interp->monitors, tool_id);
    if (existing_events == events) {
        return 0;
    }
    uint32_t new_version = global_version(interp) + MONITORING_VERSION_INCREMENT;
    if (new_version == 0) {
        PyErr_Format(PyExc_OverflowError, "events set too many times");
        return -1;
    }
    set_events(&interp->monitors, tool_id, events);
    set_global_version(tstate, new_version);
    if (events != 0) {
        /* Mark unpinned FAST-lowered code objects for OPT upgrade before
         * their next entry pushes a frame and pins the FAST image for
         * monitoring, keeping INSTRUCTION offsets tier-consistent. */
        _PyCode_RequestOptUpgradeAll(interp);
    }
    return instrument_all_executing_code_objects(interp);
}

int
_PyMonitoring_SetLocalEvents(PyCodeObject *code, int tool_id, _PyMonitoringEventSet events)
{
    ASSERT_WORLD_STOPPED();

    assert(0 <= tool_id && tool_id < PY_MONITORING_TOOL_IDS);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    assert(events < (1 << _PY_MONITORING_UNGROUPED_EVENTS));
    // The events are set on the words, which code that has not run lacks
    if (_PyCode_GetIR(code) == NULL) {
        return -1;
    }
    if (code->_co_exec != NULL &&
        code->_co_exec->first_traceable >= code->_co_exec->nwords) {
        PyErr_Format(PyExc_SystemError, "cannot instrument shim code object '%U'", code->co_name);
        return -1;
    }
    if (check_tool(interp, tool_id)) {
        return -1;
    }
    /* Upgrade an unpinned FAST-lowered image before allocating monitoring
     * tables so local instruction events observe the canonical OPT IR. */
    (void)_PyCode_TryUpgradeToOpt(interp, code);

    if (allocate_instrumentation_data(code)) {
        return -1;
    }

    code->_co_monitoring->tool_versions[tool_id] = interp->monitoring_tool_versions[tool_id];

    _Py_LocalMonitors *local = &code->_co_monitoring->local_monitors;
    uint32_t existing_events = get_local_events(local, tool_id);
    if (existing_events == events) {
        return 0;
    }
    set_local_events(local, tool_id, events);
    _PyEval_BumpObserverEpoch();

    if (force_instrument_lock_held(code, interp) < 0) {
        return -1;
    }
    return _PyEval_RedirectFrames(interp);
}

int
_PyMonitoring_GetLocalEvents(PyCodeObject *code, int tool_id, _PyMonitoringEventSet *events)
{
    assert(0 <= tool_id && tool_id < PY_MONITORING_TOOL_IDS);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (check_tool(interp, tool_id)) {
        return -1;
    }
    if (code->_co_monitoring == NULL) {
        *events = 0;
        return 0;
    }
    _Py_LocalMonitors *local = &code->_co_monitoring->local_monitors;
    *events = get_local_events(local, tool_id);
    return 0;
}

int _PyMonitoring_ClearToolId(int tool_id)
{
    assert(0 <= tool_id && tool_id < PY_MONITORING_TOOL_IDS);
    PyInterpreterState *interp = _PyInterpreterState_GET();

    for (int i = 0; i < _PY_MONITORING_EVENTS; i++) {
        PyObject *func = _PyMonitoring_RegisterCallback(tool_id, i, NULL);
        if (func != NULL) {
            Py_DECREF(func);
        }
    }

    _PyEval_StopTheWorld(interp);
    if (_PyMonitoring_SetEvents(tool_id, 0) < 0) {
        _PyEval_StartTheWorld(interp);
        return -1;
    }

    uint32_t version = global_version(interp) + MONITORING_VERSION_INCREMENT;
    if (version == 0) {
        PyErr_Format(PyExc_OverflowError, "events set too many times");
        _PyEval_StartTheWorld(interp);
        return -1;
    }

    // monitoring_tool_versions[tool_id] is set to latest global version here to
    //   1. invalidate local events on all existing code objects
    //   2. be ready for the next call to set local events
    interp->monitoring_tool_versions[tool_id] = version;

    // Set the new global version so all the code objects can refresh the
    // instrumentation.
    set_global_version(_PyThreadState_GET(), version);
    int res = instrument_all_executing_code_objects(interp);
    _PyEval_StartTheWorld(interp);
    return res;
}

/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
module monitoring
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=37257f5987a360cf]*/
/*[clinic end generated code]*/

#include "clinic/instrumentation.c.h"

static int
check_valid_tool(int tool_id)
{
    if (tool_id < 0 || tool_id >= PY_MONITORING_SYS_PROFILE_ID) {
        PyErr_Format(PyExc_ValueError, "invalid tool %d (must be between 0 and 5)", tool_id);
        return -1;
    }
    return 0;
}

/*[clinic input]
monitoring.use_tool_id

    tool_id: int
    name: object
    /

[clinic start generated code]*/

static PyValue
monitoring_use_tool_id_impl(PyObject *module, int tool_id,
                            PyValueBorrow name)
/*[clinic end generated code: output=5294021bcced2e96 input=ebc453761c621be1]*/
{
    if (check_valid_tool(tool_id))  {
        return PyValue_NULL;
    }
    if (!(PyValue_IsObject(name) && PyUnicode_Check(PyValue_AsKnownObjectBorrow(name)))) {
        PyErr_SetString(PyExc_ValueError, "tool name must be a str");
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (interp->monitoring_tool_names[tool_id] != NULL) {
        PyErr_Format(PyExc_ValueError, "tool %d is already in use", tool_id);
        return PyValue_NULL;
    }
    interp->monitoring_tool_names[tool_id] = Py_NewRef(PyValue_AsKnownObjectBorrow(name));  /* a str, checked above */
    return PyValue_None;
}

/*[clinic input]
monitoring.clear_tool_id

    tool_id: int
    /

[clinic start generated code]*/

static PyValue
monitoring_clear_tool_id_impl(PyObject *module, int tool_id)
/*[clinic end generated code: output=cb54c5ad0445a35c input=af643d6648a66163]*/
{
    if (check_valid_tool(tool_id))  {
        return PyValue_NULL;
    }

    PyInterpreterState *interp = _PyInterpreterState_GET();

    if (interp->monitoring_tool_names[tool_id] != NULL) {
        if (_PyMonitoring_ClearToolId(tool_id) < 0) {
            return PyValue_NULL;
        }
    }

    return PyValue_None;
}

/*[clinic input]
monitoring.free_tool_id

    tool_id: int
    /

[clinic start generated code]*/

static PyValue
monitoring_free_tool_id_impl(PyObject *module, int tool_id)
/*[clinic end generated code: output=91fabf465d0bc701 input=a23fb6be3a8618e9]*/
{
    if (check_valid_tool(tool_id))  {
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();

    if (interp->monitoring_tool_names[tool_id] != NULL) {
        if (_PyMonitoring_ClearToolId(tool_id) < 0) {
            return PyValue_NULL;
        }
    }

    Py_CLEAR(interp->monitoring_tool_names[tool_id]);
    return PyValue_None;
}

/*[clinic input]
monitoring.get_tool

    tool_id: int
    /

[clinic start generated code]*/

static PyValue
monitoring_get_tool_impl(PyObject *module, int tool_id)
/*[clinic end generated code: output=4002b524ce514b13 input=eeee9bebd0bcae9d]*/

/*[clinic end generated code]*/
{
    if (check_valid_tool(tool_id))  {
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    PyObject *name = interp->monitoring_tool_names[tool_id];
    if (name == NULL) {
        return PyValue_None;
    }
    return PyValue_DUP(PyValue_FromObjectBorrow(name));
}

/*[clinic input]
monitoring.register_callback


    tool_id: int
    event: int
    func: object
    /

[clinic start generated code]*/

static PyValue
monitoring_register_callback_impl(PyObject *module, int tool_id, int event,
                                  PyValueBorrow func)
/*[clinic end generated code: output=4504b7e0b5187e71 input=df6d70ea4cf81007]*/
{
    if (check_valid_tool(tool_id))  {
        return PyValue_NULL;
    }
    if (_Py_popcount32(event) != 1) {
        PyErr_SetString(PyExc_ValueError, "The callback can only be set for one event at a time");
        return PyValue_NULL;
    }
    int event_id = _Py_bit_length(event)-1;
    if (event_id < 0 || event_id >= _PY_MONITORING_EVENTS) {
        PyErr_Format(PyExc_ValueError, "invalid event %d", event);
        return PyValue_NULL;
    }
    /* The audit event and the callback table hold objects: box an inline int
       or float. */
    PyObject *func_obj = _PyValue_AsObjectAt(func, BOX_SITE_PARSER);
    if (func_obj == NULL) {
        return PyValue_NULL;
    }
    if (PySys_Audit("sys.monitoring.register_callback", "O", func_obj) < 0) {
        Py_DECREF(func_obj);
        return PyValue_NULL;
    }
    PyObject *old_func = _PyMonitoring_RegisterCallback(
        tool_id, event_id, PyValue_IsNone(func) ? NULL : func_obj);
    Py_DECREF(func_obj);
    if (old_func == NULL) {
        return PyValue_None;
    }
    return _PyValue_FromObjectResult(old_func);
}

/*[clinic input]
monitoring.get_events -> int

    tool_id: int
    /

[clinic start generated code]*/

static int
monitoring_get_events_impl(PyObject *module, int tool_id)
/*[clinic end generated code: output=4450cc13f826c8c0 input=a64b238f76c4b2f7]*/
{
    if (check_valid_tool(tool_id))  {
        return -1;
    }
    _Py_GlobalMonitors *m = &_PyInterpreterState_GET()->monitors;
    _PyMonitoringEventSet event_set = get_events(m, tool_id);
    return event_set;
}

/*[clinic input]
monitoring.set_events

    tool_id: int
    event_set: int
    /

[clinic start generated code]*/

static PyValue
monitoring_set_events_impl(PyObject *module, int tool_id, int event_set)
/*[clinic end generated code: output=89d36e0de593900d input=a77ba729a242142b]*/
{
    if (check_valid_tool(tool_id))  {
        return PyValue_NULL;
    }
    if (event_set < 0 || event_set >= (1 << _PY_MONITORING_EVENTS)) {
        PyErr_Format(PyExc_ValueError, "invalid event set 0x%x", event_set);
        return PyValue_NULL;
    }
    if ((event_set & C_RETURN_EVENTS) && (event_set & C_CALL_EVENTS) != C_CALL_EVENTS) {
        PyErr_Format(PyExc_ValueError, "cannot set C_RETURN or C_RAISE events independently");
        return PyValue_NULL;
    }
    event_set &= ~C_RETURN_EVENTS;
    if (event_set & (1 << PY_MONITORING_EVENT_BRANCH)) {
        event_set &= ~(1 << PY_MONITORING_EVENT_BRANCH);
        event_set |= (1 << PY_MONITORING_EVENT_BRANCH_RIGHT) | (1 << PY_MONITORING_EVENT_BRANCH_LEFT);
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyEval_StopTheWorld(interp);
    int err = _PyMonitoring_SetEvents(tool_id, event_set);
    _PyEval_StartTheWorld(interp);
    if (err) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
monitoring.get_local_events -> int

    tool_id: int
    code: object
    /

[clinic start generated code]*/

static int
monitoring_get_local_events_impl(PyObject *module, int tool_id,
                                 PyValueBorrow code)
/*[clinic end generated code: output=0125bc58d9d533a6 input=bb0f927530386a94]*/
{
    if (!(PyValue_IsObject(code) && PyCode_Check(PyValue_AsKnownObjectBorrow(code)))) {
        PyErr_Format(
            PyExc_TypeError,
            "code must be a code object"
        );
        return -1;
    }
    if (check_valid_tool(tool_id))  {
        return -1;
    }
    _PyMonitoringEventSet event_set = 0;
    /* A code object, checked above. */
    _PyCoMonitoringData *data = ((PyCodeObject *)PyValue_AsKnownObjectBorrow(code))->_co_monitoring;
    if (data != NULL) {
        for (int e = 0; e < _PY_MONITORING_UNGROUPED_EVENTS; e++) {
            if ((data->local_monitors.tools[e] >> tool_id) & 1) {
                event_set |= (1 << e);
            }
        }
    }
    return event_set;
}

/*[clinic input]
monitoring.set_local_events

    tool_id: int
    code: object
    event_set: int
    /

[clinic start generated code]*/

static PyValue
monitoring_set_local_events_impl(PyObject *module, int tool_id,
                                 PyValueBorrow code, int event_set)
/*[clinic end generated code: output=a710150d46e9a28f input=5655ecd78d937a29]*/
{
    if (!(PyValue_IsObject(code) && PyCode_Check(PyValue_AsKnownObjectBorrow(code)))) {
        PyErr_Format(
            PyExc_TypeError,
            "code must be a code object"
        );
        return PyValue_NULL;
    }
    if (check_valid_tool(tool_id))  {
        return PyValue_NULL;
    }
    if ((event_set & C_RETURN_EVENTS) && (event_set & C_CALL_EVENTS) != C_CALL_EVENTS) {
        PyErr_Format(PyExc_ValueError, "cannot set C_RETURN or C_RAISE events independently");
        return PyValue_NULL;
    }
    event_set &= ~C_RETURN_EVENTS;
    if (event_set & (1 << PY_MONITORING_EVENT_BRANCH)) {
        event_set &= ~(1 << PY_MONITORING_EVENT_BRANCH);
        event_set |= (1 << PY_MONITORING_EVENT_BRANCH_RIGHT) | (1 << PY_MONITORING_EVENT_BRANCH_LEFT);
    }
    if (event_set < 0 || event_set >= (1 << _PY_MONITORING_UNGROUPED_EVENTS)) {
        PyErr_Format(PyExc_ValueError, "invalid local event set 0x%x", event_set);
        return PyValue_NULL;
    }

    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyEval_StopTheWorld(interp);
    int err = _PyMonitoring_SetLocalEvents((PyCodeObject*)PyValue_AsKnownObjectBorrow(code), tool_id, event_set);
    _PyEval_StartTheWorld(interp);
    if (err) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
monitoring.restart_events

[clinic start generated code]*/

static PyValue
monitoring_restart_events_impl(PyObject *module)
/*[clinic end generated code: output=375aeb97853fdc1d input=add8a855063c8008]*/
{
    /* We want to ensure that:
     * last restart version > instrumented version for all code objects
     * last restart version < current version
     */
    PyThreadState *tstate = _PyThreadState_GET();
    PyInterpreterState *interp = tstate->interp;

    _PyEval_StopTheWorld(interp);
    uint32_t restart_version = global_version(interp) + MONITORING_VERSION_INCREMENT;
    uint32_t new_version = restart_version + MONITORING_VERSION_INCREMENT;
    if (new_version <= MONITORING_VERSION_INCREMENT) {
        _PyEval_StartTheWorld(interp);
        PyErr_Format(PyExc_OverflowError, "events set too many times");
        return PyValue_NULL;
    }
    interp->last_restart_version = restart_version;
    set_global_version(tstate, new_version);
    int res = instrument_all_executing_code_objects(interp);
    _PyEval_StartTheWorld(interp);

    if (res) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

static int
add_power2_constant(PyObject *obj, const char *name, int i)
{
    PyObject *val = PyLong_FromLong(1<<i);
    if (val == NULL) {
        return -1;
    }
    int err = PyObject_SetAttrString(obj, name, val);
    Py_DECREF(val);
    return err;
}

/*[clinic input]
monitoring._all_events
[clinic start generated code]*/

static PyValue
monitoring__all_events_impl(PyObject *module)
/*[clinic end generated code: output=38ff673c5e640870 input=62ee9672c17b7f0e]*/
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    PyObject *res = PyDict_New();
    if (res == NULL) {
        return PyValue_NULL;
    }
    for (int e = 0; e < _PY_MONITORING_UNGROUPED_EVENTS; e++) {
        uint8_t tools = interp->monitors.tools[e];
        if (tools == 0) {
            continue;
        }
        PyObject *tools_obj = PyLong_FromLong(tools);
        assert(tools_obj != NULL);
        int err = PyDict_SetValueString(res, event_names[e], _borrowed_word(tools_obj));
        Py_DECREF(tools_obj);
        if (err < 0) {
            Py_DECREF(res);
            return PyValue_NULL;
        }
    }
    return _PyValue_FromObjectResult(res);
}

static PyMethodDef methods[] = {
    MONITORING_USE_TOOL_ID_METHODDEF
    MONITORING_CLEAR_TOOL_ID_METHODDEF
    MONITORING_FREE_TOOL_ID_METHODDEF
    MONITORING_GET_TOOL_METHODDEF
    MONITORING_REGISTER_CALLBACK_METHODDEF
    MONITORING_GET_EVENTS_METHODDEF
    MONITORING_SET_EVENTS_METHODDEF
    MONITORING_GET_LOCAL_EVENTS_METHODDEF
    MONITORING_SET_LOCAL_EVENTS_METHODDEF
    MONITORING_RESTART_EVENTS_METHODDEF
    MONITORING__ALL_EVENTS_METHODDEF
    {NULL, NULL}  // sentinel
};

static struct PyModuleDef monitoring_module = {
    PyModuleDef_HEAD_INIT,
    .m_name = "sys.monitoring",
    .m_size = -1, /* multiple "initialization" just copies the module dict. */
    .m_methods = methods,
};

PyObject *_Py_CreateMonitoringObject(void)
{
    PyObject *mod = _PyModule_CreateInitialized(&monitoring_module, PYTHON_API_VERSION);
    if (mod == NULL) {
        return NULL;
    }
    if (PyObject_SetAttrString(mod, "DISABLE", &_PyInstrumentation_DISABLE)) {
        goto error;
    }
    if (PyObject_SetAttrString(mod, "MISSING", &_PyInstrumentation_MISSING)) {
        goto error;
    }
    PyObject *events = _PyNamespace_New(NULL);
    if (events == NULL) {
        goto error;
    }
    int err = PyObject_SetAttrString(mod, "events", events);
    Py_DECREF(events);
    if (err) {
        goto error;
    }
    for (int i = 0; i < _PY_MONITORING_EVENTS; i++) {
        if (add_power2_constant(events, event_names[i], i)) {
            goto error;
        }
    }
    err = PyObject_SetAttrString(events, "NO_EVENTS", _PyLong_GetZero());
    if (err) goto error;
    PyObject *val = PyLong_FromLong(PY_MONITORING_DEBUGGER_ID);
    assert(val != NULL); /* Can't return NULL because the int is small. */
    err = PyObject_SetAttrString(mod, "DEBUGGER_ID", val);
    Py_DECREF(val);
    if (err) goto error;
    val = PyLong_FromLong(PY_MONITORING_COVERAGE_ID);
    assert(val != NULL);
    err = PyObject_SetAttrString(mod, "COVERAGE_ID", val);
    Py_DECREF(val);
    if (err) goto error;
    val = PyLong_FromLong(PY_MONITORING_PROFILER_ID);
    assert(val != NULL);
    err = PyObject_SetAttrString(mod, "PROFILER_ID", val);
    Py_DECREF(val);
    if (err) goto error;
    val = PyLong_FromLong(PY_MONITORING_OPTIMIZER_ID);
    assert(val != NULL);
    err = PyObject_SetAttrString(mod, "OPTIMIZER_ID", val);
    Py_DECREF(val);
    if (err) goto error;
    return mod;
error:
    Py_DECREF(mod);
    return NULL;
}


static int
capi_call_instrumentation(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                          PyValue *args, Py_ssize_t nargs, int event)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyInterpreterState *interp = tstate->interp;

    uint8_t tools = state->active;
    assert(PyValue_IsNull(args[1]));
    args[1] = _borrowed_word(codelike);
    if (offset < 0) {
        PyErr_SetString(PyExc_ValueError, "offset must be non-negative");
        return -1;
    }
    if (event != PY_MONITORING_EVENT_LINE) {
        assert(PyValue_IsNull(args[2]));
        args[2] = PyValue_FromInt64(offset);
    }
    size_t nargsf = (size_t) nargs | PY_VECTORCALL_ARGUMENTS_OFFSET;
    PyValue *callargs = &args[1];
    int err = 0;

    while (tools) {
        int tool = most_significant_bit(tools);
        assert(tool >= 0 && tool < 8);
        assert(tools & (1 << tool));
        tools ^= (1 << tool);
        int res = call_one_instrument(interp, tstate, callargs, nargsf, tool, event, NULL);
        if (res == 0) {
            /* Nothing to do */
        }
        else if (res < 0) {
            /* error */
            err = -1;
            break;
        }
        else {
            /* DISABLE */
            if (!PY_MONITORING_IS_INSTRUMENTED_EVENT(event)) {
                PyErr_Format(PyExc_ValueError,
                             "Cannot disable %s events. Callback removed.",
                             event_names[event]);
                /* Clear tool to prevent infinite loop */
                Py_CLEAR(interp->monitoring_callables[tool][event]);
                err = -1;
                break;
            }
            else {
                state->active &= ~(1 << tool);
            }
        }
    }
    return err;
}

int
PyMonitoring_EnterScope(PyMonitoringState *state_array, uint64_t *version,
                         const uint8_t *event_types, Py_ssize_t length)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (global_version(interp) == *version) {
        return 0;
    }

    _Py_GlobalMonitors *m = &interp->monitors;
    for (Py_ssize_t i = 0; i < length; i++) {
        int event = event_types[i];
        state_array[i].active = m->tools[event];
    }
    *version = global_version(interp);
    return 0;
}

int
PyMonitoring_ExitScope(void)
{
    return 0;
}

int
_PyMonitoring_FirePyStartEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset)
{
    assert(state->active);
    PyValue args[3] = { PyValue_NULL, PyValue_NULL, PyValue_NULL };
    return capi_call_instrumentation(state, codelike, offset, args, 2,
                                     PY_MONITORING_EVENT_PY_START);
}

int
_PyMonitoring_FirePyResumeEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset)
{
    assert(state->active);
    PyValue args[3] = { PyValue_NULL, PyValue_NULL, PyValue_NULL };
    return capi_call_instrumentation(state, codelike, offset, args, 2,
                                     PY_MONITORING_EVENT_PY_RESUME);
}



int
_PyMonitoring_FirePyReturnEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                                PyObject* retval)
{
    assert(state->active);
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(retval) };
    return capi_call_instrumentation(state, codelike, offset, args, 3,
                                     PY_MONITORING_EVENT_PY_RETURN);
}

int
_PyMonitoring_FirePyYieldEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                               PyObject* retval)
{
    assert(state->active);
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(retval) };
    return capi_call_instrumentation(state, codelike, offset, args, 3,
                                     PY_MONITORING_EVENT_PY_YIELD);
}

int
_PyMonitoring_FireCallEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                            PyObject* callable, PyObject *arg0)
{
    assert(state->active);
    PyValue args[5] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(callable), _borrowed_word(arg0) };
    return capi_call_instrumentation(state, codelike, offset, args, 4,
                                     PY_MONITORING_EVENT_CALL);
}

int
_PyMonitoring_FireLineEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                            int lineno)
{
    assert(state->active);
    PyValue args[3] = { PyValue_NULL, PyValue_NULL, PyValue_FromInt64(lineno) };
    return capi_call_instrumentation(state, codelike, offset, args, 2,
                                     PY_MONITORING_EVENT_LINE);
}

int
_PyMonitoring_FireJumpEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                            PyObject *target_offset)
{
    assert(state->active);
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(target_offset) };
    return capi_call_instrumentation(state, codelike, offset, args, 3,
                                     PY_MONITORING_EVENT_JUMP);
}

int
_PyMonitoring_FireBranchEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                              PyObject *target_offset)
{
    assert(state->active);
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(target_offset) };
    return capi_call_instrumentation(state, codelike, offset, args, 3,
                                     PY_MONITORING_EVENT_BRANCH_RIGHT);
}

int
_PyMonitoring_FireBranchRightEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                              PyObject *target_offset)
{
    assert(state->active);
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(target_offset) };
    return capi_call_instrumentation(state, codelike, offset, args, 3,
                                     PY_MONITORING_EVENT_BRANCH_RIGHT);
}

int
_PyMonitoring_FireBranchLeftEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                              PyObject *target_offset)
{
    assert(state->active);
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(target_offset) };
    return capi_call_instrumentation(state, codelike, offset, args, 3,
                                     PY_MONITORING_EVENT_BRANCH_LEFT);
}

int
_PyMonitoring_FireCReturnEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset,
                               PyObject *retval)
{
    assert(state->active);
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(retval) };
    return capi_call_instrumentation(state, codelike, offset, args, 3,
                                     PY_MONITORING_EVENT_C_RETURN);
}

static inline int
exception_event_setup(PyObject **exc, int event) {
    *exc = PyErr_GetRaisedException();
    if (*exc == NULL) {
        PyErr_Format(PyExc_ValueError,
                     "Firing event %d with no exception set",
                     event);
        return -1;
    }
    return 0;
}


static inline int
exception_event_teardown(int err, PyObject *exc) {
    if (err == 0) {
        PyErr_SetRaisedException(exc);
    }
    else {
        assert(PyErr_Occurred());
        Py_XDECREF(exc);
    }
    return err;
}

int
_PyMonitoring_FirePyThrowEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset)
{
    int event = PY_MONITORING_EVENT_PY_THROW;
    assert(state->active);
    PyObject *exc;
    if (exception_event_setup(&exc, event) < 0) {
        return -1;
    }
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(exc) };
    int err = capi_call_instrumentation(state, codelike, offset, args, 3, event);
    return exception_event_teardown(err, exc);
}

int
_PyMonitoring_FireRaiseEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset)
{
    int event = PY_MONITORING_EVENT_RAISE;
    assert(state->active);
    PyObject *exc;
    if (exception_event_setup(&exc, event) < 0) {
        return -1;
    }
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(exc) };
    int err = capi_call_instrumentation(state, codelike, offset, args, 3, event);
    return exception_event_teardown(err, exc);
}

int
_PyMonitoring_FireCRaiseEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset)
{
    int event = PY_MONITORING_EVENT_C_RAISE;
    assert(state->active);
    PyObject *exc;
    if (exception_event_setup(&exc, event) < 0) {
        return -1;
    }
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(exc) };
    int err = capi_call_instrumentation(state, codelike, offset, args, 3, event);
    return exception_event_teardown(err, exc);
}

int
_PyMonitoring_FireReraiseEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset)
{
    int event = PY_MONITORING_EVENT_RERAISE;
    assert(state->active);
    PyObject *exc;
    if (exception_event_setup(&exc, event) < 0) {
        return -1;
    }
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(exc) };
    int err = capi_call_instrumentation(state, codelike, offset, args, 3, event);
    return exception_event_teardown(err, exc);
}

int
_PyMonitoring_FireExceptionHandledEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset)
{
    int event = PY_MONITORING_EVENT_EXCEPTION_HANDLED;
    assert(state->active);
    PyObject *exc;
    if (exception_event_setup(&exc, event) < 0) {
        return -1;
    }
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(exc) };
    int err = capi_call_instrumentation(state, codelike, offset, args, 3, event);
    return exception_event_teardown(err, exc);
}

int
_PyMonitoring_FirePyUnwindEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset)
{
    int event = PY_MONITORING_EVENT_PY_UNWIND;
    assert(state->active);
    PyObject *exc;
    if (exception_event_setup(&exc, event) < 0) {
        return -1;
    }
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(exc) };
    int err = capi_call_instrumentation(state, codelike, offset, args, 3, event);
    return exception_event_teardown(err, exc);
}

int
_PyMonitoring_FireStopIterationEvent(PyMonitoringState *state, PyObject *codelike, int32_t offset, PyObject *value)
{
    int event = PY_MONITORING_EVENT_STOP_ITERATION;
    assert(state->active);
    assert(!PyErr_Occurred());
    PyErr_SetObject(PyExc_StopIteration, value);
    PyObject *exc;
    if (exception_event_setup(&exc, event) < 0) {
        return -1;
    }
    PyValue args[4] = { PyValue_NULL, PyValue_NULL, PyValue_NULL, _borrowed_word(exc) };
    int err = capi_call_instrumentation(state, codelike, offset, args, 3, event);
    Py_DECREF(exc);
    return exception_event_teardown(err, NULL);
}



/* Handle legacy BRANCH event */

typedef struct _PyLegacyBranchEventHandler {
    PyObject_HEAD
    vectorcallfunc vectorcall;
    _Py_vectorcallvaluefunc value_vectorcall;
    PyObject *handler;
    bool right;
    int tool_id;
} _PyLegacyBranchEventHandler;

#define _PyLegacyBranchEventHandler_CAST(op)    ((_PyLegacyBranchEventHandler *)(op))

static void
dealloc_branch_handler(PyObject *op)
{
    _PyLegacyBranchEventHandler *self = _PyLegacyBranchEventHandler_CAST(op);
    Py_CLEAR(self->handler);
    PyObject_Free(self);
}

/* Not a GC type, but the tracing mark must reach the handler. */
static int
traverse_branch_handler(PyObject *op, visitproc visit, void *arg)
{
    Py_VISIT(_PyLegacyBranchEventHandler_CAST(op)->handler);
    return 0;
}

static PyTypeObject _PyLegacyBranchEventHandler_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "sys.monitoring.branch_event_handler",
    sizeof(_PyLegacyBranchEventHandler),
    .tp_dealloc = dealloc_branch_handler,
    .tp_traverse = traverse_branch_handler,
    .tp_vectorcall_offset = offsetof(_PyLegacyBranchEventHandler, vectorcall),
    .tp_value_vectorcall_offset = offsetof(_PyLegacyBranchEventHandler, value_vectorcall),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
        Py_TPFLAGS_HAVE_VECTORCALL | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .tp_call = PyVectorcall_Call,
};


/* The word of the branch that reports byte offset `offset` of co_code: the
 * first word of that instruction that is instrumented or is a branch.  A jump
 * that a fused test and jump word folds has no word of its own: the word that
 * covers it is the last one that starts before it. */
static int
branch_word(PyCodeObject *code, int offset)
{
    int first = _PyCode_OffsetWord(code, offset);
    if ((first == (int)code->_co_exec->nwords ||
         _PyCode_WordOffset(code, first) != offset) && first > 0)
    {
        first--;
    }
    int start = _PyCode_WordOffset(code, first);
    // The last word that starts before the jump may be an operand word
    while (first > 0 && _PyCode_WordOffset(code, first - 1) == start) {
        first--;
    }
    for (int w = first; w < (int)code->_co_exec->nwords &&
                        _PyCode_WordOffset(code, w) == start; w += _PyCode_InstrLength(code, w)) {
        if (word_has_events(code, w) || has_left(base_handler(code, w))) {
            return w;
        }
    }
    return first;
}

static PyValue
branch_handler_vectorcall(
    PyThreadState *tstate, PyObject *op, const PyValue *args,
    size_t nargsf, PyObject *kwnames
) {
    _PyLegacyBranchEventHandler *self = _PyLegacyBranchEventHandler_CAST(op);
    // Find the other instrumented instruction and remove tool
    // The spec (PEP 669) allows spurious events after a DISABLE,
    // so a best effort is good enough.
    assert(PyVectorcall_NARGS(nargsf) >= 3);
    PyObject *code_obj = PyValue_IsObject(PyValue_Borrow(args[0]))
        ? PyValue_AsKnownObjectBorrow(PyValue_Borrow(args[0]))
        : NULL;
    if (code_obj == NULL || !PyCode_Check(code_obj)) {
        PyObject *handler = Py_NewRef(self->handler);
        PyValue res = _PyValue_VectorcallTstate(
            tstate, _borrowed_word(handler), args, nargsf, kwnames);
        _PyObject_DecRefDraining(handler);
        return res;
    }
    PyCodeObject *code = (PyCodeObject *)code_obj;
    /* The interpreter passes an inline int, but PyMonitoring_FireBranch*Event
     * callers can pass any int object. */
    int bc_offset;
    if (PyValue_IsInlineInt(PyValue_Borrow(args[1]))) {
        bc_offset = (int)PyValue_InlineInt64(PyValue_Borrow(args[1]));
    }
    else {
        bc_offset = _PyValue_AsInt(PyValue_Borrow(args[1]));
        if (bc_offset == -1 && PyErr_Occurred()) {
            return PyValue_NULL;
        }
    }
    PyValue disable = _borrowed_word(&_PyInstrumentation_DISABLE);
    if (code->_co_exec == NULL || bc_offset < 0 ||
        bc_offset >= (int)(Py_SIZE(code) * sizeof(_Py_CODEUNIT))) {
        return disable;
    }
    int src_offset = branch_word(code, bc_offset);
    if (src_offset >= (int)code->_co_exec->nwords) {
        return disable;
    }
    if (!(word_has_events(code, src_offset) && code->_co_monitoring != NULL &&
          location_observed(code->_co_monitoring, src_offset))) {
        /* Already disabled */
        return disable;
    }
    bool right = self->right;
    int tool_id = self->tool_id;
    PyObject *handler = Py_NewRef(self->handler);
    PyValue res = _PyValue_VectorcallTstate(
        tstate, _borrowed_word(handler), args, nargsf, kwnames);
    _PyObject_DecRefDraining(handler);
    if (PyValue_IsObject(res) &&
        PyValue_AsKnownObjectBorrow(res) == &_PyInstrumentation_DISABLE) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        _PyEval_StopTheWorld(interp);
        if (code->_co_exec != NULL && code->_co_monitoring != NULL &&
            code->_co_monitoring->tools != NULL)
        {
            int offset = branch_word(code, bc_offset);
            if (offset < (int)code->_co_exec->nwords &&
                is_branch(base_handler(code, offset)) &&
                word_has_events(code, offset))
            {
                // Both branches are events of the jump's own location;
                // `async for` BRANCH_LEFT is on SEND, where is_branch() is
                // false because its other branch is on END_ASYNC_FOR.
                int other_event = right ? PY_MONITORING_EVENT_BRANCH_LEFT
                                        : PY_MONITORING_EVENT_BRANCH_RIGHT;
                bool had = location_has_tools(code, offset);
                remove_tools(code, offset, other_event, 1 << tool_id);
                observation_disabled(code, offset, had);
            }
        }
        _PyEval_StartTheWorld(interp);
    }
    return res;
}

static PyObject *make_branch_handler(int tool_id, PyObject *handler, bool right)
{
    _PyLegacyBranchEventHandler *callback =
        PyObject_NEW(_PyLegacyBranchEventHandler, &_PyLegacyBranchEventHandler_Type);
    if (callback == NULL) {
        return NULL;
    }
    callback->vectorcall = _PyValue_VectorcallThunk;
    callback->value_vectorcall = branch_handler_vectorcall;
    callback->handler = Py_NewRef(handler);
    callback->right = right;
    callback->tool_id = tool_id;
    return (PyObject *)callback;
}

PyObject *
_PyMonitoring_RegisterCallback(int tool_id, int event_id, PyObject *obj)
{
    assert(0 <= tool_id && tool_id < PY_MONITORING_TOOL_IDS);
    assert(0 <= event_id && event_id < _PY_MONITORING_EVENTS);
    PyObject *res;
    if (event_id == PY_MONITORING_EVENT_BRANCH) {
        PyObject *left, *right;
        if (obj == NULL) {
            left = NULL;
            right = NULL;
        }
        else {
            right = make_branch_handler(tool_id, obj, true);
            if (right == NULL) {
                return NULL;
            }
            left = make_branch_handler(tool_id, obj, false);
            if (left == NULL) {
                Py_DECREF(right);
                return NULL;
            }
        }
        PyInterpreterState *interp = _PyInterpreterState_GET();
        _PyEval_StopTheWorld(interp);
        PyObject *old_right = interp->monitoring_callables[tool_id][PY_MONITORING_EVENT_BRANCH_RIGHT];
        interp->monitoring_callables[tool_id][PY_MONITORING_EVENT_BRANCH_RIGHT] = right;
        res = interp->monitoring_callables[tool_id][PY_MONITORING_EVENT_BRANCH_LEFT];
        interp->monitoring_callables[tool_id][PY_MONITORING_EVENT_BRANCH_LEFT] = left;
        _PyEval_StartTheWorld(interp);
        _PyEval_BumpObserverEpoch();
        Py_XDECREF(old_right);
    }
    else {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        _PyEval_StopTheWorld(interp);
        res = interp->monitoring_callables[tool_id][event_id];
        interp->monitoring_callables[tool_id][event_id] = Py_XNewRef(obj);
        _PyEval_StartTheWorld(interp);
        _PyEval_BumpObserverEpoch();
    }
    if (res != NULL && Py_TYPE(res) == &_PyLegacyBranchEventHandler_Type) {
        _PyLegacyBranchEventHandler *wrapper = (_PyLegacyBranchEventHandler *)res;
        res = Py_NewRef(wrapper->handler);
        Py_DECREF(wrapper);
    }
    return res;
}

/* Branch Iterator */

typedef struct {
    PyObject_HEAD
    PyCodeObject *bi_code;
    int32_t bi_offset;
    uint32_t bi_index;
    uint8_t bi_use_facts;
} branchesiterator;

#define branchesiterator_CAST(op)   ((branchesiterator *)(op))

static PyObject *
make_int_triple(int a, int b, int c)
{
    PyObject *obja = PyLong_FromLong(a);
    PyObject *objb = NULL;
    PyObject *objc = NULL;
    if (obja == NULL) {
        goto error;
    }
    objb = PyLong_FromLong(b);
    if (objb == NULL) {
        goto error;
    }
    objc = PyLong_FromLong(c);
    if (objc == NULL) {
        goto error;
    }
    PyObject *array[3] = { obja, objb, objc };
    return _PyTuple_FromArraySteal(array, 3);
error:
    Py_XDECREF(obja);
    Py_XDECREF(objb);
    Py_XDECREF(objc);
    return NULL;
}

/* Derive co_branches() directly from immutable bytecode via _PyBcFacts (or
 * _PyBc_NextBranch for unmonitored code, avoiding any allocation) so IR
 * lowering and dead-block elimination never hide or distort static branches. */
static PyObject *
branchesiter_next(PyObject *op)
{
    branchesiterator *bi = branchesiterator_CAST(op);
    PyCodeObject *code = bi->bi_code;
    if (bi->bi_use_facts) {
        const _PyBcFacts *facts = code_bc_facts(code);
        assert(facts != NULL);
        if (bi->bi_index >= facts->nbranches) {
            return NULL;
        }
        const _PyBcBranch *br = &facts->branches[bi->bi_index++];
        return make_int_triple(_PyBc_ToBytes(br->src),
                               _PyBc_ToBytes(br->left),
                               _PyBc_ToBytes(br->right));
    }
    _PyBcBranch br;
    if (!_PyBc_NextBranch(code, &bi->bi_offset, &br)) {
        return NULL;
    }
    return make_int_triple(_PyBc_ToBytes(br.src),
                           _PyBc_ToBytes(br.left),
                           _PyBc_ToBytes(br.right));
}

static void
branchesiter_dealloc(PyObject *op)
{
    branchesiterator *bi = branchesiterator_CAST(op);
    Py_DECREF(bi->bi_code);
    PyObject_Free(bi);
}

static int
branchesiter_traverse(PyObject *op, visitproc visit, void *arg)
{
    Py_VISIT(branchesiterator_CAST(op)->bi_code);
    return 0;
}

static PyTypeObject _PyBranchesIterator = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "line_iterator",                    /* tp_name */
    sizeof(branchesiterator),           /* tp_basicsize */
    0,                                  /* tp_itemsize */
    /* methods */
    .tp_dealloc = branchesiter_dealloc,
    .tp_traverse = branchesiter_traverse,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = branchesiter_next,
    .tp_free = PyObject_Del,
};

PyObject *
_PyInstrumentation_BranchesIterator(PyCodeObject *code)
{
    branchesiterator *bi = (branchesiterator *)PyType_GenericAlloc(&_PyBranchesIterator, 0);
    if (bi == NULL) {
        return NULL;
    }
    bi->bi_code = (PyCodeObject*)Py_NewRef(code);
    bi->bi_offset = 0;
    bi->bi_index = 0;
    bi->bi_use_facts = code_bc_facts(code) != NULL ? 1 : 0;
    return (PyObject *)bi;
}
