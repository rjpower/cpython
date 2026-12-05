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
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_memory.h"
#include "pycore_method_jit.h"
#include "pycore_pystate.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_value.h"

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
    assert(unit->tier == _PyJIT_TIER_METHOD);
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
    assert(unit->tier == _PyJIT_TIER_METHOD);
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

size_t
_PyMethodJit_Compile(PyCodeObject *code, _PyCodeExec *exec, _PyJitUnit *unit)
{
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
    frame_offset = _PyMethodJit_EmitMethod(&m);

done:
    _PyTraceZone_Fini(&m.zone);
    return frame_offset;
}

#endif  /* _PY_JIT_SUPPORTED */
