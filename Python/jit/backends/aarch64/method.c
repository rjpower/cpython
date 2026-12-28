/*
 * AArch64 implementation of the Method-JIT target emission contract defined in
 * jit_method_target.h: word entries, body gates, fast/leaf entries, OSR stubs,
 * terminators, and shared exit trampolines built over asm.h and masm.h.
 *
 * Generated method code maintains 16-byte SP alignment, valid FP/LR frame
 * chains, pinned tstate/frame registers in x20/x21, and DWARF CFI rows for
 * every prologue/epilogue path. Target-neutral CFG lowering lives in
 * method/codegen.c and shared AArch64 primitives live in masm.c.
 */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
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

#define MJ_PIN_TSTATE A64_PIN_TSTATE
#define MJ_PIN_FRAME  A64_PIN_FRAME

/* Sentinel back_lbl tags in MJTrampolines.drain_stubs for shared cold stubs. */
#define MJ_DRAIN_STUB_RET_BAIL      (-1)
#define MJ_DRAIN_STUB_DELIVER       (-2)
#define MJ_DRAIN_STUB_RELOAD_PINNED (-3)

/* C signature for AArch64-local fast-deliver helper. */
static const _PyTraceCSig FAST_DELIVER_SIG = {
    4, 0, {{0}},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_INT(2, 0), _PyTRACE_CS_INT(8, 0)}
};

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

/* ---- Pinned locals & target policy hooks ---- */

int
_PyMethodTarget_PinLocalReg(int pin_idx)
{
    static const int regs[MJ_MAX_PINNED_LOCALS] = { A64_X26, A64_X27, A64_X28 };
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
    /* AArch64 tests Py_OWNED_MASK directly via immediate bit-test (TST/TBNZ)
     * without reserving a callee-saved GPR. */
    (void)pin_idx;
    return -1;
}

void
_PyMethodTarget_ReloadPinnedLocals(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    for (int i = 0; i < m->npinned_locals; i++) {
        int32_t disp = (int32_t)offsetof(_PyInterpreterFrame, slots) +
                       8 * (int32_t)m->pinned_slot[i];
        a64_load(&c->a, m->pinned_reg[i], MJ_PIN_FRAME, disp, 8, 0);
    }
}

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
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_FRAME,
             (int32_t)offsetof(_PyInterpreterFrame, flags), 1, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PyFRAME_F_DISTURBED);
    if (is_cold || tramps == NULL) {
        uint32_t skip_rl = a64_b_cond_fwd(&c->a, A64_CC_EQ);
        _PyMethodTarget_ReloadPinnedLocals(c, m);
        a64_patch_fwd(&c->a, skip_rl);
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
    a64_b_cond(&c->a, A64_CC_NE, stub_lbl);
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
        a64_store(&c->a, m->pinned_reg[i], MJ_PIN_FRAME, disp, 8);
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
    a64_load(&c->a, A64_SCRATCH0, MJ_PIN_FRAME, sdisp, 8, 0);
    a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME, ddisp, 8);
}

void
_PyMethodTarget_EmitFrameSlotStoreLoc(_PyJitCodegen *c, uint16_t dst_slot,
                                      _PyJitLoc src_loc, int is_const,
                                      int64_t const_val)
{
    int32_t disp = (int32_t)offsetof(_PyInterpreterFrame, slots) +
                   8 * (int32_t)dst_slot;
    if (is_const) {
        if (const_val == 0) {
            a64_store(&c->a, A64_ZR, MJ_PIN_FRAME, disp, 8);
        }
        else {
            a64_mov_imm(&c->a, A64_SCRATCH0, const_val);
            a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME, disp, 8);
        }
        return;
    }
    if (src_loc.where == _PyJIT_LOC_GPR) {
        a64_store(&c->a, src_loc.reg, MJ_PIN_FRAME, disp, 8);
        return;
    }
    _PyJitTarget_Move(c, gpr_loc(A64_SCRATCH0), src_loc, _PyJIT_GPR);
    a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME, disp, 8);
}

void
_PyMethodTarget_LoadPinnedToLoc(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                int pin_idx, _PyJitLoc dst_loc)
{
    assert(pin_idx >= 0 && pin_idx < m->npinned_locals);
    if (dst_loc.where == _PyJIT_LOC_NONE) {
        return;
    }
    _PyJitTarget_Move(c, dst_loc, gpr_loc(m->pinned_reg[pin_idx]), _PyJIT_GPR);
}

void
_PyMethodTarget_SyncPinnedStore(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                int pin_idx, _PyJitLoc val_loc)
{
    assert(pin_idx >= 0 && pin_idx < m->npinned_locals);
    _PyJitTarget_Move(c, gpr_loc(m->pinned_reg[pin_idx]), val_loc, _PyJIT_GPR);
}

static inline int
tail_only_saves_fp_lr(void)
{
    return _PyJitA64_SavedRegs(&_PyJitTarget_TailAbi) ==
           (BIT(A64_FP) | BIT(A64_LR));
}

int
_PyMethodTarget_NeedsSharedPrologue(const _PyJitCodegen *c,
                                    const _PyJitMethodEmit *m)
{
    return c->frame_size != 0 || c->npushes != 0 || m->npinned_locals != 0 ||
           TAIL_ARG(0) != MJ_PIN_TSTATE || TAIL_ARG(1) != MJ_PIN_FRAME;
}

int
_PyMethodTarget_CanInlineHotDispatch(const _PyJitCodegen *c,
                                     uint32_t hot_dispatch_count)
{
    return tail_only_saves_fp_lr() || c->npushes == 0 || hot_dispatch_count == 1;
}

int
_PyMethodTarget_CanInlineRestPrologues(const _PyJitCodegen *c, uint32_t above)
{
    return tail_only_saves_fp_lr() &&
           above + c->frame_size <= A64_STACK_PROBE_PAGE;
}

/* ---- Build-mode helpers (stats, debug lltrace, small utilities) ---- */

static inline void
emit_dispatch_stats_asm(_PyJitAsm *a)
{
#ifdef Py_STATS
    static_assert(sizeof(((PyInterpreterState *)0)->ceval.jit_switches) == 8,
                  "method-JIT direct dispatch assumes jit_switches is 8 bytes");
    a64_load(a, A64_SCRATCH0, TAIL_ARG(0),
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    int32_t off = (int32_t)offsetof(PyInterpreterState, ceval.jit_switches);
    a64_load(a, A64_SCRATCH1, A64_SCRATCH0, off, 8, 0);
    a64_add_imm(a, A64_SCRATCH1, A64_SCRATCH1, 1);
    a64_store(a, A64_SCRATCH1, A64_SCRATCH0, off, 8);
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
    a64_load(a, A64_SCRATCH1, TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, flags), 1, 0);
    a64_tst_imm(a, A64_SCRATCH1, (uint64_t)_PyFRAME_F_LLTRACE);
    a64_b_cond_abs(a, A64_CC_NE, (const void *)_PyEval_JitDispatch);
#else
    (void)a;
#endif
}

static inline void
emit_dispatch_lltrace_guard(_PyJitCodegen *c)
{
    emit_dispatch_lltrace_guard_asm(&c->a);
}

static inline void
emit_test_fast_mode_eq(_PyJitAsm *a, uint32_t fast_mode_off, int imm)
{
    a64_load(a, A64_SCRATCH1, A64_SP, (int32_t)fast_mode_off, 1, 0);
    a64_cmp_imm(a, A64_SCRATCH1, (int64_t)imm);
}

static inline void
emit_store_imm(_PyJitAsm *a, int64_t imm, int base, int32_t disp, int width)
{
    if (imm == 0) {
        a64_store(a, A64_ZR, base, disp, width);
    }
    else {
        int tmp = (base == A64_SCRATCH1) ? A64_SCRATCH0 : A64_SCRATCH1;
        a64_mov_imm(a, tmp, imm);
        a64_store(a, tmp, base, disp, width);
    }
}

/* ---- Method prologue, epilogue & entry layout ---- */

uint32_t
_PyMethodTarget_ComputeFastSavedMask(const _PyJitMethodEmit *m,
                                     uint32_t used_gpr_mask)
{
    uint32_t tail_saved = _PyJitA64_SavedRegs(&_PyJitTarget_TailAbi);
    uint32_t mask = tail_saved | BIT(MJ_PIN_FRAME);
    uint32_t abi_extra = (_PyJitTarget_CAbi.preserved[_PyJIT_GPR] &
                          _PyJitTarget_Regs[_PyJIT_GPR].allocatable) &
                         ~BIT(MJ_PIN_TSTATE);
    mask |= (used_gpr_mask & abi_extra);
    for (int p = 0; p < m->npinned_locals; p++) {
        mask |= BIT(m->pinned_reg[p]);
    }
    /* Keep push count even on AArch64 so above = 8 * npushes is always
     * 16-byte aligned (even when frame_size == 0). */
    if ((_Py_popcount32(mask) & 1) != 0) {
        uint32_t pad_pool = abi_extra & ~mask;
        if (pad_pool == 0) {
            pad_pool = BIT(MJ_PIN_TSTATE) & ~mask;
        }
        assert(pad_pool != 0);
        int pad_reg = __builtin_ctz(pad_pool);
        mask |= BIT(pad_reg);
    }
    return mask;
}

static void
emit_save_fp_lr_at_top(_PyJitAsm *a, uint32_t total)
{
    assert(total >= 16 && (total & 15u) == 0);
    int32_t disp = (int32_t)(total - 16u);
    if (disp <= 504) {
        a64_stp64(a, A64_FP, A64_LR, A64_SP, disp);
    }
    else {
        a64_store(a, A64_FP, A64_SP, disp, 8);
        a64_store(a, A64_LR, A64_SP, disp + 8, 8);
    }
    a64_cfi(a, _PyJIT_CFI_SAVED, A64_FP, 2);
    a64_cfi(a, _PyJIT_CFI_SAVED, A64_LR, 1);
}

static void
emit_restore_fp_lr_at_top(_PyJitAsm *a, uint32_t total)
{
    assert(total >= 16 && (total & 15u) == 0);
    int32_t disp = (int32_t)(total - 16u);
    if (disp <= 504) {
        a64_ldp64(a, A64_FP, A64_LR, A64_SP, disp);
    }
    else {
        a64_load(a, A64_FP, A64_SP, disp, 8, 0);
        a64_load(a, A64_LR, A64_SP, disp + 8, 8, 0);
    }
}

static void
emit_mj_prologue_regs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                      int remember_entry_cfi)
{
    if (!m->has_fast_entry) {
        _PyJitA64_EmitPrologue(&c->a, &_PyJitTarget_TailAbi, c->frame_size,
                               c->npushes, remember_entry_cfi);
        return;
    }
    _PyJitA64_EmitPrologueMask(&c->a, m->fast_saved_mask, c->frame_size,
                               c->npushes, remember_entry_cfi,
                               &_PyJitTarget_TailAbi);
}

static void
emit_mj_ret_epilogue(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    assert(m->has_fast_entry);
    _PyJitA64_EmitEpilogueMask(&c->a, m->fast_saved_mask, c->frame_size,
                               c->npushes);
}

static void
emit_mj_epilogue(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    if (!m->has_fast_entry) {
        _PyJitA64_EmitEpilogue(&c->a, &_PyJitTarget_TailAbi, c->frame_size,
                               c->npushes);
        return;
    }
    if (tail_only_saves_fp_lr()) {
        /* Tail-call exit (fast_mode == 0) under preserve_none: restore only
         * (x29, x30) from the top of the frame so TAIL_ARG(0..3) (x20..x23)
         * are never clobbered. */
        uint32_t total = c->frame_size + 8u * (uint32_t)c->npushes;
        a64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        emit_restore_fp_lr_at_top(&c->a, total);
        _PyJitA64_EmitSpAddCfi(&c->a, total, total);
        return;
    }
    emit_mj_ret_epilogue(c, m);
}

static inline void
emit_mj_epilogue_cfi_restore(_PyJitCodegen *c)
{
    _PyJitA64_EmitEpilogueCfiRestore(&c->a, c->frame_size, c->npushes);
}

static void
emit_fast_bail_ret(_PyJitCodegen *c, MJTrampolines *tramps, MJFastBailKind kind)
{
    tramps->used |= MJ_TRAMP_FAST_RET_BAIL;
    a64_mov_imm(&c->a, A64_X1, (int64_t)kind);
    a64_b(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail));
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
    a64_load(&c->a, A64_SCRATCH0, MJ_PIN_TSTATE,
             _PyJit_Fields[_PyJIT_FIELD_Thread_interp].offset, 8, 0);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH0,
             (int32_t)offsetof(PyInterpreterState, types.type_epoch), 8, 0);
    a64_store(&c->a, A64_SCRATCH0, A64_SP, disp, 8);
}

static void
emit_prologue_body(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    assert(_PyJitTarget_CAbi.preserved[_PyJIT_GPR] & BIT(MJ_PIN_TSTATE));
    assert(_PyJitTarget_CAbi.preserved[_PyJIT_GPR] & BIT(MJ_PIN_FRAME));
    if (m->has_fast_entry && tail_only_saves_fp_lr()) {
        /* Tail-call entry (fast_mode = 0) under preserve_none: reserve the
         * full frame+push slots and save (x29, x30) at the top slots matching
         * fast_saved_mask's highest two registers. */
        uint32_t total = c->frame_size + 8u * (uint32_t)c->npushes;
        a64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        _PyJitA64_EmitStackAlloc(&c->a, total, 0, &_PyJitTarget_TailAbi);
        emit_save_fp_lr_at_top(&c->a, total);
    }
    else {
        emit_mj_prologue_regs(c, m, 1);
    }
    if (m->has_fast_entry) {
        emit_store_imm(&c->a, 0, A64_SP, (int32_t)m->fast_mode_off, 1);
    }
    a64_mov_rr(&c->a, MJ_PIN_TSTATE, TAIL_ARG(0));
    a64_mov_rr(&c->a, MJ_PIN_FRAME, TAIL_ARG(1));
    _PyMethodTarget_ReloadPinnedLocals(c, m);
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
    emit_prologue_body(c, m);
    a64_b(&c->a, jit_label_from_raw(b0_label));
    a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);

    /* Optional 2-tuple fast_entry_tuple2 (fast_mode = 2) */
    uint32_t jmp_common = 0;
    if (m->has_fast_tuple2) {
        *fast_t2_off = c->a.len;
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast_entry_t2_lbl));
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast_entry_t2_body_lbl));
        a64_mov_imm(&c->a, A64_X1, 2);
        jmp_common = a64_b_fwd(&c->a);
    }
    else {
        *fast_t2_off = UINT32_MAX;
    }

    /* Native call/ret fast_entry (fast_mode = 1); falls straight into B0. */
    *fast_off = c->a.len;
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast_entry_lbl));
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast_entry_body_lbl));
    if (m->has_fast_tuple2) {
        a64_mov_imm(&c->a, A64_X1, 1);
        a64_patch_fwd(&c->a, jmp_common);
        emit_mj_prologue_regs(c, m, 1);
        a64_store(&c->a, A64_X1, A64_SP, (int32_t)m->fast_mode_off, 1);
    }
    else {
        emit_mj_prologue_regs(c, m, 1);
        emit_store_imm(&c->a, 1, A64_SP, (int32_t)m->fast_mode_off, 1);
    }
    a64_mov_rr(&c->a, MJ_PIN_FRAME, A64_X0);
    _PyMethodTarget_ReloadPinnedLocals(c, m);
    emit_seed_entry_epoch(c, m);
}

uint32_t
_PyMethodTarget_EmitW0InlineEntry(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  MJInlineEntryMode mode)
{
    if (mode == MJ_ENTRY_MID_PROLOGUE) {
        assert(tail_only_saves_fp_lr() || c->npushes == 0);
        uint32_t total = c->frame_size + 8u * (uint32_t)c->npushes;
        a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        a64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        uint32_t off = c->a.len;
        if (total > 0) {
            _PyJitA64_EmitStackAlloc(&c->a, total, 0, &_PyJitTarget_TailAbi);
            emit_save_fp_lr_at_top(&c->a, total);
        }
        if (m->has_fast_entry) {
            emit_store_imm(&c->a, 0, A64_SP, (int32_t)m->fast_mode_off, 1);
        }
        a64_mov_rr(&c->a, MJ_PIN_TSTATE, TAIL_ARG(0));
        a64_mov_rr(&c->a, MJ_PIN_FRAME, TAIL_ARG(1));
        _PyMethodTarget_ReloadPinnedLocals(c, m);
        emit_seed_entry_epoch(c, m);
        if (c->a.len - off < A64_INSN_SIZE) {
            a64_nop(&c->a);
        }
        if (m->has_fast_entry && c->npushes > 0) {
            int idx = 0;
            for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
                if (m->fast_saved_mask & BIT(r)) {
                    a64_cfi(&c->a, _PyJIT_CFI_SAVED, (uint8_t)r,
                            (uint32_t)(c->npushes - idx));
                    idx++;
                }
            }
            assert(idx == c->npushes);
        }
        return off;
    }
    uint32_t off = c->a.len;
    if (mode == MJ_ENTRY_PROLOGUE) {
        emit_prologue_body(c, m);
    }
    if (c->a.len - off < A64_INSN_SIZE) {
        a64_nop(&c->a);
    }
    return off;
}

void
_PyMethodTarget_EmitSharedPrologue(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                   int label)
{
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(label));
    emit_prologue_body(c, m);
    /* br x9: enters L_body_w loaded by L_entry_w */
    a64_br(&c->a, A64_X9);
}

void
_PyMethodTarget_BeginCold(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                          int needs_prologue)
{
    if (!needs_prologue) {
        return;
    }
    uint32_t mask = m->has_fast_entry
        ? m->fast_saved_mask
        : _PyJitA64_SavedRegs(&_PyJitTarget_TailAbi);
    _PyJitA64_EmitBodyFrameCfi(&c->a, mask, c->frame_size, c->npushes, 1);
}

void
_PyMethodTarget_EmitFastTuple2Branch(_PyJitCodegen *c,
                                     const _PyJitMethodEmit *m,
                                     const _PyJitMethodBlockEmit *b)
{
    assert(m->has_fast_tuple2 && b->fast_t2_bid >= 0);
    emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 2);
    a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(m->blocks[b->fast_t2_bid].label));
}

const void *
_PyMethodTarget_DirectCallTarget(const void *entry)
{
    return entry;
}

int
_PyMethodTarget_PatchDirectCallUnsealed(uint8_t *call_at, const void *dest)
{
    assert(call_at != NULL);
    uint32_t insn = 0;
    if (_PyJitA64_EncodeBranch26(&insn, A64_OP_BL, call_at, dest) < 0) {
        return -1;
    }
    memcpy(call_at, &insn, sizeof(insn));
    return 0;
}

int
_PyMethodTarget_PatchDirectCall(uint8_t *call_at, const void *dest)
{
    assert(call_at != NULL);
    uint32_t insn = 0;
    if (_PyJitA64_EncodeBranch26(&insn, A64_OP_BL, call_at, dest) < 0) {
        return -1;
    }
    if (memcmp(call_at, &insn, sizeof(insn)) == 0) {
        return 0;
    }
    return _PyJitMemory_Patch(call_at, &insn, sizeof(insn));
}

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
    uint64_t eb_mask = (uint64_t)(_PY_FINALIZERS_PENDING_BIT |
                                  _PY_EVAL_LOOP_SWITCH_BIT);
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
        a64_load(&c->a, A64_X0, A64_SP, d0, 8, 0);
        a64_load(&c->a, A64_X1, A64_SP, d1, 8, 0);
        emit_store_imm(&c->a, 0, MJ_PIN_TSTATE,
                       (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
        a64_load(&c->a, A64_SCRATCH1, MJ_PIN_TSTATE,
                 (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
        a64_tst_imm(&c->a, A64_SCRATCH1, eb_mask);
        a64_b_cond(&c->a, A64_CC_NE, drain2_lbl);
        emit_mj_ret_epilogue(c, m);
        a64_ret(&c->a);
        emit_mj_epilogue_cfi_restore(c);
        return;
    }
    JitLabel drain1_lbl = mj_get_shared_drain_stub(c, tramps,
                                              MJ_DRAIN_STUB_RET_BAIL,
                                              MJ_BAIL_FAST_DRAIN_1);
    if (!jit_label_is_valid(drain1_lbl)) {
        return;
    }
    emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
    uint32_t skip = a64_b_cond_fwd(&c->a, A64_CC_EQ);
#ifndef NDEBUG
    emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 1);
    uint32_t ok_m1 = a64_b_cond_fwd(&c->a, A64_CC_EQ);
    a64_brk(&c->a);
    a64_patch_fwd(&c->a, ok_m1);
#endif
    int32_t d0 = (int32_t)(c->spill_base_off + 8u * (uint32_t)b->fast_ret_slot0);
    a64_load(&c->a, A64_X0, A64_SP, d0, 8, 0);
    emit_store_imm(&c->a, 0, MJ_PIN_TSTATE,
                   (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, eb_mask);
    a64_b_cond(&c->a, A64_CC_NE, drain1_lbl);
    emit_mj_ret_epilogue(c, m);
    a64_ret(&c->a);
    emit_mj_epilogue_cfi_restore(c);
    a64_patch_fwd(&c->a, skip);
}

void
_PyMethodTarget_EmitFastDrainAndCheck(_PyJitCodegen *c,
                                      const _PyJitMethodEmit *m,
                                      uint32_t resume_w, uint8_t viter_mask,
                                      MJTrampolines *tramps)
{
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
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1,
                (uint64_t)(_PY_FINALIZERS_PENDING_BIT | _PY_EVAL_LOOP_SWITCH_BIT));
    a64_b_cond(&c->a, A64_CC_NE, stub_lbl);
    _PyJitAsm_BindLabel(&c->a, back_lbl);
}

void
_PyMethodTarget_EmitBodyGate(_PyJitCodegen *c)
{
    a64_nop(&c->a);
}

void
_PyMethodTarget_EmitLoopEntryCount(_PyJitCodegen *c, _PyTraceSlot *slot)
{
    static_assert(offsetof(_PyTraceSlot, entries) == 8,
                  "loop entry counter assumes _PyTraceSlot.entries at offset 8");
    a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uintptr_t)slot);
    int32_t off = (int32_t)offsetof(_PyTraceSlot, entries);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, off, 4, 0);
    a64_add_imm32(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1, off, 4);
}

void
_PyMethodTarget_StoreTplSlot(_PyJitCodegen *c, int16_t slot, _PyJitLoc src,
                             int cls, int width, int is_signed, int deref)
{
    int32_t disp = (int32_t)(c->spill_base_off + 8 * (uint32_t)slot);
    if (deref) {
        _PyJitTarget_Move(c, gpr_loc(A64_SCRATCH1), src, _PyJIT_GPR);
        a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 8, 0);
        a64_store(&c->a, A64_SCRATCH0, A64_SP, disp, 8);
        return;
    }
    if (cls == _PyJIT_FPR) {
        if (src.where == _PyJIT_LOC_FPR && width == 8) {
            a64_str_d(&c->a, src.reg, A64_SP, disp);
        }
        else {
            _PyJitTarget_MovePart(c, _PyJitLoc_Reg(_PyJIT_FPR, A64_FPR_SCRATCH0),
                                    src, _PyJIT_FPR, width, is_signed);
            a64_str_d(&c->a, A64_FPR_SCRATCH0, A64_SP, disp);
        }
    }
    else if (src.where == _PyJIT_LOC_GPR && width == 8) {
        a64_store(&c->a, src.reg, A64_SP, disp, 8);
    }
    else {
        _PyJitTarget_MovePart(c, gpr_loc(A64_SCRATCH0), src, _PyJIT_GPR,
                                width, is_signed);
        a64_store(&c->a, A64_SCRATCH0, A64_SP, disp, 8);
    }
}

static inline void
emit_ref_debug_close_ip(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                        int32_t publish_word)
{
#ifdef Py_REF_DEBUG
    if (publish_word >= 0) {
        a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uintptr_t)&m->words[publish_word]);
        a64_store(&c->a, A64_SCRATCH1, MJ_PIN_FRAME,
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
 * _PyMethodTarget_PlanFrameAllocZeros() using paired stp xzr, xzr stores. */
static int
lower_inline_frame_allocate(_PyJitCodegen *c, const _PyJitMethodBlockEmit *b, _PyJitRef k)
{
    static_assert((offsetof(_PyInterpreterFrame, slots) % 8) == 0,
                  "inline frame.Allocate assumes 8-byte aligned frame slots");
    static_assert(sizeof(PyValue) == 8,
                  "inline frame.Allocate assumes 8-byte PyValue");
    const int32_t slots_off = (int32_t)offsetof(_PyInterpreterFrame, slots);
    if (b->is_cold || c->ir->ins[k].op != _PyJIT_OP_frame_Allocate) {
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

    /* frame.Allocate has _PyJIT_LOWER_CALL, so caller-saved X0..X2 are dead. */
    int tstate_reg;
    if (c->cur[a[0]].where == _PyJIT_LOC_GPR) {
        tstate_reg = c->cur[a[0]].reg;
    }
    else {
        tstate_reg = A64_X2;
        _PyJitTarget_Move(c, gpr_loc(A64_X2), c->cur[a[0]], _PyJIT_GPR);
    }
    int child_reg;
    if (c->loc[k].where == _PyJIT_LOC_GPR &&
        c->loc[k].reg != tstate_reg &&
        c->loc[k].reg != A64_SCRATCH0 && c->loc[k].reg != A64_SCRATCH1)
    {
        child_reg = c->loc[k].reg;
    }
    else {
        child_reg = (tstate_reg != A64_X0) ? A64_X0 : A64_X1;
    }

    int32_t total_bytes = slots_off + (int32_t)((size_t)nslots * sizeof(PyValue));
    a64_load(&c->a, child_reg, tstate_reg,
             (int32_t)offsetof(PyThreadState, datastack_top), 8, 0);
    a64_add_imm(&c->a, A64_SCRATCH0, child_reg, (int64_t)total_bytes);
    a64_store(&c->a, A64_SCRATCH0, tstate_reg,
              (int32_t)offsetof(PyThreadState, datastack_top), 8);

    for (int i = 0; i < nruns; i++) {
        int start = (int)runs[i].start_slot;
        int end = start + (int)runs[i].count;
        a64_emit_zero_slot_range(&c->a, child_reg, slots_off, start, end);
    }

    if (c->loc[k].where != _PyJIT_LOC_NONE &&
        !(c->loc[k].where == _PyJIT_LOC_GPR && c->loc[k].reg == child_reg))
    {
        _PyJitTarget_Move(c, c->loc[k], gpr_loc(child_reg), _PyJIT_GPR);
    }
    _PyJitCodegen_Define(c, k);
    return 1;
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
    a64_cset(&c->a, dst, cc);
    def_done(c, k, dst);
}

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
        int r = use_gpr(c, v, dst);
        if (r != dst) {
            a64_mov_rr(&c->a, dst, r);
        }
    }
    else {
        a64_mov_imm(&c->a, dst, (int64_t)obj_bits);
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
    int r = use_gpr(c, v.arg, A64_SCRATCH0);
    JitLabel cold = _PyJitAsm_NewLabel(&c->a);
    JitLabel done = _PyJitAsm_NewLabel(&c->a);
    a64_b_cond(&c->a, a64_negate_cc(cc), cold);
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
    a64_mov_imm(&c->a, dst, 1);
    a64_b(&c->a, after);
    _PyJitAsm_BindLabel(&c->a, fail);
    a64_mov_imm(&c->a, dst, 0);
    _PyJitAsm_BindLabel(&c->a, after);
    def_done(c, k, dst);
}

/* Return 1 if lowering instruction j preserves AArch64 NZCV condition flags,
 * or 0 conservatively otherwise.  AArch64 non-S ADD/SUB, LDR/STR memory ops,
 * and MOV/prelude ops leave NZCV untouched, while refcount tests/decs and
 * comparisons clobber it. */
int
_PyMethodTarget_InsPreservesFlags(const _PyJitCodegen *c, const _PyJitIR *ir,
                                  uint32_t j)
{
    const _PyJitIns *ins = &ir->ins[j];
    uint16_t op = ins->op;
    if (_PyJitOp_IsBlockPrelude(op) || op == _PyJIT_OP_core_Phi) {
        return 1;
    }
    if (_PyJitOp_IsTplSlot(op) || _PyJitOp_IsRawMem(op) ||
        (_PyJitOp_IsFieldOp(op) && _PyJitOp_IsLoad(op))) {
        return 1;
    }
    if (op == _PyJIT_OP_arith_Add || op == _PyJIT_OP_arith_Sub ||
        op == _PyJIT_OP_val_AsObject) {
        /* lower_alu() emits non-flag ADD/SUB; val.AsObject emits MOV/AND (no S). */
        return 1;
    }
    if (_PyJitOp_IsRc(op)) {
        if (op == _PyJIT_OP_own_Close) {
            /* mj_after_lower_pinned() emits a disturbed-flag TST after
             * ref-debug closes that may invoke dealloc. */
            if (_PyTrace_OpRefDebugCalls(op) &&
                _PyJitClose_MayInvokeDealloc(ins)) {
                return 0;
            }
            _PyJitRef v = _PyJitV_own_Close_of(ir, j).value;
            if (c->has_facts && _PyJitFacts_Uncounted(c->facts, v, j)) {
                return 1;
            }
#if !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS)
            if (ins->snap == _PyJIT_NO_SNAP && v < ir->nins &&
                _PyJitOp_IsConst(ir->ins[v].op))
            {
                uint64_t bits = (uint64_t)ir->ins[v].imm;
                return _PyMethodTarget_ConstBitsUncounted(bits);
            }
#endif
            return 0;
        }
        if (op == _PyJIT_OP_own_Dup) {
            _PyJitRef v = _PyJitV_own_Dup_of(ir, j).value;
            if (c->has_facts && _PyJitFacts_Uncounted(c->facts, v, j)) {
                return 1;
            }
#if !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS)
            if (v < ir->nins && _PyJitOp_IsConst(ir->ins[v].op)) {
                uint64_t bits = (uint64_t)ir->ins[v].imm;
                return _PyMethodTarget_ConstBitsUncounted(bits);
            }
#endif
#ifndef Py_TRACE_REFS
            /* Known-counted objects take COUNT_BARE in lower_ref_inc(),
             * emitting LDR + non-flag ADD + STR without TST. */
            if (!_PyTrace_OpRefDebugCalls(op) && c->has_facts &&
                _PyJitFacts_Has(c->facts, v,
                                _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED), j)) {
                return 1;
            }
#endif
            return 0;
        }
        return 0;
    }
    int wslot = -1;
    if (mj_is_cur_frame_slot_store(ir, ins, &wslot) &&
        !_PyJitCodegen_HasResult(ins)) {
        return 1;
    }
    return 0;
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
            a64_b_cond(&c->a, a64_negate_cc(c->fused_cc), jit_label_from_raw(c->exits[e].label));
        }
        return 1;
    }
    if (common == _PyJIT_LOWER_COMMON_FUSED_COLD_CALL) {
        lower_mj_cold_call_fused(c, k, c->fused_cc);
        return 1;
    }
    if (common == _PyJIT_LOWER_COMMON_FUSED_BOOL) {
        int cc = fused_neg ? a64_negate_cc(c->fused_cc) : c->fused_cc;
        mj_test_done(c, k, cc);
        return 1;
    }
    const _PyJitIns *ins = &c->ir->ins[k];
    if (ins->op == _PyJIT_OP_own_Close) {
        emit_ref_debug_close_ip(c, m, close_ip_word);
        return 0;
    }
    if (ins->op == _PyJIT_OP_val_AsObject) {
        return lower_mj_val_as_object(c, k);
    }
    if (lower_inline_frame_allocate(c, b, k)) {
        return 1;
    }
    if (ins->op == _PyJIT_OP_frame_DrainFinalizers) {
        _PyJitRef t = _PyJitV_frame_DrainFinalizers_of(c->ir, k).t;
        _PyJitLoc loc = c->loc[t];
        if (loc.where == _PyJIT_LOC_GPR && loc.reg == MJ_PIN_TSTATE) {
            tramps->used |= MJ_TRAMP_DRAIN;
            a64_bl(&c->a, jit_label_from_raw(tramps->tramp_drain));
            return 1;
        }
    }
    return 0;
}

void
_PyMethodTarget_EmitDrainCheck(_PyJitCodegen *c, MJTrampolines *tramps,
                               int preserve_ret)
{
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PY_FINALIZERS_PENDING_BIT);
    uint32_t skip = a64_b_cond_fwd(&c->a, A64_CC_EQ);
    if (preserve_ret) {
        tramps->used |= MJ_TRAMP_DRAIN_PRESERVE;
        a64_bl(&c->a, jit_label_from_raw(tramps->tramp_drain_preserve));
    }
    else {
        tramps->used |= MJ_TRAMP_DRAIN;
        a64_bl(&c->a, jit_label_from_raw(tramps->tramp_drain));
    }
    a64_patch_fwd(&c->a, skip);
}

/* ---- Deferred cold closes & cold calls ---- */

/* Process-wide shared dealloc trampolines (one Hot RX allocation for all
 * method-JIT units).  Eliminates duplicate caller-saved spill code per unit
 * and keeps hot temporary object deallocations on a single resident Hot page.
 * AArch64 SP is always 16-byte aligned at BL, so only [nodrain][with_ip]
 * variants are needed. */
static PyMutex mj_shared_dealloc_lock = {0};
static _PyJitCode mj_shared_dealloc_code;
static _PyJitUnwindEntry mj_shared_dealloc_unwind;
static const void *mj_shared_dealloc_fn[2][2];          /* [nodrain][with_ip] */
static const void *mj_shared_dealloc_reg_fn[2][2][32];  /* [nodrain][with_ip][reg] */
static const void *mj_shared_unicode_dealloc_fn;        /* statically-known str */
static const void *mj_shared_unicode_dealloc_reg_fn[32]; /* [reg] */
static const void *mj_shared_call1_fn;                  /* _PyJIT_COLD_CALL1 */
static int mj_shared_dealloc_state;                     /* 0=uninit, 1=ready, -1=failed */

typedef struct {
    const void *word_tail[3];   /* 0=interpret, 1=diverted, 2=miss */
    const void *dispatch_tail;
    const void *trace_hot_tail;
    const void *redirect_tail;
    const void *raise_word_tail;
    const void *raise_tail;
    const void *fast_bail_tail;
    const void *drain[2];       /* [preserve_ret] */
} MJSharedExits;

static PyMutex mj_shared_exits_lock = {0};
static _PyJitCode mj_shared_exits_code;
static _PyJitUnwindEntry mj_shared_exits_unwind;
static MJSharedExits mj_shared_exits_tbl;
static int mj_shared_exits_state; /* 0=uninit, 1=ready, -1=failed */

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
        mj_shared_unicode_dealloc_fn = NULL;
        memset(mj_shared_unicode_dealloc_reg_fn, 0,
               sizeof(mj_shared_unicode_dealloc_reg_fn));
        mj_shared_call1_fn = NULL;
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

    _PyJitA64_FiniDivertVeneer();
}

static void
emit_dealloc_trampoline_body(_PyJitAsm *a, uint32_t cfa_on_call,
                             int standalone, uint32_t cold_frame,
                             uint32_t save_off, const void *helper,
                             int nodrain, int with_ip)
{
    a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    a64_sub_imm(a, A64_SP, A64_SP, (int64_t)cold_frame);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + cold_frame);
    int32_t fp_off = (int32_t)(cold_frame - 16u);
    a64_stp64(a, A64_FP, A64_LR, A64_SP, fp_off);
    if (standalone) {
        a64_cfi(a, _PyJIT_CFI_SAVED, A64_FP, 2);
        a64_cfi(a, _PyJIT_CFI_SAVED, A64_LR, 1);
    }
    _PyJitA64_SaveCallerSavedAt(a, (int32_t)save_off, 0);
    if (with_ip) {
        static_assert(sizeof(_PyIRWord) == 8,
                      "cold close IP publish assumes 8-byte _PyIRWord");
        a64_load(a, A64_X0, MJ_PIN_FRAME,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        a64_add_rr_sh(a, A64_X0, A64_X0, A64_SCRATCH1, A64_SHIFT_LSL, 3);
        a64_store(a, A64_X0, MJ_PIN_FRAME,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    }
    /* Move PyObject *op from A64_SCRATCH0 to A64_X3 (already saved) so
     * direct dealloc checks never clobber op before c_fallback. */
    a64_mov_rr(a, A64_X3, A64_SCRATCH0);
    _PyJitA64_EmitDirectDealloc(
        a, A64_X3, MJ_PIN_TSTATE, helper, /*fallback_takes_tstate=*/1,
        nodrain ? _PyJIT_A64_DEALLOC_NODRAIN : _PyJIT_A64_DEALLOC_DRAIN,
        /*pending_reg=*/-1);
    _PyJitA64_SaveCallerSavedAt(a, (int32_t)save_off, 1);
    a64_ldp64(a, A64_FP, A64_LR, A64_SP, fp_off);
    a64_add_imm(a, A64_SP, A64_SP, (int64_t)cold_frame);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    a64_ret(a);
    a64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
}

#if !defined(Py_GIL_DISABLED) && !defined(Py_REF_DEBUG) && \
    !defined(Py_TRACE_REFS) && !defined(Py_DEBUG) && !defined(Py_STATS) && \
    SIZEOF_VOID_P > 4 && defined(_Py_NO_GC_HEAD) && \
    defined(_Py_COMPACT_ASCII_OBJECT)
#define MJ_HAVE_SHARED_UNICODE_DEALLOC 1
static void
emit_shared_unicode_dealloc_entry(_PyJitAsm *a, JitLabel fallback_lbl)
{
    JitLabel u_miss = _PyJitAsm_NewLabel(a);
    a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    a64_stp64_pre(a, A64_X0, A64_X1, A64_SP, -16);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
    _PyJitA64_EmitUnicodeFreelistClose(a, A64_SCRATCH0, MJ_PIN_TSTATE, u_miss);
    a64_ldp64_post(a, A64_X0, A64_X1, A64_SP, 16);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 0);
    a64_ret(a);
    _PyJitAsm_BindLabel(a, u_miss);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
    a64_ldp64_post(a, A64_X0, A64_X1, A64_SP, 16);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 0);
    a64_b(a, fallback_lbl);
    a64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
}
#endif

static void
emit_call1_trampoline_body(_PyJitAsm *a, uint32_t cfa_on_call,
                           int standalone, uint32_t cold_frame,
                           uint32_t save_off)
{
    /* ABI: A64_SCRATCH0 = void *arg, A64_SCRATCH1 = int (*fn)(void *).
     * Returns int status in A64_SCRATCH0, preserving all allocatable regs. */
    a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    a64_sub_imm(a, A64_SP, A64_SP, (int64_t)cold_frame);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + cold_frame);
    int32_t fp_off = (int32_t)(cold_frame - 16u);
    a64_stp64(a, A64_FP, A64_LR, A64_SP, fp_off);
    if (standalone) {
        a64_cfi(a, _PyJIT_CFI_SAVED, A64_FP, 2);
        a64_cfi(a, _PyJIT_CFI_SAVED, A64_LR, 1);
    }
    _PyJitA64_SaveCallerSavedAt(a, (int32_t)save_off, 0);
    a64_mov_rr(a, A64_X0, A64_SCRATCH0);
    a64_blr(a, A64_SCRATCH1);
    a64_mov_rr32(a, A64_SCRATCH0, A64_X0);
    _PyJitA64_SaveCallerSavedAt(a, (int32_t)save_off, 1);
    a64_ldp64(a, A64_FP, A64_LR, A64_SP, fp_off);
    a64_add_imm(a, A64_SP, A64_SP, (int64_t)cold_frame);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    a64_ret(a);
    a64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
}

static const void *
mj_get_shared_dealloc(int nodrain, int with_ip)
{
    int state = _Py_atomic_load_int_acquire(&mj_shared_dealloc_state);
    if (state == 1) {
        return mj_shared_dealloc_fn[nodrain != 0][with_ip != 0];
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
        uint32_t cold_frame = (uint32_t)_Py_SIZE_ROUND_UP(
            save_off + _PyJitCodegen_CallerSavedBytes() + 16u, 16u);

        _PyJitZone zone = {0};
        _PyJitAsm a = {.zone = &zone};
        uint32_t offs[2][2] = {{0}};
        uint32_t reg_offs[2][2][32];
        memset(reg_offs, 0xFF, sizeof(reg_offs));
        JitLabel body_lbl[2][2];
        for (int nd = 0; nd < 2; nd++) {
            for (int wip = 0; wip < 2; wip++) {
                body_lbl[nd][wip] = _PyJitAsm_NewLabel(&a);
            }
        }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
        JitLabel u_body_lbl = _PyJitAsm_NewLabel(&a);
        uint32_t u_off = 0;
        uint32_t u_reg_offs[32];
        memset(u_reg_offs, 0xFF, sizeof(u_reg_offs));
#endif
        for (int nd = 0; nd < 2 && !a.failed; nd++) {
            const void *helper = nd
                ? (const void *)_PyJit_DeallocNoDrain
                : (const void *)_PyJit_DeallocAndDrain;
            for (int wip = 0; wip < 2 && !a.failed; wip++) {
                offs[nd][wip] = a.len;
                _PyJitAsm_BindLabel(&a, body_lbl[nd][wip]);
                emit_dealloc_trampoline_body(&a, 0u, 1, cold_frame,
                                             save_off, helper, nd, wip);
            }
        }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
        u_off = a.len;
        _PyJitAsm_BindLabel(&a, u_body_lbl);
        emit_shared_unicode_dealloc_entry(&a, body_lbl[1][0]);
#endif
        uint32_t c1_off = a.len;
        emit_call1_trampoline_body(&a, 0u, 1, cold_frame, save_off);

        /* Per-register cold-close entry thunks: `mov x16, xN; b body_lbl`
         * saves 4 bytes at every cold-close call site. */
        uint32_t alloc_gprs = _PyJitTarget_Regs[_PyJIT_GPR].allocatable;
        for (int r = 0; r < _PyJIT_TARGET_NGPR && !a.failed; r++) {
            if ((alloc_gprs & BIT(r)) == 0) {
                continue;
            }
            for (int nd = 0; nd < 2 && !a.failed; nd++) {
                for (int wip = 0; wip < 2 && !a.failed; wip++) {
                    if (r == A64_SCRATCH0) {
                        reg_offs[nd][wip][r] = offs[nd][wip];
                    }
                    else {
                        reg_offs[nd][wip][r] = a.len;
                        a64_mov_rr(&a, A64_SCRATCH0, r);
                        a64_b(&a, body_lbl[nd][wip]);
                    }
                }
            }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
            if (r == A64_SCRATCH0) {
                u_reg_offs[r] = u_off;
            }
            else {
                u_reg_offs[r] = a.len;
                a64_mov_rr(&a, A64_SCRATCH0, r);
                a64_b(&a, u_body_lbl);
            }
#endif
        }

        _PyJitPlaceOpts opts = {
            .pool = _PyJIT_MEM_HOT,
            .with_unwind = 1,
        };
        if (!a.failed &&
            _PyJitAsm_Place(&a, &opts, &mj_shared_dealloc_code,
                            &mj_shared_dealloc_unwind) == 0)
        {
            _PyJitUnwind_Register(&mj_shared_dealloc_unwind,
                                  &mj_shared_dealloc_code, NULL,
                                  "py::jit:__mj_dealloc_trampoline");
            for (int nd = 0; nd < 2; nd++) {
                for (int wip = 0; wip < 2; wip++) {
                    mj_shared_dealloc_fn[nd][wip] =
                        mj_shared_dealloc_code.start + offs[nd][wip];
                    for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
                        if (reg_offs[nd][wip][r] != UINT32_MAX) {
                            mj_shared_dealloc_reg_fn[nd][wip][r] =
                                mj_shared_dealloc_code.start + reg_offs[nd][wip][r];
                        }
                    }
                }
            }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
            mj_shared_unicode_dealloc_fn = mj_shared_dealloc_code.start + u_off;
            for (int r = 0; r < _PyJIT_TARGET_NGPR; r++) {
                if (u_reg_offs[r] != UINT32_MAX) {
                    mj_shared_unicode_dealloc_reg_fn[r] =
                        mj_shared_dealloc_code.start + u_reg_offs[r];
                }
            }
#endif
            mj_shared_call1_fn = mj_shared_dealloc_code.start + c1_off;
            state = 1;
        }
        else {
            state = -1;
        }
        _PyJitZone_Fini(&zone);
        _Py_atomic_store_int_release(&mj_shared_dealloc_state, state);
    }
    PyMutex_Unlock(&mj_shared_dealloc_lock);
    return state == 1 ? mj_shared_dealloc_fn[nodrain != 0][with_ip != 0] : NULL;
}

static void
emit_mj_cold_trampoline(_PyJitCodegen *c, JitLabel label, uint32_t above,
                        uint32_t cold_frame, uint32_t save_off,
                        const void *helper, int nodrain, int with_ip)
{
    uint32_t cfa_on_call = above + c->frame_size;
    _PyJitAsm_BindLabel(&c->a, label);
    emit_dealloc_trampoline_body(&c->a, cfa_on_call, 0, cold_frame,
                                 save_off, helper, nodrain, with_ip);
}

static void
emit_mj_cold_call1_site(_PyJitCodegen *c, const _PyJitColdClose *cc,
                        const void *shared_fn, JitLabel local_lbl)
{
    assert(cc->fn != NULL);
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(cc->label));
    if (cc->reg != A64_SCRATCH0) {
        a64_mov_rr(&c->a, A64_SCRATCH0, cc->reg);
    }
    a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uintptr_t)cc->fn);
    if (shared_fn != NULL) {
        a64_call_abs(&c->a, shared_fn);
    }
    else {
        a64_bl(&c->a, local_lbl);
    }
    if (cc->exit >= 0) {
        a64_cbnz32_label(&c->a, A64_SCRATCH0, jit_label_from_raw(cc->exit));
    }
    a64_b(&c->a, jit_label_from_raw(cc->back));
}

void
_PyMethodTarget_EmitColdCloses(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               const uint8_t *cold_wb_flush,
                               MJTrampolines *tramps)
{
    if (c->ncolds == 0) {
        return;
    }
    /* Every bl cold-close stub clobbers x30 (LR), so the unit must have saved
     * (x29, x30) in its prologue (never MJ_ENTRY_BARE). */
    assert(c->npushes >= 2);
    const void *global_fn[2][2] = {
        { mj_get_shared_dealloc(0, 0), mj_get_shared_dealloc(0, 1) },
        { mj_get_shared_dealloc(1, 0), mj_get_shared_dealloc(1, 1) },
    };
    if (global_fn[0][0] != NULL) {
        const void *unicode_fn = mj_shared_unicode_dealloc_fn;
        const void *call1_fn = mj_shared_call1_fn;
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
                    ? mj_shared_unicode_dealloc_reg_fn[cc->reg]
                    : mj_shared_dealloc_reg_fn[is_nodrain][pw >= 0][cc->reg];
            }
            if (pw >= 0) {
                a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uint32_t)pw);
            }
            if (reg_fn != NULL) {
                a64_call_abs(&c->a, reg_fn);
            }
            else {
                if (cc->reg != A64_SCRATCH0) {
                    a64_mov_rr(&c->a, A64_SCRATCH0, cc->reg);
                }
                a64_call_abs(&c->a, is_unicode ? unicode_fn : global_fn[is_nodrain][pw >= 0]);
            }
            if (!is_safe_dealloc) {
                _PyMethodTarget_ReloadPinnedLocals(c, m);
                if (cc->has_switch_word) {
                    _PyMethodTarget_EmitFastDrainAndCheck(
                        c, m, cc->switch_word, cc->switch_viter_mask, tramps);
                }
            }
            a64_b(&c->a, jit_label_from_raw(cc->back));
        }
        return;
    }

    uint32_t above = 8u * (uint32_t)c->npushes;
    uint32_t cold_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_DeallocSig);
    assert(cold_out == 0);
    uint32_t save_off = cold_out;
    uint32_t cold_frame = (uint32_t)_Py_SIZE_ROUND_UP(
        save_off + _PyJitCodegen_CallerSavedBytes() + 16u, 16u);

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
        JitLabel *target_lbl = is_nodrain
            ? (pw >= 0 ? &shared_nodrain_ip : &shared_nodrain)
            : (pw >= 0 ? &shared_drain_ip : &shared_drain);
        if (!jit_label_is_valid(*target_lbl)) {
            *target_lbl = _PyJitAsm_NewLabel(&c->a);
        }
        assert(cc->exit < 0);
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(cc->label));
        if (!is_safe_dealloc && cold_wb_flush != NULL && cold_wb_flush[i] != 0) {
            _PyMethodTarget_FlushPinnedLocals(c, m, cold_wb_flush[i]);
        }
        if (cc->reg != A64_SCRATCH0) {
            a64_mov_rr(&c->a, A64_SCRATCH0, cc->reg);
        }
        if (pw >= 0) {
            a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uint32_t)pw);
        }
        a64_bl(&c->a, *target_lbl);
        if (!is_safe_dealloc) {
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            if (cc->has_switch_word) {
                _PyMethodTarget_EmitFastDrainAndCheck(
                    c, m, cc->switch_word, cc->switch_viter_mask, tramps);
            }
        }
        a64_b(&c->a, jit_label_from_raw(cc->back));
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
        emit_call1_trampoline_body(&c->a, above + c->frame_size, 0,
                                   cold_frame, save_off);
    }
}

/* ---- Process-wide shared exit trampolines ---- */

static void
emit_dispatch_tail_asm(_PyJitAsm *a)
{
    emit_dispatch_lltrace_guard_asm(a);
    int32_t entries_disp =
        (int32_t)offsetof(_PyCodeExec, jit_entries) - (int32_t)sizeof(_PyCodeExec);
    a64_load(a, A64_SCRATCH0, TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    a64_load(a, A64_SCRATCH1, A64_SCRATCH0, entries_disp, 8, 0);
    a64_cmp_imm(a, A64_SCRATCH1, 0);
    a64_b_cond_abs(a, A64_CC_EQ, (const void *)_PyEval_JitDispatchInterp);
    /* x9 = (uintptr_t)next_instr - (uintptr_t)ir_words (byte offset) */
    a64_sub_rr(a, A64_X9, TAIL_ARG(2), A64_SCRATCH0);
    int32_t nwords_disp =
        (int32_t)offsetof(_PyCodeExec, nwords) - (int32_t)sizeof(_PyCodeExec);
    a64_load(a, A64_SCRATCH0, A64_SCRATCH0, nwords_disp, 4, 0);
    a64_lsl_imm(a, A64_SCRATCH0, A64_SCRATCH0, 3);
    a64_cmp_rr(a, A64_X9, A64_SCRATCH0);
    a64_b_cond_abs(a, A64_CC_CS, (const void *)_PyEval_JitDispatch);
    /* Load target entry into x9 before jit_departing store (whose >4095 byte
     * offset on _PyThreadStateImpl uses A64_SCRATCH1 as address temp). */
    a64_ldr64_reg(a, A64_X9, A64_SCRATCH1, A64_X9, 0);
    emit_store_imm(a, 0, TAIL_ARG(0),
                   (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
    emit_dispatch_stats_asm(a);
    a64_br(a, A64_X9);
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

    a64_cmp_imm32(a, A64_SCRATCH0, MJ_BAIL_RAISE);
    a64_b_cond(a, A64_CC_EQ, lbl_raise);
    a64_cmp_imm32(a, A64_SCRATCH0, MJ_BAIL_DISPATCH);
    a64_b_cond(a, A64_CC_EQ, lbl_disp);
    a64_cmp_imm32(a, A64_SCRATCH0, MJ_BAIL_REDIRECT);
    a64_b_cond(a, A64_CC_EQ, lbl_redir);
    a64_cmp_imm32(a, A64_SCRATCH0, MJ_BAIL_OBSERVE);
    a64_b_cond(a, A64_CC_EQ, lbl_obs);
    a64_cmp_imm32(a, A64_SCRATCH0, MJ_BAIL_TRACE);
    a64_b_cond(a, A64_CC_EQ, lbl_trace);
    a64_load(a, TAIL_ARG(3), TAIL_ARG(2), 0, 8, 0);
    a64_cmp_imm32(a, A64_SCRATCH0, MJ_BAIL_MISS);
    a64_b_cond(a, A64_CC_EQ, lbl_miss);
    a64_cmp_imm32(a, A64_SCRATCH0, MJ_BAIL_DIVERTED);
    a64_b_cond(a, A64_CC_EQ, lbl_div);
    a64_b_abs(a, (const void *)_PyEval_JitInterpret);

    _PyJitAsm_BindLabel(a, lbl_miss);
    a64_b_abs(a, (const void *)_PyEval_JitMiss);

    _PyJitAsm_BindLabel(a, lbl_div);
    a64_b_abs(a, (const void *)_PyEval_JitDiverted);

    _PyJitAsm_BindLabel(a, lbl_redir);
    a64_load(a, TAIL_ARG(2), TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    a64_mov_imm(a, TAIL_ARG(3), 0);
    a64_b_abs(a, (const void *)_PyEval_JitInterpret);

    _PyJitAsm_BindLabel(a, lbl_obs);
    a64_load(a, TAIL_ARG(2), TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    a64_mov_imm(a, TAIL_ARG(3), 0);
    a64_b_abs(a, (const void *)_PyEval_EnterObserving);

    _PyJitAsm_BindLabel(a, lbl_trace);
    a64_mov_imm(a, TAIL_ARG(3), 0);
    a64_br(a, A64_X9);

    _PyJitAsm_BindLabel(a, lbl_disp);
    a64_mov_imm(a, TAIL_ARG(3), 0);
    a64_b_abs(a, (const void *)_PyEval_JitDispatch);

    _PyJitAsm_BindLabel(a, lbl_raise);
    a64_mov_imm(a, TAIL_ARG(3), 0);
    a64_b_abs(a, (const void *)_PyEval_JitProcessError);
}

static void
emit_shared_drain_asm(_PyJitAsm *a, int preserve_ret)
{
    assert(_PyJitCodegen_SigOutBytes(&_PyMethodTarget_DrainSig) == 0);
    assert(_PyJitTarget_CAbi.args[_PyJIT_GPR][0] == A64_X0);
    uint32_t save_bytes = preserve_ret ? 24u : 0u;
    uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(save_bytes + 16u, 16u);
    int32_t fp_off = (int32_t)(sub - 16u);

    a64_cfi(a, _PyJIT_CFI_REMEMBER, 0, 0);
    a64_sub_imm(a, A64_SP, A64_SP, (int64_t)sub);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, sub);
    a64_stp64(a, A64_FP, A64_LR, A64_SP, fp_off);
    a64_cfi(a, _PyJIT_CFI_SAVED, A64_FP, 2);
    a64_cfi(a, _PyJIT_CFI_SAVED, A64_LR, 1);
    if (preserve_ret) {
        a64_stp64(a, A64_X0, A64_X1, A64_SP, 0);
        a64_str_d(a, 0, A64_SP, 16);
    }
    a64_mov_rr(a, A64_X0, MJ_PIN_TSTATE);
    a64_call_abs(a, (const void *)_PyJit_DrainFinalizers);
    if (preserve_ret) {
        a64_ldp64(a, A64_X0, A64_X1, A64_SP, 0);
        a64_ldr_d(a, 0, A64_SP, 16);
    }
    a64_ldp64(a, A64_FP, A64_LR, A64_SP, fp_off);
    a64_add_imm(a, A64_SP, A64_SP, (int64_t)sub);
    a64_cfi(a, _PyJIT_CFI_OFFSET_CFA, 0, 0);
    a64_ret(a);
    a64_cfi(a, _PyJIT_CFI_RESTORE, 0, 0);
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
            a64_mov_rr(&a, TAIL_ARG(0), MJ_PIN_TSTATE);
            a64_mov_rr(&a, TAIL_ARG(1), MJ_PIN_FRAME);
            a64_load(&a, TAIL_ARG(2), TAIL_ARG(1),
                     (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
            a64_add_rr_sh(&a, TAIL_ARG(2), TAIL_ARG(2), A64_SCRATCH0,
                          A64_SHIFT_LSL, 3);
            a64_load(&a, TAIL_ARG(3), TAIL_ARG(2), 0, 8, 0);
            a64_b_abs(&a, word_tgts[i]);
        }

        uint32_t disp_off = a.len;
        emit_dispatch_tail_asm(&a);

        uint32_t trace_hot_off = a.len;
        a64_mov_rr(&a, TAIL_ARG(0), MJ_PIN_TSTATE);
        a64_mov_rr(&a, TAIL_ARG(1), MJ_PIN_FRAME);
        a64_load(&a, TAIL_ARG(2), TAIL_ARG(1),
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        a64_add_rr_sh(&a, TAIL_ARG(2), TAIL_ARG(2), A64_SCRATCH0,
                      A64_SHIFT_LSL, 3);
        a64_mov_rr(&a, TAIL_ARG(3), A64_SCRATCH1);
        a64_b_abs(&a, (const void *)_PyEval_JitTraceHot);

        uint32_t redir_off = a.len;
        a64_mov_rr(&a, TAIL_ARG(0), MJ_PIN_TSTATE);
        a64_mov_rr(&a, TAIL_ARG(1), MJ_PIN_FRAME);
        a64_load(&a, TAIL_ARG(2), TAIL_ARG(1),
                 (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
        a64_mov_imm(&a, TAIL_ARG(3), 0);
        a64_b_abs(&a, (const void *)_PyEval_JitInterpret);

        uint32_t raise_word_off = a.len;
        a64_lsr_imm(&a, A64_SCRATCH1, A64_SCRATCH0, 16);
        a64_ubfx(&a, A64_SCRATCH0, A64_SCRATCH0, 0, 16);
        a64_load(&a, A64_X9, MJ_PIN_FRAME,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        a64_add_rr_sh(&a, A64_SCRATCH0, A64_X9, A64_SCRATCH0,
                      A64_SHIFT_LSL, 3);

        uint32_t raise_off = a.len;
        a64_store(&a, A64_SCRATCH0, MJ_PIN_FRAME,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
        a64_mov_rr(&a, TAIL_ARG(0), MJ_PIN_TSTATE);
        a64_mov_rr(&a, TAIL_ARG(1), MJ_PIN_FRAME);
        a64_load(&a, A64_X9, TAIL_ARG(0),
                 (int32_t)offsetof(_PyThreadStateImpl, eval_activation), 8, 0);
        a64_store(&a, A64_SCRATCH0, A64_X9,
                  (int32_t)offsetof(_PyEvalActivation, exit_next), 8);
        a64_store(&a, A64_SCRATCH1, A64_X9,
                  (int32_t)offsetof(_PyEvalActivation, exit_entry), 4);
        a64_mov_rr(&a, TAIL_ARG(2), A64_SCRATCH0);
        a64_mov_imm(&a, TAIL_ARG(3), 0);
        a64_b_abs(&a, (const void *)_PyEval_JitProcessError);

        uint32_t fast_bail_off = a.len;
        emit_fast_bail_switch_asm(&a);

        uint32_t drain_off[2] = {0, 0};
        for (int pr = 0; pr < 2 && !a.failed; pr++) {
            drain_off[pr] = a.len;
            emit_shared_drain_asm(&a, pr);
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
            for (int pr = 0; pr < 2; pr++) {
                mj_shared_exits_tbl.drain[pr] = base + drain_off[pr];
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
emit_tramp_word(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                MJTrampolines *tramps, int label, const void *target,
                MJFastBailKind bail_kind)
{
    static_assert(sizeof(_PyIRWord) == 8,
                  "method-JIT tramp_word assumes 8-byte _PyIRWord");
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(label));
    if (tail_only_saves_fp_lr()) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            int idx = (bail_kind == MJ_BAIL_DIVERTED) ? 1
                    : (bail_kind == MJ_BAIL_MISS) ? 2 : 0;
            if (m->has_fast_entry) {
                tramps->used |= MJ_TRAMP_FAST_RET_BAIL_WORD;
                emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
                uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
                a64_mov_imm(&c->a, A64_X1, (int64_t)bail_kind);
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail_word));
                a64_patch_fwd(&c->a, tail);
            }
            emit_mj_epilogue(c, m);
            a64_b_abs(&c->a, sh->word_tail[idx]);
            emit_mj_epilogue_cfi_restore(c);
            return;
        }
    }
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    a64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    a64_add_rr_sh(&c->a, TAIL_ARG(2), TAIL_ARG(2), A64_SCRATCH0,
                  A64_SHIFT_LSL, 3);
    if (m->has_fast_entry) {
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
        uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
        a64_store(&c->a, TAIL_ARG(2), MJ_PIN_FRAME,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
        emit_fast_bail_ret(c, tramps, bail_kind);
        a64_patch_fwd(&c->a, tail);
    }
    a64_load(&c->a, TAIL_ARG(3), TAIL_ARG(2), 0, 8, 0);
    emit_mj_epilogue(c, m);
    a64_b_abs(&c->a, target);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_dispatch_body(_PyJitCodegen *c, const _PyJitMethodEmit *m, int entry_zero,
                   int skip_fast_check, int in_tramp, MJTrampolines *tramps)
{
    static_assert(sizeof(_PyIRWord) == sizeof(void *),
                  "method-JIT direct dispatch assumes sizeof(_PyIRWord) == sizeof(void *)");
    static_assert(sizeof(((_PyThreadStateImpl *)0)->jit_departing) == 1,
                  "method-JIT direct dispatch assumes jit_departing is 1 byte");
    static_assert(sizeof(((_PyCodeExec *)0)->nwords) == 4,
                  "method-JIT direct dispatch assumes _PyCodeExec.nwords is 4 bytes");
    if (m->has_fast_entry && !skip_fast_check) {
        if (!in_tramp) {
            tramps->used |= MJ_TRAMP_DISPATCH;
            emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
            a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(tramps->tramp_dispatch));
        }
        else {
            emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
            uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
            a64_store(&c->a, TAIL_ARG(1), MJ_PIN_TSTATE,
                      (int32_t)offsetof(PyThreadState, current_frame), 8);
            a64_store(&c->a, TAIL_ARG(2), TAIL_ARG(1),
                      (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
            emit_fast_bail_ret(c, tramps, MJ_BAIL_DISPATCH);
            a64_patch_fwd(&c->a, tail);
        }
    }
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_mov_imm(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);

    if (in_tramp && !entry_zero) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            a64_b_abs(&c->a, sh->dispatch_tail);
            emit_mj_epilogue_cfi_restore(c);
            return;
        }
    }

    if (entry_zero) {
        emit_dispatch_lltrace_guard(c);
        int32_t entries_disp =
            (int32_t)offsetof(_PyCodeExec, jit_entries) - (int32_t)sizeof(_PyCodeExec);
        a64_load(&c->a, A64_SCRATCH1, TAIL_ARG(2), entries_disp, 8, 0);
        a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
        a64_b_cond_abs(&c->a, A64_CC_EQ, (const void *)_PyEval_JitDispatchInterp);
        a64_load(&c->a, A64_X9, A64_SCRATCH1, 0, 8, 0);
        emit_dispatch_stats(c);
        a64_br(&c->a, A64_X9);
        emit_mj_epilogue_cfi_restore(c);
        return;
    }
    emit_dispatch_tail_asm(&c->a);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_dispatch(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                    MJTrampolines *tramps)
{
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_dispatch));
    emit_dispatch_body(c, m, 0, 0, 1, tramps);
}

static void
emit_tramp_trace_hot(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                     MJTrampolines *tramps)
{
    /* A64_SCRATCH0 = target word index, A64_SCRATCH1 = slot_ptr */
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_trace_hot));
    if (tail_only_saves_fp_lr()) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            if (m->has_fast_entry) {
                tramps->used |= MJ_TRAMP_FAST_RET_BAIL_WORD;
                a64_mov_rr(&c->a, A64_X9, A64_SCRATCH1);
                emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
                uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
                a64_mov_imm(&c->a, A64_X1, (int64_t)MJ_BAIL_INTERPRET);
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail_word));
                a64_patch_fwd(&c->a, tail);
                a64_mov_rr(&c->a, A64_SCRATCH1, A64_X9);
            }
            emit_mj_epilogue(c, m);
            a64_b_abs(&c->a, sh->trace_hot_tail);
            emit_mj_epilogue_cfi_restore(c);
            return;
        }
    }
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    a64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    a64_add_rr_sh(&c->a, TAIL_ARG(2), TAIL_ARG(2), A64_SCRATCH0,
                  A64_SHIFT_LSL, 3);
    if (m->has_fast_entry) {
        a64_mov_rr(&c->a, A64_X9, A64_SCRATCH1);
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
        uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
        a64_store(&c->a, TAIL_ARG(2), MJ_PIN_FRAME,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_INTERPRET);
        a64_patch_fwd(&c->a, tail);
        a64_mov_rr(&c->a, TAIL_ARG(3), A64_X9);
    }
    else {
        a64_mov_rr(&c->a, TAIL_ARG(3), A64_SCRATCH1);
    }
    emit_mj_epilogue(c, m);
    a64_b_abs(&c->a, (const void *)_PyEval_JitTraceHot);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_redirect(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                    MJTrampolines *tramps)
{
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_redirect));
    if (m->has_fast_entry) {
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
        uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_REDIRECT);
        a64_patch_fwd(&c->a, tail);
    }
    if (tail_only_saves_fp_lr()) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            emit_mj_epilogue(c, m);
            a64_b_abs(&c->a, sh->redirect_tail);
            emit_mj_epilogue_cfi_restore(c);
            return;
        }
    }
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    a64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    a64_mov_imm(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    a64_b_abs(&c->a, (const void *)_PyEval_JitInterpret);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_raise(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                 MJTrampolines *tramps)
{
    static_assert(sizeof(((_PyEvalActivation *)0)->exit_entry) == 4,
                  "_PyEvalActivation.exit_entry must be 4 bytes");
    static_assert(sizeof(_PyIRWord) == 8,
                  "method-JIT tramp_raise_word assumes 8-byte _PyIRWord");
    if (!m->has_fast_entry && tail_only_saves_fp_lr()) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            if (tramps->used & MJ_TRAMP_RAISE_WORD) {
                _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
                emit_mj_epilogue(c, m);
                a64_b_abs(&c->a, sh->raise_word_tail);
                emit_mj_epilogue_cfi_restore(c);
            }
            if (tramps->used & MJ_TRAMP_RAISE) {
                _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_raise));
                emit_mj_epilogue(c, m);
                a64_b_abs(&c->a, sh->raise_tail);
                emit_mj_epilogue_cfi_restore(c);
            }
            return;
        }
    }
    if (tramps->used & MJ_TRAMP_RAISE_WORD) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
        a64_lsr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH0, 16);
        a64_ubfx(&c->a, A64_SCRATCH0, A64_SCRATCH0, 0, 16);
        a64_load(&c->a, A64_X9, MJ_PIN_FRAME,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        a64_add_rr_sh(&c->a, A64_SCRATCH0, A64_X9, A64_SCRATCH0,
                      A64_SHIFT_LSL, 3);
    }
    if (tramps->used & MJ_TRAMP_RAISE) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_raise));
    }
    a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
              (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    a64_load(&c->a, A64_X9, TAIL_ARG(0),
             (int32_t)offsetof(_PyThreadStateImpl, eval_activation), 8, 0);
    a64_store(&c->a, A64_SCRATCH0, A64_X9,
              (int32_t)offsetof(_PyEvalActivation, exit_next), 8);
    a64_store(&c->a, A64_SCRATCH1, A64_X9,
              (int32_t)offsetof(_PyEvalActivation, exit_entry), 4);
    if (m->has_fast_entry) {
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
        uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_RAISE);
        a64_patch_fwd(&c->a, tail);
    }
    a64_mov_rr(&c->a, TAIL_ARG(2), A64_SCRATCH0);
    a64_mov_imm(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    a64_b_abs(&c->a, (const void *)_PyEval_JitProcessError);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_fast_bail(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                     MJTrampolines *tramps)
{
    /* Entry: x1 = MJFastBailKind, x2 = trace_entry (if MJ_BAIL_TRACE). */
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_fast_bail));
    if (m->has_fast_entry) {
        tramps->used |= MJ_TRAMP_FAST_RET_BAIL;
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
        a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(tramps->tramp_fast_ret_bail));
    }
    a64_mov_rr(&c->a, A64_X9, A64_X2);
    a64_mov_rr(&c->a, A64_SCRATCH0, A64_X1);
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_load(&c->a, TAIL_ARG(1), TAIL_ARG(0),
             (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
    a64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
    emit_mj_epilogue(c, m);

    const MJSharedExits *sh = mj_get_shared_exits();
    if (sh != NULL) {
        a64_b_abs(&c->a, sh->fast_bail_tail);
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
        a64_load(&c->a, A64_SCRATCH1, MJ_PIN_FRAME,
                 (int32_t)offsetof(_PyInterpreterFrame, flags), 1, 0);
        a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PyFRAME_F_DISTURBED);
        if (reload_lbl >= 0) {
            a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(reload_lbl));
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(reload_back_lbl));
        }
        else {
            uint32_t skip_rl = a64_b_cond_fwd(&c->a, A64_CC_EQ);
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            a64_patch_fwd(&c->a, skip_rl);
        }
    }
    if (direct) {
        int32_t off0 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                 sizeof(PyValue) * (size_t)slot0);
        a64_store(&c->a, A64_X0, MJ_PIN_FRAME, off0, 8);
        if (is_tuple2) {
            int32_t off1 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                     sizeof(PyValue) * (size_t)slot1);
            a64_store(&c->a, A64_X1, MJ_PIN_FRAME, off1, 8);
        }
        (void)drain_w;
        (void)tramps;
    }
    else {
        _PyMethodTarget_StoreTplSlot(c, ret_tpl0, gpr_loc(A64_X0),
                                     _PyJIT_GPR, 8, 0, 0);
        if (is_tuple2) {
            _PyMethodTarget_StoreTplSlot(c, ret_tpl1, gpr_loc(A64_X1),
                                         _PyJIT_GPR, 8, 0, 0);
        }
    }
    if (target_bid != next_bid) {
        a64_b(&c->a, jit_label_from_raw(m->blocks[target_bid].label));
    }
}

/* ---- Speculative frameless leaf_entry ---- */

static const int LEAF_ARG_REGS[MJ_LEAF_MAX_ARGS] = {
    A64_X0, A64_X1, A64_X2, A64_X3
};

static void
emit_leaf_xdup_x0(_PyJitCodegen *c)
{
    a64_tst_imm(&c->a, A64_X0, (uint64_t)Py_OWNED_MASK);
    uint32_t sk = a64_b_cond_fwd(&c->a, A64_CC_NE);
    int32_t rc_off = (int32_t)offsetof(PyObject, ob_refcnt);
    a64_load(&c->a, A64_SCRATCH0, A64_X0, rc_off, 4, 0);
    a64_add_imm32(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_store(&c->a, A64_SCRATCH0, A64_X0, rc_off, 4);
#ifdef Py_REF_DEBUG
    a64_load(&c->a, A64_SCRATCH0, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    int32_t rt_off = (int32_t)offsetof(PyInterpreterState, object_state.reftotal);
    a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0, rt_off, 8, 0);
    a64_add_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, 1);
    a64_store(&c->a, A64_SCRATCH1, A64_SCRATCH0, rt_off, 8);
#endif
    a64_patch_fwd(&c->a, sk);
}

void
_PyMethodTarget_EmitLeafOuterPrologue(_PyJitCodegen *c,
                                      const _PyJitMethodEmit *m,
                                      MJTrampolines *tramps, int restore_cie,
                                      uint32_t saved_mask, int npushes,
                                      uint32_t frame_size, int32_t r13_disp,
                                      uint32_t read_slots, int leaf_rec_lbl,
                                      int leaf_bail_early_lbl,
                                      uint32_t *leaf_entry_off)
{
    assert(m->has_leaf_entry);
    if (restore_cie) {
        a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    }
    *leaf_entry_off = c->a.len;
    if (tramps->leaf_entry_lbl >= 0) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->leaf_entry_lbl));
    }
    if (tramps->leaf_entry_body_lbl >= 0) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->leaf_entry_body_lbl));
    }
#ifdef Py_DEBUG
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_FRAME,
             (int32_t)offsetof(_PyInterpreterFrame, flags), 1, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PyFRAME_F_LLTRACE);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(leaf_bail_early_lbl));
#endif
    /* Guard caller->depth < tstate->depth_soft (x6 = remaining budget). */
    a64_load(&c->a, A64_X6, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, depth_soft), 4, 1);
    a64_load(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
             (int32_t)offsetof(_PyInterpreterFrame, depth), 4, 1);
    a64_subs_rr(&c->a, A64_X6, A64_X6, A64_SCRATCH0);
    a64_b_cond(&c->a, A64_CC_LE, jit_label_from_raw(leaf_bail_early_lbl));

    if (m->leaf_is_recursive) {
        a64_mov_imm(&c->a, A64_X5, MJ_LEAF_MAX_DEPTH);
        a64_cmp_rr(&c->a, A64_X6, A64_X5);
        a64_csel(&c->a, A64_X5, A64_X6, A64_X5, A64_CC_LT);
        a64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        a64_stp64_pre(&c->a, A64_FP, A64_LR, A64_SP, -16);
        a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, 16);
        a64_cfi(&c->a, _PyJIT_CFI_SAVED, A64_FP, 2);
        a64_cfi(&c->a, _PyJIT_CFI_SAVED, A64_LR, 1);
        a64_bl(&c->a, jit_label_from_raw(leaf_rec_lbl));
        a64_ldp64_post(&c->a, A64_FP, A64_LR, A64_SP, 16);
        a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        uint32_t bail_ret = a64_cbz_fwd(&c->a, A64_X0);
        emit_leaf_xdup_x0(c);
        a64_patch_fwd(&c->a, bail_ret);
        a64_ret(&c->a);

        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_bail_early_lbl));
        a64_mov_imm(&c->a, A64_X0, 0);
        a64_ret(&c->a);

        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_rec_lbl));
    }

    _PyJitA64_EmitPrologueMask(&c->a, saved_mask, frame_size, npushes, 1,
                               &_PyJitTarget_TailAbi);
    if (m->leaf_is_recursive) {
        a64_mov_rr(&c->a, _PyMethodTarget_PinLocalReg(1), A64_X5);
    }
    a64_add_imm(&c->a, MJ_PIN_FRAME, A64_SP, (int64_t)r13_disp);
    if (m->leaf_calls_other) {
        a64_add_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
        a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
                  (int32_t)offsetof(_PyInterpreterFrame, depth), 4);
#ifdef Py_DEBUG
        emit_store_imm(&c->a, 0, MJ_PIN_FRAME,
                       (int32_t)offsetof(_PyInterpreterFrame, flags), 1);
#endif
    }
    if (m->leaf_uses_funcobj) {
        a64_store(&c->a, A64_X4, MJ_PIN_FRAME,
                  (int32_t)offsetof(_PyInterpreterFrame, f_funcobj), 8);
    }
    for (uint8_t i = 0; i < m->leaf_argc; i++) {
        a64_store(&c->a, LEAF_ARG_REGS[i], MJ_PIN_FRAME,
                  (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * (uint32_t)i),
                  8);
    }
    uint32_t cfirst = m->exec->const_first;
    uint32_t cend = cfirst + m->exec->nconst;
    for (uint32_t s = m->leaf_argc; s < cfirst && s < m->leaf_nslots; s++) {
        if (read_slots & (1u << s)) {
            emit_store_imm(&c->a, 0, MJ_PIN_FRAME,
                           (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * s),
                           8);
        }
    }
    if (m->exec->const_image != NULL) {
        for (uint32_t s = cfirst; s < cend && s < m->leaf_nslots; s++) {
            if (read_slots & (1u << s)) {
                PyValueBorrow cv = m->exec->const_image[s - cfirst];
                a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)_PyValue_Word(cv));
                a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
                          (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * s),
                          8);
            }
        }
    }
}

void
_PyMethodTarget_EmitLeafReturnBlock(_PyJitCodegen *c, uint16_t ret_slot,
                                    int leaf_ret_lbl, int is_last)
{
    a64_load(&c->a, A64_X0, MJ_PIN_FRAME,
             (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * (uint32_t)ret_slot),
             8, 0);
    if (!is_last) {
        a64_b(&c->a, jit_label_from_raw(leaf_ret_lbl));
    }
}

void
_PyMethodTarget_EmitLeafPollJump(_PyJitCodegen *c, int leaf_bail_lbl,
                                 int tgt_lbl, int next_lbl)
{
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PY_EVAL_EVENTS_MASK);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(leaf_bail_lbl));
    if (tgt_lbl != next_lbl) {
        a64_b(&c->a, jit_label_from_raw(tgt_lbl));
    }
}

static void
emit_leaf_load_fn_and_args(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                           const _PyJitMethodBlockEmit *b, int allow_pinned)
{
    _PyJitLoc lf = c->cur[b->u.dispatch.frame];
    if (b->u.dispatch.leaf_is_bound) {
        _PyJitLoc lp = c->cur[b->u.dispatch.pc];
        _PyJitMove mv[2] = {
            {gpr_loc(A64_X4), lf, _PyJIT_GPR},
            {gpr_loc(A64_X0), lp, _PyJIT_GPR},
        };
        _PyJitAlloc_ParallelMove(c, mv, 2);
    }
    else {
        _PyJitTarget_Move(c, gpr_loc(A64_X4), lf, _PyJIT_GPR);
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
            a64_mov_rr(&c->a, LEAF_ARG_REGS[i], preg);
        }
        else {
            a64_load(&c->a, LEAF_ARG_REGS[i], MJ_PIN_FRAME,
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
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PY_EVAL_EVENTS_MASK);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(leaf_bail_lbl));
    emit_leaf_load_fn_and_args(c, m, b, 0);
    a64_subs_imm12(&c->a, A64_X5, _PyMethodTarget_PinLocalReg(1), 1, 0);
    a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(leaf_bail_lbl));
    a64_bl(&c->a, jit_label_from_raw(leaf_rec_lbl));
    a64_cmp_imm(&c->a, A64_X0, 0);
    a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(leaf_bail_lbl));
    a64_store(&c->a, A64_X0, MJ_PIN_FRAME,
              (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                        8u * (uint32_t)b->u.dispatch.dst_slot),
              8);
    if (tgt_lbl != next_lbl) {
        a64_b(&c->a, jit_label_from_raw(tgt_lbl));
    }
}

void
_PyMethodTarget_EmitLeafOtherCall(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  const _PyJitMethodBlockEmit *b, MJTrampolines *tramps,
                                  int leaf_bail_lbl, int tgt_lbl, int next_lbl)
{
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PY_EVAL_EVENTS_MASK);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(leaf_bail_lbl));
    emit_leaf_load_fn_and_args(c, m, b, 0);
    if (tramps->leaf_fb_ret0_lbl < 0) {
        tramps->leaf_fb_ret0_lbl = _PyJitAsm_NewLabel(&c->a).id;
    }
    uint32_t call_off = c->a.len;
    a64_bl(&c->a, jit_label_from_raw(tramps->leaf_fb_ret0_lbl));
    mj_record_call_patch(c, tramps, call_off, tramps->leaf_fb_ret0_lbl,
                         (_PyCodeExec *)b->u.dispatch.leaf_callee_exec,
                         MJ_CALL_PATCH_LEAF_PURE);
    a64_cmp_imm(&c->a, A64_X0, 0);
    a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(leaf_bail_lbl));
    /* Undo pure-leaf callee xdup so our borrowed leaf body stays balanced. */
    a64_tst_imm(&c->a, A64_X0, (uint64_t)Py_OWNED_MASK);
    uint32_t sk = a64_b_cond_fwd(&c->a, A64_CC_NE);
    int32_t rc_off = (int32_t)offsetof(PyObject, ob_refcnt);
    a64_load(&c->a, A64_SCRATCH0, A64_X0, rc_off, 4, 0);
    a64_sub_imm32(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_store(&c->a, A64_SCRATCH0, A64_X0, rc_off, 4);
#ifdef Py_REF_DEBUG
    a64_load(&c->a, A64_SCRATCH0, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, interp), 8, 0);
    int32_t rt_off = (int32_t)offsetof(PyInterpreterState, object_state.reftotal);
    a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0, rt_off, 8, 0);
    a64_sub_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, 1);
    a64_store(&c->a, A64_SCRATCH1, A64_SCRATCH0, rt_off, 8);
#endif
    a64_patch_fwd(&c->a, sk);
    a64_store(&c->a, A64_X0, MJ_PIN_FRAME,
              (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                        8u * (uint32_t)b->u.dispatch.dst_slot),
              8);
    if (tgt_lbl != next_lbl) {
        a64_b(&c->a, jit_label_from_raw(tgt_lbl));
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
        emit_leaf_xdup_x0(c);
    }
    _PyJitA64_EmitEpilogueMask(&c->a, saved_mask, frame_size, npushes);
    a64_ret(&c->a);
    _PyJitA64_EmitEpilogueCfiRestore(&c->a, frame_size, npushes);

    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_bail_lbl));
    a64_mov_imm(&c->a, A64_X0, 0);
    _PyJitA64_EmitEpilogueMask(&c->a, saved_mask, frame_size, npushes);
    a64_ret(&c->a);
    _PyJitA64_EmitEpilogueCfiRestore(&c->a, frame_size, npushes);

    a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);

    if (!m->leaf_is_recursive) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(leaf_bail_early_lbl));
        a64_mov_imm(&c->a, A64_X0, 0);
        a64_ret(&c->a);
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
    a64_bl(&c->a, jit_label_from_raw(tramps->leaf_fb_ret0_lbl));
    mj_record_call_patch(c, tramps, call_off, tramps->leaf_fb_ret0_lbl,
                         (_PyCodeExec *)b->u.dispatch.leaf_callee_exec,
                         MJ_CALL_PATCH_LEAF);
    a64_cmp_imm(&c->a, A64_X0, 0);
    a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(fb_lbl));
    if (b->u.dispatch.leaf_direct_ret) {
        a64_store(&c->a, A64_X0, MJ_PIN_FRAME,
                  (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                            8u * (uint32_t)b->u.dispatch.dst_slot),
                  8);
    }
    else {
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl0, gpr_loc(A64_X0),
                                     _PyJIT_GPR, 8, 0, 0);
    }
    if (b->u.dispatch.ret1_bid != next_bid) {
        a64_b(&c->a, jit_label_from_raw(m->blocks[b->u.dispatch.ret1_bid].label));
    }
}

static void
emit_fast_call_terminator(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                          const _PyJitMethodBlockEmit *b, MJTrampolines *tramps,
                          int32_t next_bid)
{
    MJFastCallPlan plan;
    if (_PyMethodTarget_PlanFastCall(c, m, b, tramps, &plan) < 0) {
        return;
    }

    /* Stage 1 (ABI setup): X0 = callee frame; A64_SCRATCH0 (x16) = callee
     * ir_words for indirect calls (if pc is already in X0, copy it to
     * A64_SCRATCH0 first). Direct calls omit ir_words because call_patches
     * patches the call target directly. Return arrives in X0 (and X1 for
     * tuple2); X0 == 0 signals bailout with reason in X1. */
    if (plan.direct_callee != NULL) {
        _PyJitTarget_Move(c, gpr_loc(A64_X0), c->cur[b->u.dispatch.frame], _PyJIT_GPR);
    }
    else if (b->u.dispatch.pc != _PyJIT_NO_REF) {
        _PyJitLoc lf = c->cur[b->u.dispatch.frame];
        _PyJitLoc lp = c->cur[b->u.dispatch.pc];
        if (lp.where == _PyJIT_LOC_GPR && lp.reg == A64_X0) {
            _PyJitTarget_Move(c, gpr_loc(A64_SCRATCH0), lp, _PyJIT_GPR);
            _PyJitTarget_Move(c, gpr_loc(A64_X0), lf, _PyJIT_GPR);
        }
        else {
            _PyJitTarget_Move(c, gpr_loc(A64_X0), lf, _PyJIT_GPR);
            _PyJitTarget_Move(c, gpr_loc(A64_SCRATCH0), lp, _PyJIT_GPR);
        }
    }
    else {
        _PyJitTarget_Move(c, gpr_loc(A64_X0), c->cur[b->u.dispatch.frame], _PyJIT_GPR);
        a64_load(&c->a, A64_SCRATCH0, A64_X0,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    }
    /* Stage 2 (pre-call guards): bound native fast-call recursion depth and
     * bypass fast entry when lltrace is active so slow dispatch handles it. */
    a64_load(&c->a, A64_SCRATCH1, A64_X0,
             (int32_t)offsetof(_PyInterpreterFrame, depth), 4, 0);
    a64_cmp_imm32(&c->a, A64_SCRATCH1, MJ_FAST_CALL_MAX_DEPTH);
    a64_b_cond(&c->a, A64_CC_CS, jit_label_from_raw(plan.fallback_lbl));
#ifdef Py_DEBUG
    a64_load(&c->a, A64_SCRATCH1, A64_X0,
             (int32_t)offsetof(_PyInterpreterFrame, flags), 1, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PyFRAME_F_LLTRACE);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(plan.fallback_lbl));
#endif

    /* Stage 3 (mode dispatch): ir_words points immediately past the _PyCodeExec
     * header, so negative t2_disp/fe_disp read jit_fast_entry[_tuple2]. */
    int32_t t2_disp = (int32_t)offsetof(_PyCodeExec, jit_fast_entry_tuple2) -
                      (int32_t)sizeof(_PyCodeExec);
    if (plan.has_tail_t2) {
        /* Only emit an unboxed tuple2 call when this frame itself was entered
         * with fast_mode == 2; otherwise fall back to single-value fast1. */
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 2);
        a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(plan.try_fast1_lbl));
        if (plan.direct_callee != NULL) {
            uint32_t call_off = c->a.len;
            a64_bl(&c->a, jit_label_from_raw(tramps->fast2_fb_ret0_lbl));
            mj_record_call_patch(c, tramps, call_off, tramps->fast2_fb_ret0_lbl,
                                 plan.direct_callee, MJ_CALL_PATCH_FAST2);
        }
        else {
            a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0, t2_disp, 8, 0);
            a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
            a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(plan.try_fast1_lbl));
            a64_blr(&c->a, A64_SCRATCH1);
        }
        a64_cmp_imm(&c->a, A64_X0, 0);
        a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(plan.bail_lbl));
        /* Re-check caller's tuple2 entry after return: if unit invalidation
         * cleared it during the call, box (X0, X1) at box_t2_lbl instead of
         * forwarding unboxed slots to tail_t2_bid. */
        a64_load(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0, t2_disp, 8, 0);
        a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
        a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(plan.box_t2_lbl));
        _PyMethodTarget_ReloadPinnedLocalsIfDisturbed(c, m, tramps, 0);
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl0, gpr_loc(A64_X0),
                                     _PyJIT_GPR, 8, 0, 0);
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl1, gpr_loc(A64_X1),
                                     _PyJIT_GPR, 8, 0, 0);
        if (b->u.dispatch.tail_t2_bid != next_bid) {
            a64_b(&c->a, jit_label_from_raw(m->blocks[b->u.dispatch.tail_t2_bid].label));
        }
    }
    else if (plan.has_u2) {
        /* Unpack-2 path: call tuple2 fast entry (falling back to fast1 if the
         * callee lacks one) and unpack (X0, X1) into the two target slots. */
        if (plan.direct_callee != NULL) {
            uint32_t call_off = c->a.len;
            a64_bl(&c->a, jit_label_from_raw(tramps->fast2_fb_ret0_lbl));
            mj_record_call_patch(c, tramps, call_off, tramps->fast2_fb_ret0_lbl,
                                 plan.direct_callee, MJ_CALL_PATCH_FAST2);
        }
        else {
            a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0, t2_disp, 8, 0);
            a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
            a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(plan.try_fast1_lbl));
            a64_blr(&c->a, A64_SCRATCH1);
        }
        a64_cmp_imm(&c->a, A64_X0, 0);
        a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(plan.bail_lbl));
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
            a64_bl(&c->a, jit_label_from_raw(tramps->fast1_fb_ret0_lbl));
            mj_record_call_patch(c, tramps, call_off, tramps->fast1_fb_ret0_lbl,
                                 plan.direct_callee, MJ_CALL_PATCH_FAST1);
        }
        else {
            int32_t fe_disp = (int32_t)offsetof(_PyCodeExec, jit_fast_entry) -
                              (int32_t)sizeof(_PyCodeExec);
            a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0, fe_disp, 8, 0);
            a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
            a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(plan.fallback_lbl));
            a64_blr(&c->a, A64_SCRATCH1);
        }
        a64_cmp_imm(&c->a, A64_X0, 0);
        a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(plan.bail_lbl));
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
emit_tramp_drain(_PyJitCodegen *c, const _PyJitMethodEmit *m, int label,
                 uint32_t above, int preserve_ret)
{
    uint32_t cfa_on_call = above + c->frame_size;
    uint32_t drain_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_DrainSig);
    assert(drain_out != UINT32_MAX);
    uint32_t save_bytes = preserve_ret ? 24u : 0u;
    uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(drain_out + save_bytes + 16u, 16u);
    int32_t fp_off = (int32_t)(sub - 16u);

    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(label));
    assert(c->npushes >= 2);
    if (m->npinned_locals == 0) {
        const MJSharedExits *sh = mj_get_shared_exits();
        if (sh != NULL) {
            a64_b_abs(&c->a, sh->drain[preserve_ret != 0]);
            return;
        }
    }
    a64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    a64_sub_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
    a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    a64_stp64(&c->a, A64_FP, A64_LR, A64_SP, fp_off);
    if (preserve_ret) {
        a64_stp64(&c->a, A64_X0, A64_X1, A64_SP, (int32_t)drain_out);
        a64_str_d(&c->a, 0, A64_SP, (int32_t)(drain_out + 16u));
    }
    _PyTraceCallArg arg = value_arg(gpr_loc(MJ_PIN_TSTATE));
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyJit_DrainFinalizers,
                           &_PyMethodTarget_DrainSig, &arg, NULL, &layout) < 0) {
        return;
    }
    _PyMethodTarget_ReloadPinnedLocals(c, m);
    if (preserve_ret) {
        a64_ldp64(&c->a, A64_X0, A64_X1, A64_SP, (int32_t)drain_out);
        a64_ldr_d(&c->a, 0, A64_SP, (int32_t)(drain_out + 16u));
    }
    a64_ldp64(&c->a, A64_FP, A64_LR, A64_SP, fp_off);
    a64_add_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
    a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    a64_ret(&c->a);
    a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
}

/* ---- Target-specific block terminators ---- */

static void
emit_term_jump_warm(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                    const _PyJitMethodBlockEmit *b, int32_t next_bid,
                    MJSiteEmit *site_emits, uint8_t cur_dirty)
{
    MJSiteEmit *se = &site_emits[b->u.jump_warm.site_idx];
    assert(!se->emitted);
    se->emitted = 1;
    se->word = b->u.jump_warm.word;
    se->target = b->u.jump_warm.target;
    se->target_bid = b->succ0;
    se->wb_flush = cur_dirty;
    se->poll_lbl = _PyJitAsm_NewLabel(&c->a).id;
    se->hot_lbl = _PyJitAsm_NewLabel(&c->a).id;
    a64_load(&c->a, A64_SCRATCH1, MJ_PIN_TSTATE,
             (int32_t)offsetof(PyThreadState, eval_breaker), 8, 0);
    a64_tst_imm(&c->a, A64_SCRATCH1, (uint64_t)_PY_EVAL_EVENTS_MASK);
    a64_b_cond(&c->a, A64_CC_NE, jit_label_from_raw(se->poll_lbl));
    /* 4-byte OSR gate (NOP until linked -> B L_osr_w). */
    se->gate_off = c->a.len;
    a64_nop(&c->a);
    /* Backedge counter decrement. */
    _PyTraceSlot *slot = m->unit->sites[b->u.jump_warm.site_idx].slot;
    a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uintptr_t)slot);
    a64_load(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 4, 0);
    a64_sub_imm32(&c->a, A64_SCRATCH0, A64_SCRATCH0, 1);
    a64_store(&c->a, A64_SCRATCH0, A64_SCRATCH1, 0, 4);
    a64_cmp_imm32(&c->a, A64_SCRATCH0, 0);
    a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(se->hot_lbl));
    /* Inactive OSR bypass target: flush dirty locals + branch to loop body. */
    se->bypass_off = c->a.len;
    uint8_t fl_back = (uint8_t)(cur_dirty & ~m->blocks[b->succ0].wb_mask);
    if (fl_back != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, fl_back);
    }
    const _PyJitMethodBlockEmit *hdr = &m->blocks[b->succ0];
    int target_lbl = (hdr->loop_body_label >= 0) ? hdr->loop_body_label : hdr->label;
    if (b->succ0 != next_bid || hdr->loop_body_label >= 0) {
        a64_b(&c->a, jit_label_from_raw(target_lbl));
    }
}

static void
emit_term_materialize(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                      const _PyJitMethodBlockEmit *b, MJTrampolines *tramps)
{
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
    /* Sync-inlined coroutine materialization can fail on OOM and return NULL
     * with MemoryError set on tstate->current_frame. */
    if (md->flags & (MJ_MAT_F_SYNC_CORO | MJ_MAT_F_CHAIN)) {
        uint32_t mat_ok = a64_cbnz_fwd(&c->a, A64_X0);
        if (m->has_fast_entry) {
            emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
            uint32_t oom_tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
            emit_fast_bail_ret(c, tramps, MJ_BAIL_RAISE);
            a64_patch_fwd(&c->a, oom_tail);
        }
        a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
        a64_load(&c->a, TAIL_ARG(1), TAIL_ARG(0),
                 (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
        a64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1),
                 (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
        a64_mov_imm(&c->a, TAIL_ARG(3), 0);
        emit_mj_epilogue(c, m);
        a64_b_abs(&c->a, (const void *)_PyEval_JitProcessError);
        emit_mj_epilogue_cfi_restore(c);
        a64_patch_fwd(&c->a, mat_ok);
    }
    int drain_resume =
        (md->flags & (MJ_MAT_F_DRAIN | MJ_MAT_F_RAISE | MJ_MAT_F_MISS)) ==
        MJ_MAT_F_DRAIN;
    if (m->has_fast_entry) {
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
        uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
        MJFastBailKind bk = (md->flags & MJ_MAT_F_RAISE)
            ? MJ_BAIL_RAISE
            : (drain_resume
               ? MJ_BAIL_REDIRECT
               : ((md->flags & MJ_MAT_F_MISS) ? MJ_BAIL_MISS : MJ_BAIL_INTERPRET));
        emit_fast_bail_ret(c, tramps, bk);
        a64_patch_fwd(&c->a, tail);
    }
    a64_mov_rr(&c->a, TAIL_ARG(1), A64_X0);
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    int32_t pc_off = drain_resume
        ? (int32_t)offsetof(_PyInterpreterFrame, return_pc)
        : (int32_t)offsetof(_PyInterpreterFrame, instr_ptr);
    a64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), pc_off, 8, 0);
    if (md->flags & MJ_MAT_F_RAISE) {
        a64_mov_imm(&c->a, TAIL_ARG(3), 0);
        emit_mj_epilogue(c, m);
        a64_b_abs(&c->a, (const void *)_PyEval_JitProcessError);
    }
    else {
        a64_load(&c->a, TAIL_ARG(3), TAIL_ARG(2), 0, 8, 0);
        emit_mj_epilogue(c, m);
        const void *tgt = (md->flags & MJ_MAT_F_MISS)
            ? (const void *)_PyEval_JitMiss
            : (const void *)_PyEval_JitInterpret;
        a64_b_abs(&c->a, tgt);
    }
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_term_gen(_PyJitCodegen *c, const _PyJitMethodEmit *m,
              const _PyJitMethodBlockEmit *b, MJTrampolines *tramps,
              int inline_hot_dispatch)
{
    if (b->term == MJ_TERM_GEN_SUSPEND) {
        if (b->u.gen_suspend.state == UINT16_MAX) {
            _PyJitTarget_Move(c, gpr_loc(A64_X0),
                                c->loc[b->u.gen_suspend.value], _PyJIT_GPR);
            emit_mj_epilogue(c, m);
            a64_ret(&c->a);
            emit_mj_epilogue_cfi_restore(c);
            return;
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
        JitLabel err_lbl = _PyJitAsm_NewLabel(&c->a);
        a64_cmp_imm(&c->a, A64_X0, 0);
        a64_b_cond(&c->a, A64_CC_EQ, err_lbl);
        a64_mov_rr(&c->a, TAIL_ARG(1), A64_X0);
        a64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1),
                 (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
        if (!b->is_cold && inline_hot_dispatch) {
            emit_dispatch_body(c, m, 0, 0, 0, tramps);
        }
        else {
            tramps->used |= MJ_TRAMP_DISPATCH;
            a64_b(&c->a, jit_label_from_raw(tramps->tramp_dispatch));
        }
        _PyJitAsm_BindLabel(&c->a, err_lbl);
        a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
        a64_load(&c->a, TAIL_ARG(1), TAIL_ARG(0),
                 (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
        a64_mov_imm(&c->a, TAIL_ARG(2), 0);
        a64_mov_imm(&c->a, TAIL_ARG(3), 0);
        emit_mj_epilogue(c, m);
        a64_b_abs(&c->a, (const void *)_PyEval_JitProcessError);
        emit_mj_epilogue_cfi_restore(c);
        return;
    }
    _PyTraceCallArg args[4] = {
        value_arg(gpr_loc(MJ_PIN_TSTATE)),
        value_arg(gpr_loc(MJ_PIN_FRAME)),
        {_PyTRACE_SRC_VALUE, c->loc[b->u.gen_return.value], 0},
        {_PyTRACE_SRC_IMM, {0}, (int64_t)b->u.gen_return.is_empty},
    };
    _PyTraceCallLayout layout;
    (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_GenReturn,
                             &_PyMethodTarget_GenReturnSig, args, NULL, &layout);
    JitLabel err_lbl = _PyJitAsm_NewLabel(&c->a);
    a64_cmp_imm(&c->a, A64_X0, 0);
    a64_b_cond(&c->a, A64_CC_EQ, err_lbl);
    a64_mov_rr(&c->a, TAIL_ARG(1), A64_X0);
    a64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1),
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    if (!b->is_cold && inline_hot_dispatch) {
        emit_dispatch_body(c, m, 0, 0, 0, tramps);
    }
    else {
        tramps->used |= MJ_TRAMP_DISPATCH;
        a64_b(&c->a, jit_label_from_raw(tramps->tramp_dispatch));
    }
    _PyJitAsm_BindLabel(&c->a, err_lbl);
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_load(&c->a, TAIL_ARG(1), TAIL_ARG(0),
             (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
    a64_mov_imm(&c->a, TAIL_ARG(2), 0);
    a64_mov_imm(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    a64_b_abs(&c->a, (const void *)_PyEval_JitProcessError);
    emit_mj_epilogue_cfi_restore(c);
}

void
_PyMethodTarget_EmitTerminator(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               const _PyJitMethodBlockEmit *b, MJTrampolines *tramps,
                               int32_t next_bid, int inline_hot_dispatch,
                               MJSiteEmit *site_emits, uint8_t cur_dirty)
{
    switch (b->term) {
        case MJ_TERM_JUMP_WARM:
            emit_term_jump_warm(c, m, b, next_bid, site_emits, cur_dirty);
            break;
        case MJ_TERM_MATERIALIZE:
            emit_term_materialize(c, m, b, tramps);
            break;
        case MJ_TERM_GEN_SUSPEND:
        case MJ_TERM_GEN_RETURN:
            emit_term_gen(c, m, b, tramps, inline_hot_dispatch);
            break;
        case MJ_TERM_EXIT_INTERPRET:
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)b->u.exit.word);
            tramps->used |= MJ_TRAMP_INTERPRET;
            a64_b(&c->a, jit_label_from_raw(tramps->tramp_interpret));
            break;
        case MJ_TERM_EXIT_MISS:
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)b->u.exit.word);
            tramps->used |= MJ_TRAMP_MISS;
            a64_b(&c->a, jit_label_from_raw(tramps->tramp_miss));
            break;
        case MJ_TERM_EXIT_RAISE:
            if (!b->u.exit_raise.use_frame_ip &&
                b->u.exit_raise.word <= 0xFFFFu &&
                b->u.exit_raise.entry <= 0xFFFFu)
            {
                uint32_t packed = b->u.exit_raise.word | (b->u.exit_raise.entry << 16);
                a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)packed);
                tramps->used |= MJ_TRAMP_RAISE_WORD;
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
            }
            else {
                if (b->u.exit_raise.use_frame_ip) {
                    a64_load(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
                             (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
                }
                else {
                    a64_mov_imm(&c->a, A64_SCRATCH0,
                                (int64_t)(uintptr_t)&m->words[b->u.exit_raise.word]);
                }
                a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)b->u.exit_raise.entry);
                tramps->used |= MJ_TRAMP_RAISE;
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_raise));
            }
            break;
        case MJ_TERM_EXIT_REDIRECT:
            tramps->used |= MJ_TRAMP_REDIRECT;
            a64_b(&c->a, jit_label_from_raw(tramps->tramp_redirect));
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
                a64_load(&c->a, t2, t1, pc_off, 8, 0);
            }
            else {
                _PyJitLoc lf = c->loc[b->u.dispatch.frame];
                _PyJitLoc lp = c->loc[b->u.dispatch.pc];
                _PyJitMove mv[2] = {
                    {gpr_loc(t1), lf, _PyJIT_GPR},
                    {gpr_loc(t2), lp, _PyJIT_GPR},
                };
                _PyJitAlloc_ParallelMove(c, mv, 2);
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
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_dispatch));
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
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)word);
    tramps->used |= MJ_TRAMP_DIVERTED;
    a64_b(&c->a, jit_label_from_raw(tramps->tramp_diverted));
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
    a64_b(&c->a, jit_label_from_raw(target_label));
    return off;
}

void
_PyMethodTarget_EmitOsrSiteStubs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                 uint32_t site_idx, MJSiteEmit *se,
                                 MJTrampolines *tramps)
{
    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(se->poll_lbl));
    if (se->wb_flush != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
    }
    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)se->word);
    tramps->used |= MJ_TRAMP_INTERPRET;
    a64_b(&c->a, jit_label_from_raw(tramps->tramp_interpret));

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
        int resume_lbl = (hdr->loop_body_label >= 0) ? hdr->loop_body_label : hdr->label;
        a64_cmp_imm32(&c->a, A64_X0, 0);
        a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(resume_lbl));
        JitLabel enter_lbl = _PyJitAsm_NewLabel(&c->a);
        a64_cmp_imm32(&c->a, A64_X0, _PyTRACE_ENTER);
        a64_b_cond(&c->a, A64_CC_EQ, enter_lbl);
        if (m->has_fast_entry) {
            emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
            uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)(uintptr_t)&m->words[se->target]);
            a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
                      (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8);
            emit_fast_bail_ret(c, tramps, MJ_BAIL_OBSERVE);
            a64_patch_fwd(&c->a, tail);
        }
        a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
        a64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
        a64_mov_imm(&c->a, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
        a64_mov_imm(&c->a, TAIL_ARG(3), 0);
        emit_mj_epilogue(c, m);
        a64_b_abs(&c->a, (const void *)_PyEval_EnterObserving);
        emit_mj_epilogue_cfi_restore(c);

        _PyJitAsm_BindLabel(&c->a, enter_lbl);
        a64_load(&c->a, A64_X2, A64_SP, (int32_t)c->area_off, 8, 0);
        a64_load(&c->a, A64_X2, A64_X2, (int32_t)_PyTRACE_ENTRY_OFFSET, 8, 0);
        if (m->has_fast_entry) {
            emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
            uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)(uintptr_t)&m->words[se->target]);
            a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
                      (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
            emit_fast_bail_ret(c, tramps, MJ_BAIL_TRACE);
            a64_patch_fwd(&c->a, tail);
        }
        a64_mov_rr(&c->a, A64_X9, A64_X2);
        a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
        a64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
        a64_mov_imm(&c->a, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
        a64_mov_imm(&c->a, TAIL_ARG(3), 0);
        emit_mj_epilogue(c, m);
        a64_br(&c->a, A64_X9);
        emit_mj_epilogue_cfi_restore(c);
    }
    else {
        if (se->wb_flush != 0) {
            _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
        }
        a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)se->target);
        a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)(uintptr_t)m->unit->sites[site_idx].slot);
        tramps->used |= MJ_TRAMP_TRACE_HOT;
        a64_b(&c->a, jit_label_from_raw(tramps->tramp_trace_hot));
    }

    se->tramp_off = c->a.len;
    if (se->wb_flush != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
    }
    JitLabel jump_lbl = m->has_fast_entry ? _PyJitAsm_NewLabel(&c->a) : JIT_LABEL_NONE;
    if (m->has_fast_entry) {
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
        uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
        a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)(uintptr_t)&m->words[se->target]);
        a64_store(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
        /* Decode patched 4-byte B target at jump_lbl into x2. */
        a64_adrp_add_label(&c->a, A64_X2, jump_lbl);
        a64_load(&c->a, A64_SCRATCH0, A64_X2, 0, 4, 0);
        a64_sbfx(&c->a, A64_SCRATCH0, A64_SCRATCH0, 0, 26);
        a64_add_rr_sh(&c->a, A64_X2, A64_X2, A64_SCRATCH0, A64_SHIFT_LSL, 2);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_TRACE);
        a64_patch_fwd(&c->a, tail);
    }
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    a64_mov_imm(&c->a, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
    a64_mov_imm(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    if (jit_label_is_valid(jump_lbl)) {
        _PyJitAsm_BindLabel(&c->a, jump_lbl);
    }
    se->jump_off = a64_b_abs_site(&c->a, (const void *)_PyEval_JitDispatch);
    emit_mj_epilogue_cfi_restore(c);
}

void
_PyMethodTarget_EmitDispatchTrampoline(_PyJitCodegen *c,
                                       const _PyJitMethodEmit *m,
                                       MJTrampolines *tramps)
{
    emit_tramp_dispatch(c, m, tramps);
}

static void
emit_tramp_fast_drain(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                      MJTrampolines *tramps, uint32_t above)
{
    /* Entered via intra-unit `bl` with A64_SCRATCH0 = resume_w | (viter_mask << 32).
     * Preserves all allocatable caller-saved GPRs/FPRs across the cold C call
     * when _PyMethodJit_FastDrain returns 0 (continue in compiled code). */
    static_assert(sizeof(_PyIRWord) == 8,
                  "fast_drain trampoline assumes 8-byte _PyIRWord");
    uint32_t cfa_on_call = above + c->frame_size;
    uint32_t drain_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_FastDrainSig);
    assert(drain_out != UINT32_MAX);
    uint32_t save_off = drain_out + 16u;
    uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(
        save_off + _PyJitCodegen_CallerSavedBytes() + 16u, 16u);
    int32_t fp_off = (int32_t)(sub - 16u);

    _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_fast_drain));
    a64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    a64_sub_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
    a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    a64_stp64(&c->a, A64_FP, A64_LR, A64_SP, fp_off);
    a64_mov_rr32(&c->a, A64_SCRATCH1, A64_SCRATCH0);
    a64_store(&c->a, A64_SCRATCH1, A64_SP, (int32_t)drain_out, 8);
    _PyJitA64_SaveCallerSavedAt(&c->a, (int32_t)save_off, 0);
    a64_load(&c->a, A64_X0, MJ_PIN_FRAME,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    a64_add_rr_sh(&c->a, A64_SCRATCH1, A64_X0, A64_SCRATCH1, A64_SHIFT_LSL, 3);
    a64_store(&c->a, A64_SCRATCH1, A64_SP, (int32_t)(drain_out + 8u), 8);
    a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 32);
    _PyTraceCallArg args[5] = {
        value_arg(gpr_loc(MJ_PIN_TSTATE)),
        value_arg(gpr_loc(MJ_PIN_FRAME)),
        value_arg(gpr_loc(A64_SCRATCH1)),
        {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)m->unit},
        value_arg(gpr_loc(A64_SCRATCH0)),
    };
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyMethodJit_FastDrain,
                           &_PyMethodTarget_FastDrainSig, args, NULL, &layout) < 0) {
        return;
    }
    JitLabel exit_lbl = _PyJitAsm_NewLabel(&c->a);
    a64_cmp_imm32(&c->a, A64_X0, 0);
    a64_b_cond(&c->a, A64_CC_NE, exit_lbl);
    _PyJitA64_SaveCallerSavedAt(&c->a, (int32_t)save_off, 1);
    _PyMethodTarget_ReloadPinnedLocals(c, m);
    a64_ldp64(&c->a, A64_FP, A64_LR, A64_SP, fp_off);
    a64_add_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
    a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    a64_ret(&c->a);

    _PyJitAsm_BindLabel(&c->a, exit_lbl);
    a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    JitLabel obs_lbl = _PyJitAsm_NewLabel(&c->a);
    JitLabel raise_lbl = m->has_viters ? _PyJitAsm_NewLabel(&c->a) : JIT_LABEL_NONE;
    if (jit_label_is_valid(raise_lbl)) {
        tramps->used |= MJ_TRAMP_RAISE;
        a64_cmp_imm32(&c->a, A64_X0, 3);
        a64_b_cond(&c->a, A64_CC_EQ, raise_lbl);
    }
    a64_cmp_imm32(&c->a, A64_X0, 2);
    a64_b_cond(&c->a, A64_CC_EQ, obs_lbl);
    a64_load(&c->a, A64_SCRATCH0, A64_SP, (int32_t)drain_out, 8, 0);
    a64_add_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
    a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    a64_b(&c->a, jit_label_from_raw(tramps->tramp_interpret));

    if (jit_label_is_valid(raise_lbl)) {
        _PyJitAsm_BindLabel(&c->a, raise_lbl);
        a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
        a64_load(&c->a, A64_SCRATCH0, A64_SP, (int32_t)(drain_out + 8u), 8, 0);
        a64_mov_imm(&c->a, A64_SCRATCH1, 0);
        a64_add_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
        a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
        a64_b(&c->a, jit_label_from_raw(tramps->tramp_raise));
    }

    _PyJitAsm_BindLabel(&c->a, obs_lbl);
    a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    a64_load(&c->a, TAIL_ARG(2), A64_SP, (int32_t)(drain_out + 8u), 8, 0);
    a64_add_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
    a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    if (m->has_fast_entry) {
        emit_test_fast_mode_eq(&c->a, m->fast_mode_off, 0);
        uint32_t tail = a64_b_cond_fwd(&c->a, A64_CC_EQ);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_OBSERVE);
        a64_patch_fwd(&c->a, tail);
    }
    a64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
    a64_mov_rr(&c->a, TAIL_ARG(1), MJ_PIN_FRAME);
    a64_mov_imm(&c->a, TAIL_ARG(3), 0);
    emit_mj_epilogue(c, m);
    a64_b_abs(&c->a, (const void *)_PyEval_EnterObserving);
    emit_mj_epilogue_cfi_restore(c);
    a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
}

static void
emit_fast_call_stubs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                     MJTrampolines *tramps)
{
    int32_t fe_disp = (int32_t)offsetof(_PyCodeExec, jit_fast_entry) -
                      (int32_t)sizeof(_PyCodeExec);
    for (uint32_t i = 0; i < tramps->nfast_stubs && !c->a.failed; i++) {
        const MJFastCallStub *st = &tramps->fast_stubs[i];
        JitLabel drain1_lbl = _PyJitAsm_NewLabel(&c->a);
        if (st->reload_lbl >= 0) {
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->reload_lbl));
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            a64_b(&c->a, jit_label_from_raw(st->reload_back_lbl));
        }
        if (st->try_fast1_lbl >= 0) {
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->try_fast1_lbl));
            if (st->direct_callee != NULL) {
                uint32_t call_off = c->a.len;
                a64_bl(&c->a, jit_label_from_raw(tramps->fast1_fb_ret0_lbl));
                mj_record_call_patch(c, tramps, call_off, tramps->fast1_fb_ret0_lbl,
                                     st->direct_callee, MJ_CALL_PATCH_FAST1);
            }
            else {
                a64_load(&c->a, A64_SCRATCH1, A64_SCRATCH0, fe_disp, 8, 0);
                a64_cmp_imm(&c->a, A64_SCRATCH1, 0);
                a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(st->fallback_lbl));
                a64_blr(&c->a, A64_SCRATCH1);
            }
            a64_cmp_imm(&c->a, A64_X0, 0);
            a64_b_cond(&c->a, A64_CC_EQ, jit_label_from_raw(st->bail_lbl));
            emit_fast_call_post_ret_raw(c, m, tramps, -1, -1, 0, st->direct_ret1,
                                        st->dst_slot, 0, st->ret_w, st->ret_tpl0,
                                        -1, st->ret1_bid, -1);
        }
        if (st->box_t2_lbl >= 0) {
            _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->box_t2_lbl));
            _PyTraceCallArg args[3] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(A64_X0)),
                value_arg(gpr_loc(A64_X1)),
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)mj_fast_box_tuple2_after_drain,
                                     &_PyMethodTarget_BoxTuple2Sig, args, NULL, &layout);
            if (m->npinned_locals > 0) {
                _PyMethodTarget_ReloadPinnedLocals(c, m);
            }
            uint32_t ok_box = a64_cbnz_fwd(&c->a, A64_X0);
            if (st->ret_w <= 0xFFFFu) {
                a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)st->ret_w);
                tramps->used |= MJ_TRAMP_RAISE_WORD;
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
            }
            else {
                a64_mov_imm(&c->a, A64_SCRATCH0,
                            (int64_t)(uintptr_t)&m->words[st->ret_w]);
                a64_mov_imm(&c->a, A64_SCRATCH1, 0);
                tramps->used |= MJ_TRAMP_RAISE;
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_raise));
            }
            a64_patch_fwd(&c->a, ok_box);
            tramps->used |= MJ_TRAMP_FAST_DRAIN | MJ_TRAMP_INTERPRET;
            a64_mov_rr(&c->a, A64_X2, A64_X0);
            a64_b(&c->a, drain1_lbl);
        }
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->fallback_lbl));
        emit_store_imm(&c->a, (int64_t)st->bail_return_slot, MJ_PIN_FRAME,
                       (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
        a64_load(&c->a, TAIL_ARG(2), A64_X0,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        a64_mov_rr(&c->a, TAIL_ARG(1), A64_X0);
        a64_b(&c->a, jit_label_from_raw(tramps->tramp_dispatch));

        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(st->bail_lbl));
        a64_cmp_imm32(&c->a, A64_X1, MJ_BAIL_FAST_DRAIN_1);
        a64_b_cond(&c->a, A64_CC_EQ, drain1_lbl);
        if (st->box_t2_lbl >= 0) {
            a64_cmp_imm32(&c->a, A64_X1, MJ_BAIL_FAST_DRAIN_2);
            uint32_t not_d2 = a64_b_cond_fwd(&c->a, A64_CC_NE);
            a64_mov_rr(&c->a, A64_X0, A64_X2);
            a64_mov_rr(&c->a, A64_X1, A64_X3);
            a64_b(&c->a, jit_label_from_raw(st->box_t2_lbl));
            a64_patch_fwd(&c->a, not_d2);
        }
        if (st->direct_callee != NULL) {
            a64_cmp_imm32(&c->a, A64_X1, MJ_BAIL_FALLBACK);
            uint32_t not_fb = a64_b_cond_fwd(&c->a, A64_CC_NE);
            a64_mov_rr(&c->a, A64_X0, A64_X2);
            a64_b(&c->a, jit_label_from_raw(st->fallback_lbl));
            a64_patch_fwd(&c->a, not_fb);
            if (st->try_fast1_lbl >= 0) {
                a64_cmp_imm32(&c->a, A64_X1, MJ_BAIL_TRY_FAST1);
                uint32_t not_t1 = a64_b_cond_fwd(&c->a, A64_CC_NE);
                a64_mov_rr(&c->a, A64_X0, A64_X2);
                a64_b(&c->a, jit_label_from_raw(st->try_fast1_lbl));
                a64_patch_fwd(&c->a, not_t1);
            }
        }
        emit_store_imm(&c->a, (int64_t)st->bail_return_slot, MJ_PIN_FRAME,
                       (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
        a64_b(&c->a, jit_label_from_raw(tramps->tramp_fast_bail));

        _PyJitAsm_BindLabel(&c->a, drain1_lbl);
        if (st->post_kind == MJ_FC_POST_INIT ||
            st->post_kind == MJ_FC_POST_PROPERTY)
        {
            int32_t off0 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                     sizeof(PyValue) * (size_t)st->bail_return_slot);
            a64_store(&c->a, A64_X2, MJ_PIN_FRAME, off0, 8);
            emit_store_imm(&c->a, (int64_t)st->bail_return_slot, MJ_PIN_FRAME,
                           (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
            a64_b(&c->a, jit_label_from_raw(tramps->tramp_redirect));
        }
        else if (st->direct_ret1 || st->post_kind == MJ_FC_POST_DISCARD) {
            int32_t off0 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                     sizeof(PyValue) * (size_t)st->dst_slot);
            a64_store(&c->a, A64_X2, MJ_PIN_FRAME, off0, 8);
            uint64_t packed = (uint64_t)st->ret_w |
                              ((uint64_t)st->viter_mask << 32);
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)packed);
            a64_bl(&c->a, jit_label_from_raw(tramps->tramp_fast_drain));
            int32_t tgt_bid = (st->post_kind == MJ_FC_POST_DISCARD)
                ? m->word_entries[st->ret_w].entry_block
                : st->ret1_bid;
            assert(tgt_bid >= 0);
            a64_b(&c->a, jit_label_from_raw(m->blocks[tgt_bid].label));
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
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)packed);
            a64_bl(&c->a, deliver_lbl);
            assert(m->blocks[st->ret1_bid].term == MJ_TERM_JUMP &&
                   m->blocks[st->ret1_bid].succ0 >= 0);
            a64_b(&c->a, jit_label_from_raw(m->blocks[m->blocks[st->ret1_bid].succ0].label));
        }
    }
}

static void
emit_fast_drain_stubs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                      MJTrampolines *tramps, uint32_t above)
{
    if (tramps->fast1_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast1_fb_ret0_lbl));
        a64_mov_rr(&c->a, A64_X2, A64_X0);
        a64_mov_imm(&c->a, A64_X0, 0);
        a64_mov_imm(&c->a, A64_X1, MJ_BAIL_FALLBACK);
        a64_ret(&c->a);
    }
    if (tramps->fast2_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->fast2_fb_ret0_lbl));
        a64_mov_rr(&c->a, A64_X2, A64_X0);
        a64_mov_imm(&c->a, A64_X0, 0);
        a64_mov_imm(&c->a, A64_X1, MJ_BAIL_TRY_FAST1);
        a64_ret(&c->a);
    }
    if (tramps->leaf_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->leaf_fb_ret0_lbl));
        a64_mov_imm(&c->a, A64_X0, 0);
        a64_ret(&c->a);
    }
    for (uint32_t i = 0; i < tramps->ndrain_stubs && !c->a.failed; i++) {
        const MJFastDrainStub *ds = &tramps->drain_stubs[i];
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(ds->stub_lbl));
        if (ds->back_lbl == MJ_DRAIN_STUB_RET_BAIL) {
            a64_mov_rr(&c->a, A64_X2, A64_X0);
            if (ds->resume_w == MJ_BAIL_FAST_DRAIN_2) {
                a64_mov_rr(&c->a, A64_X3, A64_X1);
            }
            a64_mov_imm(&c->a, A64_X1, (int64_t)ds->resume_w);
            a64_b(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail));
        }
        else if (ds->back_lbl == MJ_DRAIN_STUB_DELIVER) {
            uint32_t cfa_on_call = above + c->frame_size;
            uint32_t sub = 32u;
            int32_t fp_off = 16;
            a64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
            a64_sub_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
            a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
            a64_stp64(&c->a, A64_FP, A64_LR, A64_SP, fp_off);
            a64_mov_rr32(&c->a, A64_X0, A64_SCRATCH0);
            a64_lsr_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 32);
            a64_lsr_imm(&c->a, A64_SCRATCH1, A64_SCRATCH0, 16);
            a64_lsl_imm(&c->a, A64_SCRATCH1, A64_SCRATCH1, 32);
            a64_orr_rr(&c->a, A64_X0, A64_X0, A64_SCRATCH1);
            a64_store(&c->a, A64_X0, A64_SP, 0, 8);
            a64_and_imm(&c->a, A64_SCRATCH0, A64_SCRATCH0, 0xffffULL);
            _PyTraceCallArg dargs[4] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                value_arg(gpr_loc(A64_SCRATCH0)),
                value_arg(gpr_loc(A64_X2)),
            };
            _PyTraceCallLayout dlayout;
            (void)_PyJitCodegen_Call(c, (const void *)mj_fast_deliver_and_close,
                                     &FAST_DELIVER_SIG, dargs, NULL, &dlayout);
            a64_load(&c->a, A64_SCRATCH0, A64_SP, 0, 8, 0);
            a64_ldp64(&c->a, A64_FP, A64_LR, A64_SP, fp_off);
            a64_add_imm(&c->a, A64_SP, A64_SP, (int64_t)sub);
            a64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
            a64_b(&c->a, jit_label_from_raw(tramps->tramp_fast_drain));
            a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        }
        else if (ds->back_lbl == MJ_DRAIN_STUB_RELOAD_PINNED) {
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            a64_b(&c->a, jit_label_from_raw((int)ds->resume_w));
        }
        else {
            uint64_t packed = (uint64_t)ds->resume_w |
                              ((uint64_t)ds->viter_mask << 32);
            a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)packed);
            a64_bl(&c->a, jit_label_from_raw(tramps->tramp_fast_drain));
            a64_b(&c->a, jit_label_from_raw(ds->back_lbl));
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
                a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)ex->word);
                tramps->used |= MJ_TRAMP_INTERPRET;
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_interpret));
                break;
            case MJ_OUTLINED_EXIT_MISS:
                a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)ex->word);
                tramps->used |= MJ_TRAMP_MISS;
                a64_b(&c->a, jit_label_from_raw(tramps->tramp_miss));
                break;
            case MJ_OUTLINED_EXIT_RAISE:
                if (!ex->use_frame_ip &&
                    ex->word <= 0xFFFFu && ex->entry <= 0xFFFFu)
                {
                    uint32_t packed = ex->word | (ex->entry << 16);
                    a64_mov_imm(&c->a, A64_SCRATCH0, (int64_t)packed);
                    tramps->used |= MJ_TRAMP_RAISE_WORD;
                    a64_b(&c->a, jit_label_from_raw(tramps->tramp_raise_word));
                }
                else {
                    if (ex->use_frame_ip) {
                        a64_load(&c->a, A64_SCRATCH0, MJ_PIN_FRAME,
                                 (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
                    }
                    else {
                        a64_mov_imm(&c->a, A64_SCRATCH0,
                                    (int64_t)(uintptr_t)&m->words[ex->word]);
                    }
                    a64_mov_imm(&c->a, A64_SCRATCH1, (int64_t)ex->entry);
                    tramps->used |= MJ_TRAMP_RAISE;
                    a64_b(&c->a, jit_label_from_raw(tramps->tramp_raise));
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
    emit_fast_call_stubs(c, m, tramps);
    emit_fast_drain_stubs(c, m, tramps, above);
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
        a64_load(&c->a, A64_X0, MJ_PIN_FRAME,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        a64_add_rr_sh(&c->a, A64_X0, A64_X0, A64_SCRATCH0, A64_SHIFT_LSL, 3);
        a64_store(&c->a, A64_X0, MJ_PIN_FRAME,
                  (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
    }
    if (tramps->used & (MJ_TRAMP_FAST_RET_BAIL | MJ_TRAMP_FAST_RET_BAIL_WORD)) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(tramps->tramp_fast_ret_bail));
        a64_mov_imm(&c->a, A64_X0, 0);
        emit_mj_ret_epilogue(c, m);
        a64_ret(&c->a);
        emit_mj_epilogue_cfi_restore(c);
    }
    if (tramps->used & MJ_TRAMP_DRAIN) {
        emit_tramp_drain(c, m, tramps->tramp_drain, above, 0);
    }
    if (tramps->used & MJ_TRAMP_DRAIN_PRESERVE) {
        emit_tramp_drain(c, m, tramps->tramp_drain_preserve, above, 1);
    }
}

void
_PyMethodTarget_EmitExternalEntries(_PyJitCodegen *c,
                                    const _PyJitMethodEmit *m,
                                    const MJTrampolines *tramps,
                                    int needs_prologue, int w0_inline,
                                    int inline_rest_prologues, uint32_t above,
                                    const uint8_t *hot_entry, int hot_pass,
                                    int *shared_prologue_emitted,
                                    uint32_t *entry_off)
{
    if (_PyJitA64_EnsureDivertVeneer((const void *)_PyEval_JitDiverted) < 0) {
        _PyJitAsm_Error(&c->a, "failed to allocate AArch64 divert veneer");
        return;
    }
    (void)above;
    int n_need_sp = 0;
    if (needs_prologue) {
        a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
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
    int inline_this_pass = inline_rest_prologues &&
        (hot_pass || (!*shared_prologue_emitted && n_need_sp < 2));
    if (needs_prologue && !*shared_prologue_emitted && !inline_this_pass &&
        n_need_sp > 0)
    {
        _PyMethodTarget_EmitSharedPrologue(c, m, tramps->shared_prologue);
        a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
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
            /* Pruned, unlowered, or merged interior word: share one 4-byte
             * cold stub; _PyMethodJit_DivertWord() updates mutable
             * unit->entries[w] atomically to _PyEval_JitDiverted. */
            if (interpret_stub_off == UINT32_MAX) {
                interpret_stub_off = c->a.len;
                a64_b_abs(&c->a, (const void *)_PyEval_JitInterpret);
            }
            entry_off[w] = interpret_stub_off;
            continue;
        }
        entry_off[w] = c->a.len;
        if (!needs_prologue) {
            a64_b(&c->a, jit_label_from_raw(m->blocks[m->word_entries[w].entry_block].label));
        }
        else if (inline_this_pass) {
            uint32_t total = c->frame_size + 8u * (uint32_t)c->npushes;
            if (total > 0) {
                assert(above + c->frame_size == total);
                a64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
                _PyJitA64_EmitStackAlloc(&c->a, total, 0, &_PyJitTarget_TailAbi);
                emit_save_fp_lr_at_top(&c->a, total);
            }
            if (m->has_fast_entry) {
                emit_store_imm(&c->a, 0, A64_SP, (int32_t)m->fast_mode_off, 1);
            }
            a64_mov_rr(&c->a, MJ_PIN_TSTATE, TAIL_ARG(0));
            a64_mov_rr(&c->a, MJ_PIN_FRAME, TAIL_ARG(1));
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            emit_seed_entry_epoch(c, m);
            a64_b(&c->a, jit_label_from_raw(m->blocks[m->word_entries[w].entry_block].label));
            if (total > 0) {
                a64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
            }
        }
        else {
            a64_adrp_add_label(&c->a, A64_X9,
                               jit_label_from_raw(m->blocks[m->word_entries[w].entry_block].label));
            a64_b(&c->a, jit_label_from_raw(tramps->shared_prologue));
        }
    }
}

/* Native C -> fast_entry ABI bridge (declared in pycore_jit_method.h):
 *   x0 = tstate, x1 = child_frame, x2 = entry_frame,
 *   x3 = fast_entry, x4 = out_bail, x5 = out_aux.
 * Pins A64_PIN_TSTATE (x20) = tstate and A64_PIN_FRAME (x21) = entry_frame,
 * invokes fast_entry(child_frame), and on bailout (x0 == 0) stores
 * *out_bail = x1 (MJFastBailKind) and *out_aux = x2 (drain_val / trace_entry).
 * Keep out_bail/out_aux on the stack (never in x22/x23): under preserve_none,
 * TAIL_ARG(2..3) alias x22/x23 and cold bail trampolines write next_instr
 * into TAIL_ARG(2) before returning via tramp_fast_ret_bail, even when
 * fast_saved_mask omits x22/x23. */
#if defined(__APPLE__)
__asm__(
    "    .text\n"
    "    .globl __PyMethodTarget_EnterFastFromC\n"
    "    .private_extern __PyMethodTarget_EnterFastFromC\n"
    "    .p2align 2\n"
    "__PyMethodTarget_EnterFastFromC:\n"
    "    .cfi_startproc\n"
    "    stp x29, x30, [sp, #-64]!\n"
    "    .cfi_def_cfa_offset 64\n"
    "    .cfi_offset x29, -64\n"
    "    .cfi_offset x30, -56\n"
    "    mov x29, sp\n"
    "    stp x20, x21, [sp, #16]\n"
    "    .cfi_offset x20, -48\n"
    "    .cfi_offset x21, -40\n"
    "    stp x22, x23, [sp, #32]\n"
    "    .cfi_offset x22, -32\n"
    "    .cfi_offset x23, -24\n"
    "    stp x4, x5, [sp, #48]\n"
    "    mov x20, x0\n"
    "    mov x21, x2\n"
    "    mov x0, x1\n"
    "    blr x3\n"
    "    cbnz x0, 1f\n"
    "    ldp x9, x10, [sp, #48]\n"
    "    str x1, [x9]\n"
    "    str x2, [x10]\n"
    "1:\n"
    "    ldp x22, x23, [sp, #32]\n"
    "    ldp x20, x21, [sp, #16]\n"
    "    ldp x29, x30, [sp], #64\n"
    "    .cfi_restore x22\n"
    "    .cfi_restore x23\n"
    "    .cfi_restore x20\n"
    "    .cfi_restore x21\n"
    "    .cfi_restore x29\n"
    "    .cfi_restore x30\n"
    "    .cfi_def_cfa_offset 0\n"
    "    ret\n"
    "    .cfi_endproc\n");
#else
__asm__(
    "    .text\n"
    "    .globl _PyMethodTarget_EnterFastFromC\n"
    "    .hidden _PyMethodTarget_EnterFastFromC\n"
    "    .type _PyMethodTarget_EnterFastFromC, %function\n"
    "    .p2align 2\n"
    "_PyMethodTarget_EnterFastFromC:\n"
    "    .cfi_startproc\n"
    "    hint #34\n"
    "    stp x29, x30, [sp, #-64]!\n"
    "    .cfi_def_cfa_offset 64\n"
    "    .cfi_offset x29, -64\n"
    "    .cfi_offset x30, -56\n"
    "    mov x29, sp\n"
    "    stp x20, x21, [sp, #16]\n"
    "    .cfi_offset x20, -48\n"
    "    .cfi_offset x21, -40\n"
    "    stp x22, x23, [sp, #32]\n"
    "    .cfi_offset x22, -32\n"
    "    .cfi_offset x23, -24\n"
    "    stp x4, x5, [sp, #48]\n"
    "    mov x20, x0\n"
    "    mov x21, x2\n"
    "    mov x0, x1\n"
    "    blr x3\n"
    "    cbnz x0, 1f\n"
    "    ldp x9, x10, [sp, #48]\n"
    "    str x1, [x9]\n"
    "    str x2, [x10]\n"
    "1:\n"
    "    ldp x22, x23, [sp, #32]\n"
    "    ldp x20, x21, [sp, #16]\n"
    "    ldp x29, x30, [sp], #64\n"
    "    .cfi_restore x22\n"
    "    .cfi_restore x23\n"
    "    .cfi_restore x20\n"
    "    .cfi_restore x21\n"
    "    .cfi_restore x29\n"
    "    .cfi_restore x30\n"
    "    .cfi_def_cfa_offset 0\n"
    "    ret\n"
    "    .cfi_endproc\n"
    "    .size _PyMethodTarget_EnterFastFromC, .-_PyMethodTarget_EnterFastFromC\n");
#endif

#endif  /* _PY_JIT_SUPPORTED */
