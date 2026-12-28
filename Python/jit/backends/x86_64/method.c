/*
 * x86-64 implementation of the Method-JIT target emission contract defined in
 * jit_method_target.h: word entries, body gates, fast/leaf entries, OSR stubs,
 * terminators, and shared exit trampolines built over asm.h and masm.h.
 *
 * Generated method code maintains 16-byte RSP alignment at every C call, keeps
 * tstate/frame pinned in R12/R13, and emits matching DWARF CFI rows for every
 * prologue/epilogue path. Target-neutral CFG lowering lives in method/codegen.c
 * and shared x86-64 prologue/patching primitives live in masm.c.
 */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK, _PyEvalActivation
#include "pycore_ceval_jit.h"       // _PyEval_Jit*, _PyEval_EnterObserving
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_interpframe.h"
#include "pycore_jit_trace.h"       // _PyTrace_Hot, _PyTRACE_RESUME, _PyTRACE_ENTRY_OFFSET
#include "pycore_tstate.h"
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_method_target.h"
#include "jit_osr.h"
#include "jit_target.h"

#ifdef _PY_JIT_SUPPORTED

#include "masm.h"

#define TAIL_ARG(i) (_PyJitTarget_TailAbi.args[_PyJIT_GPR][i])

/* Single-sourced pinned GPRs (matching _PyJitTarget_PinnedThreadReg/FrameReg). */
#define MJ_PIN_TSTATE X64_PIN_TSTATE
#define MJ_PIN_FRAME  X64_PIN_FRAME

int
_PyMethodTarget_PinLocalReg(int pin_idx)
{
    static const int regs[MJ_MAX_PINNED_LOCALS] = { R15, R14, RBX };
    if (pin_idx < 0 || pin_idx >= MJ_MAX_PINNED_LOCALS) {
        return -1;
    }
    assert(_PyJitTarget_CAbi.preserved[_PyJIT_GPR] & BIT(regs[pin_idx]));
    assert(_PyJitTarget_Regs[_PyJIT_GPR].allocatable & BIT(regs[pin_idx]));
    return regs[pin_idx];
}

int
_PyMethodTarget_PinOwnedMaskReg(int pin_idx)
{
    return _PyMethodTarget_PinLocalReg(pin_idx);
}

void
_PyMethodTarget_ReloadPinnedLocals(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    for (int i = 0; i < m->npinned_locals; i++) {
        int32_t disp = (int32_t)offsetof(_PyInterpreterFrame, slots) +
                       8 * (int32_t)m->pinned_slot[i];
        x64_load(&c->a, m->pinned_reg[i], MJ_PIN_FRAME, NO_INDEX, 1, disp, 8, 0);
    }
}

/* Sentinel back_lbl tags in MJTrampolines.drain_stubs for shared cold stubs. */
#define MJ_DRAIN_STUB_RET_BAIL      (-1)
#define MJ_DRAIN_STUB_DELIVER       (-2)
#define MJ_DRAIN_STUB_RELOAD_PINNED (-3)

void
_PyMethodTarget_ReloadPinnedLocalsIfDisturbed(_PyJitCodegen *c,
                                              const _PyJitMethodEmit *m,
                                              MJTrampolines *tramps,
                                              int is_cold)
{
    if (m->npinned_locals == 0) {
        return;
    }
    static_assert(sizeof(((_PyInterpreterFrame *)0)->flags) == 1,
                  "disturbed check assumes 1-byte flags field");
    x64_test_mem8_imm(&c->a, MJ_PIN_FRAME,
                      (int32_t)offsetof(_PyInterpreterFrame, flags),
                      _PyFRAME_F_DISTURBED);
    if (is_cold || tramps == NULL) {
        uint32_t skip_rl = x64_jcc_short_fwd(&c->a, CC_E);
        _PyMethodTarget_ReloadPinnedLocals(c, m);
        x64_patch_short_fwd(&c->a, skip_rl);
        return;
    }
    if (mj_reserve_drain_stub(c, tramps) < 0) {
        return;
    }
    JitLabel stub_lbl = _PyJitAsm_NewLabel(&c->a);
    JitLabel back_lbl = _PyJitAsm_NewLabel(&c->a);
    if (c->a.failed) {
        return;
    }
    tramps->drain_stubs[tramps->ndrain_stubs++] = (MJFastDrainStub){
        .stub_lbl = stub_lbl.id,
        .back_lbl = MJ_DRAIN_STUB_RELOAD_PINNED,
        .resume_w = (uint32_t)back_lbl.id,
    };
    x64_jcc(&c->a, CC_NE, stub_lbl);
    _PyJitAsm_BindLabel(&c->a, back_lbl);
}

void
_PyMethodTarget_FlushPinnedLocals(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  uint8_t mask)
{
    for (int i = 0; i < m->npinned_locals; i++) {
        if (!(mask & (1u << i))) {
            continue;
        }
        int32_t disp = (int32_t)offsetof(_PyInterpreterFrame, slots) +
                       8 * (int32_t)m->pinned_slot[i];
        x64_store(&c->a, m->pinned_reg[i], MJ_PIN_FRAME, NO_INDEX, 1, disp, 8);
    }
}

void
_PyMethodTarget_EmitFrameSlotCopy(_PyJitCodegen *c,
                                  uint16_t dst_slot, uint16_t src_slot)
{
    int32_t sdisp = (int32_t)offsetof(_PyInterpreterFrame, slots) +
                    8 * (int32_t)src_slot;
    int32_t ddisp = (int32_t)offsetof(_PyInterpreterFrame, slots) +
                    8 * (int32_t)dst_slot;
    x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1, sdisp, 8, 0);
    x64_store(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1, ddisp, 8);
}

void
_PyMethodTarget_EmitFrameSlotStoreLoc(_PyJitCodegen *c, uint16_t dst_slot,
                                      _PyJitLoc src_loc, int is_const,
                                      int64_t const_val)
{
    int32_t disp = (int32_t)offsetof(_PyInterpreterFrame, slots) +
                   8 * (int32_t)dst_slot;
    if (is_const) {
        if (const_val == (int32_t)const_val) {
            x64_store_imm32(&c->a, (int32_t)const_val, MJ_PIN_FRAME,
                            NO_INDEX, 1, disp, 8);
        }
        else {
            x64_mov_imm(&c->a, R10, const_val);
            x64_store(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1, disp, 8);
        }
        return;
    }
    if (src_loc.where == _PyJIT_LOC_GPR) {
        x64_store(&c->a, src_loc.reg, MJ_PIN_FRAME, NO_INDEX, 1, disp, 8);
        return;
    }
    _PyJitTarget_Move(c, _PyJitLoc_Reg(_PyJIT_GPR, R10),
                        src_loc, _PyJIT_GPR);
    x64_store(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1, disp, 8);
}

void
_PyMethodTarget_LoadPinnedToLoc(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                int pin_idx, _PyJitLoc dst_loc)
{
    assert(pin_idx >= 0 && pin_idx < m->npinned_locals);
    if (dst_loc.where == _PyJIT_LOC_NONE) {
        return;
    }
    _PyJitTarget_Move(c, dst_loc,
                        _PyJitLoc_Reg(_PyJIT_GPR, m->pinned_reg[pin_idx]),
                        _PyJIT_GPR);
}

void
_PyMethodTarget_SyncPinnedStore(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                int pin_idx, _PyJitLoc val_loc)
{
    assert(pin_idx >= 0 && pin_idx < m->npinned_locals);
    _PyJitTarget_Move(c, _PyJitLoc_Reg(_PyJIT_GPR, m->pinned_reg[pin_idx]),
                        val_loc, _PyJIT_GPR);
}

int
_PyMethodTarget_NeedsSharedPrologue(const _PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    return c->frame_size != 0 || c->npushes != 0 || m->npinned_locals != 0 ||
           m->pinned_owned_mask_reg != 0 ||
           TAIL_ARG(0) != MJ_PIN_TSTATE || TAIL_ARG(1) != MJ_PIN_FRAME;
}

int
_PyMethodTarget_CanInlineHotDispatch(const _PyJitCodegen *c,
                                     uint32_t hot_dispatch_count)
{
    return _PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0 ||
           c->npushes == 0 || hot_dispatch_count == 1;
}

int
_PyMethodTarget_CanInlineRestPrologues(const _PyJitCodegen *c, uint32_t above)
{
    return (_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0 ||
            c->npushes == 0) &&
           above + c->frame_size <= X64_STACK_PROBE_PAGE;
}

/* ---- Build-mode helpers (stats, debug lltrace) ---- */

static inline void
emit_dispatch_stats_asm(_PyJitAsm *a)
{
#ifdef Py_STATS
    static_assert(sizeof(((PyInterpreterState *)0)->ceval.jit_switches) == 8,
                  "method-JIT direct dispatch assumes jit_switches is 8 bytes");
    x64_load(a, R10, TAIL_ARG(0), NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    x64_inc_mem64(a, R10,
                  (int32_t)offsetof(PyInterpreterState, ceval.jit_switches));
#else
    (void)a;
#endif
}

static inline void
emit_dispatch_stats(_PyJitCodegen *c)
{
    emit_dispatch_stats_asm(&c->a);
}

static inline void
emit_dispatch_lltrace_guard_asm(_PyJitAsm *a)
{
#ifdef Py_DEBUG
    static_assert(sizeof(((_PyInterpreterFrame *)0)->flags) == 1,
                  "method-JIT lltrace guard assumes 1-byte flags field");
    x64_test_mem8_imm(a, TAIL_ARG(1),
                      (int32_t)offsetof(_PyInterpreterFrame, flags),
                      _PyFRAME_F_LLTRACE);
    x64_jcc_abs(a, CC_NE, (const void *)_PyEval_JitDispatch);
#else
    (void)a;
#endif
}

static inline void
emit_dispatch_lltrace_guard(_PyJitCodegen *c)
{
    emit_dispatch_lltrace_guard_asm(&c->a);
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

/* ---- Method prologue, gates, template slot store & drain check ---- */

uint32_t
_PyMethodTarget_ComputeFastSavedMask(const _PyJitMethodEmit *m, uint32_t used_gpr_mask)
{
    uint32_t tail_saved = _PyJitX64_SavedRegs(&_PyJitTarget_TailAbi);
    uint32_t mask = tail_saved | BIT(MJ_PIN_FRAME);
    uint32_t sysv_extra = (_PyJitTarget_CAbi.preserved[_PyJIT_GPR] &
                           _PyJitTarget_Regs[_PyJIT_GPR].allocatable) &
                          ~BIT(MJ_PIN_TSTATE);
    mask |= (used_gpr_mask & sysv_extra);
    for (int p = 0; p < m->npinned_locals; p++) {
        mask |= BIT(m->pinned_reg[p]);
    }
    if (m->pinned_owned_mask_reg != 0) {
        mask |= BIT((int)m->pinned_owned_mask_reg - 1);
    }
    assert(!(mask & BIT(RBP)));
    return mask;
}

static void
emit_mj_prologue_regs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                      int remember_entry_cfi)
{
    if (!m->has_fast_entry) {
        _PyJitX64_EmitPrologue(&c->a, &_PyJitTarget_TailAbi, c->frame_size,
                               c->npushes, remember_entry_cfi, 0);
        return;
    }
    if (remember_entry_cfi) {
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    }
    int i = 0;
    for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
        if (m->fast_saved_mask & BIT(r)) {
            x64_push(&c->a, r);
            i++;
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * i));
            x64_cfi(&c->a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    assert(i == c->npushes);
    uint32_t above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    _PyJitX64_EmitStackAlloc(&c->a, c->frame_size, above, 0,
                             &_PyJitTarget_TailAbi);
}

static void
emit_mj_ret_epilogue(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    assert(m->has_fast_entry);
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    if (c->frame_size > 0) {
        x64_add_imm(&c->a, RSP, (int32_t)c->frame_size);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * c->npushes));
    }
    int i = c->npushes;
    for (int r = _PyJIT_TARGET_NGPR - 1; r >= 0; r--) {
        if (m->fast_saved_mask & BIT(r)) {
            x64_pop(&c->a, r);
            i--;
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * i));
        }
    }
    assert(i == 0);
}

static void
emit_mj_epilogue(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    if (!m->has_fast_entry) {
        _PyJitX64_EmitEpilogue(&c->a, &_PyJitTarget_TailAbi, c->frame_size,
                               c->npushes, 0);
        return;
    }
    if (_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0) {
        /* Tail-call exit (fast_mode == 0) under preserve_none/no_callee_saved:
         * discard pushed fast_entry regs with a single RSP adjust so TAIL_ARG
         * registers (R12..R15) are never clobbered. */
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        uint32_t total = c->frame_size + 8u * (uint32_t)c->npushes;
        if (total > 0) {
            x64_add_imm(&c->a, RSP, (int32_t)total);
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    _PyJIT_TARGET_ENTRY_BYTES);
        }
        return;
    }
    emit_mj_ret_epilogue(c, m);
}

static inline void
emit_mj_epilogue_cfi_restore(_PyJitCodegen *c)
{
    _PyJitX64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes, 0);
}

static void
emit_fast_bail_ret(_PyJitCodegen *c, MJTrampolines *tramps, MJFastBailKind kind)
{
    tramps->used |= MJ_TRAMP_FAST_RET_BAIL;
    x64_mov_imm(&c->a, RDX, (int64_t)kind);
    x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail));
}

static void
emit_seed_entry_epoch(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    if (m->epoch_tpl_slot_plus1 == 0) {
        return;
    }
    int32_t disp = (int32_t)(c->spill_base_off +
                             8u * (uint32_t)(m->epoch_tpl_slot_plus1 - 1u));
    assert(disp >= 0 && (uint32_t)(disp + 8) <= c->frame_size);
    x64_load(&c->a, R10, MJ_PIN_TSTATE, NO_INDEX, 1,
             _PyJit_Fields[_PyJIT_FIELD_Thread_interp].offset, 8, 0);
    x64_load(&c->a, R10, R10, NO_INDEX, 1,
             (int32_t)offsetof(PyInterpreterState, types.type_epoch), 8, 0);
    x64_store(&c->a, R10, RSP, NO_INDEX, 1, disp, 8);
}

static inline void
emit_seed_pinned_owned_mask(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    if (m->pinned_owned_mask_reg != 0) {
        x64_mov_imm(&c->a, (int)m->pinned_owned_mask_reg - 1,
                    (int64_t)(uint64_t)Py_OWNED_MASK);
    }
}

static void
emit_prologue_body(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    /* RBP stays reserved to keep the caller's frame-pointer chain intact. */
    assert(!(_PyJitTarget_Regs[_PyJIT_GPR].allocatable & BIT(RBP)));
    assert(_PyJitTarget_CAbi.preserved[_PyJIT_GPR] & BIT(MJ_PIN_TSTATE));
    assert(_PyJitTarget_CAbi.preserved[_PyJIT_GPR] & BIT(MJ_PIN_FRAME));
    if (m->has_fast_entry && _PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0) {
        /* Tail-call entry (fast_mode = 0) under preserve_none/no_callee_saved:
         * reserve the full frame+push slots with a single RSP adjust (0 pushes). */
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        uint32_t total = c->frame_size + 8u * (uint32_t)c->npushes;
        _PyJitX64_EmitStackAlloc(&c->a, total, _PyJIT_TARGET_ENTRY_BYTES, 0,
                                 &_PyJitTarget_TailAbi);
    }
    else {
        emit_mj_prologue_regs(c, m, 1);
    }
    if (m->has_fast_entry) {
        x64_store_imm32(&c->a, 0, RSP, NO_INDEX, 1, (int32_t)m->fast_mode_off, 1);
    }
    x64_mov_rr(&c->a, MJ_PIN_TSTATE, TAIL_ARG(0));
    x64_mov_rr(&c->a, MJ_PIN_FRAME, TAIL_ARG(1));
    _PyMethodTarget_ReloadPinnedLocals(c, m);
    emit_seed_pinned_owned_mask(c, m);
    emit_seed_entry_epoch(c, m);
}

void
_PyMethodTarget_EmitW0FastEntries(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  int b0_label, MJTrampolines *tramps,
                                  uint32_t *entry0_off,
                                  uint32_t *fast_off, uint32_t *fast_t2_off)
{
    assert(m->has_fast_entry);
    /* Tail-call entry 0 (fast_mode = 0) */
    *entry0_off = c->a.len;
    x64_endbr64(&c->a);
    emit_prologue_body(c, m);
    x64_jmp(&c->a, jit_label_from_raw(b0_label));
    x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);

    /* Optional 2-tuple fast_entry_tuple2 (fast_mode = 2) */
    uint32_t jmp_common = 0;
    if (m->has_fast_tuple2) {
        *fast_t2_off = c->a.len;
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast_entry_t2_lbl));
        x64_endbr64(&c->a);
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast_entry_t2_body_lbl));
        x64_mov_imm(&c->a, RAX, 2);
        jmp_common = x64_jmp_short_fwd(&c->a);
    }
    else {
        *fast_t2_off = UINT32_MAX;
    }

    /* Native call/ret fast_entry (fast_mode = 1); falls straight into B0. */
    *fast_off = c->a.len;
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast_entry_lbl));
    x64_endbr64(&c->a);
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast_entry_body_lbl));
    if (m->has_fast_tuple2) {
        x64_mov_imm(&c->a, RAX, 1);
        x64_patch_short_fwd(&c->a, jmp_common);
        emit_mj_prologue_regs(c, m, 1);
        x64_store(&c->a, RAX, RSP, NO_INDEX, 1, (int32_t)m->fast_mode_off, 1);
    }
    else {
        emit_mj_prologue_regs(c, m, 1);
        x64_store_imm32(&c->a, 1, RSP, NO_INDEX, 1, (int32_t)m->fast_mode_off, 1);
    }
    x64_mov_rr(&c->a, MJ_PIN_FRAME, RDI);
    _PyMethodTarget_ReloadPinnedLocals(c, m);
    emit_seed_pinned_owned_mask(c, m);
    emit_seed_entry_epoch(c, m);
}

uint32_t
_PyMethodTarget_EmitW0InlineEntry(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  MJInlineEntryMode mode)
{
    /* MJ_ENTRY_MID_PROLOGUE: mid-body inline hot resume entry (no tail-call
     * pushes; resets CFA to entry rule across endbr64 + sub rsp, then restores
     * body CFA). */
    if (mode == MJ_ENTRY_MID_PROLOGUE) {
        assert(_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0 ||
               c->npushes == 0);
        uint32_t above = _PyJIT_TARGET_ENTRY_BYTES;
        uint32_t total = c->frame_size +
            (_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0
             ? 8u * (uint32_t)c->npushes : 0u);
        if (m->has_fast_entry && c->npushes > 0) {
            /* Restore clean CIE entry rule (no saved regs, CFA = rsp + 8)
             * while keeping it remembered on the CFI stack for subsequent
             * external entries. */
            x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
            x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        }
        else if (total > 0) {
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above);
        }
        uint32_t off = c->a.len;
        x64_endbr64(&c->a);
        uint32_t after_endbr = c->a.len;
        if (total > 0) {
            x64_sub_imm(&c->a, RSP, (int32_t)total);
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + total);
        }
        if (m->has_fast_entry) {
            x64_store_imm32(&c->a, 0, RSP, NO_INDEX, 1,
                            (int32_t)m->fast_mode_off, 1);
        }
        x64_mov_rr(&c->a, MJ_PIN_TSTATE, TAIL_ARG(0));
        x64_mov_rr(&c->a, MJ_PIN_FRAME, TAIL_ARG(1));
        _PyMethodTarget_ReloadPinnedLocals(c, m);
        emit_seed_pinned_owned_mask(c, m);
        emit_seed_entry_epoch(c, m);
        uint32_t after = c->a.len - after_endbr;
        while (after < X64_NOP5_SIZE) {
            x64_nop1(&c->a);
            after++;
        }
        if (m->has_fast_entry && c->npushes > 0) {
            /* Re-establish body saved-register CFI rules for the following
             * hot block (which may also be reached from fast_entry). */
            int i = 0;
            for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
                if (m->fast_saved_mask & BIT(r)) {
                    i++;
                    x64_cfi(&c->a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
                }
            }
            assert(i == c->npushes);
        }
        return off;
    }
    uint32_t off = c->a.len;
    x64_endbr64(&c->a);
    uint32_t after_endbr = c->a.len;
    if (mode == MJ_ENTRY_PROLOGUE) {
        emit_prologue_body(c, m);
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
_PyMethodTarget_EmitSharedPrologue(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                   int label)
{
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(label));
    emit_prologue_body(c, m);
    /* jmp rax: enters L_body_w loaded by L_entry_w */
    x64_jmp_reg(&c->a, RAX);
}

void
_PyMethodTarget_BeginCold(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                          int needs_prologue)
{
    if (!needs_prologue) {
        return;
    }
    if (!m->has_fast_entry) {
        _PyJitX64_EmitBodyFrameCfi(&c->a, &_PyJitTarget_TailAbi,
                                   c->frame_size, c->npushes, 1);
        return;
    }
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    int i = 0;
    for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
        if (m->fast_saved_mask & BIT(r)) {
            i++;
            x64_cfi(&c->a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    assert(i == c->npushes);
    uint32_t above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    if (c->npushes > 0 || c->frame_size > 0) {
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size);
    }
}

void
_PyMethodTarget_EmitFastTuple2Branch(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                     const _PyJitMethodBlockEmit *b)
{
    assert(m->has_fast_tuple2 && b->fast_t2_bid >= 0);
    x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 2);
    x64_jcc(&c->a, CC_E, jit_label_from_raw(m->blocks[b->fast_t2_bid].label));
}

const void *
_PyMethodTarget_DirectCallTarget(const void *entry)
{
    return entry != NULL ? (const uint8_t *)entry + X64_ENDBR64_SIZE : NULL;
}

int
_PyMethodTarget_PatchDirectCallUnsealed(uint8_t *call_at, const void *dest)
{
    assert(call_at != NULL && call_at[0] == 0xE8);
    intptr_t delta = (const uint8_t *)dest - (call_at + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        return -1;
    }
    int32_t rel = (int32_t)delta;
    memcpy(call_at + 1, &rel, sizeof(rel));
    return 0;
}

int
_PyMethodTarget_PatchDirectCall(uint8_t *call_at, const void *dest)
{
    assert(call_at != NULL && call_at[0] == 0xE8);
    intptr_t delta = (const uint8_t *)dest - (call_at + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        return -1;
    }
    int32_t rel = (int32_t)delta;
    if (memcmp(call_at + 1, &rel, sizeof(rel)) == 0) {
        return 0;
    }
    return _PyJitMemory_Patch(call_at + 1, &rel, sizeof(rel));
}

static PyValue
mj_fast_box_tuple2_after_drain(PyThreadState *tstate, PyValue v0, PyValue v1)
{
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_FINALIZERS_PENDING_BIT)) {
        _PyJit_DrainFinalizers(tstate);
    }
    return _PyMethodJit_BoxTuple2(tstate, v0, v1);
}

static void
mj_fast_deliver_and_close(PyThreadState *tstate,
                          _PyInterpreterFrame *frame,
                          uint16_t dst_slot, PyValue val)
{
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_FINALIZERS_PENDING_BIT)) {
        _PyJit_DrainFinalizers(tstate);
    }
    PyValue old = frame->slots[dst_slot];
    frame->slots[dst_slot] = val;
    PyValue_XCLOSE(old);
}

static const _PyTraceCSig FAST_DELIVER_SIG = {
    4, 0, {{0}},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_INT(2, 0), _PyTRACE_CS_INT(8, 0)}
};

static JitLabel
mj_get_shared_drain_stub(_PyJitCodegen *c, MJTrampolines *tramps,
                         int tag, uint32_t kind)
{
    for (uint32_t i = 0; i < tramps->ndrain_stubs; i++) {
        if (tramps->drain_stubs[i].back_lbl == tag &&
            tramps->drain_stubs[i].resume_w == kind) {
            return jit_label_from_raw(tramps->drain_stubs[i].stub_lbl);
        }
    }
    if (mj_reserve_drain_stub(c, tramps) < 0) {
        return JIT_LABEL_NONE;
    }
    JitLabel lbl = _PyJitAsm_NewLabel(&c->a);
    if (c->a.failed) {
        return JIT_LABEL_NONE;
    }
    tramps->drain_stubs[tramps->ndrain_stubs++] = (MJFastDrainStub){
        .stub_lbl = lbl.id,
        .back_lbl = tag,
        .resume_w = kind,
    };
    return lbl;
}

void
_PyMethodTarget_EmitFastReturn(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               const _PyJitMethodBlockEmit *b, MJTrampolines *tramps)
{
    assert(m->has_fast_entry && b->has_fast_ret != 0);
    static_assert(_PY_EVAL_LOOP_SWITCH_BIT == (1U << 8),
                  "compact drain check assumes _PY_EVAL_LOOP_SWITCH_BIT is bit 8");
    static_assert(_PY_FINALIZERS_PENDING_BIT == (1U << 9),
                  "compact drain check assumes _PY_FINALIZERS_PENDING_BIT is bit 9");
    uint8_t eb_mask = (uint8_t)((_PY_FINALIZERS_PENDING_BIT |
                                 _PY_EVAL_LOOP_SWITCH_BIT) >> 8);
    tramps->used |= MJ_TRAMP_FAST_RET_BAIL;
    if (b->has_fast_ret == 2) {
        JitLabel drain2_lbl = mj_get_shared_drain_stub(c, tramps,
                                                  MJ_DRAIN_STUB_RET_BAIL,
                                                  MJ_BAIL_FAST_DRAIN_2);
        if (!jit_label_is_valid(drain2_lbl)) {
            return;
        }
        int32_t d0 = (int32_t)(c->spill_base_off + 8u * (uint32_t)b->fast_ret_slot0);
        int32_t d1 = (int32_t)(c->spill_base_off + 8u * (uint32_t)b->fast_ret_slot1);
        x64_load(&c->a, RAX, RSP, NO_INDEX, 1, d0, 8, 0);
        x64_load(&c->a, RDX, RSP, NO_INDEX, 1, d1, 8, 0);
        x64_store_imm32(&c->a, 0, MJ_PIN_TSTATE, NO_INDEX, 1,
                        (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
        x64_test_mem8_imm(&c->a, MJ_PIN_TSTATE,
                          (int32_t)offsetof(PyThreadState, eval_breaker) + 1,
                          eb_mask);
        x64_jcc(&c->a, CC_NE, drain2_lbl);
        emit_mj_ret_epilogue(c, m);
        x64_ret(&c->a);
        emit_mj_epilogue_cfi_restore(c);
        return;
    }
    JitLabel drain1_lbl = mj_get_shared_drain_stub(c, tramps,
                                              MJ_DRAIN_STUB_RET_BAIL,
                                              MJ_BAIL_FAST_DRAIN_1);
    if (!jit_label_is_valid(drain1_lbl)) {
        return;
    }
    x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
    uint32_t skip = x64_jcc_short_fwd(&c->a, CC_E);
#ifndef NDEBUG
    x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 1);
    uint32_t ok_m1 = x64_jcc_short_fwd(&c->a, CC_E);
    x64_int3(&c->a);
    x64_patch_short_fwd(&c->a, ok_m1);
#endif
    int32_t d0 = (int32_t)(c->spill_base_off + 8u * (uint32_t)b->fast_ret_slot0);
    x64_load(&c->a, RAX, RSP, NO_INDEX, 1, d0, 8, 0);
    x64_store_imm32(&c->a, 0, MJ_PIN_TSTATE, NO_INDEX, 1,
                    (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
    x64_test_mem8_imm(&c->a, MJ_PIN_TSTATE,
                      (int32_t)offsetof(PyThreadState, eval_breaker) + 1,
                      eb_mask);
    x64_jcc(&c->a, CC_NE, drain1_lbl);
    emit_mj_ret_epilogue(c, m);
    x64_ret(&c->a);
    emit_mj_epilogue_cfi_restore(c);
    x64_patch_short_fwd(&c->a, skip);
}

void
_PyMethodTarget_EmitFastDrainAndCheck(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                      uint32_t resume_w, uint8_t viter_mask,
                                      MJTrampolines *tramps)
{
    static_assert(_PY_EVAL_LOOP_SWITCH_BIT == (1U << 8),
                  "compact drain check assumes _PY_EVAL_LOOP_SWITCH_BIT is bit 8");
    static_assert(_PY_FINALIZERS_PENDING_BIT == (1U << 9),
                  "compact drain check assumes _PY_FINALIZERS_PENDING_BIT is bit 9");
    if (mj_reserve_drain_stub(c, tramps) < 0) {
        return;
    }
    JitLabel stub_lbl = _PyJitAsm_NewLabel(&c->a);
    JitLabel back_lbl = _PyJitAsm_NewLabel(&c->a);
    if (c->a.failed) {
        return;
    }
    tramps->drain_stubs[tramps->ndrain_stubs++] = (MJFastDrainStub){
        .stub_lbl = stub_lbl.id,
        .back_lbl = back_lbl.id,
        .resume_w = resume_w,
        .viter_mask = viter_mask,
    };
    tramps->used |= MJ_TRAMP_FAST_DRAIN | MJ_TRAMP_INTERPRET;
    if (viter_mask != 0u) {
        tramps->used |= MJ_TRAMP_RAISE;
    }
    (void)m;
    x64_test_mem8_imm(&c->a, MJ_PIN_TSTATE,
                      (int32_t)offsetof(PyThreadState, eval_breaker) + 1,
                      (uint8_t)((_PY_FINALIZERS_PENDING_BIT |
                                 _PY_EVAL_LOOP_SWITCH_BIT) >> 8));
    x64_jcc(&c->a, CC_NE, stub_lbl);
    _PyJitAsm_BindLabel(&c->a, back_lbl);
}

void
_PyMethodTarget_EmitBodyGate(_PyJitCodegen *c)
{
    x64_nop5(&c->a);
}

void
_PyMethodTarget_EmitLoopEntryCount(_PyJitCodegen *c, _PyTraceSlot *slot)
{
    static_assert(offsetof(_PyTraceSlot, entries) == 8,
                  "loop entry counter assumes _PyTraceSlot.entries at offset 8");
    x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)slot);
    x64_inc_mem32(&c->a, R11, (int32_t)offsetof(_PyTraceSlot, entries));
}

void
_PyMethodTarget_StoreTplSlot(_PyJitCodegen *c, int16_t slot, _PyJitLoc src,
                             int cls, int width, int is_signed, int deref)
{
    int32_t disp = (int32_t)(c->spill_base_off + 8 * (uint32_t)slot);
    if (deref) {
        _PyJitTarget_Move(c, gpr_loc(R11), src, _PyJIT_GPR);
        x64_load(&c->a, R10, R11, NO_INDEX, 1, 0, 8, 0);
        x64_store(&c->a, R10, RSP, NO_INDEX, 1, disp, 8);
        return;
    }
    if (cls == _PyJIT_FPR) {
        if (src.where == _PyJIT_LOC_FPR && width == 8) {
            x64_movsd_store(&c->a, src.reg, RSP, disp);
        }
        else {
            _PyJitTarget_MovePart(c, _PyJitLoc_Reg(_PyJIT_FPR, XMM_SCRATCH_A),
                                    src, _PyJIT_FPR, width, is_signed);
            x64_movsd_store(&c->a, XMM_SCRATCH_A, RSP, disp);
        }
    }
    else if (src.where == _PyJIT_LOC_GPR && width == 8) {
        x64_store(&c->a, src.reg, RSP, NO_INDEX, 1, disp, 8);
    }
    else {
        _PyJitTarget_MovePart(c, gpr_loc(R10), src, _PyJIT_GPR, width, is_signed);
        x64_store(&c->a, R10, RSP, NO_INDEX, 1, disp, 8);
    }
}

static inline void
emit_ref_debug_close_ip(_PyJitCodegen *c, const _PyJitMethodEmit *m, int32_t publish_word)
{
#ifdef Py_REF_DEBUG
    if (publish_word >= 0) {
        x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)&m->words[publish_word]);
        x64_store(&c->a, R11, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    }
#else
    (void)c;
    (void)m;
    (void)publish_word;
#endif
}

/* Inline _PyThreadState_PushFrameUnchecked(tstate, const_nslots) on hot blocks:
 * bumps tstate->datastack_top and zeroes only runs planned by
 * _PyMethodTarget_PlanFrameAllocZeros(). */
static int
lower_inline_frame_allocate(_PyJitCodegen *c, const _PyJitMethodBlockEmit *b, _PyJitRef k)
{
    static_assert((offsetof(_PyInterpreterFrame, slots) % 8) == 0,
                  "inline frame.Allocate assumes 8-byte aligned frame slots");
    static_assert(sizeof(PyValue) == 8,
                  "inline frame.Allocate assumes 8-byte PyValue");
    const int32_t slots_off = (int32_t)offsetof(_PyInterpreterFrame, slots);
    if (b->is_cold) {
        return 0;
    }
    int nslots = 0;
    _PyJitZeroRun runs[2];
    int nruns = _PyMethodTarget_PlanFrameAllocZeros(c->ir, k, &nslots, runs);
    if (nruns < 0) {
        return 0;
    }
    const _PyJitIns *ins = &c->ir->ins[k];
    const _PyJitRef *a = _PyJitIR_Operands(c->ir, ins);

    int tstate_reg;
    if (c->cur[a[0]].where == _PyJIT_LOC_GPR) {
        tstate_reg = c->cur[a[0]].reg;
    }
    else {
        tstate_reg = R11;
        _PyJitTarget_Move(c, gpr_loc(R11), c->cur[a[0]], _PyJIT_GPR);
    }
    int child_reg;
    if (c->loc[k].where == _PyJIT_LOC_GPR &&
        c->loc[k].reg != tstate_reg &&
        c->loc[k].reg != R10 && c->loc[k].reg != R11)
    {
        child_reg = c->loc[k].reg;
    }
    else {
        child_reg = (tstate_reg != RAX) ? RAX : RCX;
    }

    int32_t total_bytes = slots_off + (int32_t)((size_t)nslots * sizeof(PyValue));
    x64_load(&c->a, child_reg, tstate_reg, NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, datastack_top), 8, 0);
    x64_lea(&c->a, R10, child_reg, NO_INDEX, 1, total_bytes);
    x64_store(&c->a, R10, tstate_reg, NO_INDEX, 1,
              (int32_t)offsetof(PyThreadState, datastack_top), 8);

    int xorpd_emitted = 0;
    if (nruns == 1) {
        int start = (int)runs[0].start_slot;
        int end = start + (int)runs[0].count;
        x64_emit_zero_slot_range(&c->a, child_reg, slots_off,
                                 start, end, end == nslots, &xorpd_emitted);
    }
    else if (nruns == 2) {
        int r1_clobbers_r10 = (int)runs[0].count > 12;
        int s0 = (int)runs[0].start_slot;
        int e0 = s0 + (int)runs[0].count;
        int s1 = (int)runs[1].start_slot;
        int e1 = s1 + (int)runs[1].count;
        x64_emit_zero_slot_range(&c->a, child_reg, slots_off,
                                 s0, e0, 0, &xorpd_emitted);
        x64_emit_zero_slot_range(&c->a, child_reg, slots_off,
                                 s1, e1, !r1_clobbers_r10 && e1 == nslots,
                                 &xorpd_emitted);
    }

    if (c->loc[k].where != _PyJIT_LOC_NONE &&
        !(c->loc[k].where == _PyJIT_LOC_GPR && c->loc[k].reg == child_reg))
    {
        _PyJitTarget_Move(c, c->loc[k], gpr_loc(child_reg), _PyJIT_GPR);
    }
    _PyJitCodegen_Define(c, k);
    return 1;
}

static inline JitLabel
mj_double_offset_label(_PyJitCodegen *c, MJTrampolines *tramps)
{
    if (tramps->double_offset_lbl < 0) {
        tramps->double_offset_lbl = _PyJitAsm_NewLabel(&c->a).id;
    }
    return jit_label_from_raw(tramps->double_offset_lbl);
}

static inline JitLabel
mj_int_base_label(_PyJitCodegen *c, MJTrampolines *tramps)
{
    if (tramps->int_base_lbl < 0) {
        tramps->int_base_lbl = _PyJitAsm_NewLabel(&c->a).id;
    }
    return jit_label_from_raw(tramps->int_base_lbl);
}

static inline void
mj_load_into(_PyJitCodegen *c, int dst, _PyJitRef a)
{
    int r = use_gpr(c, a, dst);
    x64_mov_rr(&c->a, dst, r);
}

static inline void
mj_test_done(_PyJitCodegen *c, _PyJitRef k, int cc)
{
    assert(_PyJit_Machine[c->ir->ins[k].op].flags & _PyJIT_CON_FUSES);
    if (_PyJitCodegen_CanFuseCmp(c, k)) {
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = cc;
        return;
    }
    int dst = def_reg(c, k);
    x64_setcc(&c->a, cc, dst);
    def_done(c, k, dst);
}

static void
mj_inline_float_cmp(_PyJitCodegen *c, _PyJitRef v)
{
    static_assert(Py_DOUBLE_OFFSET == ((uintptr_t)1 << 49),
                  "mj_inline_float_cmp assumes Py_DOUBLE_OFFSET == 1 << 49");
    static_assert(Py_INT_BASE == ((uintptr_t)0x7FFC << 49),
                  "mj_inline_float_cmp assumes Py_INT_BASE == 0x7FFC << 49");
    int rv = use_gpr(c, v, R10);
    if (rv != R10) {
        x64_mov_rr(&c->a, R10, rv);
    }
    x64_shr_imm(&c->a, R10, 49);
    x64_sub_imm(&c->a, R10, 1);
    x64_cmp_imm(&c->a, R10, (int32_t)((Py_INT_BASE >> 49) - 1));
}

#ifdef Py_REF_DEBUG
/* In Py_REF_DEBUG builds, own.Dup / own.Close delegate to lower.c's C helpers. */
#else
static int
mj_emit_skip_uncounted(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                       _PyJitRef v, int r, uint32_t sk[2])
{
    static_assert(Py_OWNED_MASK == (((uintptr_t)0xFFFF << 48) | Py_TAG_BITS),
                  "Py_OWNED_MASK layout assumption");
    static_assert(Py_TAG_REFCNT == 1, "Py_TAG_REFCNT must be bit 0");
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED))) {
        return 0;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT))) {
        x64_test_imm32(&c->a, r, Py_TAG_REFCNT);
        sk[0] = x64_jcc_short_fwd(&c->a, CC_NE);
        return 1;
    }
    int nsk = 0;
    if (!_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT))) {
        x64_test_rr(&c->a, r, r);
        sk[nsk++] = x64_jcc_short_fwd(&c->a, CC_E);
    }
    if (m->pinned_owned_mask_reg != 0) {
        x64_test_rr(&c->a, r, (int)m->pinned_owned_mask_reg - 1);
    }
    else {
        if (c->owned_mask_label < 0) {
            c->owned_mask_label = _PyJitAsm_NewLabel(&c->a).id;
        }
        x64_test_r64_rip_label(&c->a, r, jit_label_from_raw(c->owned_mask_label));
    }
    sk[nsk++] = x64_jcc_short_fwd(&c->a, CC_NE);
    return nsk;
}

static int
lower_mj_dup(_PyJitCodegen *c, const _PyJitMethodEmit *m, _PyJitRef k)
{
    _PyJitRef v = _PyJitV_own_Dup_of(c->ir, k).value;
    int uncounted = _PyJitCodegen_Uncounted(c, v);
    int cst = is_const(c, v);
    if (!uncounted && !cst && m->pinned_owned_mask_reg == 0) {
        return 0;
    }
    int dst = def_reg(c, k);
    mj_load_into(c, dst, v);
    if (uncounted) {
        def_done(c, k, dst);
        return 1;
    }
    if (cst) {
        uint64_t bits = (uint64_t)_PyJitV_core_Const_of(c->ir, v).value;
        if (!_PyMethodTarget_ConstBitsUncounted(bits)) {
            x64_inc_mem(&c->a, dst, (int32_t)offsetof(PyObject, ob_refcnt),
                        (int)sizeof(((PyObject *)0)->ob_refcnt));
        }
        def_done(c, k, dst);
        return 1;
    }
    uint32_t sk[2];
    int nsk = mj_emit_skip_uncounted(c, m, v, dst, sk);
    x64_inc_mem(&c->a, dst, (int32_t)offsetof(PyObject, ob_refcnt),
                (int)sizeof(((PyObject *)0)->ob_refcnt));
    for (int i = 0; i < nsk; i++) {
        x64_patch_short_fwd(&c->a, sk[i]);
    }
    def_done(c, k, dst);
    return 1;
}

static int
lower_mj_close(_PyJitCodegen *c, const _PyJitMethodEmit *m, _PyJitRef k)
{
    const _PyJitIns *ins = &c->ir->ins[k];
    _PyJitRef v = _PyJitV_own_Close_of(c->ir, k).value;
    if (ins->snap != _PyJIT_NO_SNAP) {
        return 0;
    }
    if (_PyJitCodegen_Uncounted(c, v)) {
        return 1;
    }
    if (is_const(c, v)) {
        uint64_t bits = (uint64_t)_PyJitV_core_Const_of(c->ir, v).value;
        if (_PyMethodTarget_ConstBitsUncounted(bits)) {
            return 1;
        }
    }
    if (m->pinned_owned_mask_reg == 0) {
        return 0;
    }
    uint8_t typed = _PyJitClose_TypeHint(ins->imm);
    if (typed == 0 && c->has_facts) {
        const void *tp = _PyJitFacts_Type(c->facts, v, k);
        if (tp == (const void *)&PyTuple_Type) {
            typed = _PyJIT_CLOSE_TYPE_TUPLE;
        }
        else if (tp == (const void *)&PyUnicode_Type) {
            typed = _PyJIT_CLOSE_TYPE_UNICODE;
        }
    }
    int r = use_gpr(c, v, R10);
    JitLabel done = _PyJitAsm_NewLabel(&c->a);
    JitLabel cold = _PyJitAsm_NewLabel(&c->a);
    uint32_t sk[2];
    int nsk = 0;
    if (!is_const(c, v)) {
        nsk = mj_emit_skip_uncounted(c, m, v, r, sk);
    }
    const void *fast_fn = (typed == _PyJIT_CLOSE_TYPE_TUPLE &&
                           _PyJitCodegen_PinnedThread(c) == R12)
        ? _PyJitTarget_GetTypedCloseStub(typed) : NULL;
    if (fast_fn != NULL && _PyJitMemory_InRel32Range(fast_fn)) {
        x64_dec_mem(&c->a, r, (int32_t)offsetof(PyObject, ob_refcnt),
                    (int)sizeof(((PyObject *)0)->ob_refcnt));
        uint32_t skip_zero = x64_jcc_short_fwd(&c->a, CC_NE);
        if (r != R10) {
            x64_mov_rr(&c->a, R10, r);
        }
        x64_call_abs(&c->a, fast_fn);
        x64_test_rr(&c->a, R10, R10);
        x64_jcc(&c->a, CC_NE, cold);
        x64_patch_short_fwd(&c->a, skip_zero);
    }
    else {
        x64_dec_mem(&c->a, r, (int32_t)offsetof(PyObject, ob_refcnt),
                    (int)sizeof(((PyObject *)0)->ob_refcnt));
        x64_jcc(&c->a, CC_E, cold);
    }
    for (int i = 0; i < nsk; i++) {
        x64_patch_short_fwd(&c->a, sk[i]);
    }
    _PyJitAsm_BindLabel(&c->a, done);
    if (_PyJitAsm_Grow(&c->a, (void **)&c->colds, &c->colds_cap, c->ncolds,
                       sizeof(_PyJitColdClose)) == 0) {
        JitCloseMode cm = _PyJitClose_Mode(ins);
        c->colds[c->ncolds++] = (_PyJitColdClose){
            .label = cold.id,
            .back = done.id,
            .reg = (uint8_t)r,
            .kind = _PyJIT_COLD_CLOSE,
            .exit = -1,
            .close_mode = cm,
            .typed_hint = typed,
            .ip_word = -1,
            .fn = NULL,
        };
    }
    return 1;
}
#endif

static int
lower_mj_val_as_object(_PyJitCodegen *c, _PyJitRef k)
{
    _PyJitRef v = _PyJitV_val_AsObject_of(c->ir, k).v;
    uint64_t obj_bits = 0;
    int plan = _PyMethodTarget_PlanValAsObject(c, v, &obj_bits);
    if (plan == 0) {
        return 0;
    }
    int dst = def_reg(c, k);
    if (plan == 1) {
        mj_load_into(c, dst, v);
    }
    else {
        x64_mov_imm(&c->a, dst, (int64_t)obj_bits);
    }
    def_done(c, k, dst);
    return 1;
}

static void
lower_mj_cold_call_fused(_PyJitCodegen *c, _PyJitRef k, int cc)
{
    const _PyJitIR *ir = c->ir;
    _PyJitV_core_ColdCallIfFalse v = _PyJitV_core_ColdCallIfFalse_of(ir, k);
    const void *fn =
        (const void *)(uintptr_t)_PyJitV_core_Const_of(ir, v.fn).value;
    int r = use_gpr(c, v.arg, R10);
    JitLabel cold = _PyJitAsm_NewLabel(&c->a);
    JitLabel done = _PyJitAsm_NewLabel(&c->a);
    x64_jcc(&c->a, x64_negate_cc(cc), cold);
    _PyJitAsm_BindLabel(&c->a, done);
    if (_PyJitCodegen_CanFuseColdGuard(c, k)) {
        _PyJitCodegen_PushColdCall1(c, cold.id, done.id, r, fn, -1);
        c->fuse_want = _PyJIT_NO_REF;
        c->fused_value = k;
        c->fused_cc = -1;
        return;
    }
    JitLabel fail = _PyJitAsm_NewLabel(&c->a);
    JitLabel after = _PyJitAsm_NewLabel(&c->a);
    _PyJitCodegen_PushColdCall1(c, cold.id, done.id, r, fn, fail.id);
    int dst = def_reg(c, k);
    x64_mov_imm(&c->a, dst, 1);
    x64_jmp(&c->a, after);
    _PyJitAsm_BindLabel(&c->a, fail);
    x64_xor_rr(&c->a, dst, dst);
    _PyJitAsm_BindLabel(&c->a, after);
    def_done(c, k, dst);
}

/* Return 1 if lowering instruction j preserves x86-64 EFLAGS, or 0
 * conservatively otherwise.  Kept alongside lower_mj_dup() and
 * lower_mj_close() so compare-fusion stays synchronized with actual
 * instruction selection. */
int
_PyMethodTarget_InsPreservesFlags(const _PyJitCodegen *c, const _PyJitIR *ir,
                                  uint32_t j)
{
    const _PyJitIns *ins = &ir->ins[j];
    uint16_t op = ins->op;
    if (_PyJitOp_IsBlockPrelude(op) || op == _PyJIT_OP_core_Phi) {
        return 1;
    }
    if (_PyJitOp_IsRc(op)) {
        if (op == _PyJIT_OP_own_Close) {
            /* mj_after_lower_pinned() emits a disturbed-flag TEST after
             * ref-debug closes that may invoke dealloc. */
            if (_PyTrace_OpRefDebugCalls(op) &&
                _PyJitClose_MayInvokeDealloc(ins)) {
                return 0;
            }
            _PyJitRef v = _PyJitV_own_Close_of(ir, j).value;
            if (c->has_facts && _PyJitFacts_Uncounted(c->facts, v, j)) {
                return 1;
            }
            if (!_PyTrace_OpRefDebugCalls(op) && ins->snap == _PyJIT_NO_SNAP &&
                v < ir->nins && _PyJitOp_IsConst(ir->ins[v].op))
            {
                /* Only uncounted/immortal constants skip dec/test in
                 * lower_mj_close(); counted heap constants clobber EFLAGS. */
                uint64_t bits = (uint64_t)ir->ins[v].imm;
                return _PyMethodTarget_ConstBitsUncounted(bits);
            }
            return 0;
        }
        if (op == _PyJIT_OP_own_Dup) {
            _PyJitRef v = _PyJitV_own_Dup_of(ir, j).value;
            if (c->has_facts && _PyJitFacts_Uncounted(c->facts, v, j)) {
                return 1;
            }
            if (!_PyTrace_OpRefDebugCalls(op) && v < ir->nins &&
                _PyJitOp_IsConst(ir->ins[v].op))
            {
                /* Counted nonzero heap constants emit x64_inc_mem() in
                 * lower_mj_dup(), which clobbers EFLAGS. */
                uint64_t bits = (uint64_t)ir->ins[v].imm;
                return _PyMethodTarget_ConstBitsUncounted(bits);
            }
            return 0;
        }
        return 0;
    }
    if (_PyJitOp_IsTplSlot(op)) {
        return 1;
    }
    if (op == _PyJIT_OP_val_AsObject) {
        _PyJitRef v = _PyJitV_val_AsObject_of(ir, j).v;
        return _PyMethodTarget_PlanValAsObject(c, v, NULL) != 0;
    }
    int slot = -1;
    if (mj_is_cur_frame_slot_load(ir, ins, &slot)) {
        return 1;
    }
    if (mj_is_cur_frame_slot_store(ir, ins, &slot) &&
        !_PyJitCodegen_HasResult(ins)) {
        return 1;
    }
    return 0;
}

static int
lower_mj_float_and_int_box(_PyJitCodegen *c, _PyJitRef k, MJTrampolines *tramps)
{
    const _PyJitIR *ir = c->ir;
    const _PyJitIns *ins = &ir->ins[k];
    switch (ins->op) {
        case _PyJIT_OP_val_FloatWord: {
            _PyJitV_val_FloatWord v = _PyJitV_val_FloatWord_of(ir, k);
            if (v.ncase != 0) {
                return 0;
            }
            int e = _PyJitCodegen_NewExit(c, ins->snap);
            if (c->a.failed) {
                return 1;
            }
            _PyJitTarget_StressCheck(c, e);
            int x = use_xmm(c, v.z, XMM_SCRATCH_A);
            x64_ucomisd_rr(&c->a, x, x);
            x64_jcc(&c->a, CC_P, jit_label_from_raw(c->exits[e].label));
            if (c->uses != NULL && c->uses[k] == 0) {
                return 1;
            }
            int dst = def_reg(c, k);
            x64_movq_from_xmm(&c->a, dst, x);
            x64_add_r64_rip_label(&c->a, dst, mj_double_offset_label(c, tramps));
            def_done(c, k, dst);
            return 1;
        }
        case _PyJIT_OP_val_DoubleWord: {
            int x = use_xmm(c, _PyJitV_val_DoubleWord_of(ir, k).z, XMM_SCRATCH_A);
            int dst = def_reg(c, k);
            x64_movq_from_xmm(&c->a, dst, x);
            x64_add_r64_rip_label(&c->a, dst, mj_double_offset_label(c, tramps));
            def_done(c, k, dst);
            return 1;
        }
        case _PyJIT_OP_val_AsDouble: {
            _PyJitRef v = _PyJitV_val_AsDouble_of(ir, k).v;
            int x = def_reg(c, k);
            if (is_const(c, v)) {
                uint64_t bits = (uint64_t)_PyJitV_core_Const_of(ir, v).value;
                if (bits >= (uint64_t)Py_INT_BASE) {
                    int64_t iv = ((int64_t)bits << Py_INT_SHIFT) >> Py_INT_SHIFT;
                    x64_mov_imm(&c->a, R10, iv);
                    x64_cvtsi2sd_rr(&c->a, x, R10);
                }
                else {
                    uint64_t dbits = bits - (uint64_t)Py_DOUBLE_OFFSET;
                    if (dbits == 0) {
                        x64_xorpd_rr(&c->a, x, x);
                    }
                    else {
                        x64_mov_imm(&c->a, R10, (int64_t)dbits);
                        x64_movq_to_xmm(&c->a, x, R10);
                    }
                }
                def_done(c, k, x);
                return 1;
            }
            if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT))) {
                int rv = use_gpr(c, v, R10);
                if (rv != R10) {
                    x64_mov_rr(&c->a, R10, rv);
                }
                x64_sub_r64_rip_label(&c->a, R10, mj_double_offset_label(c, tramps));
                x64_movq_to_xmm(&c->a, x, R10);
                def_done(c, k, x);
                return 1;
            }
            if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT))) {
                int rv = use_gpr(c, v, R10);
                if (rv != R10) {
                    x64_mov_rr(&c->a, R10, rv);
                }
                x64_shl_imm(&c->a, R10, Py_INT_SHIFT);
                x64_sar_imm(&c->a, R10, Py_INT_SHIFT);
                x64_cvtsi2sd_rr(&c->a, x, R10);
                def_done(c, k, x);
                return 1;
            }
            int rv = use_gpr(c, v, R10);
            if (rv != R10) {
                x64_mov_rr(&c->a, R10, rv);
            }
            x64_cmp_r64_rip_label(&c->a, R10, mj_int_base_label(c, tramps));
            uint32_t is_int = x64_jcc_short_fwd(&c->a, CC_AE);
            x64_sub_r64_rip_label(&c->a, R10, mj_double_offset_label(c, tramps));
            x64_movq_to_xmm(&c->a, x, R10);
            uint32_t done = x64_jmp_short_fwd(&c->a);
            x64_patch_short_fwd(&c->a, is_int);
            x64_shl_imm(&c->a, R10, Py_INT_SHIFT);
            x64_sar_imm(&c->a, R10, Py_INT_SHIFT);
            x64_cvtsi2sd_rr(&c->a, x, R10);
            x64_patch_short_fwd(&c->a, done);
            def_done(c, k, x);
            return 1;
        }
        case _PyJIT_OP_val_FloatOperands: {
            static_assert(Py_DOUBLE_OFFSET == ((uintptr_t)1 << 49),
                          "val.FloatOperands assumes Py_DOUBLE_OFFSET == 1 << 49");
            _PyJitV_val_FloatOperands v = _PyJitV_val_FloatOperands_of(ir, k);
            switch (_PyJitCodegen_PlanFloatOperands(c, v.a, v.b,
                                                    (uint64_t)Py_DOUBLE_OFFSET,
                                                    (uint64_t)Py_INT_BASE))
            {
                case _PyJIT_FLOPS_ALWAYS_TRUE:
                    if (_PyJitCodegen_CanFuseCmp(c, k) &&
                        c->uses != NULL && c->uses[k] == 1 &&
                        c->end[k] < ir->nins &&
                        ir->ins[c->end[k]].op == _PyJIT_OP_core_Guard)
                    {
                        c->fuse_want = _PyJIT_NO_REF;
                        c->fused_value = k;
                        c->fused_cc = -2;
                        return 1;
                    }
                    if (_PyJitCodegen_CanFuseCmp(c, k)) {
                        x64_cmp_rr(&c->a, R10, R10);
                        mj_test_done(c, k, CC_E);
                        return 1;
                    }
                    {
                        int dst = def_reg(c, k);
                        x64_mov_imm(&c->a, dst, 1);
                        def_done(c, k, dst);
                    }
                    return 1;
                case _PyJIT_FLOPS_CHECK_B_NUM: {
                    int rb = use_gpr(c, v.b, R10);
                    if (rb != R10) {
                        x64_mov_rr(&c->a, R10, rb);
                    }
                    x64_shr_imm(&c->a, R10, 49);
                    mj_test_done(c, k, CC_NE);
                    return 1;
                }
                case _PyJIT_FLOPS_CHECK_A_NUM: {
                    int ra = use_gpr(c, v.a, R10);
                    if (ra != R10) {
                        x64_mov_rr(&c->a, R10, ra);
                    }
                    x64_shr_imm(&c->a, R10, 49);
                    mj_test_done(c, k, CC_NE);
                    return 1;
                }
                case _PyJIT_FLOPS_CHECK_B_FLOAT:
                    mj_inline_float_cmp(c, v.b);
                    mj_test_done(c, k, CC_B);
                    return 1;
                case _PyJIT_FLOPS_CHECK_A_FLOAT:
                    mj_inline_float_cmp(c, v.a);
                    mj_test_done(c, k, CC_B);
                    return 1;
                case _PyJIT_FLOPS_GENERIC:
                    return 0;
            }
            return 0;
        }
        case _PyJIT_OP_val_FromIntScaled: {
            int dst = def_reg(c, k);
            int rs = use_gpr(c, _PyJitV_val_FromIntScaled_of(ir, k).s, R10);
            if (dst != rs) {
                x64_mov_rr(&c->a, dst, rs);
            }
            x64_shr_imm(&c->a, dst, Py_INT_SHIFT);
            x64_or_r64_rip_label(&c->a, dst, mj_int_base_label(c, tramps));
            def_done(c, k, dst);
            return 1;
        }
        case _PyJIT_OP_val_FromInlineInt: {
            int dst = def_reg(c, k);
            int rv = use_gpr(c, _PyJitV_val_FromInlineInt_of(ir, k).v, R10);
            if (dst != rv) {
                x64_mov_rr(&c->a, dst, rv);
            }
            x64_shl_imm(&c->a, dst, Py_INT_SHIFT);
            x64_shr_imm(&c->a, dst, Py_INT_SHIFT);
            x64_or_r64_rip_label(&c->a, dst, mj_int_base_label(c, tramps));
            def_done(c, k, dst);
            return 1;
        }
        default:
            return 0;
    }
}

int
_PyMethodTarget_LowerOp(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                        const _PyJitMethodBlockEmit *b, _PyJitRef k,
                        MJTrampolines *tramps, int32_t close_ip_word,
                        uint8_t *cur_dirty, int keep_fused_guard)
{
    int fused_neg = 0;
    _PyMethodLowerCommonResult common = _PyMethodTarget_LowerCommonOp(
        c, m, b, k, cur_dirty, keep_fused_guard, &fused_neg);
    if (common == _PyJIT_LOWER_COMMON_DONE) {
        return 1;
    }
    if (common == _PyJIT_LOWER_COMMON_DEFER) {
        return 0;
    }
    if (common == _PyJIT_LOWER_COMMON_FUSED_GUARD_KEEP) {
        const _PyJitIns *gins = &c->ir->ins[k];
        int e = _PyJitCodegen_NewExit(c, gins->snap);
        if (!c->a.failed) {
            x64_jcc(&c->a, x64_negate_cc(c->fused_cc), jit_label_from_raw(c->exits[e].label));
        }
        return 1;
    }
    if (common == _PyJIT_LOWER_COMMON_FUSED_COLD_CALL) {
        lower_mj_cold_call_fused(c, k, c->fused_cc);
        return 1;
    }
    if (common == _PyJIT_LOWER_COMMON_FUSED_BOOL) {
        int cc = fused_neg ? x64_negate_cc(c->fused_cc) : c->fused_cc;
        mj_test_done(c, k, cc);
        return 1;
    }
    const _PyJitIns *ins = &c->ir->ins[k];
#ifndef Py_REF_DEBUG
    if (ins->op == _PyJIT_OP_own_Dup) {
        return lower_mj_dup(c, m, k);
    }
    if (ins->op == _PyJIT_OP_own_Close) {
        emit_ref_debug_close_ip(c, m, close_ip_word);
        return lower_mj_close(c, m, k);
    }
#else
    if (ins->op == _PyJIT_OP_own_Close) {
        emit_ref_debug_close_ip(c, m, close_ip_word);
        return 0;
    }
#endif
    if (ins->op == _PyJIT_OP_val_AsObject) {
        return lower_mj_val_as_object(c, k);
    }
    if (ins->op == _PyJIT_OP_val_FloatWord ||
        ins->op == _PyJIT_OP_val_DoubleWord ||
        ins->op == _PyJIT_OP_val_AsDouble ||
        ins->op == _PyJIT_OP_val_FloatOperands ||
        ins->op == _PyJIT_OP_val_FromIntScaled ||
        ins->op == _PyJIT_OP_val_FromInlineInt) {
        return lower_mj_float_and_int_box(c, k, tramps);
    }
    if (ins->op == _PyJIT_OP_frame_Allocate) {
        return lower_inline_frame_allocate(c, b, k);
    }
    if (ins->op == _PyJIT_OP_frame_DrainFinalizers) {
        _PyJitRef t = _PyJitV_frame_DrainFinalizers_of(c->ir, k).t;
        _PyJitLoc loc = c->loc[t];
        if (loc.where == _PyJIT_LOC_GPR && loc.reg == MJ_PIN_TSTATE) {
            tramps->used |= MJ_TRAMP_DRAIN;
            x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->tramp_drain));
            return 1;
        }
    }
    (void)close_ip_word;
    return 0;
}

void
_PyMethodTarget_EmitDrainCheck(_PyJitCodegen *c, MJTrampolines *tramps,
                               int preserve_ret)
{
    static_assert(_PY_FINALIZERS_PENDING_BIT == (1U << 9),
                  "compact drain check assumes _PY_FINALIZERS_PENDING_BIT is bit 9");
    x64_test_mem8_imm(&c->a, MJ_PIN_TSTATE,
                      (int32_t)offsetof(PyThreadState, eval_breaker) + 1,
                      (uint8_t)(_PY_FINALIZERS_PENDING_BIT >> 8));
    uint32_t skip = x64_jcc_short_fwd(&c->a, CC_E);
    if (preserve_ret) {
        tramps->used |= MJ_TRAMP_DRAIN_PRESERVE;
        x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->tramp_drain_preserve));
    }
    else {
        tramps->used |= MJ_TRAMP_DRAIN;
        x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->tramp_drain));
    }
    x64_patch_short_fwd(&c->a, skip);
}

/* ---- Deferred cold closes ---- */

/* Process-wide shared dealloc trampolines (one Hot RX allocation for all
 * method-JIT units).  Eliminates ~300-600 B of duplicate caller-saved spill
 * code per unit and keeps hot temporary object deallocations on a single
 * resident Hot page instead of touching per-unit cold pages. */
static PyMutex mj_shared_dealloc_lock = {0};
static _PyJitCode mj_shared_dealloc_code;
static _PyJitUnwindEntry mj_shared_dealloc_unwind;
static const void *mj_shared_dealloc_fn[2][2][2];       /* [nodrain][rem8][with_ip] */
static const void *mj_shared_dealloc_reg_fn[2][2][2][16]; /* [nodrain][rem8][with_ip][reg] */
static const void *mj_shared_unicode_dealloc_fn[2];     /* [rem8] for statically-known str */
static const void *mj_shared_unicode_dealloc_reg_fn[2][16]; /* [rem8][reg] */
static const void *mj_shared_call1_fn[2];               /* [rem8] for _PyJIT_COLD_CALL1 */
static int mj_shared_dealloc_state;                     /* 0=uninit, 1=ready, -1=failed */

typedef struct {
    const void *word_tail[3];   /* 0=interpret, 1=diverted, 2=miss */
    const void *dispatch_tail;
    const void *trace_hot_tail;
    const void *redirect_tail;
    const void *raise_word_tail;
    const void *raise_tail;
    const void *fast_bail_tail;
    const void *drain[2][2];    /* [rem8][preserve_ret] */
} MJSharedExits;

static PyMutex mj_shared_exits_lock = {0};
static _PyJitCode mj_shared_exits_code;
static _PyJitUnwindEntry mj_shared_exits_unwind;
static MJSharedExits mj_shared_exits_tbl;
static int mj_shared_exits_state; /* 0=uninit, 1=ready, -1=failed */

static void
emit_dealloc_trampoline_body(_PyJitAsm *a, uint32_t cfa_on_call,
                             int emit_entry_cfa, uint32_t cold_frame,
                             uint32_t save_off, const void *helper,
                             int nodrain, int with_ip)
{
    assert(_PyJitTarget_CAbi.args[_PyJIT_GPR][0] == RDI);
    assert(_PyJitTarget_CAbi.args[_PyJIT_GPR][1] == RSI);
    x64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    if (emit_entry_cfa) {
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    }
    x64_sub_imm(a, RSP, (int32_t)cold_frame);
    x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + cold_frame);
    _PyJitX64_SaveCallerSavedAt(a, (int32_t)save_off, 0);
    if (with_ip) {
        static_assert(sizeof(_PyIRWord) == 8,
                      "cold close IP publish assumes 8-byte _PyIRWord");
        /* R11 holds the 0-based word index; RAX is now safely saved. */
        x64_load(a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_lea(a, RAX, RAX, R11, 8, 0);
        x64_store(a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    }
    _PyJitX64_EmitDirectDealloc(
        a, R10, MJ_PIN_TSTATE, helper, /*fallback_takes_tstate=*/1,
        nodrain ? _PyJIT_X64_DEALLOC_NODRAIN : _PyJIT_X64_DEALLOC_DRAIN,
        /*pending_reg=*/-1);
    _PyJitX64_SaveCallerSavedAt(a, (int32_t)save_off, 1);
    x64_add_imm(a, RSP, (int32_t)cold_frame);
    x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    x64_ret(a);
    x64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
}

void
_PyMethodTarget_FiniSharedDealloc(void)
{
    PyMutex_Lock(&mj_shared_dealloc_lock);
    int state = _Py_atomic_load_int_relaxed(&mj_shared_dealloc_state);
    if (state == 1) {
        _PyJitUnwind_Deregister(&mj_shared_dealloc_unwind);
        _PyJitMemory_Free(&mj_shared_dealloc_code);
        mj_shared_dealloc_code = (_PyJitCode){0};
        memset(mj_shared_dealloc_fn, 0, sizeof(mj_shared_dealloc_fn));
        memset(mj_shared_dealloc_reg_fn, 0, sizeof(mj_shared_dealloc_reg_fn));
        memset(mj_shared_unicode_dealloc_fn, 0, sizeof(mj_shared_unicode_dealloc_fn));
        memset(mj_shared_unicode_dealloc_reg_fn, 0,
               sizeof(mj_shared_unicode_dealloc_reg_fn));
        memset(mj_shared_call1_fn, 0, sizeof(mj_shared_call1_fn));
    }
    _Py_atomic_store_int_release(&mj_shared_dealloc_state, 0);
    PyMutex_Unlock(&mj_shared_dealloc_lock);

    PyMutex_Lock(&mj_shared_exits_lock);
    int estate = _Py_atomic_load_int_relaxed(&mj_shared_exits_state);
    if (estate == 1) {
        _PyJitUnwind_Deregister(&mj_shared_exits_unwind);
        _PyJitMemory_Free(&mj_shared_exits_code);
        mj_shared_exits_code = (_PyJitCode){0};
        memset(&mj_shared_exits_tbl, 0, sizeof(mj_shared_exits_tbl));
    }
    _Py_atomic_store_int_release(&mj_shared_exits_state, 0);
    PyMutex_Unlock(&mj_shared_exits_lock);
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && \
    !defined(Py_TRACE_REFS) && !defined(Py_DEBUG) && !defined(Py_STATS) && \
    SIZEOF_VOID_P > 4 && defined(_Py_NO_GC_HEAD) && \
    defined(_Py_COMPACT_ASCII_OBJECT)
#define MJ_HAVE_SHARED_UNICODE_DEALLOC 1
/* Zero-miss r12-indexed freelist push for statically-known exact PyUnicode_Type:
 * avoids saving caller-saved GPRs/XMMs for short compact-ASCII strings, and
 * falls through to the direct tp_dealloc trampoline for longer/interned strings. */
static void
emit_shared_unicode_dealloc_entry(_PyJitAsm *a, JitLabel fallback_lbl)
{
    JitLabel u_miss = _PyJitAsm_NewLabel(a);

    x64_push(a, RAX);
    x64_push(a, RDX);
    _PyJitX64_EmitUnicodeFreelistClose(a, R10, MJ_PIN_TSTATE, u_miss);
    x64_pop(a, RDX);
    x64_pop(a, RAX);
    x64_ret(a);

    _PyJitAsm_BindLabel(a, u_miss);
    x64_pop(a, RDX);
    x64_pop(a, RAX);
    x64_jmp(a, fallback_lbl);
}
#endif

/* Shared trampoline body for _PyJIT_COLD_CALL1:
 * Entered via `call` with R10 = arg0, R11 = int (*fn)(void *).
 * Preserves all allocatable caller-saved regs, sets ZF iff fn(arg0) == 0
 * (leaving the int return value in R11), and returns to the cold site
 * (ret preserves flags). */
static void
emit_call1_trampoline_body(_PyJitAsm *a, uint32_t cfa_on_call,
                           int emit_entry_cfa, uint32_t cold_frame,
                           uint32_t save_off)
{
    assert(_PyJitTarget_CAbi.args[_PyJIT_GPR][0] == RDI);
    x64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    if (emit_entry_cfa) {
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    }
    x64_sub_imm(a, RSP, (int32_t)cold_frame);
    x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + cold_frame);
    _PyJitX64_SaveCallerSavedAt(a, (int32_t)save_off, 0);
    x64_mov_rr(a, RDI, R10);
    x64_call_r64(a, R11);
    x64_mov_rr(a, R11, RAX);
    _PyJitX64_SaveCallerSavedAt(a, (int32_t)save_off, 1);
    x64_add_imm(a, RSP, (int32_t)cold_frame);
    x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    x64_test_r_width(a, R11, 4);
    x64_ret(a);
    x64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
}

static void
mj_emit_shared_dealloc_reg_thunks(_PyJitAsm *a,
                                  const uint32_t offs[2][2][2],
                                  const JitLabel body_lbl[2][2][2],
                                  uint32_t reg_offs[2][2][2][16]
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
                                  , const uint32_t u_offs[2],
                                  const JitLabel u_body_lbl[2],
                                  uint32_t u_reg_offs[2][16]
#endif
                                  )
{
    /* Per-register cold-close entry thunks: `mov r10, reg; jmp body_lbl`
     * saves 3 bytes at every cold-close call site. */
    uint32_t alloc_gprs = _PyJitTarget_Regs[_PyJIT_GPR].allocatable;
    for (int r = 0; r < _PyJIT_TARGET_NGPR && !a->failed; r++) {
        if ((alloc_gprs & BIT(r)) == 0) {
            continue;
        }
        for (int nd = 0; nd < 2 && !a->failed; nd++) {
            for (int r8 = 0; r8 < 2 && !a->failed; r8++) {
                for (int wip = 0; wip < 2 && !a->failed; wip++) {
                    if (r == R10) {
                        reg_offs[nd][r8][wip][r] = offs[nd][r8][wip];
                    }
                    else {
                        reg_offs[nd][r8][wip][r] = a->len;
                        x64_mov_rr(a, R10, r);
                        x64_jmp(a, body_lbl[nd][r8][wip]);
                    }
                }
            }
        }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
        for (int r8 = 0; r8 < 2 && !a->failed; r8++) {
            if (r == R10) {
                u_reg_offs[r8][r] = u_offs[r8];
            }
            else {
                u_reg_offs[r8][r] = a->len;
                x64_mov_rr(a, R10, r);
                x64_jmp(a, u_body_lbl[r8]);
            }
        }
#endif
    }
}

static void
mj_install_shared_dealloc_ptrs(const uint32_t offs[2][2][2],
                               const uint32_t reg_offs[2][2][2][16],
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
                               const uint32_t u_offs[2],
                               const uint32_t u_reg_offs[2][16],
#endif
                               const uint32_t c1_offs[2])
{
    const uint8_t *base = mj_shared_dealloc_code.start;
    for (int nd = 0; nd < 2; nd++) {
        for (int r8 = 0; r8 < 2; r8++) {
            for (int wip = 0; wip < 2; wip++) {
                mj_shared_dealloc_fn[nd][r8][wip] = base + offs[nd][r8][wip];
                for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
                    if (reg_offs[nd][r8][wip][r] != UINT32_MAX) {
                        mj_shared_dealloc_reg_fn[nd][r8][wip][r] =
                            base + reg_offs[nd][r8][wip][r];
                    }
                }
            }
        }
    }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
    for (int r8 = 0; r8 < 2; r8++) {
        mj_shared_unicode_dealloc_fn[r8] = base + u_offs[r8];
        for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
            if (u_reg_offs[r8][r] != UINT32_MAX) {
                mj_shared_unicode_dealloc_reg_fn[r8][r] =
                    base + u_reg_offs[r8][r];
            }
        }
    }
#endif
    for (int r8 = 0; r8 < 2; r8++) {
        mj_shared_call1_fn[r8] = base + c1_offs[r8];
    }
}

static const void *
mj_get_shared_dealloc(int nodrain, int rem8, int with_ip)
{
    int state = _Py_atomic_load_int_acquire(&mj_shared_dealloc_state);
    if (state == 1) {
        return mj_shared_dealloc_fn[nodrain != 0][rem8 != 0][with_ip != 0];
    }
    if (state < 0) {
        return NULL;
    }

    PyMutex_Lock(&mj_shared_dealloc_lock);
    state = _Py_atomic_load_int_relaxed(&mj_shared_dealloc_state);
    if (state == 0) {
        uint32_t cold_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_DeallocSig);
        assert(cold_out == 0);
        uint32_t save_off = cold_out;
        uint32_t cold_raw = save_off + _PyJitCodegen_CallerSavedBytes();

        _PyJitZone zone = {0};
        _PyJitAsm a = {.zone = &zone};
        uint32_t offs[2][2][2] = {{{0}}};
        uint32_t reg_offs[2][2][2][16];
        memset(reg_offs, 0xFF, sizeof(reg_offs));
        JitLabel body_lbl[2][2][2];
        for (int nd = 0; nd < 2; nd++) {
            for (int r8 = 0; r8 < 2; r8++) {
                for (int wip = 0; wip < 2; wip++) {
                    body_lbl[nd][r8][wip] = _PyJitAsm_NewLabel(&a);
                }
            }
        }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
        JitLabel u_body_lbl[2] = { _PyJitAsm_NewLabel(&a), _PyJitAsm_NewLabel(&a) };
        uint32_t u_offs[2] = {0, 0};
        uint32_t u_reg_offs[2][16];
        memset(u_reg_offs, 0xFF, sizeof(u_reg_offs));
#endif
        uint32_t c1_offs[2] = {0, 0};
        for (int nd = 0; nd < 2 && !a.failed; nd++) {
            const void *helper = nd
                ? (const void *)_PyJit_DeallocNoDrain
                : (const void *)_PyJit_DeallocAndDrain;
            for (int r8 = 0; r8 < 2 && !a.failed; r8++) {
                uint32_t rem = r8 ? 8u : 0u;
                uint32_t cold_frame =
                    (uint32_t)_Py_SIZE_ROUND_UP(rem + cold_raw, 16) - rem;
                for (int wip = 0; wip < 2 && !a.failed; wip++) {
                    offs[nd][r8][wip] = a.len;
                    _PyJitAsm_BindLabel(&a, body_lbl[nd][r8][wip]);
                    /* Entered via `call rel32`, so RSP is at return addr (CFA = rsp + 8). */
                    emit_dealloc_trampoline_body(&a, 8u, 0, cold_frame,
                                                 save_off, helper, nd, wip);
                }
            }
        }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
        for (int r8 = 0; r8 < 2 && !a.failed; r8++) {
            while (a.len & 15u) {
                x64_int3(&a);
            }
            u_offs[r8] = a.len;
            _PyJitAsm_BindLabel(&a, u_body_lbl[r8]);
            emit_shared_unicode_dealloc_entry(&a, body_lbl[1][r8][0]);
        }
#endif
        for (int r8 = 0; r8 < 2 && !a.failed; r8++) {
            while (a.len & 15u) {
                x64_int3(&a);
            }
            uint32_t rem = r8 ? 8u : 0u;
            uint32_t cold_frame =
                (uint32_t)_Py_SIZE_ROUND_UP(rem + cold_raw, 16) - rem;
            c1_offs[r8] = a.len;
            emit_call1_trampoline_body(&a, 8u, 0, cold_frame, save_off);
        }
        mj_emit_shared_dealloc_reg_thunks(&a, offs, body_lbl, reg_offs
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
                                          , u_offs, u_body_lbl, u_reg_offs
#endif
                                          );

        _PyJitPlaceOpts opts = {
            .pool = _PyJIT_MEM_HOT,
            .with_unwind = 1,
        };
        if (!a.failed &&
            _PyJitAsm_Place(&a, &opts, &mj_shared_dealloc_code,
                            &mj_shared_dealloc_unwind) == 0) {
            _PyJitUnwind_Register(&mj_shared_dealloc_unwind,
                                  &mj_shared_dealloc_code, NULL,
                                  "py::jit:__mj_dealloc_trampoline");
            mj_install_shared_dealloc_ptrs(offs, reg_offs,
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
                                           u_offs, u_reg_offs,
#endif
                                           c1_offs);
            state = 1;
        }
        else {
            state = -1;
        }
        _PyJitZone_Fini(&zone);
        _Py_atomic_store_int_release(&mj_shared_dealloc_state, state);
    }
    PyMutex_Unlock(&mj_shared_dealloc_lock);
    return state == 1 ? mj_shared_dealloc_fn[nodrain != 0][rem8 != 0][with_ip != 0] : NULL;
}

static void
emit_mj_cold_trampoline(_PyJitCodegen *c, JitLabel label, uint32_t above,
                        uint32_t cold_frame, uint32_t save_off,
                        const void *helper, int nodrain, int with_ip)
{
    /* Entered via intra-unit `call`, so RSP is 8 bytes lower than body frame. */
    uint32_t cfa_on_call = above + c->frame_size + 8;
    _PyJitAsm_BindLabel(&c->a, label);
    emit_dealloc_trampoline_body(&c->a, cfa_on_call, 1, cold_frame,
                                 save_off, helper, nodrain, with_ip);
}

static void
emit_mj_cold_call1_site(_PyJitCodegen *c, const _PyJitColdClose *cc,
                        const void *shared_fn, JitLabel local_lbl)
{
    assert(cc->fn != NULL);
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(cc->label));
    if (cc->reg != R10) {
        x64_mov_rr(&c->a, R10, cc->reg);
    }
    x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)cc->fn);
    if (shared_fn != NULL) {
        x64_call_abs(&c->a, shared_fn);
    }
    else {
        x64_call_rel32_label(&c->a, local_lbl);
    }
    if (cc->exit >= 0) {
        x64_jcc(&c->a, CC_NE, jit_label_from_raw(cc->exit));
    }
    x64_jmp(&c->a, jit_label_from_raw(cc->back));
}

void
_PyMethodTarget_EmitColdCloses(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               const uint8_t *cold_wb_flush,
                               MJTrampolines *tramps)
{
    if (c->ncolds == 0) {
        return;
    }
    uint32_t above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    uint32_t cfa_on_call = above + c->frame_size + 8;
    int rem8 = ((cfa_on_call & 15u) != 0);

    const void *global_fn[2][2] = {
        { mj_get_shared_dealloc(0, rem8, 0), mj_get_shared_dealloc(0, rem8, 1) },
        { mj_get_shared_dealloc(1, rem8, 0), mj_get_shared_dealloc(1, rem8, 1) },
    };
    if (global_fn[0][0] != NULL) {
        const void *unicode_fn = mj_shared_unicode_dealloc_fn[rem8];
        const void *call1_fn = mj_shared_call1_fn[rem8];
        for (int i = 0; i < c->ncolds && !c->a.failed; i++) {
            const _PyJitColdClose *cc = &c->colds[i];
            if (cc->kind == _PyJIT_COLD_CALL1) {
                emit_mj_cold_call1_site(c, cc, call1_fn, JIT_LABEL_NONE);
                continue;
            }
            int32_t pw = cc->ip_word;
            int is_nodrain = !_PyJitClose_ModeDrains(cc->close_mode);
            int is_unicode = cc->typed_hint == _PyJIT_CLOSE_TYPE_UNICODE &&
                             is_nodrain && unicode_fn != NULL && pw < 0;
            int is_safe_dealloc = !_PyJitClose_ModeMayDealloc(cc->close_mode);
            assert(cc->exit < 0);
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(cc->label));
            if (!is_safe_dealloc && cold_wb_flush != NULL && cold_wb_flush[i] != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, m, cold_wb_flush[i]);
            }
            const void *reg_fn = NULL;
            if (cc->reg < _PyJIT_TARGET_NGPR) {
                reg_fn = is_unicode
                    ? mj_shared_unicode_dealloc_reg_fn[rem8][cc->reg]
                    : mj_shared_dealloc_reg_fn[is_nodrain][rem8][pw >= 0][cc->reg];
            }
            if (pw >= 0) {
                mov_word_idx(&c->a, R11, (uint32_t)pw);
            }
            if (reg_fn != NULL) {
                x64_call_abs(&c->a, reg_fn);
            }
            else {
                if (cc->reg != R10) {
                    x64_mov_rr(&c->a, R10, cc->reg);
                }
                x64_call_abs(&c->a, is_unicode ? unicode_fn : global_fn[is_nodrain][pw >= 0]);
            }
            if (!is_safe_dealloc) {
                _PyMethodTarget_ReloadPinnedLocals(c, m);
                if (cc->has_switch_word) {
                    _PyMethodTarget_EmitFastDrainAndCheck(
                        c, m, cc->switch_word, cc->switch_viter_mask, tramps);
                }
            }
            x64_jmp(&c->a, jit_label_from_raw(cc->back));
        }
        return;
    }

    /* Fallback if global shared stub allocation failed: emit local trampolines */
    uint32_t cold_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_DeallocSig);
    assert(cold_out == 0);
    uint32_t save_off = cold_out;
    uint32_t cold_raw = save_off + _PyJitCodegen_CallerSavedBytes();
    uint32_t rem = cfa_on_call & 15u;
    uint32_t cold_frame = (uint32_t)_Py_SIZE_ROUND_UP(rem + cold_raw, 16) - rem;

    JitLabel shared_drain = JIT_LABEL_NONE;
    JitLabel shared_drain_ip = JIT_LABEL_NONE;
    JitLabel shared_nodrain = JIT_LABEL_NONE;
    JitLabel shared_nodrain_ip = JIT_LABEL_NONE;
    JitLabel shared_call1 = JIT_LABEL_NONE;
    for (int i = 0; i < c->ncolds && !c->a.failed; i++) {
        const _PyJitColdClose *cc = &c->colds[i];
        if (cc->kind == _PyJIT_COLD_CALL1) {
            if (!jit_label_is_valid(shared_call1)) {
                shared_call1 = _PyJitAsm_NewLabel(&c->a);
            }
            emit_mj_cold_call1_site(c, cc, NULL, shared_call1);
            continue;
        }
        int32_t pw = cc->ip_word;
        int is_nodrain = !_PyJitClose_ModeDrains(cc->close_mode);
        int is_safe_dealloc = !_PyJitClose_ModeMayDealloc(cc->close_mode);
        JitLabel *target_lbl;
        if (is_nodrain) {
            target_lbl = pw >= 0 ? &shared_nodrain_ip : &shared_nodrain;
        }
        else {
            target_lbl = pw >= 0 ? &shared_drain_ip : &shared_drain;
        }
        if (!jit_label_is_valid(*target_lbl)) {
            *target_lbl = _PyJitAsm_NewLabel(&c->a);
        }
        assert(cc->exit < 0);
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(cc->label));
        if (!is_safe_dealloc && cold_wb_flush != NULL && cold_wb_flush[i] != 0) {
            _PyMethodTarget_FlushPinnedLocals(c, m, cold_wb_flush[i]);
        }
        if (cc->reg != R10) {
            x64_mov_rr(&c->a, R10, cc->reg);
        }
        if (pw >= 0) {
            mov_word_idx(&c->a, R11, (uint32_t)pw);
        }
        x64_call_rel32_label(&c->a, *target_lbl);
        if (!is_safe_dealloc) {
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            if (cc->has_switch_word) {
                _PyMethodTarget_EmitFastDrainAndCheck(
                    c, m, cc->switch_word, cc->switch_viter_mask, tramps);
            }
        }
        x64_jmp(&c->a, jit_label_from_raw(cc->back));
    }
    if (jit_label_is_valid(shared_drain) && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_drain, above, cold_frame, save_off,
                                (const void *)_PyJit_DeallocAndDrain, 0, 0);
    }
    if (jit_label_is_valid(shared_drain_ip) && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_drain_ip, above, cold_frame, save_off,
                                (const void *)_PyJit_DeallocAndDrain, 0, 1);
    }
    if (jit_label_is_valid(shared_nodrain) && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_nodrain, above, cold_frame, save_off,
                                (const void *)_PyJit_DeallocNoDrain, 1, 0);
    }
    if (jit_label_is_valid(shared_nodrain_ip) && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_nodrain_ip, above, cold_frame, save_off,
                                (const void *)_PyJit_DeallocNoDrain, 1, 1);
    }
    if (jit_label_is_valid(shared_call1) && !c->a.failed) {
        _PyJitAsm_BindLabel(&c->a, shared_call1);
        emit_call1_trampoline_body(&c->a, cfa_on_call, 1, cold_frame, save_off);
    }
}

/* ---- Process-wide shared exit trampolines ---- */

static void
emit_dispatch_tail_asm(_PyJitAsm *a)
{
    emit_dispatch_lltrace_guard_asm(a);
    int32_t entries_disp =
        (int32_t)offsetof(_PyCodeExec, jit_entries) - (int32_t)sizeof(_PyCodeExec);
    /* r10 = frame->ir_words */
    x64_load(a, R10, TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    /* r11 = ((_PyCodeExec *)r10 - 1)->jit_entries */
    x64_load(a, R11, R10, NO_INDEX, 1, entries_disp, 8, 0);
    x64_test_rr(a, R11, R11);
    x64_jcc_abs(a, CC_E, (const void *)_PyEval_JitDispatchInterp);
    /* rax = (uintptr_t)next_instr - (uintptr_t)ir_words (byte offset) */
    x64_mov_rr(a, RAX, TAIL_ARG(2));
    x64_sub_rr(a, RAX, R10);
    /* r10 = (uint64_t)((_PyCodeExec *)r10 - 1)->nwords * sizeof(_PyIRWord) */
    int32_t nwords_disp =
        (int32_t)offsetof(_PyCodeExec, nwords) - (int32_t)sizeof(_PyCodeExec);
    x64_load(a, R10, R10, NO_INDEX, 1, nwords_disp, 4, 0);
    x64_shl_imm(a, R10, 3);
    /* Single unsigned compare proves next_instr lies within [ir_words,
     * ir_words + nwords), which also guarantees !IR_IS_STATIC_WORD. */
    x64_cmp_rr(a, RAX, R10);
    x64_jcc_abs(a, CC_AE, (const void *)_PyEval_JitDispatch);
    /* IR_JIT_LEAVE(): ((_PyThreadStateImpl *)tstate)->jit_departing = 0 */
    x64_store_imm32(a, 0, TAIL_ARG(0), NO_INDEX, 1,
                    (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
    emit_dispatch_stats_asm(a);
    /* Tail-call ir_entries[next_instr - ir_words] directly */
    x64_jmp_mem(a, R11, RAX, 1, 0);
}

static void
emit_fast_bail_switch_asm(_PyJitAsm *a)
{
    JitLabel lbl_raise = _PyJitAsm_NewLabel(a);
    JitLabel lbl_disp = _PyJitAsm_NewLabel(a);
    JitLabel lbl_redir = _PyJitAsm_NewLabel(a);
    JitLabel lbl_obs = _PyJitAsm_NewLabel(a);
    JitLabel lbl_trace = _PyJitAsm_NewLabel(a);
    JitLabel lbl_miss = _PyJitAsm_NewLabel(a);
    JitLabel lbl_div = _PyJitAsm_NewLabel(a);

    x64_cmp_r_imm(a, R10, 4, MJ_BAIL_RAISE);
    x64_jcc(a, CC_E, lbl_raise);
    x64_cmp_r_imm(a, R10, 4, MJ_BAIL_DISPATCH);
    x64_jcc(a, CC_E, lbl_disp);
    x64_cmp_r_imm(a, R10, 4, MJ_BAIL_REDIRECT);
    x64_jcc(a, CC_E, lbl_redir);
    x64_cmp_r_imm(a, R10, 4, MJ_BAIL_OBSERVE);
    x64_jcc(a, CC_E, lbl_obs);
    x64_cmp_r_imm(a, R10, 4, MJ_BAIL_TRACE);
    x64_jcc(a, CC_E, lbl_trace);
    x64_load(a, TAIL_ARG(3), TAIL_ARG(2), NO_INDEX, 1, 0, 8, 0);
    x64_cmp_r_imm(a, R10, 4, MJ_BAIL_MISS);
    x64_jcc(a, CC_E, lbl_miss);
    x64_cmp_r_imm(a, R10, 4, MJ_BAIL_DIVERTED);
    x64_jcc(a, CC_E, lbl_div);
    x64_jmp_abs(a, (const void *)_PyEval_JitInterpret);

    _PyJitAsm_BindLabel(a, lbl_miss);
    x64_jmp_abs(a, (const void *)_PyEval_JitMiss);

    _PyJitAsm_BindLabel(a, lbl_div);
    x64_jmp_abs(a, (const void *)_PyEval_JitDiverted);

    _PyJitAsm_BindLabel(a, lbl_redir);
    x64_load(a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    mov_word_idx(a, TAIL_ARG(3), 0);
    x64_jmp_abs(a, (const void *)_PyEval_JitInterpret);

    _PyJitAsm_BindLabel(a, lbl_obs);
    x64_load(a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    mov_word_idx(a, TAIL_ARG(3), 0);
    x64_jmp_abs(a, (const void *)_PyEval_EnterObserving);

    _PyJitAsm_BindLabel(a, lbl_trace);
    mov_word_idx(a, TAIL_ARG(3), 0);
    x64_jmp_reg(a, R8);

    _PyJitAsm_BindLabel(a, lbl_disp);
    mov_word_idx(a, TAIL_ARG(3), 0);
    x64_jmp_abs(a, (const void *)_PyEval_JitDispatch);

    _PyJitAsm_BindLabel(a, lbl_raise);
    mov_word_idx(a, TAIL_ARG(3), 0);
    x64_jmp_abs(a, (const void *)_PyEval_JitProcessError);
}

static void
emit_shared_drain_asm(_PyJitAsm *a, int rem8, int preserve_ret)
{
    assert(_PyJitCodegen_SigOutBytes(&_PyMethodTarget_DrainSig) == 0);
    assert(_PyJitTarget_CAbi.args[_PyJIT_GPR][0] == RDI);
    uint32_t rem = rem8 ? 8u : 0u;
    uint32_t save_bytes = preserve_ret ? 16u : 0u;
    uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(rem + save_bytes, 16) - rem;
    x64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    if (sub > 0) {
        x64_sub_imm(a, RSP, (int32_t)sub);
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 8u + sub);
    }
    if (preserve_ret) {
        x64_store(a, RAX, RSP, NO_INDEX, 1, 0, 8);
        x64_store(a, RDX, RSP, NO_INDEX, 1, 8, 8);
    }
    x64_mov_rr(a, RDI, MJ_PIN_TSTATE);
    x64_call_abs(a, (const void *)_PyJit_DrainFinalizers);
    if (preserve_ret) {
        x64_load(a, RAX, RSP, NO_INDEX, 1, 0, 8, 0);
        x64_load(a, RDX, RSP, NO_INDEX, 1, 8, 8, 0);
    }
    if (sub > 0) {
        x64_add_imm(a, RSP, (int32_t)sub);
        x64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 8u);
    }
    x64_ret(a);
    x64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
}

static const MJSharedExits *
mj_get_shared_exits(void)
{
    int state = _Py_atomic_load_int_acquire(&mj_shared_exits_state);
    if (state == 1) {
        return &mj_shared_exits_tbl;
    }
    if (state < 0) {
        return NULL;
    }

    PyMutex_Lock(&mj_shared_exits_lock);
    state = _Py_atomic_load_int_relaxed(&mj_shared_exits_state);
    if (state == 0) {
        _PyJitZone zone = {0};
        _PyJitAsm a = {.zone = &zone};
        const void *word_tgts[3] = {
            (const void *)_PyEval_JitInterpret,
            (const void *)_PyEval_JitDiverted,
            (const void *)_PyEval_JitMiss,
        };
        uint32_t word_off[3] = {0, 0, 0};
        for (int i = 0; i < 3 && !a.failed; i++) {
            word_off[i] = a.len;
            x64_mov_rr(&a, TAIL_ARG(0), MJ_PIN_TSTATE);
            x64_mov_rr(&a, TAIL_ARG(1), MJ_PIN_FRAME);
            x64_load(&a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                     (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
            x64_lea(&a, TAIL_ARG(2), TAIL_ARG(2), R10, 8, 0);
            x64_load(&a, TAIL_ARG(3), TAIL_ARG(2), NO_INDEX, 1, 0, 8, 0);
            x64_jmp_abs(&a, word_tgts[i]);
        }

        uint32_t disp_off = a.len;
        emit_dispatch_tail_asm(&a);

        uint32_t trace_hot_off = a.len;
        x64_mov_rr(&a, TAIL_ARG(0), MJ_PIN_TSTATE);
        x64_mov_rr(&a, TAIL_ARG(1), MJ_PIN_FRAME);
        x64_load(&a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_lea(&a, TAIL_ARG(2), TAIL_ARG(2), R10, 8, 0);
        x64_mov_rr(&a, TAIL_ARG(3), R11);
        x64_jmp_abs(&a, (const void *)_PyEval_JitTraceHot);

        uint32_t redir_off = a.len;
        x64_mov_rr(&a, TAIL_ARG(0), MJ_PIN_TSTATE);
        x64_mov_rr(&a, TAIL_ARG(1), MJ_PIN_FRAME);
        x64_load(&a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
        mov_word_idx(&a, TAIL_ARG(3), 0);
        x64_jmp_abs(&a, (const void *)_PyEval_JitInterpret);

        uint32_t raise_word_off = a.len;
        x64_mov_rr(&a, R11, R10);
        x64_shr_imm(&a, R11, 16);
        x64_and_imm32(&a, R10, 0xFFFF);
        x64_load(&a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_lea(&a, R10, RAX, R10, 8, 0);

        uint32_t raise_off = a.len;
        x64_store(&a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
        x64_mov_rr(&a, TAIL_ARG(0), MJ_PIN_TSTATE);
        x64_mov_rr(&a, TAIL_ARG(1), MJ_PIN_FRAME);
        x64_load(&a, RAX, TAIL_ARG(0), NO_INDEX, 1,
                 (int32_t)offsetof(_PyThreadStateImpl, eval_activation), 8, 0);
        x64_store(&a, R10, RAX, NO_INDEX, 1,
                  (int32_t)offsetof(_PyEvalActivation, exit_next), 8);
        x64_store(&a, R11, RAX, NO_INDEX, 1,
                  (int32_t)offsetof(_PyEvalActivation, exit_entry), 4);
        x64_mov_rr(&a, TAIL_ARG(2), R10);
        mov_word_idx(&a, TAIL_ARG(3), 0);
        x64_jmp_abs(&a, (const void *)_PyEval_JitProcessError);

        uint32_t fast_bail_off = a.len;
        emit_fast_bail_switch_asm(&a);

        uint32_t drain_off[2][2] = {{0}};
        for (int r8 = 0; r8 < 2 && !a.failed; r8++) {
            for (int pr = 0; pr < 2 && !a.failed; pr++) {
                while (a.len & 15u) {
                    x64_int3(&a);
                }
                drain_off[r8][pr] = a.len;
                emit_shared_drain_asm(&a, r8, pr);
            }
        }

        _PyJitPlaceOpts opts = {
            .pool = _PyJIT_MEM_HOT,
            .with_unwind = 1,
        };
        if (!a.failed &&
            _PyJitAsm_Place(&a, &opts, &mj_shared_exits_code,
                            &mj_shared_exits_unwind) == 0) {
            _PyJitUnwind_Register(&mj_shared_exits_unwind,
                                  &mj_shared_exits_code, NULL,
                                  "py::jit:__mj_exit_trampoline");
            uint8_t *base = mj_shared_exits_code.start;
            for (int i = 0; i < 3; i++) {
                mj_shared_exits_tbl.word_tail[i] = base + word_off[i];
            }
            mj_shared_exits_tbl.dispatch_tail = base + disp_off;
            mj_shared_exits_tbl.trace_hot_tail = base + trace_hot_off;
            mj_shared_exits_tbl.redirect_tail = base + redir_off;
            mj_shared_exits_tbl.raise_word_tail = base + raise_word_off;
            mj_shared_exits_tbl.raise_tail = base + raise_off;
            mj_shared_exits_tbl.fast_bail_tail = base + fast_bail_off;
            for (int r8 = 0; r8 < 2; r8++) {
                for (int pr = 0; pr < 2; pr++) {
                    mj_shared_exits_tbl.drain[r8][pr] = base + drain_off[r8][pr];
                }
            }
            state = 1;
        }
        else {
            state = -1;
        }
        _PyJitZone_Fini(&zone);
        _Py_atomic_store_int_release(&mj_shared_exits_state, state);
    }
    PyMutex_Unlock(&mj_shared_exits_lock);
    return state == 1 ? &mj_shared_exits_tbl : NULL;
}

/* ---- Direct dispatch and shared exit trampolines ---- */

static void
emit_tramp_word(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps,
                int label, const void *target, MJFastBailKind bail_kind)
{
    static_assert(sizeof(_PyIRWord) == 8, "method-JIT tramp_word assumes 8-byte _PyIRWord");
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(label));
    if (_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            int idx = (bail_kind == MJ_BAIL_DIVERTED) ? 1
                    : (bail_kind == MJ_BAIL_MISS) ? 2 : 0;
            if (m->has_fast_entry) {
                tramps->used |= MJ_TRAMP_FAST_RET_BAIL_WORD;
                x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
                uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
                x64_mov_imm(&c->a, RDX, (int64_t)bail_kind);
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail_word));
                x64_patch_short_fwd(&c->a, tail);
            }
            emit_mj_epilogue(c, m);
            x64_jmp_abs(&c->a, sh->word_tail[idx]);
            emit_mj_epilogue_cfi_restore(c);
            return;
        }
    }
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    x64_lea(&c->a, TAIL_ARG(2), TAIL_ARG(2), R10, 8, 0);
    if (m->has_fast_entry) {
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
        x64_store(&c->a, TAIL_ARG(2), MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
        emit_fast_bail_ret(c, tramps, bail_kind);
        x64_patch_short_fwd(&c->a, tail);
    }
    x64_load(&c->a, TAIL_ARG(3), TAIL_ARG(2), NO_INDEX, 1, 0, 8, 0);
    emit_mj_epilogue(c, m);
    x64_jmp_abs(&c->a, target);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_dispatch_body(_PyJitCodegen *c, const _PyJitMethodEmit *m, int entry_zero,
                   int skip_fast_check, int in_tramp, MJTrampolines *tramps)
{
    /* Precondition: TAIL_ARG(1) = target_frame, TAIL_ARG(2) = target_pc.
     * When entry_zero is set, target_pc == target_frame->ir_words (word 0 of a
     * freshly pushed callee frame) and jit_departing is already 0. */
    static_assert(sizeof(_PyIRWord) == sizeof(void *),
                  "method-JIT direct dispatch assumes sizeof(_PyIRWord) == sizeof(void *)");
    static_assert(sizeof(((_PyThreadStateImpl *)0)->jit_departing) == 1,
                  "method-JIT direct dispatch assumes jit_departing is 1 byte");
    static_assert(sizeof(((_PyCodeExec *)0)->nwords) == 4,
                  "method-JIT direct dispatch assumes _PyCodeExec.nwords is 4 bytes");
    if (m->has_fast_entry && !skip_fast_check) {
        if (!in_tramp) {
            tramps->used |= MJ_TRAMP_DISPATCH;
            x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
            x64_jcc(&c->a, CC_NE, jit_label_from_raw(tramps->tramp_dispatch));
        }
        else {
            x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
            uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
            x64_store(&c->a, TAIL_ARG(1), MJ_PIN_TSTATE, NO_INDEX, 1,
                      (int32_t)offsetof(PyThreadState, current_frame), 8);
            x64_store(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                      (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
            emit_fast_bail_ret(c, tramps, MJ_BAIL_DISPATCH);
            x64_patch_short_fwd(&c->a, tail);
        }
    }
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);

    if (in_tramp && !entry_zero) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            x64_jmp_abs(&c->a, sh->dispatch_tail);
            emit_mj_epilogue_cfi_restore(c);
            return;
        }
    }

    /* Direct compiled-to-compiled dispatch fast path (mirrors
     * _PyEval_JitDispatch in Python/ceval_evaluator.h).  After epilogue,
     * CFA = rsp + 8, TAIL_ARG(0..3) = (tstate, frame, next_instr, 0), and
     * RAX, R10, R11 are free scratch registers in all Py_IR_TAIL_CC forms. */
    if (entry_zero) {
        emit_dispatch_lltrace_guard(c);
        int32_t entries_disp =
            (int32_t)offsetof(_PyCodeExec, jit_entries) - (int32_t)sizeof(_PyCodeExec);
        /* TAIL_ARG(2) == frame->ir_words == ((_PyCodeExec *)exec + 1).
         * A compiled _PyCodeExec always has nwords >= 1 and a valid entries[0]. */
        x64_load(&c->a, R11, TAIL_ARG(2), NO_INDEX, 1, entries_disp, 8, 0);
        x64_test_rr(&c->a, R11, R11);
        x64_jcc_abs(&c->a, CC_E, (const void *)_PyEval_JitDispatchInterp);
        emit_dispatch_stats(c);
        x64_jmp_mem(&c->a, R11, NO_INDEX, 1, 0);
        emit_mj_epilogue_cfi_restore(c);
        return;
    }
    emit_dispatch_tail_asm(&c->a);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_dispatch(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps)
{
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_dispatch));
    emit_dispatch_body(c, m, 0, 0, 1, tramps);
}

static void
emit_tramp_trace_hot(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps)
{
    /* r10 = target word index, r11 = slot_ptr */
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_trace_hot));
    if (_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            if (m->has_fast_entry) {
                tramps->used |= MJ_TRAMP_FAST_RET_BAIL_WORD;
                x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
                uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
                x64_mov_imm(&c->a, RDX, (int64_t)MJ_BAIL_INTERPRET);
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail_word));
                x64_patch_short_fwd(&c->a, tail);
            }
            emit_mj_epilogue(c, m);
            x64_jmp_abs(&c->a, sh->trace_hot_tail);
            emit_mj_epilogue_cfi_restore(c);
            return;
        }
    }
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    x64_lea(&c->a, TAIL_ARG(2), TAIL_ARG(2), R10, 8, 0);
    if (m->has_fast_entry) {
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
        x64_store(&c->a, TAIL_ARG(2), MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_INTERPRET);
        x64_patch_short_fwd(&c->a, tail);
    }
    x64_mov_rr(&c->a, TAIL_ARG(3), R11);
    emit_mj_epilogue(c, m);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitTraceHot);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_redirect(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps)
{
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_redirect));
    if (m->has_fast_entry) {
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_REDIRECT);
        x64_patch_short_fwd(&c->a, tail);
    }
    if (_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            emit_mj_epilogue(c, m);
            x64_jmp_abs(&c->a, sh->redirect_tail);
            emit_mj_epilogue_cfi_restore(c);
            return;
        }
    }
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_raise(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps)
{
    /* tramp_raise_word: r10d = exit_word | (exit_entry << 16); unpacks and
     * computes origin_instr = frame->ir_words + exit_word * 8, falling through
     * into tramp_raise (r10 = origin_instr, r11 = exit_entry). */
    static_assert(sizeof(((_PyEvalActivation *)0)->exit_entry) == 4,
                  "_PyEvalActivation.exit_entry must be 4 bytes");
    static_assert(sizeof(_PyIRWord) == 8,
                  "method-JIT tramp_raise_word assumes 8-byte _PyIRWord");
    if (!m->has_fast_entry && _PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            if (tramps->used & MJ_TRAMP_RAISE_WORD) {
                _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
                emit_mj_epilogue(c, m);
                x64_jmp_abs(&c->a, sh->raise_word_tail);
                emit_mj_epilogue_cfi_restore(c);
            }
            if (tramps->used & MJ_TRAMP_RAISE) {
                _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_raise));
                emit_mj_epilogue(c, m);
                x64_jmp_abs(&c->a, sh->raise_tail);
                emit_mj_epilogue_cfi_restore(c);
            }
            return;
        }
    }
    if (tramps->used & MJ_TRAMP_RAISE_WORD) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
        x64_mov_rr(&c->a, R11, R10);
        x64_shr_imm(&c->a, R11, 16);
        x64_and_imm32(&c->a, R10, 0xFFFF);
        x64_load(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_lea(&c->a, R10, RAX, R10, 8, 0);
    }
    if (tramps->used & MJ_TRAMP_RAISE) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_raise));
    }
    /* Publish frame->instr_ptr lazily on the cold error path so non-Python
     * allocating/raising C calls need zero hot-path instr_ptr stores. */
    x64_store(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
              (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_load(&c->a, RAX, TAIL_ARG(0), NO_INDEX, 1,
             (int32_t)offsetof(_PyThreadStateImpl, eval_activation), 8, 0);
    x64_store(&c->a, R10, RAX, NO_INDEX, 1,
              (int32_t)offsetof(_PyEvalActivation, exit_next), 8);
    x64_store(&c->a, R11, RAX, NO_INDEX, 1,
              (int32_t)offsetof(_PyEvalActivation, exit_entry), 4);
    if (m->has_fast_entry) {
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_RAISE);
        x64_patch_short_fwd(&c->a, tail);
    }
    x64_mov_rr(&c->a, TAIL_ARG(2), R10);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitProcessError);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_fast_bail(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps)
{
    /* Entry: RDX = MJFastBailKind, R12 = tstate, caller's return_slot and
     * return_pc already stored by bail_lbl. */
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_fast_bail));
    if (m->has_fast_entry) {
        tramps->used |= MJ_TRAMP_FAST_RET_BAIL;
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        x64_jcc(&c->a, CC_NE, jit_label_from_raw(tramps->tramp_fast_ret_bail));
    }
    /* Root tail-call frame: transfer tstate->current_frame to evaluator.
     * R8 carries the trace entry target on MJ_BAIL_TRACE and must never be
     * clobbered by emit_mj_epilogue or TAIL_ARG setup. */
    assert(!(m->fast_saved_mask & (BIT(R8) | BIT(R10))));
    x64_mov_rr(&c->a, R10, RDX);
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_load(&c->a, TAIL_ARG(1), TAIL_ARG(0), NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
    emit_mj_epilogue(c, m);

    const MJSharedExits *sh = mj_get_shared_exits();
    if (sh != NULL) {
        x64_jmp_abs(&c->a, sh->fast_bail_tail);
        emit_mj_epilogue_cfi_restore(c);
        return;
    }
    emit_fast_bail_switch_asm(&c->a);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_fast_call_post_ret_raw(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                            MJTrampolines *tramps,
                            int reload_lbl, int reload_back_lbl,
                            int is_tuple2, int direct,
                            uint16_t slot0, uint16_t slot1,
                            uint32_t drain_w,
                            int16_t ret_tpl0, int16_t ret_tpl1,
                            int32_t target_bid, int32_t next_bid)
{
    if (m->npinned_locals > 0) {
        static_assert(sizeof(((_PyInterpreterFrame *)0)->flags) == 1,
                      "disturbed check assumes 1-byte flags field");
        x64_test_mem8_imm(&c->a, MJ_PIN_FRAME,
                          (int32_t)offsetof(_PyInterpreterFrame, flags),
                          _PyFRAME_F_DISTURBED);
        if (reload_lbl >= 0) {
            x64_jcc(&c->a, CC_NE, jit_label_from_raw(reload_lbl));
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(reload_back_lbl));
        }
        else {
            uint32_t skip_rl = x64_jcc_short_fwd(&c->a, CC_E);
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            x64_patch_short_fwd(&c->a, skip_rl);
        }
    }
    if (direct) {
        int32_t off0 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                 sizeof(PyValue) * (size_t)slot0);
        x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1, off0, 8);
        if (is_tuple2) {
            int32_t off1 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                     sizeof(PyValue) * (size_t)slot1);
            x64_store(&c->a, RDX, MJ_PIN_FRAME, NO_INDEX, 1, off1, 8);
        }
        (void)drain_w;
        (void)tramps;
    }
    else {
        _PyMethodTarget_StoreTplSlot(c, ret_tpl0, gpr_loc(RAX),
                                     _PyJIT_GPR, 8, 0, 0);
        if (is_tuple2) {
            _PyMethodTarget_StoreTplSlot(c, ret_tpl1, gpr_loc(RDX),
                                         _PyJIT_GPR, 8, 0, 0);
        }
    }
    if (target_bid != next_bid) {
        x64_jmp(&c->a, jit_label_from_raw(m->blocks[target_bid].label));
    }
}

static const int LEAF_ARG_REGS[MJ_LEAF_MAX_ARGS] = { RDI, RSI, RDX, RCX };

static void
emit_leaf_xdup_rax(_PyJitCodegen *c)
{
    if (c->owned_mask_label < 0) {
        c->owned_mask_label = _PyJitAsm_NewLabel(&c->a).id;
    }
    x64_test_r64_rip_label(&c->a, RAX, jit_label_from_raw(c->owned_mask_label));
    uint32_t sk = x64_jcc_short_fwd(&c->a, CC_NE);
    x64_inc_mem(&c->a, RAX, (int32_t)offsetof(PyObject, ob_refcnt),
                (int)sizeof(((PyObject *)0)->ob_refcnt));
#ifdef Py_REF_DEBUG
    x64_load(&c->a, R10, MJ_PIN_TSTATE, NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    x64_inc_mem64(&c->a, R10,
                  (int32_t)offsetof(PyInterpreterState, object_state.reftotal));
#endif
    x64_patch_short_fwd(&c->a, sk);
}

static void
emit_leaf_prologue_regs(_PyJitCodegen *c, uint32_t saved_mask, int npushes,
                        uint32_t frame_size)
{
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    int i = 0;
    for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
        if (saved_mask & BIT(r)) {
            x64_push(&c->a, r);
            i++;
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * i));
            x64_cfi(&c->a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    assert(i == npushes);
    (void)npushes;
    if (frame_size > 0) {
        uint32_t above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)i;
        x64_sub_imm(&c->a, RSP, (int32_t)frame_size);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + frame_size);
    }
}

static void
emit_leaf_epilogue_regs(_PyJitCodegen *c, uint32_t saved_mask, int npushes,
                        uint32_t frame_size)
{
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    if (frame_size > 0) {
        x64_add_imm(&c->a, RSP, (int32_t)frame_size);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * npushes));
    }
    int i = npushes;
    for (int r = _PyJIT_TARGET_NGPR - 1; r >= 0; r--) {
        if (saved_mask & BIT(r)) {
            x64_pop(&c->a, r);
            i--;
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyJIT_TARGET_ENTRY_BYTES + 8 * i));
        }
    }
    assert(i == 0);
}

static void
emit_leaf_epilogue_cfi_restore(_PyJitCodegen *c, uint32_t frame_size, int npushes)
{
    _PyJitX64_EmitEpilogueCfiRestore(&c->a, frame_size, npushes, 0);
}

void
_PyMethodTarget_EmitLeafOuterPrologue(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                      MJTrampolines *tramps, int restore_cie,
                                      uint32_t saved_mask, int npushes,
                                      uint32_t frame_size, int32_t r13_disp,
                                      uint32_t read_slots, int leaf_rec_lbl,
                                      int leaf_bail_early_lbl,
                                      uint32_t *leaf_entry_off)
{
    assert(m->has_leaf_entry);
    if (restore_cie) {
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    }
    *leaf_entry_off = c->a.len;
    if (tramps->leaf_entry_lbl >= 0) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->leaf_entry_lbl));
    }
    x64_endbr64(&c->a);
    if (tramps->leaf_entry_body_lbl >= 0) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->leaf_entry_body_lbl));
    }
#ifdef Py_DEBUG
    x64_test_mem8_imm(&c->a, MJ_PIN_FRAME,
                      (int32_t)offsetof(_PyInterpreterFrame, flags),
                      _PyFRAME_F_LLTRACE);
    x64_jcc(&c->a, CC_NE, jit_label_from_raw(leaf_bail_early_lbl));
#endif
    /* Guard caller->depth < tstate->depth_soft (so child->depth <= depth_soft). */
    x64_load(&c->a, RAX, MJ_PIN_TSTATE, NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, depth_soft), 4, 1);
    x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, depth), 4, 1);
    x64_sub_rr(&c->a, RAX, R10);
    x64_jcc(&c->a, CC_LE, jit_label_from_raw(leaf_bail_early_lbl));

    if (m->leaf_is_recursive) {
        x64_mov_imm(&c->a, R8, MJ_LEAF_MAX_DEPTH);
        x64_cmp_rr(&c->a, RAX, R8);
        x64_cmov(&c->a, CC_L, R8, RAX);
        /* Keep RSP 16-byte aligned at call site so leaf_rec_lbl always sees
         * CFA = rsp + 8 (matching recursive self-calls). */
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_sub_imm(&c->a, RSP, 8);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, _PyJIT_TARGET_ENTRY_BYTES + 8);
        x64_call_rel32_label(&c->a, jit_label_from_raw(leaf_rec_lbl));
        x64_add_imm(&c->a, RSP, 8);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        x64_test_rr(&c->a, RAX, RAX);
        uint32_t bail_ret = x64_jcc_short_fwd(&c->a, CC_E);
        emit_leaf_xdup_rax(c);
        x64_patch_short_fwd(&c->a, bail_ret);
        x64_ret(&c->a);

        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_bail_early_lbl));
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_ret(&c->a);

        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_rec_lbl));
    }

    emit_leaf_prologue_regs(c, saved_mask, npushes, frame_size);
    if (m->leaf_is_recursive) {
        x64_mov_rr(&c->a, R14, R8);
    }
    x64_lea(&c->a, MJ_PIN_FRAME, RSP, NO_INDEX, 1, r13_disp);
#if SIZEOF_VOID_P == 8 && !defined(Py_GIL_DISABLED)
    static_assert(offsetof(_PyInterpreterFrame, f_funcobj) == 16 &&
                  offsetof(_PyInterpreterFrame, slots) == 64,
                  "EmitLeafOuterPrologue fake-frame writes assume f_funcobj at +16 and slots at +64");
#endif
    if (m->leaf_calls_other) {
        /* Initialize fake header depth (R10 still holds caller->depth) and
         * flags so a 1-hop pure-leaf callee's entry checks read valid values. */
        x64_add_imm(&c->a, R10, 1);
        x64_store(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, depth), 4);
#ifdef Py_DEBUG
        x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1,
                        (int32_t)offsetof(_PyInterpreterFrame, flags), 1);
#endif
    }
    if (m->leaf_uses_funcobj) {
        x64_store(&c->a, R9, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, f_funcobj), 8);
    }
    for (uint8_t i = 0; i < m->leaf_argc; i++) {
        x64_store(&c->a, LEAF_ARG_REGS[i], MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * (uint32_t)i), 8);
    }
    uint32_t cfirst = m->exec->const_first;
    uint32_t cend = cfirst + m->exec->nconst;
    for (uint32_t s = m->leaf_argc; s < cfirst && s < m->leaf_nslots; s++) {
        if (read_slots & (1u << s)) {
            x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1,
                            (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * s), 8);
        }
    }
    if (m->exec->const_image != NULL) {
        for (uint32_t s = cfirst; s < cend && s < m->leaf_nslots; s++) {
            if (read_slots & (1u << s)) {
                PyValueBorrow cv = m->exec->const_image[s - cfirst];
                x64_mov_imm(&c->a, RAX, (int64_t)_PyValue_Word(cv));
                x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                          (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * s), 8);
            }
        }
    }
}

void
_PyMethodTarget_EmitLeafReturnBlock(_PyJitCodegen *c, uint16_t ret_slot,
                                    int leaf_ret_lbl, int is_last)
{
    x64_load(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
             (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * (uint32_t)ret_slot),
             8, 0);
    if (!is_last) {
        x64_jmp(&c->a, jit_label_from_raw(leaf_ret_lbl));
    }
}

void
_PyMethodTarget_EmitLeafPollJump(_PyJitCodegen *c, int leaf_bail_lbl,
                                 int tgt_lbl, int next_lbl)
{
    x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                         (int32_t)offsetof(PyThreadState, eval_breaker),
                         (int32_t)_PY_EVAL_EVENTS_MASK);
    x64_jcc(&c->a, CC_NE, jit_label_from_raw(leaf_bail_lbl));
    if (tgt_lbl != next_lbl) {
        x64_jmp(&c->a, jit_label_from_raw(tgt_lbl));
    }
}

static void
emit_leaf_load_fn_and_args(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                           const _PyJitMethodBlockEmit *b, int allow_pinned)
{
    _PyJitLoc lf = c->cur[b->u.dispatch.frame];
    if (b->u.dispatch.leaf_is_bound) {
        _PyJitLoc lp = c->cur[b->u.dispatch.pc];
        if (lp.where == _PyJIT_LOC_GPR && lp.reg == R9) {
            _PyJitTarget_Move(c, gpr_loc(R11), lp, _PyJIT_GPR);
            _PyJitTarget_Move(c, gpr_loc(R9), lf, _PyJIT_GPR);
            x64_mov_rr(&c->a, RDI, R11);
        }
        else {
            _PyJitTarget_Move(c, gpr_loc(R9), lf, _PyJIT_GPR);
            _PyJitTarget_Move(c, gpr_loc(RDI), lp, _PyJIT_GPR);
        }
    }
    else {
        _PyJitTarget_Move(c, gpr_loc(R9), lf, _PyJIT_GPR);
    }
    uint8_t first = b->u.dispatch.leaf_is_bound ? 1 : 0;
    for (uint8_t i = first; i < b->u.dispatch.leaf_argc; i++) {
        uint16_t sl = b->u.dispatch.leaf_arg_slots[i];
        int preg = -1;
        if (allow_pinned) {
            for (int p = 0; p < m->npinned_locals; p++) {
                if (m->pinned_slot[p] == sl) {
                    preg = m->pinned_reg[p];
                    break;
                }
            }
        }
        if (preg >= 0) {
            x64_mov_rr(&c->a, LEAF_ARG_REGS[i], preg);
        }
        else {
            x64_load(&c->a, LEAF_ARG_REGS[i], MJ_PIN_FRAME, NO_INDEX, 1,
                     (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * (uint32_t)sl),
                     8, 0);
        }
    }
}

void
_PyMethodTarget_EmitLeafSelfCall(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                 const _PyJitMethodBlockEmit *b, int leaf_rec_lbl,
                                 int leaf_bail_lbl, int tgt_lbl, int next_lbl)
{
    x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                         (int32_t)offsetof(PyThreadState, eval_breaker),
                         (int32_t)_PY_EVAL_EVENTS_MASK);
    x64_jcc(&c->a, CC_NE, jit_label_from_raw(leaf_bail_lbl));
    emit_leaf_load_fn_and_args(c, m, b, 0);
    x64_lea(&c->a, R8, R14, NO_INDEX, 1, -1);
    x64_test_rr(&c->a, R8, R8);
    x64_jcc(&c->a, CC_E, jit_label_from_raw(leaf_bail_lbl));
    x64_call_rel32_label(&c->a, jit_label_from_raw(leaf_rec_lbl));
    x64_test_rr(&c->a, RAX, RAX);
    x64_jcc(&c->a, CC_E, jit_label_from_raw(leaf_bail_lbl));
    x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
              (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                        8u * (uint32_t)b->u.dispatch.dst_slot),
              8);
    if (tgt_lbl != next_lbl) {
        x64_jmp(&c->a, jit_label_from_raw(tgt_lbl));
    }
}

void
_PyMethodTarget_EmitLeafOtherCall(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  const _PyJitMethodBlockEmit *b, MJTrampolines *tramps,
                                  int leaf_bail_lbl, int tgt_lbl, int next_lbl)
{
    x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                         (int32_t)offsetof(PyThreadState, eval_breaker),
                         (int32_t)_PY_EVAL_EVENTS_MASK);
    x64_jcc(&c->a, CC_NE, jit_label_from_raw(leaf_bail_lbl));
    emit_leaf_load_fn_and_args(c, m, b, 0);
    if (tramps->leaf_fb_ret0_lbl < 0) {
        tramps->leaf_fb_ret0_lbl = _PyJitAsm_NewLabel(&c->a).id;
    }
    uint32_t call_off = c->a.len;
    x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->leaf_fb_ret0_lbl));
    mj_record_call_patch(c, tramps, call_off, tramps->leaf_fb_ret0_lbl,
                         (_PyCodeExec *)b->u.dispatch.leaf_callee_exec,
                         MJ_CALL_PATCH_LEAF_PURE);
    x64_test_rr(&c->a, RAX, RAX);
    x64_jcc(&c->a, CC_E, jit_label_from_raw(leaf_bail_lbl));
    /* Pure-leaf callee xdup'd RAX if it is a counted heap object (its refcnt
     * was >= 1 before the call, so >= 2 now).  Undo that xdup so our own
     * refcount-free leaf body stays strictly borrowed with exact parity. */
    if (c->owned_mask_label < 0) {
        c->owned_mask_label = _PyJitAsm_NewLabel(&c->a).id;
    }
    x64_test_r64_rip_label(&c->a, RAX, jit_label_from_raw(c->owned_mask_label));
    uint32_t sk = x64_jcc_short_fwd(&c->a, CC_NE);
    x64_dec_mem(&c->a, RAX, (int32_t)offsetof(PyObject, ob_refcnt),
                (int)sizeof(((PyObject *)0)->ob_refcnt));
#ifdef Py_REF_DEBUG
    x64_load(&c->a, R10, MJ_PIN_TSTATE, NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    x64_dec_mem64(&c->a, R10,
                  (int32_t)offsetof(PyInterpreterState, object_state.reftotal));
#endif
    x64_patch_short_fwd(&c->a, sk);
    x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
              (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                        8u * (uint32_t)b->u.dispatch.dst_slot),
              8);
    if (tgt_lbl != next_lbl) {
        x64_jmp(&c->a, jit_label_from_raw(tgt_lbl));
    }
}

void
_PyMethodTarget_EmitLeafEpilogues(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  uint32_t saved_mask, int npushes,
                                  uint32_t frame_size, int leaf_ret_lbl,
                                  int leaf_bail_lbl, int leaf_bail_early_lbl)
{
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_ret_lbl));
    if (!m->leaf_is_recursive) {
        emit_leaf_xdup_rax(c);
    }
    emit_leaf_epilogue_regs(c, saved_mask, npushes, frame_size);
    x64_ret(&c->a);
    emit_leaf_epilogue_cfi_restore(c, frame_size, npushes);

    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_bail_lbl));
    x64_xor_rr32(&c->a, RAX, RAX);
    emit_leaf_epilogue_regs(c, saved_mask, npushes, frame_size);
    x64_ret(&c->a);
    emit_leaf_epilogue_cfi_restore(c, frame_size, npushes);

    /* Restore CIE initial rule after leaf_entry body. */
    x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);

    if (!m->leaf_is_recursive) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_bail_early_lbl));
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_ret(&c->a);
    }
}

static void
emit_leaf_call_terminator(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                          const _PyJitMethodBlockEmit *b, MJTrampolines *tramps,
                          int32_t next_bid)
{
    int fb_lbl = m->blocks[b->u.dispatch.leaf_fb_bid].label;
    emit_leaf_load_fn_and_args(c, m, b, 1);
    if (tramps->leaf_fb_ret0_lbl < 0) {
        tramps->leaf_fb_ret0_lbl = _PyJitAsm_NewLabel(&c->a).id;
    }
    uint32_t call_off = c->a.len;
    x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->leaf_fb_ret0_lbl));
    mj_record_call_patch(c, tramps, call_off, tramps->leaf_fb_ret0_lbl,
                         (_PyCodeExec *)b->u.dispatch.leaf_callee_exec,
                         MJ_CALL_PATCH_LEAF);
    x64_test_rr(&c->a, RAX, RAX);
    x64_jcc(&c->a, CC_E, jit_label_from_raw(fb_lbl));
    if (b->u.dispatch.leaf_direct_ret) {
        x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                            8u * (uint32_t)b->u.dispatch.dst_slot),
                  8);
    }
    else {
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl0, gpr_loc(RAX),
                                     _PyJIT_GPR, 8, 0, 0);
    }
    if (b->u.dispatch.ret1_bid != next_bid) {
        x64_jmp(&c->a, jit_label_from_raw(m->blocks[b->u.dispatch.ret1_bid].label));
    }
}

static void
emit_fast_call_terminator(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                          const _PyJitMethodBlockEmit *b, MJTrampolines *tramps,
                          int32_t next_bid)
{
    static_assert(sizeof(((_PyInterpreterFrame *)0)->depth) == 4,
                  "fast_call depth guard assumes 4-byte depth");
    static_assert(sizeof(((_PyInterpreterFrame *)0)->return_slot) == 2,
                  "fast_call return_slot store assumes 2-byte return_slot");
    MJFastCallPlan plan;
    if (_PyMethodTarget_PlanFastCall(c, m, b, tramps, &plan) < 0) {
        return;
    }

    /* Stage 1 (ABI setup): RDI = callee frame; R10 = callee ir_words for
     * indirect calls (if pc is already in RDI, copy it to R10 first). Direct
     * calls omit R10 because call_patches patches the call target directly.
     * Return arrives in RAX (and RDX for tuple2); RAX == 0 signals bailout
     * with reason in RDX. */
    if (plan.direct_callee != NULL) {
        _PyJitTarget_Move(c, gpr_loc(RDI), c->cur[b->u.dispatch.frame], _PyJIT_GPR);
    }
    else if (b->u.dispatch.pc != _PyJIT_NO_REF) {
        _PyJitLoc lf = c->cur[b->u.dispatch.frame];
        _PyJitLoc lp = c->cur[b->u.dispatch.pc];
        if (lp.where == _PyJIT_LOC_GPR && lp.reg == RDI) {
            _PyJitTarget_Move(c, gpr_loc(R10), lp, _PyJIT_GPR);
            _PyJitTarget_Move(c, gpr_loc(RDI), lf, _PyJIT_GPR);
        }
        else {
            _PyJitTarget_Move(c, gpr_loc(RDI), lf, _PyJIT_GPR);
            _PyJitTarget_Move(c, gpr_loc(R10), lp, _PyJIT_GPR);
        }
    }
    else {
        _PyJitTarget_Move(c, gpr_loc(RDI), c->cur[b->u.dispatch.frame], _PyJIT_GPR);
        x64_load(&c->a, R10, RDI, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    }
    /* Stage 2 (pre-call guards): bound native fast-call recursion depth and
     * bypass fast entry when lltrace is active so slow dispatch handles it. */
    x64_load(&c->a, RAX, RDI, NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, depth), 4, 0);
    x64_cmp_r_imm(&c->a, RAX, 4, MJ_FAST_CALL_MAX_DEPTH);
    x64_jcc(&c->a, CC_AE, jit_label_from_raw(plan.fallback_lbl));
#ifdef Py_DEBUG
    x64_test_mem8_imm(&c->a, RDI, (int32_t)offsetof(_PyInterpreterFrame, flags),
                      _PyFRAME_F_LLTRACE);
    x64_jcc(&c->a, CC_NE, jit_label_from_raw(plan.fallback_lbl));
#endif

    /* Stage 3 (mode dispatch): ir_words points immediately past the _PyCodeExec
     * header, so negative t2_disp/fe_disp read jit_fast_entry[_tuple2]. */
    int32_t t2_disp = (int32_t)offsetof(_PyCodeExec, jit_fast_entry_tuple2) -
                      (int32_t)sizeof(_PyCodeExec);
    if (plan.has_tail_t2) {
        /* Only emit an unboxed tuple2 call when this frame itself was entered
         * with fast_mode == 2; otherwise fall back to single-value fast1. */
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 2);
        x64_jcc(&c->a, CC_NE, jit_label_from_raw(plan.try_fast1_lbl));
        if (plan.direct_callee != NULL) {
            uint32_t call_off = c->a.len;
            x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->fast2_fb_ret0_lbl));
            mj_record_call_patch(c, tramps, call_off, tramps->fast2_fb_ret0_lbl,
                                 plan.direct_callee, MJ_CALL_PATCH_FAST2);
        }
        else {
            x64_load(&c->a, R11, R10, NO_INDEX, 1, t2_disp, 8, 0);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, jit_label_from_raw(plan.try_fast1_lbl));
            x64_call_r64(&c->a, R11);
        }
        x64_test_rr(&c->a, RAX, RAX);
        x64_jcc(&c->a, CC_E, jit_label_from_raw(plan.bail_lbl));
        /* Re-check caller's tuple2 entry after return: if unit invalidation
         * cleared it during the call, box (RAX, RDX) at box_t2_lbl instead of
         * forwarding unboxed slots to tail_t2_bid. */
        x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_cmp_mem64_imm8(&c->a, R10, t2_disp, 0);
        x64_jcc(&c->a, CC_E, jit_label_from_raw(plan.box_t2_lbl));
        _PyMethodTarget_ReloadPinnedLocalsIfDisturbed(c, m, tramps, 0);
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl0, gpr_loc(RAX),
                                     _PyJIT_GPR, 8, 0, 0);
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl1, gpr_loc(RDX),
                                     _PyJIT_GPR, 8, 0, 0);
        if (b->u.dispatch.tail_t2_bid != next_bid) {
            x64_jmp(&c->a, jit_label_from_raw(m->blocks[b->u.dispatch.tail_t2_bid].label));
        }
    }
    else if (plan.has_u2) {
        /* Unpack-2 path: call tuple2 fast entry (falling back to fast1 if the
         * callee lacks one) and unpack (RAX, RDX) into the two target slots. */
        if (plan.direct_callee != NULL) {
            uint32_t call_off = c->a.len;
            x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->fast2_fb_ret0_lbl));
            mj_record_call_patch(c, tramps, call_off, tramps->fast2_fb_ret0_lbl,
                                 plan.direct_callee, MJ_CALL_PATCH_FAST2);
        }
        else {
            x64_load(&c->a, R11, R10, NO_INDEX, 1, t2_disp, 8, 0);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, jit_label_from_raw(plan.try_fast1_lbl));
            x64_call_r64(&c->a, R11);
        }
        x64_test_rr(&c->a, RAX, RAX);
        x64_jcc(&c->a, CC_E, jit_label_from_raw(plan.bail_lbl));
        emit_fast_call_post_ret_raw(c, m, tramps, plan.reload_lbl,
                                    plan.reload_back_lbl,
                                    1, b->u.dispatch.direct_ret2,
                                    b->u.dispatch.unpack_slot0,
                                    b->u.dispatch.unpack_slot1,
                                    b->u.dispatch.after_unpack_w,
                                    b->u.dispatch.ret_tpl0,
                                    b->u.dispatch.ret_tpl1,
                                    b->u.dispatch.ret2_bid, next_bid);
    }
    else {
        /* Single-value fast1 path: invoke jit_fast_entry or fall back to
         * tramp_dispatch if the indirect callee has no fast entry yet. */
        if (plan.direct_callee != NULL) {
            uint32_t call_off = c->a.len;
            x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->fast1_fb_ret0_lbl));
            mj_record_call_patch(c, tramps, call_off, tramps->fast1_fb_ret0_lbl,
                                 plan.direct_callee, MJ_CALL_PATCH_FAST1);
        }
        else {
            int32_t fe_disp = (int32_t)offsetof(_PyCodeExec, jit_fast_entry) -
                              (int32_t)sizeof(_PyCodeExec);
            x64_load(&c->a, R11, R10, NO_INDEX, 1, fe_disp, 8, 0);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, jit_label_from_raw(plan.fallback_lbl));
            x64_call_r64(&c->a, R11);
        }
        x64_test_rr(&c->a, RAX, RAX);
        x64_jcc(&c->a, CC_E, jit_label_from_raw(plan.bail_lbl));
        emit_fast_call_post_ret_raw(c, m, tramps, plan.reload_lbl,
                                    plan.reload_back_lbl,
                                    0, b->u.dispatch.direct_ret1,
                                    b->u.dispatch.dst_slot, 0,
                                    b->u.dispatch.ret_w,
                                    b->u.dispatch.ret_tpl0, -1,
                                    b->u.dispatch.ret1_bid, next_bid);
    }
}

static void
emit_tramp_drain(_PyJitCodegen *c, const _PyJitMethodEmit *m, int label, uint32_t above,
                 int preserve_ret)
{
    /* Entered via intra-unit `call`, so RSP is 8 bytes lower than body frame. */
    uint32_t cfa_on_call = above + c->frame_size + 8;
    uint32_t drain_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_DrainSig);
    assert(drain_out != UINT32_MAX);
    uint32_t save_bytes = preserve_ret ? 16u : 0u;
    uint32_t rem = cfa_on_call & 15u;
    uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(rem + drain_out + save_bytes, 16) - rem;

    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(label));
    if (m->npinned_locals == 0) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            x64_jmp_abs(&c->a, sh->drain[rem != 0][preserve_ret != 0]);
            return;
        }
    }
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    if (sub > 0) {
        x64_sub_imm(&c->a, RSP, (int32_t)sub);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    }
    if (preserve_ret) {
        x64_store(&c->a, RAX, RSP, NO_INDEX, 1, (int32_t)drain_out, 8);
        x64_store(&c->a, RDX, RSP, NO_INDEX, 1, (int32_t)(drain_out + 8), 8);
    }
    _PyTraceCallArg arg = value_arg(gpr_loc(MJ_PIN_TSTATE));
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyJit_DrainFinalizers,
                           &_PyMethodTarget_DrainSig, &arg, NULL, &layout) < 0) {
        return;
    }
    _PyMethodTarget_ReloadPinnedLocals(c, m);
    if (preserve_ret) {
        x64_load(&c->a, RAX, RSP, NO_INDEX, 1, (int32_t)drain_out, 8, 0);
        x64_load(&c->a, RDX, RSP, NO_INDEX, 1, (int32_t)(drain_out + 8), 8, 0);
    }
    if (sub > 0) {
        x64_add_imm(&c->a, RSP, (int32_t)sub);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    }
    x64_ret(&c->a);
    x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
}

/* ---- Target-specific block terminators ---- */

void
_PyMethodTarget_EmitTerminator(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               const _PyJitMethodBlockEmit *b, MJTrampolines *tramps,
                               int32_t next_bid, int inline_hot_dispatch,
                               MJSiteEmit *site_emits, uint8_t cur_dirty)
{
    switch (b->term) {
        case MJ_TERM_JUMP_WARM: {
            MJSiteEmit *se = &site_emits[b->u.jump_warm.site_idx];
            assert(!se->emitted);
            se->emitted = 1;
            se->word = b->u.jump_warm.word;
            se->target = b->u.jump_warm.target;
            se->target_bid = b->succ0;
            se->wb_flush = cur_dirty;
            se->poll_lbl = _PyJitAsm_NewLabel(&c->a).id;
            se->hot_lbl = _PyJitAsm_NewLabel(&c->a).id;
            /* 1. Poll check directly on pinned tstate */
            x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                                 (int32_t)offsetof(PyThreadState, eval_breaker),
                                 (int32_t)_PY_EVAL_EVENTS_MASK);
            x64_jcc(&c->a, CC_NE, jit_label_from_raw(se->poll_lbl));
            /* 2. 5-byte OSR gate (NOP5 until trace/test linked -> jmp L_osr_w).
             * Placed before the backedge counter so a linked or armed trace
             * enters directly without decrementing the counter or hitting
             * _PyEval_JitTraceHot (critical under PYTHON_TRACE=exits). */
            se->gate_off = c->a.len;
            x64_nop5(&c->a);
            /* 3. Backedge counter decrement */
            _PyTraceSlot *slot = m->unit->sites[b->u.jump_warm.site_idx].slot;
            x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)slot);
            x64_dec_mem32(&c->a, R11, 0);
            x64_jcc(&c->a, CC_E, jit_label_from_raw(se->hot_lbl));
            /* 4. Inactive OSR bypass target: flush dirty locals + loop backedge jump */
            se->bypass_off = c->a.len;
            uint8_t fl_back = (uint8_t)(cur_dirty & ~m->blocks[b->succ0].wb_mask);
            if (fl_back != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, m, fl_back);
            }
            const _PyJitMethodBlockEmit *hdr = &m->blocks[b->succ0];
            int target_lbl = (hdr->loop_body_label >= 0)
                ? hdr->loop_body_label : hdr->label;
            if (b->succ0 != next_bid || hdr->loop_body_label >= 0) {
                x64_jmp(&c->a, jit_label_from_raw(target_lbl));
            }
            break;
        }
        case MJ_TERM_MATERIALIZE: {
            const MJMatDesc *md = b->u.materialize.desc;
            uint64_t packed_meta =
                ((uint64_t)(md->call_w & 0xFFFFFu)) |
                ((uint64_t)(md->ret_w & 0xFFFFFu) << 20) |
                ((uint64_t)md->return_slot << 40) |
                ((uint64_t)md->flags << 56);
            uint32_t packed_hi = (md->flags & MJ_MAT_F_RAISE)
                ? md->raise_entry : md->origin_cw;
            uint64_t packed_resume =
                ((uint64_t)md->resume_cw) |
                ((uint64_t)packed_hi << 32);
            _PyTraceCallArg args[6] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)md->callee_exec},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)packed_meta},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)packed_resume},
                {_PyTRACE_SRC_STACK_ADDR, {0},
                 (int64_t)(c->spill_base_off + 8u * (uint32_t)md->tpl_base)},
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_MaterializeInlined,
                                       &_PyMethodTarget_MaterializeSig, args, NULL, &layout);
            /* Sync-inlined coroutine materialization can fail on OOM and
             * return NULL with MemoryError set on tstate->current_frame. */
            if (md->flags & (MJ_MAT_F_SYNC_CORO | MJ_MAT_F_CHAIN)) {
                x64_test_rr(&c->a, RAX, RAX);
                JitLabel mat_ok = _PyJitAsm_NewLabel(&c->a);
                x64_jcc(&c->a, CC_NE, mat_ok);
                if (m->has_fast_entry) {
                    x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
                    uint32_t oom_tail = x64_jcc_short_fwd(&c->a, CC_E);
                    emit_fast_bail_ret(c, tramps, MJ_BAIL_RAISE);
                    x64_patch_short_fwd(&c->a, oom_tail);
                }
                x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
                x64_load(&c->a, TAIL_ARG(1), TAIL_ARG(0), NO_INDEX, 1,
                         (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
                x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
                mov_word_idx(&c->a, TAIL_ARG(3), 0);
                emit_mj_epilogue(c, m);
                x64_jmp_abs(&c->a, (const void *)_PyEval_JitProcessError);
                emit_mj_epilogue_cfi_restore(c);
                _PyJitAsm_BindLabel(&c->a, mat_ok);
            }
            /* RAX = materialized child frame. Tail-jump to ProcessError / Miss / Interpret.
             * Non-raise, non-miss drain exits preserve pre-drain instr_ptr for
             * LINE comparison and carry the resume target in child->return_pc. */
            int drain_resume =
                (md->flags & (MJ_MAT_F_DRAIN | MJ_MAT_F_RAISE | MJ_MAT_F_MISS)) ==
                MJ_MAT_F_DRAIN;
            if (m->has_fast_entry) {
                x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
                uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
                MJFastBailKind bk = (md->flags & MJ_MAT_F_RAISE)
                    ? MJ_BAIL_RAISE
                    : (drain_resume
                       ? MJ_BAIL_REDIRECT
                       : ((md->flags & MJ_MAT_F_MISS)
                          ? MJ_BAIL_MISS : MJ_BAIL_INTERPRET));
                emit_fast_bail_ret(c, tramps, bk);
                x64_patch_short_fwd(&c->a, tail);
            }
            x64_mov_rr(&c->a, TAIL_ARG(1), RAX);
            x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
            int32_t pc_off = drain_resume
                ? (int32_t)offsetof(_PyInterpreterFrame, return_pc)
                : (int32_t)offsetof(_PyInterpreterFrame, instr_ptr);
            x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                     pc_off, 8, 0);
            if (md->flags & MJ_MAT_F_RAISE) {
                mov_word_idx(&c->a, TAIL_ARG(3), 0);
                emit_mj_epilogue(c, m);
                x64_jmp_abs(&c->a, (const void *)_PyEval_JitProcessError);
            }
            else {
                x64_load(&c->a, TAIL_ARG(3), TAIL_ARG(2), NO_INDEX, 1, 0, 8, 0);
                emit_mj_epilogue(c, m);
                const void *tgt = (md->flags & MJ_MAT_F_MISS)
                    ? (const void *)_PyEval_JitMiss
                    : (const void *)_PyEval_JitInterpret;
                x64_jmp_abs(&c->a, tgt);
            }
            emit_mj_epilogue_cfi_restore(c);
            break;
        }
        case MJ_TERM_GEN_SUSPEND: {
            /* Direct C-return handoff (state == UINT16_MAX): IR-lowered
             * generator suspend/return already tore down the frame and set
             * tstate->generator_return_kind; just return value in RAX. */
            if (b->u.gen_suspend.state == UINT16_MAX) {
                _PyJitTarget_Move(c, gpr_loc(RAX),
                                    c->loc[b->u.gen_suspend.value],
                                    _PyJIT_GPR);
                emit_mj_epilogue(c, m);
                x64_ret(&c->a);
                emit_mj_epilogue_cfi_restore(c);
                break;
            }
            uint32_t packed = (uint32_t)b->u.gen_suspend.resume_slot |
                              ((uint32_t)b->u.gen_suspend.state << 16);
            _PyTraceCallArg args[5] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)&m->words[b->u.gen_suspend.word + 1]},
                {_PyTRACE_SRC_VALUE, c->loc[b->u.gen_suspend.value], 0},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)packed},
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_SuspendGenerator,
                                       &_PyMethodTarget_GenSuspendSig, args, NULL, &layout);
            /* RAX = resumed consumer frame (NULL on raised observer error). */
            x64_test_rr(&c->a, RAX, RAX);
            JitLabel err_lbl = _PyJitAsm_NewLabel(&c->a);
            x64_jcc(&c->a, CC_E, err_lbl);
            x64_mov_rr(&c->a, TAIL_ARG(1), RAX);
            x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                     (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
            if (!b->is_cold && inline_hot_dispatch) {
                emit_dispatch_body(c, m, 0, 0, 0, tramps);
            }
            else {
                tramps->used |= MJ_TRAMP_DISPATCH;
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_dispatch));
            }
            _PyJitAsm_BindLabel(&c->a, err_lbl);
            x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
            x64_load(&c->a, TAIL_ARG(1), TAIL_ARG(0), NO_INDEX, 1,
                     (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
            mov_word_idx(&c->a, TAIL_ARG(2), 0);
            mov_word_idx(&c->a, TAIL_ARG(3), 0);
            emit_mj_epilogue(c, m);
            x64_jmp_abs(&c->a, (const void *)_PyEval_JitProcessError);
            emit_mj_epilogue_cfi_restore(c);
            break;
        }
        case MJ_TERM_GEN_RETURN: {
            _PyTraceCallArg args[4] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_VALUE, c->loc[b->u.gen_return.value], 0},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)b->u.gen_return.is_empty},
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_GenReturn,
                                       &_PyMethodTarget_GenReturnSig, args, NULL, &layout);
            /* RAX = consumer frame (NULL on raised error). */
            x64_test_rr(&c->a, RAX, RAX);
            JitLabel err_lbl = _PyJitAsm_NewLabel(&c->a);
            x64_jcc(&c->a, CC_E, err_lbl);
            x64_mov_rr(&c->a, TAIL_ARG(1), RAX);
            x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                     (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
            if (!b->is_cold && inline_hot_dispatch) {
                emit_dispatch_body(c, m, 0, 0, 0, tramps);
            }
            else {
                tramps->used |= MJ_TRAMP_DISPATCH;
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_dispatch));
            }
            _PyJitAsm_BindLabel(&c->a, err_lbl);
            x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
            x64_load(&c->a, TAIL_ARG(1), TAIL_ARG(0), NO_INDEX, 1,
                     (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
            mov_word_idx(&c->a, TAIL_ARG(2), 0);
            mov_word_idx(&c->a, TAIL_ARG(3), 0);
            emit_mj_epilogue(c, m);
            x64_jmp_abs(&c->a, (const void *)_PyEval_JitProcessError);
            emit_mj_epilogue_cfi_restore(c);
            break;
        }
        case MJ_TERM_EXIT_INTERPRET:
            mov_word_idx(&c->a, R10, b->u.exit.word);
            tramps->used |= MJ_TRAMP_INTERPRET;
            x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_interpret));
            break;
        case MJ_TERM_EXIT_MISS:
            mov_word_idx(&c->a, R10, b->u.exit.word);
            tramps->used |= MJ_TRAMP_MISS;
            x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_miss));
            break;
        case MJ_TERM_EXIT_RAISE:
            if (!b->u.exit_raise.use_frame_ip &&
                b->u.exit_raise.word <= 0xFFFFu && b->u.exit_raise.entry <= 0xFFFFu) {
                uint32_t packed = b->u.exit_raise.word | (b->u.exit_raise.entry << 16);
                mov_word_idx(&c->a, R10, packed);
                tramps->used |= MJ_TRAMP_RAISE_WORD;
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
            }
            else {
                if (b->u.exit_raise.use_frame_ip) {
                    x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                             (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
                }
                else {
                    x64_mov_imm(&c->a, R10, (int64_t)(uintptr_t)&m->words[b->u.exit_raise.word]);
                }
                x64_mov_imm(&c->a, R11, (int64_t)b->u.exit_raise.entry);
                tramps->used |= MJ_TRAMP_RAISE;
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_raise));
            }
            break;
        case MJ_TERM_EXIT_REDIRECT:
            tramps->used |= MJ_TRAMP_REDIRECT;
            x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_redirect));
            break;
        case MJ_TERM_EXIT_DISPATCH: {
            if (b->u.dispatch.leaf_call && b->u.dispatch.ret1_bid >= 0) {
                emit_leaf_call_terminator(c, m, b, tramps, next_bid);
                break;
            }
            if (b->u.dispatch.fast_call && b->u.dispatch.ret1_bid >= 0) {
                emit_fast_call_terminator(c, m, b, tramps, next_bid);
                break;
            }
            int t1 = TAIL_ARG(1);
            int t2 = TAIL_ARG(2);
            if (b->u.dispatch.pc == _PyJIT_NO_REF) {
                _PyJitTarget_Move(c, gpr_loc(t1), c->loc[b->u.dispatch.frame], _PyJIT_GPR);
                int32_t pc_off = b->u.dispatch.entry_zero
                    ? (int32_t)offsetof(_PyInterpreterFrame, ir_words)
                    : (int32_t)offsetof(_PyInterpreterFrame, instr_ptr);
                x64_load(&c->a, t2, t1, NO_INDEX, 1, pc_off, 8, 0);
            }
            else {
                _PyJitLoc lf = c->loc[b->u.dispatch.frame];
                _PyJitLoc lp = c->loc[b->u.dispatch.pc];
                if (lp.where == _PyJIT_LOC_GPR && lp.reg == t1) {
                    _PyJitTarget_Move(c, gpr_loc(R11), lp, _PyJIT_GPR);
                    _PyJitTarget_Move(c, gpr_loc(t1), lf, _PyJIT_GPR);
                    x64_mov_rr(&c->a, t2, R11);
                }
                else {
                    _PyJitTarget_Move(c, gpr_loc(t1), lf, _PyJIT_GPR);
                    _PyJitTarget_Move(c, gpr_loc(t2), lp, _PyJIT_GPR);
                }
            }
            if (!b->is_cold && (inline_hot_dispatch || b->u.dispatch.entry_zero)) {
                emit_dispatch_body(c, m, b->u.dispatch.entry_zero,
                                   b->has_fast_ret == 1, 0, tramps);
            }
            else {
                tramps->used |= MJ_TRAMP_DISPATCH;
                if (!b->is_cold) {
                    tramps->hot_dispatch_used = 1;
                }
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_dispatch));
            }
            break;
        }
        default:
            Py_UNREACHABLE();
    }
}

/* ---- Divert stubs, OSR site stubs, trampolines, external entries ---- */

uint32_t
_PyMethodTarget_EmitDivertStub(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               uint32_t word, MJTrampolines *tramps,
                               uint8_t wb_flush)
{
    uint32_t off = c->a.len;
    if (wb_flush != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, wb_flush);
    }
    mov_word_idx(&c->a, R10, word);
    tramps->used |= MJ_TRAMP_DIVERTED;
    x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_diverted));
    return off;
}

uint32_t
_PyMethodTarget_EmitDivertToLabel(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  int target_label, uint8_t wb_flush)
{
    uint32_t off = c->a.len;
    if (wb_flush != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, wb_flush);
    }
    x64_jmp(&c->a, jit_label_from_raw(target_label));
    return off;
}

void
_PyMethodTarget_EmitOsrSiteStubs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                 uint32_t site_idx, MJSiteEmit *se,
                                 MJTrampolines *tramps)
{
    /* Poll slow path: run Jump.Warm in evaluator */
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(se->poll_lbl));
    if (se->wb_flush != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
    }
    mov_word_idx(&c->a, R10, se->word);
    tramps->used |= MJ_TRAMP_INTERPRET;
    x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_interpret));
    /* TraceHot slow path: on fast_entry methods or no_ext_entry loop headers,
     * probe _PyTrace_Hot in-frame so rejected/blacklisted roots return
     * straight to the compiled loop header with zero fast_entry demotion, zero
     * caller call-rel32 unpatching, and zero interpreter bailout.  Admitted
     * recording/trace handoffs unwind only the active fast_entry invocation
     * via MJ_BAIL_OBSERVE / MJ_BAIL_TRACE while keeping fast_entry intact. */
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(se->hot_lbl));
    if (m->has_fast_entry ||
        (se->target_bid >= 0 && m->blocks[se->target_bid].no_ext_entry))
    {
        static_assert(_PyTRACE_RESUME == 0,
                      "in-frame TraceHot check assumes _PyTRACE_RESUME == 0");
        if (se->wb_flush != 0) {
            _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
        }
        _PyTraceCallArg args[5] = {
            value_arg(gpr_loc(MJ_PIN_TSTATE)),
            value_arg(gpr_loc(MJ_PIN_FRAME)),
            {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)&m->words[se->target]},
            {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)m->unit->sites[site_idx].slot},
            {_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off},
        };
        _PyTraceCallLayout layout;
        (void)_PyJitCodegen_Call(c, (const void *)_PyTrace_Hot,
                                   &_PyMethodTarget_TraceHotSig, args, NULL, &layout);
        const _PyJitMethodBlockEmit *hdr = &m->blocks[se->target_bid];
        int resume_lbl = (hdr->loop_body_label >= 0)
            ? hdr->loop_body_label : hdr->label;
        x64_test_r_width(&c->a, RAX, 4);
        x64_jcc(&c->a, CC_E, jit_label_from_raw(resume_lbl));
        JitLabel enter_lbl = _PyJitAsm_NewLabel(&c->a);
        x64_cmp_r_imm(&c->a, RAX, 4, _PyTRACE_ENTER);
        x64_jcc(&c->a, CC_E, enter_lbl);
        /* _PyTRACE_RECORD: enter observing evaluator at target word */
        if (m->has_fast_entry) {
            x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
            uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
            x64_mov_imm(&c->a, R10, (int64_t)(uintptr_t)&m->words[se->target]);
            x64_store(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                      (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8);
            emit_fast_bail_ret(c, tramps, MJ_BAIL_OBSERVE);
            x64_patch_short_fwd(&c->a, tail);
        }
        x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
        x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
        x64_mov_imm(&c->a, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
        mov_word_idx(&c->a, TAIL_ARG(3), 0);
        emit_mj_epilogue(c, m);
        x64_jmp_abs(&c->a, (const void *)_PyEval_EnterObserving);
        emit_mj_epilogue_cfi_restore(c);
        /* _PyTRACE_ENTER: transfer directly to compiled trace->entry */
        _PyJitAsm_BindLabel(&c->a, enter_lbl);
        x64_load(&c->a, R8, RSP, NO_INDEX, 1, (int32_t)c->area_off, 8, 0);
        x64_load(&c->a, R8, R8, NO_INDEX, 1,
                 (int32_t)_PyTRACE_ENTRY_OFFSET, 8, 0);
        if (m->has_fast_entry) {
            x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
            uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
            x64_mov_imm(&c->a, R10, (int64_t)(uintptr_t)&m->words[se->target]);
            x64_store(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                      (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
            emit_fast_bail_ret(c, tramps, MJ_BAIL_TRACE);
            x64_patch_short_fwd(&c->a, tail);
        }
        x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
        x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
        x64_mov_imm(&c->a, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
        mov_word_idx(&c->a, TAIL_ARG(3), 0);
        emit_mj_epilogue(c, m);
        x64_jmp_reg(&c->a, R8);
        emit_mj_epilogue_cfi_restore(c);
    }
    else {
        if (se->wb_flush != 0) {
            _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
        }
        mov_word_idx(&c->a, R10, se->target);
        x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)m->unit->sites[site_idx].slot);
        tramps->used |= MJ_TRAMP_TRACE_HOT;
        x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_trace_hot));
    }
    /* OSR trampoline: pop method-JIT frame and jump via patchable rel32.
     * In fast_entry mode, decode the patched rel32 target from jump_end_lbl
     * into R8 and unwind cleanly via MJ_BAIL_TRACE without demoting
     * fast_entry or unpatching callers. */
    se->tramp_off = c->a.len;
    if (se->wb_flush != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
    }
    JitLabel jump_end_lbl = m->has_fast_entry ? _PyJitAsm_NewLabel(&c->a) : JIT_LABEL_NONE;
    if (m->has_fast_entry) {
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
        x64_mov_imm(&c->a, R10, (int64_t)(uintptr_t)&m->words[se->target]);
        x64_store(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
        x64_lea_rip_label(&c->a, R8, jump_end_lbl);
        x64_load(&c->a, R10, R8, NO_INDEX, 1, -4, 4, 1);
        x64_add_rr(&c->a, R8, R10);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_TRACE);
        x64_patch_short_fwd(&c->a, tail);
    }
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    x64_mov_imm(&c->a, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    se->jump_off = x64_jmp_abs_site(&c->a, (const void *)_PyEval_JitDispatch);
    if (jit_label_is_valid(jump_end_lbl)) {
        _PyJitAsm_BindLabel(&c->a, jump_end_lbl);
    }
    emit_mj_epilogue_cfi_restore(c);
}

void
_PyMethodTarget_EmitDispatchTrampoline(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                       MJTrampolines *tramps)
{
    emit_tramp_dispatch(c, m, tramps);
}

static void
emit_tramp_fast_drain(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                      MJTrampolines *tramps, uint32_t above)
{
    /* Entered via intra-unit `call` with R10 = resume_w | (viter_mask << 32).
     * Preserves all allocatable caller-saved GPRs/FPRs across the cold C call
     * when _PyMethodJit_FastDrain returns 0 (continue in compiled code). */
    static_assert(sizeof(_PyIRWord) == 8,
                  "fast_drain trampoline assumes 8-byte _PyIRWord");
    uint32_t cfa_on_call = above + c->frame_size + 8;
    uint32_t drain_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_FastDrainSig);
    assert(drain_out != UINT32_MAX);
    uint32_t save_off = drain_out + 16u;
    uint32_t raw_bytes = save_off + _PyJitCodegen_CallerSavedBytes();
    uint32_t rem = cfa_on_call & 15u;
    uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(rem + raw_bytes, 16) - rem;

    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_fast_drain));
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    if (sub > 0) {
        x64_sub_imm(&c->a, RSP, (int32_t)sub);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    }
    x64_mov_rr32(&c->a, R11, R10);
    x64_store(&c->a, R11, RSP, NO_INDEX, 1, (int32_t)drain_out, 8);
    _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)save_off, 0);
    x64_load(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    x64_lea(&c->a, R11, RAX, R11, 8, 0);
    x64_store(&c->a, R11, RSP, NO_INDEX, 1, (int32_t)(drain_out + 8), 8);
    x64_shr_imm(&c->a, R10, 32);
    _PyTraceCallArg args[5] = {
        value_arg(gpr_loc(MJ_PIN_TSTATE)),
        value_arg(gpr_loc(MJ_PIN_FRAME)),
        value_arg(gpr_loc(R11)),
        {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)m->unit},
        value_arg(gpr_loc(R10)),
    };
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyMethodJit_FastDrain,
                           &_PyMethodTarget_FastDrainSig, args, NULL, &layout) < 0) {
        return;
    }
    JitLabel exit_lbl = _PyJitAsm_NewLabel(&c->a);
    x64_test_r_width(&c->a, RAX, 4);
    x64_jcc(&c->a, CC_NE, exit_lbl);
    _PyJitX64_SaveCallerSavedAt(&c->a, (int32_t)save_off, 1);
    _PyMethodTarget_ReloadPinnedLocals(c, m);
    if (sub > 0) {
        x64_add_imm(&c->a, RSP, (int32_t)sub);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    }
    x64_ret(&c->a);

    _PyJitAsm_BindLabel(&c->a, exit_lbl);
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    JitLabel obs_lbl = _PyJitAsm_NewLabel(&c->a);
    JitLabel raise_lbl = m->has_viters ? _PyJitAsm_NewLabel(&c->a) : JIT_LABEL_NONE;
    if (jit_label_is_valid(raise_lbl)) {
        tramps->used |= MJ_TRAMP_RAISE;
        x64_cmp_r_imm(&c->a, RAX, 4, 3);
        x64_jcc(&c->a, CC_E, raise_lbl);
    }
    x64_cmp_r_imm(&c->a, RAX, 4, 2);
    x64_jcc(&c->a, CC_E, obs_lbl);
    x64_load(&c->a, R10, RSP, NO_INDEX, 1, (int32_t)drain_out, 8, 0);
    x64_add_imm(&c->a, RSP, (int32_t)(sub + 8));
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size);
    x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_interpret));

    if (jit_label_is_valid(raise_lbl)) {
        _PyJitAsm_BindLabel(&c->a, raise_lbl);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
        x64_load(&c->a, R10, RSP, NO_INDEX, 1, (int32_t)(drain_out + 8), 8, 0);
        x64_xor_rr32(&c->a, R11, R11);
        x64_add_imm(&c->a, RSP, (int32_t)(sub + 8));
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size);
        x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_raise));
    }

    _PyJitAsm_BindLabel(&c->a, obs_lbl);
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    x64_load(&c->a, TAIL_ARG(2), RSP, NO_INDEX, 1, (int32_t)(drain_out + 8), 8, 0);
    x64_add_imm(&c->a, RSP, (int32_t)(sub + 8));
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size);
    if (m->has_fast_entry) {
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
        /* frame->return_pc already holds resume_pc from _PyMethodJit_FastDrain. */
        emit_fast_bail_ret(c, tramps, MJ_BAIL_OBSERVE);
        x64_patch_short_fwd(&c->a, tail);
    }
    x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    x64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    x64_jmp_abs(&c->a, (const void *)_PyEval_EnterObserving);
    emit_mj_epilogue_cfi_restore(c);
    x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
}

static void
emit_fast_call_and_drain_stubs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               MJTrampolines *tramps, uint32_t above)
{
    int32_t fe_disp = (int32_t)offsetof(_PyCodeExec, jit_fast_entry) -
                      (int32_t)sizeof(_PyCodeExec);
    for (uint32_t i = 0; i < tramps->nfast_stubs && !c->a.failed; i++) {
        const MJFastCallStub *st = &tramps->fast_stubs[i];
        JitLabel drain1_lbl = _PyJitAsm_NewLabel(&c->a);
        if (st->reload_lbl >= 0) {
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->reload_lbl));
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            x64_jmp(&c->a, jit_label_from_raw(st->reload_back_lbl));
        }
        if (st->try_fast1_lbl >= 0) {
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->try_fast1_lbl));
            if (st->direct_callee != NULL) {
                uint32_t call_off = c->a.len;
                x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->fast1_fb_ret0_lbl));
                mj_record_call_patch(c, tramps, call_off, tramps->fast1_fb_ret0_lbl,
                                     st->direct_callee, MJ_CALL_PATCH_FAST1);
            }
            else {
                x64_load(&c->a, R11, R10, NO_INDEX, 1, fe_disp, 8, 0);
                x64_test_rr(&c->a, R11, R11);
                x64_jcc(&c->a, CC_E, jit_label_from_raw(st->fallback_lbl));
                x64_call_r64(&c->a, R11);
            }
            x64_test_rr(&c->a, RAX, RAX);
            x64_jcc(&c->a, CC_E, jit_label_from_raw(st->bail_lbl));
            emit_fast_call_post_ret_raw(c, m, tramps, -1, -1,
                                        0, st->direct_ret1,
                                        st->dst_slot, 0, st->ret_w,
                                        st->ret_tpl0, -1,
                                        st->ret1_bid, -1);
        }
        if (st->box_t2_lbl >= 0) {
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->box_t2_lbl));
            _PyTraceCallArg args[3] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(RAX)),
                value_arg(gpr_loc(RDX)),
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)mj_fast_box_tuple2_after_drain,
                                       &_PyMethodTarget_BoxTuple2Sig, args, NULL, &layout);
            if (m->npinned_locals > 0) {
                _PyMethodTarget_ReloadPinnedLocals(c, m);
            }
            x64_test_rr(&c->a, RAX, RAX);
            uint32_t ok_box = x64_jcc_short_fwd(&c->a, CC_NE);
            if (st->ret_w <= 0xFFFFu) {
                mov_word_idx(&c->a, R10, st->ret_w);
                tramps->used |= MJ_TRAMP_RAISE_WORD;
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
            }
            else {
                x64_mov_imm(&c->a, R10, (int64_t)(uintptr_t)&m->words[st->ret_w]);
                x64_xor_rr32(&c->a, R11, R11);
                tramps->used |= MJ_TRAMP_RAISE;
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_raise));
            }
            x64_patch_short_fwd(&c->a, ok_box);
            tramps->used |= MJ_TRAMP_FAST_DRAIN | MJ_TRAMP_INTERPRET;
            x64_mov_rr(&c->a, R8, RAX);
            x64_jmp(&c->a, drain1_lbl);
        }
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->fallback_lbl));
        x64_store_imm32(&c->a, (int32_t)st->bail_return_slot, MJ_PIN_FRAME, NO_INDEX, 1,
                        (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
        x64_load(&c->a, TAIL_ARG(2), RDI, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_mov_rr(&c->a, TAIL_ARG(1), RDI);
        x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_dispatch));

        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->bail_lbl));
        x64_cmp_r_imm(&c->a, RDX, 4, MJ_BAIL_FAST_DRAIN_1);
        x64_jcc(&c->a, CC_E, drain1_lbl);
        if (st->box_t2_lbl >= 0) {
            x64_cmp_r_imm(&c->a, RDX, 4, MJ_BAIL_FAST_DRAIN_2);
            uint32_t not_d2 = x64_jcc_short_fwd(&c->a, CC_NE);
            x64_mov_rr(&c->a, RAX, R8);
            x64_mov_rr(&c->a, RDX, R9);
            x64_jmp(&c->a, jit_label_from_raw(st->box_t2_lbl));
            x64_patch_short_fwd(&c->a, not_d2);
        }
        if (st->direct_callee != NULL) {
            x64_cmp_r_imm(&c->a, RDX, 4, MJ_BAIL_FALLBACK);
            x64_jcc(&c->a, CC_E, jit_label_from_raw(st->fallback_lbl));
            if (st->try_fast1_lbl >= 0) {
                x64_cmp_r_imm(&c->a, RDX, 4, MJ_BAIL_TRY_FAST1);
                x64_jcc(&c->a, CC_E, jit_label_from_raw(st->try_fast1_lbl));
            }
        }
        x64_store_imm32(&c->a, (int32_t)st->bail_return_slot, MJ_PIN_FRAME, NO_INDEX, 1,
                        (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
        x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_fast_bail));

        _PyJitAsm_BindLabel(&c->a, drain1_lbl);
        if (st->post_kind == MJ_FC_POST_INIT ||
            st->post_kind == MJ_FC_POST_PROPERTY)
        {
            int32_t off0 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                     sizeof(PyValue) * (size_t)st->bail_return_slot);
            x64_store(&c->a, R8, MJ_PIN_FRAME, NO_INDEX, 1, off0, 8);
            x64_store_imm32(&c->a, (int32_t)st->bail_return_slot, MJ_PIN_FRAME,
                            NO_INDEX, 1,
                            (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
            x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_redirect));
        }
        else if (st->direct_ret1 || st->post_kind == MJ_FC_POST_DISCARD) {
            int32_t off0 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                     sizeof(PyValue) * (size_t)st->dst_slot);
            x64_store(&c->a, R8, MJ_PIN_FRAME, NO_INDEX, 1, off0, 8);
            if (st->viter_mask != 0u) {
                uint64_t packed = (uint64_t)st->ret_w |
                                  ((uint64_t)st->viter_mask << 32);
                x64_mov_imm(&c->a, R10, (int64_t)packed);
            }
            else {
                mov_word_idx(&c->a, R10, st->ret_w);
            }
            x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->tramp_fast_drain));
            int32_t tgt_bid = (st->post_kind == MJ_FC_POST_DISCARD)
                ? m->word_entries[st->ret_w].entry_block
                : st->ret1_bid;
            assert(tgt_bid >= 0);
            x64_jmp(&c->a, jit_label_from_raw(m->blocks[tgt_bid].label));
        }
        else {
            JitLabel deliver_lbl = mj_get_shared_drain_stub(
                c, tramps, MJ_DRAIN_STUB_DELIVER, 0);
            if (!jit_label_is_valid(deliver_lbl)) {
                return;
            }
            uint64_t packed = (uint64_t)st->ret_w |
                              ((uint64_t)st->dst_slot << 32) |
                              ((uint64_t)st->viter_mask << 48);
            x64_mov_imm(&c->a, R10, (int64_t)packed);
            x64_call_rel32_label(&c->a, deliver_lbl);
            assert(m->blocks[st->ret1_bid].term == MJ_TERM_JUMP &&
                   m->blocks[st->ret1_bid].succ0 >= 0);
            x64_jmp(&c->a, jit_label_from_raw(m->blocks[m->blocks[st->ret1_bid].succ0].label));
        }
    }
    if (tramps->fast1_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast1_fb_ret0_lbl));
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size + 8);
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_mov_imm(&c->a, RDX, MJ_BAIL_FALLBACK);
        x64_ret(&c->a);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    }
    if (tramps->fast2_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast2_fb_ret0_lbl));
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size + 8);
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_mov_imm(&c->a, RDX, MJ_BAIL_TRY_FAST1);
        x64_ret(&c->a);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    }
    if (tramps->leaf_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->leaf_fb_ret0_lbl));
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size + 8);
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_ret(&c->a);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    }
    for (uint32_t i = 0; i < tramps->ndrain_stubs && !c->a.failed; i++) {
        const MJFastDrainStub *ds = &tramps->drain_stubs[i];
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(ds->stub_lbl));
        if (ds->back_lbl == MJ_DRAIN_STUB_RET_BAIL) {
            x64_mov_rr(&c->a, R8, RAX);
            if (ds->resume_w == MJ_BAIL_FAST_DRAIN_2) {
                x64_mov_rr(&c->a, R9, RDX);
            }
            x64_mov_imm(&c->a, RDX, (int64_t)ds->resume_w);
            x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail));
        }
        else if (ds->back_lbl == MJ_DRAIN_STUB_DELIVER) {
            /* Intra-unit call: R10 = ret_w | (dst_slot << 32) | (viter_mask << 48),
             * R8 = retval.  Drain callee finalizers before writing retval into
             * slots[dst_slot] and closing old, then tail-jump to tramp_fast_drain
             * with R10 = ret_w | (viter_mask << 32). */
            uint32_t cfa_on_call = above + c->frame_size + 8;
            uint32_t rem = cfa_on_call & 15u;
            uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(rem + 16u, 16) - rem;
            x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
            if (sub > 0) {
                x64_sub_imm(&c->a, RSP, (int32_t)sub);
                x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
            }
            x64_mov_rr32(&c->a, RAX, R10);
            x64_shr_imm(&c->a, R10, 32);
            x64_mov_rr(&c->a, R11, R10);
            x64_shr_imm(&c->a, R11, 16);
            x64_shl_imm(&c->a, R11, 32);
            x64_or_rr(&c->a, RAX, R11);
            x64_store(&c->a, RAX, RSP, NO_INDEX, 1, 0, 8);
            x64_and_imm(&c->a, R10, 0xffff);
            _PyTraceCallArg dargs[4] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                value_arg(gpr_loc(R10)),
                value_arg(gpr_loc(R8)),
            };
            _PyTraceCallLayout dlayout;
            (void)_PyJitCodegen_Call(c, (const void *)mj_fast_deliver_and_close,
                                     &FAST_DELIVER_SIG, dargs, NULL, &dlayout);
            x64_load(&c->a, R10, RSP, NO_INDEX, 1, 0, 8, 0);
            if (sub > 0) {
                x64_add_imm(&c->a, RSP, (int32_t)sub);
                x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
            }
            x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_fast_drain));
            x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        }
        else if (ds->back_lbl == MJ_DRAIN_STUB_RELOAD_PINNED) {
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            x64_jmp(&c->a, jit_label_from_raw((int)ds->resume_w));
        }
        else {
            if (ds->viter_mask != 0u) {
                uint64_t packed = (uint64_t)ds->resume_w |
                                  ((uint64_t)ds->viter_mask << 32);
                x64_mov_imm(&c->a, R10, (int64_t)packed);
            }
            else {
                mov_word_idx(&c->a, R10, ds->resume_w);
            }
            x64_call_rel32_label(&c->a, jit_label_from_raw(tramps->tramp_fast_drain));
            x64_jmp(&c->a, jit_label_from_raw(ds->back_lbl));
        }
    }
}

void
_PyMethodTarget_EmitOutlinedExits(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  MJTrampolines *tramps,
                                  const _PyJitMethodOutlinedExit *exits,
                                  const int *exit_labels, uint32_t nexits)
{
    for (uint32_t i = 0; i < nexits && !c->a.failed; i++) {
        int lbl = exit_labels[i];
        if (lbl < 0) {
            continue;
        }
        const _PyJitMethodOutlinedExit *ex = &exits[i];
        if (ex->kind == MJ_OUTLINED_EXIT_REDIRECT) {
            tramps->used |= MJ_TRAMP_REDIRECT;
            continue;
        }
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(lbl));
        switch (ex->kind) {
            case MJ_OUTLINED_EXIT_INTERPRET:
                mov_word_idx(&c->a, R10, ex->word);
                tramps->used |= MJ_TRAMP_INTERPRET;
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_interpret));
                break;
            case MJ_OUTLINED_EXIT_MISS:
                mov_word_idx(&c->a, R10, ex->word);
                tramps->used |= MJ_TRAMP_MISS;
                x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_miss));
                break;
            case MJ_OUTLINED_EXIT_RAISE:
                if (!ex->use_frame_ip &&
                    ex->word <= 0xFFFFu && ex->entry <= 0xFFFFu)
                {
                    uint32_t packed = ex->word | (ex->entry << 16);
                    mov_word_idx(&c->a, R10, packed);
                    tramps->used |= MJ_TRAMP_RAISE_WORD;
                    x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
                }
                else {
                    if (ex->use_frame_ip) {
                        x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                                 (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
                    }
                    else {
                        x64_mov_imm(&c->a, R10,
                                    (int64_t)(uintptr_t)&m->words[ex->word]);
                    }
                    x64_mov_imm(&c->a, R11, (int64_t)ex->entry);
                    tramps->used |= MJ_TRAMP_RAISE;
                    x64_jmp(&c->a, jit_label_from_raw(tramps->tramp_raise));
                }
                break;
            default:
                Py_UNREACHABLE();
        }
    }
}

void
_PyMethodTarget_EmitTrampolines(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                MJTrampolines *tramps,
                                uint32_t above, int emit_dispatch)
{
    emit_fast_call_and_drain_stubs(c, m, tramps, above);
    if (tramps->used & MJ_TRAMP_FAST_DRAIN) {
        emit_tramp_fast_drain(c, m, tramps, above);
    }
    if (tramps->used & MJ_TRAMP_FAST_BAIL) {
        emit_tramp_fast_bail(c, m, tramps);
    }
    if (tramps->used & MJ_TRAMP_INTERPRET) {
        emit_tramp_word(c, m, tramps, tramps->tramp_interpret,
                        (const void *)_PyEval_JitInterpret, MJ_BAIL_INTERPRET);
    }
    if (tramps->used & MJ_TRAMP_DIVERTED) {
        emit_tramp_word(c, m, tramps, tramps->tramp_diverted,
                        (const void *)_PyEval_JitDiverted, MJ_BAIL_DIVERTED);
    }
    if (tramps->used & MJ_TRAMP_MISS) {
        emit_tramp_word(c, m, tramps, tramps->tramp_miss,
                        (const void *)_PyEval_JitMiss, MJ_BAIL_MISS);
    }
    if (emit_dispatch && (tramps->used & MJ_TRAMP_DISPATCH)) {
        emit_tramp_dispatch(c, m, tramps);
    }
    if (tramps->used & MJ_TRAMP_TRACE_HOT) {
        emit_tramp_trace_hot(c, m, tramps);
    }
    if (tramps->used & MJ_TRAMP_REDIRECT) {
        emit_tramp_redirect(c, m, tramps);
    }
    if (tramps->used & (MJ_TRAMP_RAISE | MJ_TRAMP_RAISE_WORD)) {
        emit_tramp_raise(c, m, tramps);
    }
    if (tramps->used & MJ_TRAMP_FAST_RET_BAIL_WORD) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail_word));
        x64_load(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_lea(&c->a, RAX, RAX, R10, 8, 0);
        x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    }
    if (tramps->used & (MJ_TRAMP_FAST_RET_BAIL | MJ_TRAMP_FAST_RET_BAIL_WORD)) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail));
        x64_xor_rr32(&c->a, RAX, RAX);
        emit_mj_ret_epilogue(c, m);
        x64_ret(&c->a);
        emit_mj_epilogue_cfi_restore(c);
    }
    if (tramps->used & MJ_TRAMP_DRAIN) {
        emit_tramp_drain(c, m, tramps->tramp_drain, above, 0);
    }
    if (tramps->used & MJ_TRAMP_DRAIN_PRESERVE) {
        emit_tramp_drain(c, m, tramps->tramp_drain_preserve, above, 1);
    }
    if ((tramps->double_offset_lbl >= 0 || tramps->int_base_lbl >= 0) &&
        !c->a.failed) {
        while (_PyJitAsm_SectionLen(&c->a) % 8 != 0) {
            x64_int3(&c->a);
        }
        if (tramps->double_offset_lbl >= 0) {
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->double_offset_lbl));
            _PyJitAsm_Emit64(&c->a, (uint64_t)Py_DOUBLE_OFFSET);
        }
        if (tramps->int_base_lbl >= 0) {
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->int_base_lbl));
            _PyJitAsm_Emit64(&c->a, (uint64_t)Py_INT_BASE);
        }
    }
}

void
_PyMethodTarget_EmitExternalEntries(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                    const MJTrampolines *tramps,
                                    int needs_prologue, int w0_inline,
                                    int inline_rest_prologues, uint32_t above,
                                    const uint8_t *hot_entry, int hot_pass,
                                    int *shared_prologue_emitted,
                                    uint32_t *entry_off)
{
    /* Restore CIE initial rule: CFA = rsp + 8, rip at CFA - 8, no saved regs. */
    int n_need_sp = 0;
    if (needs_prologue) {
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        for (uint32_t w = 0; w < m->nwords; w++) {
            if ((w == 0 && w0_inline) || entry_off[w] != UINT32_MAX) {
                continue;
            }
            if ((hot_entry != NULL && hot_entry[w] != 0) != (hot_pass != 0)) {
                continue;
            }
            if (m->word_entries[w].is_head && m->word_entries[w].lowered &&
                m->word_entries[w].want_ext_entry &&
                m->word_entries[w].entry_block >= 0 &&
                !m->blocks[m->word_entries[w].entry_block].no_ext_entry) {
                n_need_sp++;
            }
        }
    }
    /* Inline prologues on hot external resume entries (zero extra branch),
     * but share one compact shared_prologue across cold external entries when
     * >= 2 cold entries need a prologue (cuts cold entry size & CFI by ~2x). */
    int inline_this_pass = inline_rest_prologues &&
        (hot_pass || (!*shared_prologue_emitted && n_need_sp < 2));
    if (needs_prologue && !*shared_prologue_emitted && !inline_this_pass &&
        n_need_sp > 0) {
        _PyMethodTarget_EmitSharedPrologue(c, m, tramps->shared_prologue);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        *shared_prologue_emitted = 1;
    }
    uint32_t interpret_stub_off = UINT32_MAX;
    for (uint32_t w = 0; w < m->nwords && !c->a.failed; w++) {
        if ((w == 0 && w0_inline) || entry_off[w] != UINT32_MAX) {
            continue;
        }
        if ((hot_entry != NULL && hot_entry[w] != 0) != (hot_pass != 0)) {
            continue;
        }
        if (!m->word_entries[w].is_head) {
            continue;
        }
        if (!m->word_entries[w].lowered ||
            !m->word_entries[w].want_ext_entry ||
            m->word_entries[w].entry_block < 0 ||
            m->blocks[m->word_entries[w].entry_block].no_ext_entry)
        {
            /* Pruned, unlowered, or merged interior word: share one 9-byte
             * cold stub; _PyMethodJit_DivertWord() updates mutable
             * unit->entries[w] atomically to _PyEval_JitDiverted. */
            if (interpret_stub_off == UINT32_MAX) {
                interpret_stub_off = c->a.len;
                x64_endbr64(&c->a);
                x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);
            }
            entry_off[w] = interpret_stub_off;
            continue;
        }
        entry_off[w] = c->a.len;
        x64_endbr64(&c->a);
        if (!needs_prologue) {
            x64_jmp(&c->a, jit_label_from_raw(m->blocks[m->word_entries[w].entry_block].label));
        }
        else if (inline_this_pass) {
            uint32_t total = c->frame_size +
                (_PyJitX64_SavedRegs(&_PyJitTarget_TailAbi) == 0
                 ? 8u * (uint32_t)c->npushes : 0u);
            if (total > 0) {
                x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
                x64_sub_imm(&c->a, RSP, (int32_t)total);
                x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size);
            }
            if (m->has_fast_entry) {
                x64_store_imm32(&c->a, 0, RSP, NO_INDEX, 1,
                                (int32_t)m->fast_mode_off, 1);
            }
            x64_mov_rr(&c->a, MJ_PIN_TSTATE, TAIL_ARG(0));
            x64_mov_rr(&c->a, MJ_PIN_FRAME, TAIL_ARG(1));
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            emit_seed_pinned_owned_mask(c, m);
            emit_seed_entry_epoch(c, m);
            x64_jmp(&c->a, jit_label_from_raw(m->blocks[m->word_entries[w].entry_block].label));
            if (total > 0) {
                x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
            }
        }
        else {
            x64_lea_rip_label(&c->a, RAX, jit_label_from_raw(m->blocks[m->word_entries[w].entry_block].label));
            x64_jmp(&c->a, jit_label_from_raw(tramps->shared_prologue));
        }
    }
}

/* Native C -> fast_entry ABI bridge (declared in pycore_jit_method.h):
 *   rdi = tstate, rsi = child_frame, rdx = entry_frame,
 *   rcx = fast_entry, r8 = out_bail, r9 = out_aux.
 * Pins X64_PIN_TSTATE (r12) = tstate and X64_PIN_FRAME (r13) = entry_frame,
 * invokes fast_entry(child_frame), and on bailout (rax == 0) stores
 * *out_bail = rdx (MJFastBailKind) and *out_aux = r8 (drain_val / trace_entry).
 * Keep out_bail/out_aux on the stack (never in r14/r15): under preserve_none,
 * TAIL_ARG(2..3) alias r14/r15 and cold bail trampolines write next_instr
 * into TAIL_ARG(2) before returning via tramp_fast_ret_bail, even when
 * fast_saved_mask omits r14/r15. */
__asm__(
    "    .text\n"
    "    .globl _PyMethodTarget_EnterFastFromC\n"
    "    .hidden _PyMethodTarget_EnterFastFromC\n"
    "    .type _PyMethodTarget_EnterFastFromC, @function\n"
    "    .p2align 4\n"
    "_PyMethodTarget_EnterFastFromC:\n"
    "    .cfi_startproc\n"
    "    endbr64\n"
    "    pushq %rbp\n"
    "    .cfi_def_cfa_offset 16\n"
    "    .cfi_offset %rbp, -16\n"
    "    movq %rsp, %rbp\n"
    "    .cfi_def_cfa_register %rbp\n"
    "    pushq %rbx\n"
    "    .cfi_offset %rbx, -24\n"
    "    pushq %r12\n"
    "    .cfi_offset %r12, -32\n"
    "    pushq %r13\n"
    "    .cfi_offset %r13, -40\n"
    "    pushq %r14\n"
    "    .cfi_offset %r14, -48\n"
    "    pushq %r15\n"
    "    .cfi_offset %r15, -56\n"
    "    pushq %r8\n"
    "    pushq %r9\n"
    "    subq $8, %rsp\n"
    "    movq %rdi, %r12\n"
    "    movq %rdx, %r13\n"
    "    movq %rsi, %rdi\n"
    "    callq *%rcx\n"
    "    testq %rax, %rax\n"
    "    jnz 1f\n"
    "    movq -48(%rbp), %rcx\n"
    "    movq %rdx, (%rcx)\n"
    "    movq -56(%rbp), %rcx\n"
    "    movq %r8, (%rcx)\n"
    "1:\n"
    "    addq $24, %rsp\n"
    "    popq %r15\n"
    "    popq %r14\n"
    "    popq %r13\n"
    "    popq %r12\n"
    "    popq %rbx\n"
    "    popq %rbp\n"
    "    .cfi_def_cfa %rsp, 8\n"
    "    ret\n"
    "    .cfi_endproc\n"
    "    .size _PyMethodTarget_EnterFastFromC, .-_PyMethodTarget_EnterFastFromC\n");

#endif  /* _PY_JIT_SUPPORTED */
