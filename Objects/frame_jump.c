/* The register-IR analysis behind a debugger jump (f_lineno assignment).
 * frame_lineno_set_impl in frameobject.c selects the target line and calls
 * the _PyFrameJump_* entry points declared in pycore_frame_jump.h. */

#include "Python.h"
#include "pycore_cell.h"          // _PyCell_GetValue()
#include "pycore_ceval.h"         // _PyEval_SetOpcodeTrace()
#include "pycore_code.h"          // CO_FAST_LOCAL
#include "pycore_dict.h"          // _PyDict_LoadBuiltinsFromGlobals()
#include "pycore_descrobject.h"   // _Py_VALUE_GETTER()
#include "pycore_frame.h"         // PyFrameObject
#include "pycore_frame_jump.h"    // _PyFrameJump_Plan()
#include "pycore_function.h"      // _PyFunction_FromConstructor()
#include "pycore_genobject.h"     // _PyGen_GetGeneratorFromFrame()
#include "pycore_interpframe.h"   // _PyFrame_GetLocalsArray()
#include "pycore_ir_source.h"
#include "pycore_ir_outcomes.h"
#include "pycore_rop_metadata.h"   // ROP_HANDLER_SaveLocal_Take
#include "pycore_ir_exception.h"
#include "pycore_list.h"          // _PyList_AppendTakeRef()
#include "pycore_long_value.h"    // _PyValue_AsLongAndOverflow()
#include "pycore_modsupport.h"    // _PyArg_CheckPositional()
#include "pycore_object.h"        // _PyObject_GC_UNTRACK()
#include "pycore_opcode_utils.h"
#include "pycore_opcode_metadata.h" // _PyOpcode_Caches
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_UINT64_RELAXED()
#include "pycore_setobject.h"     // PySet_AddValue()
#include "pycore_tstate.h"
#include "pycore_tuple.h"         // _PyTuple_FromPair
#include "pycore_unicodeobject.h" // _PyUnicode_Equal()
#include "pycore_value_ops.h"     // _PyValue_GetItem()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_weakref.h"       // FT_CLEAR_WEAKREFS()
#include "frameobject.h"          // PyFrameLocalsProxyObject
#include "opcode.h"               // EXTENDED_ARG

/* The word is an operator whose dunder runs in a frame of its own, which is
 * pushed above the caller's frame and writes no home of the caller before
 * the completion (the family's declared exit `enter`) */
static bool
register_operator_frame(_PyIRWord word)
{
    int family = _PyIR_HandlerFamily[IR_HANDLER(word)];
    return family == IR_FAMILY_Add || family == IR_FAMILY_Binary;
}

/* Physical successors retain trailing Jump.Trailing words as real instructions. */
static void
register_resume_successors(PyCodeObject *code, int i, int next[2])
{
    _PyIRWord word = _PyCode_IRWords(code)[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    // A call head takes its operand words with it
    next[0] = i + _PyIR_WordLength(word);
    next[1] = -1;
    if ((fmt->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) &&
        !(fmt->flags & _PyIR_NAMES_TARGET))
    {
        next[1] = fmt->flags & _PyIR_FORWARD
            ? i + 1 + _PyIR_FormatDistance(fmt, word) : (int)IR_CD(word);
    }
    // The word has no fall-through edge: a jump that always goes, or an exit
    if (!(fmt->normal & 1)) {
        next[0] = -1;
    }
}

void
_PyFrameJump_PlanClear(_PyFrameJumpPlan *plan)
{
    PyMem_Free(plan->preserve);
    PyMem_Free(plan->restores);
    memset(plan, 0, sizeof(*plan));
}

bool
_PyFrameJump_PlanRestoresLocal(const _PyFrameJumpPlan *plan, int local)
{
    for (int i = 0; i < plan->nrestores; i++) {
        if (plan->restores[i].local == local) {
            return true;
        }
    }
    return false;
}

static bool
register_committed_scope(_PyInterpreterFrame *frame,
                         const _PyIRObserverSpec *scope)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    uintptr_t first = (uintptr_t)frame->ir_words;
    uintptr_t site = (uintptr_t)scope->site;
    size_t size = (size_t)_PyCode_IRSize(code) * sizeof(_PyIRWord);
    if (scope->phase != _PY_IR_OBSERVER_POST_COMMITTED ||
        scope->edge < 0 || scope->edge > 1 || site < first ||
        site - first >= size || (site - first) % sizeof(_PyIRWord))
    {
        return false;
    }
    int pc = (int)((site - first) / sizeof(_PyIRWord));
    _PyIRWord word = _PyCode_IRWords(code)[pc];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    _PyIRObservedHomes homes;
    if ((fmt->effects & (_PyIR_PUSHES_FRAME | _PyIR_SUSPENDS)) ||
        !_PyIR_ObservedHomes(word, scope->edge, _PyCode_IRFixed(code),
                            code->co_framesize - FRAME_SPECIALS_SIZE, &homes))
    {
        return false;
    }
    int successors[2];
    register_resume_successors(code, pc, successors);
    int next = successors[scope->edge];
    return next >= 0 && next < _PyCode_IRSize(code) &&
           scope->next == _PyFrame_InstrAt(frame, next);
}

/* The common committed-scope proof has already checked the physical edge. */
static bool
register_neutral_jump_word(_PyIRWord word)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (!_PyIR_Committed(word, _PyIR_EDGE_TAKEN) ||
        !(fmt->flags & (_PyIR_JUMPS | _PyIR_FORWARD)) ||
        !(fmt->flags & _PyIR_JUMP_ALWAYS) ||
        (fmt->effects & (_PyIR_PUSHES_FRAME | _PyIR_SUSPENDS)))
    {
        return false;
    }
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] != _PyIR_ROLE_NONE &&
            fmt->roles[f] != _PyIR_ROLE_IMM && fmt->roles[f] != _PyIR_ROLE_FB)
        {
            return false;
        }
    }
    return true;
}

/* Capture one proved stopped phase; bind its rows after analysis. Raw event
 * bits alone authorize neither a PRE view nor a committed edge. */
_PyFrameJumpStoppedState
_PyFrameJump_StoppedState(PyFrameObject *self, int current, int what_event,
                       _PyInterpreterFrame *observed)
{
    _PyFrameJumpStoppedState phase = {.kind = _PY_FRAME_JUMP_OTHER, .pc = current};
    _PyInterpreterFrame *frame = self->f_frame;
    _PyIRObserverSpec context;
    if (!_PyEval_GetObserverContext(PyThreadState_GET(), frame, what_event, &context)) {
        return phase;
    }
    bool committed = register_committed_scope(frame, &context);
    bool neutral_jump = false;
    if (committed && context.event == PY_MONITORING_EVENT_JUMP &&
        context.edge == _PyIR_EDGE_TAKEN)
    {
        int pc = _PyFrame_InstrOffset(frame, context.site);
        PyCodeObject *code = _PyFrame_GetCode(frame);
        neutral_jump = register_neutral_jump_word(_PyCode_IRWords(code)[pc]);
    }
    bool original_pre = context.phase == _PY_IR_OBSERVER_PRE_WORD &&
                        context.site == frame->instr_ptr &&
                        context.generation == self->f_lineno_generation;
    /* A completed setter publishes a fresh PRE landing before its closes.
     * The enclosing LINE/source adapter already honors generation changes;
     * its old input/output facts are no longer authority for this landing. */
    bool committed_pre = context.generation != self->f_lineno_generation &&
                         (context.phase == _PY_IR_OBSERVER_PRE_WORD ||
                          context.phase == _PY_IR_OBSERVER_SOURCE_POST ||
                          committed) &&
                         frame->instr_ptr == frame->return_pc;
    bool line_phase = what_event == PY_MONITORING_EVENT_LINE &&
                      (original_pre || committed_pre);
    bool fresh_committed_landing = committed && committed_pre;
    bool source_pre = self->f_source_event >= 0 &&
                      self->f_source_event_error < 0 &&
                      what_event == PY_MONITORING_EVENT_LINE &&
                      observed == frame &&
                      context.phase == _PY_IR_OBSERVER_SOURCE_POST &&
                      context.generation == self->f_lineno_generation &&
                      current >= 0 && current < _PyCode_IRSize(_PyFrame_GetCode(frame));
    if (source_pre ||
        ((line_phase || fresh_committed_landing) && observed == frame &&
         self->f_source_event < 0 && self->f_source_event_error < 0 &&
         current >= 0 && current < _PyCode_IRSize(_PyFrame_GetCode(frame)) &&
         frame->instr_ptr == _PyFrame_InstrAt(frame, current) &&
         (committed_pre ||
          (_PyFrame_Observed(frame, frame->instr_ptr) & _PyIR_OBSERVE_LINE))))
    {
        phase.kind = _PY_FRAME_JUMP_PRE_WORD;
    }
    else if (neutral_jump && what_event == PY_MONITORING_EVENT_JUMP &&
             observed == frame &&
             self->f_source_event < 0 && self->f_source_event_error < 0 &&
             context.generation == self->f_lineno_generation &&
             frame->instr_ptr == context.site && frame->return_pc == context.next &&
             current >= 0 && current < _PyCode_IRSize(_PyFrame_GetCode(frame)) &&
             context.site == _PyFrame_InstrAt(frame, current))
    {
        phase.kind = _PY_FRAME_JUMP_COMMITTED_NEUTRAL;
    }
    else if (committed && observed == frame  &&
             self->f_source_event < 0 &&
             self->f_source_event_error < 0 &&
             context.generation == self->f_lineno_generation &&
             frame->instr_ptr == context.site && frame->return_pc == context.next &&
             current >= 0 && current < _PyCode_IRSize(_PyFrame_GetCode(frame)) &&
             context.site == _PyFrame_InstrAt(frame, current))
    {
        phase.kind = _PY_FRAME_JUMP_COMMITTED;
        phase.scope = context;
    }
    return phase;
}

void
_PyFrameJump_AnalysisClear(_PyFrameJumpAnalysis *analysis)
{
    PyMem_Free(analysis->safe);
    PyMem_Free(analysis->required);
    PyMem_Free(analysis->null_states);
    PyMem_Free(analysis->handlers);
    PyMem_Free(analysis->context);
    PyMem_Free(analysis->origins);
    PyMem_Free(analysis->parents);
    PyMem_Free(analysis->save_tops);
    PyMem_Free(analysis->save_parents);
    PyMem_Free(analysis->save_columns);
    PyMem_Free(analysis->save_acyclic);
    PyMem_Free(analysis->edge_heads);
    PyMem_Free(analysis->reverse_heads);
    PyMem_Free(analysis->edges);
    PyMem_Free(analysis->source_heads);
    PyMem_Free(analysis->source_next);
    PyMem_Free(analysis->source_events);
    PyMem_Free(analysis->stopped_row);
    memset(analysis, 0, sizeof(*analysis));
}

static int
register_resume_handlers(PyCodeObject *code, _PyFrameJumpAnalysis *analysis)
{
    _PyIRSemanticMap semantic = _PyIRSemantic_Stored(code);
    const unsigned char *cursor = semantic.exceptions;
    const unsigned char *end = cursor + semantic.exceptions_size;
    if (!_PyIR_ExceptionTableValid(_PyCode_IR(code), cursor, end, analysis->n,
                                   analysis->nl, analysis->nl + analysis->nt))
    {
        PyErr_SetString(PyExc_ValueError, "jump requires a canonical exception table");
        return -1;
    }
    analysis->handlers = PyMem_Calloc((size_t)Py_MAX(analysis->n, 1),
                                      sizeof(*analysis->handlers));
    if (analysis->handlers == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (int i = 0; i < analysis->n; i++) {
        analysis->handlers[i].target = -1;
    }
    while (cursor < end) {
        _PyIRExceptionEntry entry;
        if (_PyIR_ExceptionNext(&cursor, end, &entry) < 0) {
            Py_FatalError("validated debugger exception table changed");
        }
        for (int i = entry.start; i < entry.end; i++) {
            analysis->handlers[i] = entry;
        }
    }
    return 0;
}

static void
register_resume_add_edge(_PyFrameJumpAnalysis *analysis, int from, int to,
                         int floor, int phase, int recipe)
{
    int index = analysis->nedges++;
    analysis->edges[index] = (_PyFrameJumpEdge){from, to,
        analysis->edge_heads[from], analysis->reverse_heads[to], floor, phase,
        recipe};
    analysis->edge_heads[from] = analysis->reverse_heads[to] = index;
}

/* Decode and index immutable recovery records once per request. Both forward
 * ownership and reverse survival walks use the same sparse physical graph. */
static int
register_resume_graph(PyCodeObject *code, _PyFrameJumpAnalysis *analysis)
{
    _PyIRSemanticMap source = _PyIRSemantic_Stored(code);
    size_t n = (size_t)Py_MAX(analysis->n, 1);
    size_t r = (size_t)source.nrecords;
    size_t budget = 16 * 1024 * 1024;
    if (n > budget / (3 * sizeof(_PyFrameJumpEdge) + 3 * sizeof(int)) ||
        r > budget / (sizeof(_PyFrameJumpEdge) + sizeof(_PyIRRecoveryEvent) + sizeof(int)) ||
        source.nrecords > INT_MAX)
    {
        PyErr_SetString(PyExc_ValueError, "debugger context graph is too large");
        return -1;
    }
    analysis->edge_heads = PyMem_New(int, n);
    analysis->reverse_heads = PyMem_New(int, n);
    analysis->source_heads = PyMem_New(int, n);
    analysis->edges = PyMem_New(_PyFrameJumpEdge, 3 * n + r);
    analysis->source_next = PyMem_New(int, Py_MAX(r, (size_t)1));
    analysis->source_events = PyMem_New(_PyIRRecoveryEvent, Py_MAX(r, (size_t)1));
    if (analysis->edge_heads == NULL || analysis->reverse_heads == NULL ||
        analysis->source_heads == NULL || analysis->edges == NULL ||
        analysis->source_next == NULL || analysis->source_events == NULL)
    {
        PyErr_NoMemory();
        return -1;
    }
    analysis->nsource = source.nrecords;
    for (int i = 0; i < analysis->n; i++) {
        analysis->edge_heads[i] = analysis->reverse_heads[i] = analysis->source_heads[i] = -1;
    }
    // The operand words of a call have no edges: nothing reaches or leaves them
    for (int i = 0; i < analysis->n; i += _PyIR_WordLength(_PyCode_IRWords(code)[i])) {
        int next[2];
        register_resume_successors(code, i, next);
        for (int k = 0; k < 2; k++) {
            if (next[k] >= 0 && next[k] < analysis->n) {
                register_resume_add_edge(analysis, i, next[k], -1, k, 0);
            }
        }
        _PyIRExceptionEntry handler = analysis->handlers[i];
        if (handler.target >= 0) {
            register_resume_add_edge(analysis, i, handler.target,
                                     handler.slot - handler.lasti, -1,
                                     handler.recipe);
        }
    }
    for (uint32_t j = 0; j < source.nrecords; j++) {
        _PyIRRecoveryEvent *event = &analysis->source_events[j];
        _PyIRSemantic_Event(&source, j, event);
        analysis->source_next[j] = analysis->source_heads[event->from];
        analysis->source_heads[event->from] = (int)j;
        if (event->handler >= 0) {
            register_resume_add_edge(analysis, event->from, event->handler,
                                     event->exc_slot - event->lasti, event->edge,
                                     event->recipe);
        }
    }
    return 0;
}

/* The source home of the value that recipe puts in home, or home */
static int
register_recipe_source(const int32_t *recipe, int home)
{
    for (int q = 0; recipe != NULL && q < recipe[0]; q++) {
        if (recipe[2 + 2 * q] == home) {
            return recipe[1 + 2 * q];
        }
    }
    return home;
}

/* A recipe writes its homes */
static void
register_recipe_writes(PyCodeObject *code, int index, int nl,
                       unsigned char *null_home)
{
    const int32_t *recipe = _PyIR_Recipe(_PyCode_IR(code), index);
    for (int q = 0; recipe != NULL && q < recipe[0]; q++) {
        null_home[recipe[2 + 2 * q] - nl] = 0;
    }
}

/* Exception and lasti are supplied by unwind. Only preserved-prefix inputs
 * are requirements on the failing instruction's pre-success state; the
 * recipe of the edge moves some of them from elsewhere. */
static void
register_resume_error_needs(_PyFrameJumpAnalysis *analysis, const uint64_t *live,
                             uint64_t *work,
                             int target, int slot, int lasti,
                             const int32_t *recipe)
{
    if (target < 0) {
        return;
    }
    int prefix = slot - lasti - analysis->nl;
    const uint64_t *needed = live + (size_t)target * analysis->stride;
    for (int j = 0; j < prefix; j++) {
        if (needed[j / 64] & ((uint64_t)1 << (j % 64))) {
            int from = register_recipe_source(recipe, analysis->nl + j) - analysis->nl;
            work[from / 64] |= (uint64_t)1 << (from % 64);
        }
    }
}

enum {
    REGISTER_REQUIRE_ALL,
    REGISTER_REQUIRE_VALUE,
    REGISTER_REQUIRE_NULL_ONLY,
    REGISTER_REQUIRE_COUNT,
};

/* These are physical NULL facts, not owner identities. Only ordinary entry
 * initializes this analysis; resumed and child-overlap entries cannot borrow
 * that initialization. A successful transport always reads the old row. */
static int
register_resume_null_states(PyCodeObject *code, _PyFrameJumpAnalysis *analysis)
{
    int n = analysis->n, nt = analysis->nt, nl = analysis->nl;
    size_t stride = analysis->stride;
    if (n == 0) {
        return 0;
    }
    size_t budget = 16 * 1024 * 1024;
    /* Include the three requirement lanes and temporary work/queue storage. */
    if (stride > budget / (6 * sizeof(uint64_t))) {
        PyErr_SetString(PyExc_ValueError, "register resume analysis is too large");
        return -1;
    }
    size_t row_bytes = stride * sizeof(uint64_t);
    size_t node_bytes = (REGISTER_REQUIRE_COUNT + 1) * row_bytes + sizeof(int) + 2;
    if ((size_t)n > (budget - 6 * row_bytes) / node_bytes) {
        PyErr_SetString(PyExc_ValueError, "register resume analysis is too large");
        return -1;
    }
    analysis->null_states = PyMem_Calloc((size_t)n * stride, sizeof(uint64_t));
    uint64_t *work = PyMem_Calloc(stride, sizeof(uint64_t));
    int *queue = PyMem_New(int, n);
    unsigned char *reached = PyMem_Calloc((size_t)n, 1);
    unsigned char *queued = PyMem_Calloc((size_t)n, 1);
    if (analysis->null_states == NULL || work == NULL || queue == NULL ||
        reached == NULL || queued == NULL)
    {
        PyMem_Free(work); PyMem_Free(queue);
        PyMem_Free(reached); PyMem_Free(queued);
        PyErr_NoMemory();
        return -1;
    }
    uint64_t *entry = analysis->null_states;
    for (int j = 0; j < nt; j++) {
        entry[j / 64] |= (uint64_t)1 << (j % 64);
    }
    int head = 0, tail = 1 % n, count = 1;
    queue[0] = 0;
    reached[0] = queued[0] = 1;
    while (count) {
        int pc = queue[head];
        head = (head + 1) % n;
        count--;
        queued[pc] = 0;
        const uint64_t *before = analysis->null_states + (size_t)pc * stride;
        for (int e = analysis->edge_heads[pc]; e >= 0;
             e = analysis->edges[e].next)
        {
            _PyFrameJumpEdge edge = analysis->edges[e];
            memset(work, 0, stride * sizeof(uint64_t));
            /* Forget facts on source errors. This does not presume inline
             * callback publication. Handler edges are below. */
            if (edge.floor < 0 && edge.phase >= 0) {
                for (int j = 0; j < nt; j++) {
                    _PyIRPhysicalTransfer transfer = _PyIR_NormalPhysicalTransfer(
                        &_PyCode_IRWords(code)[pc], edge.phase, nl + j, nl, nl + nt);
                    bool is_null = transfer.kind == _PyIR_PHYSICAL_SET_NULL;
                    int source = transfer.kind == _PyIR_PHYSICAL_TRANSPORT
                        ? transfer.source - nl : j;
                    if ((transfer.kind == _PyIR_PHYSICAL_PRESERVE ||
                         transfer.kind == _PyIR_PHYSICAL_TRANSPORT) &&
                        source >= 0 && source < nt)
                    {
                        is_null = (before[source / 64] >> (source % 64)) & 1;
                    }
                    if (is_null) {
                        work[j / 64] |= (uint64_t)1 << (j % 64);
                    }
                }
            }
            else if (edge.phase < 0) {
                /* Unwinding applies the recipe, clears every home from the
                 * floor up and then writes lasti and the exception. Below the
                 * floor, only homes the failing word leaves alone on every
                 * normal edge keep their facts. */
                const int32_t *recipe = _PyIR_Recipe(_PyCode_IR(code), edge.recipe);
                /* The floor holds lasti or the exception, the home above it
                 * the exception or NULL. */
                _PyIRExceptionEntry handler = analysis->handlers[pc];
                int exc_slot = handler.target == edge.to &&
                    handler.slot - handler.lasti == edge.floor
                    ? handler.slot : edge.floor + 1;
                for (int j = 0; j < nt; j++) {
                    int home = nl + j;
                    bool is_null;
                    if (home >= edge.floor) {
                        is_null = home > exc_slot;
                    }
                    else {
                        bool moved = false;
                        for (int q = 0; recipe != NULL && q < recipe[0]; q++) {
                            moved |= recipe[1 + 2 * q] == home || recipe[2 + 2 * q] == home;
                        }
                        is_null = !moved &&
                            _PyIR_NormalPhysicalTransfer(&_PyCode_IRWords(code)[pc], -1,
                                                         home, nl, nl + nt).kind ==
                                _PyIR_PHYSICAL_PRESERVE &&
                            ((before[j / 64] >> (j % 64)) & 1);
                    }
                    if (is_null) {
                        work[j / 64] |= (uint64_t)1 << (j % 64);
                    }
                }
            }
            uint64_t *after = analysis->null_states + (size_t)edge.to * stride;
            bool changed = !reached[edge.to];
            for (size_t j = 0; j < stride; j++) {
                uint64_t value = reached[edge.to] ? after[j] & work[j] : work[j];
                changed |= value != after[j];
                after[j] = value;
            }
            reached[edge.to] = 1;
            if (changed && !queued[edge.to]) {
                queue[tail] = edge.to;
                tail = (tail + 1) % n;
                count++;
                queued[edge.to] = 1;
            }
        }
    }
    PyMem_Free(work); PyMem_Free(queue);
    PyMem_Free(reached); PyMem_Free(queued);
    return 0;
}

/* Map both demand kinds through the same simultaneous physical transport.
 * UNKNOWN is not an owner definition and cannot discharge a demand. */
static void
register_resume_transport_needs(const _PyIRWord *word, int outcome, int lane,
                               _PyFrameJumpAnalysis *analysis,
                               uint64_t *needs, uint64_t *mapped)
{
    int nl = analysis->nl, nt = analysis->nt;
    memcpy(mapped, needs, analysis->stride * sizeof(uint64_t));
    for (int j = 0; j < nt; j++) {
        _PyIRPhysicalTransfer transfer = _PyIR_NormalPhysicalTransfer(
            word, outcome, nl + j, nl, nl + nt);
        if ((lane == REGISTER_REQUIRE_NULL_ONLY &&
             transfer.kind == _PyIR_PHYSICAL_SET_NULL) ||
            transfer.kind == _PyIR_PHYSICAL_TRANSPORT)
        {
            mapped[j / 64] &= ~((uint64_t)1 << (j % 64));
        }
    }
    for (int j = 0; j < nt; j++) {
        if (!(needs[j / 64] & ((uint64_t)1 << (j % 64)))) {
            continue;
        }
        _PyIRPhysicalTransfer transfer = _PyIR_NormalPhysicalTransfer(
            word, outcome, nl + j, nl, nl + nt);
        int source = transfer.source - nl;
        if (transfer.kind == _PyIR_PHYSICAL_TRANSPORT && source >= 0 && source < nt) {
            mapped[source / 64] |= (uint64_t)1 << (source % 64);
        }
    }
    memcpy(needs, mapped, analysis->stride * sizeof(uint64_t));
}

/* Debugger redirection must use the executable register contract. A slot
 * containing an unrelated value is not a reconstruction of a missing input.
 * The strict lane omits NULL inputs only under the whole-code invariant.
 * Optional lanes retain pathwise NULL expectations for the bounded PRE Plan. */
static unsigned char *
register_resume_liveness(_PyInterpreterFrame *frame,
                          _PyFrameJumpAnalysis *analysis)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int n = (int)_PyCode_IRSize(code), nl = _PyCode_IRFixed(code);
    int nt = code->co_framesize - FRAME_SPECIALS_SIZE - nl;
    int nb = (nt + 63) / 64;
    size_t stride = (size_t)Py_MAX(nb, 1);
    if (stride > (16 * 1024 * 1024) / sizeof(uint64_t) ||
        (size_t)n > (16 * 1024 * 1024) / (stride * sizeof(uint64_t))) {
        PyErr_SetString(PyExc_ValueError, "register resume analysis is too large");
        return NULL;
    }
    int lanes = analysis->null_states != NULL ? REGISTER_REQUIRE_COUNT : 1;
    size_t rows = (size_t)Py_MAX(n, 1) * stride;
    uint64_t *live = PyMem_Calloc(rows * lanes, sizeof(uint64_t));
    uint64_t *work = PyMem_Calloc(stride, sizeof(uint64_t));
    uint64_t *edge = PyMem_Calloc(stride, sizeof(uint64_t));
    uint64_t *mapped = lanes > 1 ? PyMem_Calloc(stride, sizeof(uint64_t)) : NULL;
    uint64_t *proved_null = lanes > 1 ? PyMem_Calloc(stride, sizeof(uint64_t)) : NULL;
    unsigned char *safe = PyMem_Calloc((size_t)Py_MAX(n, 1), 1);
    unsigned char *null_home = PyMem_Calloc((size_t)Py_MAX(nt, 1), 1);
    if (live == NULL || work == NULL || edge == NULL ||
        (lanes > 1 && (mapped == NULL || proved_null == NULL)) ||
        safe == NULL || null_home == NULL)
    {
        PyMem_Free(live); PyMem_Free(work); PyMem_Free(edge); PyMem_Free(safe);
        PyMem_Free(null_home);
        PyMem_Free(mapped); PyMem_Free(proved_null);
        PyErr_NoMemory();
        return NULL;
    }
    /* Entry initializes scratch to NULL. Admit only homes with no possible
     * boundary writer anywhere in this code, including transport writes.
     * CALL's private binding phase is excluded by the setter event gate;
     * active child overlap uses the separate, stricter analysis below. */
    memset(null_home, 1, (size_t)nt);
    for (int i = 0; i < n; i += _PyCode_InstrLength(code, i)) {
        _PyIRWord word = _PyCode_IRWords(code)[i];
        const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
        const _PyIRWord *wp = &_PyCode_IRWords(code)[i];
        uint32_t fields[] = {IR_A(word), IR_B(word), IR_C(word), IR_D(word)};
        for (int f = 0; f < 4; f++) {
            if (fmt->roles[f] == _PyIR_ROLE_CELL && fields[f] >= (uint32_t)nl) {
                PyErr_SetString(PyExc_ValueError,
                                "jump requires valid named-local operands");
                goto error;
            }
        }
        _PyIRHomes view;
        _PyIR_WordHomes(word, &view);
        int window = _PyIR_HomeGroup(&view);
        for (int j = 0; j < nt; j++) {
            int home = nl + j;
            bool written = _PyIR_HomeWritten(&view, home);
            if (_PyIR_IsMoveWord(word)) {
                written |= _PyIR_MoveGives(wp, home) >= 0 ||
                           _PyIR_MoveReads(wp, home);
            }
            else if (fmt->operands == _PyIR_OPERANDS_SPANS) {
                // The span's sources leave their homes vacant
                written |= _PyIR_SpanReadsHome(wp, home);
            }
            /* A frame switch other than a call (a send, a return) may
             * reuse the scratch tail from its group up.  An operator that
             * runs its dunder in a frame (py.Add.PyMethod,
             * py.Binary.PyMethod) pushes above the caller's frame and keeps
             * its operands in their homes until it completes. */
            if ((fmt->effects & _PyIR_PUSHES_FRAME) &&
                !_PyIR_CALL_SHAPED(fmt->operands) &&
                !register_operator_frame(word))
            {
                written |= window < 0 || home >= window;
            }
            if (written) {
                null_home[j] = 0;
            }
        }
    }
    /* EH payload writes are real writers too. A home untouched by normal
     * words may still hold an exception or lasti on a protected path. */
    for (int i = 0; i < n; i++) {
        _PyIRExceptionEntry handler = analysis->handlers[i];
        if (handler.target >= 0) {
            null_home[handler.slot - nl] = 0;
            if (handler.lasti) {
                null_home[handler.slot - nl - 1] = 0;
            }
            register_recipe_writes(code, handler.recipe, nl, null_home);
        }
    }
    for (uint32_t r = 0; r < analysis->nsource; r++) {
        _PyIRRecoveryEvent event = analysis->source_events[r];
        if (event.handler >= 0) {
            null_home[event.exc_slot - nl] = 0;
            if (event.lasti) {
                null_home[event.exc_slot - nl - 1] = 0;
            }
            register_recipe_writes(code, event.recipe, nl, null_home);
        }
    }
    /* These facts describe boundary states, never an active child's
     * aliased argument cells. Validate the actual source snapshot too. */
    for (int j = 0; j < nt; j++) {
        if (null_home[j] && !PyValue_IsNull(frame->slots[nl + j])) {
            null_home[j] = 0;
        }
    }
    analysis->required = live;
    if (lanes == REGISTER_REQUIRE_COUNT) {
        analysis->value_required = live + REGISTER_REQUIRE_VALUE * rows;
        analysis->null_required = live + REGISTER_REQUIRE_NULL_ONLY * rows;
    }
    /* Mark the operand words, which are payload and not instructions: the
     * sweep below skips them, and the final pass overwrites the marks. */
    for (int i = 0; i < n;) {
        int length = _PyCode_InstrLength(code, i);
        for (int k = 1; k < length && i + k < n; k++) {
            safe[i + k] = 1;
        }
        i += length;
    }
    bool changed;
    do {
        changed = false;
        for (int i = n; i-- > 0;) {
            if (safe[i]) {
                continue;
            }
            for (int lane = REGISTER_REQUIRE_ALL; lane < lanes; lane++) {
                uint64_t *lane_live = live + (size_t)lane * rows;
                _PyIRWord word = _PyCode_IRWords(code)[i];
                _PyIRHomes view;
                _PyIR_WordHomes(word, &view);
                memset(work, 0, stride * sizeof(uint64_t));
                int successors[2];
                register_resume_successors(code, i, successors);
                for (int k = 0; k < 2; k++) {
                    int next = successors[k];
                    if (next >= 0 && next < n) {
                        memcpy(edge, lane_live + (size_t)next * stride, stride * sizeof(uint64_t));
                        /* Source callbacks run after this normal outcome. Their
                         * error inputs pass through the same success definitions. */
                        for (int r = analysis->source_heads[i]; r >= 0;
                             r = analysis->source_next[r])
                        {
                            _PyIRRecoveryEvent event = analysis->source_events[r];
                            if (event.edge == k) {
                                register_resume_error_needs(analysis, lane_live, edge, event.handler,
                                                            event.exc_slot, event.lasti,
                                                            _PyIR_Recipe(_PyCode_IR(code), event.recipe));
                            }
                        }
                        if (lane != REGISTER_REQUIRE_ALL) {
                            register_resume_transport_needs(&_PyCode_IRWords(code)[i], k, lane, analysis,
                                                            edge, mapped);
                        }
                        /* The edge discharges what it writes. A home it
                         * leaves NULL cannot meet a demand for a value. */
                        for (int h = 0; h < _PyIR_HOMES; h++) {
                            int slot = view.slot[h] - nl;
                            if (slot < 0 || slot >= nt) {
                                continue;
                            }
                            int after = _PyIR_HomeAfter(&view, k, slot + nl);
                            if (after == _PyIR_HOME_PRESERVE ||
                                (after == _PyIR_HOME_VACATE && lane == REGISTER_REQUIRE_VALUE))
                            {
                                continue;
                            }
                            edge[slot / 64] &= ~((uint64_t)1 << (slot % 64));
                        }
                        for (int j = 0; j < nb; j++) {
                            work[j] |= edge[j];
                        }
                    }
                }
                /* Ordinary exceptions happen before success definitions. Joining
                 * these last prevents a fresh destination from erasing old input
                 * requirements needed by the handler. */
                _PyIRExceptionEntry handler = analysis->handlers[i];
                register_resume_error_needs(analysis, lane_live, work, handler.target,
                                            handler.slot, handler.lasti,
                                            _PyIR_Recipe(_PyCode_IR(code), handler.recipe));
                /* The runtime reader is the executing copy's handler, which
                 * may be specialised: use its capability, never a
                 * family-wide NULL one. */
                _PyInstr *instr = _PyFrame_InstrAt(frame, i);
                int real_handler = IR_HANDLER(FT_ATOMIC_LOAD_UINT64_RELAXED(*instr));
                _PyIRWord actual = (word & ~(_PyIRWord)IR_HANDLER_MASK) | real_handler;
                const _PyIRWord *wp = &_PyCode_IRWords(code)[i];
                int is_move = _PyIR_IsMoveWord(*wp);
                if (is_move && lane == REGISTER_REQUIRE_ALL) {
                    /* A move requires nothing of its own: what is needed at
                     * a destination after it is needed at its source before
                     * it, and a source it vacates is NULL after it */
                    memcpy(edge, work, stride * sizeof(uint64_t));
                    for (int j = 0; j < nt; j++) {
                        int from = _PyIR_MoveGives(wp, nl + j) - nl;
                        if (from >= 0 || _PyIR_MoveReads(wp, nl + j)) {
                            work[j / 64] &= ~((uint64_t)1 << (j % 64));
                        }
                    }
                    for (int j = 0; j < nt; j++) {
                        int from = _PyIR_MoveGives(wp, nl + j) - nl;
                        if (from >= 0 && from < nt &&
                            ((edge[j / 64] >> (j % 64)) & 1))
                        {
                            work[from / 64] |= (uint64_t)1 << (from % 64);
                        }
                    }
                }
                for (int j = 0; j < nt; j++) {
                    if (is_move && _PyIR_MoveReads(wp, nl + j)) {
                        continue;
                    }
                    int home = nl + j;
                    bool nullable = _PyIR_NullableHomeAs(actual, wp, home);
                    bool path_null = analysis->null_states != NULL && nullable &&
                        (analysis->null_states[(size_t)i * stride + j / 64] &
                         ((uint64_t)1 << (j % 64)));
                    if (_PyIR_ReadsHome(wp, home) && !(null_home[j] && nullable) &&
                        (lane == REGISTER_REQUIRE_ALL ||
                         (lane == REGISTER_REQUIRE_VALUE && !path_null) ||
                         (lane == REGISTER_REQUIRE_NULL_ONLY && path_null)))
                    {
                        work[j / 64] |= (uint64_t)1 << (j % 64);
                    }
                }
                /* A value carried into a word along paths that all leave its
                 * home NULL is a NULL: a nullable reader such as SEND's index
                 * hole sees NULL on its entry edge and a value on its loop
                 * edge. The value lane runs before the NULL lane. */
                if (lane == REGISTER_REQUIRE_VALUE) {
                    const uint64_t *nulls = analysis->null_states + (size_t)i * stride;
                    for (int j = 0; j < nb; j++) {
                        proved_null[j] = work[j] & nulls[j];
                        work[j] &= ~nulls[j];
                    }
                }
                else if (lane == REGISTER_REQUIRE_NULL_ONLY) {
                    for (int j = 0; j < nb; j++) {
                        work[j] |= proved_null[j];
                    }
                }
                uint64_t *before = lane_live + (size_t)i * stride;
                if (memcmp(before, work, stride * sizeof(uint64_t))) {
                    memcpy(before, work, stride * sizeof(uint64_t));
                    changed = true;
                }
            }
        }
    } while (changed);
    for (int i = 0; i < n; i++) {
        safe[i] = 1;
        for (int j = 0; j < nb; j++) {
            if (lanes == REGISTER_REQUIRE_COUNT) {
                /* Strict adapters retain every old requirement and every
                 * newly transported NULL/value requirement. */
                live[(size_t)i * stride + j] |=
                    live[REGISTER_REQUIRE_VALUE * rows + (size_t)i * stride + j] |
                    live[REGISTER_REQUIRE_NULL_ONLY * rows + (size_t)i * stride + j];
            }
            safe[i] &= live[(size_t)i * stride + j] == 0;
        }
    }
    PyMem_Free(work); PyMem_Free(edge); PyMem_Free(null_home); PyMem_Free(mapped);
    PyMem_Free(proved_null);
    return safe;
error:
    PyMem_Free(live); PyMem_Free(work); PyMem_Free(edge);
    PyMem_Free(null_home); PyMem_Free(safe);
    PyMem_Free(mapped); PyMem_Free(proved_null);
    analysis->required = NULL;
    return NULL;
}

enum { REGISTER_CONTEXT_UNREACHED = -1, REGISTER_CONTEXT_AMBIGUOUS = -2 };

/* Positive origin labels describe previous-exception values; negative labels
 * describe saved named-local states (which may be NULL). Neither owns Python
 * objects. The separate active contexts survive loss of every known home. */
static int
register_context_join(_PyFrameJumpAnalysis *analysis, int target,
                       int context, const int *save_tops, const int *origins)
{
    int *stored = analysis->origins + (size_t)target * analysis->nt;
    int *saved = analysis->save_tops + (size_t)target * analysis->nsave_columns;
    if (analysis->context[target] == REGISTER_CONTEXT_UNREACHED) {
        analysis->context[target] = context;
        memcpy(saved, save_tops, (size_t)analysis->nsave_columns * sizeof(int));
        memcpy(stored, origins, (size_t)analysis->nt * sizeof(int));
        return 1;
    }
    int changed = 0;
    if (analysis->context[target] != context &&
        analysis->context[target] != REGISTER_CONTEXT_AMBIGUOUS)
    {
        analysis->context[target] = REGISTER_CONTEXT_AMBIGUOUS;
        changed = 1;
    }
    for (int col = 0; col < analysis->nsave_columns; col++) {
        if (saved[col] != save_tops[col] && saved[col] != REGISTER_CONTEXT_AMBIGUOUS) {
            saved[col] = REGISTER_CONTEXT_AMBIGUOUS;
            changed = 1;
        }
    }
    for (int j = 0; j < analysis->nt; j++) {
        if (stored[j] && stored[j] != origins[j]) {
            stored[j] = 0;
            changed = 1;
        }
    }
    return changed;
}

static bool
register_origin_chain(const int *parents, int n, int node, int exclude, int limit)
{
    for (int depth = 0; depth < limit; depth++) {
        if (node == 0) {
            return true;
        }
        if (node < 0 || node > n || node == exclude) {
            return false;
        }
        node = parents[node - 1];
    }
    return node == 0;
}

static bool
register_context_chain(_PyFrameJumpAnalysis *analysis, int node, int exclude)
{
    return register_origin_chain(analysis->parents, analysis->n, node, exclude,
                                  CO_MAXBLOCKS);
}

static void
register_context_forget_reads(PyCodeObject *code, int pc,
                              _PyFrameJumpAnalysis *analysis, int *origins)
{
    for (int j = 0; j < analysis->nt; j++) {
        int home = analysis->nl + j;
        if (_PyIR_ReadsHome(&_PyCode_IRWords(code)[pc], home)) {
            origins[j] = 0;
        }
    }
}

/* The local that a word saves or stores to, where an arm names it as a
 * home operand; otherwise local, the oparg's */
static int
register_local_of(int handler, const uint32_t *fields, int local)
{
    if (handler == ROP_HANDLER_SaveLocal_Take) {
        return (int)fields[1];
    }
    if (handler == ROP_HANDLER_LocalWrite_Store ||
        handler == ROP_HANDLER_LocalWrite_Restore)
    {
        return (int)fields[0];
    }
    return local;
}

int
_PyFrameJump_ContextNormal(PyCodeObject *code, int pc, int taken,
                         _PyFrameJumpAnalysis *analysis, int context,
                         int *save_tops, int *origins)
{
    _PyIRWord word = _PyCode_IRWords(code)[pc];
    if (_PyIR_IsMoveWord(word)) {
        /* A move transports the labels of its sources to its destinations
         * and vacates the sources it does not keep */
        const _PyIRWord *wp = &_PyCode_IRWords(code)[pc];
        int *moved = PyMem_Malloc(Py_MAX(analysis->nt, 1) * sizeof(int));
        if (moved == NULL) {
            memset(origins, 0, (size_t)analysis->nt * sizeof(int));
            return REGISTER_CONTEXT_AMBIGUOUS;
        }
        int copy = IR_HANDLER(word) == ROP_SELECT_Move_copy;
        for (int j = 0; j < analysis->nt; j++) {
            int home = analysis->nl + j;
            int from = _PyIR_MoveGives(wp, home) - analysis->nl;
            moved[j] = from >= 0 && from < analysis->nt ? origins[from]
                     : (!copy && _PyIR_MoveReads(wp, home)) ? 0 : origins[j];
        }
        memcpy(origins, moved, (size_t)analysis->nt * sizeof(int));
        PyMem_Free(moved);
        return context;
    }
    int family = _PyIR_HandlerFamily[IR_HANDLER(word)];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    uint32_t fields[] = {IR_A(word), IR_B(word), IR_C(word), IR_D(word)};
    int base = -1;
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == _PyIR_ROLE_GROUP ||
            (family == IR_FAMILY_ExceptLeave && fmt->roles[f] == _PyIR_ROLE_SRC) ||
            // The saved exception: ExceptEnter's first destination
            (family == IR_FAMILY_ExceptEnter && fmt->roles[f] == _PyIR_ROLE_DST &&
             base < 0))
        {
            base = (int)fields[f] - analysis->nl;
        }
    }
    int local = -1, input = -1;
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == _PyIR_ROLE_LOCAL_MOVE ||
            fmt->roles[f] == _PyIR_ROLE_LOCAL_OUT)
        {
            local = (int)fields[f];
        }
        if (fmt->roles[f] == _PyIR_ROLE_SRC) {
            input = (int)fields[f] - analysis->nl;
        }
    }
    // The local families name the local as a home: SaveLocal's source (B),
    // LocalWrite's destination (A)
    local = register_local_of(IR_HANDLER(word), fields, local);
    int input_origin = input >= 0 && input < analysis->nt ? origins[input] : 0;
    int old = base >= 0 && base < analysis->nt ? origins[base] : 0;
    if (family == IR_FAMILY_ExceptLeave) {
        /* Use the ExceptLeave's actual explicit register input. */
        if (context <= 0 || old != context ||
            !register_context_chain(analysis, context, -1))
        {
            context = REGISTER_CONTEXT_AMBIGUOUS;
        }
        else {
            context = analysis->parents[context - 1];
        }
    }
    if (family == IR_FAMILY_LocalWrite && input_origin < 0) {
        int col = local >= 0 && local < analysis->nl ? analysis->save_columns[local] : -1;
        if (col >= 0) {
            int top = save_tops[col];
            if (top <= 0 || input_origin != -top ||
                !register_origin_chain(analysis->save_parents, analysis->n, top, -1,
                                        analysis->n) ||
                _PyIR_HandlerFamily[IR_HANDLER(_PyCode_IRWords(code)[top - 1])] != IR_FAMILY_SaveLocal ||
                local != (int)IR_B(_PyCode_IRWords(code)[top - 1]))
            {
                /* Independent locals commute. Only a younger save of this
                 * same local prevents restoring an ancestor's token. */
                save_tops[col] = REGISTER_CONTEXT_AMBIGUOUS;
            }
            else {
                save_tops[col] = analysis->save_parents[top - 1];
            }
        }
        /* A token stored to a different, unsaved local does not restore its
         * original binding. Its original column remains active. */
    }
    register_context_forget_reads(code, pc, analysis, origins);
    _PyIRHomes view;
    _PyIR_WordHomes(word, &view);
    for (int h = 0; h < _PyIR_HOMES; h++) {
        int j = view.slot[h] - analysis->nl;
        if (j >= 0 && j < analysis->nt &&
            _PyIR_HomeAfter(&view, taken, view.slot[h]) != _PyIR_HOME_PRESERVE)
        {
            origins[j] = 0;
        }
    }
    if (family == IR_FAMILY_ExceptEnter) {
        int node = pc + 1;
        int *parent = &analysis->parents[pc];
        if (context < 0 || !register_context_chain(analysis, context, node)) {
            *parent = REGISTER_CONTEXT_AMBIGUOUS;
        }
        else if (*parent == REGISTER_CONTEXT_UNREACHED) {
            *parent = context;
        }
        else if (*parent != context) {
            *parent = REGISTER_CONTEXT_AMBIGUOUS;
        }
        context = *parent < 0 ? REGISTER_CONTEXT_AMBIGUOUS : node;
        if (base >= 0 && base < analysis->nt) {
            origins[base] = context > 0 ? node : 0;
        }
    }
    if (family == IR_FAMILY_SaveLocal) {
        int node = pc + 1;
        int col = analysis->save_columns[local];
        int *parent = &analysis->save_parents[pc];
        if (save_tops[col] < 0 ||
            !register_origin_chain(analysis->save_parents, analysis->n,
                                    save_tops[col], node, analysis->n))
        {
            *parent = REGISTER_CONTEXT_AMBIGUOUS;
        }
        else if (*parent == REGISTER_CONTEXT_UNREACHED) {
            *parent = save_tops[col];
        }
        else if (*parent != save_tops[col]) {
            *parent = REGISTER_CONTEXT_AMBIGUOUS;
        }
        save_tops[col] = *parent < 0 ? REGISTER_CONTEXT_AMBIGUOUS : node;
        int dst = (int)IR_A(word) - analysis->nl;
        if (dst >= 0 && dst < analysis->nt) {
            /* A NULL saved value still has a binding-state token. Losing
             * its physical home never empties the active local column. */
            origins[dst] = save_tops[col] > 0 ? -node : 0;
        }
    }
    return context;
}

/* Bind one request-owned post-edge row. Token-creating transfers update the
 * analysis parent tables, so they need a different proof from this view. */
int
_PyFrameJump_BindStoppedState(PyFrameObject *self, _PyFrameJumpAnalysis *analysis,
                            _PyFrameJumpStoppedState *phase)
{
    int pc = phase->pc;
    if (pc < 0 || pc >= analysis->n) {
        return 0;
    }
    phase->context = analysis->context[pc];
    phase->save_tops = analysis->save_tops + (size_t)pc * analysis->nsave_columns;
    phase->origins = analysis->origins + (size_t)pc * analysis->nt;
    if (phase->kind != _PY_FRAME_JUMP_COMMITTED) {
        return 1;
    }
    _PyInterpreterFrame *frame = self->f_frame;
    PyThreadState *tstate = PyThreadState_GET();
    _PyFrameJumpStoppedState fresh = _PyFrameJump_StoppedState(
        self, pc, tstate->what_event,
        ((_PyThreadStateImpl *)tstate)->observed_frame);
    if (fresh.kind != phase->kind || fresh.scope.site != phase->scope.site ||
        fresh.scope.next != phase->scope.next ||
        fresh.scope.edge != phase->scope.edge ||
        fresh.scope.generation != phase->scope.generation)
    {
        return 0;
    }
    PyCodeObject *code = _PyFrame_GetCode(frame);
    _PyIRWord word = _PyCode_IRWords(code)[pc];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (_PyIR_HandlerFamily[IR_HANDLER(word)] == IR_FAMILY_ExceptEnter) {
        return 0;
    }
    for (int f = 0; f < 4; f++) {
        if (fmt->roles[f] == _PyIR_ROLE_LOCAL_MOVE) {
            return 0;
        }
    }
    if (IR_HANDLER(word) == ROP_HANDLER_SaveLocal_Take) {
        return 0;
    }
    if (phase->context < 0) {
        return 0;
    }
    size_t columns = (size_t)analysis->nsave_columns;
    size_t count = columns + (size_t)analysis->nt;
    size_t alloc_count = count ? count : 1;
    if (count < columns || alloc_count > SIZE_MAX / sizeof(int)) {
        PyErr_NoMemory();
        return -1;
    }
    assert(analysis->stopped_row == NULL);
    analysis->stopped_row = PyMem_New(int, alloc_count);
    if (analysis->stopped_row == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    int *saved = analysis->stopped_row;
    int *origins = saved + columns;
    memcpy(saved, phase->save_tops, columns * sizeof(int));
    memcpy(origins, phase->origins, (size_t)analysis->nt * sizeof(int));
    int context = _PyFrameJump_ContextNormal(code, pc, phase->scope.edge, analysis,
                                          phase->context, saved, origins);
    _PyIRObservedHomes homes;
    if (!_PyIR_ObservedHomes(word, phase->scope.edge, analysis->nl,
                            analysis->nl + analysis->nt, &homes))
    {
        return 0;
    }
    for (int k = 0; k < homes.count; k++) {
        if (homes.old_cut[k]) {
            origins[homes.home[k] - analysis->nl] = 0;
        }
    }
    /* This permission cancels expression inputs, not active binding or
     * exception protocols. Existing PRE/neutral adapters keep their proofs. */
    if (context != 0) {
        return 0;
    }
    for (int col = 0; col < analysis->nsave_columns; col++) {
        if (saved[col] != 0) {
            return 0;
        }
    }
    phase->context = context;
    phase->save_tops = saved;
    phase->origins = origins;
    return 1;
}

/* The origins after recipe, as the unwinder applies it (ceval.c's
 * _PyFrame_ApplyRecipe()): the pairs of no cycle exchange their origins in
 * order, each cycle turns one place, and the released sources are vacated. */
static void
register_apply_recipe(int *origins, int nl, const int32_t *recipe)
{
    int n = recipe[0];
    int ncycles = recipe[1 + 2 * n];
    const int32_t *lengths = &recipe[2 + 2 * n];
    int npath = n;
    for (int c = 0; c < ncycles; c++) {
        npath -= lengths[c];
    }
    for (int q = 0; q < npath; q++) {
        int s = recipe[1 + 2 * q] - nl, h = recipe[2 + 2 * q] - nl;
        int held = origins[h];
        origins[h] = origins[s];
        origins[s] = held;
    }
    for (int c = 0, q = npath; c < ncycles; q += lengths[c++]) {
        int last = q + lengths[c] - 1;
        int held = origins[recipe[1 + 2 * last] - nl];
        for (int i = last; i > q; i--) {
            origins[recipe[2 + 2 * (i - 1)] - nl] = origins[recipe[1 + 2 * (i - 1)] - nl];
        }
        origins[recipe[2 + 2 * last] - nl] = held;
    }
    const int32_t *released = &lengths[ncycles];
    for (int k = 1; k <= released[0]; k++) {
        origins[released[k] - nl] = 0;
    }
}

/* The recipe moves its sources to its homes first; unwind then clears
 * from the floor.  If an exception unwind physically discards a saved-local
 * token above the unwind floor (for example a synthetic source event after
 * a comprehension's cleanup range), pop that unwound SaveLocal frame from
 * save_tops so enclosing blocks are not poisoned as ambiguous. */
static void
register_context_unwind(_PyFrameJumpAnalysis *analysis, int *origins,
                         int *save_tops,
                         int slot, int lasti, const int32_t *recipe)
{
    int nl = analysis->nl;
    int nt = analysis->nt;
    if (recipe != NULL) {
        register_apply_recipe(origins, nl, recipe);
    }
    int floor = Py_MAX(slot - lasti - nl, 0);
    for (int col = 0; save_tops != NULL && col < analysis->nsave_columns; col++) {
        int top = save_tops[col];
        while (top > 0) {
            bool had_below = false;
            bool discarded = false;
            for (int j = 0; j < nt; j++) {
                if (origins[j] == -top) {
                    if (j < floor) {
                        had_below = true;
                    }
                    else {
                        discarded = true;
                    }
                }
            }
            if (discarded && !had_below) {
                top = analysis->save_parents[top - 1];
            }
            else {
                break;
            }
        }
        save_tops[col] = top;
    }
    for (int j = floor; j < nt; j++) {
        origins[j] = 0;
    }
}

static int
register_resume_contexts(PyCodeObject *code, _PyFrameJumpAnalysis *analysis)
{
    int n = analysis->n, nt = analysis->nt;
    if ((size_t)Py_MAX(nt, 1) > (16 * 1024 * 1024) / sizeof(int) ||
        (size_t)Py_MAX(n, 1) > (16 * 1024 * 1024) /
                                    (sizeof(int) * (size_t)Py_MAX(nt, 1)))
    {
        PyErr_SetString(PyExc_ValueError, "debugger context analysis is too large");
        return -1;
    }
    size_t count = (size_t)Py_MAX(n, 1) * (size_t)Py_MAX(nt, 1);
    if ((size_t)Py_MAX(analysis->nl, 1) > (16 * 1024 * 1024) / sizeof(int)) {
        PyErr_SetString(PyExc_ValueError, "debugger saved-local map is too large");
        return -1;
    }
    analysis->save_columns = PyMem_New(int, Py_MAX(analysis->nl, 1));
    if (analysis->save_columns == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (int local = 0; local < analysis->nl; local++) {
        analysis->save_columns[local] = -1;
    }
    for (int i = 0; i < n; i += _PyCode_InstrLength(code, i)) {
        _PyIRWord word = _PyCode_IRWords(code)[i];
        if (_PyIR_HandlerFamily[IR_HANDLER(word)] == IR_FAMILY_SaveLocal) {
            int local = (int)IR_B(word);
            if (local < 0 || local >= analysis->nl) {
                PyErr_SetString(PyExc_ValueError, "jump requires valid saved-local operands");
                return -1;
            }
            if (analysis->save_columns[local] < 0) {
                analysis->save_columns[local] = analysis->nsave_columns++;
            }
        }
    }
    size_t save_stride = (size_t)Py_MAX(analysis->nsave_columns, 1);
    if (save_stride > (16 * 1024 * 1024) / sizeof(int) ||
        (size_t)Py_MAX(n, 1) > (16 * 1024 * 1024) / (sizeof(int) * save_stride)) {
        PyErr_SetString(PyExc_ValueError, "debugger saved-local analysis is too large");
        return -1;
    }
    analysis->context = PyMem_New(int, Py_MAX(n, 1));
    analysis->parents = PyMem_New(int, Py_MAX(n, 1));
    analysis->save_tops = PyMem_Calloc((size_t)Py_MAX(n, 1) * save_stride, sizeof(int));
    analysis->save_parents = PyMem_New(int, Py_MAX(n, 1));
    analysis->origins = PyMem_Calloc(count, sizeof(int));
    int *work = PyMem_Calloc((size_t)Py_MAX(nt, 1), sizeof(int));
    int *error = PyMem_Calloc((size_t)Py_MAX(nt, 1), sizeof(int));
    int *saved_work = PyMem_Calloc(save_stride, sizeof(int));
    int *saved_error = PyMem_Calloc(save_stride, sizeof(int));
    if (analysis->context == NULL || analysis->parents == NULL ||
        analysis->origins == NULL || analysis->save_tops == NULL ||
        analysis->save_parents == NULL || work == NULL || error == NULL ||
        saved_work == NULL || saved_error == NULL)
    {
        PyMem_Free(work); PyMem_Free(error);
        PyMem_Free(saved_work); PyMem_Free(saved_error);
        PyErr_NoMemory();
        return -1;
    }
    for (int i = 0; i < n; i++) {
        analysis->context[i] = analysis->parents[i] = REGISTER_CONTEXT_UNREACHED;
        analysis->save_parents[i] = REGISTER_CONTEXT_UNREACHED;
    }
    if (n) {
        analysis->context[0] = 0;
    }
    bool changed;
    do {
        changed = false;
        for (int i = 0; i < n; i++) {
            int context = analysis->context[i];
            if (context == REGISTER_CONTEXT_UNREACHED) {
                continue;
            }
            const int *saved_before = analysis->save_tops + (size_t)i * analysis->nsave_columns;
            const int *before = analysis->origins + (size_t)i * nt;
            _PyIRExceptionEntry handler = analysis->handlers[i];
            int handler_fam = _PyIR_HandlerFamily[IR_HANDLER(_PyCode_IRWords(code)[i])];
            if (handler.target >= 0 &&
                handler_fam != IR_FAMILY_ExceptEnter &&
                handler_fam != IR_FAMILY_ExceptLeave &&
                handler_fam != IR_FAMILY_LocalWrite &&
                handler_fam != IR_FAMILY_SaveLocal)
            {
                memcpy(error, before, (size_t)nt * sizeof(int));
                memcpy(saved_error, saved_before,
                       (size_t)analysis->nsave_columns * sizeof(int));
                register_context_forget_reads(code, i, analysis, error);
                register_context_unwind(analysis, error, saved_error,
                                        handler.slot, handler.lasti,
                                        _PyIR_Recipe(_PyCode_IR(code), handler.recipe));
                changed |= register_context_join(analysis, handler.target, context,
                                                  saved_error, error);
            }
            int next[2];
            register_resume_successors(code, i, next);
            for (int k = 0; k < 2; k++) {
                if (next[k] < 0 || next[k] >= n) {
                    continue;
                }
                memcpy(work, before, (size_t)nt * sizeof(int));
                memcpy(saved_work, saved_before,
                       (size_t)analysis->nsave_columns * sizeof(int));
                int after = _PyFrameJump_ContextNormal(code, i, k, analysis, context,
                                                      saved_work, work);
                changed |= register_context_join(analysis, next[k], after, saved_work, work);
                for (int r = analysis->source_heads[i]; r >= 0;
                     r = analysis->source_next[r])
                {
                    _PyIRRecoveryEvent event = analysis->source_events[r];
                    if (event.edge == k && event.handler >= 0) {
                        memcpy(error, work, (size_t)nt * sizeof(int));
                        memcpy(saved_error, saved_work,
                               (size_t)analysis->nsave_columns * sizeof(int));
                        register_context_unwind(analysis, error, saved_error,
                                                event.exc_slot, event.lasti,
                                                _PyIR_Recipe(_PyCode_IR(code), event.recipe));
                        changed |= register_context_join(analysis, event.handler, after,
                                                      saved_error, error);
                    }
                }
            }
        }
    } while (changed);
    PyMem_Free(work); PyMem_Free(error);
    PyMem_Free(saved_work); PyMem_Free(saved_error);
    return 0;
}

int
_PyFrameJump_Analyze(_PyInterpreterFrame *frame, bool path_null,
                        _PyFrameJumpAnalysis *analysis)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    *analysis = (_PyFrameJumpAnalysis){0};
    if (_PyCode_IRSize(code) > INT_MAX) {
        PyErr_SetString(PyExc_ValueError, "debugger context analysis is too large");
        return -1;
    }
    analysis->n = (int)_PyCode_IRSize(code);
    analysis->nl = _PyCode_IRFixed(code);
    analysis->nt = code->co_framesize - FRAME_SPECIALS_SIZE - analysis->nl;
    analysis->stride = (size_t)Py_MAX((analysis->nt + 63) / 64, 1);
    for (int i = 0; i < analysis->n; i += _PyCode_InstrLength(code, i)) {
        _PyIRWord word = _PyCode_IRWords(code)[i];
        const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
        uint32_t fields[] = {IR_A(word), IR_B(word), IR_C(word), IR_D(word)};
        for (int f = 0; f < 4; f++) {
            if (fmt->roles[f] >= _PyIR_ROLE_LOCAL_IN &&
                fmt->roles[f] <= _PyIR_ROLE_CELL &&
                fields[f] >= (uint32_t)analysis->nl)
            {
                PyErr_SetString(PyExc_ValueError, "jump requires valid named-local operands");
                return -1;
            }
        }
    }
    if (register_resume_handlers(code, analysis) < 0 ||
        register_resume_graph(code, analysis) < 0)
    {
        goto error;
    }
    if (path_null && (code->co_flags & CO_OPTIMIZED) &&
        register_resume_null_states(code, analysis) < 0)
    {
        goto error;
    }
    analysis->safe = register_resume_liveness(frame, analysis);
    if (analysis->safe == NULL || register_resume_contexts(code, analysis) < 0) {
        goto error;
    }
    return 0;
error:
    _PyFrameJump_AnalysisClear(analysis);
    return -1;
}

/* A pair survives only untouched physical operations. Even a read is a
 * conservative cut: COPY and moves cannot manufacture the original owner.
 * A child frame is at the top of the value stack and never shares the
 * caller's slots, so a call cuts only through the homes it reads or defines. */
static bool
register_anchor_cut(PyCodeObject *code, int i, int base)
{
    _PyIRHomes view;
    _PyIR_WordHomes(_PyCode_IRWords(code)[i], &view);
    for (int home = base; home < base + 2; home++) {
        if (_PyIR_ReadsHome(&_PyCode_IRWords(code)[i], home) ||
            _PyIR_HomeWritten(&view, home))
        {
            return true;
        }
    }
    return false;
}

/* Establish a dynamic body phase, not a static producer identity. INVALID
 * propagates over every path except the candidate's successful body edge,
 * which establishes a new valid generation of its iterator/cursor pair. */
static bool
register_anchor_phase(PyCodeObject *code, int header, int base,
                      int current, int target, unsigned char *phase)
{
    int n = (int)_PyCode_IRSize(code);
    memset(phase, 0, (size_t)n);
    phase[0] = 1;  /* reachable without a surviving candidate body anchor */
    bool changed;
    do {
        changed = false;
        for (int i = 0; i < n; i++) {
            if (!phase[i]) {
                continue;
            }
            int next[2];
            register_resume_successors(code, i, next);
            bool cut = register_anchor_cut(code, i, base);
            for (int k = 0; k < 2; k++) {
                int to = next[k];
                if (to < 0 || to >= n) {
                    continue;
                }
                unsigned char outgoing = cut ? 1 : phase[i];
                if (i == header) {
                    outgoing = k == 0 ? 2 : 1;
                }
                unsigned char merged = phase[to] | outgoing;
                if (merged != phase[to]) {
                    phase[to] = merged;
                    changed = true;
                }
            }
        }
    } while (changed);
    return phase[current] == 2 && phase[target] == 2;
}

/* The initial recipe is a backward replay inside one acyclic body slice.
 * First prove the target dominates current from body entry. Then require
 * every path from target to first current to avoid cuts and re-entry. */
static bool
register_anchor_slice(PyCodeObject *code, int header, int base,
                      int current, int target, unsigned char *seen, int *queue)
{
    int n = (int)_PyCode_IRSize(code);
    for (int pass = 0; pass < 2; pass++) {
        memset(seen, 0, (size_t)n);
        int head = 0, tail = 0;
        int start = pass == 0 ? header + 1 : target;
        bool arrived = false;
        if (start < 0 || start >= n) {
            return false;
        }
        queue[tail++] = start;
        seen[start] = 1;
        while (head < tail) {
            int i = queue[head++];
            if (i == current) {
                if (pass == 0) {
                    return false;  /* body ingress bypasses target */
                }
                arrived = true;
                continue;
            }
            if (pass == 0 && i == target) {
                continue;
            }
            if (i == header || register_anchor_cut(code, i, base)) {
                if (pass == 1) {
                    return false;
                }
                continue;
            }
            int next[2];
            register_resume_successors(code, i, next);
            bool successor = false;
            for (int k = 0; k < 2; k++) {
                int to = next[k];
                if (to < 0 || to >= n) {
                    continue;
                }
                successor = true;
                if (pass == 1 && to <= i) {
                    return false;  /* no iteration/reinitialization replay */
                }
                if (!seen[to]) {
                    seen[to] = 1;
                    queue[tail++] = to;
                }
            }
            if (pass == 1 && !successor) {
                return false;
            }
        }
        if (pass == 1 && !arrived) {
            return false;
        }
    }
    return true;
}

static int
register_resume_recipe(_PyInterpreterFrame *frame, int current, int target,
                       unsigned char *safe, uint64_t *required,
                       bool allow_anchor, int *preserve)
{
    *preserve = -1;
    if (safe[current] && safe[target]) {
        return 1;
    }
    if (!allow_anchor || target >= current) {
        return 0;
    }
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int n = (int)_PyCode_IRSize(code), nl = _PyCode_IRFixed(code);
    int nt = code->co_framesize - FRAME_SPECIALS_SIZE - nl;
    size_t stride = (size_t)Py_MAX((nt + 63) / 64, 1);
    unsigned char *phase = NULL;
    int *queue = NULL;
    int result = 0;
    for (int header = 0; header < n; header += _PyCode_InstrLength(code, header)) {
        _PyIRWord word = _PyCode_IRWords(code)[header];
        if (_PyIR_HandlerFamily[IR_HANDLER(word)] != IR_FAMILY_ForIter) {
            continue;
        }
        int base = (int)IR_B(word);
        int item = (int)IR_A(word);
        if (base < nl || base + 1 >= nl + nt ||
            item == base || item == base + 1)
        {
            continue;
        }
        bool fits = true;
        for (int j = 0; j < nt; j++) {
            uint64_t bit = (uint64_t)1 << (j % 64);
            if ((required[(size_t)current * stride + j / 64] |
                 required[(size_t)target * stride + j / 64]) & bit)
            {
                fits &= nl + j == base || nl + j == base + 1;
            }
        }
        if (!fits || !PyValue_IsObject(frame->slots[base]) ||
            !(PyValue_IsNull(frame->slots[base + 1]) ||
              PyValue_IsTaggedIndex(frame->slots[base + 1])))
        {
            continue;
        }
        PyObject *receiver = PyValue_AsKnownObjectBorrow(frame->slots[base]);
        if (PyValue_IsNull(frame->slots[base + 1])) {
            if (!PyIter_Check(receiver)) {
                continue;
            }
        }
        else if (PyValue_UntagIndex(frame->slots[base + 1]) < 0 ||
                 Py_TYPE(receiver)->_tp_iteritem == NULL)
        {
            continue;
        }
        if (phase == NULL) {
            phase = PyMem_Malloc((size_t)n);
            queue = PyMem_New(int, n);
            if (phase == NULL || queue == NULL) {
                PyErr_NoMemory();
                result = -1;
                break;
            }
        }
        if (register_anchor_phase(code, header, base, current, target, phase) &&
            register_anchor_slice(code, header, base, current, target, phase, queue))
        {
            *preserve = base;
            result = 1;
            break;
        }
    }
    PyMem_Free(phase);
    PyMem_Free(queue);
    return result;
}

bool
_PyFrameJump_PlanHas(const _PyFrameJumpPlan *plan, int relative)
{
    return (plan->preserve[relative / 64] & ((uint64_t)1 << (relative % 64))) != 0;
}

static bool
register_context_cut(PyCodeObject *code, _PyFrameJumpAnalysis *analysis,
                      _PyFrameJumpPlan *plan, int pc)
{
    _PyIRWord word = _PyCode_IRWords(code)[pc];
    int family = _PyIR_HandlerFamily[IR_HANDLER(word)];
    if (family == IR_FAMILY_ExceptEnter || family == IR_FAMILY_ExceptLeave) {
        return true;
    }
    _PyIRHomes view;
    _PyIR_WordHomes(word, &view);
    for (int j = 0; j < analysis->nt; j++) {
        if (_PyFrameJump_PlanHas(plan, j)) {
            int home = analysis->nl + j;
            if (_PyIR_ReadsHome(&_PyCode_IRWords(code)[pc], home) ||
                _PyIR_HomeWritten(&view, home))
            {
                return true;
            }
        }
    }
    return false;
}

static int
register_caught_slice(PyCodeObject *code, _PyFrameJumpAnalysis *analysis,
                      _PyFrameJumpPlan *plan, int current, int target, int node,
                      bool forward)
{
    int n = analysis->n;
    int first = forward ? current : target;
    int stop = forward ? target : current;
    unsigned char *reach = PyMem_Calloc((size_t)Py_MAX(n, 1), 1);
    unsigned char *seen = PyMem_Calloc((size_t)Py_MAX(n, 1), 1);
    int *queue = PyMem_New(int, Py_MAX(n, 1));
    if (reach == NULL || seen == NULL || queue == NULL) {
        PyMem_Free(reach); PyMem_Free(seen); PyMem_Free(queue);
        PyErr_NoMemory();
        return -1;
    }
    /* Only paths capable of reaching this slice's landing matter. */
    int head = 0, tail = 0;
    reach[stop] = 1;
    queue[tail++] = stop;
    while (head < tail) {
        int to = queue[head++];
        for (int e = analysis->reverse_heads[to]; e >= 0;
             e = analysis->edges[e].reverse_next)
        {
            int from = analysis->edges[e].from;
            if (!reach[from]) {
                reach[from] = 1;
                queue[tail++] = from;
            }
        }
    }
    int result = 0;
    if (!reach[first]) {
        goto done;
    }
    if (!forward) {
        /* A backward target must dominate this arrival after the caught PUSH. */
        int start = node;  /* node == PUSH pc + 1 */
        if (start >= n) {
            goto done;
        }
        head = tail = 0;
        seen[start] = 1;
        queue[tail++] = start;
        while (head < tail) {
            int i = queue[head++];
            if (i == target) {
                continue;
            }
            if (i == current) {
                goto done;
            }
            for (int e = analysis->edge_heads[i]; e >= 0;
                 e = analysis->edges[e].next)
            {
                int j = analysis->edges[e].to;
                if (!seen[j] && reach[j]) {
                    seen[j] = 1;
                    queue[tail++] = j;
                }
            }
        }
    }
    memset(seen, 0, (size_t)n);
    head = tail = 0;
    seen[first] = 1;
    queue[tail++] = first;
    while (head < tail) {
        int i = queue[head++];
        if (i == stop) {
            continue;
        }
        if (analysis->context[i] != node || register_context_cut(code, analysis, plan, i)) {
            goto done;
        }
        for (int e = analysis->edge_heads[i]; e >= 0; e = analysis->edges[e].next) {
            int j = analysis->edges[e].to;
            if (!reach[j]) {
                continue;
            }
            if (forward && (analysis->edges[e].phase < 0 ||
                            analysis->edges[e].floor >= 0))
            {
                goto done;  /* Forward survival is proved only on normal edges. */
            }
            if (j <= i) {
                goto done;  /* repeated producer/iteration is not the same owner */
            }
            /* An exceptional edge releases from its floor, and its recipe
             * moves values and releases what their homes held */
            int floor = analysis->edges[e].floor;
            const int32_t *recipe = _PyIR_Recipe(_PyCode_IR(code),
                                                 analysis->edges[e].recipe);
            for (int h = 0; h < analysis->nt; h++) {
                int home = analysis->nl + h;
                if (_PyFrameJump_PlanHas(plan, h) && floor >= 0 &&
                    (home >= floor ||
                     register_recipe_source(recipe, home) != home))
                {
                    goto done;
                }
            }
            if (!seen[j]) {
                seen[j] = 1;
                queue[tail++] = j;
            }
        }
    }
    result = 1;
done:
    PyMem_Free(reach); PyMem_Free(seen); PyMem_Free(queue);
    return result;
}

/* A static producer token identifies one dynamic binding only if that
 * producer cannot reenter. Cyclic producers need a stronger generation witness
 * before their saved values can be used for restoration. */
static int
register_save_acyclic(_PyFrameJumpAnalysis *analysis, int producer)
{
    int n = analysis->n;
    if (analysis->save_acyclic == NULL) {
        analysis->save_acyclic = PyMem_Calloc((size_t)Py_MAX(n, 1), 1);
        if (analysis->save_acyclic == NULL) {
            PyErr_NoMemory();
            return -1;
        }
    }
    if (analysis->save_acyclic[producer]) {
        return analysis->save_acyclic[producer] == 1;
    }
    if ((size_t)n > SIZE_MAX / sizeof(int)) {
        PyErr_NoMemory();
        return -1;
    }
    unsigned char *seen = PyMem_Calloc((size_t)Py_MAX(n, 1), 1);
    int *queue = PyMem_New(int, Py_MAX(n, 1));
    if (seen == NULL || queue == NULL) {
        PyMem_Free(seen); PyMem_Free(queue);
        PyErr_NoMemory();
        return -1;
    }
    int head = 0, tail = 0;
    seen[producer] = 1;
    queue[tail++] = producer;
    int result = 1;
    while (head < tail && result) {
        int pc = queue[head++];
        for (int edge = analysis->edge_heads[pc]; edge >= 0;
             edge = analysis->edges[edge].next)
        {
            int next = analysis->edges[edge].to;
            if (next == producer) {
                result = 0;
                break;
            }
            if (!seen[next]) {
                seen[next] = 1;
                queue[tail++] = next;
            }
        }
    }
    analysis->save_acyclic[producer] = result ? 1 : 2;
    PyMem_Free(seen); PyMem_Free(queue);
    return result;
}

/* Restoring a genuine unbound local must not expose it to a borrow whose
 * original control flow proved the binding existed. Keep that obligation on
 * every path until an encoded successful outcome guarantees a bound value.
 * Ordinary errors precede the definition; source callback errors follow it. */
static int
register_unbound_target_safe(PyCodeObject *code, _PyFrameJumpAnalysis *analysis,
                             int target, int local)
{
    size_t n = (size_t)Py_MAX(analysis->n, 1);
    if (n > SIZE_MAX / sizeof(int)) {
        PyErr_NoMemory();
        return -1;
    }
    unsigned char *seen = PyMem_Calloc(n, 1);
    int *queue = PyMem_New(int, n);
    if (seen == NULL || queue == NULL) {
        PyMem_Free(seen); PyMem_Free(queue);
        PyErr_NoMemory();
        return -1;
    }
    int head = 0, tail = 0, result = 1;
    seen[target] = 1;
    queue[tail++] = target;
    while (head < tail && result) {
        int pc = queue[head++];
        _PyIRWord word = _PyCode_IRWords(code)[pc];
        if (_PyIR_BindingRead(&_PyCode_IRWords(code)[pc], local) == _PyIR_BINDING_REQUIRES_VALUE) {
            result = 0;
            break;
        }
        for (int e = analysis->edge_heads[pc]; e >= 0;
             e = analysis->edges[e].next)
        {
            _PyFrameJumpEdge edge = analysis->edges[e];
            if (edge.phase >= 0 &&
                _PyIR_DefinesBinding(word, edge.phase, local))
            {
                continue;
            }
            if (!seen[edge.to]) {
                seen[edge.to] = 1;
                queue[tail++] = edge.to;
            }
        }
    }
    PyMem_Free(seen); PyMem_Free(queue);
    return result;
}

static int
register_saved_locals_plan(_PyInterpreterFrame *frame, int target,
                           _PyFrameJumpAnalysis *analysis, _PyFrameJumpStoppedState state,
                           bool can_restore,
                           _PyFrameJumpPlan *plan)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    const int *origins = state.origins;
    for (int local = 0; local < analysis->nl; local++) {
        int col = analysis->save_columns[local];
        if (col < 0) {
            continue;
        }
        int top = state.save_tops[col];
        if (analysis->save_tops[(size_t)target * analysis->nsave_columns + col] != 0 ||
            top < 0)
        {
            return 0;
        }
        if (top == 0) {
            continue;
        }
        _PyLocals_Kind kind = _PyLocals_GetKind(code->co_localspluskinds, local);
        if (!can_restore || !(kind & CO_FAST_LOCAL) ||
            (kind & (CO_FAST_CELL | CO_FAST_FREE)) ||
            !register_origin_chain(analysis->save_parents, analysis->n, top, -1,
                                     analysis->n))
        {
            return 0;
        }
        int selected = -1;
        for (int node = top; node > 0; node = analysis->save_parents[node - 1]) {
            _PyIRWord word = _PyCode_IRWords(code)[node - 1];
            if (_PyIR_HandlerFamily[IR_HANDLER(word)] != IR_FAMILY_SaveLocal ||
                (int)IR_B(word) != local)
            {
                return 0;
            }
            int acyclic = register_save_acyclic(analysis, node - 1);
            if (acyclic <= 0) {
                return acyclic;
            }
            int home = -1;
            for (int j = 0; j < analysis->nt; j++) {
                if (origins[j] == -node) {
                    home = analysis->nl + j;
                    break;
                }
            }
            if (home < 0) {
                /* Losing any binding-state token leaves an obligation; a
                 * coincidentally NULL or equal home cannot replace it. */
                return 0;
            }
            if (analysis->save_parents[node - 1] == 0) {
                selected = home;
            }
        }
        if (selected < analysis->nl) {
            return 0;
        }
        if (PyValue_IsNull(frame->slots[selected])) {
            int safe = register_unbound_target_safe(code, analysis, target, local);
            if (safe <= 0) {
                return safe;
            }
        }
        int relative = selected - analysis->nl;
        if (analysis->required[(size_t)target * analysis->stride + relative / 64] &
            ((uint64_t)1 << (relative % 64)))
        {
            return 0;
        }
        for (int i = 0; i < plan->nrestores; i++) {
            if (plan->restores[i].home == selected) {
                return 0;
            }
        }
        plan->restores[plan->nrestores++] = (_PyFrameJumpRestore){local, selected};
    }
    return 1;
}

enum {
    DEF_ORIGIN_UNREACHED = -2,
    DEF_ORIGIN_AMBIGUOUS = -1,
    DEF_ORIGIN_NONE = 0,
};

/* Pack (pc, output_index) into a positive origin token so multi-output words
 * (SpecialLookup, GetIter, ForIter, ExceptEnter) distinguish each output
 * register across slot relocations. */
static inline int
def_origin_make(int pc, int out_idx)
{
    assert(pc >= 0 && out_idx >= 0 && out_idx < 7);
    return (pc << 3) | (out_idx + 1);
}

static inline int
def_origin_pc(int origin)
{
    return origin >> 3;
}

static inline int
def_origin_slot(int origin)
{
    return (origin & 7) - 1;
}

static bool
plan_uses_src(const _PyFrameJumpPlan *plan, int nl, int rel)
{
    if (_PyFrameJump_PlanHas(plan, rel)) {
        return true;
    }
    int home = nl + rel;
    for (int i = 0; i < plan->nrestores; i++) {
        if (plan->restores[i].home == home) {
            return true;
        }
    }
    return false;
}

static bool
plan_fills_temp(const _PyFrameJumpPlan *plan, int nl, int rel)
{
    if (_PyFrameJump_PlanHas(plan, rel)) {
        return true;
    }
    int dst = nl + rel;
    for (int i = 0; i < plan->nrestores; i++) {
        if (plan->restores[i].local == dst) {
            return true;
        }
    }
    return false;
}

static int
register_def_origin_join(int *stored, const int *incoming, int nt)
{
    int changed = 0;
    for (int j = 0; j < nt; j++) {
        if (stored[j] == DEF_ORIGIN_UNREACHED) {
            stored[j] = incoming[j];
            changed = 1;
        }
        else if (stored[j] != incoming[j] && stored[j] != DEF_ORIGIN_AMBIGUOUS) {
            stored[j] = DEF_ORIGIN_AMBIGUOUS;
            changed = 1;
        }
    }
    return changed;
}

static int
register_def_origin_normal(PyCodeObject *code, int pc, int edge, int nl, int nt,
                           int *origins, int *scratch)
{
    const _PyIRWord *wp = &_PyCode_IRWords(code)[pc];
    _PyIRWord word = *wp;
    if (_PyIR_IsMoveWord(word)) {
        int copy = IR_HANDLER(word) == ROP_SELECT_Move_copy;
        for (int j = 0; j < nt; j++) {
            int home = nl + j;
            int from = _PyIR_MoveGives(wp, home) - nl;
            scratch[j] = from >= 0 && from < nt ? origins[from]
                       : (!copy && _PyIR_MoveReads(wp, home)) ? DEF_ORIGIN_NONE
                       : origins[j];
        }
        memcpy(origins, scratch, (size_t)nt * sizeof(int));
        return 0;
    }
    int handler = IR_HANDLER(word);
    int family = _PyIR_HandlerFamily[handler];
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (family == IR_FAMILY_ForIter) {
        int base = (int)IR_B(word) - nl;
        int item = (int)IR_A(word) - nl;
        if (edge == 0) {
            if (base >= 0 && base + 1 < nt) {
                origins[base + 1] = origins[base] > 0
                    ? def_origin_make(pc, 0) : DEF_ORIGIN_AMBIGUOUS;
            }
            if (item >= 0 && item < nt) {
                origins[item] = def_origin_make(pc, 1);
            }
        }
        else {
            if (base >= 0 && base < nt) {
                origins[base] = DEF_ORIGIN_NONE;
            }
            if (base + 1 >= 0 && base + 1 < nt) {
                origins[base + 1] = DEF_ORIGIN_NONE;
            }
        }
        return 0;
    }
    if (_PyIR_IsCallWord(word)) {
        for (int j = 0; j < nt; j++) {
            int nullable;
            if (_PyIR_CallReadsOperandHome(wp, nl + j, &nullable)) {
                origins[j] = DEF_ORIGIN_NONE;
            }
        }
    }
    if (fmt->operands == _PyIR_OPERANDS_SPANS) {
        int nspans = _PyIR_SpanCountFields(fmt);
        for (int k = 0; k < nspans; k++) {
            int first, is_source;
            int count = _PyIR_SpanBounds(wp, handler, k, &first, &is_source);
            if (!is_source) {
                continue;
            }
            for (int q = 0; q < count; q++) {
                int j = _PyIR_SpanElement(wp, handler, first + q) - nl;
                if (j >= 0 && j < nt) {
                    origins[j] = DEF_ORIGIN_NONE;
                }
            }
        }
    }
    _PyIRHomes view;
    _PyIR_WordHomes(word, &view);
    for (int h = 0; h < _PyIR_HOMES; h++) {
        int home = view.slot[h];
        int j = home - nl;
        if (j < 0 || j >= nt) {
            continue;
        }
        int after = _PyIR_HomeAfter(&view, edge, home);
        if (after == _PyIR_HOME_DEFINE) {
            if (_PyIR_HomeCode(view.fmt, edge, h) == _PyIR_HOME_DEFINE) {
                origins[j] = def_origin_make(pc, h);
            }
        }
        else if (after == _PyIR_HOME_VACATE) {
            origins[j] = DEF_ORIGIN_NONE;
        }
        else if (after == _PyIR_HOME_UNKNOWN) {
            origins[j] = DEF_ORIGIN_AMBIGUOUS;
        }
    }
    if (fmt->operands == _PyIR_OPERANDS_SPANS) {
        int nspans = _PyIR_SpanCountFields(fmt);
        for (int k = 0; k < nspans; k++) {
            int first, is_source;
            int count = _PyIR_SpanBounds(wp, handler, k, &first, &is_source);
            if (is_source) {
                continue;
            }
            for (int q = 0; q < count; q++) {
                int j = _PyIR_SpanElement(wp, handler, first + q) - nl;
                if (j >= 0 && j < nt) {
                    origins[j] = def_origin_make(pc, q < 6 ? q : 6);
                }
            }
        }
    }
    return 0;
}

static void
register_def_origin_unwind(_PyFrameJumpAnalysis *analysis, int *origins,
                           int slot, int lasti, const int32_t *recipe)
{
    int nl = analysis->nl, nt = analysis->nt;
    if (recipe != NULL) {
        register_apply_recipe(origins, nl, recipe);
    }
    for (int j = Py_MAX(slot - lasti - nl, 0); j < nt; j++) {
        origins[j] = DEF_ORIGIN_NONE;
    }
    if (slot - nl >= 0 && slot - nl < nt) {
        origins[slot - nl] = DEF_ORIGIN_AMBIGUOUS;
    }
    if (lasti && slot - 1 - nl >= 0 && slot - 1 - nl < nt) {
        origins[slot - 1 - nl] = DEF_ORIGIN_AMBIGUOUS;
    }
}

typedef struct {
    int pc;
    int s0;
    int s1;
} SpecialPair;

static void
sort_special_pairs(SpecialPair *pairs, int count)
{
    for (int i = 1; i < count; i++) {
        SpecialPair key = pairs[i];
        int k = i - 1;
        while (k >= 0 && pairs[k].pc > key.pc) {
            pairs[k + 1] = pairs[k];
            k--;
        }
        pairs[k + 1] = key;
    }
}

/* Prove that every temporary register required at `target` (and not already
 * preserved/transferred by an enclosing exception-context proof) can be
 * supplied from `current`:
 *  1. Exact same definite producer in place (`plan->preserve`), or relocated
 *     to the target's register slot (`plan->restores` with `local >= nl`).
 *  2. Pathwise NULL-only demand (`can_cancel` clears non-preserved slots).
 *  3. Sibling `ExceptEnter` in-flight exception transfer when jumping between
 *     same-depth exception blocks (e.g. `finally` -> `except` match header).
 *  4. Sibling `SpecialLookup(__exit__/__aexit__)` pair transfer when jumping
 *     between compatible `with` / `async with` blocks or to a sibling `with`'s
 *     normal exit (matching upstream CPython's evaluation-stack compatibility). */
static int
register_preserved_temps_plan(_PyInterpreterFrame *frame, int current,
                              int target, _PyFrameJumpAnalysis *analysis,
                              bool can_cancel,
                              const int *cur_chain, const int *tgt_chain,
                              int tgt_depth, _PyFrameJumpPlan *plan)
{
    PyCodeObject *code = _PyFrame_GetCode(frame);
    int n = analysis->n, nl = analysis->nl, nt = analysis->nt;
    if (nt <= 0) {
        return 1;
    }
    if (!can_cancel) {
        _PyIRExceptionEntry cur_h = analysis->handlers[current];
        _PyIRExceptionEntry tgt_h = analysis->handlers[target];
        if (cur_h.target != tgt_h.target ||
            (cur_h.target >= 0 &&
             (cur_h.slot != tgt_h.slot || cur_h.lasti != tgt_h.lasti ||
              cur_h.recipe != tgt_h.recipe)))
        {
            return 0;
        }
        for (size_t w = 0; w < analysis->stride; w++) {
            if (analysis->required[(size_t)current * analysis->stride + w] !=
                analysis->required[(size_t)target * analysis->stride + w])
            {
                return 0;
            }
        }
    }
    if ((size_t)nt > (16 * 1024 * 1024) / sizeof(int) ||
        (size_t)Py_MAX(n, 1) > (16 * 1024 * 1024) / (sizeof(int) * (size_t)nt))
    {
        return 0;
    }
    size_t total = (size_t)Py_MAX(n, 1) * (size_t)nt;
    int *def_origins = PyMem_New(int, total);
    int *work = PyMem_New(int, (size_t)nt);
    int *scratch = PyMem_New(int, (size_t)nt);
    int *err_work = PyMem_New(int, (size_t)nt);
    unsigned char *src_used = PyMem_Calloc((size_t)nt, 1);
    unsigned char *dst_filled = PyMem_Calloc((size_t)nt, 1);
    if (def_origins == NULL || work == NULL || scratch == NULL || err_work == NULL ||
        src_used == NULL || dst_filled == NULL)
    {
        PyMem_Free(def_origins);
        PyMem_Free(work);
        PyMem_Free(scratch);
        PyMem_Free(err_work);
        PyMem_Free(src_used);
        PyMem_Free(dst_filled);
        PyErr_NoMemory();
        return -1;
    }
    for (size_t idx = 0; idx < total; idx++) {
        def_origins[idx] = DEF_ORIGIN_UNREACHED;
    }
    for (int j = 0; j < nt; j++) {
        def_origins[j] = DEF_ORIGIN_NONE;
    }
    bool changed;
    do {
        changed = false;
        for (int i = 0; i < n; i++) {
            const int *before = def_origins + (size_t)i * nt;
            if (before[0] == DEF_ORIGIN_UNREACHED) {
                continue;
            }
            _PyIRExceptionEntry handler = analysis->handlers[i];
            int handler_fam = _PyIR_HandlerFamily[IR_HANDLER(_PyCode_IRWords(code)[i])];
            if (handler.target >= 0 &&
                handler_fam != IR_FAMILY_ExceptEnter &&
                handler_fam != IR_FAMILY_ExceptLeave &&
                handler_fam != IR_FAMILY_LocalWrite &&
                handler_fam != IR_FAMILY_SaveLocal)
            {
                memcpy(err_work, before, (size_t)nt * sizeof(int));
                register_def_origin_unwind(analysis, err_work, handler.slot,
                                           handler.lasti,
                                           _PyIR_Recipe(_PyCode_IR(code), handler.recipe));
                changed |= register_def_origin_join(
                    def_origins + (size_t)handler.target * nt, err_work, nt);
            }
            int next[2];
            register_resume_successors(code, i, next);
            for (int k = 0; k < 2; k++) {
                if (next[k] < 0 || next[k] >= n) {
                    continue;
                }
                memcpy(work, before, (size_t)nt * sizeof(int));
                register_def_origin_normal(code, i, k, nl, nt, work, scratch);
                changed |= register_def_origin_join(
                    def_origins + (size_t)next[k] * nt, work, nt);
                for (int r = analysis->source_heads[i]; r >= 0;
                     r = analysis->source_next[r])
                {
                    _PyIRRecoveryEvent event = analysis->source_events[r];
                    if (event.edge == k && event.handler >= 0) {
                        memcpy(err_work, work, (size_t)nt * sizeof(int));
                        register_def_origin_unwind(analysis, err_work,
                                                   event.exc_slot, event.lasti,
                                                   _PyIR_Recipe(_PyCode_IR(code), event.recipe));
                        changed |= register_def_origin_join(
                            def_origins + (size_t)event.handler * nt, err_work, nt);
                    }
                }
            }
        }
    } while (changed);

    for (int j = 0; j < nt; j++) {
        if (plan_uses_src(plan, nl, j)) {
            src_used[j] = 1;
        }
        if (plan_fills_temp(plan, nl, j)) {
            dst_filled[j] = 1;
        }
    }

    const int *cur_defs = def_origins + (size_t)current * nt;
    const int *tgt_defs = def_origins + (size_t)target * nt;
    const _PyIRWord *words = _PyCode_IRWords(code);
    int ok = 1;
    if (cur_defs[0] == DEF_ORIGIN_UNREACHED || tgt_defs[0] == DEF_ORIGIN_UNREACHED) {
        ok = 0;
    }

    /* Pass 1: exact same producer in place, plus pathwise NULL-only demands. */
    for (int j = 0; ok && j < nt; j++) {
        uint64_t bit = (uint64_t)1 << (j % 64);
        if (!(analysis->required[(size_t)target * analysis->stride + j / 64] & bit)) {
            continue;
        }
        if (dst_filled[j]) {
            continue;
        }
        if (analysis->null_states != NULL && analysis->null_required != NULL &&
            analysis->value_required != NULL &&
            !(analysis->value_required[(size_t)target * analysis->stride + j / 64] & bit) &&
            (analysis->null_required[(size_t)target * analysis->stride + j / 64] & bit))
        {
            if (can_cancel ||
                (PyValue_IsNull(frame->slots[nl + j]) &&
                 (analysis->null_states[(size_t)current * analysis->stride + j / 64] & bit)))
            {
                dst_filled[j] = 1;
                continue;
            }
            ok = 0;
            break;
        }
        int origin = tgt_defs[j];
        if (origin <= 0 || cur_defs[j] != origin || src_used[j]) {
            continue;
        }
        int producer_pc = def_origin_pc(origin);
        int producer_fam = _PyIR_HandlerFamily[IR_HANDLER(words[producer_pc])];
        if (producer_fam == IR_FAMILY_SaveLocal) {
            ok = 0;
            break;
        }
        if (producer_fam == IR_FAMILY_ExceptEnter) {
            bool in_target_ctx = false;
            int tctx = analysis->context[target];
            for (int node = tctx; node > 0; node = analysis->parents[node - 1]) {
                if (node == producer_pc + 1) {
                    in_target_ctx = true;
                    break;
                }
            }
            PyValueBorrow val = PyValue_Borrow(frame->slots[nl + j]);
            if (!in_target_ctx ||
                !(PyValue_IsObject(val) &&
                  PyExceptionInstance_Check(PyValue_AsKnownObjectBorrow(val))))
            {
                ok = 0;
                break;
            }
        }
        plan->preserve[j / 64] |= bit;
        src_used[j] = 1;
        dst_filled[j] = 1;
    }

    /* Pass 2: exact same definite producer relocated to a different register
     * slot (e.g. a parallel Move before an enclosing `with` continuation). */
    if (ok && can_cancel) {
        for (int j = 0; ok && j < nt; j++) {
            uint64_t bit = (uint64_t)1 << (j % 64);
            if (!(analysis->required[(size_t)target * analysis->stride + j / 64] & bit) ||
                dst_filled[j])
            {
                continue;
            }
            int origin = tgt_defs[j];
            if (origin <= 0 || def_origin_slot(origin) >= 6) {
                continue;
            }
            int producer_pc = def_origin_pc(origin);
            int producer_fam = _PyIR_HandlerFamily[IR_HANDLER(words[producer_pc])];
            if (producer_fam == IR_FAMILY_SaveLocal) {
                ok = 0;
                break;
            }
            int src = -1;
            for (int s = 0; s < nt; s++) {
                if (!src_used[s] && cur_defs[s] == origin) {
                    if (src >= 0) {
                        src = -2;
                        break;
                    }
                    src = s;
                }
            }
            if (src < 0) {
                continue;
            }
            if (producer_fam == IR_FAMILY_ExceptEnter) {
                bool in_target_ctx = false;
                int tctx = analysis->context[target];
                for (int node = tctx; node > 0; node = analysis->parents[node - 1]) {
                    if (node == producer_pc + 1) {
                        in_target_ctx = true;
                        break;
                    }
                }
                PyValueBorrow val = PyValue_Borrow(frame->slots[nl + src]);
                if (!in_target_ctx ||
                    !(PyValue_IsObject(val) &&
                      PyExceptionInstance_Check(PyValue_AsKnownObjectBorrow(val))))
                {
                    ok = 0;
                    break;
                }
            }
            plan->restores[plan->nrestores++] = (_PyFrameJumpRestore){nl + j, nl + src};
            src_used[src] = 1;
            dst_filled[j] = 1;
        }
    }

    /* Pass 3: sibling ExceptEnter in-flight exception transfer (e.g. jumping
     * from an exceptional `finally` to a sibling `except` match header). */
    if (ok && can_cancel && tgt_depth > 0) {
        for (int j = 0; ok && j < nt; j++) {
            uint64_t bit = (uint64_t)1 << (j % 64);
            if (!(analysis->required[(size_t)target * analysis->stride + j / 64] & bit) ||
                dst_filled[j])
            {
                continue;
            }
            int origin = tgt_defs[j];
            if (origin <= 0) {
                continue;
            }
            int producer_pc = def_origin_pc(origin);
            if (_PyIR_HandlerFamily[IR_HANDLER(words[producer_pc])] != IR_FAMILY_ExceptEnter ||
                def_origin_slot(origin) != 1)
            {
                continue;
            }
            int level = -1;
            for (int d = 0; d < tgt_depth; d++) {
                if (tgt_chain[d] == producer_pc + 1) {
                    level = d;
                    break;
                }
            }
            if (level < 0) {
                continue;
            }
            int want_cur = def_origin_make(cur_chain[level] - 1, 1);
            int src = -1;
            for (int s = 0; s < nt; s++) {
                if (!src_used[s] && cur_defs[s] == want_cur) {
                    src = s;
                    break;
                }
            }
            if (src < 0) {
                continue;
            }
            PyValueBorrow val = PyValue_Borrow(frame->slots[nl + src]);
            if (!(PyValue_IsObject(val) &&
                  PyExceptionInstance_Check(PyValue_AsKnownObjectBorrow(val))))
            {
                ok = 0;
                break;
            }
            if (src == j) {
                plan->preserve[j / 64] |= bit;
            }
            else {
                plan->restores[plan->nrestores++] = (_PyFrameJumpRestore){nl + j, nl + src};
            }
            src_used[src] = 1;
            dst_filled[j] = 1;
        }
    }

    /* Pass 4: sibling SpecialLookup(__exit__ / __aexit__) pair transfer when
     * targeting a sibling `with` / `async with`'s normal exit call (e.g.
     * jumping from inside `with CM(2): ... except:` to `with CM(1):`, whose
     * upstream target is the normal `__exit__(None, None, None)` call so
     * `CM(2).__exit__()` runs rather than being skipped).  Jumps directly
     * into the body of a different `with` block remain refused. */
    if (ok && can_cancel && _PyIR_IsCallWord(words[target])) {
        const int special_kinds[2] = {1 /* __exit__ */, 3 /* __aexit__ */};
        SpecialPair *tgt_pairs = NULL;
        SpecialPair *cur_pairs = NULL;
        for (int sk = 0; ok && sk < 2; sk++) {
            int which = special_kinds[sk];
            int ntgt = 0;
            for (int j = 0; j < nt; j++) {
                uint64_t bit = (uint64_t)1 << (j % 64);
                if (!(analysis->required[(size_t)target * analysis->stride + j / 64] & bit) ||
                    dst_filled[j] ||
                    !_PyIR_ReadsHome(&words[target], nl + j))
                {
                    continue;
                }
                int origin = tgt_defs[j];
                if (origin <= 0 || def_origin_slot(origin) != 0) {
                    continue;
                }
                int p = def_origin_pc(origin);
                if (_PyIR_HandlerFamily[IR_HANDLER(words[p])] == IR_FAMILY_SpecialLookup &&
                    (int)IR_D(words[p]) == which)
                {
                    ntgt++;
                }
            }
            if (ntgt == 0) {
                continue;
            }
            if (tgt_pairs == NULL) {
                tgt_pairs = PyMem_New(SpecialPair, (size_t)nt);
                cur_pairs = PyMem_New(SpecialPair, (size_t)nt);
                if (tgt_pairs == NULL || cur_pairs == NULL) {
                    PyMem_Free(tgt_pairs);
                    PyMem_Free(cur_pairs);
                    PyMem_Free(def_origins);
                    PyMem_Free(work);
                    PyMem_Free(scratch);
                    PyMem_Free(err_work);
                    PyMem_Free(src_used);
                    PyMem_Free(dst_filled);
                    PyErr_NoMemory();
                    return -1;
                }
            }
            ntgt = 0;
            for (int j = 0; j < nt; j++) {
                uint64_t bit = (uint64_t)1 << (j % 64);
                if (!(analysis->required[(size_t)target * analysis->stride + j / 64] & bit) ||
                    dst_filled[j] ||
                    !_PyIR_ReadsHome(&words[target], nl + j))
                {
                    continue;
                }
                int origin = tgt_defs[j];
                if (origin <= 0 || def_origin_slot(origin) != 0) {
                    continue;
                }
                int p = def_origin_pc(origin);
                if (_PyIR_HandlerFamily[IR_HANDLER(words[p])] != IR_FAMILY_SpecialLookup ||
                    (int)IR_D(words[p]) != which)
                {
                    continue;
                }
                int want1 = def_origin_make(p, 1);
                int dst1 = -1;
                for (int k = 0; k < nt; k++) {
                    if (!dst_filled[k] && tgt_defs[k] == want1 &&
                        _PyIR_ReadsHome(&words[target], nl + k))
                    {
                        dst1 = k;
                        break;
                    }
                }
                if (dst1 < 0) {
                    ok = 0;
                    break;
                }
                tgt_pairs[ntgt++] = (SpecialPair){p, j, dst1};
            }
            if (!ok) {
                break;
            }
            int ncur = 0;
            for (int s = 0; s < nt; s++) {
                uint64_t bit = (uint64_t)1 << (s % 64);
                if (src_used[s] ||
                    !(analysis->required[(size_t)current * analysis->stride + s / 64] & bit))
                {
                    continue;
                }
                int origin = cur_defs[s];
                if (origin <= 0 || def_origin_slot(origin) != 0) {
                    continue;
                }
                int p = def_origin_pc(origin);
                if (_PyIR_HandlerFamily[IR_HANDLER(words[p])] != IR_FAMILY_SpecialLookup ||
                    (int)IR_D(words[p]) != which)
                {
                    continue;
                }
                if (PyValue_IsNull(frame->slots[nl + s])) {
                    continue;
                }
                int want1 = def_origin_make(p, 1);
                int src1 = -1;
                for (int k = 0; k < nt; k++) {
                    uint64_t kbit = (uint64_t)1 << (k % 64);
                    if (!src_used[k] && cur_defs[k] == want1 &&
                        (analysis->required[(size_t)current * analysis->stride + k / 64] & kbit))
                    {
                        src1 = k;
                        break;
                    }
                }
                if (src1 < 0) {
                    continue;
                }
                cur_pairs[ncur++] = (SpecialPair){p, s, src1};
            }
            if (ntgt > ncur) {
                ok = 0;
                break;
            }
            sort_special_pairs(tgt_pairs, ntgt);
            sort_special_pairs(cur_pairs, ncur);
            for (int k = 0; k < ntgt; k++) {
                int dsts[2] = {tgt_pairs[k].s0, tgt_pairs[k].s1};
                int srcs[2] = {cur_pairs[k].s0, cur_pairs[k].s1};
                for (int m = 0; m < 2; m++) {
                    int d = dsts[m], s = srcs[m];
                    if (s == d) {
                        plan->preserve[d / 64] |= (uint64_t)1 << (d % 64);
                    }
                    else {
                        plan->restores[plan->nrestores++] =
                            (_PyFrameJumpRestore){nl + d, nl + s};
                    }
                    src_used[s] = 1;
                    dst_filled[d] = 1;
                }
            }
        }
        PyMem_Free(tgt_pairs);
        PyMem_Free(cur_pairs);
    }

    for (int j = 0; ok && j < nt; j++) {
        uint64_t bit = (uint64_t)1 << (j % 64);
        if ((analysis->required[(size_t)target * analysis->stride + j / 64] & bit) &&
            !dst_filled[j])
        {
            ok = 0;
            break;
        }
    }

    PyMem_Free(def_origins);
    PyMem_Free(work);
    PyMem_Free(scratch);
    PyMem_Free(err_work);
    PyMem_Free(src_used);
    PyMem_Free(dst_filled);
    return ok;
}

static int
register_context_depth_chain(_PyFrameJumpAnalysis *analysis, int ctx,
                             int chain[CO_MAXBLOCKS])
{
    int rev[CO_MAXBLOCKS];
    int depth = 0;
    int node = ctx;
    while (node > 0) {
        if (depth >= CO_MAXBLOCKS || node > analysis->n) {
            return -1;
        }
        rev[depth++] = node;
        node = analysis->parents[node - 1];
    }
    if (node != 0) {
        return -1;
    }
    for (int i = 0; i < depth; i++) {
        chain[i] = rev[depth - 1 - i];
    }
    return depth;
}

int
_PyFrameJump_Plan(_PyInterpreterFrame *frame, int current, int target,
                     _PyFrameJumpAnalysis *analysis,
                     _PyFrameJumpStoppedState phase, _PyFrameJumpPlan *plan)
{
    bool committed = phase.kind == _PY_FRAME_JUMP_COMMITTED_NEUTRAL ||
                     phase.kind == _PY_FRAME_JUMP_COMMITTED;
    memset(plan->preserve, 0, plan->stride * sizeof(uint64_t));
    plan->nrestores = 0;
    int context = phase.context;
    if (phase.kind == _PY_FRAME_JUMP_COMMITTED &&
        (context != 0 || !analysis->safe[target]))
    {
        /* A pre-site survivor slice cannot prove an already consumed input. */
        return 0;
    }
    bool can_cancel = phase.pc == current &&
        (phase.kind == _PY_FRAME_JUMP_PRE_WORD ||
         (committed && context == 0 && analysis->safe[target]));
    /* Other targets retain the existing strict recipes; the new committed
     * permission does not reconstruct their required protocol roots. */
    int target_ctx = analysis->context[target];
    if (context < 0 || target_ctx < 0 ||
        !register_context_chain(analysis, context, -1) ||
        !register_context_chain(analysis, target_ctx, -1))
    {
        return 0;
    }
    int cur_chain[CO_MAXBLOCKS];
    int tgt_chain[CO_MAXBLOCKS];
    int cur_depth = register_context_depth_chain(analysis, context, cur_chain);
    int tgt_depth = register_context_depth_chain(analysis, target_ctx, tgt_chain);
    if (cur_depth < 0 || tgt_depth < 0 || tgt_depth > cur_depth) {
        return 0;
    }
    int outermost_exited = 0;
    if (context != target_ctx) {
        if (!can_cancel) {
            return 0;
        }
        if (tgt_depth < cur_depth) {
            outermost_exited = cur_chain[tgt_depth];
        }
    }
    if (phase.kind == _PY_FRAME_JUMP_PRE_WORD && phase.pc == current &&
        context == 0 && target_ctx == 0 && analysis->null_states != NULL)
    {
        bool empty_saves = true, has_null = false, compatible = true;
        for (int col = 0; col < analysis->nsave_columns; col++) {
            empty_saves &= phase.save_tops[col] == 0 &&
                analysis->save_tops[(size_t)target * analysis->nsave_columns + col] == 0;
        }
        for (size_t j = 0; j < analysis->stride; j++) {
            uint64_t value = analysis->value_required[(size_t)target * analysis->stride + j];
            uint64_t needs = analysis->null_required[(size_t)target * analysis->stride + j];
            uint64_t all = analysis->required[(size_t)target * analysis->stride + j];
            uint64_t available = analysis->null_states[(size_t)current * analysis->stride + j];
            has_null |= needs != 0;
            compatible &= value == 0 && (all & ~needs) == 0 &&
                          (needs & ~available) == 0;
        }
        for (int j = 0; j < analysis->nt && compatible; j++) {
            if ((analysis->null_required[(size_t)target * analysis->stride + j / 64] &
                 ((uint64_t)1 << (j % 64))) &&
                !PyValue_IsNull(frame->slots[analysis->nl + j]))
            {
                compatible = false;
            }
        }
        if (empty_saves && compatible && has_null) {
            /* A proved NULL input requires no owner to preserve or invent. */
            return 1;
        }
    }
    int restored = register_saved_locals_plan(frame, target, analysis, phase,
                                             can_cancel, plan);
    if (restored <= 0) {
        return restored;
    }
    if (outermost_exited > 0) {
        const int *origins = phase.origins;
        int exc_home = -1;
        for (int j = 0; j < analysis->nt; j++) {
            if (origins[j] == outermost_exited &&
                !plan_uses_src(plan, analysis->nl, j))
            {
                PyValueBorrow value = PyValue_Borrow(frame->slots[analysis->nl + j]);
                if (!PyValue_IsNone(value) &&
                    !(PyValue_IsObject(value) &&
                      PyExceptionInstance_Check(PyValue_AsKnownObjectBorrow(value))))
                {
                    return 0;
                }
                exc_home = analysis->nl + j;
                break;
            }
        }
        if (exc_home < analysis->nl) {
            return 0;
        }
        /* local = -1 encodes restoring tstate->exc_info->exc_value from exc_home. */
        plan->restores[plan->nrestores++] = (_PyFrameJumpRestore){-1, exc_home};
    }
    if (target_ctx == 0) {
        if (can_cancel && analysis->safe[target]) {
            /* Inputs needed only by the skipped operation can be retired.
             * Every target input and protocol obligation was proved above. */
            return 1;
        }
        if (!committed && phase.pc == current) {
            int saved_nrestores = plan->nrestores;
            int preserved = register_preserved_temps_plan(
                frame, current, target, analysis, can_cancel,
                cur_chain, tgt_chain, 0, plan);
            if (preserved != 0) {
                return preserved;
            }
            memset(plan->preserve, 0, plan->stride * sizeof(uint64_t));
            plan->nrestores = saved_nrestores;
        }
        if (outermost_exited > 0) {
            return 0;
        }
        int pair;
        /* The existing FOR dynamic-phase proof has ordinary edges only.
         * Keep that adapter bounded until its own exceptional survival proof
         * is extended; empty inherited recipes already include EH liveness. */
        bool ordinary_anchor = _PyIRSemantic_Stored(
            _PyFrame_GetCode(frame)).exceptions_size == 0;
        int result = register_resume_recipe(frame, current, target, analysis->safe,
                                             analysis->required, ordinary_anchor, &pair);
        if (result > 0 && pair >= 0) {
            for (int h = pair; h < pair + 2; h++) {
                int j = h - analysis->nl;
                plan->preserve[j / 64] |= (uint64_t)1 << (j % 64);
            }
        }
        return result;
    }
    bool forward = target > current;
    if (target == current && !can_cancel) {
        return 0;
    }
    const int *before = phase.origins;
    const int *after = analysis->origins + (size_t)target * analysis->nt;
    for (int d = 0; d < tgt_depth; d++) {
        int cur_node = cur_chain[d];
        int tgt_node = tgt_chain[d];
        int src_j = -1;
        int dst_j = -1;
        /* Prefer an in-place match when both sides use the same slot. */
        for (int j = 0; j < analysis->nt; j++) {
            if (before[j] == cur_node && after[j] == tgt_node &&
                !plan_uses_src(plan, analysis->nl, j) &&
                !plan_fills_temp(plan, analysis->nl, j))
            {
                src_j = dst_j = j;
                break;
            }
        }
        if (src_j < 0 && can_cancel) {
            for (int j = 0; j < analysis->nt; j++) {
                if (before[j] == cur_node &&
                    !plan_uses_src(plan, analysis->nl, j))
                {
                    src_j = j;
                    break;
                }
            }
            for (int j = 0; j < analysis->nt; j++) {
                if (after[j] == tgt_node &&
                    !plan_fills_temp(plan, analysis->nl, j))
                {
                    dst_j = j;
                    break;
                }
            }
        }
        if (src_j < 0 || dst_j < 0) {
            return 0;
        }
        PyValueBorrow value = PyValue_Borrow(frame->slots[analysis->nl + src_j]);
        if (!PyValue_IsNone(value) &&
            !(PyValue_IsObject(value) &&
              PyExceptionInstance_Check(PyValue_AsKnownObjectBorrow(value))))
        {
            return 0;
        }
        if (src_j == dst_j) {
            plan->preserve[dst_j / 64] |= (uint64_t)1 << (dst_j % 64);
        }
        else {
            plan->restores[plan->nrestores++] =
                (_PyFrameJumpRestore){analysis->nl + dst_j, analysis->nl + src_j};
        }
    }
    if (!committed && phase.pc == current) {
        bool extra_needed = false;
        for (int j = 0; j < analysis->nt; j++) {
            uint64_t bit = (uint64_t)1 << (j % 64);
            if ((analysis->required[(size_t)target * analysis->stride + j / 64] & bit) &&
                !plan_fills_temp(plan, analysis->nl, j))
            {
                extra_needed = true;
                break;
            }
        }
        if (extra_needed) {
            int preserved = register_preserved_temps_plan(
                frame, current, target, analysis, can_cancel,
                cur_chain, tgt_chain, tgt_depth, plan);
            if (preserved <= 0) {
                return preserved;
            }
        }
    }
    for (int j = 0; j < analysis->nt; j++) {
        uint64_t bit = (uint64_t)1 << (j % 64);
        bool tgt_need = (analysis->required[(size_t)target * analysis->stride + j / 64] & bit) != 0;
        bool cur_need = !can_cancel &&
            (analysis->required[(size_t)current * analysis->stride + j / 64] & bit) != 0;
        if ((tgt_need || cur_need) && !plan_fills_temp(plan, analysis->nl, j)) {
            if (can_cancel && tgt_need && !cur_need &&
                analysis->null_states != NULL && analysis->null_required != NULL &&
                analysis->value_required != NULL &&
                !(analysis->value_required[(size_t)target * analysis->stride + j / 64] & bit) &&
                (analysis->null_required[(size_t)target * analysis->stride + j / 64] & bit))
            {
                continue;
            }
            return 0;
        }
    }
    if (can_cancel || outermost_exited > 0 || target == current) {
        return 1;
    }
    return register_caught_slice(_PyFrame_GetCode(frame), analysis, plan,
                                  current, target, target_ctx, forward);
}
