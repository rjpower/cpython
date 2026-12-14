/* Thin x86-64 code generation adapter for the flat-CFG SSA method JIT
 * (Python/jit/backends/x86_64/method_x64.c).
 *
 * Implements the Method-specific _PyMethodTarget_* hooks declared in
 * Python/method_jit_internal.h: entry/body gates, direct compiled dispatch,
 * OSR backedge gates & trampolines, deferred cold-close trampolines,
 * exit trampolines, and external entry stubs.  Shared x64 prologue/epilogue,
 * CFI, caller-saved spill/restore, and runtime patching live in
 * Python/jit/backends/x86_64/jit_x64_masm.c; typed encoding lives in
 * Python/jit/backends/x86_64/jit_x64_asm.h; generic CFG & CASES terminator
 * lowering live in Python/method_codegen.c. */

#include "Python.h"
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK, _PyEvalActivation
#include "pycore_ceval_jit.h"       // _PyEval_Jit*, _PyEval_EnterObserving
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_genobject.h"       // _PyGen_CloseCompleted, _PyGen_DRAIN_PINNED_OFFSET
#include "pycore_interpframe.h"
#include "pycore_jit_trace.h"       // _PyTrace_Hot, _PyTRACE_RESUME, _PyTRACE_ENTRY_OFFSET
#include "pycore_rop_metadata.h"    // ROP_HANDLER_YieldFrom_Delegated, ROP_HANDLER_Send_Gen, ROP_HANDLER_ForIter_Gen
#include "pycore_tstate.h"
#include "jit_method_target.h"
#include "jit_osr.h"
#include "jit_target.h"

#ifdef _PY_JIT_SUPPORTED

#include "masm.h"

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
static const _PyTraceCSig ALLOC_INIT_SIG = {
    4, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR}
};
static const _PyTraceCSig MATERIALIZE_SIG = {
    6, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_PTR}
};
static const _PyTraceCSig GEN_SUSPEND_SIG = {
    5, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 0)}
};
static const _PyTraceCSig GEN_RETURN_SIG = {
    4, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 1)}
};
static const _PyTraceCSig GEN_CLOSE_COMPLETED_SIG = {
    2, 0, {{0}},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR}
};
static const _PyTraceCSig TRACE_HOT_SIG = {
    5, 1, {_PyTRACE_CS_INT(4, 1)},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_PTR, _PyTRACE_CS_PTR}
};
static const _PyTraceCSig BOX_TUPLE2_SIG = {
    3, 1, {_PyTRACE_CS_INT(8, 0)},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 0)}
};
static const _PyTraceCSig FAST_DRAIN_SIG = {
    3, 1, {_PyTRACE_CS_INT(4, 1)},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR}
};

uint32_t
_PyMethodTarget_MinHelperOutBytes(void)
{
    uint32_t drain_out = _PyJitCodegen_SigOutBytes(&DRAIN_SIG);
    uint32_t take_out = _PyJitCodegen_SigOutBytes(&TAKE_ARGS_SIG);
    uint32_t spend_out = _PyJitCodegen_SigOutBytes(&SPEND_ARGS_SIG);
    uint32_t alloc_out = _PyJitCodegen_SigOutBytes(&ALLOC_INIT_SIG);
    uint32_t mat_out = _PyJitCodegen_SigOutBytes(&MATERIALIZE_SIG);
    uint32_t sus_out = _PyJitCodegen_SigOutBytes(&GEN_SUSPEND_SIG);
    uint32_t ret_out = _PyJitCodegen_SigOutBytes(&GEN_RETURN_SIG);
    uint32_t gclose_out = _PyJitCodegen_SigOutBytes(&GEN_CLOSE_COMPLETED_SIG);
    uint32_t hot_out = _PyJitCodegen_SigOutBytes(&TRACE_HOT_SIG);
    uint32_t box_t2_out = _PyJitCodegen_SigOutBytes(&BOX_TUPLE2_SIG);
    uint32_t fast_drain_out = _PyJitCodegen_SigOutBytes(&FAST_DRAIN_SIG);
    if (drain_out == UINT32_MAX || take_out == UINT32_MAX ||
        spend_out == UINT32_MAX || alloc_out == UINT32_MAX ||
        mat_out == UINT32_MAX || sus_out == UINT32_MAX ||
        ret_out == UINT32_MAX || gclose_out == UINT32_MAX ||
        hot_out == UINT32_MAX ||
        box_t2_out == UINT32_MAX || fast_drain_out == UINT32_MAX) {
        return UINT32_MAX;
    }
    uint32_t m1 = Py_MAX(drain_out, Py_MAX(take_out, spend_out));
    uint32_t m2 = Py_MAX(alloc_out, Py_MAX(mat_out, Py_MAX(sus_out, Py_MAX(ret_out, hot_out))));
    uint32_t m3 = Py_MAX(gclose_out, Py_MAX(box_t2_out, fast_drain_out));
    return Py_MAX(m1, Py_MAX(m2, m3));
}

int
_PyMethodTarget_PinLocalReg(int pin_idx)
{
    static const int regs[MJ_MAX_PINNED_LOCALS] = { R15, R14, RBX };
    if (pin_idx < 0 || pin_idx >= MJ_MAX_PINNED_LOCALS) {
        return -1;
    }
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(regs[pin_idx]));
    assert(_PyTraceTarget_Regs[_PyTRACE_GPR].allocatable & BIT(regs[pin_idx]));
    return regs[pin_idx];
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
    if (tramps->ndrain_stubs == tramps->drain_stubs_cap) {
        uint32_t want = tramps->drain_stubs_cap ? tramps->drain_stubs_cap * 2 : 8;
        MJFastDrainStub *more = _PyJitZone_Grow(
            c->a.zone, tramps->drain_stubs,
            (size_t)tramps->drain_stubs_cap * sizeof(MJFastDrainStub),
            (size_t)want * sizeof(MJFastDrainStub));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return;
        }
        tramps->drain_stubs = more;
        tramps->drain_stubs_cap = want;
    }
    int stub_lbl = _PyJitAsm_Label(&c->a);
    int back_lbl = _PyJitAsm_Label(&c->a);
    tramps->drain_stubs[tramps->ndrain_stubs++] = (MJFastDrainStub){
        .stub_lbl = stub_lbl,
        .back_lbl = MJ_DRAIN_STUB_RELOAD_PINNED,
        .resume_w = (uint32_t)back_lbl,
    };
    x64_jcc(&c->a, CC_NE, stub_lbl);
    _PyJitAsm_Bind(&c->a, back_lbl);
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
_PyMethodTarget_LoadPinnedToLoc(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                int pin_idx, _PyJitLoc dst_loc)
{
    assert(pin_idx >= 0 && pin_idx < m->npinned_locals);
    if (dst_loc.where == _PyJIT_LOC_NONE) {
        return;
    }
    _PyTraceTarget_Move(c, dst_loc,
                        _PyJitLoc_Reg(_PyTRACE_GPR, m->pinned_reg[pin_idx]),
                        _PyTRACE_GPR);
}

void
_PyMethodTarget_SyncPinnedStore(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                int pin_idx, _PyJitLoc val_loc)
{
    assert(pin_idx >= 0 && pin_idx < m->npinned_locals);
    _PyTraceTarget_Move(c, _PyJitLoc_Reg(_PyTRACE_GPR, m->pinned_reg[pin_idx]),
                        val_loc, _PyTRACE_GPR);
}

int
_PyMethodTarget_NeedsSharedPrologue(const _PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    return c->frame_size != 0 || c->npushes != 0 || m->npinned_locals != 0 ||
           TAIL_ARG(0) != MJ_PIN_TSTATE || TAIL_ARG(1) != MJ_PIN_FRAME;
}

int
_PyMethodTarget_CanInlineHotDispatch(const _PyJitCodegen *c,
                                     uint32_t hot_dispatch_count)
{
    return _PyJitX64_SavedRegs(&_PyTraceTarget_TailAbi) == 0 ||
           c->npushes == 0 || hot_dispatch_count == 1;
}

int
_PyMethodTarget_CanInlineRestPrologues(const _PyJitCodegen *c, uint32_t above)
{
    return (_PyJitX64_SavedRegs(&_PyTraceTarget_TailAbi) == 0 ||
            c->npushes == 0) &&
           above + c->frame_size <= X64_STACK_PROBE_PAGE;
}

/* ---- Build-mode helpers (stats, debug lltrace) ------------------------- */

static inline void
emit_dispatch_stats(_PyJitCodegen *c)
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
emit_dispatch_lltrace_guard(_PyJitCodegen *c)
{
#ifdef Py_DEBUG
    static_assert(sizeof(((_PyInterpreterFrame *)0)->flags) == 1,
                  "method-JIT lltrace guard assumes 1-byte flags field");
    x64_test_mem8_imm(&c->a, TAIL_ARG(1),
                      (int32_t)offsetof(_PyInterpreterFrame, flags),
                      _PyFRAME_F_LLTRACE);
    x64_jcc_abs(&c->a, CC_NE, (const void *)_PyEval_JitDispatch);
#else
    (void)c;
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

uint32_t
_PyMethodTarget_ComputeFastSavedMask(const _PyJitMethodEmit *m, uint32_t used_gpr_mask)
{
    uint32_t tail_saved = _PyJitX64_SavedRegs(&_PyTraceTarget_TailAbi);
    uint32_t mask = tail_saved | BIT(MJ_PIN_FRAME);
    uint32_t sysv_extra = (_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] &
                           _PyTraceTarget_Regs[_PyTRACE_GPR].allocatable) &
                          ~BIT(MJ_PIN_TSTATE);
    mask |= (used_gpr_mask & sysv_extra);
    for (int p = 0; p < m->npinned_locals; p++) {
        mask |= BIT(m->pinned_reg[p]);
    }
    assert(!(mask & BIT(RBP)));
    return mask;
}

static void
emit_mj_prologue_regs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                      int remember_entry_cfi)
{
    if (!m->has_fast_entry) {
        _PyJitX64_EmitPrologue(&c->a, &_PyTraceTarget_TailAbi, c->frame_size,
                               c->npushes, remember_entry_cfi, 0);
        return;
    }
    if (remember_entry_cfi) {
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    }
    int i = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (m->fast_saved_mask & BIT(r)) {
            x64_push(&c->a, r);
            i++;
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
            x64_cfi(&c->a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    assert(i == c->npushes);
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    _PyJitX64_EmitStackAlloc(&c->a, c->frame_size, above, 0,
                             &_PyTraceTarget_TailAbi);
}

static void
emit_mj_ret_epilogue(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    assert(m->has_fast_entry);
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    if (c->frame_size > 0) {
        x64_add_imm(&c->a, RSP, (int32_t)c->frame_size);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * c->npushes));
    }
    int i = c->npushes;
    for (int r = _PyTRACE_TARGET_NGPR - 1; r >= 0; r--) {
        if (m->fast_saved_mask & BIT(r)) {
            x64_pop(&c->a, r);
            i--;
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
        }
    }
    assert(i == 0);
}

static void
emit_mj_epilogue(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    if (!m->has_fast_entry) {
        _PyJitX64_EmitEpilogue(&c->a, &_PyTraceTarget_TailAbi, c->frame_size,
                               c->npushes, 0);
        return;
    }
    if (_PyJitX64_SavedRegs(&_PyTraceTarget_TailAbi) == 0) {
        /* Tail-call exit (fast_mode == 0) under preserve_none/no_callee_saved:
         * discard pushed fast_entry regs with a single RSP adjust so TAIL_ARG
         * registers (R12..R15) are never clobbered. */
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        uint32_t total = c->frame_size + 8u * (uint32_t)c->npushes;
        if (total > 0) {
            x64_add_imm(&c->a, RSP, (int32_t)total);
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    _PyTRACE_TARGET_ENTRY_BYTES);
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
    x64_jmp(&c->a, tramps->tramp_fast_ret_bail);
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

static void
emit_prologue_body(_PyJitCodegen *c, const _PyJitMethodEmit *m)
{
    /* RBP stays reserved to keep the caller's frame-pointer chain intact. */
    assert(!(_PyTraceTarget_Regs[_PyTRACE_GPR].allocatable & BIT(RBP)));
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(MJ_PIN_TSTATE));
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(MJ_PIN_FRAME));
    if (m->has_fast_entry && _PyJitX64_SavedRegs(&_PyTraceTarget_TailAbi) == 0) {
        /* Tail-call entry (fast_mode = 0) under preserve_none/no_callee_saved:
         * reserve the full frame+push slots with a single RSP adjust (0 pushes). */
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        uint32_t total = c->frame_size + 8u * (uint32_t)c->npushes;
        _PyJitX64_EmitStackAlloc(&c->a, total, _PyTRACE_TARGET_ENTRY_BYTES, 0,
                                 &_PyTraceTarget_TailAbi);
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
    x64_jmp(&c->a, b0_label);
    x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);

    /* Optional 2-tuple fast_entry_tuple2 (fast_mode = 2) */
    uint32_t jmp_common = 0;
    if (m->has_fast_tuple2) {
        *fast_t2_off = c->a.len;
        _PyJitAsm_Bind(&c->a, tramps->fast_entry_t2_lbl);
        x64_endbr64(&c->a);
        _PyJitAsm_Bind(&c->a, tramps->fast_entry_t2_body_lbl);
        x64_mov_imm(&c->a, RAX, 2);
        jmp_common = x64_jmp_short_fwd(&c->a);
    }
    else {
        *fast_t2_off = UINT32_MAX;
    }

    /* Native call/ret fast_entry (fast_mode = 1); falls straight into B0. */
    *fast_off = c->a.len;
    _PyJitAsm_Bind(&c->a, tramps->fast_entry_lbl);
    x64_endbr64(&c->a);
    _PyJitAsm_Bind(&c->a, tramps->fast_entry_body_lbl);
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
        assert(_PyJitX64_SavedRegs(&_PyTraceTarget_TailAbi) == 0 ||
               c->npushes == 0);
        uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES;
        uint32_t total = c->frame_size +
            (_PyJitX64_SavedRegs(&_PyTraceTarget_TailAbi) == 0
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
            for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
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
    _PyJitAsm_Bind(&c->a, label);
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
        _PyJitX64_EmitBodyFrameCfi(&c->a, &_PyTraceTarget_TailAbi,
                                   c->frame_size, c->npushes, 1);
        return;
    }
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    int i = 0;
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (m->fast_saved_mask & BIT(r)) {
            i++;
            x64_cfi(&c->a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    assert(i == c->npushes);
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    if (c->npushes > 0 || c->frame_size > 0) {
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size);
    }
}

void
_PyMethodTarget_EmitFastTuple2Branch(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                     const MJBlock *b)
{
    assert(m->has_fast_tuple2 && b->fast_t2_bid >= 0);
    x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 2);
    x64_jcc(&c->a, CC_E, m->blocks[b->fast_t2_bid].label);
}

const void *
_PyMethodTarget_DirectCallTarget(const void *entry)
{
    return entry != NULL ? (const uint8_t *)entry + X64_ENDBR64_SIZE : NULL;
}

int
_PyMethodTarget_PatchCall5Unsealed(uint8_t *call_at, const void *dest)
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
_PyMethodTarget_PatchCall5(uint8_t *call_at, const void *dest)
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

static void
mj_record_call_patch(_PyJitCodegen *c, MJTrampolines *tramps,
                     uint32_t call_off, int fb_lbl,
                     _PyCodeExec *callee, MJCallPatchKind kind)
{
    if (tramps->ncall_patches == tramps->call_patches_cap) {
        uint32_t want = tramps->call_patches_cap ? tramps->call_patches_cap * 2 : 8;
        MJCallPatchEmit *more = _PyJitZone_Grow(
            c->a.zone, tramps->call_patches,
            (size_t)tramps->call_patches_cap * sizeof(MJCallPatchEmit),
            (size_t)want * sizeof(MJCallPatchEmit));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return;
        }
        tramps->call_patches = more;
        tramps->call_patches_cap = want;
    }
    tramps->call_patches[tramps->ncall_patches++] = (MJCallPatchEmit){
        .call_off = call_off,
        .fb_lbl = fb_lbl,
        .callee = callee,
        .kind = (uint8_t)kind,
    };
}

static void
mj_fast_deliver_and_close(_PyInterpreterFrame *frame,
                          uint16_t dst_slot, PyValue val)
{
    PyValue old = frame->slots[dst_slot];
    frame->slots[dst_slot] = val;
    PyValue_XCLOSE(old);
}

static const _PyTraceCSig FAST_DELIVER_SIG = {
    3, 0, {{0}},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_INT(2, 0), _PyTRACE_CS_INT(8, 0)}
};

static int
mj_get_shared_drain_stub(_PyJitCodegen *c, MJTrampolines *tramps,
                         int tag, uint32_t kind)
{
    for (uint32_t i = 0; i < tramps->ndrain_stubs; i++) {
        if (tramps->drain_stubs[i].back_lbl == tag &&
            tramps->drain_stubs[i].resume_w == kind) {
            return tramps->drain_stubs[i].stub_lbl;
        }
    }
    if (tramps->ndrain_stubs == tramps->drain_stubs_cap) {
        uint32_t want = tramps->drain_stubs_cap ? tramps->drain_stubs_cap * 2 : 8;
        MJFastDrainStub *more = _PyJitZone_Grow(
            c->a.zone, tramps->drain_stubs,
            (size_t)tramps->drain_stubs_cap * sizeof(MJFastDrainStub),
            (size_t)want * sizeof(MJFastDrainStub));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return -1;
        }
        tramps->drain_stubs = more;
        tramps->drain_stubs_cap = want;
    }
    int lbl = _PyJitAsm_Label(&c->a);
    tramps->drain_stubs[tramps->ndrain_stubs++] = (MJFastDrainStub){
        .stub_lbl = lbl,
        .back_lbl = tag,
        .resume_w = kind,
    };
    return lbl;
}

void
_PyMethodTarget_EmitFastReturn(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               const MJBlock *b, MJTrampolines *tramps)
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
        int drain2_lbl = mj_get_shared_drain_stub(c, tramps,
                                                  MJ_DRAIN_STUB_RET_BAIL,
                                                  MJ_BAIL_FAST_DRAIN_2);
        if (drain2_lbl < 0) {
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
    int drain1_lbl = mj_get_shared_drain_stub(c, tramps,
                                              MJ_DRAIN_STUB_RET_BAIL,
                                              MJ_BAIL_FAST_DRAIN_1);
    if (drain1_lbl < 0) {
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
                                      uint32_t resume_w, MJTrampolines *tramps)
{
    static_assert(_PY_EVAL_LOOP_SWITCH_BIT == (1U << 8),
                  "compact drain check assumes _PY_EVAL_LOOP_SWITCH_BIT is bit 8");
    static_assert(_PY_FINALIZERS_PENDING_BIT == (1U << 9),
                  "compact drain check assumes _PY_FINALIZERS_PENDING_BIT is bit 9");
    if (tramps->ndrain_stubs == tramps->drain_stubs_cap) {
        uint32_t want = tramps->drain_stubs_cap ? tramps->drain_stubs_cap * 2 : 8;
        MJFastDrainStub *more = _PyJitZone_Grow(
            c->a.zone, tramps->drain_stubs,
            (size_t)tramps->drain_stubs_cap * sizeof(MJFastDrainStub),
            (size_t)want * sizeof(MJFastDrainStub));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return;
        }
        tramps->drain_stubs = more;
        tramps->drain_stubs_cap = want;
    }
    int stub_lbl = _PyJitAsm_Label(&c->a);
    int back_lbl = _PyJitAsm_Label(&c->a);
    tramps->drain_stubs[tramps->ndrain_stubs++] = (MJFastDrainStub){
        .stub_lbl = stub_lbl,
        .back_lbl = back_lbl,
        .resume_w = resume_w,
    };
    tramps->used |= MJ_TRAMP_FAST_DRAIN | MJ_TRAMP_INTERPRET;
    (void)m;
    x64_test_mem8_imm(&c->a, MJ_PIN_TSTATE,
                      (int32_t)offsetof(PyThreadState, eval_breaker) + 1,
                      (uint8_t)((_PY_FINALIZERS_PENDING_BIT |
                                 _PY_EVAL_LOOP_SWITCH_BIT) >> 8));
    x64_jcc(&c->a, CC_NE, stub_lbl);
    _PyJitAsm_Bind(&c->a, back_lbl);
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
        _PyTraceTarget_Move(c, gpr_loc(R11), src, _PyTRACE_GPR);
        x64_load(&c->a, R10, R11, NO_INDEX, 1, 0, 8, 0);
        x64_store(&c->a, R10, RSP, NO_INDEX, 1, disp, 8);
        return;
    }
    if (cls == _PyTRACE_FPR) {
        if (src.where == _PyJIT_LOC_FPR && width == 8) {
            x64_movsd_store(&c->a, src.reg, RSP, disp);
        }
        else {
            _PyTraceTarget_MovePart(c, _PyJitLoc_Reg(_PyTRACE_FPR, XMM_SCRATCH_A),
                                    src, _PyTRACE_FPR, width, is_signed);
            x64_movsd_store(&c->a, XMM_SCRATCH_A, RSP, disp);
        }
    }
    else if (src.where == _PyJIT_LOC_GPR && width == 8) {
        x64_store(&c->a, src.reg, RSP, NO_INDEX, 1, disp, 8);
    }
    else {
        _PyTraceTarget_MovePart(c, gpr_loc(R10), src, _PyTRACE_GPR, width, is_signed);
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

static inline void
x64_movupd_store(_PyJitAsm *a, int src_xmm, int base, int32_t disp)
{
    x64_enc_sse_mem(a, 0x66, 0x11, src_xmm, base, disp);
}

/* Scan instructions after frame.Allocate(tstate, nslots) in the same block to
 * find the leading contiguous prefix of child->slots[0..first-1] that is
 * unconditionally written before any guard, call, or safepoint. */
static int
mj_frame_alloc_written_prefix(const _PyJitIR *ir, _PyJitRef alloc_ref, int nslots)
{
    uint64_t written = 0;
    const int64_t slots_off = (int64_t)offsetof(_PyInterpreterFrame, slots);
    for (uint32_t j = alloc_ref + 1; j < ir->nins; j++) {
        const _PyJitIns *ji = &ir->ins[j];
        const _PyJitOpInfo *info = &_PyJit_Ops[ji->op];
        if (ji->snap != _PyJIT_NO_SNAP ||
            info->lowering == _PyJIT_LOWER_CALL ||
            ji->op == _PyJIT_OP_own_Close ||
            (info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_switches_frame |
                              _PyJIT_EFFECT_allocates |
                              _PyJIT_EFFECT_polls)) != 0)
        {
            break;
        }
        int is_field_store = _PyJitOp_IsFieldOp(ji->op) && _PyJitOp_IsStore(ji->op);
        if (is_field_store && ji->field == _PyJIT_FIELD_Thread_current_frame) {
            break;
        }
        const _PyJitRef *ja = _PyJitIR_Operands(ir, ji);
        if (is_field_store && ji->field == _PyJIT_FIELD_Frame_slots &&
            ji->nargs == 2 && ja[0] == alloc_ref &&
            ji->imm >= 0 && ji->imm < 64)
        {
            written |= 1ULL << (uint64_t)ji->imm;
        }
        else if (ji->op == _PyJIT_OP_mem_Store64 && ji->nargs == 2 &&
                 ja[0] == alloc_ref && ji->imm >= slots_off)
        {
            int64_t rel = ji->imm - slots_off;
            if ((rel & 7) == 0 && (rel >> 3) < 64) {
                written |= 1ULL << (uint64_t)(rel >> 3);
            }
        }
    }
    int first = 0;
    while (first < nslots && first < 64 && (written & (1ULL << (uint64_t)first))) {
        first++;
    }
    return first;
}

static inline int
mj_zero_range_stores(int n)
{
    if (n <= 0) {
        return 0;
    }
    return (n == 1) ? 1 : ((n + 1) >> 1);
}

static void
mj_emit_zero_slot_range(_PyJitCodegen *c, int child_reg, int32_t slots_off,
                        int start, int end, int r10_is_end, int *xorpd_emitted)
{
    int rem = end - start;
    if (rem <= 0) {
        return;
    }
    if (rem == 1) {
        x64_store_imm32(&c->a, 0, child_reg, NO_INDEX, 1,
                        slots_off + start * 8, 8);
        return;
    }
    if (!*xorpd_emitted) {
        x64_xorpd_rr(&c->a, XMM_SCRATCH_A, XMM_SCRATCH_A);
        *xorpd_emitted = 1;
    }
    if (rem <= 12) {
        for (int s = start; s + 2 <= end; s += 2) {
            x64_movupd_store(&c->a, XMM_SCRATCH_A, child_reg,
                             slots_off + s * 8);
        }
        if ((rem & 1) != 0) {
            x64_movupd_store(&c->a, XMM_SCRATCH_A, child_reg,
                             slots_off + (end - 2) * 8);
        }
        return;
    }
    int cur = start;
    int end_slot = end;
    if (((end_slot - cur) & 1) != 0) {
        x64_movsd_store(&c->a, XMM_SCRATCH_A, child_reg,
                        slots_off + (end_slot - 1) * 8);
        end_slot--;
    }
    if (((end_slot - cur) & 2) != 0) {
        x64_movupd_store(&c->a, XMM_SCRATCH_A, child_reg,
                         slots_off + cur * 8);
        cur += 2;
    }
    x64_lea(&c->a, R11, child_reg, NO_INDEX, 1,
            slots_off + cur * 8);
    if (r10_is_end && end_slot == end) {
        /* R10 already holds child_reg + slots_off + end * 8. */
    }
    else if (r10_is_end && end_slot < end) {
        x64_sub_imm(&c->a, R10, (int32_t)((end - end_slot) * 8));
    }
    else {
        x64_lea(&c->a, R10, child_reg, NO_INDEX, 1,
                slots_off + end_slot * 8);
    }
    int loop_lbl = _PyJitAsm_Label(&c->a);
    _PyJitAsm_Bind(&c->a, loop_lbl);
    x64_movupd_store(&c->a, XMM_SCRATCH_A, R11, 0);
    x64_movupd_store(&c->a, XMM_SCRATCH_A, R11, 16);
    x64_add_imm(&c->a, R11, 32);
    x64_cmp_rr(&c->a, R11, R10);
    x64_jcc(&c->a, CC_B, loop_lbl);
}

/* Inline _PyThreadState_PushFrameUnchecked(tstate, const_nslots) on hot blocks:
 * bumps tstate->datastack_top and zeroes only slots not overwritten by caller
 * args [0..first) or Start.Frame freevars+consts [hole_start..hole_end). */
static int
lower_inline_frame_allocate(_PyJitCodegen *c, const MJBlock *b, _PyJitRef k)
{
    static_assert((offsetof(_PyInterpreterFrame, slots) % 8) == 0,
                  "inline frame.Allocate assumes 8-byte aligned frame slots");
    static_assert(sizeof(PyValue) == 8,
                  "inline frame.Allocate assumes 8-byte PyValue");
    const int32_t slots_off = (int32_t)offsetof(_PyInterpreterFrame, slots);
    const _PyJitIns *ins = &c->ir->ins[k];
    if (b->is_cold || ins->nargs != 2) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(c->ir, ins);
    if (a[1] >= c->ir->nins || c->ir->ins[a[1]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t nslots64 = c->ir->ins[a[1]].imm;
    if (nslots64 < 0 || nslots64 > 4096) {
        return 0;
    }
    int nslots = (int)nslots64;
    int skip = (int)((uint64_t)ins->imm & 0xFFFFu);
    int hole_start = (int)(((uint64_t)ins->imm >> 16) & 0xFFFFu);
    int hole_end = (int)(((uint64_t)ins->imm >> 32) & 0xFFFFu);
    int first = mj_frame_alloc_written_prefix(c->ir, k, nslots);
    if (skip > first && skip <= nslots) {
        first = skip;
    }

    int tstate_reg;
    if (c->cur[a[0]].where == _PyJIT_LOC_GPR) {
        tstate_reg = c->cur[a[0]].reg;
    }
    else {
        tstate_reg = R11;
        _PyTraceTarget_Move(c, gpr_loc(R11), c->cur[a[0]], _PyTRACE_GPR);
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
    int split_done = 0;
    if (hole_end > hole_start && hole_end <= nslots) {
        if (hole_end <= first) {
            /* Entire hole already covered by caller-written prefix. */
        }
        else if (hole_start <= first) {
            first = hole_end;
        }
        else {
            int merged = mj_zero_range_stores(nslots - first);
            int split = mj_zero_range_stores(hole_start - first) +
                        mj_zero_range_stores(nslots - hole_end);
            if (split < merged) {
                int r1_clobbers_r10 = (hole_start - first) > 12;
                mj_emit_zero_slot_range(c, child_reg, slots_off,
                                        first, hole_start, 0, &xorpd_emitted);
                mj_emit_zero_slot_range(c, child_reg, slots_off,
                                        hole_end, nslots, !r1_clobbers_r10,
                                        &xorpd_emitted);
                split_done = 1;
            }
        }
    }
    if (!split_done) {
        mj_emit_zero_slot_range(c, child_reg, slots_off,
                                first, nslots, 1, &xorpd_emitted);
    }

    if (c->loc[k].where != _PyJIT_LOC_NONE &&
        !(c->loc[k].where == _PyJIT_LOC_GPR && c->loc[k].reg == child_reg))
    {
        _PyTraceTarget_Move(c, c->loc[k], gpr_loc(child_reg), _PyTRACE_GPR);
    }
    _PyJitCodegen_Define(c, k);
    return 1;
}

int
_PyMethodTarget_LowerOp(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                        const MJBlock *b, _PyJitRef k,
                        MJTrampolines *tramps, int32_t close_ip_word,
                        uint8_t *cur_dirty)
{
    const _PyJitIns *ins = &c->ir->ins[k];
    if (m->npinned_locals > 0) {
        int slot = -1;
        if (mj_is_cur_frame_slot_load(c->ir, ins, &slot)) {
            for (int p = 0; p < m->npinned_locals; p++) {
                if (slot == m->pinned_slot[p]) {
                    _PyMethodTarget_LoadPinnedToLoc(c, m, p, c->cur[k]);
                    _PyJitCodegen_Define(c, k);
                    return 1;
                }
            }
        }
        else if (b->wb_mask != 0 && mj_is_cur_frame_slot_store(c->ir, ins, &slot)) {
            for (int p = 0; p < m->npinned_locals; p++) {
                if (slot == m->pinned_slot[p] && (b->wb_mask & (1u << p))) {
                    _PyJitRef vr = _PyJitIR_Operands(c->ir, ins)[1];
                    _PyMethodTarget_SyncPinnedStore(c, m, p, c->cur[vr]);
                    *cur_dirty |= (uint8_t)(1u << p);
                    return 1;
                }
            }
        }
    }
    if (ins->op == _PyJIT_OP_own_Close) {
        emit_ref_debug_close_ip(c, m, close_ip_word);
        return 0;
    }
    if (ins->op == _PyJIT_OP_frame_Allocate) {
        return lower_inline_frame_allocate(c, b, k);
    }
    if (ins->op == _PyJIT_OP_frame_DrainFinalizers) {
        _PyJitRef t = _PyJitV_frame_DrainFinalizers_of(c->ir, k).t;
        _PyJitLoc loc = c->loc[t];
        if (loc.where == _PyJIT_LOC_GPR && loc.reg == MJ_PIN_TSTATE) {
            tramps->used |= MJ_TRAMP_DRAIN;
            x64_call_rel32_label(&c->a, tramps->tramp_drain);
            return 1;
        }
    }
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
        x64_call_rel32_label(&c->a, tramps->tramp_drain_preserve);
    }
    else {
        tramps->used |= MJ_TRAMP_DRAIN;
        x64_call_rel32_label(&c->a, tramps->tramp_drain);
    }
    x64_patch_short_fwd(&c->a, skip);
}

/* ---- Deferred cold closes ---------------------------------------------- */

/* Process-wide shared dealloc trampolines (one Hot RX allocation for all
 * method-JIT units).  Eliminates ~300-600 B of duplicate caller-saved spill
 * code per unit and keeps hot temporary object deallocations on a single
 * resident Hot page instead of touching per-unit cold pages. */
static PyMutex mj_shared_dealloc_lock = {0};
static _PyJitCode mj_shared_dealloc_code;
static _PyJitUnwindEntry mj_shared_dealloc_unwind;
static const void *mj_shared_dealloc_fn[2][2][2];  /* [nodrain][rem8][with_ip] */
static const void *mj_shared_unicode_dealloc_fn[2]; /* [rem8] for statically-known str */
static const void *mj_shared_call1_fn[2];           /* [rem8] for _PyJIT_COLD_CALL1 */
static int mj_shared_dealloc_state;                /* 0=uninit, 1=ready, -1=failed */

static void
emit_dealloc_trampoline_body(_PyJitAsm *a, uint32_t cfa_on_call,
                             int emit_entry_cfa, uint32_t cold_frame,
                             uint32_t save_off, const void *helper,
                             int nodrain, int with_ip)
{
    assert(_PyTraceTarget_CAbi.args[_PyTRACE_GPR][0] == RDI);
    assert(_PyTraceTarget_CAbi.args[_PyTRACE_GPR][1] == RSI);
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
        memset(mj_shared_unicode_dealloc_fn, 0, sizeof(mj_shared_unicode_dealloc_fn));
        memset(mj_shared_call1_fn, 0, sizeof(mj_shared_call1_fn));
    }
    _Py_atomic_store_int_release(&mj_shared_dealloc_state, 0);
    PyMutex_Unlock(&mj_shared_dealloc_lock);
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
emit_shared_unicode_dealloc_entry(_PyJitAsm *a, int fallback_lbl)
{
    int u_miss = _PyJitAsm_Label(a);

    x64_push(a, RAX);
    x64_push(a, RDX);
    _PyJitX64_EmitUnicodeFreelistClose(a, R10, MJ_PIN_TSTATE, u_miss);
    x64_pop(a, RDX);
    x64_pop(a, RAX);
    x64_ret(a);

    _PyJitAsm_Bind(a, u_miss);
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
    assert(_PyTraceTarget_CAbi.args[_PyTRACE_GPR][0] == RDI);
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
        uint32_t cold_out = _PyJitCodegen_SigOutBytes(&MJ_DEALLOC_SIG);
        assert(cold_out == 0);
        uint32_t save_off = cold_out;
        uint32_t cold_raw = save_off + _PyJitX64_CallerSavedBytes();

        _PyJitZone zone = {0};
        _PyJitAsm a = {.zone = &zone};
        uint32_t offs[2][2][2] = {{{0}}};
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
        int nd1_lbl[2] = { _PyJitAsm_Label(&a), _PyJitAsm_Label(&a) };
        uint32_t u_offs[2] = {0, 0};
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
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
                    if (nd == 1 && wip == 0) {
                        _PyJitAsm_Bind(&a, nd1_lbl[r8]);
                    }
#endif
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
            emit_shared_unicode_dealloc_entry(&a, nd1_lbl[r8]);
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
            for (int nd = 0; nd < 2; nd++) {
                for (int r8 = 0; r8 < 2; r8++) {
                    for (int wip = 0; wip < 2; wip++) {
                        mj_shared_dealloc_fn[nd][r8][wip] =
                            mj_shared_dealloc_code.start + offs[nd][r8][wip];
                    }
                }
            }
#ifdef MJ_HAVE_SHARED_UNICODE_DEALLOC
            for (int r8 = 0; r8 < 2; r8++) {
                mj_shared_unicode_dealloc_fn[r8] =
                    mj_shared_dealloc_code.start + u_offs[r8];
            }
#endif
            for (int r8 = 0; r8 < 2; r8++) {
                mj_shared_call1_fn[r8] =
                    mj_shared_dealloc_code.start + c1_offs[r8];
            }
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
emit_mj_cold_trampoline(_PyJitCodegen *c, int label, uint32_t above,
                        uint32_t cold_frame, uint32_t save_off,
                        const void *helper, int nodrain, int with_ip)
{
    /* Entered via intra-unit `call`, so RSP is 8 bytes lower than body frame. */
    uint32_t cfa_on_call = above + c->frame_size + 8;
    _PyJitAsm_Bind(&c->a, label);
    emit_dealloc_trampoline_body(&c->a, cfa_on_call, 1, cold_frame,
                                 save_off, helper, nodrain, with_ip);
}

static void
emit_mj_cold_call1_site(_PyJitCodegen *c, const _PyJitColdClose *cc,
                        const void *shared_fn, int local_lbl)
{
    assert(cc->fn != NULL);
    _PyJitAsm_Bind(&c->a, cc->label);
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
        x64_jcc(&c->a, CC_NE, cc->exit);
    }
    x64_jmp(&c->a, cc->back);
}

void
_PyMethodTarget_EmitColdCloses(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               const uint8_t *cold_wb_flush)
{
    if (c->ncolds == 0) {
        return;
    }
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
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
                emit_mj_cold_call1_site(c, cc, call1_fn, -1);
                continue;
            }
            int32_t pw = cc->ip_word;
            int is_nodrain = (cc->nodrain & 1u) != 0;
            int is_unicode = (cc->nodrain & 2u) != 0 && unicode_fn != NULL && pw < 0;
            assert(cc->exit < 0);
            _PyJitAsm_Bind(&c->a, cc->label);
            if (!is_nodrain && cold_wb_flush != NULL && cold_wb_flush[i] != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, m, cold_wb_flush[i]);
            }
            if (cc->reg != R10) {
                x64_mov_rr(&c->a, R10, cc->reg);
            }
            if (pw >= 0) {
                mov_word_idx(&c->a, R11, (uint32_t)pw);
            }
            x64_call_abs(&c->a, is_unicode ? unicode_fn : global_fn[is_nodrain][pw >= 0]);
            if (!is_nodrain) {
                _PyMethodTarget_ReloadPinnedLocals(c, m);
            }
            x64_jmp(&c->a, cc->back);
        }
        return;
    }

    /* Fallback if global shared stub allocation failed: emit local trampolines */
    uint32_t cold_out = _PyJitCodegen_SigOutBytes(&MJ_DEALLOC_SIG);
    assert(cold_out == 0);
    uint32_t save_off = cold_out;
    uint32_t cold_raw = save_off + _PyJitX64_CallerSavedBytes();
    uint32_t rem = cfa_on_call & 15u;
    uint32_t cold_frame = (uint32_t)_Py_SIZE_ROUND_UP(rem + cold_raw, 16) - rem;

    int shared_drain = -1;
    int shared_drain_ip = -1;
    int shared_nodrain = -1;
    int shared_nodrain_ip = -1;
    int shared_call1 = -1;
    for (int i = 0; i < c->ncolds && !c->a.failed; i++) {
        const _PyJitColdClose *cc = &c->colds[i];
        if (cc->kind == _PyJIT_COLD_CALL1) {
            if (shared_call1 < 0) {
                shared_call1 = _PyJitAsm_Label(&c->a);
            }
            emit_mj_cold_call1_site(c, cc, NULL, shared_call1);
            continue;
        }
        int32_t pw = cc->ip_word;
        int *target_lbl;
        if (cc->nodrain) {
            target_lbl = pw >= 0 ? &shared_nodrain_ip : &shared_nodrain;
        }
        else {
            target_lbl = pw >= 0 ? &shared_drain_ip : &shared_drain;
        }
        if (*target_lbl < 0) {
            *target_lbl = _PyJitAsm_Label(&c->a);
        }
        assert(cc->exit < 0);
        _PyJitAsm_Bind(&c->a, cc->label);
        if (!cc->nodrain && cold_wb_flush != NULL && cold_wb_flush[i] != 0) {
            _PyMethodTarget_FlushPinnedLocals(c, m, cold_wb_flush[i]);
        }
        if (cc->reg != R10) {
            x64_mov_rr(&c->a, R10, cc->reg);
        }
        if (pw >= 0) {
            mov_word_idx(&c->a, R11, (uint32_t)pw);
        }
        x64_call_rel32_label(&c->a, *target_lbl);
        if (!cc->nodrain) {
            _PyMethodTarget_ReloadPinnedLocals(c, m);
        }
        x64_jmp(&c->a, cc->back);
    }
    if (shared_drain >= 0 && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_drain, above, cold_frame, save_off,
                                (const void *)_PyJit_DeallocAndDrain, 0, 0);
    }
    if (shared_drain_ip >= 0 && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_drain_ip, above, cold_frame, save_off,
                                (const void *)_PyJit_DeallocAndDrain, 0, 1);
    }
    if (shared_nodrain >= 0 && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_nodrain, above, cold_frame, save_off,
                                (const void *)_PyJit_DeallocNoDrain, 1, 0);
    }
    if (shared_nodrain_ip >= 0 && !c->a.failed) {
        emit_mj_cold_trampoline(c, shared_nodrain_ip, above, cold_frame, save_off,
                                (const void *)_PyJit_DeallocNoDrain, 1, 1);
    }
    if (shared_call1 >= 0 && !c->a.failed) {
        _PyJitAsm_Bind(&c->a, shared_call1);
        emit_call1_trampoline_body(&c->a, cfa_on_call, 1, cold_frame, save_off);
    }
}

/* ---- Direct dispatch and shared exit trampolines ----------------------- */

static void
emit_tramp_word(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps,
                int label, const void *target, MJFastBailKind bail_kind)
{
    static_assert(sizeof(_PyIRWord) == 8, "method-JIT tramp_word assumes 8-byte _PyIRWord");
    _PyJitAsm_Bind(&c->a, label);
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
            x64_jcc(&c->a, CC_NE, tramps->tramp_dispatch);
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

    /* Direct compiled-to-compiled dispatch fast path (mirrors
     * _PyEval_JitDispatch in Python/ceval_evaluator.h).  After epilogue,
     * CFA = rsp + 8, TAIL_ARG(0..3) = (tstate, frame, next_instr, 0), and
     * RAX, R10, R11 are free scratch registers in all Py_IR_TAIL_CC forms. */
    emit_dispatch_lltrace_guard(c);
    int32_t entries_disp =
        (int32_t)offsetof(_PyCodeExec, jit_entries) - (int32_t)sizeof(_PyCodeExec);
    if (entry_zero) {
        /* TAIL_ARG(2) == frame->ir_words == ((_PyCodeExec *)exec + 1).
         * A compiled _PyCodeExec always has nwords >= 1 and a valid entries[0]. */
        x64_load(&c->a, R11, TAIL_ARG(2), NO_INDEX, 1, entries_disp, 8, 0);
        x64_test_rr(&c->a, R11, R11);
        x64_jcc_abs(&c->a, CC_E, (const void *)_PyEval_JitDispatch);
        emit_dispatch_stats(c);
        x64_jmp_mem(&c->a, R11, NO_INDEX, 1, 0);
        emit_mj_epilogue_cfi_restore(c);
        return;
    }
    /* r10 = frame->ir_words */
    x64_load(&c->a, R10, TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    /* r11 = ((_PyCodeExec *)r10 - 1)->jit_entries */
    x64_load(&c->a, R11, R10, NO_INDEX, 1, entries_disp, 8, 0);
    x64_test_rr(&c->a, R11, R11);
    x64_jcc_abs(&c->a, CC_E, (const void *)_PyEval_JitDispatch);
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
    x64_jcc_abs(&c->a, CC_AE, (const void *)_PyEval_JitDispatch);
    /* IR_JIT_LEAVE(): ((_PyThreadStateImpl *)tstate)->jit_departing = 0 */
    x64_store_imm32(&c->a, 0, TAIL_ARG(0), NO_INDEX, 1,
                    (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
    emit_dispatch_stats(c);
    /* Tail-call ir_entries[next_instr - ir_words] directly */
    x64_jmp_mem(&c->a, R11, RAX, 1, 0);
    emit_mj_epilogue_cfi_restore(c);
}

static void
emit_tramp_dispatch(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps)
{
    _PyJitAsm_Bind(&c->a, tramps->tramp_dispatch);
    emit_dispatch_body(c, m, 0, 0, 1, tramps);
}

static void
emit_tramp_trace_hot(_PyJitCodegen *c, const _PyJitMethodEmit *m, MJTrampolines *tramps)
{
    /* r10 = target word index, r11 = slot_ptr */
    _PyJitAsm_Bind(&c->a, tramps->tramp_trace_hot);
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
    _PyJitAsm_Bind(&c->a, tramps->tramp_redirect);
    if (m->has_fast_entry) {
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
        emit_fast_bail_ret(c, tramps, MJ_BAIL_REDIRECT);
        x64_patch_short_fwd(&c->a, tail);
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
    if (tramps->used & MJ_TRAMP_RAISE_WORD) {
        _PyJitAsm_Bind(&c->a, tramps->tramp_raise_word);
        x64_mov_rr(&c->a, R11, R10);
        x64_shr_imm(&c->a, R11, 16);
        x64_and_imm32(&c->a, R10, 0xFFFF);
        x64_load(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_lea(&c->a, R10, RAX, R10, 8, 0);
    }
    if (tramps->used & MJ_TRAMP_RAISE) {
        _PyJitAsm_Bind(&c->a, tramps->tramp_raise);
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
    _PyJitAsm_Bind(&c->a, tramps->tramp_fast_bail);
    if (m->has_fast_entry) {
        tramps->used |= MJ_TRAMP_FAST_RET_BAIL;
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
        x64_jcc(&c->a, CC_NE, tramps->tramp_fast_ret_bail);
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

    int lbl_raise = _PyJitAsm_Label(&c->a);
    int lbl_disp = _PyJitAsm_Label(&c->a);
    int lbl_redir = _PyJitAsm_Label(&c->a);
    int lbl_obs = _PyJitAsm_Label(&c->a);
    int lbl_trace = _PyJitAsm_Label(&c->a);
    int lbl_miss = _PyJitAsm_Label(&c->a);
    int lbl_div = _PyJitAsm_Label(&c->a);

    x64_cmp_r_imm(&c->a, R10, 4, MJ_BAIL_RAISE);
    x64_jcc(&c->a, CC_E, lbl_raise);
    x64_cmp_r_imm(&c->a, R10, 4, MJ_BAIL_DISPATCH);
    x64_jcc(&c->a, CC_E, lbl_disp);
    x64_cmp_r_imm(&c->a, R10, 4, MJ_BAIL_REDIRECT);
    x64_jcc(&c->a, CC_E, lbl_redir);
    x64_cmp_r_imm(&c->a, R10, 4, MJ_BAIL_OBSERVE);
    x64_jcc(&c->a, CC_E, lbl_obs);
    x64_cmp_r_imm(&c->a, R10, 4, MJ_BAIL_TRACE);
    x64_jcc(&c->a, CC_E, lbl_trace);
    x64_load(&c->a, TAIL_ARG(3), TAIL_ARG(2), NO_INDEX, 1, 0, 8, 0);
    x64_cmp_r_imm(&c->a, R10, 4, MJ_BAIL_MISS);
    x64_jcc(&c->a, CC_E, lbl_miss);
    x64_cmp_r_imm(&c->a, R10, 4, MJ_BAIL_DIVERTED);
    x64_jcc(&c->a, CC_E, lbl_div);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);

    _PyJitAsm_Bind(&c->a, lbl_miss);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitMiss);

    _PyJitAsm_Bind(&c->a, lbl_div);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitDiverted);

    _PyJitAsm_Bind(&c->a, lbl_redir);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);

    _PyJitAsm_Bind(&c->a, lbl_obs);
    x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    x64_jmp_abs(&c->a, (const void *)_PyEval_EnterObserving);

    _PyJitAsm_Bind(&c->a, lbl_trace);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    x64_jmp_reg(&c->a, R8);

    _PyJitAsm_Bind(&c->a, lbl_disp);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitDispatch);

    _PyJitAsm_Bind(&c->a, lbl_raise);
    mov_word_idx(&c->a, TAIL_ARG(3), 0);
    x64_jmp_abs(&c->a, (const void *)_PyEval_JitProcessError);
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
            x64_jcc(&c->a, CC_NE, reload_lbl);
            _PyJitAsm_Bind(&c->a, reload_back_lbl);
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
                                     _PyTRACE_GPR, 8, 0, 0);
        if (is_tuple2) {
            _PyMethodTarget_StoreTplSlot(c, ret_tpl1, gpr_loc(RDX),
                                         _PyTRACE_GPR, 8, 0, 0);
        }
    }
    if (target_bid != next_bid) {
        x64_jmp(&c->a, m->blocks[target_bid].label);
    }
}

static const int LEAF_ARG_REGS[MJ_LEAF_MAX_ARGS] = { RDI, RSI, RDX, RCX };

static void
emit_leaf_xdup_rax(_PyJitCodegen *c)
{
    if (c->owned_mask_label < 0) {
        c->owned_mask_label = _PyJitAsm_Label(&c->a);
    }
    x64_test_r64_rip_label(&c->a, RAX, c->owned_mask_label);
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
    for (int r = 0; r < _PyTRACE_TARGET_NGPR; r++) {
        if (saved_mask & BIT(r)) {
            x64_push(&c->a, r);
            i++;
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
            x64_cfi(&c->a, _PyJIT_CFI_SAVED, (uint8_t)r, (uint32_t)(i + 1));
        }
    }
    assert(i == npushes);
    (void)npushes;
    if (frame_size > 0) {
        uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)i;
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
                (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * npushes));
    }
    int i = npushes;
    for (int r = _PyTRACE_TARGET_NGPR - 1; r >= 0; r--) {
        if (saved_mask & BIT(r)) {
            x64_pop(&c->a, r);
            i--;
            x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0,
                    (uint32_t)(_PyTRACE_TARGET_ENTRY_BYTES + 8 * i));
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
        _PyJitAsm_Bind(&c->a, tramps->leaf_entry_lbl);
    }
    x64_endbr64(&c->a);
    if (tramps->leaf_entry_body_lbl >= 0) {
        _PyJitAsm_Bind(&c->a, tramps->leaf_entry_body_lbl);
    }
#ifdef Py_DEBUG
    x64_test_mem8_imm(&c->a, MJ_PIN_FRAME,
                      (int32_t)offsetof(_PyInterpreterFrame, flags),
                      _PyFRAME_F_LLTRACE);
    x64_jcc(&c->a, CC_NE, leaf_bail_early_lbl);
#endif
    /* Guard caller->depth < tstate->depth_soft (so child->depth <= depth_soft). */
    x64_load(&c->a, RAX, MJ_PIN_TSTATE, NO_INDEX, 1,
             (int32_t)offsetof(PyThreadState, depth_soft), 4, 1);
    x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, depth), 4, 1);
    x64_sub_rr(&c->a, RAX, R10);
    x64_jcc(&c->a, CC_LE, leaf_bail_early_lbl);

    if (m->leaf_is_recursive) {
        x64_mov_imm(&c->a, R8, MJ_LEAF_MAX_DEPTH);
        x64_cmp_rr(&c->a, RAX, R8);
        x64_cmov(&c->a, CC_L, R8, RAX);
        /* Keep RSP 16-byte aligned at call site so leaf_rec_lbl always sees
         * CFA = rsp + 8 (matching recursive self-calls). */
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_sub_imm(&c->a, RSP, 8);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, _PyTRACE_TARGET_ENTRY_BYTES + 8);
        x64_call_rel32_label(&c->a, leaf_rec_lbl);
        x64_add_imm(&c->a, RSP, 8);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        x64_test_rr(&c->a, RAX, RAX);
        uint32_t bail_ret = x64_jcc_short_fwd(&c->a, CC_E);
        emit_leaf_xdup_rax(c);
        x64_patch_short_fwd(&c->a, bail_ret);
        x64_ret(&c->a);

        _PyJitAsm_Bind(&c->a, leaf_bail_early_lbl);
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_ret(&c->a);

        _PyJitAsm_Bind(&c->a, leaf_rec_lbl);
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
        x64_jmp(&c->a, leaf_ret_lbl);
    }
}

void
_PyMethodTarget_EmitLeafPollJump(_PyJitCodegen *c, int leaf_bail_lbl,
                                 int tgt_lbl, int next_lbl)
{
    x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                         (int32_t)offsetof(PyThreadState, eval_breaker),
                         (int32_t)_PY_EVAL_EVENTS_MASK);
    x64_jcc(&c->a, CC_NE, leaf_bail_lbl);
    if (tgt_lbl != next_lbl) {
        x64_jmp(&c->a, tgt_lbl);
    }
}

static void
emit_leaf_load_fn_and_args(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                           const MJBlock *b, int allow_pinned)
{
    _PyJitLoc lf = c->cur[b->u.dispatch.frame];
    if (b->u.dispatch.leaf_is_bound) {
        _PyJitLoc lp = c->cur[b->u.dispatch.pc];
        if (lp.where == _PyJIT_LOC_GPR && lp.reg == R9) {
            _PyTraceTarget_Move(c, gpr_loc(R11), lp, _PyTRACE_GPR);
            _PyTraceTarget_Move(c, gpr_loc(R9), lf, _PyTRACE_GPR);
            x64_mov_rr(&c->a, RDI, R11);
        }
        else {
            _PyTraceTarget_Move(c, gpr_loc(R9), lf, _PyTRACE_GPR);
            _PyTraceTarget_Move(c, gpr_loc(RDI), lp, _PyTRACE_GPR);
        }
    }
    else {
        _PyTraceTarget_Move(c, gpr_loc(R9), lf, _PyTRACE_GPR);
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
                                 const MJBlock *b, int leaf_rec_lbl,
                                 int leaf_bail_lbl, int tgt_lbl, int next_lbl)
{
    x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                         (int32_t)offsetof(PyThreadState, eval_breaker),
                         (int32_t)_PY_EVAL_EVENTS_MASK);
    x64_jcc(&c->a, CC_NE, leaf_bail_lbl);
    emit_leaf_load_fn_and_args(c, m, b, 0);
    x64_lea(&c->a, R8, R14, NO_INDEX, 1, -1);
    x64_test_rr(&c->a, R8, R8);
    x64_jcc(&c->a, CC_E, leaf_bail_lbl);
    x64_call_rel32_label(&c->a, leaf_rec_lbl);
    x64_test_rr(&c->a, RAX, RAX);
    x64_jcc(&c->a, CC_E, leaf_bail_lbl);
    x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
              (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                        8u * (uint32_t)b->u.dispatch.dst_slot),
              8);
    if (tgt_lbl != next_lbl) {
        x64_jmp(&c->a, tgt_lbl);
    }
}

void
_PyMethodTarget_EmitLeafOtherCall(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  const MJBlock *b, MJTrampolines *tramps,
                                  int leaf_bail_lbl, int tgt_lbl, int next_lbl)
{
    x64_test_mem64_imm32(&c->a, MJ_PIN_TSTATE,
                         (int32_t)offsetof(PyThreadState, eval_breaker),
                         (int32_t)_PY_EVAL_EVENTS_MASK);
    x64_jcc(&c->a, CC_NE, leaf_bail_lbl);
    emit_leaf_load_fn_and_args(c, m, b, 0);
    if (tramps->leaf_fb_ret0_lbl < 0) {
        tramps->leaf_fb_ret0_lbl = _PyJitAsm_Label(&c->a);
    }
    uint32_t call_off = c->a.len;
    x64_call_rel32_label(&c->a, tramps->leaf_fb_ret0_lbl);
    mj_record_call_patch(c, tramps, call_off, tramps->leaf_fb_ret0_lbl,
                         (_PyCodeExec *)b->u.dispatch.leaf_callee_exec,
                         MJ_CALL_PATCH_LEAF_PURE);
    x64_test_rr(&c->a, RAX, RAX);
    x64_jcc(&c->a, CC_E, leaf_bail_lbl);
    /* Pure-leaf callee xdup'd RAX if it is a counted heap object (its refcnt
     * was >= 1 before the call, so >= 2 now).  Undo that xdup so our own
     * refcount-free leaf body stays strictly borrowed with exact parity. */
    if (c->owned_mask_label < 0) {
        c->owned_mask_label = _PyJitAsm_Label(&c->a);
    }
    x64_test_r64_rip_label(&c->a, RAX, c->owned_mask_label);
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
        x64_jmp(&c->a, tgt_lbl);
    }
}

void
_PyMethodTarget_EmitLeafEpilogues(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                  uint32_t saved_mask, int npushes,
                                  uint32_t frame_size, int leaf_ret_lbl,
                                  int leaf_bail_lbl, int leaf_bail_early_lbl)
{
    _PyJitAsm_Bind(&c->a, leaf_ret_lbl);
    if (!m->leaf_is_recursive) {
        emit_leaf_xdup_rax(c);
    }
    emit_leaf_epilogue_regs(c, saved_mask, npushes, frame_size);
    x64_ret(&c->a);
    emit_leaf_epilogue_cfi_restore(c, frame_size, npushes);

    _PyJitAsm_Bind(&c->a, leaf_bail_lbl);
    x64_xor_rr32(&c->a, RAX, RAX);
    emit_leaf_epilogue_regs(c, saved_mask, npushes, frame_size);
    x64_ret(&c->a);
    emit_leaf_epilogue_cfi_restore(c, frame_size, npushes);

    /* Restore CIE initial rule after leaf_entry body. */
    x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);

    if (!m->leaf_is_recursive) {
        _PyJitAsm_Bind(&c->a, leaf_bail_early_lbl);
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_ret(&c->a);
    }
}

static void
emit_leaf_call_terminator(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                          const MJBlock *b, MJTrampolines *tramps,
                          int32_t next_bid)
{
    int fb_lbl = m->blocks[b->u.dispatch.leaf_fb_bid].label;
    emit_leaf_load_fn_and_args(c, m, b, 1);
    if (tramps->leaf_fb_ret0_lbl < 0) {
        tramps->leaf_fb_ret0_lbl = _PyJitAsm_Label(&c->a);
    }
    uint32_t call_off = c->a.len;
    x64_call_rel32_label(&c->a, tramps->leaf_fb_ret0_lbl);
    mj_record_call_patch(c, tramps, call_off, tramps->leaf_fb_ret0_lbl,
                         (_PyCodeExec *)b->u.dispatch.leaf_callee_exec,
                         MJ_CALL_PATCH_LEAF);
    x64_test_rr(&c->a, RAX, RAX);
    x64_jcc(&c->a, CC_E, fb_lbl);
    if (b->u.dispatch.leaf_direct_ret) {
        x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
                  (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                            8u * (uint32_t)b->u.dispatch.dst_slot),
                  8);
    }
    else {
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl0, gpr_loc(RAX),
                                     _PyTRACE_GPR, 8, 0, 0);
    }
    if (b->u.dispatch.ret1_bid != next_bid) {
        x64_jmp(&c->a, m->blocks[b->u.dispatch.ret1_bid].label);
    }
}

static void
emit_fast_call_terminator(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                          const MJBlock *b, MJTrampolines *tramps,
                          int32_t next_bid)
{
    static_assert(sizeof(((_PyInterpreterFrame *)0)->depth) == 4,
                  "fast_call depth guard assumes 4-byte depth");
    static_assert(sizeof(((_PyInterpreterFrame *)0)->return_slot) == 2,
                  "fast_call return_slot store assumes 2-byte return_slot");
    if (tramps->nfast_stubs == tramps->fast_stubs_cap) {
        uint32_t want = tramps->fast_stubs_cap ? tramps->fast_stubs_cap * 2 : 8;
        MJFastCallStub *more = _PyJitZone_Grow(
            c->a.zone, tramps->fast_stubs,
            (size_t)tramps->fast_stubs_cap * sizeof(MJFastCallStub),
            (size_t)want * sizeof(MJFastCallStub));
        if (more == NULL) {
            _PyJitAsm_Error(&c->a, "out of memory");
            return;
        }
        tramps->fast_stubs = more;
        tramps->fast_stubs_cap = want;
    }
    int has_tail_t2 = b->u.dispatch.tail_tuple2 &&
                      b->u.dispatch.tail_t2_bid >= 0 && m->has_fast_tuple2;
    int has_u2 = !has_tail_t2 && b->u.dispatch.has_unpack2 &&
                 b->u.dispatch.ret2_bid >= 0;
    _PyCodeExec *direct_callee = b->u.dispatch.direct_callee;
    int fallback_lbl = _PyJitAsm_Label(&c->a);
    int bail_lbl = _PyJitAsm_Label(&c->a);
    int try_fast1_lbl = (has_u2 || has_tail_t2) ? _PyJitAsm_Label(&c->a) : -1;
    if (direct_callee != NULL) {
        if (tramps->fast1_fb_ret0_lbl < 0) {
            tramps->fast1_fb_ret0_lbl = _PyJitAsm_Label(&c->a);
        }
        if ((has_u2 || has_tail_t2) && tramps->fast2_fb_ret0_lbl < 0) {
            tramps->fast2_fb_ret0_lbl = _PyJitAsm_Label(&c->a);
        }
    }
    int reload_lbl = (!has_tail_t2 && m->npinned_locals > 0)
        ? _PyJitAsm_Label(&c->a) : -1;
    int reload_back_lbl = (reload_lbl >= 0) ? _PyJitAsm_Label(&c->a) : -1;
    int box_t2_lbl = (has_tail_t2 || has_u2) ? _PyJitAsm_Label(&c->a) : -1;
    tramps->fast_stubs[tramps->nfast_stubs++] = (MJFastCallStub){
        .fallback_lbl = fallback_lbl,
        .bail_lbl = bail_lbl,
        .try_fast1_lbl = try_fast1_lbl,
        .reload_lbl = reload_lbl,
        .reload_back_lbl = reload_back_lbl,
        .box_t2_lbl = box_t2_lbl,
        .direct_callee = direct_callee,
        .ret_w = b->u.dispatch.ret_w,
        .dst_slot = b->u.dispatch.dst_slot,
        .direct_ret1 = b->u.dispatch.direct_ret1,
        .ret1_bid = b->u.dispatch.ret1_bid,
        .ret_tpl0 = b->u.dispatch.ret_tpl0,
    };
    tramps->used |= MJ_TRAMP_DISPATCH | MJ_TRAMP_FAST_BAIL |
                    MJ_TRAMP_FAST_DRAIN | MJ_TRAMP_INTERPRET;
    if (box_t2_lbl >= 0) {
        tramps->used |= MJ_TRAMP_RAISE_WORD;
    }

    if (direct_callee != NULL) {
        _PyTraceTarget_Move(c, gpr_loc(RDI), c->cur[b->u.dispatch.frame], _PyTRACE_GPR);
    }
    else if (b->u.dispatch.pc != _PyJIT_NO_REF) {
        _PyJitLoc lf = c->cur[b->u.dispatch.frame];
        _PyJitLoc lp = c->cur[b->u.dispatch.pc];
        if (lp.where == _PyJIT_LOC_GPR && lp.reg == RDI) {
            _PyTraceTarget_Move(c, gpr_loc(R10), lp, _PyTRACE_GPR);
            _PyTraceTarget_Move(c, gpr_loc(RDI), lf, _PyTRACE_GPR);
        }
        else {
            _PyTraceTarget_Move(c, gpr_loc(RDI), lf, _PyTRACE_GPR);
            _PyTraceTarget_Move(c, gpr_loc(R10), lp, _PyTRACE_GPR);
        }
    }
    else {
        _PyTraceTarget_Move(c, gpr_loc(RDI), c->cur[b->u.dispatch.frame], _PyTRACE_GPR);
        x64_load(&c->a, R10, RDI, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    }
    x64_load(&c->a, RAX, RDI, NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, depth), 4, 0);
    x64_cmp_r_imm(&c->a, RAX, 4, MJ_FAST_CALL_MAX_DEPTH);
    x64_jcc(&c->a, CC_AE, fallback_lbl);
#ifdef Py_DEBUG
    x64_test_mem8_imm(&c->a, RDI, (int32_t)offsetof(_PyInterpreterFrame, flags),
                      _PyFRAME_F_LLTRACE);
    x64_jcc(&c->a, CC_NE, fallback_lbl);
#endif

    int32_t t2_disp = (int32_t)offsetof(_PyCodeExec, jit_fast_entry_tuple2) -
                      (int32_t)sizeof(_PyCodeExec);
    if (has_tail_t2) {
        x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 2);
        x64_jcc(&c->a, CC_NE, try_fast1_lbl);
        if (direct_callee != NULL) {
            uint32_t call_off = c->a.len;
            x64_call_rel32_label(&c->a, tramps->fast2_fb_ret0_lbl);
            mj_record_call_patch(c, tramps, call_off, tramps->fast2_fb_ret0_lbl,
                                 direct_callee, MJ_CALL_PATCH_FAST2);
        }
        else {
            x64_load(&c->a, R11, R10, NO_INDEX, 1, t2_disp, 8, 0);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, try_fast1_lbl);
            x64_call_r64(&c->a, R11);
        }
        x64_test_rr(&c->a, RAX, RAX);
        x64_jcc(&c->a, CC_E, bail_lbl);
        x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_cmp_mem64_imm8(&c->a, R10, t2_disp, 0);
        x64_jcc(&c->a, CC_E, box_t2_lbl);
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl0, gpr_loc(RAX),
                                     _PyTRACE_GPR, 8, 0, 0);
        _PyMethodTarget_StoreTplSlot(c, b->u.dispatch.ret_tpl1, gpr_loc(RDX),
                                     _PyTRACE_GPR, 8, 0, 0);
        if (b->u.dispatch.tail_t2_bid != next_bid) {
            x64_jmp(&c->a, m->blocks[b->u.dispatch.tail_t2_bid].label);
        }
    }
    else if (has_u2) {
        if (direct_callee != NULL) {
            uint32_t call_off = c->a.len;
            x64_call_rel32_label(&c->a, tramps->fast2_fb_ret0_lbl);
            mj_record_call_patch(c, tramps, call_off, tramps->fast2_fb_ret0_lbl,
                                 direct_callee, MJ_CALL_PATCH_FAST2);
        }
        else {
            x64_load(&c->a, R11, R10, NO_INDEX, 1, t2_disp, 8, 0);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, try_fast1_lbl);
            x64_call_r64(&c->a, R11);
        }
        x64_test_rr(&c->a, RAX, RAX);
        x64_jcc(&c->a, CC_E, bail_lbl);
        emit_fast_call_post_ret_raw(c, m, tramps, reload_lbl, reload_back_lbl,
                                    1, b->u.dispatch.direct_ret2,
                                    b->u.dispatch.unpack_slot0,
                                    b->u.dispatch.unpack_slot1,
                                    b->u.dispatch.after_unpack_w,
                                    b->u.dispatch.ret_tpl0,
                                    b->u.dispatch.ret_tpl1,
                                    b->u.dispatch.ret2_bid, next_bid);
    }
    else {
        if (direct_callee != NULL) {
            uint32_t call_off = c->a.len;
            x64_call_rel32_label(&c->a, tramps->fast1_fb_ret0_lbl);
            mj_record_call_patch(c, tramps, call_off, tramps->fast1_fb_ret0_lbl,
                                 direct_callee, MJ_CALL_PATCH_FAST1);
        }
        else {
            int32_t fe_disp = (int32_t)offsetof(_PyCodeExec, jit_fast_entry) -
                              (int32_t)sizeof(_PyCodeExec);
            x64_load(&c->a, R11, R10, NO_INDEX, 1, fe_disp, 8, 0);
            x64_test_rr(&c->a, R11, R11);
            x64_jcc(&c->a, CC_E, fallback_lbl);
            x64_call_r64(&c->a, R11);
        }
        x64_test_rr(&c->a, RAX, RAX);
        x64_jcc(&c->a, CC_E, bail_lbl);
        emit_fast_call_post_ret_raw(c, m, tramps, reload_lbl, reload_back_lbl,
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
    uint32_t drain_out = _PyJitCodegen_SigOutBytes(&DRAIN_SIG);
    assert(drain_out != UINT32_MAX);
    uint32_t save_bytes = preserve_ret ? 16u : 0u;
    uint32_t rem = cfa_on_call & 15u;
    uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(rem + drain_out + save_bytes, 16) - rem;

    _PyJitAsm_Bind(&c->a, label);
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
                           &DRAIN_SIG, &arg, NULL, &layout) < 0) {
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

/* ---- Target-specific block terminators --------------------------------- */

void
_PyMethodTarget_EmitTerminator(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                               const MJBlock *b, MJTrampolines *tramps,
                               int32_t next_bid, int inline_hot_dispatch,
                               MJSiteEmit *site_emits, uint8_t cur_dirty)
{
    switch (b->term) {
        case MJ_TERM_JUMP_WARM: {
            MJSiteEmit *se = &site_emits[b->u.jump_warm.site_idx];
            se->word = b->u.jump_warm.word;
            se->target = b->u.jump_warm.target;
            se->target_bid = b->succ[0];
            se->wb_flush = cur_dirty;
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
            _PyTraceSlot *slot = m->unit->sites[b->u.jump_warm.site_idx].slot;
            x64_mov_imm(&c->a, R11, (int64_t)(uintptr_t)slot);
            x64_dec_mem32(&c->a, R11, 0);
            x64_jcc(&c->a, CC_E, se->hot_lbl);
            /* 4. Loop backedge jump (bypass preheader entry counter) */
            uint8_t fl_back = (uint8_t)(cur_dirty & ~m->blocks[b->succ[0]].wb_mask);
            if (fl_back != 0) {
                _PyMethodTarget_FlushPinnedLocals(c, m, fl_back);
            }
            const MJBlock *hdr = &m->blocks[b->succ[0]];
            int target_lbl = (hdr->loop_body_label >= 0)
                ? hdr->loop_body_label : hdr->label;
            if (b->succ[0] != next_bid || hdr->loop_body_label >= 0) {
                x64_jmp(&c->a, target_lbl);
            }
            break;
        }
        case MJ_TERM_TAKE_ARGS: {
            _PyTraceCallArg args[6] = {
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_VALUE, c->loc[b->u.take_args.child], 0},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)&m->words[b->u.take_args.word]},
                {_PyTRACE_SRC_VALUE, c->loc[b->u.take_args.dst_off], 0},
                {_PyTRACE_SRC_VALUE, c->loc[b->u.take_args.first], 0},
                {_PyTRACE_SRC_VALUE, c->loc[b->u.take_args.count], 0},
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_TakeCallArgs,
                                       &TAKE_ARGS_SIG, args, NULL, &layout);
            if (b->succ[0] != next_bid) {
                x64_jmp(&c->a, m->blocks[b->succ[0]].label);
            }
            break;
        }
        case MJ_TERM_SPEND_ARGS: {
            _PyTraceCallArg args[3] = {
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)&m->words[b->u.spend_args.word]},
                {_PyTRACE_SRC_IMM, {0}, b->u.spend_args.kept_slot},
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_SpendArgs,
                                       &SPEND_ARGS_SIG, args, NULL, &layout);
            _PyMethodTarget_ReloadPinnedLocalsIfDisturbed(c, m, tramps, b->is_cold);
            if (b->succ[0] != next_bid) {
                x64_jmp(&c->a, m->blocks[b->succ[0]].label);
            }
            break;
        }
        case MJ_TERM_ALLOC_INIT: {
            _PyTraceCallArg args[4] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_VALUE, c->loc[b->u.alloc_init.cls], 0},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)(uintptr_t)&m->words[b->u.alloc_init.word]},
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_AllocInit,
                                       &ALLOC_INIT_SIG, args, NULL, &layout);
            _PyMethodTarget_ReloadPinnedLocalsIfDisturbed(c, m, tramps, b->is_cold);
            x64_test_rr(&c->a, RAX, RAX);
            x64_jcc(&c->a, CC_E, m->blocks[b->succ[1]].label);
            _PyMethodTarget_StoreTplSlot(c, b->u.alloc_init.result_slot, gpr_loc(RAX),
                                         _PyTRACE_GPR, 8, 0, 0);
            if (b->succ[0] != next_bid) {
                x64_jmp(&c->a, m->blocks[b->succ[0]].label);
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
            uint64_t packed_resume =
                ((uint64_t)md->resume_cw) |
                ((uint64_t)md->raise_entry << 32);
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
                                       &MATERIALIZE_SIG, args, NULL, &layout);
            /* RAX = materialized child frame. Tail-jump to ProcessError / Miss / Interpret. */
            if (m->has_fast_entry) {
                x64_cmp_mem8_imm(&c->a, RSP, (int32_t)m->fast_mode_off, 0);
                uint32_t tail = x64_jcc_short_fwd(&c->a, CC_E);
                MJFastBailKind bk = (md->flags & MJ_MAT_F_RAISE)
                    ? MJ_BAIL_RAISE
                    : ((md->flags & MJ_MAT_F_MISS)
                       ? MJ_BAIL_MISS : MJ_BAIL_INTERPRET);
                emit_fast_bail_ret(c, tramps, bk);
                x64_patch_short_fwd(&c->a, tail);
            }
            x64_mov_rr(&c->a, TAIL_ARG(1), RAX);
            x64_mov_rr(&c->a, TAIL_ARG(0), MJ_PIN_TSTATE);
            x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                     (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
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
#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS)
            if (!b->is_cold && !m->has_fast_entry) {
                static_assert(sizeof(((_PyInterpreterFrame *)0)->owner) == 1,
                              "inline gen_suspend assumes 1-byte owner");
                static_assert(sizeof(((_PyInterpreterFrame *)0)->return_slot) == 2,
                              "inline gen_suspend assumes 2-byte return_slot");
                static_assert(sizeof(((PyGenObject *)0)->gi_frame_state) == 1,
                              "inline gen_suspend assumes 1-byte gi_frame_state");
                static_assert(sizeof(((PyGenObject *)0)->gi_running_async) == 1,
                              "inline gen_suspend assumes 1-byte drain pinned flag");
                static_assert(sizeof(((_PyThreadStateImpl *)0)->generator_return_kind) == 4,
                              "inline gen_suspend assumes 4-byte generator_return_kind");
                static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                              "inline gen_suspend assumes 4-byte ob_refcnt");
                static_assert(_PyCode_OBSERVED_MARK == ((uintptr_t)1 << 63),
                              "inline gen_suspend assumes OBSERVED_MARK is bit 63");

                int32_t gen_off = (int32_t)offsetof(PyGenObject, gi_iframe);
                int32_t frame_state_disp =
                    (int32_t)offsetof(PyGenObject, gi_frame_state) - gen_off;
                int32_t exc_prev_disp =
                    (int32_t)offsetof(PyGenObject, gi_exc_state.previous_item) - gen_off;
                int32_t drain_pinned_disp =
                    (int32_t)_PyGen_DRAIN_PINNED_OFFSET - gen_off;
                int64_t next_pc = (int64_t)(uintptr_t)&m->words[b->u.gen_suspend.word + 1];
                uint32_t packed = (uint32_t)b->u.gen_suspend.resume_slot |
                                  ((uint32_t)b->u.gen_suspend.state << 16);

                _PyTraceTarget_Move(c, gpr_loc(RAX), c->loc[b->u.gen_suspend.value],
                                    _PyTRACE_GPR);

                int cold_lbl = _PyJitAsm_Label(&c->a);
                int not_thread_lbl = _PyJitAsm_Label(&c->a);
                int py_consumer_lbl = _PyJitAsm_Label(&c->a);
                int interp_lbl = _PyJitAsm_Label(&c->a);
#ifndef WITH_DTRACE
                int gen_nonpinned_lbl = _PyJitAsm_Label(&c->a);
#endif

                /* Guard: tstate->last_profiled_frame != frame */
                x64_cmp_r_mem(&c->a, MJ_PIN_FRAME, MJ_PIN_TSTATE,
                              (int32_t)offsetof(PyThreadState, last_profiled_frame));
                x64_jcc(&c->a, CC_E, cold_lbl);

                /* R10 = consumer = frame->previous */
                x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, previous), 8, 0);
                x64_cmp_mem8_imm(&c->a, R10,
                                 (int32_t)offsetof(_PyInterpreterFrame, owner),
                                 FRAME_OWNED_BY_THREAD);
                x64_jcc(&c->a, CC_NE, not_thread_lbl);

                /* Fast path 1: Python consumer (FRAME_OWNED_BY_THREAD or
                 * non-delegating FRAME_OWNED_BY_GENERATOR). */
                _PyJitAsm_Bind(&c->a, py_consumer_lbl);
                x64_load(&c->a, RCX, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2, 0);
                x64_load(&c->a, R11, R10, RCX, 8,
                         (int32_t)offsetof(_PyInterpreterFrame, slots), 8, 0);
                x64_test_rr(&c->a, R11, R11);
                uint32_t no_disp = x64_jcc_short_fwd(&c->a, CC_E);
                if (c->owned_mask_label < 0) {
                    c->owned_mask_label = _PyJitAsm_Label(&c->a);
                }
                x64_test_r64_rip_label(&c->a, R11, c->owned_mask_label);
                uint32_t uncounted_disp = x64_jcc_short_fwd(&c->a, CC_NE);
                x64_load(&c->a, RDX, R11, NO_INDEX, 1,
                         (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
                x64_cmp_imm(&c->a, RDX, 1);
                x64_jcc(&c->a, CC_LE, cold_lbl);
                x64_dec_mem(&c->a, R11, (int32_t)offsetof(PyObject, ob_refcnt), 4);
#ifdef Py_REF_DEBUG
                x64_load(&c->a, RDX, MJ_PIN_TSTATE, NO_INDEX, 1,
                         (int32_t)offsetof(PyThreadState, interp), 8, 0);
                x64_dec_mem64(&c->a, RDX,
                              (int32_t)offsetof(PyInterpreterState, object_state.reftotal));
#endif
                x64_patch_short_fwd(&c->a, uncounted_disp);
                x64_patch_short_fwd(&c->a, no_disp);

                /* Commit Python consumer delivery & generator suspension. */
                x64_store(&c->a, RAX, R10, RCX, 8,
                          (int32_t)offsetof(_PyInterpreterFrame, slots), 8);
                x64_mov_imm(&c->a, R11, next_pc);
                x64_store(&c->a, R11, MJ_PIN_FRAME, NO_INDEX, 1,
                          (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
                x64_store_imm32(&c->a, (int32_t)b->u.gen_suspend.resume_slot,
                                MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
                x64_load(&c->a, R11, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8, 0);
                x64_store(&c->a, R11, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, exc_info), 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8);
                x64_store(&c->a, R10, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, current_frame), 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, previous), 8);
                x64_store_imm32(&c->a, (int32_t)(int8_t)b->u.gen_suspend.state,
                                MJ_PIN_FRAME, NO_INDEX, 1, frame_state_disp, 1);

                x64_mov_rr(&c->a, TAIL_ARG(1), R10);
                x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
                if (inline_hot_dispatch) {
                    emit_dispatch_body(c, m, 0, 0, 0, tramps);
                }
                else {
                    tramps->used |= MJ_TRAMP_DISPATCH;
                    x64_jmp(&c->a, tramps->tramp_dispatch);
                }

                /* Non-thread consumer: INTERPRETER (direct C return) or
                 * GENERATOR (pinned-chain C drain or non-delegating). */
                _PyJitAsm_Bind(&c->a, not_thread_lbl);
                x64_cmp_mem8_imm(&c->a, R10,
                                 (int32_t)offsetof(_PyInterpreterFrame, owner),
                                 FRAME_OWNED_BY_INTERPRETER);
                x64_jcc(&c->a, CC_E, interp_lbl);
                x64_cmp_mem8_imm(&c->a, R10,
                                 (int32_t)offsetof(_PyInterpreterFrame, owner),
                                 FRAME_OWNED_BY_GENERATOR);
                x64_jcc(&c->a, CC_NE, cold_lbl);

#ifndef WITH_DTRACE
                /* Fast path 2: Pinned-chain C drain (depth-1 yield from under
                 * _PyGen_DrainToList). Keeps consumer linked & FRAME_EXECUTING,
                 * suspends only this leaf frame, writes activation.gen_dying =
                 * frame, and returns yielded PyValue directly in RAX! */
                x64_cmp_mem8_imm(&c->a, R10, drain_pinned_disp, 0);
                x64_jcc(&c->a, CC_E, gen_nonpinned_lbl);
                x64_load(&c->a, R11, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, previous), 8, 0);
                x64_cmp_mem8_imm(&c->a, R11,
                                 (int32_t)offsetof(_PyInterpreterFrame, owner),
                                 FRAME_OWNED_BY_INTERPRETER);
                x64_jcc(&c->a, CC_NE, cold_lbl);
                x64_load(&c->a, RDX, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
                x64_load(&c->a, RCX, RDX, NO_INDEX, 1, 0, 8, 0);
                x64_and_imm32(&c->a, RCX, IR_HANDLER_MASK);
                x64_cmp_imm(&c->a, RCX, ROP_HANDLER_YieldFrom_Delegated);
                x64_jcc(&c->a, CC_NE, py_consumer_lbl);
                x64_load(&c->a, RDX, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, f_executable), 8, 0);
                x64_load(&c->a, RDX, RDX, NO_INDEX, 1,
                         (int32_t)offsetof(PyCodeObject, _co_instrumentation_version), 8, 0);
                x64_test_rr(&c->a, RDX, RDX);
                x64_jcc(&c->a, CC_S, cold_lbl);
#ifdef Py_DEBUG
                x64_test_mem8_imm(&c->a, R10,
                                  (int32_t)offsetof(_PyInterpreterFrame, flags),
                                  _PyFRAME_F_LLTRACE);
                x64_jcc(&c->a, CC_NE, cold_lbl);
#endif
                x64_mov_imm(&c->a, RDX, next_pc);
                x64_store(&c->a, RDX, MJ_PIN_FRAME, NO_INDEX, 1,
                          (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
                x64_store_imm32(&c->a, (int32_t)b->u.gen_suspend.resume_slot,
                                MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
                x64_load(&c->a, RDX, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8, 0);
                x64_store(&c->a, RDX, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, exc_info), 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8);
                x64_store(&c->a, R10, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, current_frame), 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, previous), 8);
                x64_store_imm32(&c->a, (int32_t)(int8_t)b->u.gen_suspend.state,
                                MJ_PIN_FRAME, NO_INDEX, 1, frame_state_disp, 1);
                /* R11 = &activation.entry.frame: publish pinned suspended leaf
                 * in unused entry.frame.slots[0] (return_slot is 1). */
                x64_store(&c->a, MJ_PIN_FRAME, R11, NO_INDEX, 1,
                          (int32_t)offsetof(_PyInterpreterFrame, slots), 8);
                x64_store_imm32(&c->a, GENERATOR_YIELD, MJ_PIN_TSTATE, NO_INDEX, 1,
                                (int32_t)offsetof(_PyThreadStateImpl, generator_return_kind), 4);
                emit_mj_epilogue(c, m);
                x64_ret(&c->a);
                emit_mj_epilogue_cfi_restore(c);

                _PyJitAsm_Bind(&c->a, gen_nonpinned_lbl);
#endif
                /* Non-pinned generator consumer: if delegating (YieldFrom.Delegated),
                 * fall back to _PyMethodJit_SuspendGenerator for _PyRop_SuspendChain;
                 * otherwise (e.g. `for x in sub():` inside a generator), use fast path 1. */
                x64_load(&c->a, RDX, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
                x64_load(&c->a, RCX, RDX, NO_INDEX, 1, 0, 8, 0);
                x64_and_imm32(&c->a, RCX, IR_HANDLER_MASK);
                x64_cmp_imm(&c->a, RCX, ROP_HANDLER_YieldFrom_Delegated);
                x64_jcc(&c->a, CC_E, cold_lbl);
                x64_jmp(&c->a, py_consumer_lbl);

                /* Fast path 3: Direct C consumer (FRAME_OWNED_BY_INTERPRETER).
                 * Suspend frame, pop entry->frame, and return RAX directly! */
                _PyJitAsm_Bind(&c->a, interp_lbl);
                x64_mov_imm(&c->a, RDX, next_pc);
                x64_store(&c->a, RDX, MJ_PIN_FRAME, NO_INDEX, 1,
                          (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
                x64_store_imm32(&c->a, (int32_t)b->u.gen_suspend.resume_slot,
                                MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
                x64_load(&c->a, RDX, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8, 0);
                x64_store(&c->a, RDX, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, exc_info), 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8);
                x64_load(&c->a, RDX, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, previous), 8, 0);
                x64_store(&c->a, RDX, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, current_frame), 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, previous), 8);
                x64_store_imm32(&c->a, (int32_t)(int8_t)b->u.gen_suspend.state,
                                MJ_PIN_FRAME, NO_INDEX, 1, frame_state_disp, 1);
                x64_store_imm32(&c->a, GENERATOR_YIELD, MJ_PIN_TSTATE, NO_INDEX, 1,
                                (int32_t)offsetof(_PyThreadStateImpl, generator_return_kind), 4);
                emit_mj_epilogue(c, m);
                x64_ret(&c->a);
                emit_mj_epilogue_cfi_restore(c);

                /* Cold fallback: call _PyMethodJit_SuspendGenerator(tstate, frame,
                 * next_pc, RAX, packed). */
                _PyJitAsm_Bind(&c->a, cold_lbl);
                _PyTraceCallArg cold_args[5] = {
                    value_arg(gpr_loc(MJ_PIN_TSTATE)),
                    value_arg(gpr_loc(MJ_PIN_FRAME)),
                    {_PyTRACE_SRC_IMM, {0}, next_pc},
                    value_arg(gpr_loc(RAX)),
                    {_PyTRACE_SRC_IMM, {0}, (int64_t)packed},
                };
                _PyTraceCallLayout cold_layout;
                (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_SuspendGenerator,
                                         &GEN_SUSPEND_SIG, cold_args, NULL, &cold_layout);
                x64_mov_rr(&c->a, TAIL_ARG(1), RAX);
                x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
                tramps->used |= MJ_TRAMP_DISPATCH;
                x64_jmp(&c->a, tramps->tramp_dispatch);
                break;
            }
#endif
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
                                       &GEN_SUSPEND_SIG, args, NULL, &layout);
            /* RAX = resumed consumer frame; jump directly to consumer->return_pc. */
            x64_mov_rr(&c->a, TAIL_ARG(1), RAX);
            x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                     (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
            if (!b->is_cold && inline_hot_dispatch) {
                emit_dispatch_body(c, m, 0, 0, 0, tramps);
            }
            else {
                tramps->used |= MJ_TRAMP_DISPATCH;
                x64_jmp(&c->a, tramps->tramp_dispatch);
            }
            break;
        }
        case MJ_TERM_GEN_RETURN: {
#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS)
            if (!b->is_cold && !m->has_fast_entry &&
                b->u.gen_return.is_empty && m->exec->nfixed <= 16) {
                static_assert(sizeof(_PyInstr) == 8,
                              "inline gen_return assumes 8-byte _PyInstr");
                static_assert(sizeof(((PyGenObject *)0)->gi_frame_state) == 1,
                              "inline gen_return assumes 1-byte gi_frame_state");
                static_assert(sizeof(((_PyInterpreterFrame *)0)->flags) == 1,
                              "inline gen_return assumes 1-byte flags");
                static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                              "inline gen_return assumes 4-byte ob_refcnt");
                static_assert(sizeof(((_PyThreadStateImpl *)0)->generator_return_kind) == 4,
                              "inline gen_return assumes 4-byte generator_return_kind");
                static_assert(_PyCode_OBSERVED_MARK == ((uintptr_t)1 << 63),
                              "inline gen_return assumes OBSERVED_MARK is bit 63");

                int32_t gen_off = (int32_t)offsetof(PyGenObject, gi_iframe);
                int32_t frame_state_disp =
                    (int32_t)offsetof(PyGenObject, gi_frame_state) - gen_off;
                int32_t exc_prev_disp =
                    (int32_t)offsetof(PyGenObject, gi_exc_state.previous_item) - gen_off;
                int32_t exc_val_disp =
                    (int32_t)offsetof(PyGenObject, gi_exc_state.exc_value) - gen_off;

                _PyTraceTarget_Move(c, gpr_loc(RAX), c->loc[b->u.gen_return.value],
                                    _PyTRACE_GPR);

                int cold_lbl = _PyJitAsm_Label(&c->a);
                int clear_lbl = _PyJitAsm_Label(&c->a);
                int check_foriter_lbl = _PyJitAsm_Label(&c->a);
                int check_rcv_lbl = _PyJitAsm_Label(&c->a);
                int py_complete_lbl = _PyJitAsm_Label(&c->a);
                int foriter_commit_lbl = _PyJitAsm_Label(&c->a);
                int finish_py_lbl = _PyJitAsm_Label(&c->a);
                int close_gen_call_lbl = _PyJitAsm_Label(&c->a);
                int err_lbl = _PyJitAsm_Label(&c->a);

                /* Phase 1: check dying preconditions (read-only). */
                x64_cmp_mem64_imm8(&c->a, MJ_PIN_FRAME,
                                   (int32_t)offsetof(_PyInterpreterFrame, frame_obj), 0);
                x64_jcc(&c->a, CC_NE, cold_lbl);
                x64_test_mem8_imm(&c->a, MJ_PIN_FRAME,
                                  (int32_t)offsetof(_PyInterpreterFrame, flags),
                                  _PyFRAME_F_COLD);
                x64_jcc(&c->a, CC_NE, cold_lbl);
                x64_cmp_mem64_imm8(&c->a, MJ_PIN_FRAME, exc_val_disp, 0);
                x64_jcc(&c->a, CC_NE, cold_lbl);
                x64_cmp_r_mem(&c->a, MJ_PIN_FRAME, MJ_PIN_TSTATE,
                              (int32_t)offsetof(PyThreadState, last_profiled_frame));
                x64_jcc(&c->a, CC_E, cold_lbl);

                /* Classify consumer (R10 = dying->previous):
                 *   EDI = 0 -> FRAME_OWNED_BY_INTERPRETER
                 *   EDI = 1 -> Send.Gen
                 *   EDI = 2 -> ForIter.Gen (with uncounted return value) */
                x64_load(&c->a, R10, MJ_PIN_FRAME, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, previous), 8, 0);
                x64_cmp_mem8_imm(&c->a, R10,
                                 (int32_t)offsetof(_PyInterpreterFrame, owner),
                                 FRAME_OWNED_BY_INTERPRETER);
                uint32_t not_interp = x64_jcc_short_fwd(&c->a, CC_NE);
                x64_xor_rr32(&c->a, RDI, RDI);
                x64_jmp(&c->a, clear_lbl);
                x64_patch_short_fwd(&c->a, not_interp);

                /* Check consumer code unobserved. */
                x64_load(&c->a, RCX, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, f_executable), 8, 0);
                x64_load(&c->a, RCX, RCX, NO_INDEX, 1,
                         (int32_t)offsetof(PyCodeObject, _co_instrumentation_version), 8, 0);
                x64_test_rr(&c->a, RCX, RCX);
                x64_jcc(&c->a, CC_S, cold_lbl);

                /* R9 = site = consumer->instr_ptr; RDX = word = *site */
                x64_load(&c->a, R9, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8, 0);
                x64_load(&c->a, RDX, R9, NO_INDEX, 1, 0, 8, 0);
                x64_mov_rr(&c->a, RCX, RDX);
                x64_and_imm32(&c->a, RCX, IR_HANDLER_MASK);
                x64_cmp_imm(&c->a, RCX, ROP_HANDLER_Send_Gen);
                x64_jcc(&c->a, CC_NE, check_foriter_lbl);
                x64_mov_imm(&c->a, RDI, 1);
                x64_jmp(&c->a, check_rcv_lbl);

                _PyJitAsm_Bind(&c->a, check_foriter_lbl);
                x64_cmp_imm(&c->a, RCX, ROP_HANDLER_ForIter_Gen);
                x64_jcc(&c->a, CC_NE, cold_lbl);
                /* ForIter discards return value; fast path requires uncounted
                 * value (None / inline / immortal). */
                if (c->owned_mask_label < 0) {
                    c->owned_mask_label = _PyJitAsm_Label(&c->a);
                }
                x64_test_r64_rip_label(&c->a, RAX, c->owned_mask_label);
                x64_jcc(&c->a, CC_E, cold_lbl);
                x64_mov_imm(&c->a, RDI, 2);

                /* Verify consumer->slots[IR_B(word)] == gen and cursor == 0. */
                _PyJitAsm_Bind(&c->a, check_rcv_lbl);
                x64_mov_rr(&c->a, R8, RDX);
                x64_shr_imm(&c->a, R8, 28);
                x64_and_imm32(&c->a, R8, IR_FIELD_MAX);
                x64_lea(&c->a, RSI, MJ_PIN_FRAME, NO_INDEX, 1, -gen_off);
                x64_load(&c->a, RCX, R10, R8, 8,
                         (int32_t)offsetof(_PyInterpreterFrame, slots), 8, 0);
                x64_cmp_rr(&c->a, RCX, RSI);
                x64_jcc(&c->a, CC_NE, cold_lbl);
                x64_load(&c->a, RCX, R10, R8, 8,
                         (int32_t)offsetof(_PyInterpreterFrame, slots) + 8, 8, 0);
                x64_test_rr(&c->a, RCX, RCX);
                x64_jcc(&c->a, CC_NE, cold_lbl);

                /* Phase 2: One-pass inline clear of dying->slots[0..nfixed)
                 * and dying->f_funcobj. Only decrements refcnt > 1 and zeroes
                 * each cleared slot immediately, so any bail to cold_lbl leaves
                 * dying in a valid FRAME_EXECUTING state for _PyMethodJit_GenReturn.
                 * Preserves RAX, RDI, R8, R9, R10, RDX, MJ_PIN_TSTATE, MJ_PIN_FRAME. */
                _PyJitAsm_Bind(&c->a, clear_lbl);
                uint32_t nfixed = m->exec->nfixed;
                uint32_t cfirst = m->exec->const_first;
                uint32_t cend = cfirst + m->exec->nconst;
                for (uint32_t s = 0; s < nfixed; s++) {
                    int32_t sdisp = (int32_t)(offsetof(_PyInterpreterFrame, slots) + 8u * s);
                    if (s >= cfirst && s < cend) {
                        x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1, sdisp, 8);
                        continue;
                    }
                    x64_load(&c->a, RCX, MJ_PIN_FRAME, NO_INDEX, 1, sdisp, 8, 0);
                    x64_test_rr(&c->a, RCX, RCX);
                    uint32_t sk_null = x64_jcc_short_fwd(&c->a, CC_E);
                    if (c->owned_mask_label < 0) {
                        c->owned_mask_label = _PyJitAsm_Label(&c->a);
                    }
                    x64_test_r64_rip_label(&c->a, RCX, c->owned_mask_label);
                    uint32_t sk_unc = x64_jcc_short_fwd(&c->a, CC_NE);
                    x64_load(&c->a, RSI, RCX, NO_INDEX, 1,
                             (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
                    x64_cmp_imm(&c->a, RSI, 1);
                    x64_jcc(&c->a, CC_LE, cold_lbl);
                    x64_dec_mem(&c->a, RCX, (int32_t)offsetof(PyObject, ob_refcnt), 4);
#ifdef Py_REF_DEBUG
                    x64_load(&c->a, RSI, MJ_PIN_TSTATE, NO_INDEX, 1,
                             (int32_t)offsetof(PyThreadState, interp), 8, 0);
                    x64_dec_mem64(&c->a, RSI,
                                  (int32_t)offsetof(PyInterpreterState, object_state.reftotal));
#endif
                    x64_patch_short_fwd(&c->a, sk_unc);
                    x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1, sdisp, 8);
                    x64_patch_short_fwd(&c->a, sk_null);
                }

                /* Clear dying->f_funcobj (bail if NULL or refcnt <= 1). */
                x64_load(&c->a, RCX, MJ_PIN_FRAME, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, f_funcobj), 8, 0);
                x64_test_rr(&c->a, RCX, RCX);
                x64_jcc(&c->a, CC_E, cold_lbl);
                x64_load(&c->a, RSI, RCX, NO_INDEX, 1,
                         (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
                x64_cmp_imm(&c->a, RSI, 1);
                x64_jcc(&c->a, CC_LE, cold_lbl);
                x64_dec_mem(&c->a, RCX, (int32_t)offsetof(PyObject, ob_refcnt), 4);
#ifdef Py_REF_DEBUG
                x64_load(&c->a, RSI, MJ_PIN_TSTATE, NO_INDEX, 1,
                         (int32_t)offsetof(PyThreadState, interp), 8, 0);
                x64_dec_mem64(&c->a, RSI,
                              (int32_t)offsetof(PyInterpreterState, object_state.reftotal));
#endif
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, f_funcobj), 8);

                /* Dispatch on consumer tag in EDI (0 = INTERP, 1 = Send, 2 = ForIter). */
                x64_test_rr(&c->a, RDI, RDI);
                x64_jcc(&c->a, CC_NE, py_complete_lbl);

                /* INTERPRETER consumer commit: pop entry->frame and return RAX! */
                x64_store_imm32(&c->a, FRAME_CLEARED, MJ_PIN_FRAME, NO_INDEX, 1,
                                frame_state_disp, 1);
                x64_load(&c->a, RCX, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8, 0);
                x64_store(&c->a, RCX, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, exc_info), 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, previous), 8);
                x64_load(&c->a, RCX, R10, NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, previous), 8, 0);
                x64_store(&c->a, RCX, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, current_frame), 8);
                x64_store_imm32(&c->a, GENERATOR_RETURN, MJ_PIN_TSTATE, NO_INDEX, 1,
                                (int32_t)offsetof(_PyThreadStateImpl, generator_return_kind), 4);
                emit_mj_epilogue(c, m);
                x64_ret(&c->a);
                emit_mj_epilogue_cfi_restore(c);

                /* Send.Gen / ForIter.Gen consumer completion. */
                _PyJitAsm_Bind(&c->a, py_complete_lbl);
                x64_cmp_imm(&c->a, RDI, 1);
                x64_jcc(&c->a, CC_NE, foriter_commit_lbl);

                /* Send.Gen: check & decref old_completed = consumer->slots[IR_A(word)]
                 * BEFORE committing FRAME_CLEARED so refcnt <= 1 bails cleanly.
                 * Note: Send.Complete takes receiver (IR_B) before loading
                 * old_completed (IR_A), so when IR_A == IR_B (the common case
                 * where regalloc reuses the receiver temp slot), old_completed
                 * is guaranteed NULL! */
                x64_mov_rr(&c->a, RSI, RDX);
                x64_shr_imm(&c->a, RSI, 16);
                x64_and_imm32(&c->a, RSI, IR_FIELD_MAX);
                x64_cmp_rr(&c->a, RSI, R8);
                uint32_t oc_same_as_rcv = x64_jcc_short_fwd(&c->a, CC_E);
                x64_load(&c->a, RCX, R10, RSI, 8,
                         (int32_t)offsetof(_PyInterpreterFrame, slots), 8, 0);
                x64_test_rr(&c->a, RCX, RCX);
                uint32_t oc_null = x64_jcc_short_fwd(&c->a, CC_E);
                if (c->owned_mask_label < 0) {
                    c->owned_mask_label = _PyJitAsm_Label(&c->a);
                }
                x64_test_r64_rip_label(&c->a, RCX, c->owned_mask_label);
                uint32_t oc_unc = x64_jcc_short_fwd(&c->a, CC_NE);
                x64_load(&c->a, R11, RCX, NO_INDEX, 1,
                         (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
                x64_cmp_imm(&c->a, R11, 1);
                x64_jcc(&c->a, CC_LE, cold_lbl);
                x64_dec_mem(&c->a, RCX, (int32_t)offsetof(PyObject, ob_refcnt), 4);
#ifdef Py_REF_DEBUG
                x64_load(&c->a, R11, MJ_PIN_TSTATE, NO_INDEX, 1,
                         (int32_t)offsetof(PyThreadState, interp), 8, 0);
                x64_dec_mem64(&c->a, R11,
                              (int32_t)offsetof(PyInterpreterState, object_state.reftotal));
#endif
                x64_patch_short_fwd(&c->a, oc_unc);
                x64_patch_short_fwd(&c->a, oc_null);
                x64_patch_short_fwd(&c->a, oc_same_as_rcv);

                /* Take receiver (gen) FIRST, then store Send.Gen return value
                 * into completed slot (so RSI == R8 writes RAX cleanly). */
                x64_store_imm32(&c->a, 0, R10, R8, 8,
                                (int32_t)offsetof(_PyInterpreterFrame, slots), 8);
                x64_store(&c->a, RAX, R10, RSI, 8,
                          (int32_t)offsetof(_PyInterpreterFrame, slots), 8);
                x64_jmp(&c->a, finish_py_lbl);

                _PyJitAsm_Bind(&c->a, foriter_commit_lbl);
                /* ForIter.Gen: value already verified uncounted; take receiver. */
                x64_store_imm32(&c->a, 0, R10, R8, 8,
                                (int32_t)offsetof(_PyInterpreterFrame, slots), 8);

                /* Shared commit for Send.Gen & ForIter.Gen. */
                _PyJitAsm_Bind(&c->a, finish_py_lbl);
                x64_store_imm32(&c->a, FRAME_CLEARED, MJ_PIN_FRAME, NO_INDEX, 1,
                                frame_state_disp, 1);
                x64_load(&c->a, RCX, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8, 0);
                x64_store(&c->a, RCX, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, exc_info), 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1, exc_prev_disp, 8);
                x64_store_imm32(&c->a, 0, MJ_PIN_FRAME, NO_INDEX, 1,
                                (int32_t)offsetof(_PyInterpreterFrame, previous), 8);
                x64_store(&c->a, R10, MJ_PIN_TSTATE, NO_INDEX, 1,
                          (int32_t)offsetof(PyThreadState, current_frame), 8);
                /* R9 = after = site + 1 + ((int64_t)word >> 52) */
                x64_sar_imm(&c->a, RDX, 52);
                x64_lea(&c->a, R9, R9, RDX, 8, 8);
                x64_store(&c->a, R9, R10, NO_INDEX, 1,
                          (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8);

                /* Close gen: fast dec if refcnt > 1, else _PyGen_CloseCompleted. */
                x64_lea(&c->a, R8, MJ_PIN_FRAME, NO_INDEX, 1, -gen_off);
                x64_load(&c->a, RCX, R8, NO_INDEX, 1,
                         (int32_t)offsetof(PyObject, ob_refcnt), 4, 1);
                x64_cmp_imm(&c->a, RCX, 1);
                x64_jcc(&c->a, CC_LE, close_gen_call_lbl);
                x64_dec_mem(&c->a, R8, (int32_t)offsetof(PyObject, ob_refcnt), 4);
#ifdef Py_REF_DEBUG
                x64_load(&c->a, RCX, MJ_PIN_TSTATE, NO_INDEX, 1,
                         (int32_t)offsetof(PyThreadState, interp), 8, 0);
                x64_dec_mem64(&c->a, RCX,
                              (int32_t)offsetof(PyInterpreterState, object_state.reftotal));
#endif
                x64_store(&c->a, R9, R10, NO_INDEX, 1,
                          (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
                x64_mov_rr(&c->a, TAIL_ARG(1), R10);
                x64_mov_rr(&c->a, TAIL_ARG(2), R9);
                if (inline_hot_dispatch) {
                    emit_dispatch_body(c, m, 0, 0, 0, tramps);
                }
                else {
                    tramps->used |= MJ_TRAMP_DISPATCH;
                    x64_jmp(&c->a, tramps->tramp_dispatch);
                }

                /* Dying receiver (refcnt == 1, the common asyncio await case):
                 * open departure window, run _PyGen_CloseCompleted, and dispatch. */
                _PyJitAsm_Bind(&c->a, close_gen_call_lbl);
                x64_store_imm32(&c->a, 1, MJ_PIN_TSTATE, NO_INDEX, 1,
                                (int32_t)offsetof(_PyThreadStateImpl, jit_departing), 1);
                _PyTraceCallArg close_args[2] = {
                    value_arg(gpr_loc(MJ_PIN_TSTATE)),
                    value_arg(gpr_loc(R8)),
                };
                _PyTraceCallLayout close_layout;
                (void)_PyJitCodegen_Call(c, (const void *)_PyGen_CloseCompleted,
                                         &GEN_CLOSE_COMPLETED_SIG, close_args,
                                         NULL, &close_layout);
                x64_load(&c->a, TAIL_ARG(1), MJ_PIN_TSTATE, NO_INDEX, 1,
                         (int32_t)offsetof(PyThreadState, current_frame), 8, 0);
                x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
                x64_store(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                          (int32_t)offsetof(_PyInterpreterFrame, instr_ptr), 8);
                if (inline_hot_dispatch) {
                    emit_dispatch_body(c, m, 0, 0, 0, tramps);
                }
                else {
                    tramps->used |= MJ_TRAMP_DISPATCH;
                    x64_jmp(&c->a, tramps->tramp_dispatch);
                }

                /* Cold fallback: _PyMethodJit_GenReturn(tstate, frame, RAX, 1). */
                _PyJitAsm_Bind(&c->a, cold_lbl);
                _PyTraceCallArg cold_args[4] = {
                    value_arg(gpr_loc(MJ_PIN_TSTATE)),
                    value_arg(gpr_loc(MJ_PIN_FRAME)),
                    value_arg(gpr_loc(RAX)),
                    {_PyTRACE_SRC_IMM, {0}, (int64_t)b->u.gen_return.is_empty},
                };
                _PyTraceCallLayout cold_layout;
                (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_GenReturn,
                                         &GEN_RETURN_SIG, cold_args, NULL, &cold_layout);
                x64_test_rr(&c->a, RAX, RAX);
                x64_jcc(&c->a, CC_E, err_lbl);
                x64_mov_rr(&c->a, TAIL_ARG(1), RAX);
                x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                         (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
                tramps->used |= MJ_TRAMP_DISPATCH;
                x64_jmp(&c->a, tramps->tramp_dispatch);

                _PyJitAsm_Bind(&c->a, err_lbl);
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
#endif
            _PyTraceCallArg args[4] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(MJ_PIN_FRAME)),
                {_PyTRACE_SRC_VALUE, c->loc[b->u.gen_return.value], 0},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)b->u.gen_return.is_empty},
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_GenReturn,
                                       &GEN_RETURN_SIG, args, NULL, &layout);
            /* RAX = consumer frame (NULL on raised error). */
            x64_test_rr(&c->a, RAX, RAX);
            int err_lbl = _PyJitAsm_Label(&c->a);
            x64_jcc(&c->a, CC_E, err_lbl);
            x64_mov_rr(&c->a, TAIL_ARG(1), RAX);
            x64_load(&c->a, TAIL_ARG(2), TAIL_ARG(1), NO_INDEX, 1,
                     (int32_t)offsetof(_PyInterpreterFrame, return_pc), 8, 0);
            if (!b->is_cold && inline_hot_dispatch) {
                emit_dispatch_body(c, m, 0, 0, 0, tramps);
            }
            else {
                tramps->used |= MJ_TRAMP_DISPATCH;
                x64_jmp(&c->a, tramps->tramp_dispatch);
            }
            _PyJitAsm_Bind(&c->a, err_lbl);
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
            x64_jmp(&c->a, tramps->tramp_interpret);
            break;
        case MJ_TERM_EXIT_MISS:
            mov_word_idx(&c->a, R10, b->u.exit.word);
            tramps->used |= MJ_TRAMP_MISS;
            x64_jmp(&c->a, tramps->tramp_miss);
            break;
        case MJ_TERM_EXIT_RAISE:
            if (!b->u.exit_raise.use_frame_ip &&
                b->u.exit_raise.word <= 0xFFFFu && b->u.exit_raise.entry <= 0xFFFFu) {
                uint32_t packed = b->u.exit_raise.word | (b->u.exit_raise.entry << 16);
                mov_word_idx(&c->a, R10, packed);
                tramps->used |= MJ_TRAMP_RAISE_WORD;
                x64_jmp(&c->a, tramps->tramp_raise_word);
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
                x64_jmp(&c->a, tramps->tramp_raise);
            }
            break;
        case MJ_TERM_EXIT_REDIRECT:
            tramps->used |= MJ_TRAMP_REDIRECT;
            x64_jmp(&c->a, tramps->tramp_redirect);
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
                _PyTraceTarget_Move(c, gpr_loc(t1), c->loc[b->u.dispatch.frame], _PyTRACE_GPR);
                int32_t pc_off = b->u.dispatch.entry_zero
                    ? (int32_t)offsetof(_PyInterpreterFrame, ir_words)
                    : (int32_t)offsetof(_PyInterpreterFrame, instr_ptr);
                x64_load(&c->a, t2, t1, NO_INDEX, 1, pc_off, 8, 0);
            }
            else {
                _PyJitLoc lf = c->loc[b->u.dispatch.frame];
                _PyJitLoc lp = c->loc[b->u.dispatch.pc];
                if (lp.where == _PyJIT_LOC_GPR && lp.reg == t1) {
                    _PyTraceTarget_Move(c, gpr_loc(R11), lp, _PyTRACE_GPR);
                    _PyTraceTarget_Move(c, gpr_loc(t1), lf, _PyTRACE_GPR);
                    x64_mov_rr(&c->a, t2, R11);
                }
                else {
                    _PyTraceTarget_Move(c, gpr_loc(t1), lf, _PyTRACE_GPR);
                    _PyTraceTarget_Move(c, gpr_loc(t2), lp, _PyTRACE_GPR);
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
    x64_jmp(&c->a, tramps->tramp_diverted);
    return off;
}

void
_PyMethodTarget_EmitOsrSiteStubs(_PyJitCodegen *c, const _PyJitMethodEmit *m,
                                 uint32_t site_idx, MJSiteEmit *se,
                                 MJTrampolines *tramps)
{
    /* Poll slow path: run Jump.Warm in evaluator */
    _PyJitAsm_Bind(&c->a, se->poll_lbl);
    if (se->wb_flush != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
    }
    mov_word_idx(&c->a, R10, se->word);
    tramps->used |= MJ_TRAMP_INTERPRET;
    x64_jmp(&c->a, tramps->tramp_interpret);
    /* TraceHot slow path: on fast_entry methods or no_ext_entry loop headers,
     * probe _PyTrace_Hot in-frame so rejected/blacklisted roots return
     * straight to the compiled loop header with zero fast_entry demotion, zero
     * caller call-rel32 unpatching, and zero interpreter bailout.  Admitted
     * recording/trace handoffs unwind only the active fast_entry invocation
     * via MJ_BAIL_OBSERVE / MJ_BAIL_TRACE while keeping fast_entry intact. */
    _PyJitAsm_Bind(&c->a, se->hot_lbl);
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
                                   &TRACE_HOT_SIG, args, NULL, &layout);
        const MJBlock *hdr = &m->blocks[se->target_bid];
        int resume_lbl = (hdr->loop_body_label >= 0)
            ? hdr->loop_body_label : hdr->label;
        x64_test_r_width(&c->a, RAX, 4);
        x64_jcc(&c->a, CC_E, resume_lbl);
        int enter_lbl = _PyJitAsm_Label(&c->a);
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
        _PyJitAsm_Bind(&c->a, enter_lbl);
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
        x64_jmp(&c->a, tramps->tramp_trace_hot);
    }
    /* OSR trampoline: pop method-JIT frame and jump via patchable rel32.
     * In fast_entry mode, decode the patched rel32 target from jump_end_lbl
     * into R8 and unwind cleanly via MJ_BAIL_TRACE without demoting
     * fast_entry or unpatching callers. */
    se->tramp_off = c->a.len;
    if (se->wb_flush != 0) {
        _PyMethodTarget_FlushPinnedLocals(c, m, se->wb_flush);
    }
    int jump_end_lbl = m->has_fast_entry ? _PyJitAsm_Label(&c->a) : -1;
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
    if (jump_end_lbl >= 0) {
        _PyJitAsm_Bind(&c->a, jump_end_lbl);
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
    /* Entered via intra-unit `call` with R10 = resume_w. */
    static_assert(sizeof(_PyIRWord) == 8,
                  "fast_drain trampoline assumes 8-byte _PyIRWord");
    uint32_t cfa_on_call = above + c->frame_size + 8;
    uint32_t drain_out = _PyJitCodegen_SigOutBytes(&FAST_DRAIN_SIG);
    assert(drain_out != UINT32_MAX);
    uint32_t rem = cfa_on_call & 15u;
    uint32_t sub = (uint32_t)_Py_SIZE_ROUND_UP(rem + drain_out + 16u, 16) - rem;

    _PyJitAsm_Bind(&c->a, tramps->tramp_fast_drain);
    x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    if (sub > 0) {
        x64_sub_imm(&c->a, RSP, (int32_t)sub);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    }
    x64_store(&c->a, R10, RSP, NO_INDEX, 1, (int32_t)drain_out, 8);
    x64_load(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1,
             (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
    x64_lea(&c->a, R10, RAX, R10, 8, 0);
    x64_store(&c->a, R10, RSP, NO_INDEX, 1, (int32_t)(drain_out + 8), 8);
    _PyTraceCallArg args[3] = {
        value_arg(gpr_loc(MJ_PIN_TSTATE)),
        value_arg(gpr_loc(MJ_PIN_FRAME)),
        value_arg(gpr_loc(R10)),
    };
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_Call(c, (const void *)_PyMethodJit_FastDrain,
                           &FAST_DRAIN_SIG, args, NULL, &layout) < 0) {
        return;
    }
    int exit_lbl = _PyJitAsm_Label(&c->a);
    x64_test_r_width(&c->a, RAX, 4);
    x64_jcc(&c->a, CC_NE, exit_lbl);
    _PyMethodTarget_ReloadPinnedLocals(c, m);
    if (sub > 0) {
        x64_add_imm(&c->a, RSP, (int32_t)sub);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call);
    }
    x64_ret(&c->a);

    _PyJitAsm_Bind(&c->a, exit_lbl);
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, cfa_on_call + sub);
    int obs_lbl = _PyJitAsm_Label(&c->a);
    x64_cmp_r_imm(&c->a, RAX, 4, 2);
    x64_jcc(&c->a, CC_E, obs_lbl);
    x64_load(&c->a, R10, RSP, NO_INDEX, 1, (int32_t)drain_out, 8, 0);
    x64_add_imm(&c->a, RSP, (int32_t)(sub + 8));
    x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size);
    x64_jmp(&c->a, tramps->tramp_interpret);

    _PyJitAsm_Bind(&c->a, obs_lbl);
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
        if (st->reload_lbl >= 0) {
            _PyJitAsm_Bind(&c->a, st->reload_lbl);
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            x64_jmp(&c->a, st->reload_back_lbl);
        }
        if (st->try_fast1_lbl >= 0) {
            _PyJitAsm_Bind(&c->a, st->try_fast1_lbl);
            if (st->direct_callee != NULL) {
                uint32_t call_off = c->a.len;
                x64_call_rel32_label(&c->a, tramps->fast1_fb_ret0_lbl);
                mj_record_call_patch(c, tramps, call_off, tramps->fast1_fb_ret0_lbl,
                                     st->direct_callee, MJ_CALL_PATCH_FAST1);
            }
            else {
                x64_load(&c->a, R11, R10, NO_INDEX, 1, fe_disp, 8, 0);
                x64_test_rr(&c->a, R11, R11);
                x64_jcc(&c->a, CC_E, st->fallback_lbl);
                x64_call_r64(&c->a, R11);
            }
            x64_test_rr(&c->a, RAX, RAX);
            x64_jcc(&c->a, CC_E, st->bail_lbl);
            emit_fast_call_post_ret_raw(c, m, tramps, -1, -1,
                                        0, st->direct_ret1,
                                        st->dst_slot, 0, st->ret_w,
                                        st->ret_tpl0, -1,
                                        st->ret1_bid, -1);
        }
        if (st->box_t2_lbl >= 0) {
            _PyJitAsm_Bind(&c->a, st->box_t2_lbl);
            _PyTraceCallArg args[3] = {
                value_arg(gpr_loc(MJ_PIN_TSTATE)),
                value_arg(gpr_loc(RAX)),
                value_arg(gpr_loc(RDX)),
            };
            _PyTraceCallLayout layout;
            (void)_PyJitCodegen_Call(c, (const void *)_PyMethodJit_BoxTuple2,
                                       &BOX_TUPLE2_SIG, args, NULL, &layout);
            if (m->npinned_locals > 0) {
                _PyMethodTarget_ReloadPinnedLocals(c, m);
            }
            x64_test_rr(&c->a, RAX, RAX);
            uint32_t ok_box = x64_jcc_short_fwd(&c->a, CC_NE);
            mov_word_idx(&c->a, R10, st->ret_w);
            x64_jmp(&c->a, tramps->tramp_raise_word);
            x64_patch_short_fwd(&c->a, ok_box);
            int32_t off0 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                     sizeof(PyValue) * (size_t)st->dst_slot);
            x64_store(&c->a, RAX, MJ_PIN_FRAME, NO_INDEX, 1, off0, 8);
            tramps->used |= MJ_TRAMP_FAST_DRAIN | MJ_TRAMP_INTERPRET;
            mov_word_idx(&c->a, R10, st->ret_w);
            x64_call_rel32_label(&c->a, tramps->tramp_fast_drain);
            x64_jmp(&c->a, m->blocks[st->ret1_bid].label);
        }
        _PyJitAsm_Bind(&c->a, st->fallback_lbl);
        x64_store_imm32(&c->a, (int32_t)st->dst_slot, MJ_PIN_FRAME, NO_INDEX, 1,
                        (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
        x64_load(&c->a, TAIL_ARG(2), RDI, NO_INDEX, 1,
                 (int32_t)offsetof(_PyInterpreterFrame, ir_words), 8, 0);
        x64_mov_rr(&c->a, TAIL_ARG(1), RDI);
        x64_jmp(&c->a, tramps->tramp_dispatch);

        _PyJitAsm_Bind(&c->a, st->bail_lbl);
        int drain1_lbl = _PyJitAsm_Label(&c->a);
        x64_cmp_r_imm(&c->a, RDX, 4, MJ_BAIL_FAST_DRAIN_1);
        x64_jcc(&c->a, CC_E, drain1_lbl);
        if (st->box_t2_lbl >= 0) {
            x64_cmp_r_imm(&c->a, RDX, 4, MJ_BAIL_FAST_DRAIN_2);
            uint32_t not_d2 = x64_jcc_short_fwd(&c->a, CC_NE);
            x64_mov_rr(&c->a, RAX, R8);
            x64_mov_rr(&c->a, RDX, R9);
            x64_jmp(&c->a, st->box_t2_lbl);
            x64_patch_short_fwd(&c->a, not_d2);
        }
        if (st->direct_callee != NULL) {
            x64_cmp_r_imm(&c->a, RDX, 4, MJ_BAIL_FALLBACK);
            x64_jcc(&c->a, CC_E, st->fallback_lbl);
            if (st->try_fast1_lbl >= 0) {
                x64_cmp_r_imm(&c->a, RDX, 4, MJ_BAIL_TRY_FAST1);
                x64_jcc(&c->a, CC_E, st->try_fast1_lbl);
            }
        }
        x64_store_imm32(&c->a, (int32_t)st->dst_slot, MJ_PIN_FRAME, NO_INDEX, 1,
                        (int32_t)offsetof(_PyInterpreterFrame, return_slot), 2);
        x64_jmp(&c->a, tramps->tramp_fast_bail);

        _PyJitAsm_Bind(&c->a, drain1_lbl);
        if (st->direct_ret1) {
            int32_t off0 = (int32_t)(offsetof(_PyInterpreterFrame, slots) +
                                     sizeof(PyValue) * (size_t)st->dst_slot);
            x64_store(&c->a, R8, MJ_PIN_FRAME, NO_INDEX, 1, off0, 8);
            mov_word_idx(&c->a, R10, st->ret_w);
            x64_call_rel32_label(&c->a, tramps->tramp_fast_drain);
            x64_jmp(&c->a, m->blocks[st->ret1_bid].label);
        }
        else {
            int deliver_lbl = mj_get_shared_drain_stub(c, tramps,
                                                       MJ_DRAIN_STUB_DELIVER, 0);
            if (deliver_lbl < 0) {
                return;
            }
            uint64_t packed = (uint64_t)st->ret_w | ((uint64_t)st->dst_slot << 32);
            x64_mov_imm(&c->a, R10, (int64_t)packed);
            x64_call_rel32_label(&c->a, deliver_lbl);
            assert(m->blocks[st->ret1_bid].term == MJ_TERM_JUMP &&
                   m->blocks[st->ret1_bid].succ[0] >= 0);
            x64_jmp(&c->a, m->blocks[m->blocks[st->ret1_bid].succ[0]].label);
        }
    }
    if (tramps->fast1_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_Bind(&c->a, tramps->fast1_fb_ret0_lbl);
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size + 8);
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_mov_imm(&c->a, RDX, MJ_BAIL_FALLBACK);
        x64_ret(&c->a);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    }
    if (tramps->fast2_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_Bind(&c->a, tramps->fast2_fb_ret0_lbl);
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size + 8);
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_mov_imm(&c->a, RDX, MJ_BAIL_TRY_FAST1);
        x64_ret(&c->a);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    }
    if (tramps->leaf_fb_ret0_lbl >= 0 && !c->a.failed) {
        _PyJitAsm_Bind(&c->a, tramps->leaf_fb_ret0_lbl);
        x64_cfi(&c->a, _PyJIT_CFI_REMEMBER, 0, 0);
        x64_cfi(&c->a, _PyJIT_CFI_OFFSET_CFA, 0, above + c->frame_size + 8);
        x64_xor_rr32(&c->a, RAX, RAX);
        x64_ret(&c->a);
        x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
    }
    for (uint32_t i = 0; i < tramps->ndrain_stubs && !c->a.failed; i++) {
        const MJFastDrainStub *ds = &tramps->drain_stubs[i];
        _PyJitAsm_Bind(&c->a, ds->stub_lbl);
        if (ds->back_lbl == MJ_DRAIN_STUB_RET_BAIL) {
            x64_mov_rr(&c->a, R8, RAX);
            if (ds->resume_w == MJ_BAIL_FAST_DRAIN_2) {
                x64_mov_rr(&c->a, R9, RDX);
            }
            x64_mov_imm(&c->a, RDX, (int64_t)ds->resume_w);
            x64_jmp(&c->a, tramps->tramp_fast_ret_bail);
        }
        else if (ds->back_lbl == MJ_DRAIN_STUB_DELIVER) {
            /* Intra-unit call: R10 = ret_w | ((uint64_t)dst_slot << 32),
             * R8 = retval.  Deliver retval into slots[dst_slot], close old,
             * then tail-jump to tramp_fast_drain with R10 = ret_w. */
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
            x64_store(&c->a, RAX, RSP, NO_INDEX, 1, 0, 8);
            x64_shr_imm(&c->a, R10, 32);
            _PyTraceCallArg dargs[3] = {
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
            x64_jmp(&c->a, tramps->tramp_fast_drain);
            x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
        }
        else if (ds->back_lbl == MJ_DRAIN_STUB_RELOAD_PINNED) {
            _PyMethodTarget_ReloadPinnedLocals(c, m);
            x64_jmp(&c->a, (int)ds->resume_w);
        }
        else {
            mov_word_idx(&c->a, R10, ds->resume_w);
            x64_call_rel32_label(&c->a, tramps->tramp_fast_drain);
            x64_jmp(&c->a, ds->back_lbl);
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
    if (tramps->used & MJ_TRAMP_FAST_RET_BAIL) {
        _PyJitAsm_Bind(&c->a, tramps->tramp_fast_ret_bail);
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
        if (!m->word_entries[w].lowered) {
            if (interpret_stub_off == UINT32_MAX) {
                interpret_stub_off = c->a.len;
                x64_endbr64(&c->a);
                x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);
            }
            entry_off[w] = interpret_stub_off;
            continue;
        }
        if (m->word_entries[w].entry_block < 0 ||
            m->blocks[m->word_entries[w].entry_block].no_ext_entry) {
            /* Merged EBB interior word or dominator-specialized block:
             * dedicated divertable stub directly to _PyEval_JitInterpret
             * (never shares interpret_stub_off since _PyMethodJit_DivertWord
             * patches entries[w] in place). */
            entry_off[w] = c->a.len;
            x64_endbr64(&c->a);
            x64_jmp_abs(&c->a, (const void *)_PyEval_JitInterpret);
            continue;
        }
        entry_off[w] = c->a.len;
        x64_endbr64(&c->a);
        if (!needs_prologue) {
            x64_jmp(&c->a, m->blocks[m->word_entries[w].entry_block].label);
        }
        else if (inline_this_pass) {
            uint32_t total = c->frame_size +
                (_PyJitX64_SavedRegs(&_PyTraceTarget_TailAbi) == 0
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
            emit_seed_entry_epoch(c, m);
            x64_jmp(&c->a, m->blocks[m->word_entries[w].entry_block].label);
            if (total > 0) {
                x64_cfi(&c->a, _PyJIT_CFI_RESTORE, 0, 0);
            }
        }
        else {
            x64_lea_rip_label(&c->a, RAX, m->blocks[m->word_entries[w].entry_block].label);
            x64_jmp(&c->a, tramps->shared_prologue);
        }
    }
}

#endif  /* _PY_JIT_SUPPORTED */
