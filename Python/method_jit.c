/* The direct-lowering flat-CFG SSA method JIT driver (Python/method_jit.c).
 *
 * Builds the flat basic-block CFG from _PyCodeExec.words, drives generic .rop
 * template expansion (Python/method_expand.c) and CFG code generation
 * (Python/method_codegen.c), manages _PyTraceSite OSR slots, word diversion,
 * and provides compact runtime helpers called from method-JIT native code. */

#include "Python.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending(), _PyValue_XCloseDraining()
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_log.h"
#include "pycore_jit_memory.h"
#include "pycore_method_jit.h"
#include "pycore_pystate.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_value.h"

#include <stdarg.h>

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"
#include "method_jit_internal.h"

/* ---- Runtime helpers called from method-JIT generated code ------------- */

void
_PyMethodJit_DeallocAndDrain(PyThreadState *tstate, PyObject *op)
{
    if (_PyTrace_Dealloc(op)) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
}

void
_PyMethodJit_DeallocNoDrain(PyThreadState *Py_UNUSED(tstate), PyObject *op)
{
    (void)_PyTrace_Dealloc(op);
}

#ifdef Py_REF_DEBUG
void
_PyMethodJit_RefCloseAndDrain(PyThreadState *tstate, uint64_t word)
{
    if (_PyTrace_RefClose(word)) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
}

void
_PyMethodJit_RefCloseNoDrain(PyThreadState *Py_UNUSED(tstate), uint64_t word)
{
    (void)_PyTrace_RefClose(word);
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
    PyValue *slots = _PyFrame_Slots(frame);
    const PyValue *kept = kept_slot < 0 ? NULL : &slots[kept_slot];
    int operands = _PyIR_CallSlotOperands(head[0]);
    PyValue owners[operands + 1];
    int taken = 0;
    for (int w = 1, left = operands; left > 0;
         w++, left -= IR_OPERANDS_PER_WORD)
    {
        _PyIRWord ops = head[w];
        uint64_t homes = ops >> 16;
        int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
        for (int k = 0; k < count; k++, homes >>= 12) {
            PyValue *home = &slots[homes & IR_FIELD_MAX];
            if (home != kept && !(ops & (IR_F_LOCAL_A << k))) {
                owners[taken++] = _PyFrame_TakeHome(frame, home);
            }
        }
    }
    while (taken > 0) {
        _PyValue_XCloseDraining(owners[--taken]);
    }
}

/* ---- Diversion and metadata lifecycle ---------------------------------- */

#define MJ_ENDBR64_SIZE 4
#ifndef NDEBUG
static const uint8_t MJ_ENDBR64[MJ_ENDBR64_SIZE] = {0xF3, 0x0F, 0x1E, 0xFA};
#endif

static void
mj_jmp_to(uint8_t jmp[5], const uint8_t *at, const void *target)
{
    int64_t rel = (int64_t)((uintptr_t)target - (uintptr_t)(at + 5));
    assert(rel == (int32_t)rel);
    int32_t rel32 = (int32_t)rel;
    jmp[0] = 0xE9;
    memcpy(jmp + 1, &rel32, sizeof(rel32));
}

int
_PyMethodJit_DivertWord(_PyJitUnit *unit, uint32_t i)
{
    assert(i < unit->nwords);
    if (unit->arms[i] == 0) {
        return 0;
    }
    uint8_t *start = (uint8_t *)unit->entries[i];
    assert(start >= unit->code.start && start < unit->code.start + unit->code.size);
    assert(memcmp(start, MJ_ENDBR64, MJ_ENDBR64_SIZE) == 0);
    uint8_t *at = start + MJ_ENDBR64_SIZE;
    uint8_t jmp[5];
    mj_jmp_to(jmp, at, (const void *)_PyEval_JitDiverted);
    if (memcmp(at, jmp, sizeof(jmp)) != 0) {
        if (_PyJitMemory_Patch(at, jmp, sizeof(jmp)) < 0) {
            Py_FatalError("method JIT: external entry cannot be diverted");
        }
    }
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    if (meta != NULL && meta->body_gate_off[i] != UINT32_MAX) {
        assert(meta->divert_stub_off[i] != UINT32_MAX);
        uint8_t *gate = unit->code.start + meta->body_gate_off[i];
        const void *stub = unit->code.start + meta->divert_stub_off[i];
        mj_jmp_to(jmp, gate, stub);
        if (memcmp(gate, jmp, sizeof(jmp)) != 0) {
            if (_PyJitMemory_Patch(gate, jmp, sizeof(jmp)) < 0) {
                Py_FatalError("method JIT: internal body gate cannot be diverted");
            }
        }
        return 1;
    }
    return 0;
}

void
_PyMethodJit_DivertAll(_PyJitUnit *unit)
{
    if (_PyJitMemory_Unseal(&unit->code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be unsealed");
    }
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    for (uint32_t i = 0; i < unit->nwords; i++) {
        if (unit->arms[i] == 0) {
            continue;
        }
        uint8_t *at = (uint8_t *)unit->entries[i] + MJ_ENDBR64_SIZE;
        mj_jmp_to(at, at, (const void *)_PyEval_JitDiverted);
        if (meta != NULL && meta->body_gate_off[i] != UINT32_MAX) {
            uint8_t *gate = unit->code.start + meta->body_gate_off[i];
            const void *stub = unit->code.start + meta->divert_stub_off[i];
            mj_jmp_to(gate, gate, stub);
        }
    }
    if (_PyJitMemory_Seal(&unit->code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be sealed");
    }
}

void
_PyMethodJit_FreeUnit(_PyJitUnit *unit)
{
    MJUnitMeta *meta = (MJUnitMeta *)unit->method_meta;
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
_PyMethodJit_NewBlock(MJMethod *m, int32_t py_word, uint8_t is_cold)
{
    if (m->failed) {
        return -1;
    }
    if (m->nblocks == m->blocks_cap) {
        uint32_t want = m->blocks_cap ? m->blocks_cap * 2 : 32;
        MJBlock *more = _PyTraceZone_Grow(&m->zone, m->blocks,
                                          (size_t)m->blocks_cap * sizeof(MJBlock),
                                          (size_t)want * sizeof(MJBlock));
        if (more == NULL) {
            m->failed = 1;
            return -1;
        }
        m->blocks = more;
        m->blocks_cap = want;
    }
    uint32_t id = m->nblocks++;
    MJBlock *b = &m->blocks[id];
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
    for (int i = 0; i < MJ_MAX_CASES; i++) {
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
_PyMethodJit_AddGuard(MJMethod *m, MJBlock *b, int32_t target_block)
{
    if (m->failed) {
        return -1;
    }
    if (b->nguards >= MJ_MAX_BLOCK_GUARDS) {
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
_PyMethodJit_GetMissBlock(MJMethod *m, uint32_t w)
{
    if (m->winfo[w].miss_block >= 0) {
        return m->winfo[w].miss_block;
    }
    int32_t id = _PyMethodJit_NewBlock(m, -1, 1);
    if (id < 0) {
        return -1;
    }
    m->blocks[id].term = MJ_TERM_EXIT_MISS;
    m->blocks[id].exit_word = w;
    m->winfo[w].miss_block = id;
    return id;
}

int32_t
_PyMethodJit_GetInterpretBlock(MJMethod *m, uint32_t w)
{
    if (m->winfo[w].interpret_block >= 0) {
        return m->winfo[w].interpret_block;
    }
    int32_t id = _PyMethodJit_NewBlock(m, -1, 1);
    if (id < 0) {
        return -1;
    }
    m->blocks[id].term = MJ_TERM_EXIT_INTERPRET;
    m->blocks[id].exit_word = w;
    m->winfo[w].interpret_block = id;
    return id;
}

/* Decode co_exceptiontable to mark every exception handler target word as a
 * CFG leader (mirrors Python/ceval.c parse_varint). */
static int
mj_parse_varint(const uint8_t **ptr, const uint8_t *end)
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
mark_exception_handlers(MJMethod *m)
{
    PyObject *table = m->code->co_exceptiontable;
    if (table == NULL || !PyBytes_Check(table)) {
        return;
    }
    const uint8_t *ptr = (const uint8_t *)PyBytes_AS_STRING(table);
    const uint8_t *end = ptr + PyBytes_GET_SIZE(table);
    while (ptr < end) {
        (void)mj_parse_varint(&ptr, end);  // start
        (void)mj_parse_varint(&ptr, end);  // length
        int target = mj_parse_varint(&ptr, end);
        (void)mj_parse_varint(&ptr, end);  // depth_and_lasti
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
    if (fam == IR_FAMILY_Start || fam == IR_FAMILY_Resume ||
        (fmt->effects & _PyIR_PUSHES_FRAME) != 0) {
        return 1;
    }
    if (handler >= ROP_FIRST_HANDLER &&
        handler < ROP_FIRST_HANDLER + ROP_NUM_ARMS &&
        _PyRop_Arms[handler - ROP_FIRST_HANDLER].in_place) {
        return 1;
    }
    return 0;
}

static int
build_cfg_skeleton(MJMethod *m)
{
    uint32_t nwords = m->nwords;
    const _PyIRWord *words = m->words;
    m->winfo = _PyTraceZone_Alloc(&m->zone, (size_t)nwords * sizeof(MJWordInfo));
    if (m->winfo == NULL) {
        return -1;
    }
    memset(m->winfo, 0, (size_t)nwords * sizeof(MJWordInfo));
    for (uint32_t i = 0; i < nwords; i++) {
        m->winfo[i].entry_block = -1;
        m->winfo[i].miss_block = -1;
        m->winfo[i].interpret_block = -1;
        m->winfo[i].gate_word = UINT32_MAX;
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
            m->winfo[w].gate_word = w;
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
alloc_osr_sites(MJMethod *m)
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

/* ---- Diagnostic dumping via _PyJitLog_* -------------------------------- */

static void
mj_dump_term(const PyInterpreterState *interp, const MJBlock *b)
{
    switch (b->term) {
        case MJ_TERM_JUMP:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, "jump(B%d)", b->succ[0]);
            break;
        case MJ_TERM_BRANCH:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                             "branch(%%%u ? B%d : B%d)",
                             (unsigned)b->cond, b->succ[0], b->succ[1]);
            break;
        case MJ_TERM_CASES: {
            const char *opname = b->call_op < _PyTRACE_OP_COUNT
                ? _PyTrace_Ops[b->call_op].name : "?";
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, "cases(%s", opname);
            for (int i = 0; i < b->call_nargs; i++) {
                _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                                 i == 0 ? " %%%u" : ",%%%u",
                                 (unsigned)b->call_args[i]);
            }
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, " ->");
            for (int ci = 0; ci < b->ncases; ci++) {
                _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                                 ci == 0 ? " B%d" : "|B%d", b->succ[ci]);
                if (b->payload_slot[ci] >= 0) {
                    _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                                     "[t%d]", (int)b->payload_slot[ci]);
                }
                if (b->second_slot[ci] >= 0) {
                    _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                                     "[t%d]", (int)b->second_slot[ci]);
                }
            }
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, ")%s",
                             b->drain_after ? " [drain]" : "");
            break;
        }
        case MJ_TERM_JUMP_WARM:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                             "jump_warm(w%u->w%u B%d site=%u)",
                             b->warm_word, b->warm_target, b->succ[0], b->site_idx);
            break;
        case MJ_TERM_TAKE_ARGS:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                             "take_args(w%u child=%%%u dst=%%%u first=%%%u n=%%%u -> B%d)",
                             b->helper_word, (unsigned)b->helper_child,
                             (unsigned)b->helper_dst_off, (unsigned)b->helper_first,
                             (unsigned)b->helper_count, b->succ[0]);
            break;
        case MJ_TERM_SPEND_ARGS:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                             "spend_args(w%u kept=%lld -> B%d)",
                             b->helper_word, (long long)b->helper_kept_slot, b->succ[0]);
            break;
        case MJ_TERM_EXIT_INTERPRET:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                             "exit_interpret(w%u)", b->exit_word);
            break;
        case MJ_TERM_EXIT_MISS:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                             "exit_miss(w%u)", b->exit_word);
            break;
        case MJ_TERM_EXIT_RAISE:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                             "exit_raise(w%u entry=%u%s)",
                             b->exit_word, b->raise_entry,
                             b->raise_use_frame_ip ? " frame_ip" : "");
            break;
        case MJ_TERM_EXIT_REDIRECT:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, "exit_redirect()");
            break;
        case MJ_TERM_EXIT_DISPATCH:
            if (b->disp_pc == _PyTRACE_NO_REF) {
                _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                                 "exit_dispatch(frame=%%%u, pc=frame->ip)",
                                 (unsigned)b->disp_frame);
            }
            else {
                _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                                 "exit_dispatch(frame=%%%u, pc=%%%u)",
                                 (unsigned)b->disp_frame, (unsigned)b->disp_pc);
            }
            break;
        case MJ_TERM_NONE:
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, "NONE");
            break;
    }
}

static void
mj_dump_method(const PyInterpreterState *interp, const MJMethod *m)
{
    char qual[256];
    _PyJitLog_CodeName(m->code, qual, sizeof(qual));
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
    _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_SUMMARY,
                     "[method-jit] %s words=%u lowered=%u/%u blocks=%u(%u/%u) hot=%u cold=%u miss_copies=%u sites=%u\n",
                     qual, m->nwords, nlowered, nheads, nreach, nhot_blk, ncold_blk,
                     m->unit->hot_bytes, m->unit->cold_bytes, m->unit->miss_copies, m->nsites);

    if (_PyJitLog_Enabled(interp, _PyJIT_LOG_METHOD_ALL, m->code)) {
        _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_ALL,
                         "  code=[%p, %p) frame_size=%u max_tpl_slots=%u\n",
                         (const void *)m->unit->code.start,
                         (const void *)(m->unit->code.start + m->unit->code.size),
                         m->frame_size, m->max_tpl_slots);
    }
    if (!_PyJitLog_Enabled(interp, _PyJIT_LOG_METHOD_CFG, m->code)) {
        return;
    }
    int dump_ir = _PyJitLog_Enabled(interp, _PyJIT_LOG_METHOD_IR, m->code);
    FILE *sink = _PyJitLog_Sink(interp);
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (m->reachable != NULL && !m->reachable[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG,
                         "  B%u [%s]", b->id, b->is_cold ? "cold" : "hot");
        if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, " [w%d %s]",
                             b->py_word, _PyIR_HandlerName(m->winfo[b->py_word].handler));
        }
        if (b->has_body_gate) {
            _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, " [gate]");
        }
        _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, " nins=%u guards=%u -> ",
                         b->ir != NULL ? b->ir->nins : 0u, (unsigned)b->nguards);
        mj_dump_term(interp, b);
        _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_CFG, "\n");
        if (dump_ir && b->ir != NULL) {
            for (uint32_t k = 0; k < b->ir->nins; k++) {
                _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_IR, "    ");
                (void)_PyTraceIR_WriteIns(sink, b->ir, NULL, k);
                const _PyTraceIns *ins = &b->ir->ins[k];
                if (ins->snap != _PyTRACE_NO_SNAP && ins->snap < b->nguards) {
                    _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_IR, " -> B%d",
                                     (int)b->guard_targets[ins->snap]);
                }
                _PyJitLog_Printf(interp, _PyJIT_LOG_METHOD_IR, "\n");
            }
        }
    }
}

/* ---- CFG & SSA structural verifier (assert/debug builds) --------------- */

#ifndef NDEBUG
static void
mj_verify_fail(const char *qual, const char *fmt, ...)
{
    FILE *sink = _PyJitLog_Sink(_PyInterpreterState_GET());
    (void)fprintf(sink, "method-jit verify failed in %s: ", qual);
    va_list ap;
    va_start(ap, fmt);
    (void)vfprintf(sink, fmt, ap);
    va_end(ap);
    (void)fputc('\n', sink);
    assert(0);
}

#define MJ_VERIFY_CHECK(cond, ...)                                           \
    do {                                                                     \
        if (!(cond)) {                                                       \
            mj_verify_fail(qual, __VA_ARGS__);                               \
        }                                                                    \
    } while (0)

void
_PyMethodJit_Verify(const MJMethod *m)
{
    char qual[256];
    _PyJitLog_CodeName(m->code, qual, sizeof(qual));
    uint32_t nb = m->nblocks;
    MJ_VERIFY_CHECK(nb > 0 && m->blocks != NULL, "no blocks allocated");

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
            MJ_VERIFY_CHECK((uint32_t)m->winfo[w].miss_block < nb,
                            "w%u miss_block=%d out of range [0,%u)",
                            w, m->winfo[w].miss_block, nb);
        }
        if (m->winfo[w].interpret_block >= 0) {
            MJ_VERIFY_CHECK((uint32_t)m->winfo[w].interpret_block < nb,
                            "w%u interpret_block=%d out of range [0,%u)",
                            w, m->winfo[w].interpret_block, nb);
        }
        if (m->winfo[w].lowered) {
            int32_t eb = m->winfo[w].entry_block;
            MJ_VERIFY_CHECK(eb >= 0 && (uint32_t)eb < nb,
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
        const MJBlock *b = &m->blocks[bi];
        MJ_VERIFY_CHECK(b->id == bi, "B%u has mismatched id=%u", bi, b->id);
        MJ_VERIFY_CHECK(b->ir != NULL, "B%u has NULL ir", bi);
        MJ_VERIFY_CHECK(b->term != MJ_TERM_NONE, "B%u has MJ_TERM_NONE", bi);
        MJ_VERIFY_CHECK(b->nguards == b->ir->nsnaps,
                        "B%u nguards=%u != ir->nsnaps=%u",
                        bi, (unsigned)b->nguards, b->ir->nsnaps);

        uint32_t nins = b->ir->nins;
        for (uint32_t k = 0; k < nins; k++) {
            const _PyTraceIns *ins = &b->ir->ins[k];
            MJ_VERIFY_CHECK(ins->op < _PyTRACE_OP_COUNT,
                            "B%u %%%u invalid op=%u", bi, k, (unsigned)ins->op);
            MJ_VERIFY_CHECK(ins->args + ins->nargs <= b->ir->noperands,
                            "B%u %%%u operands out of bounds", bi, k);
            const _PyTraceRef *args = _PyTraceIR_Operands(b->ir, ins);
            for (int j = 0; j < ins->nargs; j++) {
                MJ_VERIFY_CHECK(args[j] < k,
                                "B%u %%%u (%s) arg[%d]=%%%u >= %u",
                                bi, k, _PyTrace_Ops[ins->op].name, j,
                                (unsigned)args[j], k);
            }
            MJ_VERIFY_CHECK(ins->snap == _PyTRACE_NO_SNAP || ins->snap < b->nguards,
                            "B%u %%%u snap=%u >= nguards=%u",
                            bi, k, (unsigned)ins->snap, (unsigned)b->nguards);
        }

        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t tgt = b->guard_targets[g];
            MJ_VERIFY_CHECK(tgt >= 0 && (uint32_t)tgt < nb,
                            "B%u guard[%u]=%d out of range [0,%u)",
                            bi, (unsigned)g, tgt, nb);
            if (!reach[tgt]) {
                reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
        }

        int nsucc = 0;
        switch (b->term) {
            case MJ_TERM_JUMP:
                nsucc = 1;
                break;
            case MJ_TERM_BRANCH:
                nsucc = 2;
                MJ_VERIFY_CHECK(b->cond < nins,
                                "B%u BRANCH cond=%%%u >= nins=%u",
                                bi, (unsigned)b->cond, nins);
                break;
            case MJ_TERM_CASES:
                MJ_VERIFY_CHECK(b->ncases >= 1 && b->ncases <= MJ_MAX_CASES,
                                "B%u CASES ncases=%u invalid", bi, (unsigned)b->ncases);
                MJ_VERIFY_CHECK(b->call_op < _PyTRACE_OP_COUNT &&
                                _PyTrace_Ops[b->call_op].lowering == _PyTRACE_LOWER_CALL,
                                "B%u CASES call_op=%u is not LOWER_CALL",
                                bi, (unsigned)b->call_op);
                MJ_VERIFY_CHECK(b->call_nargs <= _PyTRACE_MAX_ARGS + 1,
                                "B%u CASES call_nargs=%u out of range",
                                bi, (unsigned)b->call_nargs);
                for (int i = 0; i < b->call_nargs; i++) {
                    MJ_VERIFY_CHECK(b->call_args[i] < nins,
                                    "B%u CASES call_args[%d]=%%%u >= nins=%u",
                                    bi, i, (unsigned)b->call_args[i], nins);
                }
                MJ_VERIFY_CHECK(b->call_out_slot == _PyTRACE_NO_REF ||
                                b->call_out_slot < nins,
                                "B%u CASES call_out_slot=%%%u >= nins=%u",
                                bi, (unsigned)b->call_out_slot, nins);
                for (int ci = 0; ci < b->ncases; ci++) {
                    MJ_VERIFY_CHECK(b->payload_slot[ci] == -1 ||
                                    (b->payload_slot[ci] >= 0 &&
                                     b->payload_slot[ci] < (int)m->max_tpl_slots),
                                    "B%u CASES payload_slot[%d]=%d out of range [0,%u)",
                                    bi, ci, (int)b->payload_slot[ci], m->max_tpl_slots);
                    MJ_VERIFY_CHECK(b->second_slot[ci] == -1 ||
                                    (b->second_slot[ci] >= 0 &&
                                     b->second_slot[ci] < (int)m->max_tpl_slots),
                                    "B%u CASES second_slot[%d]=%d out of range [0,%u)",
                                    bi, ci, (int)b->second_slot[ci], m->max_tpl_slots);
                }
                nsucc = b->ncases;
                break;
            case MJ_TERM_JUMP_WARM:
                nsucc = 1;
                MJ_VERIFY_CHECK(b->warm_word < m->nwords && b->warm_target < m->nwords,
                                "B%u JUMP_WARM words (%u->%u) out of range [0,%u)",
                                bi, b->warm_word, b->warm_target, m->nwords);
                MJ_VERIFY_CHECK(b->site_idx < m->nsites,
                                "B%u JUMP_WARM site_idx=%u >= nsites=%u",
                                bi, b->site_idx, m->nsites);
                break;
            case MJ_TERM_TAKE_ARGS:
                nsucc = 1;
                MJ_VERIFY_CHECK(b->helper_word < m->nwords,
                                "B%u TAKE_ARGS helper_word=%u >= nwords=%u",
                                bi, b->helper_word, m->nwords);
                MJ_VERIFY_CHECK(b->helper_child < nins && b->helper_dst_off < nins &&
                                b->helper_first < nins && b->helper_count < nins,
                                "B%u TAKE_ARGS refs out of range (nins=%u)", bi, nins);
                break;
            case MJ_TERM_SPEND_ARGS:
                nsucc = 1;
                MJ_VERIFY_CHECK(b->helper_word < m->nwords,
                                "B%u SPEND_ARGS helper_word=%u >= nwords=%u",
                                bi, b->helper_word, m->nwords);
                break;
            case MJ_TERM_EXIT_INTERPRET:
            case MJ_TERM_EXIT_MISS:
            case MJ_TERM_EXIT_RAISE:
                MJ_VERIFY_CHECK(b->exit_word < m->nwords,
                                "B%u EXIT word=%u >= nwords=%u",
                                bi, b->exit_word, m->nwords);
                break;
            case MJ_TERM_EXIT_REDIRECT:
                break;
            case MJ_TERM_EXIT_DISPATCH:
                MJ_VERIFY_CHECK(b->disp_frame < nins,
                                "B%u EXIT_DISPATCH disp_frame=%%%u >= nins=%u",
                                bi, (unsigned)b->disp_frame, nins);
                MJ_VERIFY_CHECK(b->disp_pc == _PyTRACE_NO_REF || b->disp_pc < nins,
                                "B%u EXIT_DISPATCH disp_pc=%%%u >= nins=%u",
                                bi, (unsigned)b->disp_pc, nins);
                break;
            case MJ_TERM_NONE:
                Py_UNREACHABLE();
        }
        for (int i = 0; i < nsucc; i++) {
            int32_t s = b->succ[i];
            MJ_VERIFY_CHECK(s >= 0 && (uint32_t)s < nb,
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
#undef MJ_VERIFY_CHECK
#endif  /* !NDEBUG */

_PyMethodJitCompileStatus
_PyMethodJit_Compile(PyCodeObject *code, _PyCodeExec *exec, _PyJitUnit *unit,
                     size_t *frame_offset_out)
{
    *frame_offset_out = 0;
    /* Defer compilation when the C stack is already near its soft limit
     * (e.g. deep C recursion) so compiler frames never touch the guard page. */
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL) {
        uintptr_t here = _Py_get_machine_stack_pointer();
        uintptr_t limit = ((_PyThreadStateImpl *)tstate)->c_stack_soft_limit;
        if (limit != 0 && (here < limit || (here - limit) < 65536)) {
            return _PyMJ_COMPILE_DEFER;
        }
    }

    MJMethod m;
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
    _PyMethodJit_Verify(&m);
    frame_offset = _PyMethodJit_EmitMethod(&m);
    if (frame_offset != 0) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        if (_PyJitLog_Enabled(interp, _PyJIT_LOG_METHOD_SUMMARY, code)) {
            mj_dump_method(interp, &m);
        }
    }

done:
    _PyTraceZone_Fini(&m.zone);
    if (frame_offset == 0) {
        return _PyMJ_COMPILE_UNCOMPILABLE;
    }
    *frame_offset_out = frame_offset;
    return _PyMJ_COMPILE_OK;
}

#endif  /* _PY_JIT_SUPPORTED */
