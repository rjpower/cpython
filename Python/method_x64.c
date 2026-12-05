/* x86-64 code generation backend for the direct-lowering flat-CFG SSA method
 * JIT (Python/method_x64.c).
 *
 * Implements the _PyMethodTarget_* hooks declared in Python/method_jit_internal.h:
 * prologues, epilogues, OSR backedge gates & trampolines, direct compiled
 * dispatch, deferred cold-close stubs, multi-way CASES & exit terminators,
 * and external entry stubs.  All instruction emission goes through typed
 * helpers in Python/trace_x64_emit.h. */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK, _PyEvalActivation
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_interpframe.h"
#include "pycore_tstate.h"
#include "pycore_trace.h"
#include "pycore_trace_target.h"
#include "pycore_trace_views.h"

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"
#include "method_jit_internal.h"
#include "trace_x64_emit.h"

#define TAIL_ARG(i) (_PyTraceTarget_TailAbi.args[_PyTRACE_GPR][i])

/* Pinned callee-saved GPRs holding invariant (tstate, frame) across an entire
 * method-JIT unit.  R12/R13 match clang preserve_none TAIL_ARG(0..1) so entry
 * and exit require zero moves on preserve_none, while remaining SysV C-ABI
 * callee-saved across all C helper calls. */
#define MJ_PIN_TSTATE R12
#define MJ_PIN_FRAME  R13

#define MJ_STACK_PROBE_PAGE 4096u

/* C signatures for method-JIT runtime helpers */
static const _PyTraceCSig DRAIN_SIG = {
    1, 0, {{0}}, {_PyTRACE_CS_PTR}
};
static const _PyTraceCSig MJ_DEALLOC_SIG = {
    2, 0, {{0}}, {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR}
};
#ifdef Py_REF_DEBUG
static const _PyTraceCSig MJ_REF_CLOSE_SIG = {
    2, 0, {{0}}, {_PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 0)}
};
#endif
static const _PyTraceCSig TAKE_ARGS_SIG = {
    6, 0, {{0}},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_INT(8, 1), _PyTRACE_CS_INT(8, 1), _PyTRACE_CS_INT(8, 1)}
};
static const _PyTraceCSig SPEND_ARGS_SIG = {
    3, 0, {{0}},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 1)}
};

static uint32_t
sig_out_bytes(const _PyTraceCSig *sig)
{
    _PyTraceCallLayout layout;
    if (_PyTraceAbi_Classify(&_PyTraceTarget_CAbi, sig, &layout) < 0) {
        return UINT32_MAX;
    }
    return _PyTraceCodegen_CallArea(sig, &layout);
}

uint32_t
_PyMethodTarget_MinHelperOutBytes(void)
{
    uint32_t drain_out = sig_out_bytes(&DRAIN_SIG);
    uint32_t take_out = sig_out_bytes(&TAKE_ARGS_SIG);
    uint32_t spend_out = sig_out_bytes(&SPEND_ARGS_SIG);
    if (drain_out == UINT32_MAX || take_out == UINT32_MAX || spend_out == UINT32_MAX) {
        return UINT32_MAX;
    }
    return Py_MAX(drain_out, Py_MAX(take_out, spend_out));
}

static uint32_t
mj_saved_registers(void)
{
    return _PyTraceTarget_TailAbi.preserved[_PyTRACE_GPR] &
           _PyTraceTarget_Regs[_PyTRACE_GPR].allocatable;
}

int
_PyMethodTarget_NeedsSharedPrologue(const _PyTraceCodegen *c)
{
    return c->frame_size != 0 || c->npushes != 0 ||
           TAIL_ARG(0) != MJ_PIN_TSTATE || TAIL_ARG(1) != MJ_PIN_FRAME;
}

int
_PyMethodTarget_CanInlineRestPrologues(const _PyTraceCodegen *c, uint32_t above)
{
    return c->npushes == 0 && above + c->frame_size <= MJ_STACK_PROBE_PAGE;
}

/* ---- Build-mode helpers (stats, debug lltrace, ref-debug) -------------- */

static inline void
emit_dispatch_stats(_PyTraceCodegen *c)
{
#ifdef Py_STATS
    static_assert(sizeof(((PyInterpreterState *)0)->ceval.jit_switches) == 8,
                  "method-JIT direct dispatch assumes jit_switches is 8 bytes");
    load(c, R10, TAIL_ARG(0), NO_INDEX, 1,
         (int32_t)offsetof(PyThreadState, interp), 8, 0);
    inc_dec_mem(c, 0, R10,
                (int32_t)offsetof(PyInterpreterState, ceval.jit_switches), 8);
#else
    (void)c;
#endif
}

static inline void
emit_dispatch_lltrace_guard(_PyTraceCodegen *c, uint32_t *slow_jumps, int *nslow)
{
#ifdef Py_DEBUG
    _PyInterpreterFrame probe = {0};
    probe.lltrace = 0x1F;
    const uint8_t *probe_bytes = (const uint8_t *)&probe;
    int32_t lltrace_off = -1;
    uint8_t lltrace_mask = 0;
    for (int32_t bi = (int32_t)offsetof(_PyInterpreterFrame, disturbed) + 1;
         bi < (int32_t)offsetof(_PyInterpreterFrame, slots); bi++) {
        if (probe_bytes[bi] != 0) {
            lltrace_off = bi;
            lltrace_mask = probe_bytes[bi];
            break;
        }
    }
    assert(lltrace_off >= 0 && lltrace_mask != 0);
    test_mem8_imm(c, TAIL_ARG(1), lltrace_off, lltrace_mask);
    slow_jumps[(*nslow)++] = jcc_short_fwd(c, CC_NE);
#else
    (void)c;
    (void)slow_jumps;
    (void)nslow;
#endif
}

#ifdef Py_REF_DEBUG
int
_PyMethodTarget_TryEmitRefCloseNoDrain(_PyTraceCodegen *c, uint32_t k)
{
    const _PyTraceIR *ir = c->ir;
    if (ir->ins[k].op != _PyTRACE_OP_own_Close || ir->ins[k].imm == 0) {
        return 0;
    }
    _PyTraceRef v = _PyTraceV_own_Close_of(ir, k).value;
    _PyTraceCallArg args[2] = {
        value_arg(gpr_loc(MJ_PIN_TSTATE)),
        value_arg(c->loc[v]),
    };
    _PyTraceCallLayout layout;
    (void)_PyTraceCodegen_Call(c, (const void *)_PyMethodJit_RefCloseNoDrain,
                               &MJ_REF_CLOSE_SIG, args, NULL, &layout);
    return 1;
}
#endif

static void
mov_word_idx(_PyTraceCodegen *c, int dst, uint32_t w)
{
    if (w == 0) {
        xor_rr32(c, dst, dst);
    }
    else {
        mov_imm(c, dst, (int64_t)w);
    }
}

/* ---- Prologues and epilogues ------------------------------------------- */

static void
emit_prologue_body(_PyTraceCodegen *c)
{
    /* RBP stays reserved to keep the caller's frame-pointer chain intact. */
    assert(!(_PyTraceTarget_Regs[_PyTRACE_GPR].allocatable & BIT(RBP)));
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(MJ_PIN_TSTATE));
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(MJ_PIN_FRAME));
    /* Remember the CIE initial rule (CFA = rsp + 8, rip at CFA - 8) before
     * pushing callee-saved regs or allocating the frame, so external entry
     * stubs can restore the exact entry rule. */
    cfi(c, _PyTRACE_CFI_REMEMBER, 0, 0);
    uint32_t saved = mj_saved_registers();
    assert(c->npushes == _Py_popcount32(saved));
    int i = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (saved & BIT(r)) {
            push(c, r);
            i++;
            cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0,
                (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
            cfi(c, _PyTRACE_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    /* Allocates c->frame_size with 4 KiB page probing when > 4 KiB, without
     * emitting a duplicate endbr64 or clobbering stack slots with TAIL_ARG. */
    _PyTraceX64_EmitStackAlloc(c, above, 0);
    mov_rr(c, MJ_PIN_TSTATE, TAIL_ARG(0));
    mov_rr(c, MJ_PIN_FRAME, TAIL_ARG(1));
}

uint32_t
_PyMethodTarget_EmitW0InlineEntry(_PyTraceCodegen *c, int needs_prologue)
{
    uint32_t off = c->len;
    endbr64(c);
    uint32_t after_endbr = c->len;
    if (needs_prologue) {
        emit_prologue_body(c);
    }
    /* Ensure >= 5 bytes after endbr64 before B0's label so diverting w0
     * (patching 5-byte jmp after endbr64) never overlaps B0. */
    uint32_t after = c->len - after_endbr;
    if (after == 0) {
        nop5(c);
    }
    else {
        while (after < 5) {
            nop1(c);
            after++;
        }
    }
    return off;
}

void
_PyMethodTarget_EmitSharedPrologue(_PyTraceCodegen *c, int label)
{
    _PyTraceCodegen_Bind(c, label);
    emit_prologue_body(c);
    /* jmp rax: enters L_body_w loaded by L_entry_w */
    jmp_reg(c, RAX);
}

void
_PyMethodTarget_EmitBodyGate(_PyTraceCodegen *c)
{
    nop5(c);
}

static void
emit_mj_epilogue(_PyTraceCodegen *c)
{
    if (c->frame_size == 0 && c->npushes == 0) {
        return;
    }
    cfi(c, _PyTRACE_CFI_REMEMBER, 0, 0);
    if (c->frame_size > 0) {
        alu_imm(c, 0, RSP, (int32_t)c->frame_size);
        cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0,
            (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * c->npushes));
    }
    uint32_t saved = mj_saved_registers();
    int i = c->npushes;
    for (int r = _PyTRACE_TARGET_NGPR - 1; r >= 0; r--) {
        if (saved & BIT(r)) {
            pop(c, r);
            i--;
            cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0,
                (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
        }
    }
}

static void
emit_mj_epilogue_cfi_restore(_PyTraceCodegen *c)
{
    if (c->frame_size == 0 && c->npushes == 0) {
        return;
    }
    cfi(c, _PyTRACE_CFI_RESTORE, 0, 0);
}

/* ---- Deferred cold closes ---------------------------------------------- */

static void
mj_save_caller_saved_at(_PyTraceCodegen *c, int32_t base_off, int restore)
{
    const _PyTraceRegFile *regs = _PyTraceTarget_Regs;
    const uint32_t *preserved = _PyTraceTarget_CAbi.preserved;
    int32_t off = base_off;
    for (int r = 0; r < regs[_PyTRACE_GPR].nregs; r++) {
        if (!(regs[_PyTRACE_GPR].allocatable & ~preserved[_PyTRACE_GPR] & BIT(r))) {
            continue;
        }
        if (restore) {
            load(c, r, RSP, NO_INDEX, 1, off, 8, 0);
        }
        else {
            store(c, r, RSP, NO_INDEX, 1, off, 8);
        }
        off += 8;
    }
    for (int x = 0; x < regs[_PyTRACE_FPR].nregs; x++) {
        if (!(regs[_PyTRACE_FPR].allocatable & ~preserved[_PyTRACE_FPR] & BIT(x))) {
            continue;
        }
        if (restore) {
            MOVSD_LOAD(c, x, RSP, off);
        }
        else {
            MOVSD_STORE(c, x, RSP, off);
        }
        off += 8;
    }
}

static void
emit_mj_cold_trampoline(_PyTraceCodegen *c, int label, uint32_t above,
                        uint32_t cold_frame, uint32_t cold_out,
                        uint32_t save_off, const void *helper)
{
    _PyTraceCodegen_Bind(c, label);
    cfi(c, _PyTRACE_CFI_REMEMBER, 0, 0);
    alu_imm(c, 5, RSP, (int32_t)cold_frame);
    cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, above + c->frame_size + cold_frame);
    store(c, R11, RSP, NO_INDEX, 1, (int32_t)cold_out, 8);
    mj_save_caller_saved_at(c, (int32_t)save_off, 0);
    _PyTraceCallArg args[2] = {
        value_arg(gpr_loc(MJ_PIN_TSTATE)),
        value_arg(gpr_loc(R10)),
    };
    _PyTraceCallLayout layout;
    if (_PyTraceCodegen_Call(c, helper, &MJ_DEALLOC_SIG, args, NULL, &layout) < 0) {
        return;
    }
    mj_save_caller_saved_at(c, (int32_t)save_off, 1);
    load(c, R11, RSP, NO_INDEX, 1, (int32_t)cold_out, 8, 0);
    alu_imm(c, 0, RSP, (int32_t)cold_frame);
    cfi(c, _PyTRACE_CFI_RESTORE, 0, 0);
    jmp_reg(c, R11);
}

void
_PyMethodTarget_EmitColdCloses(_PyTraceCodegen *c, const MJColdFlags *cf)
{
    if (c->ncolds == 0) {
        return;
    }
    const _PyTraceRegFile *regs = _PyTraceTarget_Regs;
    const uint32_t *preserved = _PyTraceTarget_CAbi.preserved;
    uint32_t ngpr = _Py_popcount32(regs[_PyTRACE_GPR].allocatable & ~preserved[_PyTRACE_GPR]);
    uint32_t nfpr = _Py_popcount32(regs[_PyTRACE_FPR].allocatable & ~preserved[_PyTRACE_FPR]);
    uint32_t cold_out = sig_out_bytes(&MJ_DEALLOC_SIG);
    assert(cold_out != UINT32_MAX);
    int single = (c->ncolds == 1);
    uint32_t ret_bytes = single ? 0 : 8;
    uint32_t save_off = cold_out + ret_bytes;
    uint32_t cold_raw = save_off + 8 * (ngpr + nfpr);
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    uint32_t rem = (above + c->frame_size) & 15u;
    uint32_t cold_frame = (uint32_t)_Py_SIZE_ROUND_UP(rem + cold_raw, 16) - rem;

    if (single) {
        const _PyTraceColdClose *cc = &c->colds[0];
        int nodrain = (cf->nodrain != NULL && 0 < cf->cap) ? cf->nodrain[0] : 0;
        const void *helper = nodrain
            ? (const void *)_PyMethodJit_DeallocNoDrain
            : (const void *)_PyMethodJit_DeallocAndDrain;
        assert(cc->exit < 0);
        _PyTraceCodegen_Bind(c, cc->label);
        cfi(c, _PyTRACE_CFI_REMEMBER, 0, 0);
        alu_imm(c, 5, RSP, (int32_t)cold_frame);
        cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, above + c->frame_size + cold_frame);
        mj_save_caller_saved_at(c, (int32_t)save_off, 0);
        _PyTraceCallArg args[2] = {
            value_arg(gpr_loc(MJ_PIN_TSTATE)),
            value_arg(gpr_loc(cc->reg)),
        };
        _PyTraceCallLayout layout;
        if (_PyTraceCodegen_Call(c, helper, &MJ_DEALLOC_SIG, args, NULL, &layout) < 0) {
            return;
        }
        mj_save_caller_saved_at(c, (int32_t)save_off, 1);
        alu_imm(c, 0, RSP, (int32_t)cold_frame);
        cfi(c, _PyTRACE_CFI_RESTORE, 0, 0);
        jmp(c, cc->back);
        return;
    }

    int shared_drain = -1;
    int shared_nodrain = -1;
    for (int i = 0; i < c->ncolds && !c->failed; i++) {
        const _PyTraceColdClose *cc = &c->colds[i];
        int nodrain = (cf->nodrain != NULL && i < cf->cap) ? cf->nodrain[i] : 0;
        int *target_lbl = nodrain ? &shared_nodrain : &shared_drain;
        if (*target_lbl < 0) {
            *target_lbl = _PyTraceCodegen_NewLabel(c);
        }
        assert(cc->exit < 0);
        _PyTraceCodegen_Bind(c, cc->label);
        mov_rr(c, R10, cc->reg);
        lea_rip_label(c, R11, cc->back);
        jmp(c, *target_lbl);
    }
    if (shared_drain >= 0 && !c->failed) {
        emit_mj_cold_trampoline(c, shared_drain, above, cold_frame, cold_out,
                                save_off, (const void *)_PyMethodJit_DeallocAndDrain);
    }
    if (shared_nodrain >= 0 && !c->failed) {
        emit_mj_cold_trampoline(c, shared_nodrain, above, cold_frame, cold_out,
                                save_off, (const void *)_PyMethodJit_DeallocNoDrain);
    }
}

/* ---- Direct dispatch and shared exit trampolines ----------------------- */

static void
emit_tramp_word(_PyTraceCodegen *c, int label, const void *target)
{
    static_assert(sizeof(_PyIRWord) == 8, "method-JIT tramp_word assumes 8-byte _PyIRWord");
    _PyTraceCodegen_Bind(c, label);
    mov_rr(c, TAIL_ARG(0), MJ_PIN_TSTATE);
    mov_rr(c, TAIL_ARG(1), MJ_PIN_FRAME);
    load(c, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
         (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    lea(c, TAIL_ARG(2), TAIL_ARG(2), R10, 8, 0);
    load(c, TAIL_ARG(3), TAIL_ARG(2), NO_INDEX, 1, 0, 8, 0);
    emit_mj_epilogue(c);
    jmp_abs(c, target);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_dispatch_body(_PyTraceCodegen *c)
{
    /* Precondition: TAIL_ARG(1) = target_frame, TAIL_ARG(2) = target_pc. */
    static_assert(sizeof(_PyIRWord) == sizeof(void *),
                  "method-JIT direct dispatch assumes sizeof(_PyIRWord) == sizeof(void *)");
    static_assert(sizeof(((_PyThreadStateImpl *)0)->jit_departing) == 1,
                  "method-JIT direct dispatch assumes jit_departing is 1 byte");
    static_assert(sizeof(((_PyCodeExec *)0)->nwords) == 4,
                  "method-JIT direct dispatch assumes _PyCodeExec.nwords is 4 bytes");
    mov_rr(c, TAIL_ARG(0), MJ_PIN_TSTATE);
    mov_word_idx(c, TAIL_ARG(3), 0);
    emit_mj_epilogue(c);

    /* Direct compiled-to-compiled dispatch fast path (mirrors
     * _PyEval_JitDispatch in Python/ceval_evaluator.h).  After epilogue,
     * CFA = rsp + 8, TAIL_ARG(0..3) = (tstate, frame, next_instr, 0), and
     * RAX, R10, R11 are free scratch registers in all Py_IR_TAIL_CC forms. */
    uint32_t slow_jumps[3];
    int nslow = 0;
    emit_dispatch_lltrace_guard(c, slow_jumps, &nslow);
    /* r10 = frame->ir_words */
    load(c, R10, TAIL_ARG(1), NO_INDEX, 1,
         (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    /* r11 = ((_PyCodeExec *)r10 - 1)->jit_entries */
    int32_t entries_disp =
        (int32_t)offsetof(_PyCodeExec, jit_entries) - (int32_t)sizeof(_PyCodeExec);
    load(c, R11, R10, NO_INDEX, 1, entries_disp, 8, 0);
    rr(c, 0x85, R11, R11);                  // test r11, r11
    slow_jumps[nslow++] = jcc_short_fwd(c, CC_E);
    /* rax = (uintptr_t)next_instr - (uintptr_t)ir_words (byte offset) */
    mov_rr(c, RAX, TAIL_ARG(2));
    rr(c, 0x29, R10, RAX);                  // sub rax, r10
    /* r10 = (uint64_t)((_PyCodeExec *)r10 - 1)->nwords * sizeof(_PyIRWord) */
    int32_t nwords_disp =
        (int32_t)offsetof(_PyCodeExec, nwords) - (int32_t)sizeof(_PyCodeExec);
    load(c, R10, R10, NO_INDEX, 1, nwords_disp, 4, 0);
    shift_imm(c, 4, R10, 3);                // shl r10, 3
    /* Single unsigned compare proves next_instr lies within [ir_words,
     * ir_words + nwords), which also guarantees !IR_IS_STATIC_WORD. */
    rr(c, 0x39, R10, RAX);                  // cmp rax, r10
    slow_jumps[nslow++] = jcc_short_fwd(c, CC_AE);
    /* IR_JIT_LEAVE(): ((_PyThreadStateImpl *)tstate)->jit_departing = 0 */
    store_imm32(c, 0, TAIL_ARG(0), NO_INDEX, 1,
                (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
    emit_dispatch_stats(c);
    /* Tail-call ir_entries[next_instr - ir_words] directly */
    load(c, RAX, R11, RAX, 1, 0, 8, 0);     // mov rax, [r11 + rax]
    jmp_reg(c, RAX);

    for (int i = 0; i < nslow; i++) {
        patch_short_fwd(c, slow_jumps[i]);
    }
    jmp_abs(c, (const void *)_PyEval_JitDispatch);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_dispatch(_PyTraceCodegen *c, int label)
{
    _PyTraceCodegen_Bind(c, label);
    emit_dispatch_body(c);
}

static void
emit_tramp_trace_hot(_PyTraceCodegen *c, int label)
{
    /* r10 = target word index, r11 = slot_ptr */
    _PyTraceCodegen_Bind(c, label);
    mov_rr(c, TAIL_ARG(0), MJ_PIN_TSTATE);
    mov_rr(c, TAIL_ARG(1), MJ_PIN_FRAME);
    load(c, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
         (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    lea(c, TAIL_ARG(2), TAIL_ARG(2), R10, 8, 0);
    mov_rr(c, TAIL_ARG(3), R11);
    emit_mj_epilogue(c);
    jmp_abs(c, (const void *)_PyEval_JitTraceHot);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_redirect(_PyTraceCodegen *c, int label)
{
    _PyTraceCodegen_Bind(c, label);
    mov_rr(c, TAIL_ARG(0), MJ_PIN_TSTATE);
    mov_rr(c, TAIL_ARG(1), MJ_PIN_FRAME);
    load(c, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
         (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    mov_word_idx(c, TAIL_ARG(3), 0);
    emit_mj_epilogue(c);
    jmp_abs(c, (const void *)_PyEval_JitInterpret);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_raise(_PyTraceCodegen *c, int label)
{
    /* r10 = origin_instr, r11 = exit_entry (uint32_t) */
    static_assert(sizeof(((_PyEvalActivation *)0)->exit_entry) == 4,
                  "_PyEvalActivation.exit_entry must be 4 bytes");
    _PyTraceCodegen_Bind(c, label);
    mov_rr(c, TAIL_ARG(0), MJ_PIN_TSTATE);
    mov_rr(c, TAIL_ARG(1), MJ_PIN_FRAME);
    load(c, RAX, TAIL_ARG(0), NO_INDEX, 1,
         (int32_t)offsetof(_PyThreadStateImpl, eval_activation), 8, 0);
    store(c, R10, RAX, NO_INDEX, 1,
          (int32_t)offsetof(_PyEvalActivation, exit_next), 8);
    store(c, R11, RAX, NO_INDEX, 1,
          (int32_t)offsetof(_PyEvalActivation, exit_entry), 4);
    mov_rr(c, TAIL_ARG(2), R10);
    mov_word_idx(c, TAIL_ARG(3), 0);
    emit_mj_epilogue(c);
    jmp_abs(c, (const void *)_PyEval_JitProcessError);
    emit_mj_epilogue_cfi_restore(c);
}

/* ---- Block terminators ------------------------------------------------- */

static void
emit_drain_check(_PyTraceCodegen *c)
{
    int skip = _PyTraceCodegen_NewLabel(c);
    test_mem64_imm32(c, MJ_PIN_TSTATE,
                     (int32_t)offsetof(PyThreadState, eval_breaker),
                     (int32_t)_PY_FINALIZERS_PENDING_BIT);
    jcc(c, CC_E, skip);
    _PyTraceCallArg arg = value_arg(gpr_loc(MJ_PIN_TSTATE));
    _PyTraceCallLayout layout;
    (void)_PyTraceCodegen_Call(c, (const void *)_PyMethodJit_DrainFinalizers,
                               &DRAIN_SIG, &arg, NULL, &layout);
    _PyTraceCodegen_Bind(c, skip);
}

static void
emit_cases_terminator(_PyTraceCodegen *c, const MJMethod *m, const MJBlock *b,
                      int32_t next_bid)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[b->call_op];
    const _PyTraceCSig *sig = &info->csig;
    int to_area = info->out == _PyTRACE_OUT_AREA;
    assert(sig->nargs == b->call_nargs + to_area && info->outcomes != NULL);

    _PyTraceCallArg args[_PyTRACE_MAX_C_ARGS];
    for (int i = 0; i < b->call_nargs; i++) {
        args[i] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, c->loc[b->call_args[i]], 0};
    }
    if (to_area) {
        args[b->call_nargs] = (_PyTraceCallArg){_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off};
    }

    _PyTraceLoc slot = {_PyTRACE_LOC_NONE, 0, 0};
    if (info->out == _PyTRACE_OUT_SLOT) {
        slot = c->loc[b->call_args[b->call_nargs - 1]];
        if (slot.where == _PyTRACE_LOC_GPR &&
            !(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & (1u << slot.reg))) {
            assert(info->area == 0);
            _PyTraceLoc kept = _PyTraceCodegen_AreaLoc(c, 0);
            _PyTraceTarget_Move(c, kept, slot, _PyTRACE_GPR);
            slot = kept;
        }
    }

    _PyTraceCodegen_EmitHonestyEnter(c, info);
    _PyTraceCallLayout layout;
    _PyTraceCallArg result = {_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off};
    if (_PyTraceCodegen_Call(c, info->call, sig, args, &result, &layout) < 0) {
        return;
    }
    _PyTraceCodegen_EmitHonestyLeave(c, info);

    _PyTraceLoc parts[_PyTRACE_NPARTS];
    for (int p = 0; p < _PyTRACE_NPARTS; p++) {
        parts[p] = (_PyTraceLoc){_PyTRACE_LOC_NONE, 0, 0};
    }
    for (int r = 0; r < 2 && r < layout.nresult && !layout.result_in_memory; r++) {
        parts[_PyTRACE_PART_R0 + r] = layout.result[r].at;
    }
    for (uint32_t w = 0; w < 3 && 8 * w < info->area; w++) {
        parts[_PyTRACE_PART_M0 + w] = _PyTraceCodegen_AreaLoc(c, (int)w);
    }
    parts[_PyTRACE_PART_SLOT] = slot;

    int case_lbl[MJ_MAX_CASES];
    for (int ci = 0; ci < b->ncases; ci++) {
        case_lbl[ci] = _PyTraceCodegen_NewLabel(c);
    }

    if (b->ncases > 1) {
        for (int ci = 0; ci < b->ncases; ci++) {
            const _PyTraceCOutcome *o = &info->outcomes[ci];
            if (ci == b->ncases - 1 || o->ntests == 0) {
                jmp(c, case_lbl[ci]);
                break;
            }
            if (o->ntests == 1) {
                _PyTraceTarget_Test(c, &o->tests[0], parts[o->tests[0].part],
                                    ci, 1, case_lbl[ci]);
            }
            else {
                int miss = _PyTraceCodegen_NewLabel(c);
                for (int t = 0; t < o->ntests; t++) {
                    _PyTraceTarget_Test(c, &o->tests[t], parts[o->tests[t].part],
                                        ci, 0, miss);
                }
                jmp(c, case_lbl[ci]);
                _PyTraceCodegen_Bind(c, miss);
            }
        }
    }

    for (int ci = 0; ci < b->ncases; ci++) {
        _PyTraceCodegen_Bind(c, case_lbl[ci]);
        const _PyTraceCOutcome *o = &info->outcomes[ci];
        if (b->payload_slot[ci] >= 0 && o->payload != _PyTRACE_PART_NONE) {
            assert(o->payload < _PyTRACE_NPARTS);
            int cls = info->cases[ci] == _PyTRACE_REP_F64 ? _PyTRACE_FPR : _PyTRACE_GPR;
            int32_t disp = (int32_t)(c->tpl_off + 8 * (uint32_t)b->payload_slot[ci]);
            if (cls == _PyTRACE_FPR) {
                _PyTraceTarget_MovePart(c, _PyTraceLoc_Reg(_PyTRACE_FPR, XMM_SCRATCH_A),
                                        parts[o->payload], _PyTRACE_FPR, o->width, o->is_signed);
                MOVSD_STORE(c, XMM_SCRATCH_A, RSP, disp);
            }
            else {
                _PyTraceTarget_MovePart(c, gpr_loc(R10), parts[o->payload],
                                        _PyTRACE_GPR, o->width, o->is_signed);
                store(c, R10, RSP, NO_INDEX, 1, disp, 8);
            }
        }
        if (b->second_slot[ci] >= 0) {
            _PyTraceTarget_Move(c, gpr_loc(R11), parts[_PyTRACE_PART_SLOT], _PyTRACE_GPR);
            load(c, R10, R11, NO_INDEX, 1, 0, 8, 0);
            int32_t disp = (int32_t)(c->tpl_off + 8 * (uint32_t)b->second_slot[ci]);
            store(c, R10, RSP, NO_INDEX, 1, disp, 8);
        }
        if (b->drain_after) {
            emit_drain_check(c);
        }
        int32_t tgt = b->succ[ci];
        if (!(ci == b->ncases - 1 && tgt == next_bid)) {
            jmp(c, m->blocks[tgt].label);
        }
    }
}

void
_PyMethodTarget_EmitTerminator(_PyTraceCodegen *c, const MJMethod *m,
                               const MJBlock *b, MJTrampolines *tramps,
                               int32_t next_bid, int inline_hot_dispatch,
                               MJSiteEmit *site_emits)
{
    switch (b->term) {
        case MJ_TERM_JUMP:
            if (b->succ[0] != next_bid) {
                jmp(c, m->blocks[b->succ[0]].label);
            }
            break;
        case MJ_TERM_BRANCH: {
            int32_t t_bid = b->succ[0];
            int32_t f_bid = b->succ[1];
            if (t_bid == f_bid) {
                c->fused_value = _PyTRACE_NO_REF;
                c->fuse_want = _PyTRACE_NO_REF;
                if (t_bid != next_bid) {
                    jmp(c, m->blocks[t_bid].label);
                }
            }
            else if (f_bid == next_bid) {
                _PyTraceTarget_BranchCond(c, b->cond, m->blocks[t_bid].label, 1);
            }
            else if (t_bid == next_bid) {
                _PyTraceTarget_BranchCond(c, b->cond, m->blocks[f_bid].label, 0);
            }
            else {
                _PyTraceTarget_BranchCond(c, b->cond, m->blocks[t_bid].label, 1);
                jmp(c, m->blocks[f_bid].label);
            }
            break;
        }
        case MJ_TERM_CASES:
            emit_cases_terminator(c, m, b, next_bid);
            break;
        case MJ_TERM_JUMP_WARM: {
            MJSiteEmit *se = &site_emits[b->site_idx];
            se->word = b->warm_word;
            se->target = b->warm_target;
            se->poll_lbl = _PyTraceCodegen_NewLabel(c);
            se->hot_lbl = _PyTraceCodegen_NewLabel(c);
            /* 1. Poll check directly on pinned tstate */
            test_mem64_imm32(c, MJ_PIN_TSTATE,
                             (int32_t)offsetof(PyThreadState, eval_breaker),
                             (int32_t)_PY_EVAL_EVENTS_MASK);
            jcc(c, CC_NE, se->poll_lbl);
            /* 2. 5-byte OSR gate (NOP5 until trace/test linked -> jmp L_osr_w).
             * Placed before the backedge counter so a linked or armed trace
             * enters directly without decrementing the counter or hitting
             * _PyEval_JitTraceHot (critical under PYTHON_TRACE=exits). */
            se->gate_off = c->len;
            nop5(c);
            /* 3. Backedge counter decrement */
            _PyTraceSlot *slot = m->unit->sites[b->site_idx].slot;
            mov_imm(c, R11, (int64_t)(uintptr_t)slot);
            inc_dec_mem(c, 1, R11, 0, 4);   // dec dword [r11]
            jcc(c, CC_E, se->hot_lbl);
            /* 4. Loop backedge jump */
            if (b->succ[0] != next_bid) {
                jmp(c, m->blocks[b->succ[0]].label);
            }
            break;
        }
        case MJ_TERM_TAKE_ARGS: {
            _PyTraceCallArg args[6] = {
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_VALUE, c->loc[b->helper_child], 0},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)&m->words[b->helper_word]},
                {_PyTRACE_SRC_VALUE, c->loc[b->helper_dst_off], 0},
                {_PyTRACE_SRC_VALUE, c->loc[b->helper_first], 0},
                {_PyTRACE_SRC_VALUE, c->loc[b->helper_count], 0},
            };
            _PyTraceCallLayout layout;
            (void)_PyTraceCodegen_Call(c, (const void *)_PyMethodJit_TakeCallArgs,
                                       &TAKE_ARGS_SIG, args, NULL, &layout);
            if (b->succ[0] != next_bid) {
                jmp(c, m->blocks[b->succ[0]].label);
            }
            break;
        }
        case MJ_TERM_SPEND_ARGS: {
            _PyTraceCallArg args[3] = {
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)&m->words[b->helper_word]},
                {_PyTRACE_SRC_IMM, {0}, b->helper_kept_slot},
            };
            _PyTraceCallLayout layout;
            (void)_PyTraceCodegen_Call(c, (const void *)_PyMethodJit_SpendArgs,
                                       &SPEND_ARGS_SIG, args, NULL, &layout);
            if (b->succ[0] != next_bid) {
                jmp(c, m->blocks[b->succ[0]].label);
            }
            break;
        }
        case MJ_TERM_EXIT_INTERPRET:
            mov_word_idx(c, R10, b->exit_word);
            tramps->used |= MJ_TRAMP_INTERPRET;
            jmp(c, tramps->tramp_interpret);
            break;
        case MJ_TERM_EXIT_MISS:
            mov_word_idx(c, R10, b->exit_word);
            tramps->used |= MJ_TRAMP_MISS;
            jmp(c, tramps->tramp_miss);
            break;
        case MJ_TERM_EXIT_RAISE:
            if (b->raise_use_frame_ip) {
                load(c, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                     (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
            }
            else {
                mov_imm(c, R10, (int64_t)(uintptr_t)&m->words[b->exit_word]);
            }
            mov_imm(c, R11, (int64_t)b->raise_entry);
            tramps->used |= MJ_TRAMP_RAISE;
            jmp(c, tramps->tramp_raise);
            break;
        case MJ_TERM_EXIT_REDIRECT:
            tramps->used |= MJ_TRAMP_REDIRECT;
            jmp(c, tramps->tramp_redirect);
            break;
        case MJ_TERM_EXIT_DISPATCH: {
            int t1 = TAIL_ARG(1);
            int t2 = TAIL_ARG(2);
            if (b->disp_pc == _PyTRACE_NO_REF) {
                _PyTraceTarget_Move(c, gpr_loc(t1), c->loc[b->disp_frame], _PyTRACE_GPR);
                load(c, t2, t1, NO_INDEX, 1,
                     (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
            }
            else {
                _PyTraceLoc lf = c->loc[b->disp_frame];
                _PyTraceLoc lp = c->loc[b->disp_pc];
                if (lp.where == _PyTRACE_LOC_GPR && lp.reg == t1) {
                    _PyTraceTarget_Move(c, gpr_loc(R11), lp, _PyTRACE_GPR);
                    _PyTraceTarget_Move(c, gpr_loc(t1), lf, _PyTRACE_GPR);
                    mov_rr(c, t2, R11);
                }
                else {
                    _PyTraceTarget_Move(c, gpr_loc(t1), lf, _PyTRACE_GPR);
                    _PyTraceTarget_Move(c, gpr_loc(t2), lp, _PyTRACE_GPR);
                }
            }
            if (!b->is_cold && inline_hot_dispatch) {
                emit_dispatch_body(c);
            }
            else {
                tramps->used |= MJ_TRAMP_DISPATCH;
                jmp(c, tramps->tramp_dispatch);
            }
            break;
        }
        case MJ_TERM_NONE:
            Py_UNREACHABLE();
    }
}

/* ---- Divert stubs, OSR site stubs, trampolines, external entries ------- */

uint32_t
_PyMethodTarget_EmitDivertStub(_PyTraceCodegen *c, uint32_t word,
                               MJTrampolines *tramps)
{
    uint32_t off = c->len;
    mov_word_idx(c, R10, word);
    tramps->used |= MJ_TRAMP_DIVERTED;
    jmp(c, tramps->tramp_diverted);
    return off;
}

void
_PyMethodTarget_EmitOsrSiteStubs(_PyTraceCodegen *c, const MJMethod *m,
                                 uint32_t site_idx, MJSiteEmit *se,
                                 MJTrampolines *tramps)
{
    /* Poll slow path: run Jump.Warm in evaluator */
    _PyTraceCodegen_Bind(c, se->poll_lbl);
    mov_word_idx(c, R10, se->word);
    tramps->used |= MJ_TRAMP_INTERPRET;
    jmp(c, tramps->tramp_interpret);
    /* TraceHot slow path */
    _PyTraceCodegen_Bind(c, se->hot_lbl);
    mov_word_idx(c, R10, se->target);
    mov_imm(c, R11, (int64_t)(uintptr_t)m->unit->sites[site_idx].slot);
    tramps->used |= MJ_TRAMP_TRACE_HOT;
    jmp(c, tramps->tramp_trace_hot);
    /* OSR trampoline: pop method-JIT frame and jump via patchable rel32 */
    se->tramp_off = c->len;
    mov_rr(c, TAIL_ARG(0), MJ_PIN_TSTATE);
    mov_rr(c, TAIL_ARG(1), MJ_PIN_FRAME);
    mov_imm(c, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
    mov_word_idx(c, TAIL_ARG(3), 0);
    emit_mj_epilogue(c);
    se->jump_off = jmp_abs_site(c, (const void *)_PyEval_JitDispatch);
    emit_mj_epilogue_cfi_restore(c);
}

void
_PyMethodTarget_EmitTrampolines(_PyTraceCodegen *c, const MJTrampolines *tramps)
{
    if (tramps->used & MJ_TRAMP_INTERPRET) {
        emit_tramp_word(c, tramps->tramp_interpret, (const void *)_PyEval_JitInterpret);
    }
    if (tramps->used & MJ_TRAMP_DIVERTED) {
        emit_tramp_word(c, tramps->tramp_diverted, (const void *)_PyEval_JitDiverted);
    }
    if (tramps->used & MJ_TRAMP_MISS) {
        emit_tramp_word(c, tramps->tramp_miss, (const void *)_PyEval_JitMiss);
    }
    if (tramps->used & MJ_TRAMP_DISPATCH) {
        emit_tramp_dispatch(c, tramps->tramp_dispatch);
    }
    if (tramps->used & MJ_TRAMP_TRACE_HOT) {
        emit_tramp_trace_hot(c, tramps->tramp_trace_hot);
    }
    if (tramps->used & MJ_TRAMP_REDIRECT) {
        emit_tramp_redirect(c, tramps->tramp_redirect);
    }
    if (tramps->used & MJ_TRAMP_RAISE) {
        emit_tramp_raise(c, tramps->tramp_raise);
    }
}

void
_PyMethodTarget_EmitExternalEntries(_PyTraceCodegen *c, const MJMethod *m,
                                    const MJTrampolines *tramps,
                                    int needs_prologue, int w0_inline,
                                    int inline_rest_prologues, uint32_t above,
                                    uint32_t *entry_off)
{
    /* Restore CIE initial rule: CFA = rsp + 8, rip at CFA - 8, no saved regs. */
    if (needs_prologue) {
        cfi(c, _PyTRACE_CFI_RESTORE, 0, 0);
        if (w0_inline && !inline_rest_prologues) {
            _PyMethodTarget_EmitSharedPrologue(c, tramps->shared_prologue);
            cfi(c, _PyTRACE_CFI_RESTORE, 0, 0);
        }
    }
    uint32_t interpret_stub_off = UINT32_MAX;
    for (uint32_t w = 0; w < m->nwords && !c->failed; w++) {
        if (w == 0 && w0_inline) {
            continue;
        }
        if (!m->winfo[w].is_head) {
            continue;
        }
        if (!m->winfo[w].lowered) {
            if (interpret_stub_off == UINT32_MAX) {
                interpret_stub_off = c->len;
                endbr64(c);
                jmp_abs(c, (const void *)_PyEval_JitInterpret);
            }
            entry_off[w] = interpret_stub_off;
            continue;
        }
        entry_off[w] = c->len;
        endbr64(c);
        if (!needs_prologue) {
            jmp(c, m->blocks[m->winfo[w].entry_block].label);
        }
        else if (inline_rest_prologues) {
            if (c->frame_size > 0) {
                cfi(c, _PyTRACE_CFI_REMEMBER, 0, 0);
                alu_imm(c, 5, RSP, (int32_t)c->frame_size);
                cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, above + c->frame_size);
            }
            mov_rr(c, MJ_PIN_TSTATE, TAIL_ARG(0));
            mov_rr(c, MJ_PIN_FRAME, TAIL_ARG(1));
            jmp(c, m->blocks[m->winfo[w].entry_block].label);
            if (c->frame_size > 0) {
                cfi(c, _PyTRACE_CFI_RESTORE, 0, 0);
            }
        }
        else {
            lea_rip_label(c, RAX, m->blocks[m->winfo[w].entry_block].label);
            jmp(c, tramps->shared_prologue);
        }
    }
}

#endif  /* _PY_JIT_SUPPORTED */
