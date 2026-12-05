/* The M8 direct-lowering flat-CFG SSA method JIT driver (Python/method_jit.c).
 *
 * Builds the flat basic-block CFG from _PyCodeExec.words, drives generic .rop
 * template expansion (Python/method_expand.c) and CFG code generation
 * (Python/method_codegen.c), manages _PyTraceSite OSR slots, word diversion,
 * and provides compact runtime helpers called from M8 native code. */

#include "Python.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending()
#include "pycore_initconfig.h"      // _Py_GetEnv(), _Py_get_xoption()
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_memory.h"
#include "pycore_method_jit.h"
#include "pycore_pystate.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_value.h"

#include <wchar.h>

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"
#include "method_jit_internal.h"

/* Declared in Python/ceval_call.c */
extern void _PyRop_SpendArgs(_PyInterpreterFrame *frame, const _PyIRWord *head,
                             const PyValue *kept);

/* ---- Runtime helpers called from M8 generated code --------------------- */

void
_PyMethodJit_DeallocAndDrain(PyThreadState *tstate, PyObject *op)
{
    if (_PyTrace_Dealloc(op)) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
}

#ifdef Py_REF_DEBUG
void
_PyMethodJit_RefCloseAndDrain(PyThreadState *tstate, uint64_t word)
{
    if (_PyTrace_RefClose(word)) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
}
#endif

void
_PyMethodJit_DrainFinalizers(PyThreadState *tstate)
{
    _PyFinalizerQueue_DrainPending(tstate);
}

void
_PyMethodJit_TakeCallArgs(_PyInterpreterFrame *caller, _PyInterpreterFrame *child,
                          const _PyIRWord *head, int64_t dst_off, int64_t first,
                          int64_t count)
{
    PyValue *cslots = _PyFrame_Slots(caller);
    PyValue *dslots = _PyFrame_Slots(child);
    for (int64_t i = 0; i < count; i++) {
        int idx = (int)(first + i);
        _PyIRWord ops = head[1 + idx / IR_OPERANDS_PER_WORD];
        int k = idx % IR_OPERANDS_PER_WORD;
        int local = (ops & (IR_F_LOCAL_A << k)) != 0;
        int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
        PyValue v = cslots[slot];
        if (local) {
            v = PyValue_XDUP(v);
        }
        else {
            cslots[slot] = PyValue_NULL;
        }
        dslots[dst_off + i] = v;
    }
}

void
_PyMethodJit_SpendArgs(_PyInterpreterFrame *frame, const _PyIRWord *head,
                       int64_t kept_slot)
{
    const PyValue *kept = kept_slot < 0 ? NULL : &_PyFrame_Slots(frame)[kept_slot];
    _PyRop_SpendArgs(frame, head, kept);
}

/* ---- Diversion and metadata lifecycle ---------------------------------- */

#define M8_ENDBR64_SIZE 4
#ifndef NDEBUG
static const uint8_t M8_ENDBR64[M8_ENDBR64_SIZE] = {0xF3, 0x0F, 0x1E, 0xFA};
#endif

static void
m8_jmp_to(uint8_t jmp[5], const uint8_t *at, const void *target)
{
    int64_t rel = (int64_t)((uintptr_t)target - (uintptr_t)(at + 5));
    assert(rel == (int32_t)rel);
    int32_t rel32 = (int32_t)rel;
    jmp[0] = 0xE9;
    memcpy(jmp + 1, &rel32, sizeof(rel32));
}

void
_PyMethodJit_DivertWord(_PyJitUnit *unit, uint32_t i)
{
    assert(i < unit->nwords);
    if (unit->arms[i] == 0) {
        return;
    }
    uint8_t *start = (uint8_t *)unit->entries[i];
    assert(start >= unit->code.start && start < unit->code.start + unit->code.size);
    assert(memcmp(start, M8_ENDBR64, M8_ENDBR64_SIZE) == 0);
    uint8_t *at = start + M8_ENDBR64_SIZE;
    uint8_t jmp[5];
    m8_jmp_to(jmp, at, (const void *)_PyEval_JitDiverted);
    if (memcmp(at, jmp, sizeof(jmp)) != 0) {
        if (_PyJitMemory_Patch(at, jmp, sizeof(jmp)) < 0) {
            Py_FatalError("method JIT: external entry cannot be diverted");
        }
    }
    const M8UnitMeta *meta = (const M8UnitMeta *)unit->method_meta;
    if (meta != NULL && meta->body_gate_off[i] != UINT32_MAX) {
        assert(meta->divert_stub_off[i] != UINT32_MAX);
        uint8_t *gate = unit->code.start + meta->body_gate_off[i];
        const void *stub = unit->code.start + meta->divert_stub_off[i];
        m8_jmp_to(jmp, gate, stub);
        if (memcmp(gate, jmp, sizeof(jmp)) != 0) {
            if (_PyJitMemory_Patch(gate, jmp, sizeof(jmp)) < 0) {
                Py_FatalError("method JIT: internal body gate cannot be diverted");
            }
        }
    }
}

void
_PyMethodJit_DivertAll(_PyJitUnit *unit)
{
    if (_PyJitMemory_Unseal(&unit->code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be unsealed");
    }
    const M8UnitMeta *meta = (const M8UnitMeta *)unit->method_meta;
    for (uint32_t i = 0; i < unit->nwords; i++) {
        if (unit->arms[i] == 0) {
            continue;
        }
        uint8_t *at = (uint8_t *)unit->entries[i] + M8_ENDBR64_SIZE;
        m8_jmp_to(at, at, (const void *)_PyEval_JitDiverted);
        if (meta != NULL && meta->body_gate_off[i] != UINT32_MAX) {
            uint8_t *gate = unit->code.start + meta->body_gate_off[i];
            const void *stub = unit->code.start + meta->divert_stub_off[i];
            m8_jmp_to(gate, gate, stub);
        }
    }
    if (_PyJitMemory_Seal(&unit->code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be sealed");
    }
}

void
_PyMethodJit_FreeUnit(_PyJitUnit *unit)
{
    M8UnitMeta *meta = (M8UnitMeta *)unit->method_meta;
    if (meta != NULL) {
        PyMem_RawFree(meta->body_gate_off);
        PyMem_RawFree(meta->divert_stub_off);
        PyMem_RawFree(meta);
        unit->method_meta = NULL;
    }
}

/* ---- CFG construction helpers ------------------------------------------ */

int
_PyMethodJit_StaticTarget(const _PyIRWord *words, uint32_t i)
{
    _PyIRWord w = words[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(w));
    if (fmt->flags & _PyIR_NAMES_TARGET) {
        return -1;
    }
    if (fmt->flags & _PyIR_JUMPS) {
        return (int)IR_CD(w);
    }
    if (fmt->flags & _PyIR_FORWARD) {
        return (int)i + 1 + _PyIR_FormatDistance(fmt, w);
    }
    return -1;
}

int32_t
_PyMethodJit_NewBlock(M8Method *m, int32_t py_word, uint8_t is_cold)
{
    if (m->failed) {
        return -1;
    }
    if (m->nblocks == m->blocks_cap) {
        uint32_t want = m->blocks_cap ? m->blocks_cap * 2 : 32;
        M8Block *more = _PyTraceZone_Grow(&m->zone, m->blocks,
                                          (size_t)m->blocks_cap * sizeof(M8Block),
                                          (size_t)want * sizeof(M8Block));
        if (more == NULL) {
            m->failed = 1;
            return -1;
        }
        m->blocks = more;
        m->blocks_cap = want;
    }
    uint32_t id = m->nblocks++;
    M8Block *b = &m->blocks[id];
    memset(b, 0, sizeof(*b));
    b->id = id;
    b->py_word = py_word;
    b->is_cold = is_cold;
    b->cond = _PyTRACE_NO_REF;
    b->call_out_slot = _PyTRACE_NO_REF;
    b->helper_child = _PyTRACE_NO_REF;
    b->helper_dst_off = _PyTRACE_NO_REF;
    b->helper_first = _PyTRACE_NO_REF;
    b->helper_count = _PyTRACE_NO_REF;
    b->helper_kept_slot = -1;
    b->disp_frame = _PyTRACE_NO_REF;
    b->disp_pc = _PyTRACE_NO_REF;
    b->label = -1;
    for (int i = 0; i < M8_MAX_CASES; i++) {
        b->succ[i] = -1;
        b->payload_slot[i] = -1;
        b->second_slot[i] = -1;
    }
    b->ir = _PyTraceIR_New(&m->zone, 0);
    if (b->ir == NULL) {
        m->failed = 1;
        return -1;
    }
    return (int32_t)id;
}

int
_PyMethodJit_AddGuard(M8Method *m, M8Block *b, int32_t target_block)
{
    if (m->failed) {
        return -1;
    }
    if (b->nguards >= M8_MAX_BLOCK_GUARDS) {
        m->failed = 1;
        return -1;
    }
    if (b->nguards == b->guards_cap) {
        uint16_t want = b->guards_cap ? (uint16_t)(b->guards_cap * 2) : 8;
        int32_t *more = _PyTraceZone_Grow(&m->zone, b->guard_targets,
                                          (size_t)b->guards_cap * sizeof(int32_t),
                                          (size_t)want * sizeof(int32_t));
        if (more == NULL) {
            m->failed = 1;
            return -1;
        }
        b->guard_targets = more;
        b->guards_cap = want;
    }
    int idx = (int)b->nguards++;
    b->guard_targets[idx] = target_block;
    uint16_t snap = _PyTraceIR_Snapshot(b->ir, _PyTRACE_SNAP_BEFORE, 0, 0,
                                        NULL, 0, NULL, 0, NULL, 0);
    if (snap == _PyTRACE_NO_SNAP || (int)snap != idx) {
        m->failed = 1;
        return -1;
    }
    return idx;
}

int32_t
_PyMethodJit_GetMissBlock(M8Method *m, uint32_t w)
{
    if (m->winfo[w].miss_block >= 0) {
        return m->winfo[w].miss_block;
    }
    int32_t id = _PyMethodJit_NewBlock(m, -1, 1);
    if (id < 0) {
        return -1;
    }
    m->blocks[id].term = M8_TERM_EXIT_MISS;
    m->blocks[id].exit_word = w;
    m->winfo[w].miss_block = id;
    return id;
}

int32_t
_PyMethodJit_GetInterpretBlock(M8Method *m, uint32_t w)
{
    if (m->winfo[w].interpret_block >= 0) {
        return m->winfo[w].interpret_block;
    }
    int32_t id = _PyMethodJit_NewBlock(m, -1, 1);
    if (id < 0) {
        return -1;
    }
    m->blocks[id].term = M8_TERM_EXIT_INTERPRET;
    m->blocks[id].exit_word = w;
    m->winfo[w].interpret_block = id;
    return id;
}

/* Decode co_exceptiontable to mark every exception handler target word as a
 * CFG leader (mirrors Python/ceval.c parse_varint). */
static int
m8_parse_varint(const uint8_t **ptr, const uint8_t *end)
{
    if (*ptr >= end) {
        return 0;
    }
    unsigned int val = **ptr & 63;
    while (**ptr & 64) {
        (*ptr)++;
        if (*ptr >= end) {
            break;
        }
        val = (val << 6) | (**ptr & 63);
    }
    (*ptr)++;
    return (int)val;
}

static void
mark_exception_handlers(M8Method *m)
{
    PyObject *table = m->code->co_exceptiontable;
    if (table == NULL || !PyBytes_Check(table)) {
        return;
    }
    const uint8_t *ptr = (const uint8_t *)PyBytes_AS_STRING(table);
    const uint8_t *end = ptr + PyBytes_GET_SIZE(table);
    while (ptr < end) {
        (void)m8_parse_varint(&ptr, end);  // start
        (void)m8_parse_varint(&ptr, end);  // length
        int target = m8_parse_varint(&ptr, end);
        (void)m8_parse_varint(&ptr, end);  // depth_and_lasti
        int byte_off = target * (int)sizeof(_Py_CODEUNIT);
        int w = _PyCode_OffsetWord(m->code, byte_off);
        if (w >= 0 && (uint32_t)w < m->nwords) {
            m->winfo[w].is_leader = 1;
        }
    }
}

/* Whether word w's arm can be rewritten in place by specialization, PEP 523
 * despecialization, or Start/Resume updates (so it needs a 5-byte body gate
 * for internal diversion). */
static int
word_can_change_arm(int handler)
{
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->fb != _PyIR_LOC_NONE) {
        return 1;
    }
    int fam = _PyIR_HandlerFamily[handler];
    return fam == IR_FAMILY_Start || fam == IR_FAMILY_Resume ||
           (fmt->effects & _PyIR_PUSHES_FRAME) != 0;
}

static int
build_cfg_skeleton(M8Method *m)
{
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    m->winfo = _PyTraceZone_Alloc(&m->zone, (size_t)nwords * sizeof(M8WordInfo));
    if (m->winfo == NULL) {
        return -1;
    }
    memset(m->winfo, 0, (size_t)nwords * sizeof(M8WordInfo));
    for (uint32_t i = 0; i < nwords; i++) {
        m->winfo[i].entry_block = -1;
        m->winfo[i].miss_block = -1;
        m->winfo[i].interpret_block = -1;
        m->winfo[i].site_idx = UINT32_MAX;
    }
    if (nwords > 0) {
        m->winfo[0].is_leader = 1;
    }
    mark_exception_handlers(m);

    uint32_t nlowered = 0;
    for (uint32_t w = 0; w < nwords; ) {
        uint32_t len = (uint32_t)_PyIR_WordLength(words[w]);
        int h = IR_HANDLER(words[w]);
        m->winfo[w].is_head = 1;
        m->winfo[w].handler = (uint16_t)h;
        int tgt = _PyMethodJit_StaticTarget(words, w);
        if (tgt >= 0 && (uint32_t)tgt < nwords) {
            m->winfo[tgt].is_leader = 1;
            if (w + len < nwords) {
                m->winfo[w + len].is_leader = 1;
            }
        }
        /* Any word that can push a frame (including an inlined Call.Exact /
         * Call.BoundExact whose fallback pushes a frame) writes w + len as the
         * return instr_ptr, so w + len must keep its own entry block. */
        if ((_PyIR_FormatOf(h)->effects & _PyIR_PUSHES_FRAME) != 0 &&
            w + len < nwords) {
            m->winfo[w + len].is_leader = 1;
        }
        int can = _PyMethodJit_CanLowerWord(m, w);
        m->winfo[w].lowered = (uint8_t)can;
        if (can) {
            nlowered++;
            m->winfo[w].needs_gate = (uint8_t)word_can_change_arm(h);
            if (h == ROP_HANDLER_Jump_Warm) {
                m->winfo[w].site_idx = m->nsites++;
            }
        }
        else if (w + len < nwords) {
            m->winfo[w + len].is_leader = 1;
        }
        w += len;
    }

    if (nlowered == 0) {
        return -1;
    }

    /* Pre-allocate each lowered word's entry block so forward branches can
     * target m->winfo[target].entry_block directly during expansion. */
    for (uint32_t w = 0; w < nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        if (m->winfo[w].lowered) {
            int32_t bid = _PyMethodJit_NewBlock(m, (int32_t)w, 0);
            if (bid < 0) {
                return -1;
            }
            m->blocks[bid].has_body_gate = m->winfo[w].needs_gate;
            m->winfo[w].entry_block = bid;
        }
    }
    return 0;
}

static int
alloc_osr_sites(M8Method *m)
{
    if (m->nsites == 0) {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    m->unit->sites = PyMem_RawCalloc(m->nsites, sizeof(m->unit->sites[0]));
    if (m->unit->sites == NULL) {
        return -1;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || m->winfo[w].site_idx == UINT32_MAX) {
            continue;
        }
        _PyTraceSlot *slot = _PyTrace_SlotAlloc(interp);
        if (slot == NULL) {
            return -1;
        }
        slot->count = INT32_MAX;
        slot->word = w;
        uint32_t idx = m->winfo[w].site_idx;
        m->unit->sites[idx].slot = slot;
        m->unit->nsites++;
    }
    assert(m->unit->nsites == m->nsites);
    return 0;
}

/* ---- Observability (-X method_dump / PYTHON_METHOD_DUMP / FILTER) ------ */

typedef enum {
    M8_DUMP_NONE = 0,
    M8_DUMP_SUMMARY = 1,
    M8_DUMP_CFG = 2,
    M8_DUMP_IR = 3,
    M8_DUMP_ALL = 4,
} M8DumpLevel;

static int m8_dump_level = M8_DUMP_NONE;
static char m8_dump_filter[256] = "";

static int
m8_dump_level_named(const char *val)
{
    if (strcmp(val, "off") == 0 || strcmp(val, "none") == 0 || val[0] == '\0') {
        return M8_DUMP_NONE;
    }
    if (strcmp(val, "summary") == 0) {
        return M8_DUMP_SUMMARY;
    }
    if (strcmp(val, "cfg") == 0) {
        return M8_DUMP_CFG;
    }
    if (strcmp(val, "ir") == 0) {
        return M8_DUMP_IR;
    }
    if (strcmp(val, "all") == 0) {
        return M8_DUMP_ALL;
    }
    return -1;
}

PyStatus
_PyMethodJit_InitConfig(const PyConfig *config)
{
    int level = M8_DUMP_NONE;
    const wchar_t *opt = _Py_get_xoption(&config->xoptions, L"method_dump");
    if (opt != NULL) {
        const wchar_t *sep = wcschr(opt, L'=');
        char val[16] = "";
        if (sep == NULL) {
            /* Bare -X method_dump defaults to summary */
            strcpy(val, "summary");
        }
        else if (wcslen(sep + 1) < sizeof(val)) {
            for (size_t i = 0; sep[1 + i] != L'\0'; i++) {
                val[i] = sep[1 + i] < 128 ? (char)sep[1 + i] : '?';
            }
        }
        else {
            strcpy(val, "?");
        }
        level = m8_dump_level_named(val);
        if (level < 0) {
            return _PyStatus_ERR("-X method_dump: expected summary, cfg, ir, all or off");
        }
    }
    else {
        const char *env = _Py_GetEnv(config->use_environment, "PYTHON_METHOD_DUMP");
        if (env != NULL) {
            level = m8_dump_level_named(env);
            if (level < 0) {
                return _PyStatus_ERR("PYTHON_METHOD_DUMP: expected summary, cfg, ir, all or off");
            }
        }
    }
    m8_dump_level = level;

    m8_dump_filter[0] = '\0';
    const wchar_t *fopt = _Py_get_xoption(&config->xoptions, L"method_filter");
    if (fopt != NULL) {
        const wchar_t *sep = wcschr(fopt, L'=');
        if (sep != NULL) {
            size_t n = 0;
            while (sep[1 + n] != L'\0' && n + 1 < sizeof(m8_dump_filter)) {
                m8_dump_filter[n] = sep[1 + n] < 128 ? (char)sep[1 + n] : '?';
                n++;
            }
            m8_dump_filter[n] = '\0';
        }
    }
    else {
        const char *fenv = _Py_GetEnv(config->use_environment, "PYTHON_METHOD_FILTER");
        if (fenv != NULL) {
            size_t n = strlen(fenv);
            if (n >= sizeof(m8_dump_filter)) {
                n = sizeof(m8_dump_filter) - 1;
            }
            memcpy(m8_dump_filter, fenv, n);
            m8_dump_filter[n] = '\0';
        }
    }
    return _PyStatus_OK();
}

static const char *
m8_code_str(PyObject *obj)
{
    if (obj != NULL && PyUnicode_Check(obj)) {
        const char *s = PyUnicode_AsUTF8(obj);
        if (s != NULL) {
            return s;
        }
    }
    return "?";
}

static int
m8_should_dump(const PyCodeObject *code)
{
    if (m8_dump_level == M8_DUMP_NONE) {
        return 0;
    }
    if (m8_dump_filter[0] == '\0') {
        return 1;
    }
    const char *qual = m8_code_str(code->co_qualname);
    const char *name = m8_code_str(code->co_name);
    return strstr(qual, m8_dump_filter) != NULL ||
           strstr(name, m8_dump_filter) != NULL;
}

static void
m8_dump_term(const M8Block *b)
{
    switch (b->term) {
        case M8_TERM_JUMP:
            fprintf(stderr, "jump(B%d)", b->succ[0]);
            break;
        case M8_TERM_BRANCH:
            fprintf(stderr, "branch(%%%u ? B%d : B%d)",
                    (unsigned)b->cond, b->succ[0], b->succ[1]);
            break;
        case M8_TERM_CASES: {
            const char *opname = b->call_op < _PyTRACE_OP_COUNT
                ? _PyTrace_Ops[b->call_op].name : "?";
            fprintf(stderr, "cases(%s", opname);
            for (int i = 0; i < b->call_nargs; i++) {
                fprintf(stderr, i == 0 ? " %%%u" : ",%%%u", (unsigned)b->call_args[i]);
            }
            fprintf(stderr, " ->");
            for (int ci = 0; ci < b->ncases; ci++) {
                fprintf(stderr, ci == 0 ? " B%d" : "|B%d", b->succ[ci]);
                if (b->payload_slot[ci] >= 0) {
                    fprintf(stderr, "[t%d]", (int)b->payload_slot[ci]);
                }
                if (b->second_slot[ci] >= 0) {
                    fprintf(stderr, "[t%d]", (int)b->second_slot[ci]);
                }
            }
            fprintf(stderr, ")%s", b->drain_after ? " [drain]" : "");
            break;
        }
        case M8_TERM_JUMP_WARM:
            fprintf(stderr, "jump_warm(w%u->w%u B%d site=%u)",
                    b->warm_word, b->warm_target, b->succ[0], b->site_idx);
            break;
        case M8_TERM_TAKE_ARGS:
            fprintf(stderr, "take_args(w%u child=%%%u dst=%%%u first=%%%u n=%%%u -> B%d)",
                    b->helper_word, (unsigned)b->helper_child,
                    (unsigned)b->helper_dst_off, (unsigned)b->helper_first,
                    (unsigned)b->helper_count, b->succ[0]);
            break;
        case M8_TERM_SPEND_ARGS:
            fprintf(stderr, "spend_args(w%u kept=%lld -> B%d)",
                    b->helper_word, (long long)b->helper_kept_slot, b->succ[0]);
            break;
        case M8_TERM_EXIT_INTERPRET:
            fprintf(stderr, "exit_interpret(w%u)", b->exit_word);
            break;
        case M8_TERM_EXIT_MISS:
            fprintf(stderr, "exit_miss(w%u)", b->exit_word);
            break;
        case M8_TERM_EXIT_RAISE:
            fprintf(stderr, "exit_raise(w%u entry=%u%s)",
                    b->exit_word, b->raise_entry,
                    b->raise_use_frame_ip ? " frame_ip" : "");
            break;
        case M8_TERM_EXIT_REDIRECT:
            fprintf(stderr, "exit_redirect()");
            break;
        case M8_TERM_EXIT_DISPATCH:
            if (b->disp_pc == _PyTRACE_NO_REF) {
                fprintf(stderr, "exit_dispatch(frame=%%%u, pc=frame->ip)",
                        (unsigned)b->disp_frame);
            }
            else {
                fprintf(stderr, "exit_dispatch(frame=%%%u, pc=%%%u)",
                        (unsigned)b->disp_frame, (unsigned)b->disp_pc);
            }
            break;
        case M8_TERM_NONE:
            fprintf(stderr, "NONE");
            break;
    }
}

static void
m8_dump_ir_ins(const M8Block *b, uint32_t k)
{
    const _PyTraceIR *ir = b->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    fprintf(stderr, "    %%%u = %s", (unsigned)k, info->name);
    if (ins->op == _PyTRACE_OP_obj_LoadField ||
        ins->op == _PyTRACE_OP_obj_StoreField ||
        ins->op == _PyTRACE_OP_obj_InitField) {
        fprintf(stderr, " %s", _PyTrace_Fields[ins->field].name);
    }
    const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
    for (int i = 0; i < ins->nargs; i++) {
        fprintf(stderr, i ? ", %%%u" : " %%%u", (unsigned)args[i]);
    }
    if (ins->op == _PyTRACE_OP_trace_Const ||
        ins->op == _PyTRACE_OP_trace_Slot ||
        ((ins->op == _PyTRACE_OP_obj_LoadField ||
          ins->op == _PyTRACE_OP_obj_StoreField ||
          ins->op == _PyTRACE_OP_obj_InitField) && ins->imm >= 0)) {
        fprintf(stderr, " #%lld", (long long)ins->imm);
    }
    if (ins->snap != _PyTRACE_NO_SNAP && ins->snap < b->nguards) {
        fprintf(stderr, " -> B%d", (int)b->guard_targets[ins->snap]);
    }
    fputc('\n', stderr);
}

static void
m8_dump_method(const M8Method *m)
{
    const char *qual = m8_code_str(m->code->co_qualname);
    uint32_t nheads = 0, nlowered = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head) {
            nheads++;
            if (m->winfo[w].lowered) {
                nlowered++;
            }
        }
    }
    uint32_t nreach = 0, nhot_blk = 0, ncold_blk = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (m->reachable != NULL && !m->reachable[bi]) {
            continue;
        }
        nreach++;
        if (m->blocks[bi].is_cold) {
            ncold_blk++;
        }
        else {
            nhot_blk++;
        }
    }
    fprintf(stderr,
            "[m8] %s words=%u lowered=%u/%u blocks=%u(%u/%u) hot=%u cold=%u miss_copies=%u sites=%u\n",
            qual, m->nwords, nlowered, nheads, nreach, nhot_blk, ncold_blk,
            m->unit->hot_bytes, m->unit->cold_bytes, m->unit->miss_copies, m->nsites);

    if (m8_dump_level >= M8_DUMP_ALL) {
        fprintf(stderr, "  code=[%p, %p) frame_size=%u max_tpl_slots=%u\n",
                (const void *)m->unit->code.start,
                (const void *)(m->unit->code.start + m->unit->code.size),
                m->frame_size, m->max_tpl_slots);
    }
    if (m8_dump_level < M8_DUMP_CFG) {
        return;
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (m->reachable != NULL && !m->reachable[bi]) {
            continue;
        }
        const M8Block *b = &m->blocks[bi];
        fprintf(stderr, "  B%u [%s]", b->id, b->is_cold ? "cold" : "hot");
        if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
            fprintf(stderr, " [w%d %s]", b->py_word,
                    _PyIR_HandlerName(m->winfo[b->py_word].handler));
        }
        if (b->has_body_gate) {
            fprintf(stderr, " [gate]");
        }
        fprintf(stderr, " nins=%u guards=%u -> ",
                b->ir != NULL ? b->ir->nins : 0u, (unsigned)b->nguards);
        m8_dump_term(b);
        fputc('\n', stderr);
        if (m8_dump_level >= M8_DUMP_IR && b->ir != NULL) {
            for (uint32_t k = 0; k < b->ir->nins; k++) {
                m8_dump_ir_ins(b, k);
            }
        }
    }
}

/* ---- CFG & SSA structural verifier (assert/debug builds) --------------- */

#ifndef NDEBUG
#define M8_VERIFY_CHECK(cond, ...)                                           \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "m8 verify failed in %s: ", qual);               \
            fprintf(stderr, __VA_ARGS__);                                    \
            fputc('\n', stderr);                                             \
            assert(0);                                                       \
        }                                                                    \
    } while (0)

void
_PyMethodJit_Verify(const M8Method *m)
{
    const char *qual = m8_code_str(m->code->co_qualname);
    uint32_t nb = m->nblocks;
    M8_VERIFY_CHECK(nb > 0 && m->blocks != NULL, "no blocks allocated");

    uint8_t *reach = PyMem_RawCalloc(nb, 1);
    uint32_t *q = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (reach == NULL || q == NULL) {
        PyMem_RawFree(reach);
        PyMem_RawFree(q);
        return;
    }

    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        if (m->winfo[w].miss_block >= 0) {
            M8_VERIFY_CHECK((uint32_t)m->winfo[w].miss_block < nb,
                            "w%u miss_block=%d out of range [0,%u)",
                            w, m->winfo[w].miss_block, nb);
        }
        if (m->winfo[w].interpret_block >= 0) {
            M8_VERIFY_CHECK((uint32_t)m->winfo[w].interpret_block < nb,
                            "w%u interpret_block=%d out of range [0,%u)",
                            w, m->winfo[w].interpret_block, nb);
        }
        if (m->winfo[w].lowered) {
            int32_t eb = m->winfo[w].entry_block;
            M8_VERIFY_CHECK(eb >= 0 && (uint32_t)eb < nb,
                            "lowered head w%u has invalid entry_block=%d (nblocks=%u)",
                            w, eb, nb);
            if (!reach[eb]) {
                reach[eb] = 1;
                q[qt++] = (uint32_t)eb;
            }
        }
    }

    while (qh < qt) {
        uint32_t bi = q[qh++];
        const M8Block *b = &m->blocks[bi];
        M8_VERIFY_CHECK(b->id == bi, "B%u has mismatched id=%u", bi, b->id);
        M8_VERIFY_CHECK(b->ir != NULL, "B%u has NULL ir", bi);
        M8_VERIFY_CHECK(b->term != M8_TERM_NONE, "B%u has M8_TERM_NONE", bi);
        M8_VERIFY_CHECK(b->nguards == b->ir->nsnaps,
                        "B%u nguards=%u != ir->nsnaps=%u",
                        bi, (unsigned)b->nguards, b->ir->nsnaps);

        uint32_t nins = b->ir->nins;
        for (uint32_t k = 0; k < nins; k++) {
            const _PyTraceIns *ins = &b->ir->ins[k];
            M8_VERIFY_CHECK(ins->op < _PyTRACE_OP_COUNT,
                            "B%u %%%u invalid op=%u", bi, k, (unsigned)ins->op);
            M8_VERIFY_CHECK(ins->args + ins->nargs <= b->ir->noperands,
                            "B%u %%%u operands out of bounds", bi, k);
            const _PyTraceRef *args = _PyTraceIR_Operands(b->ir, ins);
            for (int j = 0; j < ins->nargs; j++) {
                M8_VERIFY_CHECK(args[j] < k,
                                "B%u %%%u (%s) arg[%d]=%%%u >= %u",
                                bi, k, _PyTrace_Ops[ins->op].name, j,
                                (unsigned)args[j], k);
            }
            M8_VERIFY_CHECK(ins->snap == _PyTRACE_NO_SNAP || ins->snap < b->nguards,
                            "B%u %%%u snap=%u >= nguards=%u",
                            bi, k, (unsigned)ins->snap, (unsigned)b->nguards);
        }

        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t tgt = b->guard_targets[g];
            M8_VERIFY_CHECK(tgt >= 0 && (uint32_t)tgt < nb,
                            "B%u guard[%u]=%d out of range [0,%u)",
                            bi, (unsigned)g, tgt, nb);
            if (!reach[tgt]) {
                reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
        }

        int nsucc = 0;
        switch (b->term) {
            case M8_TERM_JUMP:
                nsucc = 1;
                break;
            case M8_TERM_BRANCH:
                nsucc = 2;
                M8_VERIFY_CHECK(b->cond < nins,
                                "B%u BRANCH cond=%%%u >= nins=%u",
                                bi, (unsigned)b->cond, nins);
                break;
            case M8_TERM_CASES:
                M8_VERIFY_CHECK(b->ncases >= 1 && b->ncases <= M8_MAX_CASES,
                                "B%u CASES ncases=%u invalid", bi, (unsigned)b->ncases);
                M8_VERIFY_CHECK(b->call_op < _PyTRACE_OP_COUNT &&
                                _PyTrace_Ops[b->call_op].lowering == _PyTRACE_LOWER_CALL,
                                "B%u CASES call_op=%u is not LOWER_CALL",
                                bi, (unsigned)b->call_op);
                M8_VERIFY_CHECK(b->call_nargs <= _PyTRACE_MAX_ARGS + 1,
                                "B%u CASES call_nargs=%u out of range",
                                bi, (unsigned)b->call_nargs);
                for (int i = 0; i < b->call_nargs; i++) {
                    M8_VERIFY_CHECK(b->call_args[i] < nins,
                                    "B%u CASES call_args[%d]=%%%u >= nins=%u",
                                    bi, i, (unsigned)b->call_args[i], nins);
                }
                M8_VERIFY_CHECK(b->call_out_slot == _PyTRACE_NO_REF ||
                                b->call_out_slot < nins,
                                "B%u CASES call_out_slot=%%%u >= nins=%u",
                                bi, (unsigned)b->call_out_slot, nins);
                for (int ci = 0; ci < b->ncases; ci++) {
                    M8_VERIFY_CHECK(b->payload_slot[ci] == -1 ||
                                    (b->payload_slot[ci] >= 0 &&
                                     b->payload_slot[ci] < (int)m->max_tpl_slots),
                                    "B%u CASES payload_slot[%d]=%d out of range [0,%u)",
                                    bi, ci, (int)b->payload_slot[ci], m->max_tpl_slots);
                    M8_VERIFY_CHECK(b->second_slot[ci] == -1 ||
                                    (b->second_slot[ci] >= 0 &&
                                     b->second_slot[ci] < (int)m->max_tpl_slots),
                                    "B%u CASES second_slot[%d]=%d out of range [0,%u)",
                                    bi, ci, (int)b->second_slot[ci], m->max_tpl_slots);
                }
                nsucc = b->ncases;
                break;
            case M8_TERM_JUMP_WARM:
                nsucc = 1;
                M8_VERIFY_CHECK(b->warm_word < m->nwords && b->warm_target < m->nwords,
                                "B%u JUMP_WARM words (%u->%u) out of range [0,%u)",
                                bi, b->warm_word, b->warm_target, m->nwords);
                M8_VERIFY_CHECK(b->site_idx < m->nsites,
                                "B%u JUMP_WARM site_idx=%u >= nsites=%u",
                                bi, b->site_idx, m->nsites);
                break;
            case M8_TERM_TAKE_ARGS:
                nsucc = 1;
                M8_VERIFY_CHECK(b->helper_word < m->nwords,
                                "B%u TAKE_ARGS helper_word=%u >= nwords=%u",
                                bi, b->helper_word, m->nwords);
                M8_VERIFY_CHECK(b->helper_child < nins && b->helper_dst_off < nins &&
                                b->helper_first < nins && b->helper_count < nins,
                                "B%u TAKE_ARGS refs out of range (nins=%u)", bi, nins);
                break;
            case M8_TERM_SPEND_ARGS:
                nsucc = 1;
                M8_VERIFY_CHECK(b->helper_word < m->nwords,
                                "B%u SPEND_ARGS helper_word=%u >= nwords=%u",
                                bi, b->helper_word, m->nwords);
                break;
            case M8_TERM_EXIT_INTERPRET:
            case M8_TERM_EXIT_MISS:
            case M8_TERM_EXIT_RAISE:
                M8_VERIFY_CHECK(b->exit_word < m->nwords,
                                "B%u EXIT word=%u >= nwords=%u",
                                bi, b->exit_word, m->nwords);
                break;
            case M8_TERM_EXIT_REDIRECT:
                break;
            case M8_TERM_EXIT_DISPATCH:
                M8_VERIFY_CHECK(b->disp_frame < nins,
                                "B%u EXIT_DISPATCH disp_frame=%%%u >= nins=%u",
                                bi, (unsigned)b->disp_frame, nins);
                M8_VERIFY_CHECK(b->disp_pc == _PyTRACE_NO_REF || b->disp_pc < nins,
                                "B%u EXIT_DISPATCH disp_pc=%%%u >= nins=%u",
                                bi, (unsigned)b->disp_pc, nins);
                break;
            case M8_TERM_NONE:
                Py_UNREACHABLE();
        }
        for (int i = 0; i < nsucc; i++) {
            int32_t s = b->succ[i];
            M8_VERIFY_CHECK(s >= 0 && (uint32_t)s < nb,
                            "B%u succ[%d]=%d out of range [0,%u)", bi, i, s, nb);
            if (!reach[s]) {
                reach[s] = 1;
                q[qt++] = (uint32_t)s;
            }
        }
    }

    PyMem_RawFree(reach);
    PyMem_RawFree(q);
}
#undef M8_VERIFY_CHECK
#endif  /* !NDEBUG */

size_t
_PyMethodJit_Compile(PyCodeObject *code, _PyCodeExec *exec, _PyJitUnit *unit)
{
    /* Defer compilation when the C stack is already near its soft limit
     * (e.g. deep C recursion) so compiler frames never touch the guard page. */
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL) {
        uintptr_t here = _Py_get_machine_stack_pointer();
        uintptr_t limit = ((_PyThreadStateImpl *)tstate)->c_stack_soft_limit;
#if _Py_STACK_GROWS_DOWN
        if (limit != 0 && (here < limit || (here - limit) < 65536)) {
            return 0;
        }
#else
        if (limit != 0 && (here > limit || (limit - here) < 65536)) {
            return 0;
        }
#endif
    }

    M8Method m;
    memset(&m, 0, sizeof(m));
    m.code = code;
    m.exec = exec;
    m.unit = unit;
    m.words = exec->words;
    m.nwords = exec->nwords;
    _PyTraceZone_Init(&m.zone);

    size_t frame_offset = 0;
    if (build_cfg_skeleton(&m) < 0) {
        goto done;
    }
    if (alloc_osr_sites(&m) < 0) {
        goto done;
    }
    if (_PyMethodJit_ExpandMethod(&m) < 0 || m.failed) {
        goto done;
    }
#ifndef NDEBUG
    _PyMethodJit_Verify(&m);
#endif
    frame_offset = _PyMethodJit_EmitMethod(&m);
    if (frame_offset != 0 && m8_should_dump(code)) {
        m8_dump_method(&m);
    }

done:
    _PyTraceZone_Fini(&m.zone);
    return frame_offset;
}

#endif  /* _PY_JIT_SUPPORTED */
