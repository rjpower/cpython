/* The executing copies of code objects, and the decoding of IR words.  See
 * boil/design/06-architecture-v2.md, section 2, and
 * Include/internal/pycore_ir.h.
 *
 * The compiler emits the words (Python/assemble.c).  A code object keeps
 * them, with its feedback table, as it was created; the first call copies
 * them into the executing copy (_PyCode_GetExec()), which specialisation
 * and instrumentation rewrite.  Everything that needs an instruction's
 * oparg, target or generic handler decodes the code object's words, so
 * nothing about an instruction lives only in the executing copy except its
 * current handler and its feedback.
 */

#define NEED_IR_METADATA            // defines _PyIR_Formats, _PyIR_OnlyNames
#include "Python.h"

#include "pycore_backoff.h"         // adaptive_counter_warmup()
#include "pycore_code.h"            // _PyCode_WORDS()
#include "pycore_critical_section.h" // Py_BEGIN_CRITICAL_SECTION()
#include "pycore_interpframe.h"     // _PyFrame_GetCode()
#include "pycore_ir.h"
#include "pycore_opcode_metadata.h" // _PyOpcode_Deopt
#include "pycore_pyatomic_ft_wrappers.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_value.h"

static_assert(sizeof(_PyCodeExec) % sizeof(_PyIRWord) == 0,
              "words must follow the header aligned");
static_assert(sizeof(_PyCodeExec) - offsetof(_PyCodeExec, nlocalsplus) ==
              sizeof(void *) + sizeof(uint32_t),
              "keep the local-count offset relative to executing words");
static_assert(sizeof(_PyFbBlock) % sizeof(_PyIRWord) == 0,
              "entries must follow the feedback header aligned");
static_assert(sizeof(_PyFbHeader) == IR_FB_FIRST_UNIT << IR_FB_UNIT_SHIFT,
              "entry 0 is the header");
static_assert(sizeof(_PyFbUnary) % 8 == 0 && sizeof(_PyFbBinary) % 8 == 0
              && sizeof(_PyFbAttr) % 8 == 0 && sizeof(_PyFbGlobal) % 8 == 0
              && sizeof(_PyFbCall) % 8 == 0,
              "entries are whole units");
static_assert(FB_COUNTER < 16 && FB_CALL < 16, "a kind has 4 bits in co_fbinit");


/* _Py_InitCleanup (Python/specialize.c) runs with self in slot 0 and the
 * result of __init__ in slot 1: EXIT_INIT_CHECK checks slot 1, and
 * RETURN_VALUE returns slot 0. The explicit continuation names the first
 * real word. Both slots are temporaries, and the header precedes the words,
 * as in every executing copy, for IR_IS_LOCAL(). */
static const _PyIRContinuation init_cleanup_continuations[] = {
    _PyIR_CONT_INVALID, _PyIR_CONT_INVALID,
};

_PyIRStaticExec _PyIR_InitCleanup = {
    .exec = {
        .words = _PyIR_InitCleanup.words,
        .primary_continuations = init_cleanup_continuations,
        .nwords = 2,
        .nlocalsplus = 0,
    },
    .words = {
        IR_WORD(EXIT_INIT_CHECK, 1, 0, 0, 0),
        IR_WORD(RETURN_VALUE, 0, 0, 0, 0),
    },
};


/* Decoding */

const _PyIRAccumulatorMode *
_PyIR_AccumulatorMode(uint16_t handler)
{
    if (handler >= IR_NUM_HANDLERS ||
        !(_PyIR_HandlerFlags[handler] & _PyIR_H_DISPATCH))
    {
        return NULL;
    }
    return &_PyIR_AccumulatorModes[handler];
}

uint16_t
_PyIR_AccumulatorHandler(uint16_t ordinary_handler, uint8_t input_role,
                         uint8_t output_edges)
{
    if (_PyIR_AccumulatorMode(ordinary_handler) == NULL ||
        (input_role != _PyIR_ACC_INPUT_NONE && input_role != _PyIR_ACC_INPUT_CARRY &&
         input_role >= 4) ||
        (output_edges & ~(_PyIR_ACC_RESULT | _PyIR_ACC_SEND_YIELDED |
                          _PyIR_ACC_SEND_COMPLETED | _PyIR_ACC_YIELD_RESUME_INPUT |
                          _PyIR_ACC_PRESERVE)))
    {
        return _PyIR_ACC_HANDLER_INVALID;
    }
    for (int handler = 0; handler < IR_NUM_HANDLERS; handler++) {
        const _PyIRAccumulatorMode *mode = _PyIR_AccumulatorMode(handler);
        if (mode != NULL && !(_PyIR_FormatOf(handler)->effects & _PyIR_LEARNED_ONLY) &&
            mode->ordinary == ordinary_handler &&
            mode->input_role == input_role && mode->output_edges == output_edges)
        {
            return handler;
        }
    }
    return _PyIR_ACC_HANDLER_INVALID;
}

uint8_t
_PyIR_PrimaryContinuationEdge(uint16_t handler)
{
    const _PyIRAccumulatorMode *mode = _PyIR_AccumulatorMode(handler);
    return mode == NULL ? 0 : mode->primary_edge;
}

uint16_t
_PyIR_AccumulatorMonitorHandler(uint16_t site_handler, uint8_t monitor_opcode)
{
    if (_PyIR_AccumulatorMode(site_handler) == NULL ||
        (monitor_opcode != INSTRUMENTED_LINE &&
         monitor_opcode != INSTRUMENTED_INSTRUCTION))
    {
        return _PyIR_ACC_HANDLER_INVALID;
    }
    for (uint16_t i = 0; i < _PyIR_AccumulatorMonitorCount; i++) {
        const _PyIRAccumulatorMonitor *row = &_PyIR_AccumulatorMonitors[i];
        if (row->site_handler == site_handler &&
            row->monitor_opcode == monitor_opcode)
        {
            return row->handler;
        }
    }
    return _PyIR_ACC_HANDLER_INVALID;
}

int
_PyIR_EventOpcode(int handler)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->flags & _PyIR_FUSED) {
        return fmt->twin == handler ? INSTRUMENTED_POP_JUMP_IF_FALSE
                                    : POP_JUMP_IF_FALSE;
    }
    return _PyIR_BaseOpcode(handler);
}

int
_PyIR_BaseOpcode(int handler)
{
    if (handler == IR_JUMP) {
        return JUMP_FORWARD;
    }
    if (handler >= IR_FIRST_ONLY_HANDLER) {
        handler = _PyIR_Formats[handler].shadow;
        assert(handler < IR_FIRST_ONLY_HANDLER);
    }
    return _PyOpcode_Deopt[handler];
}

int
_PyIR_CallRoleHandler(int handler, int opcode)
{
    assert(handler >= 0 && handler < IR_NUM_HANDLERS);
    assert(opcode >= 0 && opcode < IR_NUM_HANDLERS);
    unsigned int holes = _PyIR_FormatOf(handler)->call_input_holes;
    if (holes == 0 || opcode >= IR_FIRST_ONLY_HANDLER ||
        (_PyIR_FormatOf(opcode)->flags & _PyIR_TRANSPARENT))
    {
        return opcode;
    }
    assert(opcode >= 0 && opcode < 256);
    assert(holes == _PyIR_CALL_HOLE_SELF ||
           holes == (_PyIR_CALL_HOLE_SELF | _PyIR_CALL_HOLE_KWARGS));
    int row = (holes & _PyIR_CALL_HOLE_KWARGS) != 0;
    int selected = _PyIR_CallRoleHandlers[row][opcode];
    assert(selected != 0);
    return selected;
}

/* The value of the field at loc of word */
static inline uint32_t
read_field(_PyIRWord word, int loc)
{
    switch (loc) {
        case _PyIR_LOC_A:
            return IR_A(word);
        case _PyIR_LOC_B:
            return IR_B(word);
        case _PyIR_LOC_C:
            return IR_C(word);
        case _PyIR_LOC_D:
            return IR_D(word);
        case _PyIR_LOC_CD:
            return IR_CD(word);
        default:
            Py_UNREACHABLE();
    }
}

static inline int
is_binary_op_handler(int handler)
{
    return handler >= _PyIR_BINARY_OP_FIRST
           && handler <= _PyIR_BINARY_OP_FIRST + NB_OPARG_LAST;
}

int
_PyIR_FieldOparg(_PyIRWord word)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (fmt->imm == _PyIR_LOC_NONE) {
        return 0;
    }
    assert(fmt->imm != _PyIR_LOC_FBARG);
    if (fmt->flags & _PyIR_FORWARD) {
        return IR_DS(word);
    }
    return (int)read_field(word, fmt->imm);
}

int
_PyCode_InstrFoldedInputs(PyCodeObject *co, int i)
{
    assert(i >= 0 && i < Py_SIZE(co));
    _PyIRWord word = _PyCode_WORDS(co)[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (fmt->borrow_mask == 0) {
        return 0;
    }
    int n = 0;
    for (int r = 0; r < 4; r++) {
        int k = fmt->roles[r] - _PyIR_ROLE_IN0;
        if (_PyIR_RoleIsInput(fmt->roles[r]) && (fmt->borrow_mask & (1 << k))
            && (int)((word >> (16 + 12 * r)) & IR_FIELD_MAX) < co->co_nlocalsplus)
        {
            n++;
        }
    }
    return n;
}

int
_PyCode_InstrStoredLocal(PyCodeObject *co, int i)
{
    assert(i >= 0 && i < Py_SIZE(co));
    _PyIRWord word = _PyCode_WORDS(co)[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (!(fmt->flags & _PyIR_STORE_DST)) {
        return -1;
    }
    for (int r = 0; r < 4; r++) {
        if (fmt->roles[r] == _PyIR_ROLE_DST) {
            int dst = (int)((word >> (16 + 12 * r)) & IR_FIELD_MAX);
            return dst < co->co_nlocalsplus ? dst : -1;
        }
    }
    return -1;
}

int
_PyCode_FbOrdinal(PyCodeObject *co, uint32_t unit)
{
    return _PyIR_FbFind(_PyCode_FBINIT(co), co->co_nfeedback, unit);
}

uint32_t
_PyCode_FbUnits(PyCodeObject *co)
{
    return co->co_nfeedback ? _PyIR_FBINIT_ARG(_PyCode_FBINIT(co)[0]) : 0;
}

int
_PyCode_InstrDepthBefore(PyCodeObject *co, int i, int *floor)
{
    assert(i >= 0 && i < Py_SIZE(co));
    _PyIRWord word = _PyCode_WORDS(co)[i];
    int nl = co->co_nlocalsplus;
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    int depth = -1;
    int dst = -1;
    int agree = 1;
    int nstack = 0;
    int lowest = INT_MAX;
    int highest = -1;
    *floor = 0;
    for (int r = 0; r < 4; r++) {
        int role = fmt->roles[r];
        int slot = (int)((word >> (16 + 12 * r)) & IR_FIELD_MAX);
        if (role == _PyIR_ROLE_BASE && (fmt->flags & _PyIR_WINDOW)) {
            if (slot >= nl) {
                int extent = _PyIR_Extent(fmt->reads,
                                          _PyCode_InstrOparg(co, i));
                depth = slot - nl + extent;
                *floor = slot - nl;
            }
        }
        else if (_PyIR_RoleIsInput(role) && slot >= nl && slot != IR_NO_DST
                 && !(fmt->flags & _PyIR_WINDOW)) {
            // (A window's sources are its top entries: the extent that its
            // base gives counts them.)
            // The k-th of n inputs lies n-k-1 slots below the top
            int d = slot - nl + fmt->ninputs - (role - _PyIR_ROLE_IN0);
            if (depth >= 0 && d != depth) {
                agree = 0;
            }
            depth = Py_MAX(depth, d);
            nstack++;
            lowest = Py_MIN(lowest, slot - nl);
            highest = Py_MAX(highest, slot - nl);
        }
        else if (role == _PyIR_ROLE_DST && slot >= nl && slot != IR_NO_DST) {
            dst = slot - nl;
        }
    }
    if (!agree) {
        // The inputs are not in stack order: a renamed SWAP leaves the
        // operands of a store the other way round.  With every input in a
        // slot they still fill the top slots, in some order.  Otherwise the
        // depth is not known.
        if (nstack != fmt->ninputs || highest - lowest + 1 != nstack) {
            return _PyCode_DEPTH_UNKNOWN;
        }
        depth = highest + 1;
    }
    if (depth < 0 && dst >= 0 && !(fmt->flags & _PyIR_WINDOW)) {
        // Only folded loads feed the word: its result takes the slot of the
        // first input
        depth = dst + fmt->ninputs;
    }
    if (depth >= 0 && !(fmt->flags & _PyIR_WINDOW)) {
        *floor = depth - fmt->ninputs;
    }
    return depth;
}

int
_PyCode_InstrHoles(PyCodeObject *co, int i, int holes[4])
{
    int floor;
    int named = _PyCode_InstrDepthBefore(co, i, &floor);
    if (named < 0) {
        return 0;
    }
    _PyIRWord word = _PyCode_WORDS(co)[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    int n = 0;
    for (int r = 0; r < 4; r++) {
        int k = fmt->roles[r] - _PyIR_ROLE_IN0;
        if (_PyIR_RoleIsInput(fmt->roles[r]) && (fmt->borrow_mask & (1 << k))
            && (int)((word >> (16 + 12 * r)) & IR_FIELD_MAX) < co->co_nlocalsplus)
        {
            holes[n++] = named - fmt->ninputs + k;
        }
    }
    return n;
}

int
_PyCode_InstrDiscards(PyCodeObject *co, int i)
{
    assert(i >= 0 && i < Py_SIZE(co));
    _PyIRWord word = _PyCode_WORDS(co)[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (!(fmt->flags & _PyIR_DISCARDS)) {
        return 0;
    }
    for (int r = 0; r < 4; r++) {
        if (fmt->roles[r] == _PyIR_ROLE_DST) {
            return (int)((word >> (16 + 12 * r)) & IR_FIELD_MAX) == IR_NO_DST;
        }
    }
    return 0;
}

int
_PyCode_InstrUnpackedLocals(PyCodeObject *co, int i)
{
    assert(i >= 0 && i < Py_SIZE(co));
    _PyIRWord word = _PyCode_WORDS(co)[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (!(fmt->flags & _PyIR_UNPACKS)) {
        return 0;
    }
    for (int r = 0; r < 4; r++) {
        if (fmt->roles[r] == _PyIR_ROLE_DST) {
            int dst = (int)((word >> (16 + 12 * r)) & IR_FIELD_MAX);
            if (dst >= co->co_nlocalsplus) {
                return 0;
            }
            return _PyIR_Extent(fmt->writes, _PyCode_InstrOparg(co, i));
        }
    }
    return 0;
}

int
_PyCode_InstrFbIndex(PyCodeObject *co, int i)
{
    assert(i >= 0 && i < Py_SIZE(co));
    _PyIRWord word = _PyCode_WORDS(co)[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (fmt->fb == _PyIR_LOC_NONE) {
        return -1;
    }
    return (int)read_field(word, fmt->fb);
}

int
_PyCode_InstrOparg(PyCodeObject *co, int i)
{
    assert(i >= 0 && i < Py_SIZE(co));
    _PyIRWord word = _PyCode_WORDS(co)[i];
    int handler = IR_HANDLER(word);
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    switch (fmt->imm) {
        case _PyIR_LOC_NONE:
            return 0;
        case _PyIR_LOC_FBARG: {
            if (is_binary_op_handler(handler)) {
                return handler - _PyIR_BINARY_OP_FIRST;
            }
            // The sites that need the operation have an entry of their own
            int i = _PyCode_FbOrdinal(co, read_field(word, fmt->fb));
            assert(i > 0);
            return (int)_PyIR_FBINIT_ARG(_PyCode_FBINIT(co)[i]);
        }
        default:
            if (fmt->flags & _PyIR_FORWARD) {
                return IR_DS(word);
            }
            return (int)read_field(word, fmt->imm);
    }
}

int
_PyCode_InstrTarget(PyCodeObject *co, int i)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(_PyCode_InstrHandler(co, i));
    if (fmt->flags & _PyIR_JUMPS) {
        return _PyCode_InstrOparg(co, i);
    }
    if (fmt->flags & _PyIR_FORWARD) {
        return i + 1 + _PyCode_InstrOparg(co, i);
    }
    return -1;
}

_PyFbHeader *
_PyIR_InstrFeedback(PyCodeObject *co, const _PyCodeExec *exec,
                    const _PyIRWord *instr)
{
    int fb = _PyCode_InstrFbIndex(co, (int)(instr - exec->words));
    if (fb < 0) {
        return NULL;
    }
    return _PyIR_FbEntry(exec->entries, (uint32_t)fb);
}


int
_PyCode_GenericHandler(PyCodeObject *co, int i)
{
    return _PyCode_InstrHandler(co, i);
}

static int
ordinary_handler_for(int handler, int opcode)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->flags & _PyIR_FUSED) {
        // Instrumentation sees a fused word as a conditional jump
        // (_PyIR_EventOpcode()): it goes back to the word's own handler
        // and goes on to the twin.
        if (opcode == POP_JUMP_IF_FALSE) {
            return handler;
        }
        if (opcode == INSTRUMENTED_POP_JUMP_IF_FALSE) {
            return fmt->twin;
        }
        return opcode;
    }
    if (handler == RETURN_VALUE_EMPTY || handler == INSTRUMENTED_RETURN_VALUE_EMPTY) {
        if (opcode == RETURN_VALUE) {
            return RETURN_VALUE_EMPTY;
        }
        if (opcode == INSTRUMENTED_RETURN_VALUE) {
            return INSTRUMENTED_RETURN_VALUE_EMPTY;
        }
    }
    if (handler == YIELD_DELEGATED || handler == INSTRUMENTED_YIELD_DELEGATED) {
        if (opcode == YIELD_VALUE) {
            return YIELD_DELEGATED;
        }
        if (opcode == INSTRUMENTED_YIELD_VALUE) {
            return INSTRUMENTED_YIELD_DELEGATED;
        }
    }
    if (_PyIR_BaseOpcode(handler) == opcode) {
        return handler;
    }
    return _PyIR_CallRoleHandler(handler, opcode);
}

int
_PyCode_HandlerFor(PyCodeObject *co, int i, int opcode)
{
    int site = _PyCode_InstrHandler(co, i);
    const _PyIRAccumulatorMode *mode = _PyIR_AccumulatorMode(site);
    assert(mode != NULL);
    int target = ordinary_handler_for(mode->ordinary, opcode);
    if (mode->input_role == _PyIR_ACC_INPUT_NONE && mode->output_edges == 0) {
        return target;
    }
    if (opcode == INSTRUMENTED_LINE || opcode == INSTRUMENTED_INSTRUCTION) {
        target = _PyIR_AccumulatorMonitorHandler(site, (uint8_t)opcode);
    }
    else {
        target = _PyIR_AccumulatorHandler(target, mode->input_role,
                                         mode->output_edges);
    }
    /* Same-site instrumentation changes effects, never the payload ABI.
     * Generation closes these finite monitor and event-handler pairs. */
    if (target == _PyIR_ACC_HANDLER_INVALID) {
        Py_FatalError("missing mode-preserving instrumented IR handler");
    }
    return target;
}

int
_PyIR_RealHandler(_PyInterpreterFrame *frame, const _PyIRWord *instr)
{
    int handler = IR_HANDLER(FT_ATOMIC_LOAD_UINT64_RELAXED(*instr));
    if (_PyIR_FormatOf(handler)->flags & _PyIR_TRANSPARENT) {
        handler = _PyCode_InstrHandler(_PyFrame_GetCode(frame),
                                       _PyFrame_InstrOffset(frame, instr));
    }
    return handler;
}

int
_PyIR_OriginalHandler(_PyInterpreterFrame *frame, const _PyIRWord *instr,
                      int opcode)
{
    return _PyCode_HandlerFor(_PyFrame_GetCode(frame),
                              _PyFrame_InstrOffset(frame, instr), opcode);
}


/* The executing copy */

/* Prepared from the admitted immutable image. Adaptive rewriting preserves
 * each source edge's kind, and never reconstructs authority from feedback. */
static int
build_primary_continuations(PyCodeObject *co, _PyIRContinuation *rows)
{
    int nl = co->co_nlocalsplus;
    int limit = nl + co->co_stacksize;
    const _PyIRWord *words = _PyCode_WORDS(co);
    for (Py_ssize_t i = 0; i < Py_SIZE(co); i++) {
        _PyIRWord word = words[i];
        uint16_t handler = (uint16_t)IR_HANDLER(word);
        uint8_t edge = _PyIR_PrimaryContinuationEdge(handler);
        rows[i] = _PyIR_CONT_INVALID;
        if (edge == 0) {
            continue;
        }
        const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
        uint32_t fields[] = {IR_A(word), IR_B(word), IR_C(word), IR_D(word)};
        int home = -1;
        for (int f = 0; f < 4; f++) {
            if (fmt->roles[f] == _PyIR_ROLE_DST) {
                home = (int)fields[f];
            }
        }
        const _PyIRAccumulatorMode *mode = _PyIR_AccumulatorMode(handler);
        if (home < 0 || (home != IR_NO_DST && home >= limit) ||
            (edge != _PyIR_ACC_RESULT && edge != _PyIR_ACC_SEND_COMPLETED &&
             edge != _PyIR_ACC_YIELD_RESUME_INPUT) ||
            (mode->output_edges & edge && (home < nl || home == IR_NO_DST)))
        {
            PyErr_SetString(PyExc_ValueError, "invalid primary continuation");
            return -1;
        }
        rows[i] = mode->output_edges & edge ? _PyIR_ContinuationAccumulator(home)
            : home == IR_NO_DST ? _PyIR_ContinuationDiscard()
            : home < nl ? _PyIR_ContinuationLocal(home)
            : _PyIR_ContinuationVacant(home);
    }
    return 0;
}

static _PyCodeExec *
make_exec(PyCodeObject *co)
{
    Py_ssize_t nwords = Py_SIZE(co);
    int nfb = co->co_nfeedback;
    size_t maximum = Py_MIN(SIZE_MAX, (size_t)PY_SSIZE_T_MAX);
    uint32_t fb_units = nfb ? _PyCode_FbUnits(co) : 0;
    if (nfb && fb_units > (maximum - sizeof(_PyFbBlock)) >> IR_FB_UNIT_SHIFT) {
        PyErr_NoMemory();
        return NULL;
    }
    size_t fb_size = nfb ? sizeof(_PyFbBlock) +
        ((size_t)fb_units << IR_FB_UNIT_SHIFT) : 0;
    if ((uint64_t)nwords > (maximum - sizeof(_PyCodeExec)) /
                           (sizeof(_PyIRWord) + sizeof(_PyIRContinuation))) {
        PyErr_NoMemory();
        return NULL;
    }
    size_t words_size = (size_t)nwords * sizeof(_PyIRWord);
    size_t map_size = (size_t)nwords * sizeof(_PyIRContinuation);
    size_t bytes = sizeof(_PyCodeExec) + words_size + map_size;
    if (fb_size > maximum - bytes) {
        PyErr_NoMemory();
        return NULL;
    }
    bytes += fb_size;
    /* Words and feedback keep their existing alignment. The uint16 map is
     * appended after feedback, so no new padding is needed. */
    _PyCodeExec *exec = _PyMem_NoScanMalloc(bytes);
    if (exec == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    _PyIRWord *words = (_PyIRWord *)(exec + 1);
    _PyIRContinuation *continuations = (_PyIRContinuation *)(
        (char *)words + words_size + fb_size);
    *exec = (_PyCodeExec){
        .words = words,
        .primary_continuations = continuations,
        .nwords = (uint32_t)nwords,
        .nlocalsplus = (uint32_t)co->co_nlocalsplus,
    };
    if (build_primary_continuations(co, continuations) < 0 ||
        _PyCode_BuildSemanticPlan(co, &exec->semantic_plan) < 0) {
        _PyMem_NoScanFree(exec);
        return NULL;
    }
    if (exec->semantic_plan != NULL &&
        (exec->semantic_plan->nsites != 0 || exec->semantic_plan->nphases != 0) &&
        _PyIR_PlanSize(exec->semantic_plan) > maximum - bytes)
    {
        PyMem_Free((void *)exec->semantic_plan);
        _PyMem_NoScanFree(exec);
        PyErr_NoMemory();
        return NULL;
    }
    memcpy(words, _PyCode_WORDS(co), words_size);
    if (fb_size == 0) {
        return exec;
    }
    exec->feedback = (_PyFbBlock *)(words + nwords);
    memset(exec->feedback, 0, fb_size);
    exec->feedback->size = (uint32_t)fb_size;
    exec->entries = (char *)(exec->feedback + 1);
    // The shared entry is a header only and never specialises: its counter
    // never triggers
    _PyFbHeader *shared = _PyIR_FbEntry(exec->entries, 0);
    shared->kind = FB_COUNTER;
    shared->state = FB_OFF;
    shared->counter = initial_unreachable_backoff_counter();
#ifdef Py_GIL_DISABLED
    int enable_counters = 0;
#else
    int enable_counters = ENABLE_SPECIALIZATION
        && _PyInterpreterState_GET()->opt_config.specialization_enabled;
#endif
    _Py_BackoffCounter counter = enable_counters
        ? adaptive_counter_warmup() : initial_unreachable_backoff_counter();
    const uint32_t *fbinit = _PyCode_FBINIT(co);
    for (int i = 1; i < nfb; i++) {
        _PyFbHeader *h = _PyIR_FbEntry(exec->entries,
                                       _PyIR_FBINIT_UNIT(fbinit[i]));
        h->kind = (uint8_t)_PyIR_FBINIT_KIND(fbinit[i]);
        h->counter = counter;
        if (h->kind == FB_BRANCH) {
            h->history = 0x5555;    // alternating taken and not taken
        }
        else {
            h->arg = _PyIR_FBINIT_ARG(fbinit[i]);
        }
    }
    // The entry of a fused word keeps the taken history of its jump, seeded
    // as for a BRANCH entry
    for (Py_ssize_t i = 0; i < nwords; i++) {
        const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(words[i]));
        if (fmt->flags & _PyIR_FUSED) {
            int fb = (int)read_field(words[i], fmt->fb);
            assert(fb >= IR_FB_FIRST_UNIT);
            _PyIR_FbEntry(exec->entries, (uint32_t)fb)->taken = 0x5555;
        }
    }
    return exec;
}

_PyCodeExec *
_PyCode_GetExec(PyCodeObject *co)
{
    _PyCodeExec *exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec);
    if (exec != NULL) {
        return exec;
    }
    Py_BEGIN_CRITICAL_SECTION(co);
    exec = co->_co_exec;
    if (exec == NULL) {
        exec = make_exec(co);
        if (exec != NULL) {
            FT_ATOMIC_STORE_PTR_RELEASE(co->_co_exec, exec);
        }
    }
    Py_END_CRITICAL_SECTION();
    return exec;
}

void
_PyCode_ClearExec(PyCodeObject *co)
{
    /* Only code_dealloc frees the executing copy: a running frame holds a
     * reference to its code object, so frame->ir_words never changes while
     * the frame runs (pyjit/design/register-ir.md 1.10). */
    assert(Py_REFCNT(co) == 0);
    _PyCodeExec *exec = co->_co_exec;
    if (exec == NULL || exec == &_PyIR_InitCleanupExec) {
        return;
    }
    co->_co_exec = NULL;
    if (exec->feedback != NULL) {
        _PyFb_Clear(exec->feedback);
    }
    if (exec->semantic_plan != NULL &&
        (exec->semantic_plan->nsites != 0 || exec->semantic_plan->nphases != 0)) {
        PyMem_Free((void *)exec->semantic_plan);
    }
    _PyMem_NoScanFree(exec);
}

size_t
_PyCode_ExecSizeOf(PyCodeObject *co)
{
    _PyCodeExec *exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec);
    if (exec == NULL || exec == &_PyIR_InitCleanupExec) {
        return 0;
    }
    size_t res = sizeof(_PyCodeExec) + (size_t)exec->nwords *
        (sizeof(_PyIRWord) + sizeof(_PyIRContinuation));
    if (exec->semantic_plan != NULL &&
        (exec->semantic_plan->nsites != 0 || exec->semantic_plan->nphases != 0)) {
        res += _PyIR_PlanSize(exec->semantic_plan);
    }
    _PyFbBlock *feedback = exec->feedback;
    if (feedback != NULL) {
        res += feedback->size;
        if (feedback->npoly) {
            // capacity: npoly rounded up to a power of 2
            size_t capacity = 1;
            while (capacity < feedback->npoly) {
                capacity *= 2;
            }
            res += capacity * sizeof(_PyFbPoly);
        }
    }
    return res;
}

uint8_t
_PyIR_ShadowRetirement(_PyInterpreterFrame *frame, uint8_t reason)
{
    assert(reason <= _PyIR_RETIRE_STAGED_FAILURE);
    if (reason != _PyIR_RETIRE_NORMAL_RETURN || frame->f_executable == NULL ||
        (frame->phase_state & _PyIR_PHASE_ACC_LIVE))
    {
        return _PyIR_SHADOW_UNCOVERED;
    }
    PyCodeObject *co = frame->f_executable;
    _PyCodeExec *exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec);
    if (exec == NULL || exec->semantic_plan == NULL ||
        frame->ir_words != exec->words)
    {
        return _PyIR_SHADOW_UNCOVERED;
    }
    /* Integer bounds/alignment checks precede word decoding. This also
     * excludes static executable images attached to an ordinary code pin. */
    uintptr_t pc = (uintptr_t)frame->instr_ptr;
    uintptr_t start = (uintptr_t)exec->words;
    if (pc < start || pc - start >= (size_t)exec->nwords * sizeof(_PyIRWord) ||
        (pc - start) % sizeof(_PyIRWord))
    {
        return _PyIR_SHADOW_UNCOVERED;
    }
    uint32_t site = (uint32_t)((pc - start) / sizeof(_PyIRWord));
    if (_PyIR_FormatOf(IR_HANDLER(co->co_words[site]))->transfer_kind !=
        _PyIR_TRANSFER_EXIT)
    {
        return _PyIR_SHADOW_UNCOVERED;
    }
    const _PyIRCodePlan *plan = exec->semantic_plan;
    if (!(plan->flags & _PyIR_PLAN_ALL_RETURNS)) {
        uint32_t low = 0, high = plan->nsites;
        while (low < high) {
            uint32_t mid = low + (high - low) / 2;
            if (plan->sites[mid] < site) {
                low = mid + 1;
            }
            else {
                high = mid;
            }
        }
        if (low == plan->nsites || plan->sites[low] != site) {
            return _PyIR_SHADOW_UNCOVERED;
        }
    }
    /* Nullable bindings, including hidden constants, keep their dynamic
     * authority. The first exact scratch shape is empty, so an inline value
     * is a mismatch too; testing mortal counts alone would miss it. */
    for (int home = co->co_nlocalsplus;
         home < _PyFrame_NumSlotsForCodeObject(co); home++)
    {
        if (!PyValue_IsNull(frame->base[home])) {
            return _PyIR_SHADOW_MISMATCH;
        }
    }
    return _PyIR_SHADOW_EXACT;
}

/* Validate a pinned frame image before either an active shape or finite
 * suspension-role reader inspects its immutable instruction. */
static _PyCodeExec *
frame_image_site(_PyInterpreterFrame *frame, const _PyInstr *origin, uint32_t *site)
{
    if (frame->f_executable == NULL) {
        return NULL;
    }
    PyCodeObject *co = frame->f_executable;
    _PyCodeExec *exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec);
    int nl = co->co_nlocalsplus;
    int scratch = Py_MAX(co->co_stacksize, 1);
    if (exec == NULL || frame->base == NULL ||
        frame->ir_words != exec->words || exec->nwords != Py_SIZE(co) ||
        exec->nlocalsplus != nl || nl < 0 || nl > IR_MAX_SLOTS ||
        scratch > IR_MAX_SLOTS - nl || _PyFrame_NumSlotsForCodeObject(co) != nl + scratch)
    {
        return NULL;
    }
    uintptr_t pc = (uintptr_t)origin;
    uintptr_t start = (uintptr_t)exec->words;
    size_t size = (size_t)exec->nwords * sizeof(_PyIRWord);
    if (pc < start || pc - start >= size ||
        (pc - start) % sizeof(_PyIRWord))
    {
        return NULL;
    }
    *site = (uint32_t)((pc - start) / sizeof(_PyIRWord));
    return exec;
}

int
_PyIR_DelegatedReceiverHome(_PyInterpreterFrame *frame)
{
    unsigned int phase = frame->phase_state;
    if (!((phase == _PyIR_PHASE_YIELD_DELEGATED &&
           frame->owner == FRAME_OWNED_BY_GENERATOR) ||
          (phase == (_PyIR_PHASE_CAPTURED | _PyIR_PHASE_YIELD_DELEGATED) &&
           (frame->owner == FRAME_OWNED_BY_GENERATOR ||
            frame->owner == FRAME_OWNED_BY_FRAME_OBJECT))))
    {
        return -1;
    }
    uint32_t continuation;
    _PyCodeExec *exec = frame_image_site(frame, frame->instr_ptr, &continuation);
    if (exec == NULL || continuation == 0) {
        return -1;
    }
    PyCodeObject *co = frame->f_executable;
    _PyIRWord word = co->co_words[continuation - 1];
    int handler = IR_HANDLER(word);
    const _PyIRAccumulatorMode *mode = _PyIR_AccumulatorMode(handler);
    if (mode == NULL) {
        return -1;
    }
    handler = mode->ordinary;
    if (handler != YIELD_DELEGATED && handler != INSTRUMENTED_YIELD_DELEGATED) {
        return -1;
    }
    int dst = (int)IR_A(word), outgoing = (int)IR_B(word), receiver = (int)IR_D(word);
    _PyIRContinuation recipient = frame->return_slot;
    if (!_PyIR_ContinuationValid(recipient) ||
        (_PyIR_ContinuationKind(recipient) != _PyIR_CONT_VACANT_HOME &&
         _PyIR_ContinuationKind(recipient) != _PyIR_CONT_ACC) ||
        ((_PyIR_ContinuationKind(recipient) == _PyIR_CONT_ACC) !=
         ((mode->output_edges & _PyIR_ACC_YIELD_RESUME_INPUT) != 0)) ||
        dst != _PyIR_ContinuationIndex(recipient) ||
        outgoing < co->co_nlocalsplus || outgoing >= _PyFrame_NumSlotsForCodeObject(co) ||
        receiver < co->co_nlocalsplus ||
        receiver >= _PyFrame_NumSlotsForCodeObject(co) ||
        receiver == dst || receiver == outgoing)
    {
        return -1;
    }
    return receiver;
}

static _PyIRHomeAuthority
plan_home_view(_PyInterpreterFrame *frame, _PyCodeExec *exec, uint32_t site,
               uint8_t selector_class, uint8_t phase, _PyIRHomeView *out)
{
    if (exec == NULL || exec->semantic_plan == NULL) {
        return _PyIR_HOME_NONE;
    }
    PyCodeObject *co = frame->f_executable;
    int nl = co->co_nlocalsplus;
    int scratch = Py_MAX(co->co_stacksize, 1);
    const _PyIRCodePlan *plan = exec->semantic_plan;
    const _PyIRPhaseSite *sites = _PyIR_PlanPhases(plan);
    uint32_t low = 0, high = plan->nphases;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (sites[mid].site < site ||
            (sites[mid].site == site &&
             (sites[mid].selector_class < selector_class ||
              (sites[mid].selector_class == selector_class && sites[mid].phase < phase)))) {
            low = mid + 1;
        }
        else {
            high = mid;
        }
    }
    if (low == plan->nphases || sites[low].site != site ||
        sites[low].selector_class != selector_class || sites[low].phase != phase) {
        return _PyIR_HOME_NONE;
    }
    const _PyIRPhaseSite *row = sites + low;
    if (row->authority != _PyIR_HOME_SHADOW_CANDIDATE &&
        row->authority != _PyIR_HOME_MUST_READABLE)
    {
        return _PyIR_HOME_NONE;
    }
    /* The immutable builder validates and orders ranges once. Readers borrow
     * this geometry; they do not construct a second decoder or revalidate it. */
    assert(row->first <= plan->nranges && row->count <= plan->nranges - row->first);
    const _PyIRPhaseRange *ranges = _PyIR_PlanRanges(plan) + row->first;
    *out = (_PyIRHomeView){
        .nbindings = (uint16_t)nl,
        .scratch_limit = (uint16_t)scratch,
        .nranges = row->count,
        .ranges = ranges,
    };
    return (_PyIRHomeAuthority)row->authority;
}

_PyIRHomeAuthority
_PyIR_GetFrameHomeView(_PyInterpreterFrame *frame, _PyIRHomeView *out)
{
    unsigned int published = frame->phase_state;
    if (!(published & _PyIR_PHASE_PUBLISHED) ||
        (published & ~(255u | _PyIR_PHASE_PUBLISHED | _PyIR_PHASE_STATUS_MASK)) ||
        (published >> _PyIR_PHASE_STATUS_SHIFT) == 3)
    {
        return _PyIR_HOME_NONE;
    }
    uint32_t site;
    _PyCodeExec *exec = frame_image_site(frame, frame->instr_ptr, &site);
    return exec == NULL ? _PyIR_HOME_NONE : plan_home_view(
        frame, exec, site, _PyIR_SELECTOR_ACTIVE, (uint8_t)published, out);
}

_PyIRHomeAuthority
_PyIR_GetErrorHomeView(_PyInterpreterFrame *frame, const _PyInstr *origin,
                       uint8_t checkpoint, _PyIRHomeView *out)
{
    if (checkpoint == 0 || (frame->phase_state & _PyIR_PHASE_ACC_LIVE)) {
        return _PyIR_HOME_NONE;
    }
    uint32_t site;
    _PyCodeExec *exec = frame_image_site(frame, origin, &site);
    return exec == NULL ? _PyIR_HOME_NONE : plan_home_view(
        frame, exec, site, _PyIR_SELECTOR_ERROR, checkpoint, out);
}

uint8_t
_PyIR_ShadowFramePhase(_PyInterpreterFrame *frame)
{
    _PyIRHomeView view;
    _PyIRHomeAuthority authority = _PyIR_GetFrameHomeView(frame, &view);
    if (authority == _PyIR_HOME_NONE) {
        return _PyIR_SHADOW_UNCOVERED;
    }
    const _PyIRPhaseRange *ranges = view.ranges;
    uint32_t range = 0;
    for (int bit = 0; bit < view.scratch_limit; bit++) {
        while (range < view.nranges && ranges[range].end <= bit) {
            range++;
        }
        PyValue value = frame->base[view.nbindings + bit];
        if (range == view.nranges || ranges[range].begin > bit) {
            if (!PyValue_IsNull(value)) {
                return _PyIR_SHADOW_MISMATCH;
            }
        }
        else if (PyValue_IsNull(value)) {
            if (!(ranges[range].flags & _PyIR_PHASE_RANGE_NULLABLE)) {
                return _PyIR_SHADOW_MISMATCH;
            }
        }
        else if (!_PyValue_IsHome(value)) {
            return _PyIR_SHADOW_MISMATCH;
        }
    }
    return _PyIR_SHADOW_EXACT;
}
