/* Thin x86-64 code generation adapter for the flat-CFG SSA method JIT
 * (Python/method_x64.c).
 *
 * Implements the Method-specific _PyMethodTarget_* hooks declared in
 * Python/method_jit_internal.h: entry/body gates, direct compiled dispatch,
 * OSR backedge gates & trampolines, deferred cold-close trampolines,
 * exit trampolines, and external entry stubs.  Shared x64 prologue/epilogue,
 * CFI, caller-saved spill/restore, and runtime patching live in
 * Python/jit_x64_masm.c; typed encoding lives in Python/jit_x64_asm.h;
 * generic CFG & CASES terminator lowering live in Python/method_codegen.c. */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK, _PyEvalActivation
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_interpframe.h"
#include "pycore_tstate.h"
#include "pycore_trace.h"
#include "pycore_trace_target.h"
#include "pycore_trace_views.h"

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"
#include "jit_x64_masm.h"
#include "method_jit_internal.h"

#define TAIL_ARG(i) (_PyTraceTarget_TailAbi.args[_PyTRACE_GPR][i])

/* Single-sourced pinned GPRs (matching _PyJitTarget_PinnedThreadReg/FrameReg). */
#define MJ_PIN_TSTATE X64_PIN_TSTATE
#define MJ_PIN_FRAME  X64_PIN_FRAME

/* C signatures for method-JIT runtime helpers */
static const _PyTraceCSig DRAIN_SIG = {
    1, 0, {{0}}, {_PyTRACE_CS_PTR}
};
static const _PyTraceCSig MJ_DEALLOC_SIG = {
    2, 0, {{0}}, {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR}
};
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

int
_PyMethodTarget_NeedsSharedPrologue(const _PyTraceCodegen *c)
{
    return c->frame_size != 0 || c->npushes != 0 ||
           TAIL_ARG(0) != MJ_PIN_TSTATE || TAIL_ARG(1) != MJ_PIN_FRAME;
}

int
_PyMethodTarget_CanInlineRestPrologues(const _PyTraceCodegen *c, uint32_t above)
{
    return c->npushes == 0 && above + c->frame_size <= X64_STACK_PROBE_PAGE;
}

/* ---- Build-mode helpers (stats, debug lltrace) ------------------------- */

static inline void
emit_dispatch_stats(_PyTraceCodegen *c)
{
#ifdef Py_STATS
    static_assert(sizeof(((PyInterpreterState *)0)->ceval.jit_switches) == 8,
                  "method-JIT direct dispatch assumes jit_switches is 8 bytes");
    x64_load(&c->a, R10, TAIL_ARG(0), NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    x64_inc_mem64(&c->a, R10,
                  (int32_t)offsetof(PyInterpreterState, ceval.jit_switches));
#else
    (void)c;
#endif
}

static inline void
emit_dispatch_lltrace_guard(_PyTraceCodegen *c, uint32_t *slow_jumps, int *nslow)
{
#ifdef Py_DEBUG
    static_assert(sizeof(((_PyInterpreterFrame *)0)->lltrace) == 1,
                  "method-JIT lltrace guard assumes 1-byte lltrace field");
    x64_test_mem8_imm(&c->a, TAIL_ARG(1),
                      (int32_t)offsetof(_PyInterpreterFrame, lltrace), 0xFF);
    slow_jumps[(*nslow)++] = x64_jcc_short_fwd(&c->a, CC_NE);
#else
    (void)c;
    (void)slow_jumps;
    (void)nslow;
#endif
}

static void
mov_word_idx(_PyJitAsm *a, int dst, uint32_t w)
{
    if (w == 0) {
        x64_xor_rr32(a, dst, dst);
    }
    else {
        x64_mov_imm(a, dst, (int64_t)w);
    }
}

/* ---- Method prologue, gates, template slot store & drain check --------- */

static void
emit_prologue_body(_PyTraceCodegen *c)
{
    /* RBP stays reserved to keep the caller's frame-pointer chain intact. */
    assert(!(_PyTraceTarget_Regs[_PyTRACE_GPR].allocatable & BIT(RBP)));
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(MJ_PIN_TSTATE));
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(MJ_PIN_FRAME));
    _PyJitX64_EmitPrologue(&c->a, &_PyTraceTarget_TailAbi, c->frame_size,
                           c->npushes, 1, 0);
    x64_mov_rr(&c->a, MJ_PIN_TSTATE, TAIL_ARG(0));
    x64_mov_rr(&c->a, MJ_PIN_FRAME, TAIL_ARG(1));
}

static inline void
emit_mj_epilogue(_PyTraceCodegen *c)
{
    _PyJitX64_EmitEpilogue(&c->a, &_PyTraceTarget_TailAbi, c->frame_size,
                           c->npushes, 0);
}

static inline void
emit_mj_epilogue_cfi_restore(_PyTraceCodegen *c)
{
    _PyJitX64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes, 0);
}

uint32_t
_PyMethodTarget_EmitW0InlineEntry(_PyTraceCodegen *c, int needs_prologue)
{
    uint32_t off = c->a.len;
    x64_endbr64(&c->a);
    uint32_t after_endbr = c->a.len;
    if (needs_prologue) {
        emit_prologue_body(c);
    }
    /* Ensure >= 5 bytes after endbr64 before B0's label so diverting w0
     * (patching 5-byte jmp after endbr64) never overlaps B0. */
    uint32_t after = c->a.len - after_endbr;
    if (after == 0) {
        x64_nop5(&c->a);
    }
    else {
        while (after < X64_NOP5_SIZE) {
            x64_nop1(&c->a);
            after++;
        }
    }
    return off;
}

void
_PyMethodTarget_EmitSharedPrologue(_PyTraceCodegen *c, int label)
{
    _PyJitAsm_Bind(&c->a, label);
    emit_prologue_body(c);
    /* jmp rax: enters L_body_w loaded by L_entry_w */
    x64_jmp_reg(&c->a, RAX);
}

void
_PyMethodTarget_EmitBodyGate(_PyTraceCodegen *c)
{
    x64_nop5(&c->a);
}

void
_PyMethodTarget_StoreTplSlot(_PyTraceCodegen *c, int16_t slot, _PyTraceLoc src,
                             int cls, int width, int is_signed, int deref)
{
    int32_t disp = (int32_t)(c->tpl_off + 8 * (uint32_t)slot);
    if (deref) {
        _PyTraceTarget_Move(c, gpr_loc(R11), src, _PyTRACE_GPR);
        x64_load(&c->a, R10, R11, NO_INDEX, 1, 0, 8, 0);
        x64_store(&c->a, R10, RSP, NO_INDEX, 1, disp, 8);
        return;
    }
    if (cls == _PyTRACE_FPR) {
        _PyTraceTarget_MovePart(c, _PyTraceLoc_Reg(_PyTRACE_FPR, XMM_SCRATCH_A),
                                src, _PyTRACE_FPR, width, is_signed);
        x64_movsd_store(&c->a, XMM_SCRATCH_A, RSP, disp);
    }
    else {
        _PyTraceTarget_MovePart(c, gpr_loc(R10), src, _PyTRACE_GPR, width, is_signed);
        x64_store(&c->a, R10, RSP, NO_INDEX, 1, disp, 8);
    }
}

void
_PyMethodTarget_EmitDrainCheck(_PyTraceCodegen *c)
{
    int skip = _PyJitAsm_Label(&c->a);
    x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                         (int32_t)offsetof(PyThreadState, eval_breaker),
                         (int32_t)_PY_FINALIZERS_PENDING_BIT);
    x64_jcc(&c->a, CC_E, skip);
    _PyTraceCallArg arg = value_arg(gpr_loc(MJ_PIN_TSTATE));
    _PyTraceCallLayout layout;
    (void)_PyTraceCodegen_Call(c, (const void *)_PyMethodJit_DrainFinalizers,
                               &DRAIN_SIG, &arg, NULL, &layout);
    _PyJitAsm_Bind(&c->a, skip);
}

/* ---- Deferred cold closes ---------------------------------------------- */

static void
emit_mj_cold_trampoline(_PyTraceCodegen *c, int label, uint32_t above,
                        uint32_t cold_frame, uint32_t cold_out,
                        uint32_t save_off, const void *helper)
{
    _PyJitAsm_Bind(&c->a, label);
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    x64_sub_imm(&c->a, RSP, (int32_t)cold_frame);
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size + cold_frame);
    x64_store(&c->a, R11, RSP, NO_INDEX, 1, (int32_t)cold_out, 8);
    _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)save_off, 0);
    _PyTraceCallArg args[2] = {
        value_arg(gpr_loc(MJ_PIN_TSTATE)),
        value_arg(gpr_loc(R10)),
    };
    _PyTraceCallLayout layout;
    if (_PyTraceCodegen_Call(c, helper, &MJ_DEALLOC_SIG, args, NULL, &layout) < 0) {
        return;
    }
    _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)save_off, 1);
    x64_load(&c->a, R11, RSP, NO_INDEX, 1, (int32_t)cold_out, 8, 0);
    x64_add_imm(&c->a, RSP, (int32_t)cold_frame);
    x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    x64_jmp_reg(&c->a, R11);
}

void
_PyMethodTarget_EmitColdCloses(_PyTraceCodegen *c)
{
    if (c->ncolds == 0) {
        return;
    }
    uint32_t cold_out = sig_out_bytes(&MJ_DEALLOC_SIG);
    assert(cold_out != UINT32_MAX);
    int single = (c->ncolds == 1);
    uint32_t ret_bytes = single ? 0 : 8;
    uint32_t save_off = cold_out + ret_bytes;
    uint32_t cold_raw = save_off + _PyJitX64_CallerSavedBytes();
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    uint32_t rem = (above + c->frame_size) & 15u;
    uint32_t cold_frame = (uint32_t)_Py_SIZE_ROUND_UP(rem + cold_raw, 16) - rem;

    if (single) {
        const _PyTraceColdClose *cc = &c->colds[0];
        const void *helper = cc->nodrain
            ? (const void *)_PyMethodJit_DeallocNoDrain
            : (const void *)_PyMethodJit_DeallocAndDrain;
        assert(cc->exit < 0);
        _PyJitAsm_Bind(&c->a, cc->label);
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_sub_imm(&c->a, RSP, (int32_t)cold_frame);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size + cold_frame);
        _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)save_off, 0);
        _PyTraceCallArg args[2] = {
            value_arg(gpr_loc(MJ_PIN_TSTATE)),
            value_arg(gpr_loc(cc->reg)),
        };
        _PyTraceCallLayout layout;
        if (_PyTraceCodegen_Call(c, helper, &MJ_DEALLOC_SIG, args, NULL, &layout) < 0) {
            return;
        }
        _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)save_off, 1);
        x64_add_imm(&c->a, RSP, (int32_t)cold_frame);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        x64_jmp(&c->a, cc->back);
        return;
    }

    int shared_drain = -1;
    int shared_nodrain = -1;
    for (int i = 0; i < c->ncolds && !c->a.failed; i++) {
        const _PyTraceColdClose *cc = &c->colds[i];
        int *target_lbl = cc->nodrain ? &shared_nodrain : &shared_drain;
        if (*target_lbl < 0) {
            *target_lbl = _PyJitAsm_Label(&c->a);
        }
        assert(cc->exit < 0);
        _PyJitAsm_Bind(&c->a, cc->label);
        x64_mov_rr(&c->a, R10, cc->reg);
        x64_lea_rip_label(&c->a, R11, cc->back);
        x64_jmp(&c->a, *target_lbl);
    }
    if (shared_drain >= 0 && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_drain, above, cold_frame, cold_out,
                                save_off, (const void *)_PyMethodJit_DeallocAndDrain);
    }
    if (shared_nodrain >= 0 && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_nodrain, above, cold_frame, cold_out,
                                save_off, (const void *)_PyMethodJit_DeallocNoDrain);
    }
}

/* ---- Direct dispatch and shared exit trampolines ----------------------- */

static void
emit_tramp_word(_PyTraceCodegen *c, int label, const void *target)
{
    static_assert(sizeof(_PyIRWord) == 8, "method-JIT tramp_word assumes 8-byte _PyIRWord");
    _PyJitAsm_Bind(&c->a, label);
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    x64_lea(&c->a, TAIL_ARG(2), TAIL_ARG(2), R10, 8, 0);
    x64_load(&c->a, TAIL_ARG(3), TAIL_ARG(2), NO_INDEX, 1, 0, 8, 0);
    emit_mj_epilogue(c);
    x64_jmp_abs(&c->a, target);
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
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c);

    /* Direct compiled-to-compiled dispatch fast path (mirrors
     * _PyEval_JitDispatch in Python/ceval_evaluator.h).  After epilogue,
     * CFA = rsp + 8, TAIL_ARG(0..3) = (tstate, frame, next_instr, 0), and
     * RAX, R10, R11 are free scratch registers in all Py_IR_TAIL_CC forms. */
    uint32_t slow_jumps[3];
    int nslow = 0;
    emit_dispatch_lltrace_guard(c, slow_jumps, &nslow);
    /* r10 = frame->ir_words */
    x64_load(&c->a, R10, TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    /* r11 = ((_PyCodeExec *)r10 - 1)->jit_entries */
    int32_t entries_disp =
        (int32_t)offsetof(_PyCodeExec, jit_entries) - (int32_t)sizeof(_PyCodeExec);
    x64_load(&c->a, R11, R10, NO_INDEX, 1, entries_disp, 8, 0);
    x64_test_rr(&c->a, R11, R11);
    slow_jumps[nslow++] = x64_jcc_short_fwd(&c->a, CC_E);
    /* rax = (uintptr_t)next_instr - (uintptr_t)ir_words (byte offset) */
    x64_mov_rr(&c->a, RAX, TAIL_ARG(2));
    x64_sub_rr(&c->a, RAX, R10);
    /* r10 = (uint64_t)((_PyCodeExec *)r10 - 1)->nwords * sizeof(_PyIRWord) */
    int32_t nwords_disp =
        (int32_t)offsetof(_PyCodeExec, nwords) - (int32_t)sizeof(_PyCodeExec);
    x64_load(&c->a, R10, R10, NO_INDEX, 1, nwords_disp, 4, 0);
    x64_shl_imm(&c->a, R10, 3);
    /* Single unsigned compare proves next_instr lies within [ir_words,
     * ir_words + nwords), which also guarantees !IR_IS_STATIC_WORD. */
    x64_cmp_rr(&c->a, RAX, R10);
    slow_jumps[nslow++] = x64_jcc_short_fwd(&c->a, CC_AE);
    /* IR_JIT_LEAVE(): ((_PyThreadStateImpl *)tstate)->jit_departing = 0 */
    x64_store_imm32(&c->a, 0, TAIL_ARG(0), NO_INDEX, 1,
                    (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
    emit_dispatch_stats(c);
    /* Tail-call ir_entries[next_instr - ir_words] directly */
    x64_load(&c->a, RAX, R11, RAX, 1, 0, 8, 0);
    x64_jmp_reg(&c->a, RAX);

    for (int i = 0; i < nslow; i++) {
        x64_patch_short_fwd(&c->a, slow_jumps[i]);
    }
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitDispatch);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_dispatch(_PyTraceCodegen *c, int label)
{
    _PyJitAsm_Bind(&c->a, label);
    emit_dispatch_body(c);
}

static void
emit_tramp_trace_hot(_PyTraceCodegen *c, int label)
{
    /* r10 = target word index, r11 = slot_ptr */
    _PyJitAsm_Bind(&c->a, label);
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    x64_lea(&c->a, TAIL_ARG(2), TAIL_ARG(2), R10, 8, 0);
    x64_mov_rr(&c->a, TAIL_ARG(3), R11);
    emit_mj_epilogue(c);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitTraceHot);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_redirect(_PyTraceCodegen *c, int label)
{
    _PyJitAsm_Bind(&c->a, label);
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_raise(_PyTraceCodegen *c, int label)
{
    /* r10 = origin_instr, r11 = exit_entry (uint32_t) */
    static_assert(sizeof(((_PyEvalActivation *)0)->exit_entry) == 4,
                  "_PyEvalActivation.exit_entry must be 4 bytes");
    _PyJitAsm_Bind(&c->a, label);
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_load(&c->a, RAX, TAIL_ARG(0), NO_INDEX, 1,
             (int32_t)offsetof(_PyThreadStateImpl, eval_activation), 8, 0);
    x64_store(&c->a, R10, RAX, NO_INDEX, 1,
              (int32_t)offsetof(_PyEvalActivation, exit_next), 8);
    x64_store(&c->a, R11, RAX, NO_INDEX, 1,
              (int32_t)offsetof(_PyEvalActivation, exit_entry), 4);
    x64_mov_rr(&c->a, TAIL_ARG(2), R10);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitProcessError);
    emit_mj_epilogue_cfi_restore(c);
}

/* ---- Target-specific block terminators --------------------------------- */

void
_PyMethodTarget_EmitTerminator(_PyTraceCodegen *c, const MJMethod *m,
                               const MJBlock *b, MJTrampolines *tramps,
                               int32_t next_bid, int inline_hot_dispatch,
                               MJSiteEmit *site_emits)
{
    switch (b->term) {
        case MJ_TERM_JUMP_WARM: {
            MJSiteEmit *se = &site_emits[b->site_idx];
            se->word = b->warm_word;
            se->target = b->warm_target;
            se->poll_lbl = _PyJitAsm_Label(&c->a);
            se->hot_lbl = _PyJitAsm_Label(&c->a);
            /* 1. Poll check directly on pinned tstate */
            x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                                 (int32_t)offsetof(PyThreadState, eval_breaker),
                                 (int32_t)_PY_EVAL_EVENTS_MASK);
            x64_jcc(&c->a, CC_NE, se->poll_lbl);
            /* 2. 5-byte OSR gate (NOP5 until trace/test linked -> jmp L_osr_w).
             * Placed before the backedge counter so a linked or armed trace
             * enters directly without decrementing the counter or hitting
             * _PyEval_JitTraceHot (critical under PYTHON_TRACE=exits). */
            se->gate_off = c->a.len;
            x64_nop5(&c->a);
            /* 3. Backedge counter decrement */
            _PyTraceSlot *slot = m->unit->sites[b->site_idx].slot;
            x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)slot);
            x64_dec_mem32(&c->a, R11, 0);
            x64_jcc(&c->a, CC_E, se->hot_lbl);
            /* 4. Loop backedge jump */
            if (b->succ[0] != next_bid) {
                x64_jmp(&c->a, m->blocks[b->succ[0]].label);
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
                x64_jmp(&c->a, m->blocks[b->succ[0]].label);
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
                x64_jmp(&c->a, m->blocks[b->succ[0]].label);
            }
            break;
        }
        case MJ_TERM_EXIT_INTERPRET:
            mov_word_idx(&c->a, R10, b->exit_word);
            tramps->used |= MJ_TRAMP_INTERPRET;
            x64_jmp(&c->a, tramps->tramp_interpret);
            break;
        case MJ_TERM_EXIT_MISS:
            mov_word_idx(&c->a, R10, b->exit_word);
            tramps->used |= MJ_TRAMP_MISS;
            x64_jmp(&c->a, tramps->tramp_miss);
            break;
        case MJ_TERM_EXIT_RAISE:
            if (b->raise_use_frame_ip) {
                x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
            }
            else {
                x64_mov_imm(&c->a, R10, (int64_t)(uintptr_t)&m->words[b->exit_word]);
            }
            x64_mov_imm(&c->a, R11, (int64_t)b->raise_entry);
            tramps->used |= MJ_TRAMP_RAISE;
            x64_jmp(&c->a, tramps->tramp_raise);
            break;
        case MJ_TERM_EXIT_REDIRECT:
            tramps->used |= MJ_TRAMP_REDIRECT;
            x64_jmp(&c->a, tramps->tramp_redirect);
            break;
        case MJ_TERM_EXIT_DISPATCH: {
            int t1 = TAIL_ARG(1);
            int t2 = TAIL_ARG(2);
            if (b->disp_pc == _PyTRACE_NO_REF) {
                _PyTraceTarget_Move(c, gpr_loc(t1), c->loc[b->disp_frame], _PyTRACE_GPR);
                x64_load(&c->a, t2, t1, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
            }
            else {
                _PyTraceLoc lf = c->loc[b->disp_frame];
                _PyTraceLoc lp = c->loc[b->disp_pc];
                if (lp.where == _PyTRACE_LOC_GPR && lp.reg == t1) {
                    _PyTraceTarget_Move(c, gpr_loc(R11), lp, _PyTRACE_GPR);
                    _PyTraceTarget_Move(c, gpr_loc(t1), lf, _PyTRACE_GPR);
                    x64_mov_rr(&c->a, t2, R11);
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
                x64_jmp(&c->a, tramps->tramp_dispatch);
            }
            break;
        }
        default:
            Py_UNREACHABLE();
    }
}

/* ---- Divert stubs, OSR site stubs, trampolines, external entries ------- */

uint32_t
_PyMethodTarget_EmitDivertStub(_PyTraceCodegen *c, uint32_t word,
                               MJTrampolines *tramps)
{
    uint32_t off = c->a.len;
    mov_word_idx(&c->a, R10, word);
    tramps->used |= MJ_TRAMP_DIVERTED;
    x64_jmp(&c->a, tramps->tramp_diverted);
    return off;
}

void
_PyMethodTarget_EmitOsrSiteStubs(_PyTraceCodegen *c, const MJMethod *m,
                                 uint32_t site_idx, MJSiteEmit *se,
                                 MJTrampolines *tramps)
{
    /* Poll slow path: run Jump.Warm in evaluator */
    _PyJitAsm_Bind(&c->a, se->poll_lbl);
    mov_word_idx(&c->a, R10, se->word);
    tramps->used |= MJ_TRAMP_INTERPRET;
    x64_jmp(&c->a, tramps->tramp_interpret);
    /* TraceHot slow path */
    _PyJitAsm_Bind(&c->a, se->hot_lbl);
    mov_word_idx(&c->a, R10, se->target);
    x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)m->unit->sites[site_idx].slot);
    tramps->used |= MJ_TRAMP_TRACE_HOT;
    x64_jmp(&c->a, tramps->tramp_trace_hot);
    /* OSR trampoline: pop method-JIT frame and jump via patchable rel32 */
    se->tramp_off = c->a.len;
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_mov_imm(&c->a, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c);
    se->jump_off = x64_jmp_abs_site(&c->a, (const void *)_PyEval_JitDispatch);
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
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        if (w0_inline && !inline_rest_prologues) {
            _PyMethodTarget_EmitSharedPrologue(c, tramps->shared_prologue);
            x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        }
    }
    uint32_t interpret_stub_off = UINT32_MAX;
    for (uint32_t w = 0; w < m->nwords && !c->a.failed; w++) {
        if (w == 0 && w0_inline) {
            continue;
        }
        if (!m->winfo[w].is_head) {
            continue;
        }
        if (!m->winfo[w].lowered) {
            if (interpret_stub_off == UINT32_MAX) {
                interpret_stub_off = c->a.len;
                x64_endbr64(&c->a);
                x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);
            }
            entry_off[w] = interpret_stub_off;
            continue;
        }
        if (m->winfo[w].entry_block < 0) {
            /* Merged EBB interior word: dedicated divertable stub directly
             * to _PyEval_JitInterpret (never shares interpret_stub_off since
             * _PyMethodJit_DivertWord patches entries[w] in place). */
            entry_off[w] = c->a.len;
            x64_endbr64(&c->a);
            x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);
            continue;
        }
        entry_off[w] = c->a.len;
        x64_endbr64(&c->a);
        if (!needs_prologue) {
            x64_jmp(&c->a, m->blocks[m->winfo[w].entry_block].label);
        }
        else if (inline_rest_prologues) {
            if (c->frame_size > 0) {
                x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
                x64_sub_imm(&c->a, RSP, (int32_t)c->frame_size);
                x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size);
            }
            x64_mov_rr(&c->a, MJ_PIN_TSTATE, TAIL_ARG(0));
            x64_mov_rr(&c->a, MJ_PIN_FRAME, TAIL_ARG(1));
            x64_jmp(&c->a, m->blocks[m->winfo[w].entry_block].label);
            if (c->frame_size > 0) {
                x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
            }
        }
        else {
            x64_lea_rip_label(&c->a, RAX, m->blocks[m->winfo[w].entry_block].label);
            x64_jmp(&c->a, tramps->shared_prologue);
        }
    }
}

#endif  /* _PY_JIT_SUPPORTED */
