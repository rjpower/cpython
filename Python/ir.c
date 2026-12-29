/*
 * Register IR word decoding, _PyCodeExec instantiation, and feedback
 * initialization, bridging immutable _PyCodeIR (Include/internal/pycore_ir.h)
 * to mutable per-execution images.
 *
 * First execution lowers stack bytecode (_PyIR_LowerCode()) into words and
 * initial feedback kept on PyCodeObject, then copies them into _PyCodeExec
 * (_PyCode_GetExec()) where specialization and instrumentation rewrite only
 * handlers and feedback. Opargs, targets, and generic handlers are always
 * decoded from the code object's immutable _PyCodeIR words.
 */

#define NEED_IR_METADATA            // defines _PyIR_Formats, _PyIR_OnlyNames
#include "Python.h"

#include "pycore_backoff.h"         // adaptive_counter_warmup()
#include "pycore_cell.h"            // PyCell_GET_VALUE()
#include "pycore_ceval.h"           // _PyEvalActivation
#include "pycore_classobject.h"     // PyMethod_GET_FUNCTION()
#include "pycore_code.h"            // PyCodeObject
#include "pycore_descrobject.h"     // _PyPropertyObject
#include "pycore_dict.h"            // DK_IS_UNICODE(), _PyDict_NextBorrowed()
#include "pycore_flowgraph.h"        // _PyCfg_LowerCode()
#include "pycore_function.h"        // PyFunction_GET_CODE(), _PyClassMethod_GetFunc()
#include "pycore_global_strings.h"  // _Py_ID()
#include "pycore_regcfg.h"           // _PyIR_Assemble()
#include "pycore_critical_section.h" // Py_BEGIN_CRITICAL_SECTION()
#include "pycore_interpframe.h"     // _PyFrame_GetCode()
#include "pycore_ir.h"
#include "pycore_ir_exception.h"     // _PyIR_RECOVERY_RECORD
#include "pycore_ir_outcomes.h"      // _PyIR_WordHomes(), _PyIR_HomeCode()
#include "pycore_ir_source.h"        // _PyIR_POSITION_RECORD
#include "pycore_jit.h"              // _PyJit_FreeUnits()
#include "pycore_jit_trace.h"        // _PyTrace_CodeObserved()
#include "pycore_moduleobject.h"    // PyModuleObject
#include "pycore_object.h"          // _PyObject_GetManagedDict(), _PyObject_InlineValues()
#include "pycore_opcode_metadata.h" // _PyOpcode_Deopt
#include "pycore_pyatomic_ft_wrappers.h"
#include "pycore_pyhash.h"          // _PyHash_MixIndex()
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"    // _PyRop_SelectReturn(), ROP_HANDLER_*
#include "pycore_tuple.h"           // PyTuple_GET_VALUE()
#include "pycore_typeobject.h"      // _PyType_GetDict()
#include "pycore_unicodeobject.h"   // _PyUnicode_Equal()
#include "pycore_value.h"
#include "pycore_weakref.h"         // _PyWeakref_GET_REF()

#include <math.h>                   // isnan()
#include <string.h>                 // strcmp()

static_assert(sizeof(_PyCodeExec) % sizeof(_PyIRWord) == 0,
              "words must follow the header aligned");
static_assert(sizeof(_PyCodeExec) - offsetof(_PyCodeExec, nfixed) ==
              sizeof(uint32_t),
              "keep the fixed-slot-count offset relative to executing words");
static_assert(sizeof(_PyFbBlock) % sizeof(_PyIRWord) == 0,
              "entries must follow the feedback header aligned");
static_assert(sizeof(_PyFbHeader) == IR_FB_FIRST_UNIT << IR_FB_UNIT_SHIFT,
              "entry 0 is the header");
static_assert(sizeof(_PyFbUnary) % 8 == 0 && sizeof(_PyFbBinary) % 8 == 0
              && sizeof(_PyFbAttr) % 8 == 0 && sizeof(_PyFbGlobal) % 8 == 0
              && sizeof(_PyFbCall) % 8 == 0
              && sizeof(_PyFbCompare) % 8 == 0 && sizeof(_PyFbContains) % 8 == 0,
              "entries are whole units");
static_assert(FB_COUNTER < 16 && FB_CONTAINS < 16, "a kind has 4 bits in co_fbinit");


/* Decoding */

const char *
_PyIR_HandlerName(int handler)
{
    assert(handler >= 0 && handler < IR_NUM_HANDLERS);
    return _PyIR_OnlyNames[handler];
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
        case _PyIR_LOC_AB:
            return IR_AB(word);
        case _PyIR_LOC_BC:
            return IR_BC(word);
        case _PyIR_LOC_ABC:
            return (uint32_t)(word >> 16);
        default:
            Py_UNREACHABLE();
    }
}

uint32_t
_PyIR_LookupWideKwNames(const PyCodeObject *co, const _PyIRWord *head)
{
    assert(co != NULL);
    const _PyCodeIR *ir = co->_co_ir;
    assert(ir != NULL && ir->wide_kwnames != NULL && ir->nwide_kwnames > 0);
    uint32_t wi = UINT32_MAX;
    const _PyCodeExec *exec = co->_co_exec;
    if (exec != NULL && head >= exec->words &&
        head < exec->words + exec->nwords)
    {
        wi = (uint32_t)(head - exec->words);
    }
    else if (head >= ir->words && head < ir->words + ir->nwords) {
        wi = (uint32_t)(head - ir->words);
    }
    else {
        Py_UNREACHABLE();
    }
    uint32_t lo = 0, hi = ir->nwide_kwnames;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t mw = ir->wide_kwnames[mid].word;
        if (mw == wi) {
            return ir->wide_kwnames[mid].const_idx;
        }
        if (mw < wi) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    Py_UNREACHABLE();
}

int
_PyIR_FieldOparg(_PyIRWord word)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (fmt->imm == _PyIR_LOC_NONE) {
        return 0;
    }
    assert(fmt->imm != _PyIR_LOC_FBARG);
    if (_PyIR_CALL_SHAPED(fmt->operands)) {
        // The oparg of the stack instruction: the number of arguments
        return fmt->operands == _PyIR_OPERANDS_EX
            ? 0 : _PyIR_CallSlotOperands(word) - _PyIR_CallHasSelf(word);
    }
    if ((fmt->flags & _PyIR_FORWARD) && fmt->target == _PyIR_LOC_NONE) {
        return IR_DS(word);
    }
    return (int)read_field(word, fmt->imm);
}

int
_PyCode_FbOrdinal(PyCodeObject *co, uint32_t unit)
{
    return _PyIR_FbFind(_PyCode_IR(co)->fbinit, (int)_PyCode_IR(co)->nfeedback, unit);
}

uint32_t
_PyCode_FbUnits(PyCodeObject *co)
{
    return (int)_PyCode_IR(co)->nfeedback ? _PyIR_FBINIT_ARG(_PyCode_IR(co)->fbinit[0]) : 0;
}

int
_PyCode_InstrFbIndex(PyCodeObject *co, int i)
{
    assert(i >= 0 && i < _PyCode_IRSize(co));
    _PyIRWord word = _PyCode_IRWords(co)[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (fmt->fb == _PyIR_LOC_NONE) {
        if (fmt->fixed_words == 0) {
            return -1;
        }
        // An arm's entry is P0 of its first operand word
        return (int)(_PyCode_IRWords(co)[i + 1] & 0xFFFF);
    }
    return (int)read_field(word, fmt->fb);
}

int
_PyCode_InstrOparg(PyCodeObject *co, int i)
{
    assert(i >= 0 && i < _PyCode_IRSize(co));
    _PyIRWord word = _PyCode_IRWords(co)[i];
    int handler = IR_HANDLER(word);
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    switch (fmt->imm) {
        case _PyIR_LOC_NONE:
            return 0;
        case _PyIR_LOC_FBARG: {
            // The sites that need the operation have an entry of their own
            int i = _PyCode_FbOrdinal(co, read_field(word, fmt->fb));
            assert(i > 0);
            return (int)_PyIR_FBINIT_ARG(_PyCode_IR(co)->fbinit[i]);
        }
        default:
            if ((fmt->flags & _PyIR_FORWARD) && fmt->target == _PyIR_LOC_NONE) {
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
        return i + 1 + _PyIR_FormatDistance(fmt, _PyCode_IRWords(co)[i]);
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
    return _PyIR_FbEntry(exec->words, (uint32_t)fb);
}

int
_PyCode_IsTrailing(PyCodeObject *co, int i)
{
    return (_PyIR_HandlerFlags[_PyCode_InstrHandler(co, i)] & _PyIR_H_TRAILING) != 0;
}



/* The executing copy */

/* word, with the dst of a discarded result (IR_NO_DST) replaced by the
 * frame's discard slot, which handlers write like a local. */
static _PyIRWord
exec_discard_slot(_PyIRWord word, uint32_t discard)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(word));
    if (!_PyIR_HasDst(fmt)) {
        return word;
    }
    for (int r = 0; r < 4; r++) {
        int shift = 16 + 12 * r;
        if (_PyIR_RoleOf(fmt, r) == _PyIR_ROLE_DST &&
            ((word >> shift) & IR_FIELD_MAX) == IR_NO_DST)
        {
            return (word & ~((_PyIRWord)IR_FIELD_MAX << shift)) |
                   ((_PyIRWord)discard << shift);
        }
    }
    return word;
}

void
_PyIR_BakeExecWords(const _PyIRWord *source, uint32_t nwords,
                    uint32_t nfixed, _PyIRWord *dst, uint8_t *has_loop_out)
{
    uint32_t discard = nfixed - 1;
    uint8_t has_loop = 0;
    for (uint32_t i = 0; i < nwords; ) {
        _PyIRWord src = source[i];
        assert(!(src & IR_F_LOCAL_MASK));
        int src_h = IR_HANDLER(src);
        int wlen = _PyIR_WordLength(src);
        _PyIRWord w = exec_discard_slot(src, discard);
        w |= _PyIR_ExecLocalFlags(w, nfixed);
        /* An arm with slot-class members runs the member its flags select */
        uint32_t h = (uint32_t)_PyIR_LocalsArm(src_h, w);
        w = (w & ~(_PyIRWord)IR_HANDLER_MASK) | (_PyIRWord)h;
        dst[i] = w;
        if (h == ROP_HANDLER_Jump_Warm || h == ROP_HANDLER_Jump_Poll) {
            has_loop = 1;
        }
        if (wlen > 1) {
            if (_PyIR_HandlerHasOperands(src_h)) {
                /* A call is a head and its operand words, whose fields name
                 * its operands. */
                for (int k = 1; k < wlen; k++) {
                    _PyIRWord osrc = source[i + k];
                    assert(!(osrc & IR_F_LOCAL_MASK));
                    _PyIRWord ow = exec_discard_slot(osrc, discard);
                    ow |= _PyIR_ExecLocalFlags(ow, nfixed);
                    ow = (ow & ~(_PyIRWord)IR_HANDLER_MASK)
                         | (_PyIRWord)_PyIR_LocalsArm(IR_HANDLER(ow), ow);
                    dst[i + k] = ow;
                }
                dst[i] = (w & ~(IR_F_CALL_OWES_CALLABLE | IR_F_CALL_OWES_OPERANDS))
                         | _PyIR_ExecCallFlags(&dst[i], nfixed);
            }
            else {
                /* An arm's fixed operand words are payload: no handler field,
                 * no slot flags. */
                for (int k = 1; k < wlen; k++) {
                    dst[i + k] = source[i + k];
                }
            }
        }
        else if (_PyIR_HandlerHasOperands(h)) {
            dst[i] = (w & ~(IR_F_CALL_OWES_CALLABLE | IR_F_CALL_OWES_OPERANDS))
                     | _PyIR_ExecCallFlags(&dst[i], nfixed);
        }
        i += (uint32_t)wlen;
    }
    if (has_loop_out != NULL) {
        *has_loop_out = has_loop;
    }
}

int
_PyIR_FoldOneshotFeedback(_PyIRWord *words, uint32_t nwords,
                          uint32_t *nfeedback_io, uint32_t *fbinit)
{
    if (*nfeedback_io <= 1) {
        return 0;
    }
    int has_fb = 0;
    for (uint32_t i = 0; i < nwords; ) {
        _PyIRWord w = words[i];
        int h = IR_HANDLER(w);
        if (h == ROP_HANDLER_Jump_Warm || h == ROP_HANDLER_Jump_Poll) {
            return 0;
        }
        const _PyIRFormat *fmt = _PyIR_FormatOf(h);
        if (fmt->imm == _PyIR_LOC_FBARG) {
            /* Semantic operation lives in fb->arg; private entry is required. */
            return 0;
        }
        if (fmt->fb != _PyIR_LOC_NONE || fmt->fixed_words != 0) {
            has_fb = 1;
        }
        i += (uint32_t)_PyIR_WordLength(w);
    }
    if (!has_fb) {
        return 0;
    }
    for (uint32_t i = 0; i < nwords; ) {
        _PyIRWord w = words[i];
        int h = IR_HANDLER(w);
        const _PyIRFormat *fmt = _PyIR_FormatOf(h);
        if (fmt->fb >= _PyIR_LOC_A && fmt->fb <= _PyIR_LOC_D) {
            int shift = 16 + 12 * (fmt->fb - _PyIR_LOC_A);
            words[i] = (w & ~((_PyIRWord)IR_FIELD_MAX << shift)) |
                       ((_PyIRWord)IR_FB_SHARED << shift);
        }
        else if (fmt->fb == _PyIR_LOC_NONE && fmt->fixed_words != 0) {
            words[i + 1] = (_PyIRWord)IR_FB_SHARED;
        }
        i += (uint32_t)_PyIR_WordLength(w);
    }
    *nfeedback_io = 1;
    fbinit[0] = _PyIR_FBINIT(FB_COUNTER, IR_FB_SHARED, IR_FB_FIRST_UNIT);
    return 1;
}

static _PyCodeExec *
make_exec(PyCodeObject *co, const _PyCodeIR *ir)
{
    Py_ssize_t nwords = ir->nwords;
    int nfb = (int)ir->nfeedback;
    size_t words_size = (size_t)nwords * sizeof(_PyIRWord);
    size_t fb_size = nfb
        ? sizeof(_PyFbBlock) + ((size_t)_PyCode_FbUnits(co) << IR_FB_UNIT_SHIFT)
        : 0;
    // The image of the constant slots follows the words
    int nconst = (int)ir->nconst;
    // The image has an even number of entries: the fill copies two at a
    // time, and the entry after an odd count is NULL
    size_t image_size = (size_t)(nconst + (nconst & 1)) * sizeof(PyValue);
    // Feedback entries hold borrowed pointers only.
    char *base = _PyMem_NoScanMalloc(
        fb_size + sizeof(_PyCodeExec) + words_size + image_size);
    if (base == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    _PyCodeExec *exec = (_PyCodeExec *)(base + fb_size);
    _PyIRWord *words = (_PyIRWord *)(exec + 1);
    *exec = (_PyCodeExec){
        .words = words,
        .code = co,
        .nwords = (uint32_t)nwords,
        .nfixed = ir->nfixed,
        .first_traceable = ir->first_traceable,
        .nconst = (uint16_t)nconst,
    };
    // Without constants the block is empty and begins at the discard slot
    exec->const_first = nconst > 0
        ? (uint16_t)ir->const_first
        : (uint16_t)(ir->nfixed - 1);
    if (nconst > 0) {
        // The frames borrow these: they are inline or immortal
        PyValueBorrow *values =
            (PyValueBorrow *)((char *)words + words_size);
        for (int j = 0; j < nconst; j++) {
            values[j] = ir->const_values[j];
        }
        if (nconst & 1) {
            values[nconst] = PyValue_Borrow(PyValue_NULL);
        }
        exec->const_image = values;
    }
    if (ir->exec_words != NULL) {
        /* Pre-baked executing words from build-time frozen IR: single memcpy. */
        memcpy(words, ir->exec_words, words_size);
        exec->jit_has_loop = (ir->flags & _PyIR_CODE_HAS_LOOP) != 0;
    }
    else {
        _PyIR_BakeExecWords(ir->words, (uint32_t)nwords, exec->nfixed,
                            words, &exec->jit_has_loop);
    }
    if (fb_size == 0) {
        return exec;
    }
    memset(base, 0, fb_size);
    _PyIR_FbBlock(words)->size = (uint32_t)fb_size;
    // The shared entry is a header only and never specialises: its counter
    // never triggers
    _PyFbHeader *shared = _PyIR_FbEntry(words, IR_FB_SHARED);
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
    const uint32_t *fbinit = ir->fbinit;
    for (int i = 1; i < nfb; i++) {
        _PyFbHeader *h = _PyIR_FbEntry(words, _PyIR_FBINIT_FIELD(fbinit[i]));
        h->kind = (uint8_t)_PyIR_FBINIT_KIND(fbinit[i]);
        h->counter = counter;
        h->arg = _PyIR_FBINIT_ARG(fbinit[i]);
    }
    return exec;
}

/* The exec registry (PyInterpreterState.code_execs) */

static void
register_exec(PyInterpreterState *interp, _PyCodeExec *exec)
{
    _PyCodeExecLink *head = &interp->code_execs;
    HEAD_LOCK(interp->runtime);
    exec->registry.prev = head;
    exec->registry.next = head->next;
    head->next->prev = &exec->registry;
    head->next = &exec->registry;
    HEAD_UNLOCK(interp->runtime);
}

static void
unregister_exec(_PyCodeExec *exec)
{
    _PyCodeExecLink *link = &exec->registry;
    if (link->next == NULL || link->next == link) {
        // Made by a test's evaluator, never registered, or already unregistered
        return;
    }
    HEAD_LOCK(&_PyRuntime);
    link->prev->next = link->next;
    link->next->prev = link->prev;
    link->prev = link->next = link;
    HEAD_UNLOCK(&_PyRuntime);
}

void
_PyIR_InitExecRegistry(PyInterpreterState *interp)
{
    interp->code_execs.prev = interp->code_execs.next = &interp->code_execs;
}

/* The interpreter goes: the code objects that outlive it (immortal ones)
 * leave its list, so that their deallocation unlinks nothing of it */
void
_PyIR_FiniExecRegistry(PyInterpreterState *interp)
{
    _PyCodeExecLink *head = &interp->code_execs;
    HEAD_LOCK(interp->runtime);
    while (head->next != head) {
        _PyCodeExecLink *link = head->next;
        head->next = link->next;
        link->prev = link->next = link;
    }
    head->prev = head;
    HEAD_UNLOCK(interp->runtime);
}

#define EXEC_OF_LINK(L) \
    ((_PyCodeExec *)((char *)(L) - offsetof(_PyCodeExec, registry)))

/* A PEP 523 hook was installed: every word that enters a frame in place
 * (an `in_place` arm) runs its family's generic arm from now on, which
 * calls through the hook.  A unit's copy of such a word is diverted to the
 * evaluator (_PyJit_MarkWordChanged()), so that a frame running in the unit
 * leaves it there.  The world is stopped, or the caller holds the GIL. */
void
_PyIR_DespecializeInPlace(PyInterpreterState *interp)
{
    _PyCodeExecLink *head = &interp->code_execs;
    HEAD_LOCK(interp->runtime);
    for (_PyCodeExecLink *l = head->next; l != head; l = l->next) {
        _PyCodeExec *exec = EXEC_OF_LINK(l);
        for (uint32_t i = 0; i < exec->nwords;
             i += _PyIR_WordLength(exec->words[i]))
        {
            int handler = IR_HANDLER(exec->words[i]);
            if (handler < ROP_FIRST_HANDLER ||
                handler >= ROP_FIRST_HANDLER + ROP_NUM_ARMS ||
                !_PyRop_Arms[handler - ROP_FIRST_HANDLER].in_place)
            {
                continue;
            }
            int generic = _PyCode_InstrHandler(exec->code, (int)i);
            _PyIR_SetHandler(&exec->words[i],
                             _PyIR_LocalsArm(generic, exec->words[i]));
#ifdef _PY_JIT_SUPPORTED
            if (exec->jit_unit != NULL) {
                _PyJit_MarkWordChanged(exec, &exec->words[i], 0);
            }
#endif
        }
#ifdef _PY_JIT_SUPPORTED
        /* Retire live Method-JIT units so inlined or direct call paths (such as
         * inlined Call.Generic sites) cannot bypass an active PEP 523 hook. */
        if (exec->jit_unit != NULL) {
            _PyJit_Retire(exec);
        }
#endif
    }
    HEAD_UNLOCK(interp->runtime);
}

/* Word 0 of exec: Start.Frame while its code's instrumentation is current
 * and the code is not observed (the code's version, which carries the
 * observed mark, equals the interpreter's), else Start.Resume, whose start
 * always runs the entry RESUME (Python/register_ops/resume.rop).  A unit's
 * copy of the word is diverted when the word changes. */
void
_PyIR_SetStartWord(_PyCodeExec *exec, PyInterpreterState *interp)
{
    if (!_PyIR_StartWords(exec->words)) {
        return;
    }
    uintptr_t version =
        _Py_atomic_load_uintptr_relaxed(&interp->ceval.instrumentation_version);
    int want = FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(
                   exec->code->_co_instrumentation_version) == version
               ? ROP_HANDLER_Start_Frame : ROP_HANDLER_Start_Resume;
    if (IR_HANDLER(exec->words[0]) == want) {
        return;
    }
    _PyIR_SetHandler(&exec->words[0], want);
#ifdef _PY_JIT_SUPPORTED
    if (exec->jit_unit != NULL) {
        _PyJit_MarkWordChanged(exec, &exec->words[0], 1);
    }
    _PyJit_SyncEntry0(exec);
#endif
}

/* The interpreter's instrumentation version changed: the start of every
 * code runs its entry RESUME, which instruments it, until the code is
 * current again.  The world is stopped. */
void
_PyIR_StartsStale(PyInterpreterState *interp)
{
    _PyCodeExecLink *head = &interp->code_execs;
    HEAD_LOCK(interp->runtime);
    for (_PyCodeExecLink *l = head->next; l != head; l = l->next) {
        _PyIR_SetStartWord(EXEC_OF_LINK(l), interp);
    }
    HEAD_UNLOCK(interp->runtime);
}

/* Lowering needs no GC allocation and no Python code, so it cannot re-enter
 * itself on the same code object. */
static _PyCodeIR *
lower_code_with_mode(PyCodeObject *co, int fast_lower)
{
    _PyRegCfg *cfg;
    _PyCodeIR *ir = NULL;
    if (_PyCfg_LowerCode(co, fast_lower, &cfg) == 0) {
        if (_PyIR_Assemble(co, cfg, &ir) < 0) {
            ir = NULL;
        }
        else if (ir != NULL && cfg->fast_lower) {
            ir->flags |= _PyIR_CODE_FAST_LOWERED;
        }
        _PyRegCfg_Free(cfg);
    }
    if (ir == NULL) {
        _PyErr_FormatNote("while lowering %U (%U:%d) to the register IR",
                          co->co_qualname, co->co_filename, co->co_firstlineno);
        return NULL;
    }
    return ir;
}

static _PyCodeIR *
lower_code_for_pyc(PyCodeObject *co)
{
    _PyRegCfg *cfg;
    _PyCodeIR *ir = NULL;
    if (_PyCfg_LowerCode(co, 0, &cfg) == 0) {
        cfg->pyc_intern_immortal = 1;
        if (_PyIR_Assemble(co, cfg, &ir) < 0) {
            ir = NULL;
        }
        _PyRegCfg_Free(cfg);
    }
    if (ir == NULL) {
        PyErr_Clear();
    }
    return ir;
}

static int
pyc_code_has_mortal_interned_const(const PyCodeObject *co)
{
    PyObject *consts = co->co_consts;
    Py_ssize_t nc = PyTuple_GET_SIZE(consts);
    for (Py_ssize_t i = 0; i < nc; i++) {
        PyValueBorrow item = PyTuple_GET_VALUE(consts, i);
        if (PyValue_IsObject(item) && PyValue_RefcountOnObject(item)) {
            PyObject *obj = PyValue_AsKnownObjectBorrow(item);
            if (PyUnicode_CheckExact(obj) && PyUnicode_CHECK_INTERNED(obj)) {
                return 1;
            }
        }
    }
    return 0;
}

_PyCodeIR *
_PyIR_LowerCodeNoConst(PyCodeObject *co)
{
    _PyRegCfg *cfg;
    _PyCodeIR *ir = NULL;
    if (_PyCfg_LowerCode(co, 0, &cfg) == 0) {
        cfg->no_const_slots = 1;
        if (_PyIR_Assemble(co, cfg, &ir) < 0) {
            ir = NULL;
        }
        _PyRegCfg_Free(cfg);
    }
    if (ir == NULL) {
        _PyErr_FormatNote("while lowering %U (%U:%d) to the register IR",
                          co->co_qualname, co->co_filename, co->co_firstlineno);
        return NULL;
    }
    return ir;
}

static inline uint64_t
fnv1a_u64(uint64_t h, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        h ^= (v >> (i * 8)) & 0xFFu;
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static inline void
frozen_hash_mix_u64(uint64_t *h1, uint64_t *h2, uint64_t v)
{
    uint64_t a = *h1 ^ v;
    a *= UINT64_C(0x9e3779b185ebca87);
    a ^= a >> 31;
    uint64_t b = *h2 ^ (v + UINT64_C(0x9e3779b97f4a7c15));
    b *= UINT64_C(0xc2b2ae3d27d4eb4f);
    b ^= b >> 29;
    *h1 = a;
    *h2 = b;
}

static inline void
frozen_hash_mix_bytes(uint64_t *h1, uint64_t *h2, const uint8_t *data, size_t len)
{
    frozen_hash_mix_u64(h1, h2, (uint64_t)len);
    size_t i = 0;
    for (; i + 8u <= len; i += 8u) {
        uint64_t w;
        memcpy(&w, data + i, sizeof(w));
        frozen_hash_mix_u64(h1, h2, w);
    }
    if (i < len) {
        uint64_t tail = 0;
        memcpy(&tail, data + i, len - i);
        frozen_hash_mix_u64(h1, h2, tail);
    }
}

#define _PyFROZEN_IR_SCHEMA_VERSION 5u

uint64_t
_PyFrozenIR_SchemaHash(void)
{
    static uint64_t cached_hash = 0;
    static int cached_ready = 0;
    if (_Py_atomic_load_int_acquire(&cached_ready)) {
        return _Py_atomic_load_uint64_relaxed(&cached_hash);
    }
    uint64_t h = UINT64_C(14695981039346656037);
    h = fnv1a_u64(h, (uint64_t)_PyFROZEN_IR_SCHEMA_VERSION);
    h = fnv1a_u64(h, (uint64_t)sizeof(_PyCodeIR));
    h = fnv1a_u64(h, (uint64_t)sizeof(_PyIRScope));
    h = fnv1a_u64(h, (uint64_t)sizeof(_PyIRFormat));
    h = fnv1a_u64(h, (uint64_t)IR_NUM_HANDLERS);
    h = fnv1a_u64(h, (uint64_t)ROP_NUM_ARMS);
    h = fnv1a_u64(h, (uint64_t)IR_MAX_SLOTS);
    h = fnv1a_u64(h, (uint64_t)IR_MAX_FORWARD);
    h = fnv1a_u64(h, (uint64_t)_PyIR_RECOVERY_RECORD);
    h = fnv1a_u64(h, (uint64_t)_PyIR_POSITION_RECORD);
    for (int i = 0; i < IR_NUM_HANDLERS; i++) {
        const _PyIRFormat *f = &_PyIR_Formats[i];
        h = fnv1a_u64(h, ((uint64_t)f->flags << 48) |
                         ((uint64_t)f->effects << 32) |
                         ((uint64_t)f->roles[0] << 24) |
                         ((uint64_t)f->roles[1] << 16) |
                         ((uint64_t)f->roles[2] << 8) |
                         (uint64_t)f->roles[3]);
        h = fnv1a_u64(h, ((uint64_t)f->imm << 56) |
                         ((uint64_t)f->fb << 48) |
                         ((uint64_t)f->target << 40) |
                         ((uint64_t)f->operands << 32) |
                         ((uint64_t)f->fixed_words << 24) |
                         ((uint64_t)f->fb_size << 16) |
                         ((uint64_t)f->fb_kind << 8) |
                         (uint64_t)f->transfer_kind);
        h = fnv1a_u64(h, ((uint64_t)f->word_flags << 32) |
                         ((uint64_t)f->group << 24) |
                         ((uint64_t)f->normal << 16) |
                         ((uint64_t)f->vacant << 8) |
                         (uint64_t)f->committed);
        h = fnv1a_u64(h, ((uint64_t)f->edges << 32) |
                         (uint64_t)f->events);
    }
    _Py_atomic_store_uint64_relaxed(&cached_hash, h);
    _Py_atomic_store_int_release(&cached_ready, 1);
    return h;
}

void
_PyFrozenIR_CodeHash(PyCodeObject *co, uint64_t *h1_out, uint64_t *h2_out)
{
    uint64_t h1 = UINT64_C(0xcbf29ce484222325);
    uint64_t h2 = UINT64_C(0x9e3779b97f4a7c15);
    const uint8_t *code = (const uint8_t *)_PyCode_CODE(co);
    size_t code_len = (size_t)Py_SIZE(co) * sizeof(_Py_CODEUNIT);
    const uint8_t *exc = (const uint8_t *)PyBytes_AS_STRING(co->co_exceptiontable);
    size_t exc_len = (size_t)PyBytes_GET_SIZE(co->co_exceptiontable);
    const uint8_t *line = (const uint8_t *)PyBytes_AS_STRING(co->co_linetable);
    size_t line_len = (size_t)PyBytes_GET_SIZE(co->co_linetable);

    frozen_hash_mix_u64(&h1, &h2,
                        ((uint64_t)(uint32_t)co->co_firstlineno << 32) |
                        (uint32_t)co->co_flags);
    frozen_hash_mix_u64(&h1, &h2,
                        ((uint64_t)(uint32_t)co->co_nlocalsplus << 32) |
                        ((uint64_t)(uint16_t)co->co_argcount << 16) |
                        (uint16_t)co->co_kwonlyargcount);
    frozen_hash_mix_bytes(&h1, &h2, code, code_len);
    frozen_hash_mix_bytes(&h1, &h2, exc, exc_len);
    frozen_hash_mix_bytes(&h1, &h2, line, line_len);
    frozen_hash_mix_u64(&h1, &h2, h1 ^ (h2 >> 17));
    *h1_out = h1;
    *h2_out = h2;
}

_PyCodeIR *
_PyIR_LowerCode(PyCodeObject *co)
{
    int fast_lower = _PyJit_UseFastLowering(_PyInterpreterState_GET(), co);
    return lower_code_with_mode(co, fast_lower);
}

void
_PyIR_Free(_PyCodeIR *ir)
{
    if (ir == NULL || (ir->flags & _PyIR_CODE_STATIC) != 0) {
        return;
    }
    PyMem_Free(ir);
}

#ifndef Py_GIL_DISABLED
static bool
tstate_has_live_frame(const PyThreadState *ts, const PyCodeObject *co,
                      const _PyIRWord *words)
{
    const _PyThreadStateImpl *impl = (const _PyThreadStateImpl *)ts;
    for (const _PyInterpreterFrame *f = ts->current_frame;
         f != NULL; f = f->previous)
    {
        if (f->f_executable == co || f->ir_words == words) {
            return true;
        }
    }
    for (const _PyEvalActivation *a = impl->eval_activation;
         a != NULL; a = a->previous)
    {
        for (const _PyInterpreterFrame *f = a->entry.frame.previous;
             f != NULL; f = f->previous)
        {
            if (f->f_executable == co || f->ir_words == words) {
                return true;
            }
        }
    }
    return false;
}

static bool
code_has_live_frame(PyInterpreterState *interp, const PyCodeObject *co,
                    const _PyIRWord *words)
{
    /* Check the current thread first without HEAD_LOCK so recursive calls
     * detect their own live frame in O(1) without contending on the runtime
     * thread-list lock. */
    const PyThreadState *cur_ts = _PyThreadState_GET();
    if (cur_ts != NULL && tstate_has_live_frame(cur_ts, co, words)) {
        return true;
    }
    bool found = false;
    HEAD_LOCK(interp->runtime);
    _Py_FOR_EACH_TSTATE_UNLOCKED(interp, ts) {
        if (ts == cur_ts) {
            continue;
        }
        if (tstate_has_live_frame(ts, co, words)) {
            found = true;
            break;
        }
    }
    HEAD_UNLOCK(interp->runtime);
    return found;
}
#endif

_PyCodeExec *
_PyCode_TryUpgradeToOpt(PyInterpreterState *interp, PyCodeObject *co)
{
#ifndef Py_GIL_DISABLED
    if (interp == NULL || co == NULL) {
        return co != NULL ? co->_co_exec : NULL;
    }
    _PyCodeExec *old_exec = co->_co_exec;
    if (old_exec == NULL ||
        (old_exec->jit_lower_flags & _PyEXEC_F_FAST_LOWERED) == 0 ||
        (old_exec->jit_lower_flags & _PyEXEC_F_FAST_PINNED) != 0)
    {
        return old_exec;
    }
    if ((co->co_flags & (CO_OPTIMIZED | CO_GENERATOR | CO_COROUTINE |
                         CO_ASYNC_GENERATOR)) != CO_OPTIMIZED ||
        co->_co_monitoring != NULL ||
        old_exec->observe != NULL ||
        old_exec->trace_entries != NULL ||
        _PyCode_IsObserved(co))
    {
        _PyCode_PinExecImage(old_exec);
        return old_exec;
    }
    /* A live or suspended frame of old_exec depends on co->_co_ir,
     * co->co_framesize, and old_exec's feedback table; defer upgrade until
     * all active and suspended activations drain. */
    if (old_exec->jit_pending_frames != 0 ||
        code_has_live_frame(interp, co, old_exec->words) ||
        _PyEval_HasSuspendedActivations(interp))
    {
        return old_exec;
    }
    _PyCodeIR *new_ir = lower_code_with_mode(co, 0);
    if (new_ir == NULL) {
        PyErr_Clear();
        return old_exec;
    }
    _PyCodeIR *old_ir = co->_co_ir;
    co->_co_ir = new_ir;
    _PyCodeExec *new_exec = make_exec(co, new_ir);
    if (new_exec == NULL) {
        co->_co_ir = old_ir;
        _PyIR_Free(new_ir);
        PyErr_Clear();
        return old_exec;
    }
    new_exec->jit_heat = old_exec->jit_heat;
    new_exec->jit_switch_boundary =
        FT_ATOMIC_LOAD_UINT8_RELAXED(old_exec->jit_switch_boundary);
    new_exec->jit_state.feedback_changes = old_exec->jit_state.feedback_changes;
    new_exec->jit_state.last_fb_heat = old_exec->jit_state.last_fb_heat;
    co->co_framesize = (int)new_ir->nslots + FRAME_SPECIALS_SIZE;
    _PyIR_SetStartWord(new_exec, interp);
    register_exec(interp, new_exec);
    if (old_exec->jit_unit != NULL ||
        old_exec->jit_live_tracked != 0 ||
        old_exec->jit_call_sites != NULL)
    {
        _PyJit_RetireUnitForUpgrade(old_exec);
    }
    /* Unlink any traces that inlined old_exec->words before replacing it. */
    _PyTrace_CodeObserved(interp, old_exec);
    /* Retain retired FAST exec + IR on new_exec until code_dealloc
     * (_PyCode_ClearExec) so execution-image storage outlives any pointer
     * derived from old_exec->words. */
    old_exec->retired_ir = old_ir;
    new_exec->retired_exec = old_exec;
    FT_ATOMIC_STORE_PTR_RELEASE(co->_co_exec, new_exec);
    unregister_exec(old_exec);
    if (old_ir->nfeedback) {
        _PyFbBlock *block = _PyIR_FbBlock(old_exec->words);
        _PyFb_Clear(block);
    }
    return new_exec;
#else
    return co != NULL ? co->_co_exec : NULL;
#endif
}

void
_PyCode_RequestOptUpgradeAll(PyInterpreterState *interp)
{
#ifndef Py_GIL_DISABLED
    if (interp == NULL) {
        return;
    }
    _PyCodeExecLink *head = &interp->code_execs;
    HEAD_LOCK(interp->runtime);
    for (_PyCodeExecLink *link = head->next; link != head; link = link->next) {
        _PyCodeExec *exec = (_PyCodeExec *)((char *)link - offsetof(_PyCodeExec, registry));
        if ((exec->jit_lower_flags &
             (_PyEXEC_F_FAST_LOWERED | _PyEXEC_F_FAST_PINNED)) ==
            _PyEXEC_F_FAST_LOWERED)
        {
            exec->jit_lower_flags |= _PyEXEC_F_OPT_UPGRADE;
        }
    }
    HEAD_UNLOCK(interp->runtime);
#else
    (void)interp;
#endif
}

void
_PyCode_MarkResumeQuickenedWord(_PyCodeExec *exec, uint32_t idx)
{
    if (exec == NULL || idx >= exec->nwords) {
        return;
    }
    if (idx < 64) {
        uint64_t bit = 1ULL << idx;
        uint64_t cur = FT_ATOMIC_LOAD_UINT64_RELAXED(exec->resume_quickened_mask);
        if (!(cur & bit)) {
#ifdef Py_GIL_DISABLED
            _Py_atomic_or_uint64(&exec->resume_quickened_mask, bit);
#else
            exec->resume_quickened_mask = cur | bit;
#endif
        }
        return;
    }
    uint32_t ext_bit = idx - 64;
    uint32_t byte_idx = ext_bit >> 3;
    uint8_t mask = (uint8_t)(1u << (ext_bit & 7));
    uint8_t *ext = (uint8_t *)FT_ATOMIC_LOAD_PTR_ACQUIRE(exec->resume_quickened_ext);
    if (ext == NULL) {
        size_t nbytes = ((size_t)(exec->nwords - 64) + 7) >> 3;
        uint8_t *buf = PyMem_Calloc(nbytes, 1);
        if (buf == NULL) {
            return;
        }
#ifdef Py_GIL_DISABLED
        uint8_t *expected = NULL;
        if (!_Py_atomic_compare_exchange_ptr(&exec->resume_quickened_ext, &expected, buf)) {
            PyMem_Free(buf);
            ext = expected;
        }
        else {
            ext = buf;
        }
#else
        exec->resume_quickened_ext = buf;
        ext = buf;
#endif
    }
    uint8_t cur = FT_ATOMIC_LOAD_UINT8_RELAXED(ext[byte_idx]);
    if (!(cur & mask)) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_or_uint8(&ext[byte_idx], mask);
#else
        ext[byte_idx] = (uint8_t)(cur | mask);
#endif
    }
}

void
_PyCode_ClearResumeQuickenedWord(_PyCodeExec *exec, uint32_t idx)
{
    if (exec == NULL || idx >= exec->nwords) {
        return;
    }
    if (idx < 64) {
        uint64_t bit = 1ULL << idx;
        uint64_t cur = FT_ATOMIC_LOAD_UINT64_RELAXED(exec->resume_quickened_mask);
        if (cur & bit) {
#ifdef Py_GIL_DISABLED
            _Py_atomic_and_uint64(&exec->resume_quickened_mask, ~bit);
#else
            exec->resume_quickened_mask = cur & ~bit;
#endif
        }
        return;
    }
    uint8_t *ext = (uint8_t *)FT_ATOMIC_LOAD_PTR_ACQUIRE(exec->resume_quickened_ext);
    if (ext == NULL) {
        return;
    }
    uint32_t ext_bit = idx - 64;
    uint32_t byte_idx = ext_bit >> 3;
    uint8_t mask = (uint8_t)(1u << (ext_bit & 7));
    uint8_t cur = FT_ATOMIC_LOAD_UINT8_RELAXED(ext[byte_idx]);
    if (cur & mask) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_and_uint8(&ext[byte_idx], (uint8_t)~mask);
#else
        ext[byte_idx] = (uint8_t)(cur & ~mask);
#endif
    }
}

void
_PyCode_MarkResumeQuickenedSlow(PyThreadState *tstate,
                                _PyCodeExec *exec,
                                uint32_t idx)
{
    if (tstate->tracing != 0 || exec == NULL || idx >= exec->nwords) {
        return;
    }
    PyCodeObject *code = exec->code;
    /* Only quicken when instrumentation version is current and this Resume
     * word is not observing PY_RESUME (mirroring upstream _MAYBE_INSTRUMENT
     * running before _QUICKEN_RESUME -> RESUME_CHECK). */
    uintptr_t global_ver = _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) &
                           ~_PY_EVAL_EVENTS_MASK;
    uintptr_t code_ver = FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(
                             code->_co_instrumentation_version) &
                         ~_PyCode_OBSERVED_MARK;
    if (code_ver != global_ver) {
        return;
    }
    uint8_t *observe = (uint8_t *)FT_ATOMIC_LOAD_PTR_ACQUIRE(exec->observe);
    if (observe != NULL &&
        (FT_ATOMIC_LOAD_UINT8_RELAXED(observe[idx]) & _PyIR_OBSERVE_EVENTS) != 0)
    {
        return;
    }
    const _PyCodeIR *ir = _PyCode_IR(code);
    if (ir == NULL || idx >= ir->nwords) {
        return;
    }
    if (_PyIR_HandlerFamily[IR_HANDLER(ir->words[idx])] != IR_FAMILY_Resume) {
        return;
    }
    _PyCode_MarkResumeQuickenedWord(exec, idx);
}

bool
_PyCode_ResumeWasQuickened(const _PyCodeExec *exec, uint32_t idx)
{
    if (exec == NULL || idx >= exec->nwords) {
        return false;
    }
    if (idx < 64) {
        return (FT_ATOMIC_LOAD_UINT64_RELAXED(exec->resume_quickened_mask) &
                (1ULL << idx)) != 0;
    }
    const uint8_t *ext = (const uint8_t *)FT_ATOMIC_LOAD_PTR_ACQUIRE(
        exec->resume_quickened_ext);
    if (ext == NULL) {
        return false;
    }
    uint32_t ext_bit = idx - 64;
    return (FT_ATOMIC_LOAD_UINT8_RELAXED(ext[ext_bit >> 3]) &
            (1u << (ext_bit & 7))) != 0;
}

const uint8_t *
_PyCode_GetOptInstrMask(PyCodeObject *co, _PyCodeExec *exec)
{
    if (co == NULL || exec == NULL ||
        (exec->jit_lower_flags & _PyEXEC_F_FAST_LOWERED) == 0)
    {
        return NULL;
    }
    const _PyCodeIR *fast_ir = co->_co_ir;
    if (fast_ir == NULL || (fast_ir->flags & _PyIR_CODE_FAST_LOWERED) == 0) {
        return NULL;
    }
    uint8_t *cached = (uint8_t *)FT_ATOMIC_LOAD_PTR_ACQUIRE(exec->opt_instr_mask);
    if (cached != NULL) {
        return cached;
    }
    _PyCodeIR *opt_ir = lower_code_with_mode(co, 0);
    if (opt_ir == NULL) {
        return NULL;
    }
    uint32_t max_unit = (uint32_t)Py_SIZE(co);
    for (uint32_t w = opt_ir->first_traceable; w < opt_ir->nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(opt_ir->words[w]);
        if (opt_ir->pcmap[w] > max_unit) {
            max_unit = opt_ir->pcmap[w];
        }
        w += len;
    }
    uint16_t stack_counts[256];
    uint16_t *opt_counts = stack_counts;
    if (max_unit < Py_ARRAY_LENGTH(stack_counts)) {
        memset(stack_counts, 0, ((size_t)max_unit + 1) * sizeof(uint16_t));
    }
    else {
        opt_counts = PyMem_Calloc((size_t)max_unit + 1, sizeof(uint16_t));
        if (opt_counts == NULL) {
            _PyIR_Free(opt_ir);
            PyErr_NoMemory();
            return NULL;
        }
    }
    for (uint32_t w = opt_ir->first_traceable; w < opt_ir->nwords; ) {
        _PyIRWord word = opt_ir->words[w];
        uint32_t len = (uint32_t)_PyIR_WordLength(word);
        if (_PyIR_HandlerFamily[IR_HANDLER(word)] != IR_FAMILY_Resume) {
            uint32_t u = opt_ir->pcmap[w];
            if (opt_counts[u] < UINT16_MAX) {
                opt_counts[u]++;
            }
        }
        w += len;
    }
    uint8_t *mask = PyMem_Calloc(exec->nwords, 1);
    if (mask == NULL) {
        if (opt_counts != stack_counts) {
            PyMem_Free(opt_counts);
        }
        _PyIR_Free(opt_ir);
        PyErr_NoMemory();
        return NULL;
    }
    /* Map OPT per-bytecode-unit counts onto FAST's traceable non-Resume words
     * so FAST emits the exact canonical OPT INSTRUCTION (code, offset) stream. */
    for (uint32_t i = fast_ir->first_traceable; i < fast_ir->nwords; ) {
        _PyIRWord word = fast_ir->words[i];
        uint32_t len = (uint32_t)_PyIR_WordLength(word);
        if (_PyIR_HandlerFamily[IR_HANDLER(word)] == IR_FAMILY_Resume) {
            i += len;
            continue;
        }
        uint32_t u = fast_ir->pcmap[i];
        uint32_t run_end = i + len;
        uint32_t fast_n = 1;
        while (run_end < fast_ir->nwords) {
            _PyIRWord nw = fast_ir->words[run_end];
            uint32_t nlen = (uint32_t)_PyIR_WordLength(nw);
            if (_PyIR_HandlerFamily[IR_HANDLER(nw)] == IR_FAMILY_Resume ||
                fast_ir->pcmap[run_end] != u)
            {
                break;
            }
            fast_n++;
            run_end += nlen;
        }
        uint16_t opt_n = (u <= max_unit) ? opt_counts[u] : 0;
        if (u <= max_unit) {
            opt_counts[u] = 0;
        }
        if (opt_n > 0) {
            uint32_t emit = (opt_n < fast_n) ? (uint32_t)opt_n : fast_n;
            uint32_t extra = (opt_n > fast_n) ? (uint32_t)(opt_n - fast_n) : 0;
            uint32_t j = i;
            for (uint32_t k = 0; k < emit; k++) {
                uint32_t cnt = (k == 0) ? (1u + extra) : 1u;
                mask[j] = (uint8_t)(cnt > 255u ? 255u : cnt);
                j += (uint32_t)_PyIR_WordLength(fast_ir->words[j]);
            }
        }
        i = run_end;
    }
    if (opt_counts != stack_counts) {
        PyMem_Free(opt_counts);
    }
    _PyIR_Free(opt_ir);
#ifdef Py_GIL_DISABLED
    uint8_t *expected = NULL;
    if (!_Py_atomic_compare_exchange_ptr(&exec->opt_instr_mask, &expected, mask)) {
        PyMem_Free(mask);
        return expected;
    }
    return mask;
#else
    FT_ATOMIC_STORE_PTR_RELEASE(exec->opt_instr_mask, mask);
    return mask;
#endif
}

_PyCodeExec *
_PyCode_GetExec(PyCodeObject *co)
{
    _PyCodeExec *exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec);
    if (exec != NULL) {
        return exec;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    /* Perform frozen IR lookup before entering co's critical section: lazy
     * descriptor initialization uses global locks that may detach the thread
     * and suspend active critical sections.  Skip the lookup if co->_co_ir
     * was already populated. */
    _PyCodeIR *frozen_ir = NULL;
    if (FT_ATOMIC_LOAD_PTR_RELAXED(co->_co_ir) == NULL) {
        frozen_ir = (_PyCodeIR *)_PyFrozenIR_Lookup(interp, co);
    }
    Py_BEGIN_CRITICAL_SECTION(co);
    exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec);
    if (exec == NULL) {
        int used_fast = 0;
        _PyCodeIR *ir = co->_co_ir;
        if (ir == NULL) {
            ir = frozen_ir;
            if (ir == NULL) {
                used_fast = _PyJit_UseFastLowering(interp, co);
                ir = lower_code_with_mode(co, used_fast);
            }
            if (ir != NULL) {
                co->_co_ir = ir;
                co->co_framesize = (int)ir->nslots + FRAME_SPECIALS_SIZE;
            }
        }
        exec = ir == NULL ? NULL : make_exec(co, ir);
        if (exec != NULL) {
            if (ir != NULL && (ir->flags & _PyIR_CODE_FAST_LOWERED) != 0 &&
                (co->co_flags & (CO_OPTIMIZED | CO_GENERATOR | CO_COROUTINE |
                                 CO_ASYNC_GENERATOR)) == CO_OPTIMIZED)
            {
                exec->jit_lower_flags = _PyEXEC_F_FAST_LOWERED;
                if (used_fast == 1) {
                    /* Forced FAST (e.g. frozen importlib): pin so callers can
                     * specialize immediately without double-lowering. */
                    exec->jit_lower_flags |= _PyEXEC_F_FAST_PINNED;
                }
            }
            _PyIR_SetStartWord(exec, interp);
            register_exec(interp, exec);
            FT_ATOMIC_STORE_PTR_RELEASE(co->_co_exec, exec);
        }
    }
    Py_END_CRITICAL_SECTION();
    return exec;
}

int
_PyCode_OffsetWord(PyCodeObject *co, int offset)
{
    const _PyCodeIR *ir = _PyCode_IR(co);
    uint32_t unit = (uint32_t)offset / sizeof(_Py_CODEUNIT);
    // The first word whose instruction is at or after the unit, past the
    // Start word, which shares the first instruction's location
    uint32_t lo = (uint32_t)_PyIR_StartWords(ir->words), hi = ir->nwords;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (ir->pcmap[mid] < unit) {
            lo = mid + 1;
        }
        else {
            hi = mid;
        }
    }
    return (int)lo;
}

const _PyCodeIR *
_PyCode_GetIR(PyCodeObject *co)
{
    if (_PyCode_GetExec(co) == NULL) {
        return NULL;
    }
    return co->_co_ir;
}

#define PRELOWER_MAX_VISITED 256
#define PRELOWER_MAX_DEPTH 16
#define PRELOWER_MAX_MRO 32
#define PRELOWER_MAX_CONTAINERS_PER_FUNC 32
#define PRELOWER_CACHE_SETS 64
#define PRELOWER_CACHE_WAYS 4
#define PRELOWER_CACHE_SET_MASK (PRELOWER_CACHE_SETS - 1)
#define PRELOWER_MAX_CHECKS 128

enum {
    PRELOWER_KIND_ROOT = 0,          /* PyCodeObject* (+ root_globals) or PyTypeObject* */
    PRELOWER_KIND_CALLABLE_TYPE = 1, /* PyTypeObject* __call__/__get__ graph */
    PRELOWER_KIND_CONTAINER_MRO = 2, /* (PyCodeObject* co, owner_type=tp) MRO probe */
};

typedef enum {
    PRELOWER_CHK_CELL = 1,
    PRELOWER_CHK_INLINE_VALUES = 2,
    PRELOWER_CHK_SLOTS = 3,
} PrelowerCheckKind;

typedef struct {
    PyObject *root;
    PyTypeObject *owner_type;
    uint8_t is_callable_type;
    uint8_t has_object_members;
    uint16_t nchecks;
    uint64_t code_epoch;
    uint64_t type_epoch;
    uint64_t dict_epoch;
    PyObject *root_globals;      /* for PyCodeObject* PRELOWER_KIND_ROOT */
    uint32_t root_tp_version;    /* for PyTypeObject* / PRELOWER_KIND_CALLABLE_TYPE */
    uint32_t owner_tp_version;   /* for owner_type != NULL */
    uint8_t check_kinds[PRELOWER_MAX_CHECKS];
    PyObject *check_objs[PRELOWER_MAX_CHECKS];
    uint64_t check_sigs[PRELOWER_MAX_CHECKS];
} PrelowerCacheEntry;

struct _PyPrelowerCache {
    PrelowerCacheEntry entries[PRELOWER_CACHE_SETS][PRELOWER_CACHE_WAYS];
    uint8_t next_way[PRELOWER_CACHE_SETS];
};

typedef struct {
    PyObject *obj;
    PyTypeObject *owner_type;
} PrelowerObjKey;

typedef struct {
    PyObject *callable;
    PyTypeObject *owner_type;
    int depth;
} PrelowerQueueItem;

typedef struct {
    PyCodeObject *codes[PRELOWER_MAX_VISITED];
    int ncodes;
    PrelowerObjKey objs[PRELOWER_MAX_VISITED];
    int nobjs;
    PrelowerQueueItem queue[PRELOWER_MAX_VISITED];
    int qhead;
    int qtail;
    int cacheable;
    int allow_assign_type_ver;
    int can_track_dicts;
    uint16_t nchecks;
    uint8_t check_kinds[PRELOWER_MAX_CHECKS];
    PyObject *check_objs[PRELOWER_MAX_CHECKS];
    uint64_t check_sigs[PRELOWER_MAX_CHECKS];
} PrelowerState;

static inline uint64_t
prelower_mix64(uint64_t h, uint64_t v)
{
    return h ^ (v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2));
}

static inline uintptr_t
prelower_val_obj_addr(PyValueBorrow v)
{
    if (!PyValue_IsNull(v) && PyValue_IsObject(v)) {
        return (uintptr_t)PyValue_AsKnownObjectBorrow(v);
    }
    return 0;
}

static inline int
prelower_is_actionable(PyObject *obj)
{
    if (obj == NULL || obj == Py_None || PyLong_CheckExact(obj) ||
        PyUnicode_CheckExact(obj) || PyBytes_CheckExact(obj) ||
        PyFloat_CheckExact(obj) || PyBool_Check(obj) ||
        PyTuple_CheckExact(obj) || PyList_CheckExact(obj) ||
        PyDict_CheckExact(obj) || PyAnySet_CheckExact(obj))
    {
        return 0;
    }
    if (PyFunction_Check(obj) || PyMethod_Check(obj) ||
        PyWeakref_CheckProxy(obj))
    {
        return 1;
    }
    if (PyType_Check(obj)) {
        return (((PyTypeObject *)obj)->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0;
    }
    if (PyObject_TypeCheck(obj, &PyClassMethod_Type) ||
        PyObject_TypeCheck(obj, &PyStaticMethod_Type) ||
        PyObject_TypeCheck(obj, &PyProperty_Type))
    {
        return 1;
    }
    PyTypeObject *tp = Py_TYPE(obj);
    return ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0 &&
            (tp->tp_call != NULL || tp->tp_descr_get != NULL));
}

static inline uint32_t
prelower_ensure_type_version(PyTypeObject *tp, PrelowerState *st)
{
    if (tp == NULL) {
        return 0;
    }
    uint32_t ver = FT_ATOMIC_LOAD_UINT_RELAXED(tp->tp_version_tag);
    if (ver == 0 && st != NULL && st->cacheable && st->allow_assign_type_ver) {
        if (PyUnstable_Type_AssignVersionTag(tp)) {
            ver = FT_ATOMIC_LOAD_UINT_RELAXED(tp->tp_version_tag);
        }
    }
    if (ver == 0 && st != NULL) {
        st->cacheable = 0;
    }
    return ver;
}

static inline void
prelower_track_dict(PyObject *dict_obj, PrelowerState *st)
{
    if (st == NULL || !st->cacheable || dict_obj == NULL ||
        !PyDict_CheckExact(dict_obj))
    {
        return;
    }
    if (!st->can_track_dicts) {
        st->cacheable = 0;
        return;
    }
    _PyDict_SetPrelowerTrackedBit(dict_obj);
}

static void
prelower_add_check(PrelowerState *st, PyObject *obj, uint8_t kind, uint64_t sig)
{
    if (st == NULL || !st->cacheable) {
        return;
    }
    for (uint16_t i = 0; i < st->nchecks; i++) {
        if (st->check_objs[i] == obj && st->check_kinds[i] == kind) {
            return;
        }
    }
    if (st->nchecks >= PRELOWER_MAX_CHECKS) {
        st->cacheable = 0;
        return;
    }
    uint16_t idx = st->nchecks++;
    st->check_kinds[idx] = kind;
    st->check_objs[idx] = obj;
    st->check_sigs[idx] = sig;
}

static int
prelower_type_has_object_members(PyTypeObject *tp)
{
    if (tp == NULL) {
        return 0;
    }
    PyObject *mro = tp->tp_mro;
    if (mro == NULL || !PyTuple_CheckExact(mro)) {
        return 0;
    }
    Py_ssize_t nmro = PyTuple_GET_SIZE(mro);
    if (nmro > PRELOWER_MAX_MRO) {
        nmro = PRELOWER_MAX_MRO;
    }
    for (Py_ssize_t j = 0; j < nmro; j++) {
        PyValueBorrow bv = PyTuple_GET_VALUE(mro, j);
        if (!PyValue_IsObject(bv)) {
            continue;
        }
        PyObject *bt_obj = PyValue_AsKnownObjectBorrow(bv);
        if (!PyType_Check(bt_obj)) {
            continue;
        }
        PyTypeObject *bt = (PyTypeObject *)bt_obj;
        if ((bt->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
            bt->tp_members == NULL)
        {
            continue;
        }
        for (const PyMemberDef *m = bt->tp_members; m->name != NULL; m++) {
            if ((m->flags & Py_RELATIVE_OFFSET) != 0 ||
                m->offset < (Py_ssize_t)sizeof(PyObject))
            {
                continue;
            }
            if (m->type == _Py_T_OBJECT || m->type == Py_T_OBJECT_EX ||
                m->type == _Py_T_VALUE || m->type == _Py_T_VALUE_EX)
            {
                return 1;
            }
        }
    }
    return 0;
}

#ifndef Py_SHAPES
static int
prelower_inline_values_sig(PyObject *obj, uint64_t *sig_out)
{
    PyTypeObject *tp = Py_TYPE(obj);
    if ((tp->tp_flags & (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES)) !=
        (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES))
    {
        return 0;
    }
    if (_PyObject_GetManagedDict(obj) != NULL) {
        return 0;
    }
    PyDictValues *values = _PyObject_InlineValues(obj);
    if (values == NULL || !values->valid) {
        return 0;
    }
    uint8_t cap = values->capacity;
    uint64_t h = (uint64_t)cap;
    for (uint8_t i = 0; i < cap; i++) {
        h = prelower_mix64(h, (uint64_t)prelower_val_obj_addr(
                                  PyValue_Borrow(values->values[i])));
    }
    *sig_out = h;
    return 1;
}
#endif

static inline void
prelower_track_inline_values(PyObject *obj, PyDictValues *values,
                             PrelowerState *st)
{
#ifdef Py_SHAPES
    (void)obj;
    if (st == NULL || !st->cacheable) {
        return;
    }
    _PyDictValues_SetPrelowerTrackedBit(values);
#else
    (void)values;
    uint64_t iv_sig;
    if (prelower_inline_values_sig(obj, &iv_sig)) {
        prelower_add_check(st, obj, PRELOWER_CHK_INLINE_VALUES, iv_sig);
    }
    else {
        st->cacheable = 0;
    }
#endif
}

static uint64_t
prelower_object_members_sig(PyObject *obj)
{
    uint64_t h = UINT64_C(0x517cc1b727220a95);
    PyTypeObject *tp = Py_TYPE(obj);
    PyObject *mro = tp->tp_mro;
    if (mro == NULL || !PyTuple_CheckExact(mro)) {
        return h;
    }
    Py_ssize_t nmro = PyTuple_GET_SIZE(mro);
    if (nmro > PRELOWER_MAX_MRO) {
        nmro = PRELOWER_MAX_MRO;
    }
    for (Py_ssize_t j = 0; j < nmro; j++) {
        PyValueBorrow bv = PyTuple_GET_VALUE(mro, j);
        if (!PyValue_IsObject(bv)) {
            continue;
        }
        PyObject *bt_obj = PyValue_AsKnownObjectBorrow(bv);
        if (!PyType_Check(bt_obj)) {
            continue;
        }
        PyTypeObject *bt = (PyTypeObject *)bt_obj;
        if ((bt->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
            bt->tp_members == NULL)
        {
            continue;
        }
        for (const PyMemberDef *m = bt->tp_members; m->name != NULL; m++) {
            if ((m->flags & Py_RELATIVE_OFFSET) != 0 ||
                m->offset < (Py_ssize_t)sizeof(PyObject))
            {
                continue;
            }
            if (m->type == _Py_T_OBJECT || m->type == Py_T_OBJECT_EX) {
                PyObject *field = *(PyObject **)((char *)obj + m->offset);
                h = prelower_mix64(h, (uint64_t)(uintptr_t)field);
            }
            else if (m->type == _Py_T_VALUE || m->type == _Py_T_VALUE_EX) {
                PyValueBorrow fv = PyValue_Borrow(
                    *(PyValue *)((char *)obj + m->offset));
                h = prelower_mix64(h, (uint64_t)prelower_val_obj_addr(fv));
            }
        }
    }
    return h;
}

static inline size_t
prelower_cache_set_index(PyObject *root, PyTypeObject *owner_type,
                         uint8_t is_callable_type)
{
    uint64_t h = (uint64_t)(uintptr_t)root;
    h = prelower_mix64(h, (uint64_t)(uintptr_t)owner_type);
    h = prelower_mix64(h, (uint64_t)is_callable_type);
    return (size_t)((h ^ (h >> 16) ^ (h >> 32)) & PRELOWER_CACHE_SET_MASK);
}

static inline void
prelower_load_epochs(PyInterpreterState *interp, uint64_t *code_epoch,
                     uint64_t *type_epoch, uint64_t *dict_epoch)
{
#ifdef Py_GIL_DISABLED
    *code_epoch = _Py_atomic_load_uint64_acquire(&interp->prelower_cache.code_epoch);
    *type_epoch = _Py_atomic_load_uint64_acquire(&interp->types.type_epoch);
    *dict_epoch = _Py_atomic_load_uint64_acquire(&interp->prelower_cache.dict_epoch);
#else
    *code_epoch = interp->prelower_cache.code_epoch;
    *type_epoch = interp->types.type_epoch;
    *dict_epoch = interp->prelower_cache.dict_epoch;
#endif
}

static int
prelower_validate_entry(const PrelowerCacheEntry *e, PyObject *root,
                        PyTypeObject *owner_type, PyObject *root_globals,
                        uint8_t entry_kind, uint64_t code_epoch,
                        uint64_t type_epoch, uint64_t dict_epoch)
{
    if (e->root != root || e->owner_type != owner_type ||
        e->is_callable_type != entry_kind ||
        e->code_epoch != code_epoch || e->type_epoch != type_epoch ||
        e->dict_epoch != dict_epoch)
    {
        return 0;
    }
    if (entry_kind == PRELOWER_KIND_CALLABLE_TYPE ||
        (entry_kind == PRELOWER_KIND_ROOT && PyType_Check(root)))
    {
        uint32_t ver = FT_ATOMIC_LOAD_UINT_RELAXED(
            ((PyTypeObject *)root)->tp_version_tag);
        if (e->root_tp_version == 0 || ver != e->root_tp_version) {
            return 0;
        }
    }
    else if (PyCode_Check(root)) {
        PyCodeObject *co = (PyCodeObject *)root;
        if (entry_kind == PRELOWER_KIND_ROOT) {
            if (e->root_globals != root_globals ||
                FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec) == NULL)
            {
                return 0;
            }
        }
    }
    else {
        return 0;
    }
    if (owner_type != NULL) {
        uint32_t over = FT_ATOMIC_LOAD_UINT_RELAXED(owner_type->tp_version_tag);
        if (e->owner_tp_version == 0 || over != e->owner_tp_version) {
            return 0;
        }
    }
    for (uint16_t i = 0; i < e->nchecks; i++) {
        PyObject *obj = e->check_objs[i];
        uint64_t sig = e->check_sigs[i];
        switch (e->check_kinds[i]) {
            case PRELOWER_CHK_CELL: {
                if ((uint64_t)prelower_val_obj_addr(PyCell_GET_VALUE(obj)) !=
                    sig)
                {
                    return 0;
                }
                break;
            }
#ifndef Py_SHAPES
            case PRELOWER_CHK_INLINE_VALUES: {
                uint64_t cur_sig;
                if (!prelower_inline_values_sig(obj, &cur_sig) ||
                    cur_sig != sig)
                {
                    return 0;
                }
                break;
            }
#endif
            case PRELOWER_CHK_SLOTS: {
                if (prelower_object_members_sig(obj) != sig) {
                    return 0;
                }
                break;
            }
            default:
                return 0;
        }
    }
    return 1;
}

static const PrelowerCacheEntry *
prelower_cache_lookup(PyInterpreterState *interp, PyObject *root,
                      PyTypeObject *owner_type, PyObject *root_globals,
                      uint8_t entry_kind, uint64_t code_epoch,
                      uint64_t type_epoch, uint64_t dict_epoch)
{
#ifdef Py_GIL_DISABLED
    return NULL;
#else
    struct _PyPrelowerCache *cache = interp->prelower_cache.table;
    if (cache == NULL || interp->prelower_cache.disabled) {
        return NULL;
    }
    size_t set = prelower_cache_set_index(root, owner_type, entry_kind);
    for (int w = 0; w < PRELOWER_CACHE_WAYS; w++) {
        const PrelowerCacheEntry *e = &cache->entries[set][w];
        if (prelower_validate_entry(e, root, owner_type, root_globals,
                                    entry_kind, code_epoch, type_epoch,
                                    dict_epoch))
        {
            return e;
        }
    }
    return NULL;
#endif
}

static void
prelower_cache_store(PyInterpreterState *interp, PyObject *root,
                     PyTypeObject *owner_type, PyObject *root_globals,
                     uint8_t entry_kind, uint8_t has_object_members,
                     const PrelowerState *st, uint64_t start_code_epoch,
                     uint64_t start_type_epoch, uint64_t start_dict_epoch)
{
#ifdef Py_GIL_DISABLED
    (void)interp; (void)root; (void)owner_type; (void)root_globals;
    (void)entry_kind; (void)has_object_members; (void)st;
    (void)start_code_epoch; (void)start_type_epoch; (void)start_dict_epoch;
    return;
#else
    if (!st->cacheable || interp->prelower_cache.disabled) {
        return;
    }
    uint64_t end_code, end_type, end_dict;
    prelower_load_epochs(interp, &end_code, &end_type, &end_dict);
    if (end_code != start_code_epoch || end_type != start_type_epoch ||
        end_dict != start_dict_epoch)
    {
        return;
    }
    uint32_t root_tp_ver = 0;
    if (entry_kind == PRELOWER_KIND_CALLABLE_TYPE ||
        (entry_kind == PRELOWER_KIND_ROOT && PyType_Check(root)))
    {
        root_tp_ver = FT_ATOMIC_LOAD_UINT_RELAXED(
            ((PyTypeObject *)root)->tp_version_tag);
        if (root_tp_ver == 0) {
            return;
        }
    }
    else if (PyCode_Check(root)) {
        if (entry_kind == PRELOWER_KIND_ROOT &&
            FT_ATOMIC_LOAD_PTR_ACQUIRE(((PyCodeObject *)root)->_co_exec) == NULL)
        {
            return;
        }
    }
    else {
        return;
    }
    uint32_t owner_tp_ver = 0;
    if (owner_type != NULL) {
        owner_tp_ver = FT_ATOMIC_LOAD_UINT_RELAXED(owner_type->tp_version_tag);
        if (owner_tp_ver == 0) {
            return;
        }
    }
    struct _PyPrelowerCache *cache = interp->prelower_cache.table;
    if (cache == NULL) {
        cache = (struct _PyPrelowerCache *)PyMem_RawCalloc(
            1, sizeof(struct _PyPrelowerCache));
        if (cache == NULL) {
            return;
        }
        interp->prelower_cache.table = cache;
    }
    size_t set = prelower_cache_set_index(root, owner_type, entry_kind);
    int way = -1;
    for (int w = 0; w < PRELOWER_CACHE_WAYS; w++) {
        PrelowerCacheEntry *cand = &cache->entries[set][w];
        if (cand->root == NULL ||
            (cand->root == root && cand->owner_type == owner_type &&
             cand->is_callable_type == entry_kind))
        {
            way = w;
            break;
        }
    }
    if (way < 0) {
        way = cache->next_way[set] & (PRELOWER_CACHE_WAYS - 1);
        cache->next_way[set] = (uint8_t)(way + 1);
    }
    PrelowerCacheEntry *e = &cache->entries[set][way];
    e->root = root;
    e->owner_type = owner_type;
    e->is_callable_type = entry_kind;
    e->has_object_members = has_object_members;
    e->nchecks = st->nchecks;
    e->code_epoch = start_code_epoch;
    e->type_epoch = start_type_epoch;
    e->dict_epoch = start_dict_epoch;
    e->root_globals = root_globals;
    e->root_tp_version = root_tp_ver;
    e->owner_tp_version = owner_tp_ver;
    if (st->nchecks > 0) {
        memcpy(e->check_kinds, st->check_kinds,
               st->nchecks * sizeof(e->check_kinds[0]));
        memcpy(e->check_objs, st->check_objs,
               st->nchecks * sizeof(e->check_objs[0]));
        memcpy(e->check_sigs, st->check_sigs,
               st->nchecks * sizeof(e->check_sigs[0]));
    }
#endif
}

static int
prelower_visit_code(PyCodeObject *co, PrelowerState *st)
{
    for (int i = 0; i < st->ncodes; i++) {
        if (st->codes[i] == co) {
            return 0;
        }
    }
    if (st->ncodes >= PRELOWER_MAX_VISITED) {
        return 0;
    }
    st->codes[st->ncodes++] = co;
    return 1;
}

static int
prelower_visit_obj(PyObject *obj, PyTypeObject *owner_type, PrelowerState *st)
{
    for (int i = 0; i < st->nobjs; i++) {
        if (st->objs[i].obj == obj && st->objs[i].owner_type == owner_type) {
            return 0;
        }
    }
    if (st->nobjs >= PRELOWER_MAX_VISITED) {
        return 0;
    }
    st->objs[st->nobjs++] = (PrelowerObjKey){obj, owner_type};
    return 1;
}

static inline Py_hash_t
prelower_unicode_hash_noreentry(PyObject *name)
{
    assert(PyUnicode_CheckExact(name));
    Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
    if (hash == -1) {
        hash = Py_HashBuffer(PyUnicode_DATA(name),
                             PyUnicode_GET_LENGTH(name) * PyUnicode_KIND(name));
    }
    return hash;
}

static inline Py_ssize_t
prelower_dictkeys_get_index(const PyDictKeysObject *keys, size_t i)
{
    int log2size = DK_LOG_SIZE(keys);
    if (log2size < 8) {
        return ((const int8_t *)keys->dk_indices)[i];
    }
    else if (log2size < 16) {
        return ((const int16_t *)keys->dk_indices)[i];
    }
#if SIZEOF_VOID_P > 4
    else if (log2size >= 32) {
        return ((const int64_t *)keys->dk_indices)[i];
    }
#endif
    else {
        return ((const int32_t *)keys->dk_indices)[i];
    }
}

/* Strictly non-re-entrant, zero-Python-callback lookup of an exact str key in
 * an exact dict (including general dicts that contain non-string keys with
 * arbitrary __eq__). Never invokes Python code, never allocates, and never
 * sets an exception. Returns 1 with an owned PyValue in *out_val, or 0. */
static int
prelower_dict_lookup_unicode_exact(PyObject *dict_obj, PyObject *name,
                                   PyValue *out_val)
{
    *out_val = PyValue_NULL;
    if (dict_obj == NULL || !PyDict_CheckExact(dict_obj) ||
        name == NULL || !PyUnicode_CheckExact(name))
    {
        return 0;
    }
    Py_hash_t hash = prelower_unicode_hash_noreentry(name);
    int found = 0;

    Py_BEGIN_CRITICAL_SECTION(dict_obj);
    PyDictObject *mp = (PyDictObject *)dict_obj;
    PyDictKeysObject *dk = mp->ma_keys;
    if (dk != NULL) {
        size_t mask = (size_t)DK_SIZE(dk) - 1;
        size_t i = (dk->dk_kind == DICT_KEYS_GENERAL
                    ? _PyHash_MixIndex(hash)
                    : (size_t)hash) & mask;
        size_t perturb = (size_t)hash;
        if (DK_IS_UNICODE(dk)) {
            PyDictUnicodeEntry *entries = DK_UNICODE_ENTRIES(dk);
            for (;;) {
                Py_ssize_t ix = prelower_dictkeys_get_index(dk, i);
                if (ix == -1) {
                    break;
                }
                if (ix >= 0) {
                    PyDictUnicodeEntry *ep = &entries[ix];
                    PyObject *ekey = FT_ATOMIC_LOAD_PTR_CONSUME(ep->me_key);
                    if (ekey != NULL &&
                        (ekey == name ||
                         (PyUnicode_CheckExact(ekey) &&
                          PyUnstable_Unicode_GET_CACHED_HASH(ekey) == hash &&
                          _PyUnicode_Equal(ekey, name))))
                    {
                        PyValue v = (dk->dk_kind == DICT_KEYS_SPLIT)
                            ? (mp->ma_values != NULL
                               ? mp->ma_values->values[ix]
                               : PyValue_NULL)
                            : ep->me_value;
                        if (!PyValue_IsNull(v)) {
                            *out_val = PyValue_DUP(v);
                            found = 1;
                        }
                        break;
                    }
                }
                perturb >>= 5;
                i = mask & (i * 5 + perturb + 1);
            }
        }
        else {
            PyDictKeyEntry *entries = DK_ENTRIES(dk);
            for (;;) {
                Py_ssize_t ix = prelower_dictkeys_get_index(dk, i);
                if (ix == -1) {
                    break;
                }
                if (ix >= 0) {
                    PyDictKeyEntry *ep = &entries[ix];
                    if (ep->me_hash == hash &&
                        !PyValue_IsNull(ep->me_value) &&
                        PyValue_IsObject(ep->me_key))
                    {
                        PyObject *ekey = PyValue_AsKnownObjectBorrow(ep->me_key);
                        if (ekey == name ||
                            (PyUnicode_CheckExact(ekey) &&
                             _PyUnicode_Equal(ekey, name)))
                        {
                            *out_val = PyValue_DUP(ep->me_value);
                            found = 1;
                            break;
                        }
                    }
                }
                perturb >>= 5;
                i = mask & (i * 5 + perturb + 1);
            }
        }
    }
    Py_END_CRITICAL_SECTION();
    return found;
}

static int
prelower_type_mro_lookup(PyTypeObject *tp, PyObject *name, PyValue *out_val,
                         PrelowerState *st)
{
    *out_val = PyValue_NULL;
    if (tp == NULL) {
        return 0;
    }
    prelower_ensure_type_version(tp, st);
    PyObject *mro = tp->tp_mro;
    if (mro == NULL || !PyTuple_CheckExact(mro)) {
        return 0;
    }
    Py_INCREF(mro);
    Py_ssize_t nmro = PyTuple_GET_SIZE(mro);
    if (nmro > PRELOWER_MAX_MRO) {
        nmro = PRELOWER_MAX_MRO;
    }
    int found = 0;
    for (Py_ssize_t j = 0; j < nmro; j++) {
        PyValueBorrow bv = PyTuple_GET_VALUE(mro, j);
        if (!PyValue_IsObject(bv)) {
            continue;
        }
        PyObject *bt = PyValue_AsKnownObjectBorrow(bv);
        if (!PyType_Check(bt)) {
            continue;
        }
        PyObject *tdict = _PyType_GetDict((PyTypeObject *)bt);
        if (tdict != NULL &&
            prelower_dict_lookup_unicode_exact(tdict, name, out_val))
        {
            found = 1;
            break;
        }
    }
    Py_DECREF(mro);
    return found;
}

static void
prelower_code_rec(PyCodeObject *co, PrelowerState *st, int depth)
{
    if (co == NULL || !PyCode_Check(co) || depth > PRELOWER_MAX_DEPTH) {
        return;
    }
    if (!prelower_visit_code(co, st)) {
        return;
    }
    Py_INCREF(co);
    if (FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec) == NULL) {
        if (_PyCode_GetExec(co) == NULL) {
            PyErr_Clear();
            st->cacheable = 0;
        }
    }
    if (depth < PRELOWER_MAX_DEPTH && st->ncodes < PRELOWER_MAX_VISITED) {
        PyObject *consts = co->co_consts;
        if (consts != NULL && PyTuple_CheckExact(consts)) {
            Py_INCREF(consts);
            Py_ssize_t n = PyTuple_GET_SIZE(consts);
            for (Py_ssize_t i = 0;
                 i < n && st->ncodes < PRELOWER_MAX_VISITED; i++)
            {
                PyValueBorrow v = PyTuple_GET_VALUE(consts, i);
                if (PyValue_IsObject(v)) {
                    PyObject *obj = PyValue_AsKnownObjectBorrow(v);
                    if (PyCode_Check(obj)) {
                        prelower_code_rec((PyCodeObject *)obj, st, depth + 1);
                    }
                }
            }
            Py_DECREF(consts);
        }
    }
    Py_DECREF(co);
}

static void
prelower_enqueue(PyObject *callable, PyTypeObject *owner_type,
                 PrelowerState *st, int depth)
{
    if (callable == NULL || depth > PRELOWER_MAX_DEPTH ||
        st->ncodes >= PRELOWER_MAX_VISITED ||
        st->qtail >= PRELOWER_MAX_VISITED)
    {
        return;
    }
    if (!prelower_is_actionable(callable)) {
        return;
    }
    if (!prelower_visit_obj(callable, owner_type, st)) {
        return;
    }
    st->queue[st->qtail++] = (PrelowerQueueItem){
        .callable = Py_NewRef(callable),
        .owner_type = (PyTypeObject *)Py_XNewRef((PyObject *)owner_type),
        .depth = depth,
    };
}

static void
prelower_walk_tuple_items(PyObject *tup, PyTypeObject *owner_type,
                          PrelowerState *st, int depth)
{
    if (tup == NULL || !PyTuple_CheckExact(tup) ||
        depth > PRELOWER_MAX_DEPTH || st->qtail >= PRELOWER_MAX_VISITED)
    {
        return;
    }
    Py_INCREF(tup);
    Py_ssize_t n = PyTuple_GET_SIZE(tup);
    for (Py_ssize_t i = 0; i < n && st->qtail < PRELOWER_MAX_VISITED; i++) {
        PyValueBorrow dv = PyTuple_GET_VALUE(tup, i);
        if (PyValue_IsObject(dv)) {
            PyObject *elem = PyValue_AsKnownObjectBorrow(dv);
            if (!prelower_is_actionable(elem)) {
                continue;
            }
            PyValue owned = PyValue_DUP(dv);
            prelower_enqueue(PyValue_AsKnownObjectBorrow(owned),
                             owner_type, st, depth);
            PyValue_CLOSE(owned);
        }
    }
    Py_DECREF(tup);
}

static void
prelower_walk_dict_values(PyObject *dict_obj, PyTypeObject *owner_type,
                          PrelowerState *st, int depth)
{
    if (dict_obj == NULL || !PyDict_CheckExact(dict_obj) ||
        depth > PRELOWER_MAX_DEPTH || st->qtail >= PRELOWER_MAX_VISITED)
    {
        return;
    }
    prelower_track_dict(dict_obj, st);
    Py_INCREF(dict_obj);
    Py_ssize_t pos = 0;
    PyValueBorrow k, v;
    while (st->qtail < PRELOWER_MAX_VISITED &&
           _PyDict_NextBorrowed(dict_obj, &pos, &k, &v))
    {
        if (PyValue_IsObject(v)) {
            PyObject *elem = PyValue_AsKnownObjectBorrow(v);
            if (!prelower_is_actionable(elem)) {
                continue;
            }
            PyValue owned = PyValue_DUP(v);
            prelower_enqueue(PyValue_AsKnownObjectBorrow(owned),
                             owner_type, st, depth);
            PyValue_CLOSE(owned);
        }
    }
    Py_DECREF(dict_obj);
}

/* Inspect an instance's managed dict, inline values, __dict__, and heap-type
 * C/slot members (including functools.partial's func/args/keywords) without
 * allocating or invoking Python code. */
static void
prelower_walk_instance_attrs(PyObject *obj, PyTypeObject *owner_type,
                             PrelowerState *st, int depth)
{
    if (obj == NULL || depth > PRELOWER_MAX_DEPTH ||
        st->qtail >= PRELOWER_MAX_VISITED)
    {
        return;
    }
    PyTypeObject *tp = Py_TYPE(obj);
    if ((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) != 0) {
        PyDictObject *md = _PyObject_GetManagedDict(obj);
        if (md != NULL) {
            prelower_walk_dict_values((PyObject *)md, owner_type, st, depth);
        }
        else if ((tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0) {
            PyDictValues *values = _PyObject_InlineValues(obj);
            if (values != NULL && values->valid) {
                prelower_track_inline_values(obj, values, st);
                uint8_t cap = values->capacity;
                for (uint8_t i = 0;
                     i < cap && st->qtail < PRELOWER_MAX_VISITED; i++)
                {
                    PyValueBorrow v = PyValue_Borrow(values->values[i]);
                    if (!PyValue_IsNull(v) && PyValue_IsObject(v)) {
                        PyObject *elem = PyValue_AsKnownObjectBorrow(v);
                        if (!prelower_is_actionable(elem)) {
                            continue;
                        }
                        PyValue owned = PyValue_DUP(v);
                        prelower_enqueue(PyValue_AsKnownObjectBorrow(owned),
                                         owner_type, st, depth);
                        PyValue_CLOSE(owned);
                    }
                }
            }
        }
    }
    else if (tp->tp_dictoffset != 0) {
        PyObject **dictptr = _PyObject_ComputedDictPointer(obj);
        if (dictptr != NULL && *dictptr != NULL) {
            prelower_walk_dict_values(*dictptr, owner_type, st, depth);
        }
    }

    PyObject *mro = tp->tp_mro;
    if (mro == NULL || !PyTuple_CheckExact(mro)) {
        return;
    }
    if (st->cacheable && prelower_type_has_object_members(tp)) {
        prelower_ensure_type_version(tp, st);
        prelower_add_check(st, obj, PRELOWER_CHK_SLOTS,
                           prelower_object_members_sig(obj));
    }
    Py_INCREF(mro);
    Py_ssize_t nmro = PyTuple_GET_SIZE(mro);
    if (nmro > PRELOWER_MAX_MRO) {
        nmro = PRELOWER_MAX_MRO;
    }
    for (Py_ssize_t j = 0; j < nmro && st->qtail < PRELOWER_MAX_VISITED; j++) {
        PyValueBorrow bv = PyTuple_GET_VALUE(mro, j);
        if (!PyValue_IsObject(bv)) {
            continue;
        }
        PyObject *bt_obj = PyValue_AsKnownObjectBorrow(bv);
        if (!PyType_Check(bt_obj)) {
            continue;
        }
        PyTypeObject *bt = (PyTypeObject *)bt_obj;
        if ((bt->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
            bt->tp_members == NULL)
        {
            continue;
        }
        int is_partial = (bt->tp_name != NULL &&
                          strcmp(bt->tp_name, "functools.partial") == 0);
        for (const PyMemberDef *m = bt->tp_members;
             m->name != NULL && st->qtail < PRELOWER_MAX_VISITED; m++)
        {
            if ((m->flags & Py_RELATIVE_OFFSET) != 0 ||
                m->offset < (Py_ssize_t)sizeof(PyObject))
            {
                continue;
            }
            if (m->type == _Py_T_OBJECT || m->type == Py_T_OBJECT_EX) {
                PyObject *field = *(PyObject **)((char *)obj + m->offset);
                if (field == NULL) {
                    continue;
                }
                Py_INCREF(field);
                if (is_partial && strcmp(m->name, "args") == 0 &&
                    PyTuple_CheckExact(field))
                {
                    prelower_walk_tuple_items(field, owner_type, st, depth);
                }
                else if (is_partial && strcmp(m->name, "keywords") == 0 &&
                         PyDict_CheckExact(field))
                {
                    prelower_walk_dict_values(field, owner_type, st, depth);
                }
                else {
                    prelower_enqueue(field, owner_type, st, depth);
                }
                Py_DECREF(field);
            }
            else if (m->type == _Py_T_VALUE || m->type == _Py_T_VALUE_EX) {
                PyValueBorrow fv = PyValue_Borrow(
                    *(PyValue *)((char *)obj + m->offset));
                if (!PyValue_IsNull(fv) && PyValue_IsObject(fv)) {
                    PyObject *elem = PyValue_AsKnownObjectBorrow(fv);
                    if (!prelower_is_actionable(elem)) {
                        continue;
                    }
                    PyValue owned = PyValue_DUP(fv);
                    prelower_enqueue(PyValue_AsKnownObjectBorrow(owned),
                                     owner_type, st, depth);
                    PyValue_CLOSE(owned);
                }
            }
        }
    }
    Py_DECREF(mro);
}

/* Probe co_names attributes on a global or captured class, module, or
 * dict/heap-type instance using strictly zero-callback lookups so calls like
 * Registry.release(), mod.helper(), or holder.cleanup() are pre-lowered.
 * Returns 1 if obj was actually probed as a container, 0 if skipped. */
static int
prelower_probe_container_attrs(PyObject *obj, PyObject *names,
                               PrelowerState *st, int depth)
{
    if (obj == NULL || names == NULL || depth > PRELOWER_MAX_DEPTH ||
        st->qtail >= PRELOWER_MAX_VISITED)
    {
        return 0;
    }
    PyObject *owned_ref = NULL;
    if (PyWeakref_CheckProxy(obj)) {
        st->cacheable = 0;
        owned_ref = _PyWeakref_GET_REF(obj);
        if (owned_ref == NULL) {
            return 0;
        }
        obj = owned_ref;
    }

    int probed = 0;
    Py_ssize_t nnames = PyTuple_GET_SIZE(names);
    if (PyType_Check(obj)) {
        probed = 1;
        PyTypeObject *cls = (PyTypeObject *)obj;
        prelower_ensure_type_version(cls, st);
        for (Py_ssize_t j = 0; j < nnames && st->qtail < PRELOWER_MAX_VISITED; j++) {
            PyValueBorrow nv = PyTuple_GET_VALUE(names, j);
            if (!PyValue_IsObject(nv)) {
                continue;
            }
            PyObject *attr_name = PyValue_AsKnownObjectBorrow(nv);
            if (!PyUnicode_CheckExact(attr_name)) {
                continue;
            }
            PyValue aval;
            if (prelower_type_mro_lookup(cls, attr_name, &aval, st)) {
                if (PyValue_IsObject(aval)) {
                    prelower_enqueue(PyValue_AsKnownObjectBorrow(aval),
                                     cls, st, depth);
                }
                PyValue_CLOSE(aval);
            }
        }
    }
    else if (PyModule_Check(obj)) {
        probed = 1;
        PyObject *mdict = ((PyModuleObject *)obj)->md_dict;
        if (mdict != NULL && PyDict_CheckExact(mdict)) {
            prelower_track_dict(mdict, st);
            Py_INCREF(mdict);
            for (Py_ssize_t j = 0;
                 j < nnames && st->qtail < PRELOWER_MAX_VISITED; j++)
            {
                PyValueBorrow nv = PyTuple_GET_VALUE(names, j);
                if (!PyValue_IsObject(nv)) {
                    continue;
                }
                PyObject *attr_name = PyValue_AsKnownObjectBorrow(nv);
                if (!PyUnicode_CheckExact(attr_name)) {
                    continue;
                }
                PyValue aval;
                if (prelower_dict_lookup_unicode_exact(mdict, attr_name, &aval)) {
                    if (PyValue_IsObject(aval)) {
                        prelower_enqueue(PyValue_AsKnownObjectBorrow(aval),
                                         NULL, st, depth);
                    }
                    PyValue_CLOSE(aval);
                }
            }
            Py_DECREF(mdict);
        }
    }
    else if (!PyFunction_Check(obj) && !PyMethod_Check(obj) &&
             !PyCFunction_Check(obj) && !PyCode_Check(obj) &&
             obj != Py_None && !PyLong_CheckExact(obj) &&
             !PyUnicode_CheckExact(obj) && !PyBytes_CheckExact(obj) &&
             !PyFloat_CheckExact(obj) && !PyBool_Check(obj) &&
             !PyTuple_CheckExact(obj) && !PyList_CheckExact(obj) &&
             !PyDict_CheckExact(obj) && !PyAnySet_CheckExact(obj))
    {
        PyTypeObject *tp = Py_TYPE(obj);
        if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0 ||
            tp->tp_dictoffset != 0)
        {
            probed = 1;
            PyObject *idict = NULL;
            if ((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) != 0) {
                PyDictObject *md = _PyObject_GetManagedDict(obj);
                if (md != NULL) {
                    idict = (PyObject *)md;
                }
                else if ((tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0) {
                    PyDictValues *values = _PyObject_InlineValues(obj);
                    if (values != NULL && values->valid) {
                        prelower_track_inline_values(obj, values, st);
                        uint8_t cap = values->capacity;
                        for (uint8_t k = 0;
                             k < cap && st->qtail < PRELOWER_MAX_VISITED; k++)
                        {
                            PyValueBorrow iv = PyValue_Borrow(values->values[k]);
                            if (!PyValue_IsNull(iv) && PyValue_IsObject(iv)) {
                                PyObject *elem = PyValue_AsKnownObjectBorrow(iv);
                                if (!prelower_is_actionable(elem)) {
                                    continue;
                                }
                                PyValue owned = PyValue_DUP(iv);
                                prelower_enqueue(
                                    PyValue_AsKnownObjectBorrow(owned),
                                    tp, st, depth);
                                PyValue_CLOSE(owned);
                            }
                        }
                    }
                }
            }
            else if (tp->tp_dictoffset != 0) {
                PyObject **dictptr = _PyObject_ComputedDictPointer(obj);
                if (dictptr != NULL && *dictptr != NULL &&
                    PyDict_CheckExact(*dictptr))
                {
                    idict = *dictptr;
                }
            }
            if (idict != NULL) {
                prelower_track_dict(idict, st);
                Py_INCREF(idict);
                for (Py_ssize_t j = 0;
                     j < nnames && st->qtail < PRELOWER_MAX_VISITED; j++)
                {
                    PyValueBorrow nv = PyTuple_GET_VALUE(names, j);
                    if (!PyValue_IsObject(nv)) {
                        continue;
                    }
                    PyObject *attr_name = PyValue_AsKnownObjectBorrow(nv);
                    if (!PyUnicode_CheckExact(attr_name)) {
                        continue;
                    }
                    PyValue aval;
                    if (prelower_dict_lookup_unicode_exact(idict, attr_name, &aval)) {
                        if (PyValue_IsObject(aval)) {
                            prelower_enqueue(PyValue_AsKnownObjectBorrow(aval),
                                             tp, st, depth);
                        }
                        PyValue_CLOSE(aval);
                    }
                }
                Py_DECREF(idict);
            }
            if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0) {
                prelower_ensure_type_version(tp, st);
                for (Py_ssize_t j = 0;
                     j < nnames && st->qtail < PRELOWER_MAX_VISITED; j++)
                {
                    PyValueBorrow nv = PyTuple_GET_VALUE(names, j);
                    if (!PyValue_IsObject(nv)) {
                        continue;
                    }
                    PyObject *attr_name = PyValue_AsKnownObjectBorrow(nv);
                    if (!PyUnicode_CheckExact(attr_name)) {
                        continue;
                    }
                    PyValue aval;
                    if (prelower_type_mro_lookup(tp, attr_name, &aval, st)) {
                        if (PyValue_IsObject(aval)) {
                            prelower_enqueue(PyValue_AsKnownObjectBorrow(aval),
                                             tp, st, depth);
                        }
                        PyValue_CLOSE(aval);
                    }
                }
            }
        }
    }

    Py_XDECREF(owned_ref);
    return probed;
}

static void
prelower_process_item(PyObject *callable, PyTypeObject *owner_type,
                      PrelowerState *st, int depth)
{
    if (PyWeakref_CheckProxy(callable)) {
        st->cacheable = 0;
        PyObject *ref = _PyWeakref_GET_REF(callable);
        if (ref != NULL) {
            prelower_enqueue(ref, owner_type, st, depth);
            Py_DECREF(ref);
        }
        return;
    }

    if (PyMethod_Check(callable)) {
        PyValueBorrow self_val = _PyMethod_GET_SELF_VALUE(callable);
        PyObject *self_obj = (!PyValue_IsNull(self_val) &&
                              PyValue_IsObject(self_val))
            ? PyValue_AsKnownObjectBorrow(self_val)
            : NULL;
        PyObject *func_obj = PyMethod_GET_FUNCTION(callable);
        PyTypeObject *method_owner = owner_type;
        if (self_obj != NULL) {
            method_owner = PyType_Check(self_obj)
                ? (PyTypeObject *)self_obj
                : Py_TYPE(self_obj);
        }
        if (func_obj != NULL) {
            prelower_enqueue(func_obj, method_owner, st, depth);
        }
        if (self_obj != NULL && !PyType_Check(self_obj) &&
            (Py_TYPE(self_obj)->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0)
        {
            prelower_walk_instance_attrs(self_obj, method_owner, st, depth + 1);
        }
        return;
    }

    if (PyObject_TypeCheck(callable, &PyClassMethod_Type)) {
        PyObject *inner = _PyClassMethod_GetFunc(callable);
        if (inner != NULL) {
            prelower_enqueue(inner, owner_type, st, depth);
        }
        return;
    }

    if (PyObject_TypeCheck(callable, &PyStaticMethod_Type)) {
        PyObject *inner = _PyStaticMethod_GetFunc(callable);
        if (inner != NULL) {
            prelower_enqueue(inner, owner_type, st, depth);
        }
        return;
    }

    if (PyObject_TypeCheck(callable, &PyProperty_Type)) {
        _PyPropertyObject *prop = (_PyPropertyObject *)callable;
        PyValueBorrow accessors[3] = {
            PyValue_Borrow(prop->prop_get),
            PyValue_Borrow(prop->prop_set),
            PyValue_Borrow(prop->prop_del),
        };
        for (int i = 0; i < 3 && st->qtail < PRELOWER_MAX_VISITED; i++) {
            if (!PyValue_IsNull(accessors[i]) &&
                PyValue_IsObject(accessors[i]))
            {
                PyValue owned = PyValue_DUP(accessors[i]);
                prelower_enqueue(PyValue_AsKnownObjectBorrow(owned),
                                 owner_type, st, depth);
                PyValue_CLOSE(owned);
            }
        }
        return;
    }

    if (PyFunction_Check(callable)) {
        PyObject *code_obj = PyFunction_GET_CODE(callable);
        if (code_obj == NULL || !PyCode_Check(code_obj)) {
            return;
        }
        /* Mark visited functions so mutating their code/defaults/kwdefaults/
         * closure bumps prelower_cache.code_epoch in Objects/funcobject.c
         * (zero per-function check entries needed on cache lookup). */
        if (st != NULL && st->cacheable) {
            ((PyFunctionObject *)callable)->func_call_meta |=
                _Py_FUNC_META_PRELOWER_SEEN;
        }
        PyCodeObject *co = (PyCodeObject *)Py_NewRef(code_obj);
        prelower_code_rec(co, st, depth);
        if (depth >= PRELOWER_MAX_DEPTH || st->ncodes >= PRELOWER_MAX_VISITED) {
            Py_DECREF(co);
            return;
        }

        PyObject *names = co->co_names;
        if (names != NULL && PyTuple_CheckExact(names)) {
            Py_INCREF(names);
            PyObject *globals = PyFunction_GET_GLOBALS(callable);
            int has_exact_globals = (globals != NULL &&
                                     PyDict_CheckExact(globals));
            if (has_exact_globals) {
                prelower_track_dict(globals, st);
                Py_INCREF(globals);
            }
            if (owner_type != NULL) {
                prelower_ensure_type_version(owner_type, st);
            }
            Py_ssize_t nnames = PyTuple_GET_SIZE(names);
            int probed_containers = 0;
            for (Py_ssize_t i = 0;
                 i < nnames && st->qtail < PRELOWER_MAX_VISITED; i++)
            {
                PyValueBorrow nv = PyTuple_GET_VALUE(names, i);
                if (!PyValue_IsObject(nv)) {
                    continue;
                }
                PyObject *name = PyValue_AsKnownObjectBorrow(nv);
                if (!PyUnicode_CheckExact(name)) {
                    continue;
                }
                if (has_exact_globals) {
                    PyValue val;
                    if (prelower_dict_lookup_unicode_exact(globals, name, &val)) {
                        if (PyValue_IsObject(val)) {
                            PyObject *val_obj = PyValue_AsKnownObjectBorrow(val);
                            prelower_enqueue(val_obj, owner_type, st, depth + 1);
                            if (probed_containers < PRELOWER_MAX_CONTAINERS_PER_FUNC &&
                                prelower_probe_container_attrs(
                                    val_obj, names, st, depth + 1))
                            {
                                probed_containers++;
                            }
                        }
                        PyValue_CLOSE(val);
                    }
                }
                if (owner_type != NULL) {
                    PyValue val;
                    if (prelower_type_mro_lookup(owner_type, name, &val, st)) {
                        if (PyValue_IsObject(val)) {
                            /* Preserve owner_type (not defining base bt) so
                             * template-method calls on self discover subclass
                             * overrides (Base.__del__ -> Base.close -> Sub._impl). */
                            prelower_enqueue(
                                PyValue_AsKnownObjectBorrow(val),
                                owner_type, st, depth + 1);
                        }
                        PyValue_CLOSE(val);
                    }
                }
            }
            if (has_exact_globals) {
                Py_DECREF(globals);
            }
            Py_DECREF(names);
        }

        PyObject *closure = PyFunction_GET_CLOSURE(callable);
        if (closure != NULL && PyTuple_CheckExact(closure)) {
            Py_INCREF(closure);
            Py_ssize_t n = PyTuple_GET_SIZE(closure);
            int probed_closure_containers = 0;
            for (Py_ssize_t i = 0;
                 i < n && st->qtail < PRELOWER_MAX_VISITED; i++)
            {
                PyValueBorrow cv = PyTuple_GET_VALUE(closure, i);
                if (!PyValue_IsObject(cv)) {
                    continue;
                }
                PyObject *cell = PyValue_AsKnownObjectBorrow(cv);
                if (!PyCell_Check(cell)) {
                    continue;
                }
                PyValueBorrow cellv = PyCell_GET_VALUE(cell);
                prelower_add_check(st, cell, PRELOWER_CHK_CELL,
                                   (uint64_t)prelower_val_obj_addr(cellv));
                if (!PyValue_IsNull(cellv) && PyValue_IsObject(cellv)) {
                    PyValue owned = PyValue_DUP(cellv);
                    PyObject *cobj = PyValue_AsKnownObjectBorrow(owned);
                    prelower_enqueue(cobj, owner_type, st, depth + 1);
                    if (co->co_names != NULL &&
                        PyTuple_CheckExact(co->co_names) &&
                        probed_closure_containers < PRELOWER_MAX_CONTAINERS_PER_FUNC &&
                        prelower_probe_container_attrs(
                            cobj, co->co_names, st, depth + 1))
                    {
                        probed_closure_containers++;
                    }
                    PyValue_CLOSE(owned);
                }
            }
            Py_DECREF(closure);
        }

        PyObject *probe_names = (co->co_names != NULL &&
                                 PyTuple_CheckExact(co->co_names))
            ? co->co_names
            : NULL;

        PyObject *defaults = PyFunction_GET_DEFAULTS(callable);
        if (defaults != NULL && PyTuple_CheckExact(defaults)) {
            Py_INCREF(defaults);
            Py_ssize_t n = PyTuple_GET_SIZE(defaults);
            int probed_default_containers = 0;
            for (Py_ssize_t i = 0;
                 i < n && st->qtail < PRELOWER_MAX_VISITED; i++)
            {
                PyValueBorrow dv = PyTuple_GET_VALUE(defaults, i);
                if (PyValue_IsObject(dv)) {
                    PyValue owned = PyValue_DUP(dv);
                    PyObject *dobj = PyValue_AsKnownObjectBorrow(owned);
                    prelower_enqueue(dobj, owner_type, st, depth + 1);
                    if (probe_names != NULL &&
                        probed_default_containers < PRELOWER_MAX_CONTAINERS_PER_FUNC &&
                        prelower_probe_container_attrs(
                            dobj, probe_names, st, depth + 1))
                    {
                        probed_default_containers++;
                    }
                    PyValue_CLOSE(owned);
                }
            }
            Py_DECREF(defaults);
        }

        PyObject *kwdefaults = PyFunction_GET_KW_DEFAULTS(callable);
        if (kwdefaults != NULL && PyDict_CheckExact(kwdefaults)) {
            prelower_track_dict(kwdefaults, st);
            Py_INCREF(kwdefaults);
            Py_ssize_t pos = 0;
            PyValueBorrow k, v;
            int probed_kwdefault_containers = 0;
            while (st->qtail < PRELOWER_MAX_VISITED &&
                   _PyDict_NextBorrowed(kwdefaults, &pos, &k, &v))
            {
                if (PyValue_IsObject(v)) {
                    PyValue owned = PyValue_DUP(v);
                    PyObject *dobj = PyValue_AsKnownObjectBorrow(owned);
                    prelower_enqueue(dobj, owner_type, st, depth + 1);
                    if (probe_names != NULL &&
                        probed_kwdefault_containers < PRELOWER_MAX_CONTAINERS_PER_FUNC &&
                        prelower_probe_container_attrs(
                            dobj, probe_names, st, depth + 1))
                    {
                        probed_kwdefault_containers++;
                    }
                    PyValue_CLOSE(owned);
                }
            }
            Py_DECREF(kwdefaults);
        }

        Py_DECREF(co);
        return;
    }

    if (PyType_Check(callable)) {
        PyTypeObject *cls = (PyTypeObject *)callable;
        if ((cls->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0) {
            prelower_ensure_type_version(cls, st);
            PyValue val;
            if (prelower_type_mro_lookup(cls, &_Py_ID(__new__), &val, st)) {
                if (PyValue_IsObject(val)) {
                    prelower_enqueue(PyValue_AsKnownObjectBorrow(val),
                                     cls, st, depth + 1);
                }
                PyValue_CLOSE(val);
            }
            if (prelower_type_mro_lookup(cls, &_Py_ID(__init__), &val, st)) {
                if (PyValue_IsObject(val)) {
                    prelower_enqueue(PyValue_AsKnownObjectBorrow(val),
                                     cls, st, depth + 1);
                }
                PyValue_CLOSE(val);
            }
            PyTypeObject *meta = Py_TYPE(cls);
            if ((meta->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0) {
                prelower_ensure_type_version(meta, st);
                if (prelower_type_mro_lookup(meta, &_Py_ID(__call__), &val, st)) {
                    if (PyValue_IsObject(val)) {
                        prelower_enqueue(PyValue_AsKnownObjectBorrow(val),
                                         meta, st, depth + 1);
                    }
                    PyValue_CLOSE(val);
                }
            }
        }
        return;
    }

    /* Heap-type callable instances (e.g. __call__, functools.partial) and
     * custom descriptors (__get__): unwrap via non-re-entrant MRO lookup and
     * zero-allocation instance/member inspection. */
    PyTypeObject *tp = Py_TYPE(callable);
    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0 &&
        (tp->tp_call != NULL || tp->tp_descr_get != NULL))
    {
        prelower_ensure_type_version(tp, st);
        if (tp->tp_call != NULL) {
            PyValue val;
            if (prelower_type_mro_lookup(tp, &_Py_ID(__call__), &val, st)) {
                if (PyValue_IsObject(val)) {
                    prelower_enqueue(PyValue_AsKnownObjectBorrow(val),
                                     tp, st, depth + 1);
                }
                PyValue_CLOSE(val);
            }
        }
        if (tp->tp_descr_get != NULL) {
            PyValue val;
            if (prelower_type_mro_lookup(tp, &_Py_ID(__get__), &val, st)) {
                if (PyValue_IsObject(val)) {
                    prelower_enqueue(PyValue_AsKnownObjectBorrow(val),
                                     tp, st, depth + 1);
                }
                PyValue_CLOSE(val);
            }
        }
        prelower_walk_instance_attrs(callable, owner_type, st, depth + 1);
    }
}

static void
prelower_drain_bfs(PrelowerState *st)
{
    while (st->qhead < st->qtail && st->ncodes < PRELOWER_MAX_VISITED) {
        PrelowerQueueItem item = st->queue[st->qhead++];
        prelower_process_item(item.callable, item.owner_type, st, item.depth);
        Py_DECREF(item.callable);
        Py_XDECREF((PyObject *)item.owner_type);
    }
    while (st->qhead < st->qtail) {
        PrelowerQueueItem item = st->queue[st->qhead++];
        Py_DECREF(item.callable);
        Py_XDECREF((PyObject *)item.owner_type);
    }
}

static void
prelower_init_state(PrelowerState *st, PyInterpreterState *interp,
                    int allow_assign_type_ver)
{
    st->ncodes = 0;
    st->nobjs = 0;
    st->qhead = 0;
    st->qtail = 0;
    st->nchecks = 0;
    st->allow_assign_type_ver = allow_assign_type_ver;
    st->can_track_dicts = (interp != NULL &&
        FT_ATOMIC_LOAD_PTR_ACQUIRE(
            interp->dict_state.watchers[MODULE_WATCHER_ID]) != NULL);
    st->cacheable = (interp != NULL && !interp->prelower_cache.disabled &&
                     st->can_track_dicts);
}

static void
prelower_run_cached_item(PyInterpreterState *interp, PyObject *obj,
                         PyTypeObject *owner_type, int allow_assign_type_ver,
                         int start_depth, uint64_t code_epoch,
                         uint64_t type_epoch, uint64_t dict_epoch);

static void
prelower_handle_root_attr_obj(PyInterpreterState *interp, PyObject *root_inst,
                              PyObject *elem, PyTypeObject *owner_type,
                              int allow_assign_type_ver, int fast_depth,
                              uint64_t code_epoch, uint64_t type_epoch,
                              uint64_t dict_epoch);

static void
prelower_probe_type_mro_cached(PyInterpreterState *interp, PyCodeObject *co,
                               PyTypeObject *cls, int allow_assign_type_ver,
                               uint64_t *code_epoch, uint64_t *type_epoch,
                               uint64_t *dict_epoch)
{
    if (cls == NULL || co == NULL || co->co_names == NULL ||
        !PyTuple_CheckExact(co->co_names))
    {
        return;
    }
    if (interp != NULL &&
        prelower_cache_lookup(interp, (PyObject *)co, cls, NULL,
                              PRELOWER_KIND_CONTAINER_MRO,
                              *code_epoch, *type_epoch, *dict_epoch) != NULL)
    {
        return;
    }
    PrelowerState st;
    prelower_init_state(&st, interp, allow_assign_type_ver);
    prelower_ensure_type_version(cls, &st);
    PyObject *names = Py_NewRef(co->co_names);
    Py_ssize_t nnames = PyTuple_GET_SIZE(names);
    for (Py_ssize_t j = 0; j < nnames && st.qtail < PRELOWER_MAX_VISITED; j++) {
        PyValueBorrow nv = PyTuple_GET_VALUE(names, j);
        if (!PyValue_IsObject(nv)) {
            continue;
        }
        PyObject *attr_name = PyValue_AsKnownObjectBorrow(nv);
        if (!PyUnicode_CheckExact(attr_name)) {
            continue;
        }
        PyValue aval;
        if (prelower_type_mro_lookup(cls, attr_name, &aval, &st)) {
            if (PyValue_IsObject(aval)) {
                prelower_enqueue(PyValue_AsKnownObjectBorrow(aval),
                                 cls, &st, 1);
            }
            PyValue_CLOSE(aval);
        }
    }
    Py_DECREF(names);
    prelower_drain_bfs(&st);
    if (interp != NULL) {
        prelower_cache_store(interp, (PyObject *)co, cls, NULL,
                             PRELOWER_KIND_CONTAINER_MRO, 0, &st,
                             *code_epoch, *type_epoch, *dict_epoch);
        prelower_load_epochs(interp, code_epoch, type_epoch, dict_epoch);
    }
}

static void
prelower_handle_fn_attached_obj(PyInterpreterState *interp, PyObject *root_fn,
                                PyCodeObject *co, PyObject *obj,
                                PyTypeObject *owner_type,
                                int allow_assign_type_ver, int fast_depth,
                                int *probed_containers,
                                uint64_t *code_epoch, uint64_t *type_epoch,
                                uint64_t *dict_epoch)
{
    if (obj == NULL || obj == Py_None || PyLong_CheckExact(obj) ||
        PyUnicode_CheckExact(obj) || PyBytes_CheckExact(obj) ||
        PyFloat_CheckExact(obj) || PyBool_Check(obj) ||
        PyTuple_CheckExact(obj) || PyList_CheckExact(obj) ||
        PyDict_CheckExact(obj) || PyAnySet_CheckExact(obj))
    {
        return;
    }
    if (obj != root_fn && prelower_is_actionable(obj)) {
        prelower_handle_root_attr_obj(
            interp, root_fn, obj, owner_type, allow_assign_type_ver,
            fast_depth, *code_epoch, *type_epoch, *dict_epoch);
    }
    if (co->co_names == NULL || !PyTuple_CheckExact(co->co_names) ||
        *probed_containers >= PRELOWER_MAX_CONTAINERS_PER_FUNC)
    {
        return;
    }
    if (PyType_Check(obj)) {
        (*probed_containers)++;
        prelower_probe_type_mro_cached(
            interp, co, (PyTypeObject *)obj, allow_assign_type_ver,
            code_epoch, type_epoch, dict_epoch);
        return;
    }
    if (PyModule_Check(obj) || PyWeakref_CheckProxy(obj)) {
        PrelowerState st;
        prelower_init_state(&st, interp, allow_assign_type_ver);
        if (prelower_probe_container_attrs(obj, co->co_names, &st, 1)) {
            (*probed_containers)++;
            prelower_drain_bfs(&st);
        }
        return;
    }
    if (PyFunction_Check(obj) || PyMethod_Check(obj) ||
        PyCFunction_Check(obj) || PyCode_Check(obj))
    {
        return;
    }
    PyTypeObject *tp = Py_TYPE(obj);
    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 && tp->tp_dictoffset == 0) {
        return;
    }
    (*probed_containers)++;
    /* Probe instance's own inline values or __dict__. */
    PyObject *idict = NULL;
    if ((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) != 0) {
        PyDictObject *md = _PyObject_GetManagedDict(obj);
        if (md != NULL) {
            idict = (PyObject *)md;
        }
        else if ((tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0) {
            PyDictValues *values = _PyObject_InlineValues(obj);
            if (values != NULL && values->valid) {
                uint8_t cap = values->capacity;
                for (uint8_t k = 0; k < cap; k++) {
                    PyValueBorrow iv = PyValue_Borrow(values->values[k]);
                    if (!PyValue_IsNull(iv) && PyValue_IsObject(iv)) {
                        prelower_handle_root_attr_obj(
                            interp, root_fn, PyValue_AsKnownObjectBorrow(iv),
                            tp, allow_assign_type_ver, fast_depth,
                            *code_epoch, *type_epoch, *dict_epoch);
                    }
                }
            }
        }
    }
    else if (tp->tp_dictoffset != 0) {
        PyObject **dictptr = _PyObject_ComputedDictPointer(obj);
        if (dictptr != NULL && *dictptr != NULL &&
            PyDict_CheckExact(*dictptr))
        {
            idict = *dictptr;
        }
    }
    if (idict != NULL && PyDict_GET_SIZE(idict) > 0) {
        Py_INCREF(idict);
        PyObject *names = Py_NewRef(co->co_names);
        Py_ssize_t nnames = PyTuple_GET_SIZE(names);
        for (Py_ssize_t j = 0; j < nnames; j++) {
            PyValueBorrow nv = PyTuple_GET_VALUE(names, j);
            if (!PyValue_IsObject(nv)) {
                continue;
            }
            PyObject *attr_name = PyValue_AsKnownObjectBorrow(nv);
            if (!PyUnicode_CheckExact(attr_name)) {
                continue;
            }
            PyValue aval;
            if (prelower_dict_lookup_unicode_exact(idict, attr_name, &aval)) {
                if (PyValue_IsObject(aval)) {
                    prelower_handle_root_attr_obj(
                        interp, root_fn, PyValue_AsKnownObjectBorrow(aval),
                        tp, allow_assign_type_ver, fast_depth,
                        *code_epoch, *type_epoch, *dict_epoch);
                }
                PyValue_CLOSE(aval);
            }
        }
        Py_DECREF(names);
        Py_DECREF(idict);
    }
    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0) {
        prelower_probe_type_mro_cached(
            interp, co, tp, allow_assign_type_ver,
            code_epoch, type_epoch, dict_epoch);
    }
}

/* Decompose a PyFunctionObject into:
 *   1. (co, globals, owner_type) — cached per code object so fresh closures
 *      created from the same PyCodeObject share a single O(1) cache entry.
 *   2. Per-function closure, defaults, and kwdefaults — scanned cheaply
 *      against the cache only when non-NULL. */
static void
prelower_run_cached_function(PyInterpreterState *interp, PyObject *func_obj,
                             PyTypeObject *owner_type,
                             int allow_assign_type_ver, int fast_depth,
                             uint64_t code_epoch, uint64_t type_epoch,
                             uint64_t dict_epoch)
{
    PyObject *code_obj = PyFunction_GET_CODE(func_obj);
    if (code_obj == NULL || !PyCode_Check(code_obj)) {
        return;
    }
    PyCodeObject *co = (PyCodeObject *)Py_NewRef(code_obj);
    PyObject *globals = PyFunction_GET_GLOBALS(func_obj);

    /* Part 1: (co, globals, owner_type) */
    if (interp == NULL ||
        prelower_cache_lookup(interp, (PyObject *)co, owner_type, globals,
                              PRELOWER_KIND_ROOT,
                              code_epoch, type_epoch, dict_epoch) == NULL)
    {
        PrelowerState st;
        prelower_init_state(&st, interp, allow_assign_type_ver);
        prelower_code_rec(co, &st, 0);
        PyObject *names = co->co_names;
        if (names != NULL && PyTuple_CheckExact(names)) {
            Py_INCREF(names);
            int has_exact_globals = (globals != NULL &&
                                     PyDict_CheckExact(globals));
            if (has_exact_globals) {
                prelower_track_dict(globals, &st);
                Py_INCREF(globals);
            }
            if (owner_type != NULL) {
                prelower_ensure_type_version(owner_type, &st);
            }
            Py_ssize_t nnames = PyTuple_GET_SIZE(names);
            int probed_containers = 0;
            for (Py_ssize_t i = 0;
                 i < nnames && st.qtail < PRELOWER_MAX_VISITED; i++)
            {
                PyValueBorrow nv = PyTuple_GET_VALUE(names, i);
                if (!PyValue_IsObject(nv)) {
                    continue;
                }
                PyObject *name = PyValue_AsKnownObjectBorrow(nv);
                if (!PyUnicode_CheckExact(name)) {
                    continue;
                }
                if (has_exact_globals) {
                    PyValue val;
                    if (prelower_dict_lookup_unicode_exact(globals, name, &val)) {
                        if (PyValue_IsObject(val)) {
                            PyObject *val_obj = PyValue_AsKnownObjectBorrow(val);
                            prelower_enqueue(val_obj, owner_type, &st, 1);
                            if (probed_containers < PRELOWER_MAX_CONTAINERS_PER_FUNC &&
                                prelower_probe_container_attrs(
                                    val_obj, names, &st, 1))
                            {
                                probed_containers++;
                            }
                        }
                        PyValue_CLOSE(val);
                    }
                }
                if (owner_type != NULL) {
                    PyValue val;
                    if (prelower_type_mro_lookup(owner_type, name, &val, &st)) {
                        if (PyValue_IsObject(val)) {
                            prelower_enqueue(
                                PyValue_AsKnownObjectBorrow(val),
                                owner_type, &st, 1);
                        }
                        PyValue_CLOSE(val);
                    }
                }
            }
            if (has_exact_globals) {
                Py_DECREF(globals);
            }
            Py_DECREF(names);
        }
        prelower_drain_bfs(&st);
        if (interp != NULL) {
            prelower_cache_store(interp, (PyObject *)co, owner_type, globals,
                                 PRELOWER_KIND_ROOT, 0, &st,
                                 code_epoch, type_epoch, dict_epoch);
            prelower_load_epochs(interp, &code_epoch, &type_epoch, &dict_epoch);
        }
    }

    /* Part 2: per-function closure, defaults, kwdefaults */
    PyObject *closure = PyFunction_GET_CLOSURE(func_obj);
    PyObject *defaults = PyFunction_GET_DEFAULTS(func_obj);
    PyObject *kwdefaults = PyFunction_GET_KW_DEFAULTS(func_obj);
    if (closure == NULL && defaults == NULL && kwdefaults == NULL) {
        Py_DECREF(co);
        return;
    }

    if (closure != NULL && PyTuple_CheckExact(closure)) {
        Py_INCREF(closure);
        Py_ssize_t n = PyTuple_GET_SIZE(closure);
        int probed_closure_containers = 0;
        for (Py_ssize_t i = 0; i < n; i++) {
            PyValueBorrow cv = PyTuple_GET_VALUE(closure, i);
            if (!PyValue_IsObject(cv)) {
                continue;
            }
            PyObject *cell = PyValue_AsKnownObjectBorrow(cv);
            if (!PyCell_Check(cell)) {
                continue;
            }
            PyValueBorrow cellv = PyCell_GET_VALUE(cell);
            if (!PyValue_IsNull(cellv) && PyValue_IsObject(cellv)) {
                PyValue owned = PyValue_DUP(cellv);
                prelower_handle_fn_attached_obj(
                    interp, func_obj, co, PyValue_AsKnownObjectBorrow(owned),
                    owner_type, allow_assign_type_ver, fast_depth + 1,
                    &probed_closure_containers,
                    &code_epoch, &type_epoch, &dict_epoch);
                PyValue_CLOSE(owned);
            }
        }
        Py_DECREF(closure);
    }

    if (defaults != NULL && PyTuple_CheckExact(defaults)) {
        Py_INCREF(defaults);
        Py_ssize_t n = PyTuple_GET_SIZE(defaults);
        int probed_default_containers = 0;
        for (Py_ssize_t i = 0; i < n; i++) {
            PyValueBorrow dv = PyTuple_GET_VALUE(defaults, i);
            if (PyValue_IsObject(dv)) {
                PyValue owned = PyValue_DUP(dv);
                prelower_handle_fn_attached_obj(
                    interp, func_obj, co, PyValue_AsKnownObjectBorrow(owned),
                    owner_type, allow_assign_type_ver, fast_depth + 1,
                    &probed_default_containers,
                    &code_epoch, &type_epoch, &dict_epoch);
                PyValue_CLOSE(owned);
            }
        }
        Py_DECREF(defaults);
    }

    if (kwdefaults != NULL && PyDict_CheckExact(kwdefaults)) {
        Py_INCREF(kwdefaults);
        Py_ssize_t pos = 0;
        PyValueBorrow k, v;
        int probed_kwdefault_containers = 0;
        while (_PyDict_NextBorrowed(kwdefaults, &pos, &k, &v)) {
            if (PyValue_IsObject(v)) {
                PyValue owned = PyValue_DUP(v);
                prelower_handle_fn_attached_obj(
                    interp, func_obj, co, PyValue_AsKnownObjectBorrow(owned),
                    owner_type, allow_assign_type_ver, fast_depth + 1,
                    &probed_kwdefault_containers,
                    &code_epoch, &type_epoch, &dict_epoch);
                PyValue_CLOSE(owned);
            }
        }
        Py_DECREF(kwdefaults);
    }

    Py_DECREF(co);
}

static void
prelower_run_cached_item(PyInterpreterState *interp, PyObject *obj,
                         PyTypeObject *owner_type, int allow_assign_type_ver,
                         int start_depth, uint64_t code_epoch,
                         uint64_t type_epoch, uint64_t dict_epoch)
{
    if (!prelower_is_actionable(obj)) {
        return;
    }
    if (PyFunction_Check(obj) && start_depth == 0) {
        prelower_run_cached_function(interp, obj, owner_type,
                                     allow_assign_type_ver, 0,
                                     code_epoch, type_epoch, dict_epoch);
        return;
    }
    int is_heap_type = (PyType_Check(obj) &&
                        (((PyTypeObject *)obj)->tp_flags &
                         Py_TPFLAGS_HEAPTYPE) != 0);
    if (is_heap_type && interp != NULL &&
        prelower_cache_lookup(interp, obj, owner_type, NULL,
                              PRELOWER_KIND_ROOT,
                              code_epoch, type_epoch, dict_epoch) != NULL)
    {
        return;
    }
    PrelowerState st;
    prelower_init_state(&st, interp, allow_assign_type_ver);
    int bfs_depth = is_heap_type ? 0 : start_depth;
    prelower_enqueue(obj, owner_type, &st, bfs_depth);
    prelower_drain_bfs(&st);
    if (is_heap_type && interp != NULL) {
        prelower_cache_store(interp, obj, owner_type, NULL,
                             PRELOWER_KIND_ROOT, 0, &st,
                             code_epoch, type_epoch, dict_epoch);
    }
}

static void
prelower_handle_root_attr_obj(PyInterpreterState *interp, PyObject *root_inst,
                              PyObject *elem, PyTypeObject *owner_type,
                              int allow_assign_type_ver, int fast_depth,
                              uint64_t code_epoch, uint64_t type_epoch,
                              uint64_t dict_epoch)
{
    if (elem == NULL || elem == root_inst || !prelower_is_actionable(elem)) {
        return;
    }
    if (PyType_Check(elem) && interp != NULL &&
        prelower_cache_lookup(interp, elem, owner_type, NULL,
                              PRELOWER_KIND_ROOT,
                              code_epoch, type_epoch, dict_epoch) != NULL)
    {
        return;
    }
    if (PyFunction_Check(elem)) {
        PyObject *co = PyFunction_GET_CODE(elem);
        if (co != NULL && PyCode_Check(co) &&
            PyFunction_GET_CLOSURE(elem) == NULL &&
            PyFunction_GET_DEFAULTS(elem) == NULL &&
            PyFunction_GET_KW_DEFAULTS(elem) == NULL &&
            interp != NULL &&
            prelower_cache_lookup(interp, co, owner_type,
                                  PyFunction_GET_GLOBALS(elem),
                                  PRELOWER_KIND_ROOT,
                                  code_epoch, type_epoch, dict_epoch) != NULL)
        {
            return;
        }
        if (fast_depth < 3) {
            Py_INCREF(elem);
            prelower_run_cached_function(interp, elem, owner_type,
                                         allow_assign_type_ver, fast_depth,
                                         code_epoch, type_epoch, dict_epoch);
            Py_DECREF(elem);
            return;
        }
    }
    Py_INCREF(elem);
    prelower_run_cached_item(interp, elem, owner_type, allow_assign_type_ver,
                             1, code_epoch, type_epoch, dict_epoch);
    Py_DECREF(elem);
}

/* Walk a transient root instance's own attributes (used on the fast path for
 * callable heap-type instances and bound methods) so each actionable attribute
 * can hit the per-interpreter cache in O(1) without allocating a PrelowerState. */
static void
prelower_walk_root_instance_attrs(PyInterpreterState *interp, PyObject *obj,
                                  PyTypeObject *owner_type,
                                  int has_object_members,
                                  int allow_assign_type_ver,
                                  uint64_t code_epoch, uint64_t type_epoch,
                                  uint64_t dict_epoch)
{
    PyTypeObject *tp = Py_TYPE(obj);
    if ((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) != 0) {
        PyDictObject *md = _PyObject_GetManagedDict(obj);
        if (md != NULL) {
            Py_INCREF(md);
            Py_ssize_t pos = 0;
            PyValueBorrow k, v;
            while (_PyDict_NextBorrowed((PyObject *)md, &pos, &k, &v)) {
                if (PyValue_IsObject(v)) {
                    prelower_handle_root_attr_obj(
                        interp, obj, PyValue_AsKnownObjectBorrow(v),
                        owner_type, allow_assign_type_ver, 1,
                        code_epoch, type_epoch, dict_epoch);
                }
            }
            Py_DECREF(md);
        }
        else if ((tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0) {
            PyDictValues *values = _PyObject_InlineValues(obj);
            if (values != NULL && values->valid) {
                uint8_t cap = values->capacity;
                for (uint8_t i = 0; i < cap; i++) {
                    PyValueBorrow v = PyValue_Borrow(values->values[i]);
                    if (!PyValue_IsNull(v) && PyValue_IsObject(v)) {
                        prelower_handle_root_attr_obj(
                            interp, obj, PyValue_AsKnownObjectBorrow(v),
                            owner_type, allow_assign_type_ver, 1,
                            code_epoch, type_epoch, dict_epoch);
                    }
                }
            }
        }
    }
    else if (tp->tp_dictoffset != 0) {
        PyObject **dictptr = _PyObject_ComputedDictPointer(obj);
        if (dictptr != NULL && *dictptr != NULL &&
            PyDict_CheckExact(*dictptr))
        {
            PyObject *d = Py_NewRef(*dictptr);
            Py_ssize_t pos = 0;
            PyValueBorrow k, v;
            while (_PyDict_NextBorrowed(d, &pos, &k, &v)) {
                if (PyValue_IsObject(v)) {
                    prelower_handle_root_attr_obj(
                        interp, obj, PyValue_AsKnownObjectBorrow(v),
                        owner_type, allow_assign_type_ver, 1,
                        code_epoch, type_epoch, dict_epoch);
                }
            }
            Py_DECREF(d);
        }
    }

    if (!has_object_members) {
        return;
    }

    PyObject *mro = tp->tp_mro;
    if (mro == NULL || !PyTuple_CheckExact(mro)) {
        return;
    }
    Py_INCREF(mro);
    Py_ssize_t nmro = PyTuple_GET_SIZE(mro);
    if (nmro > PRELOWER_MAX_MRO) {
        nmro = PRELOWER_MAX_MRO;
    }
    for (Py_ssize_t j = 0; j < nmro; j++) {
        PyValueBorrow bv = PyTuple_GET_VALUE(mro, j);
        if (!PyValue_IsObject(bv)) {
            continue;
        }
        PyObject *bt_obj = PyValue_AsKnownObjectBorrow(bv);
        if (!PyType_Check(bt_obj)) {
            continue;
        }
        PyTypeObject *bt = (PyTypeObject *)bt_obj;
        if ((bt->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
            bt->tp_members == NULL)
        {
            continue;
        }
        int is_partial = (bt->tp_name != NULL &&
                          strcmp(bt->tp_name, "functools.partial") == 0);
        for (const PyMemberDef *m = bt->tp_members; m->name != NULL; m++) {
            if ((m->flags & Py_RELATIVE_OFFSET) != 0 ||
                m->offset < (Py_ssize_t)sizeof(PyObject))
            {
                continue;
            }
            if (m->type == _Py_T_OBJECT || m->type == Py_T_OBJECT_EX) {
                PyObject *field = *(PyObject **)((char *)obj + m->offset);
                if (field == NULL) {
                    continue;
                }
                if (is_partial && strcmp(m->name, "args") == 0 &&
                    PyTuple_CheckExact(field))
                {
                    Py_INCREF(field);
                    Py_ssize_t n = PyTuple_GET_SIZE(field);
                    for (Py_ssize_t i = 0; i < n; i++) {
                        PyValueBorrow dv = PyTuple_GET_VALUE(field, i);
                        if (PyValue_IsObject(dv)) {
                            prelower_handle_root_attr_obj(
                                interp, obj, PyValue_AsKnownObjectBorrow(dv),
                                owner_type, allow_assign_type_ver, 1,
                                code_epoch, type_epoch, dict_epoch);
                        }
                    }
                    Py_DECREF(field);
                }
                else if (is_partial && strcmp(m->name, "keywords") == 0 &&
                         PyDict_CheckExact(field))
                {
                    Py_INCREF(field);
                    Py_ssize_t pos = 0;
                    PyValueBorrow k, v;
                    while (_PyDict_NextBorrowed(field, &pos, &k, &v)) {
                        if (PyValue_IsObject(v)) {
                            prelower_handle_root_attr_obj(
                                interp, obj, PyValue_AsKnownObjectBorrow(v),
                                owner_type, allow_assign_type_ver, 1,
                                code_epoch, type_epoch, dict_epoch);
                        }
                    }
                    Py_DECREF(field);
                }
                else {
                    prelower_handle_root_attr_obj(
                        interp, obj, field, owner_type, allow_assign_type_ver,
                        1, code_epoch, type_epoch, dict_epoch);
                }
            }
            else if (m->type == _Py_T_VALUE || m->type == _Py_T_VALUE_EX) {
                PyValueBorrow fv = PyValue_Borrow(
                    *(PyValue *)((char *)obj + m->offset));
                if (!PyValue_IsNull(fv) && PyValue_IsObject(fv)) {
                    prelower_handle_root_attr_obj(
                        interp, obj, PyValue_AsKnownObjectBorrow(fv),
                        owner_type, allow_assign_type_ver, 1,
                        code_epoch, type_epoch, dict_epoch);
                }
            }
        }
    }
    Py_DECREF(mro);
}

void
_PyCode_PrelowerCallableGraph(PyObject *callable, PyTypeObject *owner_type)
{
    if (callable == NULL || !prelower_is_actionable(callable)) {
        return;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    PyInterpreterState *interp = (tstate != NULL) ? tstate->interp : NULL;
    /* Callers from update_one_slot() pass owner_type != NULL while holding
     * the type lock; only assign new type version tags when owner_type == NULL. */
    int allow_assign_type_ver = (owner_type == NULL);
    uint64_t code_epoch = 0, type_epoch = 0, dict_epoch = 0;
    if (interp != NULL) {
        prelower_load_epochs(interp, &code_epoch, &type_epoch, &dict_epoch);
    }

    /* Fast path 1: direct plain-function or heap-type root hit. */
    if (interp != NULL) {
        if (PyFunction_Check(callable)) {
            if (PyFunction_GET_CLOSURE(callable) == NULL &&
                PyFunction_GET_DEFAULTS(callable) == NULL &&
                PyFunction_GET_KW_DEFAULTS(callable) == NULL)
            {
                PyObject *co = PyFunction_GET_CODE(callable);
                if (co != NULL && PyCode_Check(co) &&
                    prelower_cache_lookup(interp, co, owner_type,
                                          PyFunction_GET_GLOBALS(callable),
                                          PRELOWER_KIND_ROOT,
                                          code_epoch, type_epoch,
                                          dict_epoch) != NULL)
                {
                    return;
                }
            }
        }
        else if (PyType_Check(callable) &&
                 (((PyTypeObject *)callable)->tp_flags &
                  Py_TPFLAGS_HEAPTYPE) != 0)
        {
            if (prelower_cache_lookup(interp, callable, owner_type, NULL,
                                      PRELOWER_KIND_ROOT,
                                      code_epoch, type_epoch,
                                      dict_epoch) != NULL)
            {
                return;
            }
        }
    }

    PyObject *saved_exc = PyErr_GetRaisedException();

    /* Fast path 2: bound method (commonly recreated per weakref.ref call). */
    if (PyMethod_Check(callable) && allow_assign_type_ver && interp != NULL) {
        PyValueBorrow self_val = _PyMethod_GET_SELF_VALUE(callable);
        PyObject *self_obj = (!PyValue_IsNull(self_val) &&
                              PyValue_IsObject(self_val))
            ? PyValue_AsKnownObjectBorrow(self_val)
            : NULL;
        PyObject *func_obj = PyMethod_GET_FUNCTION(callable);
        PyTypeObject *method_owner = owner_type;
        if (self_obj != NULL) {
            method_owner = PyType_Check(self_obj)
                ? (PyTypeObject *)self_obj
                : Py_TYPE(self_obj);
        }
        if (func_obj != NULL) {
            prelower_run_cached_item(interp, func_obj, method_owner,
                                     allow_assign_type_ver, 0,
                                     code_epoch, type_epoch, dict_epoch);
        }
        if (self_obj != NULL && !PyType_Check(self_obj) &&
            (Py_TYPE(self_obj)->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0)
        {
            int has_members = prelower_type_has_object_members(Py_TYPE(self_obj));
            prelower_walk_root_instance_attrs(
                interp, self_obj, method_owner, has_members,
                allow_assign_type_ver, code_epoch, type_epoch, dict_epoch);
        }
        PyErr_Clear();
        if (saved_exc != NULL) {
            PyErr_SetRaisedException(saved_exc);
        }
        return;
    }

    /* Fast path 3: callable/descriptor heap-type instance. Cache the class's
     * __call__/__get__ graph under PRELOWER_KIND_CALLABLE_TYPE, then scan only
     * this instance's own actionable attributes against the cache. */
    if (!PyFunction_Check(callable) && !PyMethod_Check(callable) &&
        !PyType_Check(callable) && !PyWeakref_CheckProxy(callable) &&
        !PyObject_TypeCheck(callable, &PyClassMethod_Type) &&
        !PyObject_TypeCheck(callable, &PyStaticMethod_Type) &&
        !PyObject_TypeCheck(callable, &PyProperty_Type) &&
        allow_assign_type_ver && interp != NULL)
    {
        PyTypeObject *tp = Py_TYPE(callable);
        if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0 &&
            (tp->tp_call != NULL || tp->tp_descr_get != NULL))
        {
            const PrelowerCacheEntry *hit = prelower_cache_lookup(
                interp, (PyObject *)tp, NULL, NULL,
                PRELOWER_KIND_CALLABLE_TYPE,
                code_epoch, type_epoch, dict_epoch);
            int has_members;
            if (hit != NULL) {
                has_members = hit->has_object_members;
            }
            else {
                PrelowerState st;
                prelower_init_state(&st, interp, allow_assign_type_ver);
                prelower_ensure_type_version(tp, &st);
                if (tp->tp_call != NULL) {
                    PyValue val;
                    if (prelower_type_mro_lookup(tp, &_Py_ID(__call__), &val, &st)) {
                        if (PyValue_IsObject(val)) {
                            prelower_enqueue(PyValue_AsKnownObjectBorrow(val),
                                             tp, &st, 1);
                        }
                        PyValue_CLOSE(val);
                    }
                }
                if (tp->tp_descr_get != NULL) {
                    PyValue val;
                    if (prelower_type_mro_lookup(tp, &_Py_ID(__get__), &val, &st)) {
                        if (PyValue_IsObject(val)) {
                            prelower_enqueue(PyValue_AsKnownObjectBorrow(val),
                                             tp, &st, 1);
                        }
                        PyValue_CLOSE(val);
                    }
                }
                prelower_drain_bfs(&st);
                has_members = prelower_type_has_object_members(tp);
                prelower_cache_store(interp, (PyObject *)tp, NULL, NULL,
                                     PRELOWER_KIND_CALLABLE_TYPE,
                                     (uint8_t)has_members, &st,
                                     code_epoch, type_epoch, dict_epoch);
                prelower_load_epochs(interp, &code_epoch, &type_epoch,
                                     &dict_epoch);
            }
            prelower_walk_root_instance_attrs(
                interp, callable, owner_type, has_members,
                allow_assign_type_ver, code_epoch, type_epoch, dict_epoch);
            PyErr_Clear();
            if (saved_exc != NULL) {
                PyErr_SetRaisedException(saved_exc);
            }
            return;
        }
    }

    prelower_run_cached_item(interp, callable, owner_type,
                             allow_assign_type_ver, 0,
                             code_epoch, type_epoch, dict_epoch);
    PyErr_Clear();
    if (saved_exc != NULL) {
        PyErr_SetRaisedException(saved_exc);
    }
}

static void
free_exec_and_ir(_PyCodeExec *exec, _PyCodeIR *ir)
{
    if (exec != NULL) {
        unregister_exec(exec);
        _PyJit_FreeUnits(exec);
        PyMem_Free(exec->observe);
        PyMem_Free(exec->resume_quickened_ext);
        PyMem_Free(exec->opt_instr_mask);
        char *base = (char *)exec;
        if (ir != NULL && ir->nfeedback) {
            _PyFbBlock *block = _PyIR_FbBlock(exec->words);
            _PyFb_Clear(block);
            base = (char *)(block + 1) - block->size;
        }
        _PyMem_NoScanFree(base);
    }
    _PyIR_Free(ir);
}

void
_PyCode_ClearExec(PyCodeObject *co)
{
    /* Only code_dealloc frees the executing copy: a running frame holds a
     * reference to its code object, so frame->ir_words never changes while
     * the frame runs (pyjit/design/register-ir.md 1.10). */
    assert(Py_REFCNT(co) == 0);
    _PyCodeExec *exec = co->_co_exec;
    _PyCodeIR *ir = co->_co_ir;
    co->_co_exec = NULL;
    co->_co_ir = NULL;
    _PyCodeExec *retired = exec != NULL ? exec->retired_exec : NULL;
    free_exec_and_ir(exec, ir);
    while (retired != NULL) {
        _PyCodeExec *next = retired->retired_exec;
        _PyCodeIR *rir = retired->retired_ir;
        free_exec_and_ir(retired, rir);
        retired = next;
    }
}

static size_t
exec_and_ir_sizeof(const _PyCodeExec *exec, const _PyCodeIR *ir)
{
    size_t res = sizeof(_PyCodeExec) + exec->nwords * sizeof(_PyIRWord);
    /* Shared static frozen IR lives in read-only storage and is not owned per
     * code object; charge only private heap-allocated IR storage. */
    if (ir != NULL && (ir->flags & _PyIR_CODE_STATIC) == 0) {
        res += ir->nbytes;
    }
    res += (size_t)(exec->nconst + (exec->nconst & 1)) * sizeof(PyValueBorrow);
    if (ir != NULL && ir->nfeedback) {
        _PyFbBlock *feedback = _PyIR_FbBlock(exec->words);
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

size_t
_PyCode_ExecSizeOf(PyCodeObject *co)
{
    _PyCodeExec *exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec);
    if (exec == NULL) {
        const _PyCodeIR *ir = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_ir);
        if (ir != NULL && (ir->flags & _PyIR_CODE_STATIC) == 0) {
            return ir->nbytes;
        }
        return 0;
    }
    size_t res = exec_and_ir_sizeof(exec, co->_co_ir);
    for (const _PyCodeExec *retired = exec->retired_exec;
         retired != NULL;
         retired = retired->retired_exec)
    {
        res += exec_and_ir_sizeof(retired, retired->retired_ir);
    }
    return res;
}

uint8_t
_PyIR_ShadowRetirement(_PyInterpreterFrame *frame, uint8_t reason,
                       const _PyIRCodePlan *plan)
{
    assert(reason <= _PyIR_RETIRE_STAGED_FAILURE);
    if (reason != _PyIR_RETIRE_NORMAL_RETURN || frame->f_executable == NULL) {
        return _PyIR_SHADOW_UNCOVERED;
    }
    PyCodeObject *co = frame->f_executable;
    _PyCodeExec *exec = FT_ATOMIC_LOAD_PTR_ACQUIRE(co->_co_exec);
    if (exec == NULL || plan == NULL || frame->ir_words != exec->words)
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
    if (_PyIR_FormatOf(IR_HANDLER(_PyCode_IRWords(co)[site]))->transfer_kind !=
        _PyIR_TRANSFER_EXIT)
    {
        return _PyIR_SHADOW_UNCOVERED;
    }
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
    for (int home = _PyCode_IRFixed(co);
         home < _PyFrame_NumSlotsForCodeObject(co); home++)
    {
        if (!PyValue_IsNull(frame->slots[home])) {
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
    if (exec == NULL ||
        frame->ir_words != exec->words ||
        exec->nwords != _PyCode_IR(co)->nwords)
    {
        return NULL;
    }
    int nl = _PyCode_IRFixed(co);
    int nslots = (int)_PyCode_IR(co)->nslots;
    if (nl < 0 || exec->nfixed != (uint32_t)nl || nslots <= nl || nslots > IR_MAX_SLOTS ||
        _PyFrame_NumSlotsForCodeObject(co) != nslots)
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
    if (frame->owner != FRAME_OWNED_BY_GENERATOR) {
        return -1;
    }
    uint32_t continuation;
    _PyCodeExec *exec = frame_image_site(frame, frame->instr_ptr, &continuation);
    if (exec == NULL || continuation == 0) {
        return -1;
    }
    PyCodeObject *co = frame->f_executable;
    _PyIRWord word = _PyCode_IRWords(co)[continuation - 1];
    int handler = IR_HANDLER(word);
    if (handler != ROP_HANDLER_YieldFrom_Delegated) {
        return -1;
    }
    // The word's value (A) and the sent value (B) are the value home of the
    // SEND's window, which the receiver precedes by the cursor
    int outgoing = (int)IR_A(word), dst = (int)IR_B(word);
    if (dst == IR_NO_DST) {
        dst = _PyFrame_DiscardSlotForCodeObject(co);
    }
    int receiver = dst - 2;
    if (dst != frame->return_slot || outgoing != dst ||
        receiver < _PyCode_IRFixed(co) ||
        dst >= _PyFrame_NumSlotsForCodeObject(co))
    {
        return -1;
    }
    return receiver;
}

/* ---- Schema-validated .pyc _PyCodeIR trailer persistence ---- */

#define PYC_IR_MAGIC "PYIR\x02\x00\x00\x00"
#define PYC_IR_MAX_DEPTH 64
#define PYC_IR_MAX_CODES 8192u
#define PYC_IR_MAX_CONST_SLOTS 16u
#define PYC_IR_ALIGN8(N) (((N) + 7u) & ~(size_t)7u)

typedef struct {
    char magic[8];
    uint64_t schema_hash;
    uint32_t total_len;
    uint32_t count;
    uint64_t checksum;
} pyc_ir_header;

static uint64_t
pyc_ir_checksum(uint64_t schema_hash, uint32_t total_len, uint32_t count,
                const uint8_t *payload, size_t payload_len)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    uint64_t meta[2] = {
        schema_hash,
        ((uint64_t)count << 32) | (uint64_t)total_len,
    };
    const uint8_t *mb = (const uint8_t *)meta;
    for (size_t i = 0; i < sizeof(meta); i++) {
        h ^= (uint64_t)mb[i];
        h *= UINT64_C(0x100000001b3);
    }
    for (size_t i = 0; i < payload_len; i++) {
        h ^= (uint64_t)payload[i];
        h *= UINT64_C(0x100000001b3);
    }
    h ^= h >> 33;
    h *= UINT64_C(0xff51afd7ed558ccd);
    h ^= h >> 33;
    return h;
}

typedef struct {
    uint64_t h1;
    uint64_t h2;
    uint32_t nwords;
    uint32_t nfixed;
    uint32_t nslots;
    uint32_t first_traceable;
    uint32_t flags;
    uint32_t nfeedback;
    uint32_t nconst;
    uint32_t const_first;
    uint32_t nexceptions;
    uint32_t nrecords;
    uint32_t nrecipes;
    uint32_t nscopes;
} pyc_ir_entry_hdr;

enum {
    PYC_CONST_INLINE_INT = 0,
    PYC_CONST_INLINE_FLOAT = 1,
    PYC_CONST_COMMON = 2,
    PYC_CONST_CO_CONST = 3,
};

typedef struct {
    uint32_t kind;
    uint32_t index;
    uint64_t raw;
} pyc_ir_const_desc;

typedef struct {
    uint8_t *data;
    size_t size;
    size_t cap;
    uint32_t count;
    int error;
} pyc_ir_writer;

static int
pyc_ir_buf_append(pyc_ir_writer *w, const void *src, size_t n)
{
    if (n == 0) {
        return 0;
    }
    if (w->size > SIZE_MAX - n) {
        w->error = 1;
        return -1;
    }
    size_t need = w->size + n;
    if (need > w->cap) {
        size_t ncap = w->cap ? w->cap * 2 : 1024;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2) {
                ncap = need;
                break;
            }
            ncap *= 2;
        }
        uint8_t *p = PyMem_Realloc(w->data, ncap);
        if (p == NULL) {
            w->error = 1;
            return -1;
        }
        w->data = p;
        w->cap = ncap;
    }
    memcpy(w->data + w->size, src, n);
    w->size = need;
    return 0;
}

static int
pyc_ir_is_allowed_common_const(uint32_t idx)
{
    return idx == CONSTANT_NONE || idx == CONSTANT_TRUE ||
           idx == CONSTANT_FALSE || idx == CONSTANT_MINUS_ONE ||
           idx == CONSTANT_EMPTY_STR || idx == CONSTANT_EMPTY_TUPLE;
}

static int
pyc_ir_encode_const(PyInterpreterState *interp, PyCodeObject *co,
                    PyValueBorrow val, pyc_ir_const_desc *out)
{
    if (PyValue_IsInlineInt(val)) {
        out->kind = PYC_CONST_INLINE_INT;
        out->index = 0;
        out->raw = (uint64_t)PyValue_InlineInt64(val);
        return 0;
    }
    if (PyValue_IsInlineFloat(val)) {
        double d = PyValue_InlineFloat(val);
        if (isnan(d)) {
            return -1;
        }
        out->kind = PYC_CONST_INLINE_FLOAT;
        out->index = 0;
        out->raw = 0;
        memcpy(&out->raw, &d, sizeof(d));
        return 0;
    }
    uintptr_t vid = _PyValue_Identity(val);
    static const uint32_t common_ids[] = {
        CONSTANT_NONE, CONSTANT_TRUE, CONSTANT_FALSE,
        CONSTANT_MINUS_ONE, CONSTANT_EMPTY_STR, CONSTANT_EMPTY_TUPLE,
    };
    if (interp != NULL) {
        for (size_t i = 0; i < Py_ARRAY_LENGTH(common_ids); i++) {
            uint32_t cid = common_ids[i];
            if (_PyValue_Identity(PyValue_Borrow(interp->common_consts[cid])) == vid) {
                out->kind = PYC_CONST_COMMON;
                out->index = cid;
                out->raw = 0;
                return 0;
            }
        }
    }
    PyObject *consts = co->co_consts;
    Py_ssize_t nc = PyTuple_GET_SIZE(consts);
    for (Py_ssize_t i = 0; i < nc; i++) {
        PyValueBorrow item = PyTuple_GET_VALUE(consts, i);
        if (PyValue_IsNull(item) || _PyValue_Identity(item) != vid) {
            continue;
        }
        int ok = !PyValue_RefcountOnObject(item);
        if (!ok && PyValue_IsObject(item)) {
            PyObject *obj = PyValue_AsKnownObjectBorrow(item);
            ok = PyUnicode_CheckExact(obj) && PyUnicode_CHECK_INTERNED(obj);
        }
        if (ok) {
            out->kind = PYC_CONST_CO_CONST;
            out->index = (uint32_t)i;
            out->raw = 0;
            return 0;
        }
    }
    return -1;
}

static int
pyc_ir_append_canonical_words(pyc_ir_writer *w, const _PyIRWord *words,
                              uint32_t nwords)
{
    /* Canonicalize Resume.Warm / Jump.Warm -> Resume.Poll / Jump.Poll so .pyc
     * trailers are deterministic across PYTHON_JIT modes; pyc_ir_attach_tree()
     * restores the active interpreter's JIT mode on load. */
    for (uint32_t i = 0; i < nwords; ) {
        _PyIRWord cur = words[i];
        int h = IR_HANDLER(cur);
        int wlen = _PyIR_WordLength(cur);
        if (wlen <= 0 || (uint32_t)wlen > nwords - i) {
            w->error = 1;
            return -1;
        }
        if (h == ROP_HANDLER_Resume_Warm) {
            cur = (cur & ~(_PyIRWord)IR_HANDLER_MASK) |
                  (_PyIRWord)ROP_HANDLER_Resume_Poll;
        }
        else if (h == ROP_HANDLER_Jump_Warm) {
            cur = (cur & ~(_PyIRWord)IR_HANDLER_MASK) |
                  (_PyIRWord)ROP_HANDLER_Jump_Poll;
        }
        if (pyc_ir_buf_append(w, &cur, sizeof(cur)) < 0) {
            return -1;
        }
        if (wlen > 1 &&
            pyc_ir_buf_append(w, &words[i + 1],
                              (size_t)(wlen - 1) * sizeof(_PyIRWord)) < 0)
        {
            return -1;
        }
        i += (uint32_t)wlen;
    }
    return 0;
}

static void
pyc_ir_normalize_jit_words(_PyIRWord *words, uint32_t nwords, int jit_on)
{
    int want_resume = jit_on ? ROP_HANDLER_Resume_Warm : ROP_HANDLER_Resume_Poll;
    int want_jump = jit_on ? ROP_HANDLER_Jump_Warm : ROP_HANDLER_Jump_Poll;
    for (uint32_t i = 0; i < nwords; ) {
        _PyIRWord w = words[i];
        int h = IR_HANDLER(w);
        int wlen = _PyIR_WordLength(w);
        if (h == ROP_HANDLER_Resume_Poll || h == ROP_HANDLER_Resume_Warm) {
            words[i] = (w & ~(_PyIRWord)IR_HANDLER_MASK) | (_PyIRWord)want_resume;
        }
        else if (h == ROP_HANDLER_Jump_Poll || h == ROP_HANDLER_Jump_Warm) {
            words[i] = (w & ~(_PyIRWord)IR_HANDLER_MASK) | (_PyIRWord)want_jump;
        }
        i += (uint32_t)(wlen > 0 ? wlen : 1);
    }
}

static void
pyc_ir_write_tree(pyc_ir_writer *w, PyInterpreterState *interp,
                  PyCodeObject *co, int depth)
{
    if (w->error || depth >= PYC_IR_MAX_DEPTH || w->count >= PYC_IR_MAX_CODES) {
        return;
    }
    w->count++;

    const _PyCodeIR *ir = NULL;
    _PyCodeIR *owned_ir = NULL;
    if (co->_co_ir != NULL &&
        (co->_co_ir->flags & (_PyIR_CODE_FAST_LOWERED | _PyIR_CODE_STATIC)) == 0 &&
        !pyc_code_has_mortal_interned_const(co))
    {
        ir = co->_co_ir;
    }
    else {
        owned_ir = lower_code_for_pyc(co);
        ir = owned_ir;
    }

    pyc_ir_const_desc const_descs[PYC_IR_MAX_CONST_SLOTS];
    int can_emit = (ir != NULL && ir->nwords > 0 &&
                    ir->nconst <= PYC_IR_MAX_CONST_SLOTS &&
                    ir->nwide_kwnames == 0);
    if (can_emit && ir->nconst > 0) {
        for (uint32_t j = 0; j < ir->nconst; j++) {
            if (pyc_ir_encode_const(interp, co, ir->const_values[j],
                                    &const_descs[j]) < 0)
            {
                can_emit = 0;
                break;
            }
        }
    }

    uint64_t h1 = 0, h2 = 0;
    _PyFrozenIR_CodeHash(co, &h1, &h2);
    pyc_ir_entry_hdr eh = {0};
    eh.h1 = h1;
    eh.h2 = h2;
    if (can_emit) {
        eh.nwords = ir->nwords;
        eh.nfixed = ir->nfixed;
        eh.nslots = ir->nslots;
        eh.first_traceable = ir->first_traceable;
        eh.flags = ir->flags & _PyIR_CODE_VIRTUAL_KWARGS;
        eh.nfeedback = ir->nfeedback;
        eh.nconst = ir->nconst;
        eh.const_first = ir->const_first;
        eh.nexceptions = ir->nexceptions;
        eh.nrecords = ir->nrecords;
        eh.nrecipes = ir->nrecipes;
        eh.nscopes = ir->nscopes;
    }

    if (pyc_ir_buf_append(w, &eh, sizeof(eh)) == 0 && can_emit) {
        (void)pyc_ir_append_canonical_words(w, ir->words, ir->nwords);
        if (ir->nconst > 0) {
            (void)pyc_ir_buf_append(w, const_descs,
                                    (size_t)ir->nconst * sizeof(pyc_ir_const_desc));
        }
        (void)pyc_ir_buf_append(w, ir->pcmap,
                                (size_t)ir->nwords * sizeof(uint32_t));
        if (ir->nfeedback > 0) {
            (void)pyc_ir_buf_append(w, ir->fbinit,
                                    (size_t)ir->nfeedback * sizeof(uint32_t));
        }
        if (ir->nexceptions > 0) {
            (void)pyc_ir_buf_append(w, ir->exceptions, ir->nexceptions);
        }
        if (ir->nrecords > 0) {
            (void)pyc_ir_buf_append(w, ir->records,
                                    (size_t)ir->nrecords * _PyIR_RECOVERY_RECORD);
            (void)pyc_ir_buf_append(w, ir->positions,
                                    (size_t)ir->nrecords * _PyIR_POSITION_RECORD);
        }
        if (ir->nrecipes > 0) {
            (void)pyc_ir_buf_append(w, ir->recipes,
                                    (size_t)ir->nrecipes * sizeof(int32_t));
        }
        if (ir->nscopes > 0) {
            (void)pyc_ir_buf_append(w, ir->scopes,
                                    (size_t)ir->nscopes * sizeof(_PyIRScope));
        }
    }
    if (owned_ir != NULL) {
        _PyIR_Free(owned_ir);
    }

    PyObject *consts = co->co_consts;
    Py_ssize_t nc = PyTuple_GET_SIZE(consts);
    for (Py_ssize_t i = 0; i < nc && !w->error; i++) {
        PyValueBorrow item = PyTuple_GET_VALUE(consts, i);
        if (PyValue_IsObject(item)) {
            PyObject *obj = PyValue_AsKnownObjectBorrow(item);
            if (PyCode_Check(obj)) {
                pyc_ir_write_tree(w, interp, (PyCodeObject *)obj, depth + 1);
            }
        }
    }
}

PyObject *
_PyIR_AppendPycTrailer(PyCodeObject *root, PyObject *marshalled)
{
    if (root == NULL || marshalled == NULL || !PyBytes_CheckExact(marshalled)) {
        return marshalled;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyIR_MaxForward != IR_MAX_FORWARD) {
        return marshalled;
    }
    if (interp != NULL) {
        const _PyJitConfig *jcfg = &interp->ceval.jit_config;
        if (jcfg->regcfg_dump || jcfg->regcfg_verify ||
            jcfg->regcfg_max_slots != IR_MAX_SLOTS ||
            jcfg->regcfg_keep_across_code != 0)
        {
            return marshalled;
        }
    }

    pyc_ir_writer w = {0};
    pyc_ir_header hdr = {0};
    memcpy(hdr.magic, PYC_IR_MAGIC, 8);
    hdr.schema_hash = _PyFrozenIR_SchemaHash();
    if (pyc_ir_buf_append(&w, &hdr, sizeof(hdr)) < 0) {
        PyMem_Free(w.data);
        return marshalled;
    }
    pyc_ir_write_tree(&w, interp, root, 0);
    if (w.error || w.size > UINT32_MAX || w.count == 0) {
        PyMem_Free(w.data);
        return marshalled;
    }
    hdr.total_len = (uint32_t)w.size;
    hdr.count = w.count;
    hdr.checksum = pyc_ir_checksum(
        hdr.schema_hash, hdr.total_len, hdr.count,
        w.data + sizeof(hdr), w.size - sizeof(hdr));
    memcpy(w.data, &hdr, sizeof(hdr));

    Py_ssize_t base_len = PyBytes_GET_SIZE(marshalled);
    if ((size_t)base_len > (size_t)PY_SSIZE_T_MAX - w.size) {
        PyMem_Free(w.data);
        return marshalled;
    }
    PyObject *out = PyBytes_FromStringAndSize(NULL, base_len + (Py_ssize_t)w.size);
    if (out == NULL) {
        PyErr_Clear();
        PyMem_Free(w.data);
        return marshalled;
    }
    char *dst = PyBytes_AS_STRING(out);
    memcpy(dst, PyBytes_AS_STRING(marshalled), (size_t)base_len);
    memcpy(dst + base_len, w.data, w.size);
    PyMem_Free(w.data);
    Py_DECREF(marshalled);
    return out;
}

typedef struct {
    const uint8_t *cur;
    const uint8_t *end;
    uint32_t remaining;
    int aborted;
} pyc_ir_reader;

static int
pyc_ir_read_bytes(pyc_ir_reader *r, void *dst, size_t n)
{
    if (n > (size_t)(r->end - r->cur)) {
        r->aborted = 1;
        return -1;
    }
    if (dst != NULL && n > 0) {
        memcpy(dst, r->cur, n);
    }
    r->cur += n;
    return 0;
}

static uint32_t
pyc_ir_fb_units_for_kind(int kind)
{
    switch (kind) {
        case FB_COUNTER:  return (uint32_t)(sizeof(_PyFbHeader) >> IR_FB_UNIT_SHIFT);
        case FB_UNARY:    return (uint32_t)(sizeof(_PyFbUnary) >> IR_FB_UNIT_SHIFT);
        case FB_BINARY:   return (uint32_t)(sizeof(_PyFbBinary) >> IR_FB_UNIT_SHIFT);
        case FB_ATTR:     return (uint32_t)(sizeof(_PyFbAttr) >> IR_FB_UNIT_SHIFT);
        case FB_GLOBAL:   return (uint32_t)(sizeof(_PyFbGlobal) >> IR_FB_UNIT_SHIFT);
        case FB_CALL:     return (uint32_t)(sizeof(_PyFbCall) >> IR_FB_UNIT_SHIFT);
        case FB_COMPARE:  return (uint32_t)(sizeof(_PyFbCompare) >> IR_FB_UNIT_SHIFT);
        case FB_CONTAINS: return (uint32_t)(sizeof(_PyFbContains) >> IR_FB_UNIT_SHIFT);
        default:          return 0;
    }
}

static int
pyc_ir_validate_fbinit(const uint8_t *raw_fb, uint32_t nfeedback,
                       uint32_t *fb_out)
{
    if (nfeedback == 0) {
        return 0;
    }
    memcpy(fb_out, raw_fb, (size_t)nfeedback * sizeof(uint32_t));
    uint32_t f0 = fb_out[0];
    if (_PyIR_FBINIT_FIELD(f0) != IR_FB_SHARED ||
        _PyIR_FBINIT_KIND(f0) != FB_COUNTER)
    {
        return -1;
    }
    uint32_t total_units = _PyIR_FBINIT_ARG(f0);
    if (total_units < IR_FB_FIRST_UNIT || total_units > IR_FB_UNITS_MAX) {
        return -1;
    }
    uint32_t min_field = IR_FB_SHARED - (total_units - IR_FB_FIRST_UNIT);
    uint32_t prev_end = min_field;
    for (uint32_t i = 1; i < nfeedback; i++) {
        uint32_t entry = fb_out[i];
        uint32_t field = _PyIR_FBINIT_FIELD(entry);
        int kind = _PyIR_FBINIT_KIND(entry);
        uint32_t units = pyc_ir_fb_units_for_kind(kind);
        if (units == 0 || field < prev_end || field >= IR_FB_SHARED ||
            units > IR_FB_SHARED - field)
        {
            return -1;
        }
        prev_end = field + units;
    }
    return 0;
}

static int
pyc_ir_validate_fb_ref(const uint32_t *fbinit, uint32_t nfeedback,
                       uint32_t fb_val, int expected_kind, int allow_shared)
{
    if (nfeedback == 0 || fb_val > IR_FB_SHARED) {
        return -1;
    }
    if (fb_val == IR_FB_SHARED) {
        return allow_shared ? 0 : -1;
    }
    int idx = _PyIR_FbFind(fbinit, (int)nfeedback, fb_val);
    if (idx <= 0) {
        return -1;
    }
    if (expected_kind >= 0 && _PyIR_FBINIT_KIND(fbinit[idx]) != expected_kind) {
        return -1;
    }
    return 0;
}

static inline int
pyc_ir_bit_is_set(const uint64_t *bits, uint32_t idx)
{
    return (bits[idx >> 6] & (UINT64_C(1) << (idx & 63u))) != 0;
}

static inline void
pyc_ir_bit_set(uint64_t *bits, uint32_t idx)
{
    bits[idx >> 6] |= UINT64_C(1) << (idx & 63u);
}

static inline void
pyc_ir_bit_clear(uint64_t *bits, uint32_t idx)
{
    bits[idx >> 6] &= ~(UINT64_C(1) << (idx & 63u));
}

static inline void
pyc_ir_bit_assign(uint64_t *bits, uint32_t idx, int v)
{
    if (v) {
        pyc_ir_bit_set(bits, idx);
    }
    else {
        pyc_ir_bit_clear(bits, idx);
    }
}

static inline void
pyc_ir_bit_swap(uint64_t *bits, uint32_t a, uint32_t b)
{
    int va = pyc_ir_bit_is_set(bits, a);
    int vb = pyc_ir_bit_is_set(bits, b);
    pyc_ir_bit_assign(bits, a, vb);
    pyc_ir_bit_assign(bits, b, va);
}

static inline int
pyc_ir_is_const_slot(const pyc_ir_entry_hdr *eh, uint32_t slot)
{
    return eh->nconst > 0 &&
           slot >= eh->const_first &&
           slot < eh->const_first + eh->nconst;
}

static inline int
pyc_ir_const_is_code(const pyc_ir_entry_hdr *eh, const PyValueBorrow *const_vals,
                     uint32_t slot)
{
    if (!pyc_ir_is_const_slot(eh, slot) || const_vals == NULL) {
        return 0;
    }
    PyValueBorrow v = const_vals[slot - eh->const_first];
    return PyValue_IsObject(v) && PyCode_Check(PyValue_AsKnownObjectBorrow(v));
}

static int
pyc_ir_validate_words(const uint8_t *raw_words, const uint8_t *raw_fb,
                      const pyc_ir_entry_hdr *eh, PyCodeObject *co,
                      const PyValueBorrow *const_vals, uint64_t *head_bits)
{
    uint32_t nwords = eh->nwords;
    uint32_t nslots = eh->nslots;
    uint32_t nlocalsplus = (uint32_t)co->co_nlocalsplus;
    PyObject *consts = co->co_consts;
    Py_ssize_t nco_consts = PyTuple_GET_SIZE(consts);
    Py_ssize_t nco_names = PyTuple_GET_SIZE(co->co_names);
    if (nwords < 2) {
        return -1;
    }

    uint32_t stack_fb[128];
    uint32_t *fbinit = NULL;
    if (eh->nfeedback > 0) {
        fbinit = (eh->nfeedback <= Py_ARRAY_LENGTH(stack_fb))
            ? stack_fb
            : PyMem_Malloc((size_t)eh->nfeedback * sizeof(uint32_t));
        if (fbinit == NULL) {
            return -1;
        }
        if (pyc_ir_validate_fbinit(raw_fb, eh->nfeedback, fbinit) < 0) {
            if (fbinit != stack_fb) {
                PyMem_Free(fbinit);
            }
            return -1;
        }
    }

    int ok = 1;
    int is_gen = (co->co_flags & (CO_GENERATOR | CO_COROUTINE |
                                  CO_ASYNC_GENERATOR)) != 0;
    uint32_t i = 0;
    int last_h = -1;
    while (i < nwords) {
        _PyIRWord w;
        memcpy(&w, raw_words + (size_t)i * sizeof(_PyIRWord), sizeof(w));
        int h = IR_HANDLER(w);
        if (h < 0 || h >= IR_NUM_HANDLERS || h == IR_OPERANDS ||
            h == ROP_HANDLER_Completion_Call ||
            h == ROP_HANDLER_Return_Observed ||
            h == ROP_HANDLER_Return_External ||
            h == ROP_HANDLER_Jump_Observed ||
            h == ROP_HANDLER_Yield_Observed ||
            h == ROP_HANDLER_YieldFrom_Observed ||
            h == ROP_HANDLER_Resume_Observed)
        {
            ok = 0;
            break;
        }
        if ((_PyIR_Formats[h].flags & _PyIR_VALID) == 0 ||
            (_PyIR_Formats[h].effects & _PyIR_DEOPTS) != 0)
        {
            ok = 0;
            break;
        }
        if (!_PyIR_CanonicalFlagsValid(w)) {
            ok = 0;
            break;
        }
        const _PyIRFormat *fmt = _PyIR_FormatOf(h);
        int fam = _PyIR_HandlerFamily[h];
        if ((i == 0) != (fam == IR_FAMILY_Start)) {
            ok = 0;
            break;
        }
        if (fam == IR_FAMILY_Yield || fam == IR_FAMILY_YieldFrom ||
            h == ROP_HANDLER_Return_Generator ||
            h == ROP_HANDLER_Return_GeneratorEmpty)
        {
            if (!is_gen) {
                ok = 0;
                break;
            }
        }
        else if (h == ROP_HANDLER_Return_Ordinary ||
                 h == ROP_HANDLER_Return_Empty)
        {
            if (is_gen) {
                ok = 0;
                break;
            }
        }
        int wlen = _PyIR_WordLength(w);
        if (wlen <= 0 || (uint32_t)wlen > nwords - i) {
            ok = 0;
            break;
        }
        pyc_ir_bit_set(head_bits, i);
        last_h = h;

        /* Validate all head field roles against frame slot and feedback bounds. */
        for (int f = 0; f < 4; f++) {
            uint32_t val = (uint32_t)((w >> (16 + 12 * f)) & IR_FIELD_MAX);
            int role = fmt->roles[f];
            if (role == _PyIR_ROLE_DST) {
                if ((val >= nslots && val != IR_NO_DST) ||
                    (val != IR_NO_DST && pyc_ir_is_const_slot(eh, val)))
                {
                    ok = 0;
                    break;
                }
            }
            else if (role == _PyIR_ROLE_GROUP) {
                if (fmt->group == 0 || val > nslots ||
                    (uint32_t)fmt->group > nslots - val ||
                    (eh->nconst > 0 &&
                     val < eh->const_first + eh->nconst &&
                     val + (uint32_t)fmt->group > eh->const_first))
                {
                    ok = 0;
                    break;
                }
            }
            else if (role == _PyIR_ROLE_CELL) {
                if (val >= nlocalsplus ||
                    (_PyLocals_GetKind(co->co_localspluskinds, (int)val) &
                     (CO_FAST_CELL | CO_FAST_FREE)) == 0)
                {
                    ok = 0;
                    break;
                }
            }
            else if (role >= _PyIR_ROLE_LOCAL_IN && role < _PyIR_ROLE_CELL) {
                if (val >= nlocalsplus) {
                    ok = 0;
                    break;
                }
            }
            else if (role == _PyIR_ROLE_FB) {
                if (pyc_ir_validate_fb_ref(
                        fbinit, eh->nfeedback, val,
                        fmt->fb_size ? (int)fmt->fb_kind : -1,
                        fmt->imm != _PyIR_LOC_FBARG) < 0)
                {
                    ok = 0;
                    break;
                }
            }
            else if (role >= _PyIR_ROLE_SRC) {
                if (val >= nslots) {
                    ok = 0;
                    break;
                }
            }
        }
        if (!ok) {
            break;
        }

        uint32_t aux_fb_val = IR_FB_SHARED;
        if (fmt->fb == _PyIR_LOC_NONE && fmt->fixed_words != 0 &&
            fmt->fb_size != 0)
        {
            _PyIRWord w1;
            memcpy(&w1, raw_words + (size_t)(i + 1) * sizeof(_PyIRWord),
                   sizeof(w1));
            aux_fb_val = (uint32_t)(w1 & 0xFFFFu);
            if (pyc_ir_validate_fb_ref(
                    fbinit, eh->nfeedback, aux_fb_val, (int)fmt->fb_kind,
                    fmt->imm != _PyIR_LOC_FBARG) < 0)
            {
                ok = 0;
                break;
            }
        }

        /* Validate family-specific immediate invariants (Return slot layout,
         * co_consts / common_consts / co_names / intrinsic / kwargs bounds). */
        if (fam == IR_FAMILY_Return) {
            uint32_t ret_nlocals = IR_B(w);
            uint32_t ret_nconst = IR_C(w);
            uint32_t exec_const_first =
                (eh->nconst > 0) ? eh->const_first : (eh->nfixed - 1u);
            if (ret_nlocals > exec_const_first ||
                (uint64_t)ret_nlocals + (uint64_t)ret_nconst !=
                    (uint64_t)exec_const_first + (uint64_t)eh->nconst ||
                (uint64_t)ret_nlocals + (uint64_t)ret_nconst + 1u !=
                    (uint64_t)eh->nfixed)
            {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_MaterializeKwargs) {
            if ((eh->flags & _PyIR_CODE_VIRTUAL_KWARGS) == 0 ||
                (co->co_flags & CO_VARKEYWORDS) == 0)
            {
                ok = 0;
                break;
            }
        }
        else if (h == ROP_HANDLER_Const_Pool || h == ROP_HANDLER_Const_Pool_T) {
            if ((Py_ssize_t)IR_BC(w) >= nco_consts) {
                ok = 0;
                break;
            }
        }
        else if (h == ROP_HANDLER_Const_Common || h == ROP_HANDLER_Const_Common_T) {
            if (IR_BC(w) >= NUM_COMMON_CONSTANTS) {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_Intrinsic) {
            if (fmt->imm != _PyIR_LOC_NONE &&
                fmt->imm != _PyIR_LOC_FBARG &&
                read_field(w, fmt->imm) > (uint32_t)ROP_INTRINSICID_INTRINSIC_BUILD_FROZENSET)
            {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_IntrinsicPair) {
            uint32_t iid = read_field(w, fmt->imm);
            if (h == ROP_HANDLER_IntrinsicPair_Attr) {
                if (iid != (uint32_t)ROP_INTRINSICID_INTRINSIC_GETATTR &&
                    iid != (uint32_t)ROP_INTRINSICID_INTRINSIC_SETATTR)
                {
                    ok = 0;
                    break;
                }
            }
            else if (iid < (uint32_t)ROP_INTRINSICID_INTRINSIC_PREP_RERAISE_STAR ||
                     iid > (uint32_t)ROP_INTRINSICID_INTRINSIC_MATCH_CLASS_ISINSTANCE)
            {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_IterOpen) {
            if (IR_D(w) > (uint32_t)ROP_ITERMODE_DELEGATE_NO_COROUTINE) {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_Compare) {
            if (h == ROP_HANDLER_Compare_Generic &&
                ((IR_D(w) & 0x7u) > (uint32_t)ROP_RELATION_GE ||
                 (IR_D(w) & ~0xFu) != 0))
            {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_Binary) {
            if (IR_D(w) > (uint32_t)ROP_NUMERIC_NB_INPLACE_XOR) {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_BranchTruth) {
            if (IR_C(w) > (uint32_t)ROP_BRANCHMODE_BRANCH_KEEP_IF_TRUE) {
                ok = 0;
                break;
            }
        }
        else if (h == ROP_HANDLER_PatternClass_Match) {
            if (IR_B(w) != 3u) {
                ok = 0;
                break;
            }
        }
        else if (h == ROP_HANDLER_AddElement_Append_TT) {
            if ((w & (IR_F_LOCAL_A | IR_F_LOCAL_B)) != 0 ||
                IR_A(w) < eh->nfixed || IR_B(w) < eh->nfixed ||
                IR_A(w) == IR_B(w))
            {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_CellMake) {
            uint32_t cell_slot = IR_A(w);
            if (cell_slot >= nlocalsplus ||
                (_PyLocals_GetKind(co->co_localspluskinds, (int)cell_slot) &
                 CO_FAST_CELL) == 0)
            {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_Move) {
            if (IR_A(w) != IR_B(w)) {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_Function) {
            uint32_t present = IR_D(w);
            uint32_t code_slot = IR_B(w);
            if ((present & ~0x1Fu) != 0 ||
                (uint32_t)__builtin_popcount(present) != IR_C(w))
            {
                ok = 0;
                break;
            }
            if (code_slot < eh->nfixed &&
                !pyc_ir_const_is_code(eh, const_vals, code_slot))
            {
                ok = 0;
                break;
            }
        }
        else if (fam == IR_FAMILY_GlobalRead ||
                 fam == IR_FAMILY_GetAttr ||
                 fam == IR_FAMILY_AttrWrite ||
                 fam == IR_FAMILY_GetMethod ||
                 fam == IR_FAMILY_Import ||
                 fam == IR_FAMILY_ImportFrom ||
                 fam == IR_FAMILY_SuperAttr ||
                 fam == IR_FAMILY_SuperAttrExplicit ||
                 fam == IR_FAMILY_SuperMethod ||
                 fam == IR_FAMILY_SuperMethodExplicit ||
                 fam == IR_FAMILY_NamespaceReadFrom ||
                 fam == IR_FAMILY_NamespaceWrite ||
                 h == ROP_HANDLER_NamespaceRead_Name ||
                 h == ROP_HANDLER_NamespaceRead_Global)
        {
            if (fam == IR_FAMILY_Import && IR_B(w) != 2u) {
                ok = 0;
                break;
            }
            if (fmt->imm == _PyIR_LOC_FBARG) {
                uint32_t fb_val = (fmt->fb != _PyIR_LOC_NONE)
                    ? read_field(w, fmt->fb)
                    : aux_fb_val;
                int fb_ord = _PyIR_FbFind(fbinit, (int)eh->nfeedback, fb_val);
                if (fb_ord <= 0 ||
                    (Py_ssize_t)_PyIR_FBINIT_ARG(fbinit[fb_ord]) >= nco_names)
                {
                    ok = 0;
                    break;
                }
            }
            else if (fmt->imm != _PyIR_LOC_NONE &&
                     (Py_ssize_t)read_field(w, fmt->imm) >= nco_names)
            {
                ok = 0;
                break;
            }
        }

        if (_PyIR_HandlerHasOperands(h)) {
            for (int k = 1; k < wlen; k++) {
                _PyIRWord ow;
                memcpy(&ow, raw_words + (size_t)(i + (uint32_t)k) * sizeof(_PyIRWord),
                       sizeof(ow));
                if (IR_HANDLER(ow) != IR_OPERANDS || (ow & IR_FLAGS_MASK) != 0) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) {
                break;
            }
            int nslot_ops = _PyIR_CallSlotOperands(w);
            if (IR_IS_KW_WORD(w)) {
                if (IR_C(w) < 1) {
                    ok = 0;
                    break;
                }
                int kw_k = (int)IR_C(w) - 1;
                _PyIRWord kw_word;
                memcpy(&kw_word,
                       raw_words + (size_t)(i + 1u + (uint32_t)(kw_k / IR_OPERANDS_PER_WORD)) * sizeof(_PyIRWord),
                       sizeof(kw_word));
                uint32_t kw_idx = (uint32_t)((kw_word >> (16 + 12 * (kw_k % IR_OPERANDS_PER_WORD))) & IR_FIELD_MAX);
                if (kw_idx == IR_FIELD_MAX || (Py_ssize_t)kw_idx >= nco_consts) {
                    ok = 0;
                    break;
                }
                PyValueBorrow kv = PyTuple_GET_VALUE(consts, (Py_ssize_t)kw_idx);
                if (!PyValue_IsObject(kv) ||
                    !PyTuple_CheckExact(PyValue_AsKnownObjectBorrow(kv)))
                {
                    ok = 0;
                    break;
                }
                PyObject *kwnames = PyValue_AsKnownObjectBorrow(kv);
                Py_ssize_t nkw = PyTuple_GET_SIZE(kwnames);
                int has_self = (w & IR_F_NO_SELF) == 0 ? 1 : 0;
                if (nkw <= 0 || nkw > nslot_ops - has_self) {
                    ok = 0;
                    break;
                }
                for (Py_ssize_t ki = 0; ki < nkw; ki++) {
                    PyValueBorrow kn = PyTuple_GET_VALUE(kwnames, ki);
                    if (!PyValue_IsObject(kn) ||
                        !PyUnicode_CheckExact(PyValue_AsKnownObjectBorrow(kn)))
                    {
                        ok = 0;
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
            }
            if (IR_IS_EX_WORD(w)) {
                uint32_t want_c = (w & IR_F_NO_KW) ? 1u : 2u;
                if (IR_C(w) != want_c) {
                    ok = 0;
                    break;
                }
            }
            for (int k = 0; k < nslot_ops; k++) {
                _PyIRWord ow;
                memcpy(&ow,
                       raw_words + (size_t)(i + 1u + (uint32_t)(k / IR_OPERANDS_PER_WORD)) * sizeof(_PyIRWord),
                       sizeof(ow));
                uint32_t slot = (uint32_t)((ow >> (16 + 12 * (k % IR_OPERANDS_PER_WORD))) & IR_FIELD_MAX);
                if (slot >= nslots) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) {
                break;
            }
        }
        else if (fmt->operands == _PyIR_OPERANDS_SPANS) {
            int total_elems = 0;
            for (int f = 0; f < 4; f++) {
                if (fmt->roles[f] == _PyIR_ROLE_COUNT) {
                    total_elems += (int)((w >> (16 + 12 * f)) & IR_FIELD_MAX);
                }
            }
            int nhead = _PyIR_SpanHeadElements(fmt);
            int fixed = fmt->fixed_words;
            int allow_no_dst = _PyIR_IsDstSpanFormat(fmt);
            int dst_count = 0;
            if (_PyIR_IsMoveFormat(fmt)) {
                if (h == ROP_HANDLER_Rotate_Cycle) {
                    dst_count = (int)IR_A(w);
                }
                else if ((fmt->flags & _PyIR_VACANT_SPAN) == 0) {
                    dst_count = (int)IR_A(w);
                }
            }
            else if (allow_no_dst) {
                dst_count = total_elems;
            }
            for (int j = 0; j < total_elems; j++) {
                uint32_t elem;
                if (j < nhead) {
                    elem = (uint32_t)((w >> (16 + 12 * (4 - nhead + j))) & IR_FIELD_MAX);
                }
                else {
                    int jj = j - nhead;
                    _PyIRWord sw;
                    memcpy(&sw,
                           raw_words + (size_t)(i + 1u + (uint32_t)fixed + (uint32_t)(jj / IR_OPERANDS_PER_WORD)) * sizeof(_PyIRWord),
                           sizeof(sw));
                    elem = (uint32_t)((sw >> (16 + 12 * (jj % IR_OPERANDS_PER_WORD))) & IR_FIELD_MAX);
                }
                if (elem >= nslots && !(allow_no_dst && elem == IR_NO_DST)) {
                    ok = 0;
                    break;
                }
                if (j < dst_count && elem != IR_NO_DST &&
                    pyc_ir_is_const_slot(eh, elem))
                {
                    ok = 0;
                    break;
                }
            }
            if (!ok) {
                break;
            }
        }

        i += (uint32_t)wlen;
    }

    /* Final instruction must be a non-fallthrough terminator so execution can
     * never walk past words[nwords]. */
    if (ok && (last_h < 0 || (_PyIR_FormatOf(last_h)->normal & 1u) != 0)) {
        ok = 0;
    }

    /* Pass 2: verify first_traceable and every static jump/branch target land
     * on a valid instruction head within [0, nwords). */
    if (ok) {
        if (eh->first_traceable == 0 || eh->first_traceable >= nwords ||
            !pyc_ir_bit_is_set(head_bits, eh->first_traceable))
        {
            ok = 0;
        }
        else {
            _PyIRWord fw;
            memcpy(&fw, raw_words + (size_t)eh->first_traceable * sizeof(_PyIRWord),
                   sizeof(fw));
            if (_PyIR_HandlerFamily[IR_HANDLER(fw)] != IR_FAMILY_Resume) {
                ok = 0;
            }
        }
    }
    if (ok) {
        for (uint32_t wi = 0; wi < nwords; ) {
            _PyIRWord w;
            memcpy(&w, raw_words + (size_t)wi * sizeof(_PyIRWord), sizeof(w));
            const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(w));
            if (fmt->flags & _PyIR_JUMPS) {
                uint32_t target = IR_CD(w);
                if (target >= nwords || !pyc_ir_bit_is_set(head_bits, target)) {
                    ok = 0;
                    break;
                }
            }
            else if (fmt->flags & _PyIR_FORWARD) {
                int64_t target = (int64_t)wi + 1 + (int64_t)_PyIR_FormatDistance(fmt, w);
                if (target < 0 || (uint64_t)target >= (uint64_t)nwords ||
                    !pyc_ir_bit_is_set(head_bits, (uint32_t)target))
                {
                    ok = 0;
                    break;
                }
            }
            wi += (uint32_t)_PyIR_WordLength(w);
        }
    }

    if (fbinit != NULL && fbinit != stack_fb) {
        PyMem_Free(fbinit);
    }
    return ok ? 0 : -1;
}

static int
pyc_ir_validate_aux(const uint8_t *raw_pcmap, const uint8_t *raw_exc,
                    const uint8_t *raw_rec, const uint8_t *raw_pos,
                    const uint8_t *raw_recipes, const uint8_t *raw_scopes,
                    const uint64_t *head_bits, const pyc_ir_entry_hdr *eh,
                    PyCodeObject *co)
{
    uint32_t max_unit = (uint32_t)Py_SIZE(co);
    for (uint32_t i = 0; i < eh->nwords; i++) {
        uint32_t u;
        memcpy(&u, raw_pcmap + (size_t)i * sizeof(uint32_t), sizeof(u));
        if (u > max_unit) {
            return -1;
        }
    }

    /* Validate recipes using _PyIR_RecipeValid() and _PyIR_RecipeSize(),
     * recording every valid recipe start offset for exception/record checks. */
    int32_t stack_recipes[256];
    int32_t *recipes_buf = NULL;
    uint64_t stack_rbits[64];
    uint64_t *recipe_bits = NULL;
    _PyCodeIR tmp_ir = {0};
    tmp_ir.nslots = eh->nslots;
    tmp_ir.nrecipes = eh->nrecipes;
    int ok = 1;

    if (eh->nrecipes > 0) {
        recipes_buf = (eh->nrecipes <= Py_ARRAY_LENGTH(stack_recipes))
            ? stack_recipes
            : PyMem_Malloc((size_t)eh->nrecipes * sizeof(int32_t));
        size_t nrbits = ((size_t)eh->nrecipes + 63u) >> 6;
        recipe_bits = (nrbits <= Py_ARRAY_LENGTH(stack_rbits))
            ? stack_rbits
            : PyMem_Calloc(nrbits, sizeof(uint64_t));
        if (recipes_buf == NULL || recipe_bits == NULL) {
            ok = 0;
            goto done;
        }
        if (recipe_bits == stack_rbits) {
            memset(stack_rbits, 0, nrbits * sizeof(uint64_t));
        }
        memcpy(recipes_buf, raw_recipes, (size_t)eh->nrecipes * sizeof(int32_t));
        tmp_ir.recipes = recipes_buf;

        uint32_t r = 0;
        while (r < eh->nrecipes) {
            if (!_PyIR_RecipeValid(&tmp_ir, (int)r + 1,
                                   (int)eh->nfixed, (int)eh->nslots))
            {
                ok = 0;
                goto done;
            }
            pyc_ir_bit_set(recipe_bits, r);
            int rsize = _PyIR_RecipeSize(&recipes_buf[r]);
            if (rsize <= 0 || (uint32_t)rsize > eh->nrecipes - r) {
                ok = 0;
                goto done;
            }
            r += (uint32_t)rsize;
        }
    }

    /* Validate varint-encoded exception table entries against head_bits,
     * slot bounds, and sequenced recipes. */
    if (eh->nexceptions > 0) {
        const unsigned char *cursor = raw_exc;
        const unsigned char *end = raw_exc + eh->nexceptions;
        int previous_end = 0;
        while (cursor < end) {
            _PyIRExceptionEntry entry;
            if (_PyIR_ExceptionNext(&cursor, end, &entry) < 0 ||
                entry.start < previous_end ||
                entry.end <= entry.start ||
                (uint32_t)entry.end > eh->nwords ||
                entry.target < 0 || (uint32_t)entry.target >= eh->nwords ||
                !pyc_ir_bit_is_set(head_bits, (uint32_t)entry.start) ||
                ((uint32_t)entry.end < eh->nwords &&
                 !pyc_ir_bit_is_set(head_bits, (uint32_t)entry.end)) ||
                !pyc_ir_bit_is_set(head_bits, (uint32_t)entry.target) ||
                entry.slot - entry.lasti < (int)eh->nfixed ||
                entry.slot >= (int)eh->nslots)
            {
                ok = 0;
                goto done;
            }
            if (entry.recipe != 0) {
                if (entry.recipe < 0 || (uint32_t)entry.recipe > eh->nrecipes ||
                    recipe_bits == NULL ||
                    !pyc_ir_bit_is_set(recipe_bits, (uint32_t)(entry.recipe - 1)) ||
                    !_PyIR_RecipeValid(&tmp_ir, entry.recipe, (int)eh->nfixed,
                                       entry.slot - entry.lasti))
                {
                    ok = 0;
                    goto done;
                }
            }
            previous_end = entry.end;
        }
    }

    /* Validate recovery records and paired source positions. */
    if (eh->nrecords > 0) {
        _PyIRSemanticMap smap = { raw_exc, eh->nexceptions, raw_rec, eh->nrecords };
        _PyIRPositions pmap = { raw_pos, eh->nrecords };
        for (uint32_t i = 0; i < eh->nrecords; i++) {
            _PyIRRecoveryEvent ev;
            _PyIRSemantic_Event(&smap, i, &ev);
            if (ev.from < 0 || (uint32_t)ev.from >= eh->nwords ||
                ev.to < 0 || (uint32_t)ev.to >= eh->nwords ||
                !pyc_ir_bit_is_set(head_bits, (uint32_t)ev.from) ||
                !pyc_ir_bit_is_set(head_bits, (uint32_t)ev.to) ||
                (ev.edge != _PyIR_EDGE_FALLTHROUGH && ev.edge != _PyIR_EDGE_TAKEN))
            {
                ok = 0;
                goto done;
            }
            if (ev.handler == -1) {
                if (ev.exc_slot != 0 || ev.lasti != 0 || ev.recipe != 0) {
                    ok = 0;
                    goto done;
                }
            }
            else {
                if (ev.handler < 0 || (uint32_t)ev.handler >= eh->nwords ||
                    !pyc_ir_bit_is_set(head_bits, (uint32_t)ev.handler) ||
                    (ev.lasti != 0 && ev.lasti != 1) ||
                    ev.exc_slot - ev.lasti < (int)eh->nfixed ||
                    ev.exc_slot >= (int)eh->nslots)
                {
                    ok = 0;
                    goto done;
                }
                if (ev.recipe != 0) {
                    if (ev.recipe < 0 || (uint32_t)ev.recipe > eh->nrecipes ||
                        recipe_bits == NULL ||
                        !pyc_ir_bit_is_set(recipe_bits, (uint32_t)(ev.recipe - 1)) ||
                        !_PyIR_RecipeValid(&tmp_ir, ev.recipe, (int)eh->nfixed,
                                           ev.exc_slot - ev.lasti))
                    {
                        ok = 0;
                        goto done;
                    }
                }
            }
            _PyIRPosition pos;
            _PyIRPositions_Event(&pmap, i, &pos);
            if ((pos.offset != -1 &&
                 (pos.offset < 0 || (uint32_t)pos.offset > max_unit)) ||
                pos.line < -1 || pos.end_line < -1 ||
                pos.column < -1 || pos.end_column < -1)
            {
                ok = 0;
                goto done;
            }
        }
    }

    for (uint32_t s = 0; s < eh->nscopes; s++) {
        _PyIRScope sc;
        memcpy(&sc, raw_scopes + (size_t)s * sizeof(_PyIRScope), sizeof(sc));
        if (sc.start_word > sc.end_word || sc.end_word > eh->nwords ||
            (sc.start_word < eh->nwords && !pyc_ir_bit_is_set(head_bits, sc.start_word)) ||
            (sc.end_word < eh->nwords && !pyc_ir_bit_is_set(head_bits, sc.end_word)) ||
            (sc.parent != _PyIR_NO_SCOPE && sc.parent >= s) ||
            sc.kind > _PyIR_SCOPE_FOR ||
            (sc.flags & ~(_PyIR_SCOPE_F_CLEANUP | _PyIR_SCOPE_F_AMBIGUOUS)) != 0)
        {
            ok = 0;
            goto done;
        }
        if (sc.kind == _PyIR_SCOPE_SAVE_LOCAL &&
            (sc.local_slot >= eh->nfixed || sc.save_reg >= eh->nslots))
        {
            ok = 0;
            goto done;
        }
    }

done:
    if (recipe_bits != NULL && recipe_bits != stack_rbits) {
        PyMem_Free(recipe_bits);
    }
    if (recipes_buf != NULL && recipes_buf != stack_recipes) {
        PyMem_Free(recipes_buf);
    }
    return ok ? 0 : -1;
}

/* Forward must-be-live, may-be-live, and must-be-code dataflow over temporary
 * slots [nfixed, nslots) so crafted PYIR payloads cannot read vacant temps,
 * double-consume a temp in one instruction, overwrite a live temp, leak live
 * temps at vacant-scratch Return, or pass a non-code temp to Function.Make. */
static int
pyc_ir_validate_temp_liveness(const uint8_t *raw_words, const uint8_t *raw_exc,
                              const uint8_t *raw_recipes,
                              const pyc_ir_entry_hdr *eh, PyCodeObject *co,
                              const PyValueBorrow *const_vals)
{
    uint32_t nwords = eh->nwords;
    uint32_t nfixed = eh->nfixed;
    uint32_t nslots = eh->nslots;
    uint32_t ntemps = nslots - nfixed;
    if (ntemps == 0) {
        return 0;
    }
    size_t stride = ((size_t)ntemps + 63u) >> 6;
    /* Cap dataflow workspace for huge pathological inputs; fail closed cleanly. */
    if ((size_t)nwords > (1u << 18) || stride > 64) {
        return -1;
    }

    _PyIRWord stack_words[256];
    _PyIRWord *words = (nwords <= Py_ARRAY_LENGTH(stack_words))
        ? stack_words
        : PyMem_Malloc((size_t)nwords * sizeof(_PyIRWord));

    int32_t stack_recipes[256];
    int32_t *recipes = NULL;
    if (eh->nrecipes > 0) {
        recipes = (eh->nrecipes <= Py_ARRAY_LENGTH(stack_recipes))
            ? stack_recipes
            : PyMem_Malloc((size_t)eh->nrecipes * sizeof(int32_t));
    }

    size_t live_words = (size_t)nwords * stride;
    uint64_t stack_live[256];
    uint64_t *live = (live_words <= Py_ARRAY_LENGTH(stack_live))
        ? stack_live
        : PyMem_Malloc(live_words * sizeof(uint64_t));

    uint64_t stack_may[256];
    uint64_t *may_live = (live_words <= Py_ARRAY_LENGTH(stack_may))
        ? stack_may
        : PyMem_Malloc(live_words * sizeof(uint64_t));

    uint64_t stack_code[256];
    uint64_t *code_live = (live_words <= Py_ARRAY_LENGTH(stack_code))
        ? stack_code
        : PyMem_Malloc(live_words * sizeof(uint64_t));

    uint8_t stack_vis[256];
    uint8_t *visited = (nwords <= Py_ARRAY_LENGTH(stack_vis))
        ? stack_vis
        : PyMem_Calloc(nwords, 1);

    uint32_t stack_wl[256];
    uint32_t *worklist = (nwords <= Py_ARRAY_LENGTH(stack_wl))
        ? stack_wl
        : PyMem_Malloc((size_t)nwords * sizeof(uint32_t));

    uint8_t stack_inwl[256];
    uint8_t *in_wl = (nwords <= Py_ARRAY_LENGTH(stack_inwl))
        ? stack_inwl
        : PyMem_Calloc(nwords, 1);

    uint64_t out_buf[64];
    uint64_t out_may[64];
    uint64_t out_code[64];
    uint64_t tmp_buf[64];
    uint64_t tmp_may[64];
    uint64_t tmp_code[64];
    uint64_t consumed[64];
    uint64_t kept[64];
    _PyIRExceptionEntry stack_exc[64];
    _PyIRExceptionEntry *excs = NULL;
    size_t nexc_entries = 0, exc_cap = 0;
    int ok = 1;

    if (words == NULL || (eh->nrecipes > 0 && recipes == NULL) ||
        live == NULL || may_live == NULL || code_live == NULL ||
        visited == NULL || worklist == NULL || in_wl == NULL)
    {
        ok = 0;
        goto cleanup;
    }
    memcpy(words, raw_words, (size_t)nwords * sizeof(_PyIRWord));
    if (eh->nrecipes > 0) {
        memcpy(recipes, raw_recipes, (size_t)eh->nrecipes * sizeof(int32_t));
    }
    if (visited == stack_vis) {
        memset(stack_vis, 0, nwords);
    }
    if (in_wl == stack_inwl) {
        memset(stack_inwl, 0, nwords);
    }

    /* Decode exception entries once into a small array for O(1) lookup. */
    if (eh->nexceptions > 0) {
        excs = stack_exc;
        exc_cap = Py_ARRAY_LENGTH(stack_exc);
        const unsigned char *cursor = raw_exc;
        const unsigned char *end = raw_exc + eh->nexceptions;
        while (cursor < end) {
            if (nexc_entries == exc_cap) {
                size_t new_cap = exc_cap * 2;
                _PyIRExceptionEntry *grown = PyMem_Malloc(
                    new_cap * sizeof(_PyIRExceptionEntry));
                if (grown == NULL) {
                    ok = 0;
                    goto cleanup;
                }
                memcpy(grown, excs, nexc_entries * sizeof(_PyIRExceptionEntry));
                if (excs != stack_exc) {
                    PyMem_Free(excs);
                }
                excs = grown;
                exc_cap = new_cap;
            }
            if (_PyIR_ExceptionNext(&cursor, end, &excs[nexc_entries]) < 0) {
                ok = 0;
                goto cleanup;
            }
            nexc_entries++;
        }
    }

    /* Seed entry word 0 with all temporaries vacant (NULL). */
    memset(live, 0, stride * sizeof(uint64_t));
    memset(may_live, 0, stride * sizeof(uint64_t));
    memset(code_live, 0, stride * sizeof(uint64_t));
    visited[0] = 1;
    uint32_t wl_head = 0, wl_tail = 0;
    worklist[wl_tail++] = 0;
    in_wl[0] = 1;

    /* Helper macro: merge candidate masks into target word's dataflow state. */
#define MERGE_TARGET(TGT, MUST_PTR, MAY_PTR, CODE_PTR) \
    do { \
        uint32_t _tgt = (TGT); \
        uint64_t *_dm = &live[(size_t)_tgt * stride]; \
        uint64_t *_dy = &may_live[(size_t)_tgt * stride]; \
        uint64_t *_dc = &code_live[(size_t)_tgt * stride]; \
        if (!visited[_tgt]) { \
            memcpy(_dm, (MUST_PTR), stride * sizeof(uint64_t)); \
            memcpy(_dy, (MAY_PTR), stride * sizeof(uint64_t)); \
            memcpy(_dc, (CODE_PTR), stride * sizeof(uint64_t)); \
            visited[_tgt] = 1; \
            if (!in_wl[_tgt]) { \
                worklist[wl_tail] = _tgt; \
                wl_tail = (wl_tail + 1u == nwords) ? 0u : wl_tail + 1u; \
                in_wl[_tgt] = 1; \
            } \
        } \
        else { \
            int _changed = 0; \
            for (size_t _si = 0; _si < stride; _si++) { \
                uint64_t _nm = _dm[_si] & (MUST_PTR)[_si]; \
                uint64_t _ny = _dy[_si] | (MAY_PTR)[_si]; \
                uint64_t _nc = _dc[_si] & (CODE_PTR)[_si]; \
                if (_nm != _dm[_si] || _ny != _dy[_si] || _nc != _dc[_si]) { \
                    _dm[_si] = _nm; \
                    _dy[_si] = _ny; \
                    _dc[_si] = _nc; \
                    _changed = 1; \
                } \
            } \
            if (_changed && !in_wl[_tgt]) { \
                worklist[wl_tail] = _tgt; \
                wl_tail = (wl_tail + 1u == nwords) ? 0u : wl_tail + 1u; \
                in_wl[_tgt] = 1; \
            } \
        } \
    } while (0)

    while (wl_head != wl_tail) {
        uint32_t wi = worklist[wl_head];
        wl_head = (wl_head + 1u == nwords) ? 0u : wl_head + 1u;
        in_wl[wi] = 0;

        const _PyIRWord *wp = &words[wi];
        _PyIRWord word = *wp;
        int h = IR_HANDLER(word);
        const _PyIRFormat *fmt = _PyIR_FormatOf(h);
        int fam = _PyIR_HandlerFamily[h];
        int wlen = _PyIR_WordLength(word);
        const uint64_t *in_mask = &live[(size_t)wi * stride];
        const uint64_t *in_may = &may_live[(size_t)wi * stride];
        const uint64_t *in_code = &code_live[(size_t)wi * stride];

        /* 1. Verify every non-vacant temporary read is definitely initialized,
         * no temp is consumed twice in one instruction, and Function.Make's
         * code temp is definitely a PyCodeObject. */
        memset(consumed, 0, stride * sizeof(uint64_t));
        memset(kept, 0, stride * sizeof(uint64_t));
        _PyIRHomes homes;
        _PyIR_WordHomes(word, &homes);
        for (int hi = 0; hi < _PyIR_HOMES; hi++) {
            int s = homes.slot[hi];
            if (s < (int)nfixed) {
                continue;
            }
            uint32_t t = (uint32_t)(s - (int)nfixed);
            if ((homes.read & (1u << hi)) && ((fmt->vacant >> hi) & 1u) == 0) {
                if (!pyc_ir_bit_is_set(in_mask, t)) {
                    ok = 0;
                    goto cleanup;
                }
            }
            int vac_edges = 0;
            int keep_edges = 0;
            for (int e = 0; e < 2; e++) {
                if ((fmt->normal & (1u << e)) == 0) {
                    continue;
                }
                int hcode = _PyIR_HomeCode(fmt, e, hi);
                if (hcode == _PyIR_HOME_UNKNOWN &&
                    ((fam == IR_FAMILY_BranchTruth && e == 1 && hi == 0 &&
                      (IR_C(word) == ROP_BRANCHMODE_BRANCH_KEEP_IF_FALSE ||
                       IR_C(word) == ROP_BRANCHMODE_BRANCH_KEEP_IF_TRUE)) ||
                     (h == ROP_HANDLER_ImportFrom_From && hi == 1)))
                {
                    hcode = _PyIR_HOME_PRESERVE;
                }
                else if (hcode == _PyIR_HOME_UNKNOWN && (homes.dst & (1u << hi))) {
                    hcode = _PyIR_HOME_DEFINE;
                }
                if (hcode == _PyIR_HOME_VACATE || hcode == _PyIR_HOME_UNKNOWN) {
                    vac_edges |= (1 << e);
                }
                else if (hcode == _PyIR_HOME_PRESERVE &&
                         (homes.read & (1u << hi)) &&
                         ((fmt->vacant >> hi) & 1u) == 0)
                {
                    keep_edges |= (1 << e);
                }
            }
            if (fam == IR_FAMILY_Return && hi == 0 && (homes.read & 1u)) {
                vac_edges |= 1;
            }
            if (vac_edges != 0) {
                if (pyc_ir_bit_is_set(consumed, t)) {
                    ok = 0;
                    goto cleanup;
                }
                pyc_ir_bit_set(consumed, t);
            }
            /* Only flag as kept if kept on all normal edges (e.g. container of
             * AddElement.Append), not when vacated on a completion edge like
             * Send's receiver. */
            if (keep_edges != 0 && vac_edges == 0) {
                pyc_ir_bit_set(kept, t);
            }
        }
        if (h == ROP_HANDLER_Function_Make && (int)IR_B(word) >= (int)nfixed) {
            if (!pyc_ir_bit_is_set(in_code, (uint32_t)(IR_B(word) - nfixed))) {
                ok = 0;
                goto cleanup;
            }
        }
        if (_PyIR_HandlerHasOperands(h)) {
            int nops = _PyIR_CallSlotOperands(word);
            int has_self = (word & IR_F_NO_SELF) == 0;
            for (int k = 0; k < nops; k++) {
                int s = _PyIR_CallOperand(wp, k);
                if (s >= (int)nfixed) {
                    uint32_t t = (uint32_t)(s - (int)nfixed);
                    if (!(k == 0 && has_self) && !pyc_ir_bit_is_set(in_mask, t)) {
                        ok = 0;
                        goto cleanup;
                    }
                    if (pyc_ir_bit_is_set(consumed, t)) {
                        ok = 0;
                        goto cleanup;
                    }
                    pyc_ir_bit_set(consumed, t);
                }
            }
        }
        else if (fmt->operands == _PyIR_OPERANDS_SPANS) {
            if (_PyIR_IsMoveFormat(fmt)) {
                if (h == ROP_SELECT_Move_copy) {
                    int nd = (int)IR_A(word);
                    int ns = (int)IR_B(word);
                    for (int j = 0; j < ns; j++) {
                        int s = _PyIR_SpanElement(wp, h, nd + j);
                        if (s >= (int)nfixed &&
                            !pyc_ir_bit_is_set(in_mask, (uint32_t)(s - (int)nfixed)))
                        {
                            ok = 0;
                            goto cleanup;
                        }
                    }
                }
                else if (h == ROP_HANDLER_Rotate_Cycle) {
                    int ns = (int)IR_A(word);
                    for (int j = 0; j < ns; j++) {
                        int s = _PyIR_SpanElement(wp, h, j);
                        if (s >= (int)nfixed) {
                            uint32_t t = (uint32_t)(s - (int)nfixed);
                            if (pyc_ir_bit_is_set(consumed, t)) {
                                ok = 0;
                                goto cleanup;
                            }
                            pyc_ir_bit_set(consumed, t);
                        }
                    }
                }
            }
            else if ((fmt->flags & _PyIR_VACANT_SPAN) == 0) {
                int nspans = _PyIR_SpanCountFields(fmt);
                for (int k = 0; k < nspans; k++) {
                    int first = 0, is_src = 0;
                    int cnt = _PyIR_SpanBoundsForHandle(
                        wp, h, _PyIR_SpanHandle(k), &first, &is_src);
                    if (!is_src) {
                        continue;
                    }
                    for (int j = 0; j < cnt; j++) {
                        int s = _PyIR_SpanElement(wp, h, first + j);
                        if (s >= (int)nfixed) {
                            uint32_t t = (uint32_t)(s - (int)nfixed);
                            if (!pyc_ir_bit_is_set(in_mask, t) ||
                                pyc_ir_bit_is_set(consumed, t))
                            {
                                ok = 0;
                                goto cleanup;
                            }
                            pyc_ir_bit_set(consumed, t);
                        }
                    }
                }
            }
        }
        /* Reject aliasing a kept temp operand with a consumed temp operand. */
        for (size_t si = 0; si < stride; si++) {
            if ((consumed[si] & kept[si]) != 0) {
                ok = 0;
                goto cleanup;
            }
        }

        /* Vacant-scratch Return arms (Return.Empty / Return.GeneratorEmpty)
         * require every temporary slot other than the returned value to be
         * vacant (PyValue_NULL) at frame pop. */
        if (h == ROP_HANDLER_Return_Empty ||
            h == ROP_HANDLER_Return_GeneratorEmpty)
        {
            memcpy(tmp_may, in_may, stride * sizeof(uint64_t));
            if (IR_A(word) >= nfixed) {
                pyc_ir_bit_clear(tmp_may, (uint32_t)(IR_A(word) - nfixed));
            }
            for (size_t si = 0; si < stride; si++) {
                if (tmp_may[si] != 0) {
                    ok = 0;
                    goto cleanup;
                }
            }
        }

        /* 2. Propagate along normal edges (0 = fallthrough, 1 = taken target). */
        for (int e = 0; e < 2; e++) {
            if ((fmt->normal & (1u << e)) == 0) {
                continue;
            }
            uint32_t target;
            if (e == 0) {
                target = wi + (uint32_t)wlen;
                if (target >= nwords) {
                    ok = 0;
                    goto cleanup;
                }
            }
            else {
                if (fmt->flags & _PyIR_JUMPS) {
                    target = IR_CD(word);
                }
                else if (fmt->flags & _PyIR_FORWARD) {
                    target = (uint32_t)((int64_t)wi + 1 +
                                        (int64_t)_PyIR_FormatDistance(fmt, word));
                }
                else {
                    continue;
                }
            }

            memcpy(out_buf, in_mask, stride * sizeof(uint64_t));
            memcpy(out_may, in_may, stride * sizeof(uint64_t));
            memcpy(out_code, in_code, stride * sizeof(uint64_t));

            /* Apply head home releases/unknowns before defines. */
            for (int hi = 0; hi < _PyIR_HOMES; hi++) {
                int s = homes.slot[hi];
                if (s < (int)nfixed) {
                    continue;
                }
                int code = _PyIR_HomeCode(fmt, e, hi);
                if (code == _PyIR_HOME_UNKNOWN &&
                    ((fam == IR_FAMILY_BranchTruth && e == 1 && hi == 0 &&
                      (IR_C(word) == ROP_BRANCHMODE_BRANCH_KEEP_IF_FALSE ||
                       IR_C(word) == ROP_BRANCHMODE_BRANCH_KEEP_IF_TRUE)) ||
                     (h == ROP_HANDLER_ImportFrom_From && hi == 1)))
                {
                    code = _PyIR_HOME_PRESERVE;
                }
                else if (code == _PyIR_HOME_UNKNOWN && (homes.dst & (1u << hi))) {
                    code = _PyIR_HOME_DEFINE;
                }
                if (code == _PyIR_HOME_VACATE || code == _PyIR_HOME_UNKNOWN) {
                    uint32_t t = (uint32_t)(s - (int)nfixed);
                    pyc_ir_bit_clear(out_buf, t);
                    pyc_ir_bit_clear(out_may, t);
                    pyc_ir_bit_clear(out_code, t);
                }
            }
            if (_PyIR_HandlerHasOperands(h)) {
                int nops = _PyIR_CallSlotOperands(word);
                for (int k = 0; k < nops; k++) {
                    int s = _PyIR_CallOperand(wp, k);
                    if (s >= (int)nfixed) {
                        uint32_t t = (uint32_t)(s - (int)nfixed);
                        pyc_ir_bit_clear(out_buf, t);
                        pyc_ir_bit_clear(out_may, t);
                        pyc_ir_bit_clear(out_code, t);
                    }
                }
            }
            else if (fmt->operands == _PyIR_OPERANDS_SPANS) {
                if (_PyIR_IsMoveFormat(fmt)) {
                    if (h == ROP_HANDLER_Rotate_Cycle) {
                        int ns = (int)IR_A(word);
                        if (ns > 1) {
                            int last_s = _PyIR_SpanElement(wp, h, ns - 1);
                            int carry_m = (last_s < (int)nfixed)
                                ? 1 : pyc_ir_bit_is_set(out_buf, (uint32_t)(last_s - (int)nfixed));
                            int carry_y = (last_s < (int)nfixed)
                                ? 1 : pyc_ir_bit_is_set(out_may, (uint32_t)(last_s - (int)nfixed));
                            int carry_c = (last_s < (int)nfixed)
                                ? pyc_ir_const_is_code(eh, const_vals, (uint32_t)last_s)
                                : pyc_ir_bit_is_set(out_code, (uint32_t)(last_s - (int)nfixed));
                            for (int j = ns - 1; j > 0; j--) {
                                int dst_s = _PyIR_SpanElement(wp, h, j);
                                int src_s = _PyIR_SpanElement(wp, h, j - 1);
                                int bm = (src_s < (int)nfixed)
                                    ? 1 : pyc_ir_bit_is_set(out_buf, (uint32_t)(src_s - (int)nfixed));
                                int by = (src_s < (int)nfixed)
                                    ? 1 : pyc_ir_bit_is_set(out_may, (uint32_t)(src_s - (int)nfixed));
                                int bc = (src_s < (int)nfixed)
                                    ? pyc_ir_const_is_code(eh, const_vals, (uint32_t)src_s)
                                    : pyc_ir_bit_is_set(out_code, (uint32_t)(src_s - (int)nfixed));
                                if (dst_s >= (int)nfixed) {
                                    uint32_t t = (uint32_t)(dst_s - (int)nfixed);
                                    pyc_ir_bit_assign(out_buf, t, bm);
                                    pyc_ir_bit_assign(out_may, t, by);
                                    pyc_ir_bit_assign(out_code, t, bc);
                                }
                            }
                            int first_s = _PyIR_SpanElement(wp, h, 0);
                            if (first_s >= (int)nfixed) {
                                uint32_t t = (uint32_t)(first_s - (int)nfixed);
                                pyc_ir_bit_assign(out_buf, t, carry_m);
                                pyc_ir_bit_assign(out_may, t, carry_y);
                                pyc_ir_bit_assign(out_code, t, carry_c);
                            }
                        }
                    }
                    else if (fmt->flags & _PyIR_VACANT_SPAN) {
                        int ns = (int)IR_A(word);
                        for (int j = 0; j < ns; j++) {
                            int s = _PyIR_SpanElement(wp, h, j);
                            if (s >= (int)nfixed) {
                                uint32_t t = (uint32_t)(s - (int)nfixed);
                                pyc_ir_bit_clear(out_buf, t);
                                pyc_ir_bit_clear(out_may, t);
                                pyc_ir_bit_clear(out_code, t);
                            }
                        }
                    }
                    else if (h == ROP_SELECT_Move_copy) {
                        int nd = (int)IR_A(word);
                        for (int j = 0; j < nd; j++) {
                            int d = _PyIR_SpanElement(wp, h, j);
                            int s = _PyIR_SpanElement(wp, h, nd + j);
                            int bc = (s < (int)nfixed)
                                ? pyc_ir_const_is_code(eh, const_vals, (uint32_t)s)
                                : pyc_ir_bit_is_set(in_code, (uint32_t)(s - (int)nfixed));
                            if (d >= (int)nfixed && d != IR_NO_DST) {
                                uint32_t td = (uint32_t)(d - (int)nfixed);
                                if (pyc_ir_bit_is_set(out_may, td)) {
                                    ok = 0;
                                    goto cleanup;
                                }
                                pyc_ir_bit_set(out_buf, td);
                                pyc_ir_bit_set(out_may, td);
                                pyc_ir_bit_assign(out_code, td, bc);
                            }
                        }
                    }
                    else {
                        /* Move.Transfer: sequenced pair-by-pair transfer. */
                        int nd = (int)IR_A(word);
                        for (int j = 0; j < nd; j++) {
                            int d = _PyIR_SpanElement(wp, h, j);
                            int s = _PyIR_SpanElement(wp, h, nd + j);
                            int bm = (s < (int)nfixed)
                                ? 1 : pyc_ir_bit_is_set(out_buf, (uint32_t)(s - (int)nfixed));
                            int by = (s < (int)nfixed)
                                ? 1 : pyc_ir_bit_is_set(out_may, (uint32_t)(s - (int)nfixed));
                            int bc = (s < (int)nfixed)
                                ? pyc_ir_const_is_code(eh, const_vals, (uint32_t)s)
                                : pyc_ir_bit_is_set(out_code, (uint32_t)(s - (int)nfixed));
                            if (s >= (int)nfixed) {
                                uint32_t ts = (uint32_t)(s - (int)nfixed);
                                pyc_ir_bit_clear(out_buf, ts);
                                pyc_ir_bit_clear(out_may, ts);
                                pyc_ir_bit_clear(out_code, ts);
                            }
                            if (d >= (int)nfixed && d != IR_NO_DST) {
                                uint32_t td = (uint32_t)(d - (int)nfixed);
                                if (pyc_ir_bit_is_set(out_may, td)) {
                                    ok = 0;
                                    goto cleanup;
                                }
                                pyc_ir_bit_assign(out_buf, td, bm);
                                pyc_ir_bit_assign(out_may, td, by);
                                pyc_ir_bit_assign(out_code, td, bc);
                            }
                        }
                    }
                }
                else {
                    int nspans = _PyIR_SpanCountFields(fmt);
                    for (int k = 0; k < nspans; k++) {
                        int first = 0, is_src = 0;
                        int cnt = _PyIR_SpanBoundsForHandle(
                            wp, h, _PyIR_SpanHandle(k), &first, &is_src);
                        if (!is_src) {
                            continue;
                        }
                        for (int j = 0; j < cnt; j++) {
                            int s = _PyIR_SpanElement(wp, h, first + j);
                            if (s >= (int)nfixed) {
                                uint32_t t = (uint32_t)(s - (int)nfixed);
                                pyc_ir_bit_clear(out_buf, t);
                                pyc_ir_bit_clear(out_may, t);
                                pyc_ir_bit_clear(out_code, t);
                            }
                        }
                    }
                    for (int k = 0; k < nspans; k++) {
                        int first = 0, is_src = 0;
                        int cnt = _PyIR_SpanBoundsForHandle(
                            wp, h, _PyIR_SpanHandle(k), &first, &is_src);
                        if (is_src) {
                            continue;
                        }
                        for (int j = 0; j < cnt; j++) {
                            int d = _PyIR_SpanElement(wp, h, first + j);
                            if (d >= (int)nfixed && d != IR_NO_DST) {
                                uint32_t td = (uint32_t)(d - (int)nfixed);
                                if (pyc_ir_bit_is_set(out_may, td)) {
                                    ok = 0;
                                    goto cleanup;
                                }
                                pyc_ir_bit_set(out_buf, td);
                                pyc_ir_bit_set(out_may, td);
                                pyc_ir_bit_clear(out_code, td);
                            }
                        }
                    }
                }
            }
            /* Apply head home defines last so dst == src stays live, rejecting
             * any write into a temp that may still hold a live owner. */
            int def_is_code = 0;
            if (h == ROP_HANDLER_Const_Pool || h == ROP_HANDLER_Const_Pool_T) {
                PyValueBorrow cv = PyTuple_GET_VALUE(co->co_consts, (Py_ssize_t)IR_BC(word));
                def_is_code = PyValue_IsObject(cv) &&
                    PyCode_Check(PyValue_AsKnownObjectBorrow(cv));
            }
            for (int hi = 0; hi < _PyIR_HOMES; hi++) {
                int s = homes.slot[hi];
                if (s < (int)nfixed) {
                    continue;
                }
                int code = _PyIR_HomeCode(fmt, e, hi);
                if (code == _PyIR_HOME_DEFINE ||
                    (code == _PyIR_HOME_UNKNOWN && (homes.dst & (1u << hi))))
                {
                    uint32_t td = (uint32_t)(s - (int)nfixed);
                    if ((homes.read & (1u << hi)) == 0 &&
                        pyc_ir_bit_is_set(out_may, td))
                    {
                        ok = 0;
                        goto cleanup;
                    }
                    pyc_ir_bit_set(out_buf, td);
                    pyc_ir_bit_set(out_may, td);
                    pyc_ir_bit_assign(out_code, td, def_is_code);
                }
            }

            MERGE_TARGET(target, out_buf, out_may, out_code);
        }

        /* 3. Propagate along covering exception-table edge, if any. */
        if (nexc_entries > 0) {
            size_t lo = 0, hi = nexc_entries;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if ((uint32_t)excs[mid].end <= wi) {
                    lo = mid + 1;
                }
                else {
                    hi = mid;
                }
            }
            if (lo < nexc_entries &&
                (uint32_t)excs[lo].start <= wi &&
                wi < (uint32_t)excs[lo].end)
            {
                const _PyIRExceptionEntry *ex = &excs[lo];
                uint32_t floor_t = (uint32_t)(ex->slot - ex->lasti - (int)nfixed);
                memcpy(tmp_buf, in_mask, stride * sizeof(uint64_t));
                memcpy(tmp_may, in_may, stride * sizeof(uint64_t));
                memcpy(tmp_code, in_code, stride * sizeof(uint64_t));
                if (ex->recipe != 0) {
                    const int32_t *r = &recipes[ex->recipe - 1];
                    int rn = r[0];
                    int ncycles = r[1 + 2 * rn];
                    const int32_t *lengths = &r[2 + 2 * rn];
                    int npath = rn;
                    for (int c = 0; c < ncycles; c++) {
                        npath -= lengths[c];
                    }
                    for (int q = 0; q < npath; q++) {
                        uint32_t src_t = (uint32_t)(r[1 + 2 * q] - (int)nfixed);
                        uint32_t dst_t = (uint32_t)(r[2 + 2 * q] - (int)nfixed);
                        pyc_ir_bit_swap(tmp_buf, src_t, dst_t);
                        pyc_ir_bit_swap(tmp_may, src_t, dst_t);
                        pyc_ir_bit_swap(tmp_code, src_t, dst_t);
                    }
                    for (int c = 0, q = npath; c < ncycles; q += lengths[c++]) {
                        int last = q + lengths[c] - 1;
                        uint32_t last_src = (uint32_t)(r[1 + 2 * last] - (int)nfixed);
                        int held_m = pyc_ir_bit_is_set(tmp_buf, last_src);
                        int held_y = pyc_ir_bit_is_set(tmp_may, last_src);
                        int held_c = pyc_ir_bit_is_set(tmp_code, last_src);
                        for (int ci = last; ci > q; ci--) {
                            uint32_t s_t = (uint32_t)(r[1 + 2 * (ci - 1)] - (int)nfixed);
                            uint32_t d_t = (uint32_t)(r[2 + 2 * (ci - 1)] - (int)nfixed);
                            pyc_ir_bit_assign(tmp_buf, d_t, pyc_ir_bit_is_set(tmp_buf, s_t));
                            pyc_ir_bit_assign(tmp_may, d_t, pyc_ir_bit_is_set(tmp_may, s_t));
                            pyc_ir_bit_assign(tmp_code, d_t, pyc_ir_bit_is_set(tmp_code, s_t));
                        }
                        uint32_t last_dst = (uint32_t)(r[2 + 2 * last] - (int)nfixed);
                        pyc_ir_bit_assign(tmp_buf, last_dst, held_m);
                        pyc_ir_bit_assign(tmp_may, last_dst, held_y);
                        pyc_ir_bit_assign(tmp_code, last_dst, held_c);
                    }
                    const int32_t *released = &lengths[ncycles];
                    for (int rk = 1; rk <= released[0]; rk++) {
                        uint32_t rel_t = (uint32_t)(released[rk] - (int)nfixed);
                        pyc_ir_bit_clear(tmp_buf, rel_t);
                        pyc_ir_bit_clear(tmp_may, rel_t);
                        pyc_ir_bit_clear(tmp_code, rel_t);
                    }
                }
                /* Unwinding clears all slots >= floor_t, then writes lasti/exc. */
                for (uint32_t t = floor_t; t < ntemps; t++) {
                    pyc_ir_bit_clear(tmp_buf, t);
                    pyc_ir_bit_clear(tmp_may, t);
                    pyc_ir_bit_clear(tmp_code, t);
                }
                pyc_ir_bit_set(tmp_buf, (uint32_t)(ex->slot - (int)nfixed));
                pyc_ir_bit_set(tmp_may, (uint32_t)(ex->slot - (int)nfixed));
                if (ex->lasti) {
                    pyc_ir_bit_set(tmp_buf, (uint32_t)(ex->slot - 1 - (int)nfixed));
                    pyc_ir_bit_set(tmp_may, (uint32_t)(ex->slot - 1 - (int)nfixed));
                }
                MERGE_TARGET((uint32_t)ex->target, tmp_buf, tmp_may, tmp_code);
            }
        }
    }

#undef MERGE_TARGET

cleanup:
    if (excs != NULL && excs != stack_exc) {
        PyMem_Free(excs);
    }
    if (in_wl != NULL && in_wl != stack_inwl) {
        PyMem_Free(in_wl);
    }
    if (worklist != NULL && worklist != stack_wl) {
        PyMem_Free(worklist);
    }
    if (visited != NULL && visited != stack_vis) {
        PyMem_Free(visited);
    }
    if (code_live != NULL && code_live != stack_code) {
        PyMem_Free(code_live);
    }
    if (may_live != NULL && may_live != stack_may) {
        PyMem_Free(may_live);
    }
    if (live != NULL && live != stack_live) {
        PyMem_Free(live);
    }
    if (recipes != NULL && recipes != stack_recipes) {
        PyMem_Free(recipes);
    }
    if (words != NULL && words != stack_words) {
        PyMem_Free(words);
    }
    return ok ? 0 : -1;
}

static int
pyc_ir_validate_entry(const uint8_t *src_words, const uint8_t *src_pcmap,
                      const uint8_t *src_fb, const uint8_t *src_exc,
                      const uint8_t *src_rec, const uint8_t *src_pos,
                      const uint8_t *src_recipes, const uint8_t *src_scopes,
                      const pyc_ir_entry_hdr *eh, PyCodeObject *co,
                      const PyValueBorrow *const_vals)
{
    uint64_t stack_bits[64];
    size_t nbit_words = ((size_t)eh->nwords + 63u) >> 6;
    uint64_t *head_bits = (nbit_words <= Py_ARRAY_LENGTH(stack_bits))
        ? stack_bits
        : PyMem_Calloc(nbit_words, sizeof(uint64_t));
    if (head_bits == NULL) {
        return -1;
    }
    if (head_bits == stack_bits) {
        memset(stack_bits, 0, nbit_words * sizeof(uint64_t));
    }
    int rc = pyc_ir_validate_words(src_words, src_fb, eh, co, const_vals,
                                   head_bits);
    if (rc == 0) {
        rc = pyc_ir_validate_aux(src_pcmap, src_exc, src_rec, src_pos,
                                 src_recipes, src_scopes, head_bits, eh, co);
    }
    if (rc == 0) {
        rc = pyc_ir_validate_temp_liveness(src_words, src_exc, src_recipes, eh,
                                           co, const_vals);
    }
    if (head_bits != stack_bits) {
        PyMem_Free(head_bits);
    }
    return rc;
}

static void
pyc_ir_attach_tree(pyc_ir_reader *r, PyInterpreterState *interp,
                   PyCodeObject *co, int depth)
{
    if (r->aborted || depth >= PYC_IR_MAX_DEPTH || r->remaining == 0) {
        return;
    }
    r->remaining--;

    pyc_ir_entry_hdr eh;
    if (pyc_ir_read_bytes(r, &eh, sizeof(eh)) < 0) {
        return;
    }

    if (eh.nwords > 0) {
        if (eh.nwords > (1u << 22) || eh.nconst > PYC_IR_MAX_CONST_SLOTS ||
            eh.nfeedback > (1u << 20) || eh.nexceptions > (1u << 22) ||
            eh.nrecords > (1u << 20) || eh.nrecipes > (1u << 20) ||
            eh.nscopes > (1u << 16))
        {
            r->aborted = 1;
            return;
        }
        size_t words_bytes = (size_t)eh.nwords * sizeof(_PyIRWord);
        size_t const_desc_bytes = (size_t)eh.nconst * sizeof(pyc_ir_const_desc);
        size_t pcmap_bytes = (size_t)eh.nwords * sizeof(uint32_t);
        size_t fb_bytes = (size_t)eh.nfeedback * sizeof(uint32_t);
        size_t exc_bytes = (size_t)eh.nexceptions;
        size_t rec_bytes = (size_t)eh.nrecords * _PyIR_RECOVERY_RECORD;
        size_t pos_bytes = (size_t)eh.nrecords * _PyIR_POSITION_RECORD;
        size_t recipe_bytes = (size_t)eh.nrecipes * sizeof(int32_t);
        size_t scope_bytes = (size_t)eh.nscopes * sizeof(_PyIRScope);
        size_t payload = words_bytes + const_desc_bytes + pcmap_bytes +
                         fb_bytes + exc_bytes + rec_bytes + pos_bytes +
                         recipe_bytes + scope_bytes;
        if (payload > (size_t)(r->end - r->cur)) {
            r->aborted = 1;
            return;
        }
        const uint8_t *entry_start = r->cur;
        r->cur += payload;

        if (co->_co_ir == NULL && co->_co_exec == NULL) {
            uint64_t ch1 = 0, ch2 = 0;
            _PyFrozenIR_CodeHash(co, &ch1, &ch2);
            int valid = (ch1 == eh.h1 && ch2 == eh.h2 &&
                         eh.nwords >= 2 &&
                         (eh.flags & ~_PyIR_CODE_VIRTUAL_KWARGS) == 0 &&
                         ((eh.flags & _PyIR_CODE_VIRTUAL_KWARGS) == 0 ||
                          (co->co_flags & CO_VARKEYWORDS) != 0) &&
                         co->co_nlocalsplus >= 0 &&
                         (uint64_t)eh.nfixed >= (uint64_t)(uint32_t)co->co_nlocalsplus + 1u &&
                         eh.nfixed < IR_MAX_SLOTS &&
                         eh.nslots > eh.nfixed &&
                         eh.nslots <= IR_MAX_SLOTS &&
                         eh.first_traceable > 0 &&
                         eh.first_traceable < eh.nwords &&
                         (eh.nconst == 0 ||
                          (eh.const_first >= (uint32_t)co->co_nlocalsplus &&
                           eh.const_first < eh.nfixed &&
                           eh.nconst <= eh.nfixed - 1u - eh.const_first)));
            PyValueBorrow const_vals[PYC_IR_MAX_CONST_SLOTS];
            const uint8_t *p = entry_start;
            const uint8_t *src_words = p;
            const uint8_t *src_pcmap = entry_start + words_bytes + const_desc_bytes;
            const uint8_t *src_fb = src_pcmap + pcmap_bytes;
            const uint8_t *src_exc = src_fb + fb_bytes;
            const uint8_t *src_rec = src_exc + exc_bytes;
            const uint8_t *src_pos = src_rec + rec_bytes;
            const uint8_t *src_recipes = src_pos + pos_bytes;
            const uint8_t *src_scopes = src_recipes + recipe_bytes;
            p += words_bytes;
            if (valid && eh.nconst > 0) {
                PyObject *consts = co->co_consts;
                Py_ssize_t nc = PyTuple_GET_SIZE(consts);
                for (uint32_t j = 0; j < eh.nconst; j++) {
                    pyc_ir_const_desc cd;
                    memcpy(&cd, p + j * sizeof(cd), sizeof(cd));
                    if (cd.kind == PYC_CONST_INLINE_INT) {
                        int64_t iv = (int64_t)cd.raw;
                        if (iv < Py_INT_MIN || iv > Py_INT_MAX) {
                            valid = 0;
                            break;
                        }
                        const_vals[j] = PyValue_Borrow(PyValue_FromInlineInt(iv));
                    }
                    else if (cd.kind == PYC_CONST_INLINE_FLOAT) {
                        double dv;
                        memcpy(&dv, &cd.raw, sizeof(dv));
                        if (isnan(dv)) {
                            valid = 0;
                            break;
                        }
                        const_vals[j] = PyValue_Borrow(PyValue_FromDoubleNotNaN(dv));
                    }
                    else if (cd.kind == PYC_CONST_COMMON) {
                        if (interp == NULL ||
                            !pyc_ir_is_allowed_common_const(cd.index))
                        {
                            valid = 0;
                            break;
                        }
                        const_vals[j] = PyValue_Borrow(
                            interp->common_consts[cd.index]);
                    }
                    else if (cd.kind == PYC_CONST_CO_CONST) {
                        if ((Py_ssize_t)cd.index >= nc) {
                            valid = 0;
                            break;
                        }
                        PyValueBorrow item = PyTuple_GET_VALUE(consts,
                                                               (Py_ssize_t)cd.index);
                        if (PyValue_IsNull(item) ||
                            PyValue_RefcountOnObject(item))
                        {
                            valid = 0;
                            break;
                        }
                        const_vals[j] = item;
                    }
                    else {
                        valid = 0;
                        break;
                    }
                }
            }
            if (valid &&
                pyc_ir_validate_entry(src_words, src_pcmap, src_fb, src_exc,
                                      src_rec, src_pos, src_recipes,
                                      src_scopes, &eh, co,
                                      eh.nconst > 0 ? const_vals : NULL) < 0)
            {
                valid = 0;
            }
            p += const_desc_bytes;
            if (valid) {
                size_t alloc_size = PYC_IR_ALIGN8(sizeof(_PyCodeIR))
                    + PYC_IR_ALIGN8(words_bytes)
                    + PYC_IR_ALIGN8((size_t)eh.nconst * sizeof(PyValueBorrow))
                    + PYC_IR_ALIGN8(pcmap_bytes)
                    + PYC_IR_ALIGN8(fb_bytes)
                    + PYC_IR_ALIGN8(exc_bytes)
                    + PYC_IR_ALIGN8(rec_bytes)
                    + PYC_IR_ALIGN8(pos_bytes)
                    + PYC_IR_ALIGN8(recipe_bytes)
                    + PYC_IR_ALIGN8(scope_bytes);
                char *block = PyMem_Malloc(alloc_size);
                if (block != NULL) {
                    _PyCodeIR *ir = (_PyCodeIR *)block;
                    char *dst = block + PYC_IR_ALIGN8(sizeof(_PyCodeIR));
                    ir->words = (_PyIRWord *)dst;
                    memcpy(dst, entry_start, words_bytes);
                    int jit_on = (interp != NULL &&
                                  interp->ceval.jit_config.jit != _PyJIT_OFF);
                    pyc_ir_normalize_jit_words(ir->words, eh.nwords, jit_on);
                    dst += PYC_IR_ALIGN8(words_bytes);
                    ir->const_values = (PyValueBorrow *)dst;
                    if (eh.nconst > 0) {
                        memcpy(dst, const_vals,
                               (size_t)eh.nconst * sizeof(PyValueBorrow));
                    }
                    dst += PYC_IR_ALIGN8((size_t)eh.nconst * sizeof(PyValueBorrow));
                    ir->pcmap = (uint32_t *)dst;
                    memcpy(dst, p, pcmap_bytes);
                    p += pcmap_bytes;
                    dst += PYC_IR_ALIGN8(pcmap_bytes);
                    ir->fbinit = (uint32_t *)dst;
                    if (fb_bytes > 0) {
                        memcpy(dst, p, fb_bytes);
                        p += fb_bytes;
                    }
                    dst += PYC_IR_ALIGN8(fb_bytes);
                    ir->exceptions = (uint8_t *)dst;
                    if (exc_bytes > 0) {
                        memcpy(dst, p, exc_bytes);
                        p += exc_bytes;
                    }
                    dst += PYC_IR_ALIGN8(exc_bytes);
                    ir->records = (uint8_t *)dst;
                    if (rec_bytes > 0) {
                        memcpy(dst, p, rec_bytes);
                        p += rec_bytes;
                    }
                    dst += PYC_IR_ALIGN8(rec_bytes);
                    ir->positions = (uint8_t *)dst;
                    if (pos_bytes > 0) {
                        memcpy(dst, p, pos_bytes);
                        p += pos_bytes;
                    }
                    dst += PYC_IR_ALIGN8(pos_bytes);
                    ir->recipes = (int32_t *)dst;
                    if (recipe_bytes > 0) {
                        memcpy(dst, p, recipe_bytes);
                        p += recipe_bytes;
                    }
                    dst += PYC_IR_ALIGN8(recipe_bytes);
                    if (scope_bytes > 0) {
                        ir->scopes = (_PyIRScope *)dst;
                        memcpy(dst, p, scope_bytes);
                    }
                    else {
                        ir->scopes = NULL;
                    }
                    ir->nwords = eh.nwords;
                    ir->nfixed = eh.nfixed;
                    ir->nslots = eh.nslots;
                    ir->first_traceable = eh.first_traceable;
                    ir->flags = eh.flags & _PyIR_CODE_VIRTUAL_KWARGS;
                    ir->nfeedback = eh.nfeedback;
                    ir->nconst = eh.nconst;
                    ir->const_first = eh.const_first;
                    ir->nexceptions = eh.nexceptions;
                    ir->nrecords = eh.nrecords;
                    ir->nrecipes = eh.nrecipes;
                    ir->nscopes = eh.nscopes;
                    ir->wide_kwnames = NULL;
                    ir->nwide_kwnames = 0;
                    ir->nbytes = (uint32_t)alloc_size;
                    ir->exec_words = NULL;
                    co->_co_ir = ir;
                    co->co_framesize = (int)ir->nslots + FRAME_SPECIALS_SIZE;
                }
            }
        }
    }

    PyObject *consts = co->co_consts;
    Py_ssize_t nc = PyTuple_GET_SIZE(consts);
    for (Py_ssize_t i = 0; i < nc && !r->aborted; i++) {
        PyValueBorrow item = PyTuple_GET_VALUE(consts, i);
        if (PyValue_IsObject(item)) {
            PyObject *obj = PyValue_AsKnownObjectBorrow(item);
            if (PyCode_Check(obj)) {
                pyc_ir_attach_tree(r, interp, (PyCodeObject *)obj, depth + 1);
            }
        }
    }
}

void
_PyIR_AttachPycTrailer(PyCodeObject *root, const char *buf, size_t len)
{
    if (root == NULL || buf == NULL || len < sizeof(pyc_ir_header)) {
        return;
    }
    if (memcmp(buf, PYC_IR_MAGIC, 8) != 0) {
        return;
    }
    pyc_ir_header hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    if (hdr.schema_hash != _PyFrozenIR_SchemaHash() ||
        hdr.total_len < sizeof(pyc_ir_header) ||
        hdr.total_len > len ||
        hdr.count == 0 ||
        hdr.count > PYC_IR_MAX_CODES)
    {
        return;
    }
    uint64_t expect_ck = pyc_ir_checksum(
        hdr.schema_hash, hdr.total_len, hdr.count,
        (const uint8_t *)buf + sizeof(hdr),
        (size_t)hdr.total_len - sizeof(hdr));
    if (hdr.checksum != expect_ck) {
        return;
    }
    if (_PyIR_MaxForward != IR_MAX_FORWARD) {
        return;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (interp != NULL) {
        const _PyJitConfig *jcfg = &interp->ceval.jit_config;
        if (jcfg->regcfg_dump || jcfg->regcfg_verify ||
            jcfg->regcfg_max_slots != IR_MAX_SLOTS ||
            jcfg->regcfg_keep_across_code != 0)
        {
            return;
        }
    }
    pyc_ir_reader r = {
        .cur = (const uint8_t *)buf + sizeof(hdr),
        .end = (const uint8_t *)buf + hdr.total_len,
        .remaining = hdr.count,
        .aborted = 0,
    };
    pyc_ir_attach_tree(&r, interp, root, 0);
}
