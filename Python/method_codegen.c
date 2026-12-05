/* CFG code generator, register allocator driver, unwind writer, and placement
 * for the method JIT (Python/method_codegen.c).
 *
 * Reuses _PyTraceAlloc_Intervals, _PyTraceAlloc_Allocate, _PyTraceCodegen_Lower,
 * _PyTraceTarget_*, _PyJitMemory_*, and _PyJitUnwind_*. */

#include "Python.h"
#include "pycore_bitutils.h"        // _Py_popcount32()
#include "pycore_ceval.h"           // _PY_EVAL_EVENTS_MASK, _PyEvalActivation
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_honesty.h"
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"
#include "pycore_method_jit.h"
#include "pycore_tstate.h"
#include "pycore_trace.h"
#include "pycore_trace_target.h"
#include "pycore_trace_views.h"

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"
#include "method_jit_internal.h"
#include "trace_x64_emit.h"

#define MJ_MAX_FRAME 65536
#define TAIL_ARG(i) (_PyTraceTarget_TailAbi.args[_PyTRACE_GPR][i])

/* Pinned callee-saved GPRs holding invariant (tstate, frame) across an entire
 * method-JIT unit.  R12/R13 match clang preserve_none TAIL_ARG(0..1) so entry
 * and exit require zero moves on preserve_none, while remaining SysV C-ABI
 * callee-saved across all C helper calls. */
#define MJ_PIN_TSTATE R12
#define MJ_PIN_FRAME  R13

/* ---- Build-mode conditional helpers (honesty scopes, stats, debug) ----- */

#ifdef Py_HONESTY_SCOPES
#  define MJ_SCOPE_WORD 3
typedef struct {
    int has_scoped_call;
} MJHonestyState;

static inline void
mj_honesty_note_op(MJHonestyState *hs, const _PyTraceOpInfo *info)
{
    if (info->scope & _PyTRACE_SCOPED) {
        hs->has_scoped_call = 1;
    }
}

static inline uint32_t
mj_honesty_min_area(const MJHonestyState *hs, uint32_t area)
{
    if (hs->has_scoped_call && area < 8 * (MJ_SCOPE_WORD + 2)) {
        return 8 * (MJ_SCOPE_WORD + 2);
    }
    return area;
}

static inline int
mj_honesty_enter(_PyTraceCodegen *c, const _PyTraceOpInfo *info)
{
    if ((info->scope & _PyTRACE_SCOPED) == 0) {
        return 0;
    }
    int32_t save = (int32_t)c->area_off + 8 * MJ_SCOPE_WORD;
    _PyTraceTarget_ScopeEnter(c, info->scope & ~_PyTRACE_SCOPED, info->name, save);
    return 1;
}

static inline void
mj_honesty_leave(_PyTraceCodegen *c, int scoped)
{
    if (scoped) {
        int32_t save = (int32_t)c->area_off + 8 * MJ_SCOPE_WORD;
        _PyTraceTarget_ScopeLeave(c, save);
    }
}
#else
typedef struct {
    int unused;
} MJHonestyState;

static inline void
mj_honesty_note_op(MJHonestyState *Py_UNUSED(hs), const _PyTraceOpInfo *Py_UNUSED(info)) {}

static inline uint32_t
mj_honesty_min_area(const MJHonestyState *Py_UNUSED(hs), uint32_t area)
{
    return area;
}

static inline int
mj_honesty_enter(_PyTraceCodegen *Py_UNUSED(c), const _PyTraceOpInfo *Py_UNUSED(info))
{
    return 0;
}

static inline void
mj_honesty_leave(_PyTraceCodegen *Py_UNUSED(c), int Py_UNUSED(scoped)) {}
#endif

static inline int
mj_ref_debug_op_calls(uint16_t op)
{
#ifdef Py_REF_DEBUG
    return op == _PyTRACE_OP_own_Close || op == _PyTRACE_OP_own_Dup;
#else
    (void)op;
    return 0;
#endif
}

static inline void
emit_dispatch_stats(_PyTraceCodegen *c)
{
#ifdef Py_STATS
    static_assert(sizeof(((PyInterpreterState *)0)->ceval.jit_switches) == 8,
                  "method-JIT direct dispatch assumes jit_switches is 8 bytes");
    load(c, R10, TAIL_ARG(0), NO_INDEX, 1,
         (int32_t)offsetof(PyThreadState, interp), 8, 0);
    rex(c, 1, 0, 0, R10, 0);
    _PyTraceCodegen_Byte(c, 0xFF);
    mem(c, 0, R10, NO_INDEX, 1,
        (int32_t)offsetof(PyInterpreterState, ceval.jit_switches));
#else
    (void)c;
#endif
}

static const uint8_t MJ_NOP5[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};
static const uint8_t MJ_ENDBR64_BYTES[4] = {0xF3, 0x0F, 0x1E, 0xFA};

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

/* Per-block allocation results computed in Pass 1 and consumed in Pass 2 */
typedef struct {
    _PyTraceLoc *loc;
    _PyTraceLoc *cur;
    _PyTraceHold *holds;
    uint32_t nholds;
    uint32_t *end;
    uint16_t *uses;
    uint32_t nspills;
} BlockAlloc;

/* Shared method-wide constant pool (deduplicated 64-bit values) */
typedef struct {
    uint64_t *vals;
    int *labels;
    uint32_t n, cap;
} ConstPool;

static uint16_t
const_pool_add(_PyTraceZone *zone, ConstPool *cp, uint64_t v)
{
    for (uint32_t i = 0; i < cp->n; i++) {
        if (cp->vals[i] == v) {
            return (uint16_t)i;
        }
    }
    if (cp->n == cp->cap) {
        uint32_t want = cp->cap ? cp->cap * 2 : 32;
        uint64_t *nv = _PyTraceZone_Grow(zone, cp->vals,
                                         (size_t)cp->cap * sizeof(uint64_t),
                                         (size_t)want * sizeof(uint64_t));
        int *nl = _PyTraceZone_Grow(zone, cp->labels,
                                    (size_t)cp->cap * sizeof(int),
                                    (size_t)want * sizeof(int));
        if (nv == NULL || nl == NULL) {
            return UINT16_MAX;
        }
        cp->vals = nv;
        cp->labels = nl;
        cp->cap = want;
    }
    uint32_t idx = cp->n++;
    cp->vals[idx] = v;
    cp->labels[idx] = -1;
    return (uint16_t)idx;
}

static void
extend_use(_PyTraceCodegen *c, uint32_t nins, _PyTraceRef v)
{
    if (v == _PyTRACE_NO_REF || v >= nins) {
        return;
    }
    if (c->end[v] < nins) {
        c->end[v] = nins;
    }
    if (c->uses[v] != UINT16_MAX) {
        c->uses[v]++;
    }
}

static void
extend_term_uses(_PyTraceCodegen *c, const MJBlock *b)
{
    uint32_t nins = b->ir->nins;
    switch (b->term) {
        case MJ_TERM_BRANCH:
            extend_use(c, nins, b->cond);
            break;
        case MJ_TERM_CASES:
            for (int i = 0; i < b->call_nargs; i++) {
                extend_use(c, nins, b->call_args[i]);
            }
            extend_use(c, nins, b->call_out_slot);
            break;
        case MJ_TERM_TAKE_ARGS:
            extend_use(c, nins, b->helper_child);
            extend_use(c, nins, b->helper_dst_off);
            extend_use(c, nins, b->helper_first);
            extend_use(c, nins, b->helper_count);
            break;
        case MJ_TERM_EXIT_DISPATCH:
            extend_use(c, nins, b->disp_frame);
            extend_use(c, nins, b->disp_pc);
            break;
        default:
            break;
    }
}

static uint32_t
sig_out_bytes(const _PyTraceCSig *sig)
{
    _PyTraceCallLayout layout;
    if (_PyTraceAbi_Classify(&_PyTraceTarget_CAbi, sig, &layout) < 0) {
        return UINT32_MAX;
    }
    return _PyTraceCodegen_CallArea(sig, &layout);
}

/* ---- Shared cold trampolines ------------------------------------------- */

enum {
    TRAMP_INTERPRET = 1u << 0,
    TRAMP_DIVERTED  = 1u << 1,
    TRAMP_MISS      = 1u << 2,
    TRAMP_DISPATCH  = 1u << 3,
    TRAMP_TRACE_HOT = 1u << 4,
    TRAMP_REDIRECT  = 1u << 5,
    TRAMP_RAISE     = 1u << 6,
};

typedef struct {
    int shared_prologue;
    int tramp_interpret;
    int tramp_diverted;
    int tramp_miss;
    int tramp_dispatch;
    int tramp_trace_hot;
    int tramp_redirect;
    int tramp_raise;
    uint32_t used;
} MJTrampolines;

static void
jmp_abs(_PyTraceCodegen *c, const void *target)
{
    _PyTraceCodegen_Byte(c, 0xE9);
    rel32_to(c, -1, (uintptr_t)target);
}

static uint32_t
mj_jcc_short_fwd(_PyTraceCodegen *c, int cc)
{
    _PyTraceCodegen_Byte(c, (uint8_t)(0x70 | cc));
    uint32_t at = c->len;
    _PyTraceCodegen_Byte(c, 0);
    return at;
}

static void
mj_patch_short_fwd(_PyTraceCodegen *c, uint32_t at)
{
    if (c->failed) {
        return;
    }
    int64_t rel = (int64_t)c->len - (int64_t)(at + 1);
    if (rel < -128 || rel > 127) {
        assert(0 && "short forward branch out of rel8 range");
        c->failed = 1;
        return;
    }
    c->code[at] = (uint8_t)(int8_t)rel;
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
    /* test byte [target_frame + lltrace_off], lltrace_mask; jne slow */
    rex(c, 0, 0, 0, TAIL_ARG(1), 0);
    _PyTraceCodegen_Byte(c, 0xF6);
    mem(c, 0, TAIL_ARG(1), NO_INDEX, 1, lltrace_off);
    _PyTraceCodegen_Byte(c, lltrace_mask);
    slow_jumps[(*nslow)++] = mj_jcc_short_fwd(c, CC_NE);
#else
    (void)c;
    (void)slow_jumps;
    (void)nslow;
#endif
}

static void
mov_word_idx(_PyTraceCodegen *c, int dst, uint32_t w)
{
    if (w == 0) {
        WROTE(c, dst);
        rex(c, 0, dst, 0, dst, 0);
        _PyTraceCodegen_Byte(c, 0x31);
        modrm_rr(c, dst, dst);
    }
    else {
        mov_imm(c, dst, (int64_t)w);
    }
}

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

typedef struct {
    uint8_t *nodrain;
    int cap;
} MJColdFlags;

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
    /* jmp r11 */
    rex(c, 0, 0, 0, R11, 0);
    _PyTraceCodegen_Byte(c, 0xFF);
    modrm_rr(c, 4, R11);
}

/* Emit deferred method-JIT cold closes with an out-of-line save frame so hot
 * method prologues/epilogues pay zero stack space for cold own.Close paths.
 * When a method has more than one own.Close, share save/call/restore
 * trampolines across all sites (separate drain vs nodrain trampolines so
 * inlined own.RetireFixed never drains finalizers prematurely). */
static void
emit_mj_cold_closes(_PyTraceCodegen *c, const MJColdFlags *cf)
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
        /* lea r11, [rip + cc->back] (7 bytes) */
        _PyTraceCodegen_Byte(c, 0x4C);
        _PyTraceCodegen_Byte(c, 0x8D);
        _PyTraceCodegen_Byte(c, 0x1D);
        rel32_to(c, cc->back, 0);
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

static uint32_t
mj_saved_registers(void)
{
    return _PyTraceTarget_TailAbi.preserved[_PyTRACE_GPR] &
           _PyTraceTarget_Regs[_PyTRACE_GPR].allocatable;
}

static int
mj_needs_shared_prologue(const _PyTraceCodegen *c)
{
    return c->frame_size != 0 || c->npushes != 0 ||
           TAIL_ARG(0) != MJ_PIN_TSTATE || TAIL_ARG(1) != MJ_PIN_FRAME;
}

static void
emit_prologue_body(_PyTraceCodegen *c)
{
    /* RBP stays reserved to keep the caller's frame-pointer chain intact. */
    assert(!(_PyTraceTarget_Regs[_PyTRACE_GPR].allocatable & BIT(RBP)));
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(MJ_PIN_TSTATE));
    assert(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & BIT(MJ_PIN_FRAME));
    /* Remember the CIE initial rule (CFA = rsp + 8, rip at CFA - 8) before
     * pushing callee-saved regs or allocating the frame, so section 8 can
     * restore the exact entry rule for external entry stubs. */
    cfi(c, _PyTRACE_CFI_REMEMBER, 0, 0);
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c->npushes;
    if (above + c->frame_size > 4096u) {
        /* Huge frame: delegate page-by-page stack probing to trace target */
        _PyTraceTarget_Prologue(c);
    }
    else {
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
        if (c->frame_size > 0) {
            alu_imm(c, 5, RSP, (int32_t)c->frame_size);
            cfi(c, _PyTRACE_CFI_OFFSET_CFA, 0, above + c->frame_size);
        }
    }
    mov_rr(c, MJ_PIN_TSTATE, TAIL_ARG(0));
    mov_rr(c, MJ_PIN_FRAME, TAIL_ARG(1));
}

static void
emit_shared_prologue(_PyTraceCodegen *c, int label)
{
    _PyTraceCodegen_Bind(c, label);
    emit_prologue_body(c);
    /* jmp rax: enters L_body_w loaded by L_entry_w */
    _PyTraceCodegen_Byte(c, 0xFF);
    modrm_rr(c, 4, RAX);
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

/* Shared trampoline for (tstate, frame, r10=word_idx) -> target */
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
    slow_jumps[nslow++] = mj_jcc_short_fwd(c, CC_E);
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
    slow_jumps[nslow++] = mj_jcc_short_fwd(c, CC_AE);
    /* IR_JIT_LEAVE(): ((_PyThreadStateImpl *)tstate)->jit_departing = 0 */
    rex(c, 0, 0, 0, TAIL_ARG(0), 0);
    _PyTraceCodegen_Byte(c, 0xC6);
    mem(c, 0, TAIL_ARG(0), NO_INDEX, 1,
        (int32_t)offsetof(_PyThreadStateImpl, jit_departing));
    _PyTraceCodegen_Byte(c, 0);
    emit_dispatch_stats(c);
    /* Tail-call ir_entries[next_instr - ir_words] directly */
    load(c, RAX, R11, RAX, 1, 0, 8, 0);     // mov rax, [r11 + rax]
    _PyTraceCodegen_Byte(c, 0xFF);
    modrm_rr(c, 4, RAX);                    // jmp rax

    for (int i = 0; i < nslow; i++) {
        mj_patch_short_fwd(c, slow_jumps[i]);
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

/* ---- Multi-way CASES terminator lowering ------------------------------- */

static void
emit_drain_check(_PyTraceCodegen *c)
{
    int skip = _PyTraceCodegen_NewLabel(c);
    rex(c, 1, 0, 0, MJ_PIN_TSTATE, 0);
    _PyTraceCodegen_Byte(c, 0xF7);
    mem(c, 0, MJ_PIN_TSTATE, NO_INDEX, 1, (int32_t)offsetof(PyThreadState, eval_breaker));
    imm32(c, (int32_t)_PY_FINALIZERS_PENDING_BIT);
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

    int scoped = mj_honesty_enter(c, info);
    _PyTraceCallLayout layout;
    _PyTraceCallArg result = {_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off};
    if (_PyTraceCodegen_Call(c, info->call, sig, args, &result, &layout) < 0) {
        return;
    }
    mj_honesty_leave(c, scoped);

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
        if (b->payload_slot[ci] >= 0) {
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

/* ---- DWARF .eh_frame writer -------------------------------------------- */

static size_t
write_eh_frame(_PyTraceCodegen *c, uint8_t *buffer, size_t code_size)
{
    _PyJitUnwind u;
    _PyJitUnwind_Begin(&u, buffer, code_size);
    uint32_t at = 0;
    for (int i = 0; i < c->ncfi; i++) {
        _PyTraceCfiRow *row = &c->cfi[i];
        assert(row->at >= at);
        _PyJitUnwind_Advance(&u, row->at - at);
        at = row->at;
        switch (row->op) {
            case _PyTRACE_CFI_OFFSET_CFA:
                _PyJitUnwind_DefCfaOffset(&u, row->value);
                break;
            case _PyTRACE_CFI_SAVED:
                _PyJitUnwind_Offset(&u, _PyTraceTarget_Regs[row->cls].dwarf[row->reg],
                                    row->value);
                break;
            case _PyTRACE_CFI_REMEMBER:
                _PyJitUnwind_RememberState(&u);
                break;
            case _PyTRACE_CFI_RESTORE:
                _PyJitUnwind_RestoreState(&u);
                break;
            case _PyTRACE_CFI_DEF_CFA:
                _PyJitUnwind_DefCfa(&u, _PyTraceTarget_Regs[row->cls].dwarf[row->reg],
                                    row->value);
                break;
        }
    }
    _PyJitUnwind_End(&u);
    return _PyJitUnwind_Terminate(&u);
}

/* ---- Block lowering & whole-method emission ---------------------------- */

typedef struct {
    int poll_lbl;
    int hot_lbl;
    uint32_t gate_off;
    uint32_t tramp_off;
    uint32_t jump_off;
    uint32_t word;
    uint32_t target;
} MJSiteEmit;

static void
record_cold_nodrain(_PyTraceCodegen *c, MJMethod *m, MJColdFlags *cf,
                    int idx, uint8_t nodrain)
{
    if (idx >= cf->cap) {
        int want = cf->cap ? cf->cap * 2 : 16;
        while (want <= idx) {
            want *= 2;
        }
        uint8_t *more = _PyTraceZone_Grow(&m->zone, cf->nodrain,
                                          (size_t)cf->cap, (size_t)want);
        if (more == NULL) {
            c->failed = 1;
            return;
        }
        cf->nodrain = more;
        cf->cap = want;
    }
    cf->nodrain[idx] = nodrain;
}

static void
emit_block(_PyTraceCodegen *c, MJMethod *m, const MJBlock *b,
           const BlockAlloc *ba, MJTrampolines *tramps,
           int32_t next_bid, int inline_hot_dispatch,
           uint32_t *body_gate_off, MJSiteEmit *site_emits,
           MJColdFlags *cold_flags,
           int *exit_aliases, int *exit_aliases_cap)
{
    _PyTraceCodegen_Bind(c, b->label);
    if (b->has_body_gate && b->py_word >= 0) {
        body_gate_off[b->py_word] = c->len;
        bytes(c, MJ_NOP5, sizeof(MJ_NOP5));
    }

    const _PyTraceIR *ir = b->ir;
    c->ir = ir;
    c->loc = ba->loc;
    c->cur = ba->cur;
    c->holds = ba->holds;
    c->nholds = ba->nholds;
    c->next_hold = 0;
    c->nlive = 0;
    c->end = ba->end;
    c->uses = ba->uses;
    c->slot_next = 0;
    c->fused_value = _PyTRACE_NO_REF;
    c->fuse_want = _PyTRACE_NO_REF;

    int first_exit = c->nexits;
    if (ir->nins > 0) {
        memcpy(c->cur, c->loc, (size_t)ir->nins * sizeof(_PyTraceLoc));
        for (uint32_t k = 0; k < ir->nins && !c->failed; k++) {
            c->at = k;
            _PyTraceAlloc_Enter(c, k);
            if (b->term == MJ_TERM_BRANCH && k == ir->nins - 1 &&
                b->cond == k && c->uses[k] == 1 &&
                _PyTrace_Ops[ir->ins[k].op].lowering == _PyTRACE_LOWER_MACHINE &&
                ((_PyTrace_Machine[ir->ins[k].op].flags & _PyTRACE_CON_FUSES) ||
                 ir->ins[k].op == _PyTRACE_OP_val_FloatOperands ||
                 ir->ins[k].op == _PyTRACE_OP_val_ExactBool ||
                 ir->ins[k].op == _PyTRACE_OP_arith_EqDoubles)) {
                c->fuse_want = k;
            }
#ifdef Py_REF_DEBUG
            if (ir->ins[k].op == _PyTRACE_OP_own_Close && ir->ins[k].imm != 0) {
                _PyTraceRef v = _PyTraceV_own_Close_of(ir, k).value;
                _PyTraceCallArg args[2] = {
                    value_arg(gpr_loc(MJ_PIN_TSTATE)),
                    value_arg(c->loc[v]),
                };
                _PyTraceCallLayout layout;
                (void)_PyTraceCodegen_Call(c, (const void *)_PyMethodJit_RefCloseNoDrain,
                                           &MJ_REF_CLOSE_SIG, args, NULL, &layout);
                continue;
            }
#endif
            int prev_colds = c->ncolds;
            _PyTraceCodegen_Lower(c, (_PyTraceRef)k);
            if (c->ncolds > prev_colds && !c->failed) {
                uint8_t nodrain = (ir->ins[k].op == _PyTRACE_OP_own_Close &&
                                   ir->ins[k].imm != 0) ? 1 : 0;
                for (int ci = prev_colds; ci < c->ncolds; ci++) {
                    record_cold_nodrain(c, m, cold_flags, ci, nodrain);
                }
            }
        }
    }
    if (c->failed) {
        return;
    }

    /* Record label aliases for any guard/checked-op exits emitted in this block */
    for (int e = first_exit; e < c->nexits; e++) {
        uint16_t g = c->exits[e].snap;
        assert(g < b->nguards);
        int32_t tgt_bid = b->guard_targets[g];
        if (e < *exit_aliases_cap) {
            exit_aliases[e] = m->blocks[tgt_bid].label;
        }
    }

    /* Emit terminator */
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
            rex(c, 1, 0, 0, MJ_PIN_TSTATE, 0);
            _PyTraceCodegen_Byte(c, 0xF7);
            mem(c, 0, MJ_PIN_TSTATE, NO_INDEX, 1,
                (int32_t)offsetof(PyThreadState, eval_breaker));
            imm32(c, (int32_t)_PY_EVAL_EVENTS_MASK);
            jcc(c, CC_NE, se->poll_lbl);
            /* 2. 5-byte OSR gate (NOP5 until trace/test linked -> jmp L_osr_w).
             * Placed before the backedge counter so a linked or armed trace
             * enters directly without decrementing the counter or hitting
             * _PyEval_JitTraceHot (critical under PYTHON_TRACE=exits). */
            se->gate_off = c->len;
            bytes(c, MJ_NOP5, sizeof(MJ_NOP5));
            /* 3. Backedge counter decrement */
            _PyTraceSlot *slot = m->unit->sites[b->site_idx].slot;
            mov_imm(c, R11, (int64_t)(uintptr_t)slot);
            rex(c, 0, 0, 0, R11, 0);
            _PyTraceCodegen_Byte(c, 0xFF);
            mem(c, 1, R11, NO_INDEX, 1, 0);     // dec dword [r11]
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
            tramps->used |= TRAMP_INTERPRET;
            jmp(c, tramps->tramp_interpret);
            break;
        case MJ_TERM_EXIT_MISS:
            mov_word_idx(c, R10, b->exit_word);
            tramps->used |= TRAMP_MISS;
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
            tramps->used |= TRAMP_RAISE;
            jmp(c, tramps->tramp_raise);
            break;
        case MJ_TERM_EXIT_REDIRECT:
            tramps->used |= TRAMP_REDIRECT;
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
                tramps->used |= TRAMP_DISPATCH;
                jmp(c, tramps->tramp_dispatch);
            }
            break;
        }
        case MJ_TERM_NONE:
            Py_UNREACHABLE();
    }
}

static void
mj_block_succs(const MJBlock *b, int32_t out[MJ_MAX_CASES], int *nout)
{
    int n = 0;
    switch (b->term) {
        case MJ_TERM_JUMP:
        case MJ_TERM_JUMP_WARM:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
            if (b->succ[0] >= 0) {
                out[n++] = b->succ[0];
            }
            break;
        case MJ_TERM_BRANCH:
            if (b->succ[0] >= 0) {
                out[n++] = b->succ[0];
            }
            if (b->succ[1] >= 0) {
                out[n++] = b->succ[1];
            }
            break;
        case MJ_TERM_CASES:
            for (int ci = 0; ci < b->ncases; ci++) {
                if (b->succ[ci] >= 0) {
                    out[n++] = b->succ[ci];
                }
            }
            break;
        default:
            break;
    }
    *nout = n;
}

static int
mj_is_empty_jump(const MJMethod *m, int32_t bid)
{
    if (bid < 0) {
        return 0;
    }
    const MJBlock *b = &m->blocks[bid];
    return b->ir->nins == 0 && !b->has_body_gate &&
           b->term == MJ_TERM_JUMP && b->succ[0] >= 0 && b->succ[0] != bid;
}

static int32_t
mj_resolve_empty(const MJMethod *m, int32_t bid)
{
    int32_t slow = bid, fast = bid;
    while (mj_is_empty_jump(m, fast)) {
        fast = m->blocks[fast].succ[0];
        if (!mj_is_empty_jump(m, fast)) {
            return fast;
        }
        fast = m->blocks[fast].succ[0];
        slow = m->blocks[slow].succ[0];
        if (fast == slow) {
            return bid;
        }
    }
    return fast;
}

static void
mj_thread_empty_jumps(MJMethod *m)
{
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            m->winfo[w].entry_block = mj_resolve_empty(m, m->winfo[w].entry_block);
        }
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        MJBlock *b = &m->blocks[bi];
        switch (b->term) {
            case MJ_TERM_JUMP:
            case MJ_TERM_JUMP_WARM:
            case MJ_TERM_TAKE_ARGS:
            case MJ_TERM_SPEND_ARGS:
                b->succ[0] = mj_resolve_empty(m, b->succ[0]);
                break;
            case MJ_TERM_BRANCH:
                b->succ[0] = mj_resolve_empty(m, b->succ[0]);
                b->succ[1] = mj_resolve_empty(m, b->succ[1]);
                break;
            case MJ_TERM_CASES:
                for (int ci = 0; ci < b->ncases; ci++) {
                    b->succ[ci] = mj_resolve_empty(m, b->succ[ci]);
                }
                break;
            default:
                break;
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            b->guard_targets[g] = mj_resolve_empty(m, b->guard_targets[g]);
        }
    }
}

size_t
_PyMethodJit_EmitMethod(MJMethod *m)
{
    /* Bypass empty fallthrough blocks before reachability and placement */
    mj_thread_empty_jumps(m);

    uint32_t nb = m->nblocks;
    uint8_t *reachable = _PyTraceZone_Alloc(&m->zone, (size_t)nb);
    uint8_t *hot_reach = _PyTraceZone_Alloc(&m->zone, (size_t)nb);
    uint32_t *bfs_q = _PyTraceZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    if (reachable == NULL || hot_reach == NULL || bfs_q == NULL) {
        return 0;
    }
    memset(reachable, 0, (size_t)nb);
    memset(hot_reach, 0, (size_t)nb);

    /* Reachability BFS from every lowered word's entry block */
    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            uint32_t eb = (uint32_t)m->winfo[w].entry_block;
            if (!reachable[eb]) {
                reachable[eb] = 1;
                bfs_q[qt++] = eb;
            }
        }
    }
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        mj_block_succs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            uint32_t s = (uint32_t)succs[i];
            if (!reachable[s]) {
                reachable[s] = 1;
                bfs_q[qt++] = s;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            uint32_t s = (uint32_t)b->guard_targets[g];
            if (!reachable[s]) {
                reachable[s] = 1;
                bfs_q[qt++] = s;
            }
        }
    }

    /* Hot-only BFS: any block only reachable via cold blocks becomes cold */
    qh = qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].entry_block >= 0) {
            uint32_t eb = (uint32_t)m->winfo[w].entry_block;
            if (!m->blocks[eb].is_cold && !hot_reach[eb]) {
                hot_reach[eb] = 1;
                bfs_q[qt++] = eb;
            }
        }
    }
    while (qh < qt) {
        uint32_t bi = bfs_q[qh++];
        const MJBlock *b = &m->blocks[bi];
        int32_t succs[MJ_MAX_CASES];
        int ns = 0;
        mj_block_succs(b, succs, &ns);
        for (int i = 0; i < ns; i++) {
            uint32_t s = (uint32_t)succs[i];
            if (!m->blocks[s].is_cold && !hot_reach[s]) {
                hot_reach[s] = 1;
                bfs_q[qt++] = s;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            uint32_t s = (uint32_t)b->guard_targets[g];
            if (!m->blocks[s].is_cold && !hot_reach[s]) {
                hot_reach[s] = 1;
                bfs_q[qt++] = s;
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reachable[bi] && !hot_reach[bi]) {
            m->blocks[bi].is_cold = 1;
        }
    }
    m->reachable = reachable;

    BlockAlloc *ballocs = _PyTraceZone_Alloc(&m->zone, (size_t)nb * sizeof(BlockAlloc));
    if (ballocs == NULL) {
        return 0;
    }
    memset(ballocs, 0, (size_t)nb * sizeof(BlockAlloc));

    ConstPool cpool = {0};
    uint32_t max_out = 0, max_spills = 0, max_area = 0, max_slots = 0, max_live = 0;
    int total_exits = 0;

    /* Helper calls that may run */
    uint32_t drain_out = sig_out_bytes(&DRAIN_SIG);
    uint32_t take_out = sig_out_bytes(&TAKE_ARGS_SIG);
    uint32_t spend_out = sig_out_bytes(&SPEND_ARGS_SIG);
    if (drain_out == UINT32_MAX || take_out == UINT32_MAX || spend_out == UINT32_MAX) {
        return 0;
    }
    max_out = Py_MAX(drain_out, Py_MAX(take_out, spend_out));

    char msg[128] = "";
    _PyTraceIR dummy_ir = {.zone = &m->zone};
    _PyTraceCodegen c;
    memset(&c, 0, sizeof(c));
    c.ir = &dummy_ir;
    c.msg = msg;
    c.msg_size = sizeof(msg);
    c.method_jit = 1;
    c.has_facts = 0;
    c.linear_fuse = 1;
    c.fuse_want = _PyTRACE_NO_REF;
    c.fused_value = _PyTRACE_NO_REF;
    c.reserved_gprs = BIT(MJ_PIN_TSTATE) | BIT(MJ_PIN_FRAME);
    c.pinned_thread = (uint8_t)(MJ_PIN_TSTATE + 1);
    c.pinned_frame = (uint8_t)(MJ_PIN_FRAME + 1);

    int has_any_call = 0;
    MJHonestyState honesty = {0};
    /* ---- Pass 1: per-block register allocation & frame sizing ----------- */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (!reachable[bi]) {
            continue;
        }
        MJBlock *b = &m->blocks[bi];
        BlockAlloc *ba = &ballocs[bi];
        const _PyTraceIR *ir = b->ir;
        uint32_t nins = ir->nins;
        total_exits += (int)b->nguards;

        uint32_t blk_slots = 0;
        for (uint32_t k = 0; k < nins; k++) {
            const _PyTraceIns *ins = &ir->ins[k];
            if (ins->op == _PyTRACE_OP_trace_Slot) {
                int64_t sz = _PyTraceV_trace_Slot_in(ir, ins).size;
                if (sz > 0) {
                    blk_slots += (uint32_t)_Py_SIZE_ROUND_UP(sz, 16);
                }
            }
            if (mj_ref_debug_op_calls(ins->op)) {
                has_any_call = 1;
            }
            const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
            if (info->lowering == _PyTRACE_LOWER_CALL) {
                has_any_call = 1;
                uint32_t need = sig_out_bytes(&info->csig);
                if (need == UINT32_MAX) {
                    return 0;
                }
                if (need > max_out) {
                    max_out = need;
                }
                if (info->area > max_area) {
                    max_area = info->area;
                }
                mj_honesty_note_op(&honesty, info);
            }
        }
        if (b->term == MJ_TERM_TAKE_ARGS || b->term == MJ_TERM_SPEND_ARGS) {
            has_any_call = 1;
        }
        if (b->term == MJ_TERM_CASES) {
            has_any_call = 1;
            const _PyTraceOpInfo *info = &_PyTrace_Ops[b->call_op];
            uint32_t need = sig_out_bytes(&info->csig);
            if (need == UINT32_MAX) {
                return 0;
            }
            if (need > max_out) {
                max_out = need;
            }
            uint32_t a = info->area;
            if (info->out == _PyTRACE_OUT_SLOT && a < 8) {
                a = 8;
            }
            if (a > max_area) {
                max_area = a;
            }
            mj_honesty_note_op(&honesty, info);
        }
        if (blk_slots > max_slots) {
            max_slots = blk_slots;
        }

        if (nins == 0) {
            continue;
        }

        ba->end = _PyTraceZone_Alloc(&m->zone, (size_t)nins * sizeof(uint32_t));
        ba->uses = _PyTraceZone_Alloc(&m->zone, (size_t)nins * sizeof(uint16_t));
        ba->loc = _PyTraceZone_Alloc(&m->zone, (size_t)nins * sizeof(_PyTraceLoc));
        if (ba->end == NULL || ba->uses == NULL || ba->loc == NULL) {
            return 0;
        }
        memset(ba->uses, 0, (size_t)nins * sizeof(uint16_t));

        c.ir = ir;
        c.end = ba->end;
        c.uses = ba->uses;
        c.loc = ba->loc;
        c.cur = NULL;
        c.consts = NULL;
        c.const_label = NULL;
        c.nconsts = 0;
        c.nspills = 0;
        c.holds = NULL;
        c.nholds = 0;
        c.loop = UINT32_MAX;

        _PyTraceAlloc_Intervals(&c);
        extend_term_uses(&c, b);
        _PyTraceAlloc_Allocate(&c);
        if (c.failed) {
            return 0;
        }
        ba->cur = c.cur;
        ba->holds = c.holds;
        ba->nholds = c.nholds;
        ba->nspills = c.nspills;
        if (c.nspills > max_spills) {
            max_spills = c.nspills;
        }
        if (c.nholds > max_live) {
            max_live = c.nholds;
        }

        /* Remap block-local constant indices into method-wide ConstPool */
        for (uint32_t k = 0; k < nins; k++) {
            if (ba->loc[k].where == _PyTRACE_LOC_CONST) {
                uint16_t gi = const_pool_add(&m->zone, &cpool, c.consts[ba->loc[k].spill]);
                if (gi == UINT16_MAX) {
                    return 0;
                }
                ba->loc[k].spill = gi;
            }
        }
    }

    /* ---- Compute method-wide stack frame layout ------------------------- */
    int npushes = _Py_popcount32(mj_saved_registers());
    uint32_t spills_off = max_out + _PyTRACE_FRAME_SPILLS;
    uint32_t area_off = spills_off + 8 * max_spills;
    max_area = mj_honesty_min_area(&honesty, max_area);
    uint32_t slots_off = (max_spills == 0 && max_area == 0)
        ? max_out
        : (uint32_t)_Py_SIZE_ROUND_UP(area_off + max_area, 16);
    uint32_t tpl_off = (uint32_t)_Py_SIZE_ROUND_UP(slots_off + max_slots, 16);
    uint32_t raw_frame = (uint32_t)_Py_SIZE_ROUND_UP(tpl_off + 8 * m->max_tpl_slots, 16);
    uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)npushes;
    uint32_t frame_size = (!has_any_call && raw_frame == 0)
        ? 0
        : (uint32_t)_Py_SIZE_ROUND_UP(above + raw_frame, 16) - above;
    if (above + frame_size > MJ_MAX_FRAME) {
        return 0;
    }
    m->frame_size = frame_size;

    /* Setup codegen context for Pass 2 */
    c.ir = &dummy_ir;
    c.npushes = npushes;
    c.out_bytes = max_out;
    c.frame_size = frame_size;
    c.area_off = area_off;
    c.area_size = max_area;
    c.slots_off = slots_off;
    c.slots_size = max_slots;
    c.tpl_off = tpl_off;
    c.consts = cpool.vals;
    c.const_label = cpool.labels;
    c.nconsts = cpool.n;
    c.max_exits = total_exits + 64;
    if (max_live > 0) {
        c.live = _PyTraceZone_Alloc(&m->zone, (size_t)max_live * sizeof(uint32_t));
        if (c.live == NULL) {
            return 0;
        }
    }

    int exit_aliases_cap = c.max_exits;
    int *exit_aliases = _PyTraceZone_Alloc(&m->zone, (size_t)exit_aliases_cap * sizeof(int));
    uint32_t *body_gate_off = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    uint32_t *divert_stub_off = PyMem_RawMalloc((size_t)m->nwords * sizeof(uint32_t));
    uint32_t *entry_off = _PyTraceZone_Alloc(&m->zone, (size_t)m->nwords * sizeof(uint32_t));
    MJSiteEmit *site_emits = m->nsites
        ? _PyTraceZone_Alloc(&m->zone, (size_t)m->nsites * sizeof(MJSiteEmit))
        : NULL;
    if (exit_aliases == NULL || body_gate_off == NULL || divert_stub_off == NULL ||
        entry_off == NULL || (m->nsites && site_emits == NULL)) {
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        return 0;
    }
    for (int i = 0; i < exit_aliases_cap; i++) {
        exit_aliases[i] = -1;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        body_gate_off[w] = UINT32_MAX;
        divert_stub_off[w] = UINT32_MAX;
        entry_off[w] = UINT32_MAX;
    }

    /* Order reachable blocks: greedy fallthrough hot chains in word order, then cold */
    uint32_t *order = _PyTraceZone_Alloc(&m->zone, (size_t)nb * sizeof(uint32_t));
    uint8_t *placed = _PyTraceZone_Alloc(&m->zone, (size_t)nb);
    if (order == NULL || placed == NULL) {
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        return 0;
    }
    memset(placed, 0, (size_t)nb);
    for (uint32_t bi = 0; bi < nb; bi++) {
        m->blocks[bi].label = reachable[bi] ? _PyTraceCodegen_NewLabel(&c) : -1;
    }
    uint32_t nhot = 0;
    uint32_t hot_dispatch_count = 0;
    int32_t w0_entry_block =
        (m->nwords > 0 && m->winfo[0].is_head && m->winfo[0].lowered)
        ? m->winfo[0].entry_block : -1;
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t bi_start = (pass == 0 && w0_entry_block >= 0) ? (uint32_t)w0_entry_block : 0;
        uint32_t bi_end = (pass == 0) ? (w0_entry_block >= 0 ? (uint32_t)w0_entry_block + 1 : 0) : nb;
        for (uint32_t bi = bi_start; bi < bi_end; bi++) {
            if (!reachable[bi] || m->blocks[bi].is_cold || placed[bi]) {
                continue;
            }
            int32_t cur = (int32_t)bi;
            while (cur >= 0 && reachable[cur] && !m->blocks[cur].is_cold && !placed[cur]) {
                placed[cur] = 1;
                order[nhot++] = (uint32_t)cur;
                const MJBlock *cb = &m->blocks[cur];
                if (cb->term == MJ_TERM_EXIT_DISPATCH) {
                    hot_dispatch_count++;
                }
                int32_t nxt = -1;
                if (cb->term == MJ_TERM_JUMP || cb->term == MJ_TERM_TAKE_ARGS ||
                    cb->term == MJ_TERM_SPEND_ARGS) {
                    nxt = cb->succ[0];
                }
                else if (cb->term == MJ_TERM_BRANCH) {
                    /* Prefer unplaced hot non-entry internal block, else succ[0] or succ[1] */
                    if (cb->succ[0] >= 0 && !m->blocks[cb->succ[0]].is_cold && !placed[cb->succ[0]]) {
                        nxt = cb->succ[0];
                    }
                    else if (cb->succ[1] >= 0 && !m->blocks[cb->succ[1]].is_cold && !placed[cb->succ[1]]) {
                        nxt = cb->succ[1];
                    }
                }
                else if (cb->term == MJ_TERM_CASES && cb->ncases > 0 &&
                         cb->succ[0] >= 0 && !m->blocks[cb->succ[0]].is_cold && !placed[cb->succ[0]]) {
                    nxt = cb->succ[0];
                }
                cur = nxt;
            }
        }
    }
    int inline_hot_dispatch = (hot_dispatch_count == 1);
    uint32_t norder = nhot;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (reachable[bi] && m->blocks[bi].is_cold) {
            order[norder++] = bi;
        }
    }

    MJTrampolines tramps = {
        .shared_prologue = _PyTraceCodegen_NewLabel(&c),
        .tramp_interpret = _PyTraceCodegen_NewLabel(&c),
        .tramp_diverted  = _PyTraceCodegen_NewLabel(&c),
        .tramp_miss      = _PyTraceCodegen_NewLabel(&c),
        .tramp_dispatch  = _PyTraceCodegen_NewLabel(&c),
        .tramp_trace_hot = _PyTraceCodegen_NewLabel(&c),
        .tramp_redirect  = _PyTraceCodegen_NewLabel(&c),
        .tramp_raise     = _PyTraceCodegen_NewLabel(&c),
    };

    /* ---- Pass 2: emit code ---------------------------------------------- */
    int needs_prologue = mj_needs_shared_prologue(&c);
    int w0_inline = (w0_entry_block >= 0 && nhot > 0 &&
                     order[0] == (uint32_t)w0_entry_block);
    int inline_rest_prologues = (c.npushes == 0 && above + c.frame_size <= 4096u);

    /* 1. Entry 0 direct fallthrough (or shared prologue fallback when w0 is
     * not lowered/hot).  Placing w0's entry + prologue directly before B0
     * eliminates lea + jmp + indirect jmp rax on every Python call. */
    if (w0_inline) {
        entry_off[0] = c.len;
        bytes(&c, MJ_ENDBR64_BYTES, sizeof(MJ_ENDBR64_BYTES));
        if (needs_prologue) {
            emit_prologue_body(&c);
        }
        /* Ensure >= 5 bytes after endbr64 before B0's label so diverting w0
         * (patching 5-byte jmp at entries[0] + 4) never overlaps B0. */
        uint32_t after = c.len - (entry_off[0] + 4);
        if (after == 0) {
            bytes(&c, MJ_NOP5, sizeof(MJ_NOP5));
        }
        else {
            while (after < 5) {
                _PyTraceCodegen_Byte(&c, 0x90);
                after++;
            }
        }
    }
    else if (needs_prologue) {
        emit_shared_prologue(&c, tramps.shared_prologue);
    }

    /* 2. Hot blocks */
    MJColdFlags cold_flags = {0};
    for (uint32_t oi = 0; oi < nhot && !c.failed; oi++) {
        uint32_t bi = order[oi];
        int32_t next_bid = (oi + 1 < nhot) ? (int32_t)order[oi + 1] : -1;
        emit_block(&c, m, &m->blocks[bi], &ballocs[bi], &tramps, next_bid,
                   inline_hot_dispatch, body_gate_off, site_emits, &cold_flags,
                   exit_aliases, &exit_aliases_cap);
    }
    uint32_t hot_bytes = c.len;

    /* 3. Cold blocks */
    for (uint32_t oi = nhot; oi < norder && !c.failed; oi++) {
        uint32_t bi = order[oi];
        int32_t next_bid = (oi + 1 < norder) ? (int32_t)order[oi + 1] : -1;
        emit_block(&c, m, &m->blocks[bi], &ballocs[bi], &tramps, next_bid,
                   0, body_gate_off, site_emits, &cold_flags,
                   exit_aliases, &exit_aliases_cap);
    }

    /* 4. Deferred cold closes */
    c.ir = &dummy_ir;
    if (!c.failed) {
        emit_mj_cold_closes(&c, &cold_flags);
    }

    /* 5. Per-word cold divert stubs (for words owning an internal body_gate) */
    for (uint32_t w = 0; w < m->nwords && !c.failed; w++) {
        if (body_gate_off[w] == UINT32_MAX) {
            continue;
        }
        divert_stub_off[w] = c.len;
        mov_word_idx(&c, R10, w);
        tramps.used |= TRAMP_DIVERTED;
        jmp(&c, tramps.tramp_diverted);
    }
    /* Propagate EBB head body_gate and divert_stub to merged words that need a
     * gate so _PyMethodJit_DivertWord(unit, next_w) diverts the EBB head cleanly
     * to _PyEval_JitDiverted(w_head). */
    for (uint32_t w = 0; w < m->nwords && !c.failed; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered &&
            m->winfo[w].needs_gate && m->winfo[w].gate_word != w) {
            uint32_t gw = m->winfo[w].gate_word;
            assert(gw < m->nwords && body_gate_off[gw] != UINT32_MAX &&
                   divert_stub_off[gw] != UINT32_MAX);
            body_gate_off[w] = body_gate_off[gw];
            divert_stub_off[w] = divert_stub_off[gw];
        }
    }

    /* 6. Per-site Jump.Warm cold stubs (poll, trace_hot, OSR trampoline) */
    for (uint32_t k = 0; k < m->nsites && !c.failed; k++) {
        MJSiteEmit *se = &site_emits[k];
        /* Poll slow path: run Jump.Warm in evaluator */
        _PyTraceCodegen_Bind(&c, se->poll_lbl);
        mov_word_idx(&c, R10, se->word);
        tramps.used |= TRAMP_INTERPRET;
        jmp(&c, tramps.tramp_interpret);
        /* TraceHot slow path */
        _PyTraceCodegen_Bind(&c, se->hot_lbl);
        mov_word_idx(&c, R10, se->target);
        mov_imm(&c, R11, (int64_t)(uintptr_t)m->unit->sites[k].slot);
        tramps.used |= TRAMP_TRACE_HOT;
        jmp(&c, tramps.tramp_trace_hot);
        /* OSR trampoline: pop method-JIT frame and jump via patchable rel32 */
        se->tramp_off = c.len;
        mov_rr(&c, TAIL_ARG(0), MJ_PIN_TSTATE);
        mov_rr(&c, TAIL_ARG(1), MJ_PIN_FRAME);
        mov_imm(&c, TAIL_ARG(2), (int64_t)(uintptr_t)&m->words[se->target]);
        mov_word_idx(&c, TAIL_ARG(3), 0);
        emit_mj_epilogue(&c);
        _PyTraceCodegen_Byte(&c, 0xE9);
        se->jump_off = c.len;
        rel32_to(&c, -1, (uintptr_t)_PyEval_JitDispatch);
        emit_mj_epilogue_cfi_restore(&c);
    }

    /* 7. Shared exit trampolines (emit only those referenced by this unit) */
    if (tramps.used & TRAMP_INTERPRET) {
        emit_tramp_word(&c, tramps.tramp_interpret, (const void *)_PyEval_JitInterpret);
    }
    if (tramps.used & TRAMP_DIVERTED) {
        emit_tramp_word(&c, tramps.tramp_diverted, (const void *)_PyEval_JitDiverted);
    }
    if (tramps.used & TRAMP_MISS) {
        emit_tramp_word(&c, tramps.tramp_miss, (const void *)_PyEval_JitMiss);
    }
    if (tramps.used & TRAMP_DISPATCH) {
        emit_tramp_dispatch(&c, tramps.tramp_dispatch);
    }
    if (tramps.used & TRAMP_TRACE_HOT) {
        emit_tramp_trace_hot(&c, tramps.tramp_trace_hot);
    }
    if (tramps.used & TRAMP_REDIRECT) {
        emit_tramp_redirect(&c, tramps.tramp_redirect);
    }
    if (tramps.used & TRAMP_RAISE) {
        emit_tramp_raise(&c, tramps.tramp_raise);
    }

    /* 8. External entry stubs (restore CIE initial rule: CFA = rsp + 8,
     * rip at CFA - 8, no callee-saved regs saved). */
    if (needs_prologue) {
        cfi(&c, _PyTRACE_CFI_RESTORE, 0, 0);
        if (w0_inline && !inline_rest_prologues) {
            emit_shared_prologue(&c, tramps.shared_prologue);
            cfi(&c, _PyTRACE_CFI_RESTORE, 0, 0);
        }
    }
    uint32_t interpret_stub_off = UINT32_MAX;
    for (uint32_t w = 0; w < m->nwords && !c.failed; w++) {
        if (w == 0 && w0_inline) {
            continue;
        }
        if (!m->winfo[w].is_head) {
            continue;
        }
        if (!m->winfo[w].lowered) {
            if (interpret_stub_off == UINT32_MAX) {
                interpret_stub_off = c.len;
                bytes(&c, MJ_ENDBR64_BYTES, sizeof(MJ_ENDBR64_BYTES));
                jmp_abs(&c, (const void *)_PyEval_JitInterpret);
            }
            entry_off[w] = interpret_stub_off;
            continue;
        }
        entry_off[w] = c.len;
        bytes(&c, MJ_ENDBR64_BYTES, sizeof(MJ_ENDBR64_BYTES));
        if (!needs_prologue) {
            jmp(&c, m->blocks[m->winfo[w].entry_block].label);
        }
        else if (inline_rest_prologues) {
            if (c.frame_size > 0) {
                cfi(&c, _PyTRACE_CFI_REMEMBER, 0, 0);
                alu_imm(&c, 5, RSP, (int32_t)c.frame_size);
                cfi(&c, _PyTRACE_CFI_OFFSET_CFA, 0, above + c.frame_size);
            }
            mov_rr(&c, MJ_PIN_TSTATE, TAIL_ARG(0));
            mov_rr(&c, MJ_PIN_FRAME, TAIL_ARG(1));
            jmp(&c, m->blocks[m->winfo[w].entry_block].label);
            if (c.frame_size > 0) {
                cfi(&c, _PyTRACE_CFI_RESTORE, 0, 0);
            }
        }
        else {
            /* lea rax, [rip + L_body_w] (7 bytes) */
            _PyTraceCodegen_Byte(&c, 0x48);
            _PyTraceCodegen_Byte(&c, 0x8D);
            _PyTraceCodegen_Byte(&c, 0x05);
            rel32_to(&c, m->blocks[m->winfo[w].entry_block].label, 0);
            /* jmp L_shared_prologue (5 bytes) */
            jmp(&c, tramps.shared_prologue);
        }
    }

    /* 9. Constant pool */
    _PyTraceTarget_Constants(&c);

    if (c.failed) {
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        return 0;
    }

#ifndef NDEBUG
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head && m->winfo[w].lowered && m->winfo[w].needs_gate) {
            assert(body_gate_off[w] != UINT32_MAX);
            assert(divert_stub_off[w] != UINT32_MAX);
        }
    }
#endif

    /* Resolve exit label aliases */
    for (int e = 0; e < c.nexits; e++) {
        if (e < exit_aliases_cap && exit_aliases[e] >= 0) {
            c.labels[c.exits[e].label] = c.labels[exit_aliases[e]];
        }
    }

    uint32_t cold_bytes = c.len - hot_bytes;
    size_t entries_off = _Py_SIZE_ROUND_UP(c.len, 8);
    size_t code_and_table = entries_off + (size_t)m->nwords * sizeof(void *);

    /* ---- Build DWARF .eh_frame ----------------------------------------- */
    size_t eh_bound = 256 + (size_t)c.ncfi * 16;
    uint8_t *eh_buf = PyMem_RawMalloc(eh_bound);
    if (eh_buf == NULL) {
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        return 0;
    }
    size_t eh_size = write_eh_frame(&c, eh_buf, code_and_table);
    assert(eh_size <= eh_bound);
    size_t frame_offset = _Py_SIZE_ROUND_UP(code_and_table, 8);

    /* ---- Allocate W^X code block, copy, patch, and seal ---------------- */
    _PyJitUnit *unit = m->unit;
    if (_PyJitMemory_Alloc(frame_offset + eh_size, &unit->code) < 0) {
        PyMem_RawFree(eh_buf);
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        return 0;
    }
    uint8_t *base = unit->code.start;
    memset(base, 0xCC, frame_offset);
    memcpy(base, c.code, c.len);

    for (int i = 0; i < c.nfixups; i++) {
        const _PyTraceFixup *f = &c.fixups[i];
        uintptr_t target = f->label >= 0
            ? (uintptr_t)(base + c.labels[f->label])
            : f->target;
        assert(f->label < 0 || c.labels[f->label] != UINT32_MAX);
        if (_PyTraceTarget_Patch(base, f, target) < 0) {
            _PyJitMemory_Free(&unit->code);
            PyMem_RawFree(eh_buf);
            PyMem_RawFree(body_gate_off);
            PyMem_RawFree(divert_stub_off);
            return 0;
        }
    }

    /* Populate entry table and unit->arms */
    const void **table = (const void **)(base + entries_off);
    for (uint32_t w = 0; w < m->nwords; w++) {
        table[w] = (const void *)_PyEval_JitBadEntry;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        if (m->winfo[w].lowered) {
            unit->arms[w] = m->winfo[w].handler;
            table[w] = (const void *)(base + entry_off[w]);
        }
        else {
            unit->arms[w] = 0;
            table[w] = (const void *)(base + entry_off[w]);
        }
    }

    /* Populate OSR _PyTraceSite pointers */
    for (uint32_t k = 0; k < m->nsites; k++) {
        MJSiteEmit *se = &site_emits[k];
        unit->sites[k].jump = base + se->jump_off;
        unit->sites[k].gate = base + se->gate_off;
        unit->sites[k].trampoline = base + se->tramp_off;
    }

    /* Copy .eh_frame and seal */
    memcpy(base + frame_offset, eh_buf, eh_size);
    PyMem_RawFree(eh_buf);
    if (_PyJitMemory_Seal(&unit->code) < 0) {
        _PyJitMemory_Free(&unit->code);
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        return 0;
    }

    /* Attach method-JIT metadata for diversion */
    MJUnitMeta *meta = PyMem_RawMalloc(sizeof(MJUnitMeta));
    if (meta == NULL) {
        _PyJitMemory_Free(&unit->code);
        PyMem_RawFree(body_gate_off);
        PyMem_RawFree(divert_stub_off);
        return 0;
    }
    meta->nwords = m->nwords;
    meta->body_gate_off = body_gate_off;
    meta->divert_stub_off = divert_stub_off;
    unit->method_meta = meta;
    unit->entries = (const void *const *)table;
    unit->hot_bytes = hot_bytes;
    unit->cold_bytes = cold_bytes;
    return frame_offset;
}

#endif  /* _PY_JIT_SUPPORTED */
