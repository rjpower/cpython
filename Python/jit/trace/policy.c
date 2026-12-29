/*
 * Trace-JIT admission, code-byte budget, backoff, and retirement policy
 * (_PyTracePolicy_*) consulted by manager.c, record.c, tree.c, and reduce.c.
 *
 * Enforces a single-pass pre-admission loop filter (using authoritative
 * _PyTraceSite.trip_source evidence), a sharp post-optimization IR positive-ROI
 * gate (unboxed numeric, indexed container, or frameless pure-Python inlined
 * loops with zero residual Python calls), a single post-compile code-size cap,
 * stop-admitting global and per-tree trace code budgets, a unified doubling
 * cooldown schedule graduating to permanent blacklist + OSR gate bypass on the
 * second failure, and two deterministic tree-retirement checkpoints (64-exit
 * probation and 256-exit steady-state).
 *
 * Entry storage and OSR site patching live in manager.c; side-trace tree
 * linking lives in tree.c.
 */

#include "Python.h"
#include "pycore_code.h"            // _PyCode_GetExec()
#include "pycore_dict.h"            // _PyDictIterObject
#include "pycore_feedback.h"        // FB_MEGA, FB_POLY, _PyFbCall, _PyFb_PolyOf()
#include "pycore_function.h"        // _PyFunction_IsVersionValid()
#include "pycore_honesty.h"         // Py_HONESTY_SCOPES
#include "pycore_interpframe.h"     // _PyFrame_NumSlotsForCodeObject()
#include "pycore_jit.h"             // _PyJIT_OFF
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_range.h"           // _PyRangeIterObject
#include "pycore_rop_metadata.h"    // ROP_HANDLER_Call_Generic, ROP_FAMILY_ForIter
#include "pycore_setobject.h"       // _PySetIterObject
#include "pycore_value.h"           // PyValue_IsTaggedIndex(), PyValue_UntagIndex()
#define PYJIT_ALLOW_TRACE_MANAGER_IMPL 1
#include "manager_impl.h"
#include "jit_ir.h"                 // _PyJitIR, _PyJit_Ops, _PyJitOp_TransfersCallHomes()
#include "jit_policy.h"             // _PyJitPolicy_AllowTraceRoot()
#include "jit_trace_target.h"       // _PyTraceTarget_LinkMethodExit()

#include <inttypes.h>
#include <string.h>

#ifdef _PY_JIT_SUPPORTED

/* ---- Policy thresholds & limits ---- */

#define _PyTRACE_MIN_MEAN_TRIP_TOP          18u
#define _PyTRACE_MIN_MEAN_TRIP_SEVERE_TOP   12u
#define _PyTRACE_MIN_MEAN_TRIP_NESTED       8u
#define _PyTRACE_MIN_MEAN_TRIP_SEVERE_NEST  4u
#define _PyTRACE_MAX_SHORT_TRIP_WINDOWS     2u
#define _PyTRACE_MAX_LOOP_WORDS             128u
#define _PyTRACE_MAX_LOOP_BRANCHES          10u
#define _PyTRACE_MAX_DISPATCH_BACKEDGES     4u
#define _PyTRACE_MAX_DISPATCH_BRANCHES      5u
#define _PyTRACE_MAX_PATH_FANOUT            6u
#define _PyTRACE_MAX_POLY_SITES             3u
#define _PyTRACE_PRE_ADMIT_MAX_INLINE_WORDS 96u
#define _PyTRACE_FORITER_NESTED_MIN_LEN     8
#define _PyTRACE_FORITER_TOP_MIN_LEN        20
#define _PyTRACE_FORITER_MAX_IDX_SHORT      3u
#define _PyTRACE_FORITER_RANGE_DEFER_LIMIT  4u
#define _PyTRACE_FORITER_MAX_RANGE_SHORT    5u

#define _PyTRACE_DEFAULT_RESIDUAL_RETRIES   3
#define _PyTRACE_DEFAULT_MAX_INLINE_DEPTH   4
#define _PyTRACE_DEFAULT_MAX_INLINE_CODES   6
#define _PyTRACE_PEEL_MAX_INS               4000u
#define _PyTRACE_PEEL_FLUSH_MAX_INS         900u

/* Assertion builds with honesty scopes emit ~95B per C helper call; scale the
 * single post-compile code-size cap so release-sized roots stay admitted. */
#ifdef Py_HONESTY_SCOPES
#  define _PyTRACE_CODE_LEN_SCALE           2u
#else
#  define _PyTRACE_CODE_LEN_SCALE           1u
#endif
#define _PyTRACE_MAX_ROOT_CODE_LEN          (24576u * _PyTRACE_CODE_LEN_SCALE)
#define _PyTRACE_MAX_NUMERIC_ROOT_CODE_LEN  (36864u * _PyTRACE_CODE_LEN_SCALE)
#define _PyTRACE_ROI_UNBOXED_KERNEL_OPS     4u
#define _PyTRACE_ROI_CONTAINER_FAST_OPS     4u
#define _PyTRACE_ROI_MAX_C_EXT_CALLS        2u
#define _PyTRACE_ROI_INLINED_MAX_INSNS      450u
#define _PyTRACE_ROI_TIGHT_NUMERIC_INSNS    160u
#define _PyTRACE_ROI_TIGHT_CONTAINER_INSNS  120u
#define _PyTRACE_ROI_NUMERIC_INIT_OPS       6u
#define _PyTRACE_ROI_NUMERIC_INIT_INSNS     256u

#define _PyTRACE_HEAT_TREE_CODE_BUDGET      (48u * 1024u)
#define _PyTRACE_METHOD_EXIT_MIN_HITS       4u
#define _PyTRACE_METHOD_EXIT_EST_BYTES      256u
#define _PyTRACE_METHOD_EXIT_MIN_ITERS      16u

/* Unified doubling cooldown: 1st failure enters 16,384-backedge cooldown
 * (doubling on subsequent penalty steps after recovery); 2nd consecutive
 * failure graduates to permanent blacklist + immediate OSR gate bypass. */
#define _PyTRACE_COOLDOWN_BASE              16384u
#define _PyTRACE_COOLDOWN_MAX_STEP          8u
#define _PyTRACE_COOLDOWN_MAX_FAILS         2u

/* Two deterministic tree-retirement checkpoints (default heat-gated mode):
 *  - Checkpoint 1 (64 exits, probation): iters < 4 * expensive_exits
 *  - Checkpoint 2 (256 exits, steady):
 *      iters < 16 * expensive_exits + 4 * method_exits
 *              + 1 * linked_non_numeric_exits */
#define _PyTRACE_PROBATION_WINDOW           64u
#define _PyTRACE_PROBATION_EXP_ITERS        4u
#define _PyTRACE_STEADY_EXP_ITERS           16u
#define _PyTRACE_STEADY_METH_ITERS          4u
#define _PyTRACE_STEADY_LINKED_NON_NUM      1u
#define _PyTRACE_MAX_RETIREMENT_RECORDS     64u

/* ---- Diagnostics names, configuration & recorder policies ---- */

static const char *const unlink_names[_PyTRACE_UNLINK_COUNT] = {
    [_PyTRACE_UNLINK_ROOT_DEAD]        = "root_dead",
    [_PyTRACE_UNLINK_INLINED_OBSERVED] = "inlined_observed",
    [_PyTRACE_UNLINK_SUPERSEDED]       = "superseded",
    [_PyTRACE_UNLINK_EXITS]            = "exits",
    [_PyTRACE_UNLINK_HOOKED]           = "hooked",
    [_PyTRACE_UNLINK_EVICT]            = "evict",
    [_PyTRACE_UNLINK_ROOT_OBSERVED]    = "root_observed",
};

static const char *const side_state_names[_PyTRACE_SIDE_STATE_COUNT] = {
    [_PyTRACE_SIDE_INELIGIBLE]  = "ineligible",
    [_PyTRACE_SIDE_COUNTING]    = "counting",
    [_PyTRACE_SIDE_RECORDING]   = "recording",
    [_PyTRACE_SIDE_LINKED]      = "linked",
    [_PyTRACE_SIDE_BLACKLISTED] = "blacklisted",
    [_PyTRACE_SIDE_UNLINKED]    = "unlinked",
};

const char *
_PyTrace_UnlinkName(int cause)
{
    return (cause >= 0 && cause < _PyTRACE_UNLINK_COUNT) ? unlink_names[cause] : "?";
}

const char *
_PyTrace_SideStateName(int state)
{
    return (state >= 0 && state < _PyTRACE_SIDE_STATE_COUNT)
           ? side_state_names[state] : "?";
}

void
_PyTracePolicy_Init(_PyTraceManager *mgr, const _PyJitConfig *cfg)
{
    _PyTraceMode mode = (cfg->jit == _PyJIT_OFF)
                        ? _PyTRACE_OFF : (_PyTraceMode)cfg->trace_mode;
    mgr->mode = mode;
    mgr->t_loop = mode >= _PyTRACE_ALWAYS ? 1 : _PyTRACE_T_LOOP;
    mgr->t_side = mode >= _PyTRACE_ALWAYS ? 1 : _PyTRACE_T_SIDE;
    mgr->use_heat_gate = (mode == _PyTRACE_ON) ? 1 : 0;
    mgr->use_depth_scale = (mode == _PyTRACE_ON) ? 1 : 0;
    mgr->rng = 0x9E3779B9u;
    mgr->perf_map = cfg->perf_map;
    mgr->code_budget = cfg->trace_code_budget;
    mgr->code_budget_explicit = cfg->trace_code_budget_explicit;
}

void
_PyTracePolicy_Configure(_PyTraceManager *mgr, int32_t t_loop, int32_t t_side)
{
    if (mgr == NULL) {
        return;
    }
    if (t_loop >= 0) {
        mgr->t_loop = t_loop;
    }
    if (t_side >= 0) {
        mgr->t_side = t_side;
        mgr->use_heat_gate = 0;
        mgr->use_depth_scale = 0;
    }
}

int
_PyTracePolicy_IsEnabled(const _PyTraceManager *mgr)
{
    return mgr != NULL && mgr->mode != _PyTRACE_OFF;
}

uint16_t
_PyTracePolicy_MaxSides(const _PyTraceManager *mgr)
{
    return mgr->mode == _PyTRACE_ON ? _PyTRACE_MAX_SIDES : _PyTRACE_TEST_MAX_SIDES;
}

uint8_t
_PyTracePolicy_MaxSideDepth(const _PyTraceManager *mgr)
{
    return mgr->mode == _PyTRACE_ON
           ? _PyTRACE_MAX_SIDE_DEPTH : _PyTRACE_TEST_MAX_SIDE_DEPTH;
}

static inline int
is_default_mode(const PyInterpreterState *interp)
{
    return interp != NULL && interp->ceval.trace != NULL &&
           interp->ceval.trace->mode == _PyTRACE_ON;
}

int
_PyTracePolicy_CalleeMarkedResidual(PyInterpreterState *interp,
                                    const _PyCodeExec *exec)
{
    return is_default_mode(interp) &&
           exec != NULL && (exec->trace_flags & _PyTRACE_F_RESIDUAL) != 0;
}

int
_PyTracePolicy_KeepOpaqueUninlinable(PyInterpreterState *interp)
{
    return is_default_mode(interp);
}

int
_PyTracePolicy_AllowResidualRetry(PyInterpreterState *interp)
{
    return is_default_mode(interp) ? _PyTRACE_DEFAULT_RESIDUAL_RETRIES : 4;
}

int
_PyTracePolicy_MaxInlineDepth(PyInterpreterState *interp)
{
    return is_default_mode(interp) ? _PyTRACE_DEFAULT_MAX_INLINE_DEPTH : _PyTrace_MAX_DEPTH;
}

int
_PyTracePolicy_MaxInlineCodes(PyInterpreterState *interp)
{
    return is_default_mode(interp) ? _PyTRACE_DEFAULT_MAX_INLINE_CODES : _PyTrace_MAX_CODES;
}

static const _PyFbHeader *
word_fb_entry(const _PyIRWord *words, _PyIRWord word, int handler)
{
    if (_PyIR_FormatOf(handler)->fb != _PyIR_LOC_D) {
        return NULL;
    }
    uint32_t fb_idx = (uint32_t)IR_D(word);
    return fb_idx == IR_FB_SHARED ? NULL : _PyIR_FbEntry(words, fb_idx);
}

static uint32_t
fb_poly_arity(const _PyIRWord *words, const _PyFbHeader *fb)
{
    if (fb->state != FB_POLY || fb->poly == 0) {
        return 1u;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(words), fb);
    uint32_t occupied = 0;
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        if (poly->handler[i] != 0) {
            occupied++;
        }
    }
    return occupied >= 2u ? occupied : 1u;
}

int
_PyTracePolicy_ShouldInlineCall(PyInterpreterState *interp, int arm,
                                const _PyIRWord *words, const _PyInstr *word,
                                int depth)
{
    if (!is_default_mode(interp) ||
        (arm != ROP_HANDLER_Call_Generic && arm != ROP_HANDLER_Call_PolyExact))
    {
        return 1;
    }
    const _PyFbHeader *fb = word_fb_entry(words, word[0], arm);
    if (fb == NULL) {
        return 1;
    }
    if (fb->state == FB_MEGA) {
        return 0;
    }
    if (fb->state == FB_POLY) {
        uint32_t arity = fb_poly_arity(words, fb);
        uint32_t limit = depth > 0 ? 2u : (uint32_t)FB_POLY_SIZE;
        if (arity >= limit) {
            return 0;
        }
    }
    return 1;
}

int
_PyTracePolicy_ShouldPeel(PyInterpreterState *interp,
                          uint32_t carry_length, int carry_flushes)
{
    if (is_default_mode(interp) && carry_flushes &&
        carry_length > _PyTRACE_PEEL_FLUSH_MAX_INS)
    {
        return 0;
    }
    return carry_length <= _PyTRACE_PEEL_MAX_INS;
}

int
_PyTracePolicy_ForbidInnerLoopUnroll(PyInterpreterState *interp)
{
    return is_default_mode(interp);
}

/* ---- Per-manager policy state & window types ---- */

typedef struct {
    const _PyCompiledTrace *trace;
    uint32_t nexits;
    uint64_t *baseline;
    uint8_t *is_terminal;
} TraceNodeWindow;

typedef struct TraceTreeWindow {
    struct TraceTreeWindow *next;
    const _PyTrace *root;
    uint32_t nnodes;
    uint32_t cap_nodes;
    TraceNodeWindow *nodes;
    uint64_t win_start_iters;
    uint64_t win_start_mat_frames;
    uint64_t accum_expensive;
    uint64_t accum_terminal;
    uint32_t window_num;
    uint32_t loop_end;
    uint8_t anchor_is_for_iter;
    uint8_t is_numeric;     /* >= 4 unboxed ops, or call-free >= 1 unboxed op */
} TraceTreeWindow;

typedef struct {
    uint64_t iters;
    uint64_t linked;
    uint64_t linked_entries;
    uint64_t unlinked;
    uint64_t method_exits;
    uint64_t terminal_exits;
    uint64_t expensive_exits;
    uint64_t mat_frames;
    uint32_t dom_word;
    uint64_t dom_count;
} TraceWindowMetrics;

typedef struct {
    const char *reason;
    uint32_t window_num;
    uint64_t total_iters;
    uint64_t window_iters;
    uint64_t window_unlinked;
    uint64_t window_method;
    uint64_t window_terminal;
    uint64_t window_expensive;
    uint64_t window_linked;
    uint64_t window_mat_frames;
    uint64_t min_iters;
    uint32_t dom_word;
    uint64_t dom_count;
    uint16_t nsides;
    size_t code_bytes;
    uint8_t retired_count;
    char name[160];
} TraceRetirementRecord;

struct _PyTracePolicyState {
    TraceTreeWindow *trees;
    const _PyTrace *pending_root;
    uint8_t pending_is_numeric;
    uint32_t nretirements;
    uint64_t total_retirements;
    TraceRetirementRecord *retirements;
};

static _PyTracePolicyState *
policy_state_get(_PyTraceManager *mgr, int create)
{
    if (mgr == NULL) {
        return NULL;
    }
    if (mgr->policy_state == NULL && create) {
        mgr->policy_state = PyMem_RawCalloc(1, sizeof(*mgr->policy_state));
    }
    return mgr->policy_state;
}

static void
policy_record_pending_roi(_PyTraceManager *mgr, const _PyTrace *root,
                          const _PyTraceTierROI *roi)
{
    _PyTracePolicyState *st = policy_state_get(mgr, 1);
    if (st == NULL || roi == NULL) {
        return;
    }
    st->pending_root = root;
    st->pending_is_numeric =
        (roi->unboxed_arith_ops >= _PyTRACE_ROI_UNBOXED_KERNEL_OPS ||
         (roi->unboxed_arith_ops >= 1u && roi->c_calls == 0u)) ? 1u : 0u;
}

/* ---- Post-optimization IR positive-ROI gate & single size cap ---- */

static int
is_residual_py_call_op(uint16_t op)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (!info->new_frame && _PyJitOp_TransfersCallHomes(op)) {
        return 1;
    }
    switch (op) {
        case _PyJIT_OP_call_Native:
        case _PyJIT_OP_call_NativeEx:
        case _PyJIT_OP_call_NativeExDirect:
        case _PyJIT_OP_call_NativeSnap:
        case _PyJIT_OP_call_NativeObservedSnap:
        case _PyJIT_OP_call_NativeObservedEx:
        case _PyJIT_OP_call_ResidualGetAttr:
        case _PyJIT_OP_call_ResidualGetItem:
        case _PyJIT_OP_call_ResidualBinary:
            return 1;
        default:
            return 0;
    }
}

static int
is_unboxed_int_arith_op(uint16_t op)
{
    switch (op) {
        case _PyJIT_OP_arith_AddChecked:
        case _PyJIT_OP_arith_SubChecked:
        case _PyJIT_OP_arith_MulChecked:
        case _PyJIT_OP_arith_NegChecked:
        case _PyJIT_OP_arith_LshiftChecked:
        case _PyJIT_OP_arith_RshiftScaled:
        case _PyJIT_OP_arith_FloorDivChecked:
        case _PyJIT_OP_arith_ModScaled:
        case _PyJIT_OP_arith_AbsChecked:
        case _PyJIT_OP_arith_MinScaled:
        case _PyJIT_OP_arith_MaxScaled:
            return 1;
        default:
            return 0;
    }
}

static int
is_unboxed_arith_op(uint16_t op)
{
    if (is_unboxed_int_arith_op(op)) {
        return 1;
    }
    switch (op) {
        case _PyJIT_OP_arith_AddDoubles:
        case _PyJIT_OP_arith_SubDoubles:
        case _PyJIT_OP_arith_MulDoubles:
        case _PyJIT_OP_arith_DivDoubles:
        case _PyJIT_OP_arith_SqrtDouble:
        case _PyJIT_OP_arith_NegDouble:
        case _PyJIT_OP_arith_AbsDouble:
        case _PyJIT_OP_arith_MinDoubles:
        case _PyJIT_OP_arith_MaxDoubles:
        case _PyJIT_OP_arith_EqDoubles:
        case _PyJIT_OP_arith_LtDoubles:
        case _PyJIT_OP_arith_LeDoubles:
        case _PyJIT_OP_arith_IntToDouble:
        case _PyJIT_OP_arith_TruncDoubleToInt51:
        case _PyJIT_OP_arith_DoubleNonzero:
        case _PyJIT_OP_arith_FloatPower:
        case _PyJIT_OP_arith_MultiplyWide:
        case _PyJIT_OP_arith_LshiftWide:
        case _PyJIT_OP_math_SinDouble:
        case _PyJIT_OP_math_CosDouble:
        case _PyJIT_OP_math_TanDouble:
        case _PyJIT_OP_math_AtanDouble:
        case _PyJIT_OP_math_ExpDouble:
        case _PyJIT_OP_math_LogDouble:
        case _PyJIT_OP_math_Log2Double:
        case _PyJIT_OP_math_Log10Double:
        case _PyJIT_OP_math_FloorDouble:
        case _PyJIT_OP_math_CeilDouble:
            return 1;
        default:
            return 0;
    }
}

static int
is_unboxed_int_ref(JitInsSpan sp, _PyJitRef r)
{
    if (r == _PyJIT_NO_REF || r >= sp.n) {
        return 0;
    }
    uint16_t op = sp.ins[r].op;
    return op == _PyJIT_OP_val_IntScaled ||
           op == _PyJIT_OP_val_IntIndex ||
           is_unboxed_int_arith_op(op);
}

static int
is_unboxed_arith_ins(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (is_unboxed_arith_op(ins->op)) {
        return 1;
    }
    if (ins->op >= _PyJIT_OP_arith_And &&
        ins->op <= _PyJIT_OP_arith_Shr &&
        ins->nargs >= 2)
    {
        JitInsSpan sp = _PyJitIR_Span(ir);
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
        return is_unboxed_int_ref(sp, args[0]) || is_unboxed_int_ref(sp, args[1]);
    }
    return 0;
}

static int
is_explicit_container_fast_op(uint16_t op)
{
    switch (op) {
        case _PyJIT_OP_obj_BufferGet1D:
        case _PyJIT_OP_obj_BufferSet1D:
        case _PyJIT_OP_obj_BufferSet2D:
        case _PyJIT_OP_obj_DictFirstProbe:
        case _PyJIT_OP_obj_DictStore:
        case _PyJIT_OP_obj_DictSubscriptSlot:
        case _PyJIT_OP_obj_DictAssignSlot:
        case _PyJIT_OP_obj_DictContains:
        case _PyJIT_OP_obj_SetContains:
        case _PyJIT_OP_obj_ListEnsureRoom:
        case _PyJIT_OP_obj_ListPlaceItem:
        case _PyJIT_OP_obj_ListAppend:
        case _PyJIT_OP_obj_AsciiCharAt:
        case _PyJIT_OP_obj_UnicodeAsciiChar:
            return 1;
        default:
            return 0;
    }
}

static inline int
is_vm_root_ref(JitInsSpan sp, _PyJitRef r)
{
    return r != _PyJIT_NO_REF && r < sp.n &&
           (sp.ins[r].op == _PyJIT_OP_core_Frame ||
            sp.ins[r].op == _PyJIT_OP_core_Thread);
}

static int
is_indexed_buffer_raw_mem_ins(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (!_PyJitOp_IsRawMem(ins->op) || ins->imm != 0 || ins->nargs < 1) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    _PyJitRef base = _PyJitSpan_Operands(sp, ins)[0];
    if (base == _PyJIT_NO_REF || base >= sp.n) {
        return 0;
    }
    const _PyJitIns *addr = &sp.ins[base];
    if (addr->nargs < 2) {
        return 0;
    }
    const _PyJitRef *aargs = _PyJitSpan_Operands(sp, addr);
    if (addr->op == _PyJIT_OP_arith_Add) {
        return !is_vm_root_ref(sp, aargs[0]) && !is_vm_root_ref(sp, aargs[1]);
    }
    if (addr->op == _PyJIT_OP_obj_AddressAt) {
        return !is_vm_root_ref(sp, aargs[0]) &&
               aargs[1] != _PyJIT_NO_REF && aargs[1] < sp.n &&
               !_PyJitOp_IsBlockPrelude(sp.ins[aargs[1]].op);
    }
    return 0;
}

static int
classify_container_fast_ins(const _PyJitIns *ins)
{
    if (is_explicit_container_fast_op(ins->op)) {
        return 2;
    }
    if (ins->op == _PyJIT_OP_obj_LoadField || ins->op == _PyJIT_OP_obj_StoreField) {
        switch (ins->field) {
            case _PyJIT_FIELD_Bytes_sval:
            case _PyJIT_FIELD_ByteArray_start:
            case _PyJIT_FIELD_MemoryView_buf:
            case _PyJIT_FIELD_BufferLeaseView_buf:
                return 2;
            case _PyJIT_FIELD_List_items:
            case _PyJIT_FIELD_Tuple_items:
                return ins->op == _PyJIT_OP_obj_StoreField ? 2
                       : (ins->nargs >= 2 ? 1 : 0);
            default:
                break;
        }
    }
    return 0;
}

static void
compute_trace_tier_roi(const _PyTraceLog *log, const _PyJitIR *ir,
                       _PyTraceTierROI *b)
{
    memset(b, 0, sizeof(*b));
    if (log != NULL) {
        uint32_t entered = 0;
        for (int i = 0; i < log->nentries; i++) {
            entered += (log->entries[i].event == _PyTrace_EVENT_ENTER);
        }
        b->inlined_py_calls = (entered == 0 && log->ncodes > 1)
                              ? (uint32_t)(log->ncodes - 1) : entered;
    }
    if (ir == NULL) {
        return;
    }
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t start = 0;
    for (uint32_t k = 0; k < sp.n; k++) {
        if (sp.ins[k].op == _PyJIT_OP_trace_Loop) {
            start = k + 1;
            break;
        }
    }
    b->loop_insns = sp.n > start ? (sp.n - start) : 0u;
    for (uint32_t k = start; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        uint16_t op = ins->op;
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        int res_py = is_residual_py_call_op(op);
        if (info->lowering == _PyJIT_LOWER_CALL) {
            b->c_calls++;
            if (_PyJitOp_EntersPythonDirectly(info) && info->dead_frame == 0 &&
                !res_py && !is_explicit_container_fast_op(op))
            {
                b->c_ext_calls++;
            }
        }
        b->residual_py_calls += (uint32_t)res_py;
        b->real_frames += (info->dead_frame != 0);
        b->frame_pushes += (info->new_frame ||
                            op == _PyJIT_OP_frame_Materialize ||
                            op == _PyJIT_OP_frame_InitImage);
        b->unboxed_arith_ops += (uint32_t)is_unboxed_arith_ins(ir, ins);
        if (is_indexed_buffer_raw_mem_ins(ir, ins)) {
            b->container_fast_ops += 2u;
            b->explicit_container_ops += 2u;
        }
        else {
            int ckind = classify_container_fast_ins(ins);
            b->container_fast_ops += (ckind > 0);
            b->explicit_container_ops += (ckind >= 2);
        }
    }
}

/* Positive-ROI IR gate: requires unboxed numeric arithmetic, indexed container/
 * buffer fast ops, or frameless inlined pure-Python calls with zero residual
 * Python calls. */
static int
trace_tier_roi_accept_ir(const _PyTraceManager *mgr, const _PyTraceEntry *entry,
                         const _PyTraceTierROI *b)
{
    uint32_t eff_frames = b->real_frames;
    if (b->frame_pushes > 0 && eff_frames == 0) {
        eff_frames = 1u;
    }
    if (!_PyTracePolicy_AcceptFramelessInlineL3(entry, eff_frames,
                                                b->residual_py_calls))
    {
        return 0;
    }
    if (!mgr->use_heat_gate) {
        return 1;
    }
    if (b->residual_py_calls > 0 || b->c_ext_calls > _PyTRACE_ROI_MAX_C_EXT_CALLS) {
        return 0;
    }
    if (eff_frames > 0) {
        return eff_frames == 1u &&
               b->unboxed_arith_ops >= _PyTRACE_ROI_NUMERIC_INIT_OPS &&
               b->loop_insns <= _PyTRACE_ROI_NUMERIC_INIT_INSNS;
    }
    return (b->unboxed_arith_ops >= _PyTRACE_ROI_UNBOXED_KERNEL_OPS) ||
           (b->c_ext_calls == 0 && b->unboxed_arith_ops >= 1u &&
            b->loop_insns <= _PyTRACE_ROI_TIGHT_NUMERIC_INSNS) ||
           (b->container_fast_ops >= _PyTRACE_ROI_CONTAINER_FAST_OPS &&
            b->explicit_container_ops >= 2u) ||
           (b->c_ext_calls <= 1u && b->unboxed_arith_ops >= 2u &&
            b->container_fast_ops >= 2u && b->explicit_container_ops >= 1u) ||
           (b->c_ext_calls == 0 && b->explicit_container_ops >= 2u &&
            b->loop_insns <= _PyTRACE_ROI_TIGHT_CONTAINER_INSNS) ||
           (b->inlined_py_calls >= 1u && b->c_ext_calls == 0 &&
            b->loop_insns <= _PyTRACE_ROI_INLINED_MAX_INSNS);
}

int
_PyTracePolicy_AcceptFramelessInlineL3(const _PyTraceEntry *entry,
                                       uint32_t trace_frames,
                                       uint32_t residual_calls)
{
    if (entry == NULL ||
        (entry->site.mj_loop_flags & _PyJIT_OSR_LOOP_FRAMELESS_INLINE) == 0)
    {
        return 1;
    }
    return trace_frames + residual_calls <=
           (uint32_t)entry->site.mj_uninlined_py_calls;
}

int
_PyTracePolicy_AcceptRootIR(PyInterpreterState *interp,
                            const _PyTraceEntry *entry,
                            const _PyTraceLog *log,
                            const _PyJitIR *ir,
                            _PyTraceTierROI *out_roi)
{
    memset(out_roi, 0, sizeof(*out_roi));
    const _PyTraceManager *mgr = interp != NULL ? interp->ceval.trace : NULL;
    if (mgr == NULL || mgr->mode != _PyTRACE_ON) {
        return 1;
    }
    compute_trace_tier_roi(log, ir, out_roi);
    return trace_tier_roi_accept_ir(mgr, entry, out_roi);
}

int
_PyTracePolicy_AcceptCompiledRoot(PyInterpreterState *interp,
                                  const _PyTraceEntry *entry,
                                  _PyCompiledTrace *trace,
                                  const _PyTraceTierROI *roi)
{
    (void)entry;
    _PyTraceManager *mgr = interp != NULL ? interp->ceval.trace : NULL;
    if (mgr == NULL || mgr->mode != _PyTRACE_ON) {
        return 1;
    }
    uint32_t trace_frames = roi != NULL ? roi->real_frames : 0u;
    if (roi != NULL && roi->frame_pushes > 0 && trace_frames == 0) {
        trace_frames = 1u;
    }
    uint32_t residual_calls = roi != NULL ? roi->residual_py_calls : 0u;
    trace->base.l3_trace_frames =
        (uint8_t)(trace_frames > UINT8_MAX ? UINT8_MAX : trace_frames);
    trace->base.l3_residual_calls =
        (uint8_t)(residual_calls > UINT8_MAX ? UINT8_MAX : residual_calls);
    if (residual_calls > 0 && trace_frames > 0) {
        trace->base.has_mat_residual = 1;
    }
    uint32_t max_code_len =
        (roi != NULL && roi->unboxed_arith_ops >= _PyTRACE_ROI_UNBOXED_KERNEL_OPS)
        ? _PyTRACE_MAX_NUMERIC_ROOT_CODE_LEN : _PyTRACE_MAX_ROOT_CODE_LEN;
    if (trace->code_len > max_code_len) {
        return 0;
    }
    policy_record_pending_roi(mgr, &trace->base, roi);
    return 1;
}

/* ---- Method-exit fast-link, abort rules, backoff & budgets ---- */

int
_PyTracePolicy_CanLinkMethodExit(const _PyTraceManager *mgr,
                                 const _PyCompiledTrace *trace,
                                 const _PyTraceExitInfo *info)
{
    if (mgr == NULL || trace->kernel || trace->stress_state != NULL ||
        info->nframes != 1 || info->nreleases != 0 ||
        info->link != NULL || info->fast_link.start != NULL ||
        info->stub == NULL || info->count < _PyTRACE_METHOD_EXIT_MIN_HITS ||
        (info->side_state != _PyTRACE_SIDE_INELIGIBLE &&
         info->side_state != _PyTRACE_SIDE_BLACKLISTED))
    {
        return 0;
    }
    if (mgr->mode == _PyTRACE_ON && mgr->use_heat_gate &&
        trace->base.tree != NULL)
    {
        const _PyCompiledTrace *ct_root =
            (const _PyCompiledTrace *)trace->base.tree;
        if (ct_root->seen_iters == 0) {
            uint64_t iters = _PyTrace_TreeCompletedIterations(trace->base.tree);
            if (iters < (uint64_t)_PyTRACE_METHOD_EXIT_MIN_ITERS *
                        (uint64_t)(ct_root->window_exits + 1u))
            {
                return 0;
            }
        }
    }
    return trace->base.tree == NULL ||
           (!_PyTracePolicy_GlobalBudgetFull(mgr, _PyTRACE_METHOD_EXIT_EST_BYTES) &&
            !_PyTracePolicy_TreeBudgetFull(mgr, trace->base.tree,
                                           _PyTRACE_METHOD_EXIT_EST_BYTES));
}

void
_PyTracePolicy_OnUnitRepublished(_PyTraceEntry *entry)
{
    if (entry->state == _PyTRACE_BLACKLISTED &&
        entry->blacklist_state == _PyTRACE_BL_RETURN_REPRIEVE)
    {
        _PyTrace_SetState(entry, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
        entry->return_aborts = 0;
        entry->aborts = 0;
        entry->reject_reason = _PyTRACE_REJECT_NONE;
        entry->temp_resamples = 0;
        entry->short_trip_probing = 0;
    }
}

typedef struct {
    uint8_t at_first;
    uint8_t streak;
    uint8_t heat_gate_only;
} abort_rule;

static const abort_rule abort_rules[_PyTrace_STATUS_COUNT] = {
    [_PyTrace_ABORT_GENERATOR]    = {.at_first = 1},
    [_PyTrace_ABORT_FIBER_SWITCH] = {.at_first = 1},
    [_PyTrace_ABORT_RETURN]       = {.streak = _PyTRACE_MAX_RETURN_ABORTS},
    [_PyTrace_ABORT_LEAVES]       = {.streak = 2, .heat_gate_only = 1},
    [_PyTrace_ABORT_REFUSED]      = {.streak = 2, .heat_gate_only = 1},
};

int32_t
_PyTracePolicy_Backoff(int32_t threshold)
{
    return threshold > INT32_MAX / 4 ? INT32_MAX / 2 : 2 * threshold;
}

static int32_t
penalised(_PyTraceManager *mgr, int32_t threshold)
{
    uint32_t x = mgr->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    mgr->rng = x;
    int64_t t = 2 * (int64_t)threshold +
                (int64_t)(x % ((uint32_t)threshold / 2 + 1));
    return t > INT32_MAX / 2 ? INT32_MAX / 2 : (int32_t)t;
}

_PyTraceStatus
_PyTracePolicy_ClassifyCompileError(void)
{
    int too_large = PyErr_ExceptionMatches(PyExc_OverflowError);
    PyErr_Clear();
    return too_large ? _PyTrace_ABORT_FRAME : _PyTrace_ABORT_BACKEND;
}

static int
apply_abort_rule(const _PyTraceManager *mgr, _PyTraceStatus cause,
                 uint8_t *aborts, uint8_t *return_aborts)
{
    int on = mgr->mode == _PyTRACE_ON;
    const abort_rule *rule = &abort_rules[cause];
    *aborts = (uint8_t)(*aborts + (on && rule->at_first ? _PyTRACE_MAX_ABORTS : 1));
    *return_aborts = (cause == _PyTrace_ABORT_RETURN)
                     ? (uint8_t)(*return_aborts + 1) : 0;
    if (*aborts >= _PyTRACE_MAX_ABORTS) {
        return 1;
    }
    if (!on || !rule->streak) {
        return 0;
    }
    if (cause == _PyTrace_ABORT_RETURN) {
        return *return_aborts >= rule->streak;
    }
    return (!rule->heat_gate_only || mgr->use_heat_gate) &&
           *aborts >= rule->streak;
}

void
_PyTracePolicy_OnRootAbort(_PyTraceManager *mgr, _PyTraceEntry *entry,
                           _PyTraceStatus cause, _PyCodeExec *residual)
{
    assert(entry->trace == NULL);
    assert(cause > _PyTrace_CLOSED && cause < _PyTrace_STATUS_COUNT);
    mgr->aborts[cause]++;
    if (cause == _PyTrace_ABORT_OBSERVED) {
        entry->observed_aborted = 1;
    }
    if (residual != NULL) {
        residual->trace_flags |= _PyTRACE_F_RESIDUAL;
    }
    if (apply_abort_rule(mgr, cause, &entry->aborts, &entry->return_aborts)) {
        _PyTraceBlacklistState bl = entry->observed_aborted
            ? _PyTRACE_BL_OBSERVED_PAUSED
            : ((cause == _PyTrace_ABORT_RETURN &&
                entry->aborts < _PyTRACE_MAX_ABORTS)
               ? _PyTRACE_BL_RETURN_REPRIEVE : _PyTRACE_BL_PERM);
        _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, bl);
        entry->reject_reason = _PyTRACE_REJECT_UNSUPPORTED;
        entry->short_trip_probing = 0;
    }
    else {
        entry->threshold = penalised(mgr, entry->threshold);
        _PyTrace_SetState(entry, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
    }
    _PyTrace_ArmEntry(entry);
}

void
_PyTracePolicy_OnSideAbort(_PyTraceManager *mgr, _PyTraceExitInfo *info,
                           _PyTraceStatus cause)
{
    assert(cause > _PyTrace_CLOSED && cause < _PyTrace_STATUS_COUNT);
    mgr->aborts[cause]++;
    if (apply_abort_rule(mgr, cause, &info->side_aborts,
                         &info->side_return_aborts))
    {
        info->side_state = _PyTRACE_SIDE_BLACKLISTED;
        info->side_count = 0;
        return;
    }
    info->side_threshold = _PyTracePolicy_Backoff(info->side_threshold);
    info->side_state = _PyTRACE_SIDE_COUNTING;
    info->side_count = info->side_threshold;
}

int
_PyTracePolicy_GlobalBudgetFull(const _PyTraceManager *mgr, size_t pending_bytes)
{
    if (mgr->mode != _PyTRACE_ON && !mgr->code_budget_explicit) {
        return 0;
    }
    if (mgr->code_budget == 0 || pending_bytes > mgr->code_budget) {
        return 1;
    }
    return mgr->trace_code_bytes > mgr->code_budget - pending_bytes;
}

int
_PyTracePolicy_TreeBudgetFull(const _PyTraceManager *mgr, const _PyTrace *root,
                              size_t pending_bytes)
{
    if (mgr->mode != _PyTRACE_ON) {
        return 0;
    }
    size_t cap = mgr->use_heat_gate ? _PyTRACE_HEAT_TREE_CODE_BUDGET
                                    : _PyTRACE_TREE_CODE_BUDGET;
    return pending_bytes > cap || root->tree_code_bytes > cap - pending_bytes;
}

void
_PyTracePolicy_OnPostInstallBudget(PyInterpreterState *Py_UNUSED(interp),
                                   _PyTraceManager *Py_UNUSED(mgr),
                                   const _PyTrace *Py_UNUSED(exclude_root))
{
    /* Stop admitting cleanly at the global trace budget cap (no eviction). */
}

/* ---- Unified doubling cooldown & sibling header propagation ---- */

static inline uint32_t
entry_header_word(const _PyTraceEntry *e)
{
    if (e->header != UINT32_MAX) {
        return e->header;
    }
    return e->site.slot != NULL ? e->site.slot->header : UINT32_MAX;
}

static void
propagate_header_retirement(PyInterpreterState *interp, _PyTraceEntry *entry,
                            int blacklisted)
{
    if (entry->header == UINT32_MAX) {
        return;
    }
    _PyTraceEntry *sib;
    _Py_DLIST_FOR_EACH(sib, entry->exec->trace_entries, code_next) {
        if (sib == entry || entry_header_word(sib) != entry->header) {
            continue;
        }
        if (sib->retired < entry->retired) {
            sib->retired = entry->retired;
        }
        if (blacklisted) {
            if (sib->trace != NULL) {
                _PyTrace_Unlink(interp, sib, _PyTRACE_UNLINK_EXITS);
            }
            _PyTrace_SetState(sib, _PyTRACE_BLACKLISTED,
                              (_PyTraceBlacklistState)entry->blacklist_state);
            sib->reject_reason = entry->reject_reason;
            sib->temp_resamples = entry->temp_resamples;
            sib->short_trip_probing = 0;
        }
        else if (sib->state == _PyTRACE_COUNTING &&
                 sib->threshold < entry->threshold)
        {
            sib->threshold = entry->threshold;
        }
        _PyTrace_ArmEntry(sib);
        if (sib->site.slot == NULL) {
            sib->window_entries = 0;
            sib->window_backedges = 0;
        }
    }
}

static int32_t
cooldown_delay(const _PyTraceEntry *entry)
{
    uint8_t step = entry->temp_resamples > 0
        ? (uint8_t)(entry->temp_resamples - 1u) : 0u;
    if (step > _PyTRACE_COOLDOWN_MAX_STEP) {
        step = _PyTRACE_COOLDOWN_MAX_STEP;
    }
    return (int32_t)(_PyTRACE_COOLDOWN_BASE << step);
}

int32_t
_PyTracePolicy_ThrashCooldownDelay(const _PyTraceEntry *entry)
{
    return cooldown_delay(entry);
}

int32_t
_PyTracePolicy_ShortTripDelay(const _PyTraceEntry *entry)
{
    return entry->short_trip_probing ? _PyTRACE_T_LOOP : cooldown_delay(entry);
}

static void
blacklist_perm(PyInterpreterState *interp, _PyTraceEntry *entry,
               _PyTraceRejectReason reason, int propagate)
{
    _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
    entry->reject_reason = (uint8_t)reason;
    entry->short_trip_probing = 0;
    if (propagate) {
        propagate_header_retirement(interp, entry, 1);
    }
    _PyTrace_ArmEntry(entry);
    _PyTrace_VerifyOsrState(interp, entry->exec);
}

static void
reject_short_trip(PyInterpreterState *interp, _PyTraceEntry *entry, int propagate)
{
    entry->short_trip_probing = 0;
    if (entry->reject_reason == _PyTRACE_REJECT_SHORT_TRIP) {
        entry->temp_resamples = _PyTRACE_SHORT_TRIP_MAX_RESAMPLES;
        blacklist_perm(interp, entry, _PyTRACE_REJECT_UNSUPPORTED, propagate);
        return;
    }
    entry->reject_reason = _PyTRACE_REJECT_SHORT_TRIP;
    if (entry->temp_resamples <= _PyTRACE_COOLDOWN_MAX_STEP) {
        entry->temp_resamples++;
    }
    _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_COOLDOWN_SHORT_TRIP);
    if (propagate) {
        propagate_header_retirement(interp, entry, 1);
    }
    _PyTrace_ArmEntry(entry);
    _PyTrace_VerifyOsrState(interp, entry->exec);
}

static void
reset_short_trip_recovery(_PyTraceEntry *entry, const _PyTraceManager *mgr)
{
    _PyTrace_SetState(entry, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
    entry->reject_reason = _PyTRACE_REJECT_NONE;
    entry->short_trip_probing = 0;
    entry->short_trips = 0;
    entry->short_mean_windows = 0;
    entry->threshold = mgr->t_loop;
    entry->window_backedges = 0;
    entry->window_entries = 0;
    if (entry->site.slot != NULL) {
        entry->site.slot->entries = 0;
    }
}

/* ---- Single-pass pre-admission loop filter & trip-count checks ---- */

static inline int
handler_family(int handler)
{
    if (handler < ROP_FIRST_HANDLER ||
        handler >= ROP_FIRST_HANDLER + ROP_NUM_HANDLERS)
    {
        return -1;
    }
    return _PyRop_Arms[handler - ROP_FIRST_HANDLER].family;
}

static int
code_word_is_for_iter(PyCodeObject *code, uint32_t word)
{
    if (code == NULL) {
        return 0;
    }
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL || exec->words == NULL || word >= exec->nwords) {
        PyErr_Clear();
        return 0;
    }
    return handler_family((int)IR_HANDLER(exec->words[word])) == ROP_FAMILY_ForIter;
}

/* Single scan over exec->words to compute loop extent [anchor, loop_end],
 * backedge count targeting anchor, and whether any outer backedge encloses
 * anchor. */
static void
find_loop_extent(const _PyCodeExec *exec, uint32_t anchor, uint32_t fallback_end,
                 uint32_t *out_end, uint32_t *out_nbackedges, int *out_enclosed)
{
    uint32_t loop_end = fallback_end;
    uint32_t n_backedges = 0;
    int enclosed = 0;
    if (exec != NULL && exec->words != NULL && anchor < exec->nwords) {
        for (uint32_t w = anchor; w < exec->nwords; ) {
            uint32_t wlen = (uint32_t)_PyIR_WordLength(exec->words[w]);
            if (wlen == 0) {
                break;
            }
            if (w > anchor) {
                int tgt = _PyIR_StaticTarget(exec->words, w);
                if (tgt >= 0) {
                    if ((uint32_t)tgt == anchor) {
                        n_backedges++;
                        if (w > loop_end) {
                            loop_end = w;
                        }
                    }
                    else if ((uint32_t)tgt < anchor) {
                        enclosed = 1;
                    }
                }
            }
            w += wlen;
        }
    }
    if (out_end != NULL) {
        *out_end = loop_end;
    }
    if (out_nbackedges != NULL) {
        *out_nbackedges = n_backedges ? n_backedges : 1u;
    }
    if (out_enclosed != NULL) {
        *out_enclosed = enclosed;
    }
}

static int
code_loop_is_enclosed(PyCodeObject *code, uint32_t anchor)
{
    if (code == NULL) {
        return 0;
    }
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL) {
        PyErr_Clear();
        return 0;
    }
    int enclosed = 0;
    find_loop_extent(exec, anchor, anchor, NULL, NULL, &enclosed);
    return enclosed;
}

static int
is_peekable_for_iter_handler(int hdr_h)
{
    switch (hdr_h) {
        case ROP_HANDLER_ForIter_List:
        case ROP_HANDLER_ForIter_Tuple:
        case ROP_HANDLER_ForIter_Range:
        case ROP_HANDLER_ForIter_Dict:
        case ROP_HANDLER_ForIter_DictItems:
        case ROP_HANDLER_ForIter_DictValues:
        case ROP_HANDLER_ForIter_Set:
        case ROP_HANDLER_ForIter_FrozenSet:
        case ROP_HANDLER_ForIter_Indexed:
        case ROP_HANDLER_ForIter_Gen:
            return 1;
        default:
            return 0;
    }
}

/* Authoritative trip-count evidence source recorded by Method codegen across
 * `entry` and sibling backedges sharing `header`. */
static uint8_t
loop_trip_source(const _PyTraceEntry *entry, uint32_t header)
{
    uint8_t src = (entry->site.has_entry_counter ||
                   entry->site.trip_source == _PyJIT_TRIP_COUNTER)
        ? _PyJIT_TRIP_COUNTER : entry->site.trip_source;
    if (src == _PyJIT_TRIP_COUNTER || header == UINT32_MAX ||
        entry->exec == NULL)
    {
        return src;
    }
    for (const _PyTraceEntry *sib = entry->exec->trace_entries;
         sib != NULL; sib = sib->code_next)
    {
        if (sib == entry || entry_header_word(sib) != header) {
            continue;
        }
        if (sib->site.has_entry_counter ||
            sib->site.trip_source == _PyJIT_TRIP_COUNTER)
        {
            return _PyJIT_TRIP_COUNTER;
        }
        if (src == _PyJIT_TRIP_UNKNOWN &&
            sib->site.trip_source == _PyJIT_TRIP_PEEK)
        {
            src = _PyJIT_TRIP_PEEK;
        }
    }
    return src;
}

/* Inspect a ForIter loop's current container/iterator trip length.
 * Returns 1 if inspectable, -1 for a direct Python generator, 0 otherwise. */
static int
inspect_foriter_trip(const _PyTraceEntry *entry,
                     const _PyInterpreterFrame *frame,
                     const _PyInstr *target,
                     Py_ssize_t *out_total, Py_ssize_t *out_rem,
                     Py_ssize_t *out_min_len, int *out_is_range)
{
    if (frame == NULL || target == NULL ||
        handler_family((int)IR_HANDLER(*target)) != ROP_FAMILY_ForIter)
    {
        return 0;
    }
    int recv_slot = (int)IR_B(*target);
    if (entry->exec == NULL || entry->exec->code == NULL ||
        recv_slot + 1 >= _PyFrame_NumSlotsForCodeObject(entry->exec->code))
    {
        return 0;
    }
    PyValue recv = frame->slots[recv_slot];
    PyValue cur = frame->slots[recv_slot + 1];
    if (!PyValue_IsPointerSpace(recv)) {
        return 0;
    }
    uint32_t anchor = (uint32_t)(target - frame->ir_words);
    *out_min_len = code_loop_is_enclosed(entry->exec->code, anchor)
        ? _PyTRACE_FORITER_NESTED_MIN_LEN : _PyTRACE_FORITER_TOP_MIN_LEN;
    *out_is_range = 0;
    PyObject *obj = PyValue_AsKnownObjectBorrow(recv);
    PyTypeObject *tp = Py_TYPE(obj);
    if (PyValue_IsTaggedIndex(cur)) {
        Py_ssize_t idx = (Py_ssize_t)PyValue_UntagIndex(cur);
        Py_ssize_t total = -1;
        if (tp == &PyList_Type) {
            total = PyList_GET_SIZE(obj);
        }
        else if (tp == &PyTuple_Type) {
            total = PyTuple_GET_SIZE(obj);
        }
        else if (tp == &PyUnicode_Type) {
            total = PyUnicode_GET_LENGTH(obj);
        }
        else if (tp == &PyBytes_Type) {
            total = PyBytes_GET_SIZE(obj);
        }
        else if (tp == &PyDict_Type || tp == &PyDictItems_Type ||
                 tp == &PyDictValues_Type)
        {
            Py_ssize_t exp_used = idx >> 24, pos = idx & 0xFFFFFF;
            *out_total = exp_used;
            *out_rem = (pos >= 0 && pos <= exp_used) ? (exp_used - pos) : exp_used;
            return 1;
        }
        else if (tp == &PySet_Type || tp == &PyFrozenSet_Type) {
            *out_total = *out_rem = idx >> 24;
            return 1;
        }
        if (total < 0) {
            return 0;
        }
        *out_total = total;
        *out_rem = (idx >= 0) ? (total - idx) : total;
        return 1;
    }
    if (!PyValue_IsNull(cur)) {
        return 0;
    }
    if (tp == &PyRangeIter_Type) {
        *out_total = *out_rem = (Py_ssize_t)((const _PyRangeIterObject *)obj)->len;
        *out_is_range = 1;
        return 1;
    }
    if (tp == &PyDictIterKey_Type || tp == &PyDictIterValue_Type ||
        tp == &PyDictIterItem_Type)
    {
        const _PyDictIterObject *di = (const _PyDictIterObject *)obj;
        *out_total = di->di_dict != NULL ? di->di_used : 0;
        *out_rem = di->len;
        return 1;
    }
    if (tp == &PySetIter_Type &&
        tp->tp_basicsize == (Py_ssize_t)sizeof(_PySetIterObject))
    {
        const _PySetIterObject *si = (const _PySetIterObject *)obj;
        *out_total = si->si_set != NULL ? si->si_used : 0;
        *out_rem = si->len;
        return 1;
    }
    return tp == &PyGen_Type ? -1 : 0;
}

static void
defer_or_reject_short(PyInterpreterState *interp, _PyTraceEntry *entry,
                      int32_t defer_skip, uint8_t defer_limit,
                      uint8_t reject_limit)
{
    if (defer_skip > 0 && ++entry->short_trips <= defer_limit) {
        _PyTrace_Arm(entry, defer_skip);
        return;
    }
    if (defer_skip == 0) {
        entry->short_trips++;
    }
    if (entry->short_trips >= reject_limit) {
        reject_short_trip(interp, entry, 0);
        return;
    }
    entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
    _PyTrace_ArmEntry(entry);
}

static int
prefilter_short_foriter(PyInterpreterState *interp, const _PyTraceManager *mgr,
                        _PyTraceEntry *entry, const _PyInterpreterFrame *frame,
                        const _PyInstr *target)
{
    if (mgr->mode != _PyTRACE_ON || !mgr->use_heat_gate ||
        frame == NULL || target == NULL)
    {
        return 1;
    }
    Py_ssize_t total = 0, rem = 0, min_len = 0;
    int is_range = 0;
    int kind = inspect_foriter_trip(entry, frame, target,
                                    &total, &rem, &min_len, &is_range);
    if (kind == 0) {
        return 1;
    }
    if (kind < 0) {
        blacklist_perm(interp, entry, _PyTRACE_REJECT_UNSUPPORTED, 1);
        return 0;
    }
    if (is_range) {
        if (rem < (min_len - 1)) {
            int32_t skip = (rem >= 0) ? (int32_t)(rem + 1) : 1;
            defer_or_reject_short(interp, entry, skip,
                                  _PyTRACE_FORITER_RANGE_DEFER_LIMIT,
                                  _PyTRACE_FORITER_MAX_RANGE_SHORT);
            return 0;
        }
    }
    else if (total < min_len) {
        defer_or_reject_short(interp, entry, 0, 0, _PyTRACE_FORITER_MAX_IDX_SHORT);
        return 0;
    }
    else if (rem <= 1) {
        defer_or_reject_short(interp, entry, 1,
                              _PyTRACE_FORITER_RANGE_DEFER_LIMIT,
                              _PyTRACE_FORITER_MAX_RANGE_SHORT);
        return 0;
    }
    entry->short_trips = 0;
    return 1;
}

static uint64_t
collect_sibling_loop_counts(_PyTraceEntry *entry, uint32_t header,
                            int clear_slots, uint32_t *out_loop_end,
                            uint32_t *out_n_backedges, uint64_t *out_backedges)
{
    uint32_t loop_end = entry->word;
    uint32_t n_backedges = 1u;
    uint64_t total_backedges = clear_slots ? 0u : entry->window_backedges;
    uint64_t total_entries = clear_slots ? 0u : entry->window_entries;
    if (clear_slots && entry->site.slot != NULL) {
        total_entries += entry->site.slot->entries;
        entry->site.slot->entries = 0;
    }
    if (header != UINT32_MAX && entry->exec != NULL) {
        _PyTraceEntry *sib;
        _Py_DLIST_FOR_EACH(sib, entry->exec->trace_entries, code_next) {
            if (sib == entry || entry_header_word(sib) != header) {
                continue;
            }
            n_backedges++;
            if (sib->word > loop_end && sib->word < entry->exec->nwords) {
                loop_end = sib->word;
            }
            if (!clear_slots) {
                total_entries += sib->window_entries;
                total_backedges += sib->window_backedges;
            }
            if (sib->site.slot == NULL) {
                continue;
            }
            total_entries += sib->site.slot->entries;
            if (clear_slots) {
                sib->site.slot->entries = 0;
            }
            else if (sib->armed_count > 0 && sib->armed_count < INT32_MAX &&
                     sib->site.slot->count >= 0 &&
                     sib->site.slot->count <= sib->armed_count)
            {
                total_backedges += (uint32_t)(sib->armed_count - sib->site.slot->count);
            }
        }
    }
    if (out_loop_end != NULL) {
        *out_loop_end = loop_end;
    }
    if (out_n_backedges != NULL) {
        *out_n_backedges = n_backedges;
    }
    if (out_backedges != NULL) {
        *out_backedges = total_backedges;
    }
    return total_entries;
}

int
_PyTracePolicy_TryRecoverShortTrip(PyInterpreterState *interp,
                                   _PyTraceManager *mgr,
                                   _PyTraceEntry *entry,
                                   const _PyInterpreterFrame *frame,
                                   const _PyInstr *target)
{
    if (!_PyJitPolicy_AllowTraceRoot(interp, entry->exec->code)) {
        _PyTrace_Arm(entry, INT32_MAX);
        return 0;
    }
    if (mgr->mode != _PyTRACE_ON || !mgr->use_heat_gate) {
        reset_short_trip_recovery(entry, mgr);
        return 1;
    }
    if (entry->short_trip_probing) {
        entry->short_trip_probing = 0;
        uint64_t took = (entry->armed_count > 0 && entry->armed_count < INT32_MAX)
            ? (uint64_t)entry->armed_count : 0u;
        uint32_t header = (target != NULL && frame != NULL)
            ? (uint32_t)(target - frame->ir_words) : entry->header;
        uint64_t seen = collect_sibling_loop_counts(entry, header, 1,
                                                    NULL, NULL, NULL);
        uint64_t mean_trip = seen > 1u
            ? ((took > 0u ? took - 1u : 0u) / (seen - 1u))
            : (seen == 1u ? took
               : (loop_trip_source(entry, header) == _PyJIT_TRIP_COUNTER ? took : 0u));
        int nested = header != UINT32_MAX &&
                     code_loop_is_enclosed(entry->exec->code, header);
        uint32_t min_trip = nested ? _PyTRACE_MIN_MEAN_TRIP_NESTED
                                   : _PyTRACE_MIN_MEAN_TRIP_TOP;
        if (mean_trip >= min_trip) {
            reset_short_trip_recovery(entry, mgr);
            return 1;
        }
        reject_short_trip(interp, entry, 1);
        return 0;
    }
    Py_ssize_t total = 0, rem = 0, min_len = 0;
    int is_range = 0;
    int kind = inspect_foriter_trip(entry, frame, target,
                                    &total, &rem, &min_len, &is_range);
    if (kind < 0) {
        entry->temp_resamples = _PyTRACE_SHORT_TRIP_MAX_RESAMPLES;
        blacklist_perm(interp, entry, _PyTRACE_REJECT_UNSUPPORTED, 1);
        return 0;
    }
    if (kind > 0 && !is_range) {
        if (total < min_len) {
            reject_short_trip(interp, entry, 1);
            return 0;
        }
        reset_short_trip_recovery(entry, mgr);
        if (rem <= 1) {
            _PyTrace_Arm(entry, 1);
            return 0;
        }
        return 1;
    }
    if (kind > 0 && is_range && rem >= (min_len - 1)) {
        reset_short_trip_recovery(entry, mgr);
        return 1;
    }
    entry->short_trip_probing = 1;
    entry->window_backedges = 0;
    entry->window_entries = 0;
    if (entry->site.slot != NULL) {
        entry->site.slot->entries = 0;
    }
    _PyTrace_Arm(entry, mgr->t_loop);
    return 0;
}

static int
check_loop_mean_trip(PyInterpreterState *interp, const _PyTraceManager *mgr,
                     _PyTraceEntry *entry, const _PyInterpreterFrame *frame,
                     const _PyInstr *target, uint32_t header,
                     uint32_t *out_loop_end, uint32_t *out_n_backedges)
{
    uint64_t total_backedges = 0;
    uint64_t total_entries = collect_sibling_loop_counts(
        entry, header, 0, out_loop_end, out_n_backedges, &total_backedges);
    if (total_backedges < (uint64_t)mgr->t_loop) {
        return 1;
    }
    if (total_entries == 0) {
        uint8_t trip_src = loop_trip_source(entry, header);
        if (trip_src == _PyJIT_TRIP_PEEK || trip_src == _PyJIT_TRIP_COUNTER) {
            return 1;
        }
        int hdr_h = (entry->exec != NULL && entry->exec->words != NULL &&
                     header < entry->exec->nwords)
            ? (int)IR_HANDLER(entry->exec->words[header]) : 0;
        Py_ssize_t t0 = 0, t1 = 0, t2 = 0;
        int t3 = 0;
        if (is_peekable_for_iter_handler(hdr_h) ||
            inspect_foriter_trip(entry, frame, target, &t0, &t1, &t2, &t3) != 0)
        {
            return 1;
        }
        reject_short_trip(interp, entry, 1);
        return 0;
    }
    uint64_t mean_trip = total_entries > 1u
        ? ((total_backedges - 1u) / (total_entries - 1u)) : total_backedges;
    int nested = code_loop_is_enclosed(entry->exec->code, header);
    uint32_t min_trip = nested ? _PyTRACE_MIN_MEAN_TRIP_NESTED
                               : _PyTRACE_MIN_MEAN_TRIP_TOP;
    uint32_t severe_trip = nested ? _PyTRACE_MIN_MEAN_TRIP_SEVERE_NEST
                                  : _PyTRACE_MIN_MEAN_TRIP_SEVERE_TOP;
    if (mean_trip >= min_trip) {
        entry->short_mean_windows = 0;
        return 1;
    }
    if (mean_trip < severe_trip ||
        ++entry->short_mean_windows >= _PyTRACE_MAX_SHORT_TRIP_WINDOWS)
    {
        reject_short_trip(interp, entry, 1);
        return 0;
    }
    entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
    propagate_header_retirement(interp, entry, 0);
    _PyTrace_ArmEntry(entry);
    return 0;
}

static int
header_is_dict_foriter(const _PyTraceEntry *entry,
                       const _PyInterpreterFrame *frame,
                       const _PyInstr *target)
{
    int h = (int)IR_HANDLER(*target);
    if (handler_family(h) != ROP_FAMILY_ForIter) {
        return 0;
    }
    if (h == ROP_HANDLER_ForIter_Dict || h == ROP_HANDLER_ForIter_DictItems ||
        h == ROP_HANDLER_ForIter_DictValues)
    {
        return 1;
    }
    int recv_slot = (int)IR_B(*target);
    if (entry->exec == NULL || entry->exec->code == NULL ||
        recv_slot + 1 >= _PyFrame_NumSlotsForCodeObject(entry->exec->code) ||
        !PyValue_IsPointerSpace(frame->slots[recv_slot]))
    {
        return 0;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(frame->slots[recv_slot]));
    return tp == &PyDict_Type || tp == &PyDictItems_Type ||
           tp == &PyDictValues_Type || tp == &PyDictIterKey_Type ||
           tp == &PyDictIterValue_Type || tp == &PyDictIterItem_Type;
}

static int
is_pre_admission_numeric_word(int handler, int family)
{
    if (family == ROP_FAMILY_Add) {
        return handler == ROP_HANDLER_Add_Int_TLL ||
               handler == ROP_HANDLER_Add_Int_TTL ||
               handler == ROP_HANDLER_Add_Int ||
               handler == ROP_HANDLER_Add_Float_TTT ||
               handler == ROP_HANDLER_Add_Float;
    }
    if (family == ROP_FAMILY_Binary) {
        return handler >= ROP_HANDLER_Binary_Int_NB_INPLACE_ADD_LLL &&
               handler <= ROP_HANDLER_Binary_Float_NB_INPLACE_POWER;
    }
    return family == ROP_FAMILY_Compare &&
           handler >= ROP_HANDLER_Compare_Int_LT &&
           handler <= ROP_HANDLER_Compare_Float_GE;
}

static int
is_pre_admission_container_word(int handler, int family)
{
    if ((family == ROP_FAMILY_GetItem && handler != ROP_HANDLER_GetItem_Getitem) ||
        family == ROP_FAMILY_SetItem || family == ROP_FAMILY_AddElement)
    {
        return 1;
    }
    switch (handler) {
        case ROP_HANDLER_Contains_Set:
        case ROP_HANDLER_Contains_Dict:
        case ROP_HANDLER_TestBranch_Set_CONTAINS_TT:
        case ROP_HANDLER_TestBranch_Set_CONTAINS:
        case ROP_HANDLER_TestBranch_Dict_CONTAINS:
        case ROP_HANDLER_Call_BoundMethod2:
        case ROP_HANDLER_Call_Bound1:
        case ROP_HANDLER_Call_Bound2:
        case ROP_HANDLER_Call_Bound2_TT:
        case ROP_HANDLER_Call_BuiltinFast:
        case ROP_HANDLER_Call_BuiltinFast_LT:
        case ROP_HANDLER_Call_BuiltinFast_TT:
        case ROP_HANDLER_Call_DescriptorFast:
        case ROP_HANDLER_Call_DescriptorFast_LT:
        case ROP_HANDLER_Call_DescriptorFast_TT:
            return 1;
        default:
            return 0;
    }
}

static const _PyCodeExec *
resolve_fb_callee_exec(const _PyFbCall *cfb)
{
    uint32_t fver = cfb->func_version;
    if (!_PyFunction_IsVersionValid(fver)) {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    const struct _func_version_cache_item *vslot =
        &interp->func_state.func_version_cache[fver % FUNC_VERSION_CACHE_SIZE];
    if (vslot->func != NULL && vslot->func->func_version == fver) {
        PyObject *co = vslot->func->func_code;
        return (co != NULL && PyCode_Check(co)) ? ((PyCodeObject *)co)->_co_exec : NULL;
    }
    if (vslot->code != NULL && PyCode_Check(vslot->code) &&
        ((PyCodeObject *)vslot->code)->co_version == fver)
    {
        return ((PyCodeObject *)vslot->code)->_co_exec;
    }
    return (cfb->callee.exec != NULL && _PyJit_IsLiveExec(interp, cfb->callee.exec))
           ? cfb->callee.exec : NULL;
}

static int
is_pre_admission_inlinable_py_call(const _PyFbHeader *fb, int handler)
{
    switch (handler) {
        case ROP_HANDLER_Call_Exact:
        case ROP_HANDLER_Call_BoundExact:
            if (fb != NULL && fb->state == FB_MEGA) {
                return 0;
            }
            if (fb != NULL && fb->kind == FB_CALL) {
                const _PyCodeExec *ce = resolve_fb_callee_exec((const _PyFbCall *)fb);
                if (ce != NULL && ce->nwords > _PyTRACE_PRE_ADMIT_MAX_INLINE_WORDS) {
                    return 0;
                }
            }
            return 1;
        case ROP_HANDLER_Call_Init:
        case ROP_HANDLER_Call_PyGeneral:
        case ROP_HANDLER_Call_BoundGeneral:
        case ROP_HANDLER_Call_PolyExact:
            return fb == NULL || fb->state != FB_MEGA;
        default:
            return 0;
    }
}

static inline int
family_can_have_positive_work(int family)
{
    switch (family) {
        case ROP_FAMILY_Add:
        case ROP_FAMILY_AppendText:
        case ROP_FAMILY_Binary:
        case ROP_FAMILY_Compare:
        case ROP_FAMILY_GetItem:
        case ROP_FAMILY_SetItem:
        case ROP_FAMILY_AddElement:
        case ROP_FAMILY_Contains:
        case ROP_FAMILY_TestBranch:
        case ROP_FAMILY_AttrWrite:
        case ROP_FAMILY_Call:
        case ROP_FAMILY_CallKw:
            return 1;
        default:
            return 0;
    }
}

typedef struct {
    uint32_t n_words;
    uint32_t n_backedges;
    uint32_t n_branches;
    uint32_t mega_sites;
    uint32_t mega_call_sites;
    uint32_t poly_sites;
    uint32_t path_fanout;
    uint32_t numeric_ops;
    uint32_t container_ops;
    uint32_t inlinable_py_calls;
    uint8_t has_forbidden;
    uint8_t has_potential_positive;
    uint8_t has_generic_foriter;
    uint8_t has_poly_generic_call;
    uint8_t has_build_list;
    uint8_t has_dict_put;
} TraceLoopScan;

/* Single-pass loop body scanner shared by static unit-publication decline and
 * runtime pre-admission scoring. */
static void
scan_loop_body(const _PyCodeExec *exec, uint32_t header, uint32_t loop_end,
               uint32_t n_backedges, int find_end, TraceLoopScan *out)
{
    memset(out, 0, sizeof(*out));
    out->path_fanout = 1u;
    if (find_end) {
        find_loop_extent(exec, header, loop_end, &loop_end, &n_backedges, NULL);
    }
    out->n_words = loop_end - header;
    out->n_backedges = n_backedges;
    if (out->n_words > _PyTRACE_MAX_LOOP_WORDS) {
        return;
    }
    const _PyIRWord *words = exec->words;
    for (uint32_t w = header; w < loop_end; ) {
        _PyIRWord word = words[w];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        if (wlen == 0) {
            break;
        }
        int handler = (int)IR_HANDLER(word);
        int family = handler_family(handler);
        if (family >= 0) {
            if (family == ROP_FAMILY_Yield || family == ROP_FAMILY_YieldFrom ||
                family == ROP_FAMILY_Send || handler == ROP_HANDLER_ForIter_Gen)
            {
                out->has_forbidden = 1;
                return;
            }
            if (family_can_have_positive_work(family)) {
                out->has_potential_positive = 1;
            }
            if (handler == ROP_HANDLER_ForIter_Generic ||
                handler == ROP_HANDLER_ForIter_Slot)
            {
                out->has_generic_foriter = 1;
            }
            if (handler == ROP_HANDLER_Build_List) {
                out->has_build_list = 1;
            }
            else if (family == ROP_FAMILY_AddEntry) {
                out->has_dict_put = 1;
            }
            out->numeric_ops += (uint32_t)is_pre_admission_numeric_word(handler, family);
            out->container_ops += (uint32_t)is_pre_admission_container_word(handler, family);
            const _PyFbHeader *fb = word_fb_entry(words, word, handler);
            out->inlinable_py_calls +=
                (uint32_t)is_pre_admission_inlinable_py_call(fb, handler);
            int is_call = (family == ROP_FAMILY_Call || family == ROP_FAMILY_CallKw);
            if (is_call &&
                (handler == ROP_HANDLER_Call_Generic ||
                 handler == ROP_HANDLER_CallKw_Generic ||
                 handler == ROP_HANDLER_Call_PolyExact ||
                 (fb != NULL && (fb->state == FB_MEGA || fb->state == FB_POLY))))
            {
                out->has_poly_generic_call = 1;
            }
            if (family == ROP_FAMILY_BranchTruth ||
                family == ROP_FAMILY_BranchNone ||
                family == ROP_FAMILY_TestBranch)
            {
                out->n_branches++;
            }
            if (fb != NULL &&
                (is_call || family == ROP_FAMILY_GetAttr ||
                 family == ROP_FAMILY_GetMethod ||
                 family == ROP_FAMILY_AttrWrite ||
                 family == ROP_FAMILY_ForIter))
            {
                if (fb->state == FB_MEGA) {
                    if (is_call) {
                        out->mega_call_sites++;
                    }
                    else {
                        out->mega_sites++;
                    }
                }
                else if (fb->state == FB_POLY) {
                    uint32_t arity = fb_poly_arity(words, fb);
                    if (arity >= 2u) {
                        out->poly_sites++;
                        if (!is_call || arity < FB_POLY_SIZE) {
                            uint32_t cur = out->path_fanout;
                            out->path_fanout = (cur <= 1000u / arity)
                                               ? (cur * arity) : 1000u;
                        }
                    }
                }
            }
        }
        w += wlen;
    }
}

static inline int
loop_scan_violates_static_bounds(const TraceLoopScan *s)
{
    return s->has_forbidden ||
           s->n_words > _PyTRACE_MAX_LOOP_WORDS ||
           s->mega_sites > 0u ||
           s->mega_call_sites > 0u ||
           s->path_fanout > _PyTRACE_MAX_PATH_FANOUT ||
           s->n_branches > _PyTRACE_MAX_LOOP_BRANCHES ||
           (s->n_backedges >= _PyTRACE_MAX_DISPATCH_BACKEDGES &&
            s->n_branches >= _PyTRACE_MAX_DISPATCH_BRANCHES);
}

int
_PyTracePolicy_LoopStaticallyDeclined(const PyInterpreterState *interp,
                                      const _PyCodeExec *exec,
                                      uint32_t header_word,
                                      uint32_t backedge_word)
{
    if (interp == NULL || interp->ceval.trace == NULL ||
        exec == NULL || exec->words == NULL ||
        header_word >= backedge_word || backedge_word >= exec->nwords)
    {
        return 0;
    }
    const _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr->mode != _PyTRACE_ON || !mgr->use_heat_gate) {
        return 0;
    }
    if (_PyJitOsr_BackedgeIsPermanentlyBlacklisted(exec, backedge_word)) {
        return 1;
    }
    TraceLoopScan s;
    scan_loop_body(exec, header_word, backedge_word, 1u, 1, &s);
    return !s.has_potential_positive || loop_scan_violates_static_bounds(&s);
}

static int
score_loop_pre_admission(PyInterpreterState *interp, const _PyTraceManager *mgr,
                         _PyTraceEntry *entry, const _PyInterpreterFrame *frame,
                         const _PyInstr *target)
{
    if (mgr->mode != _PyTRACE_ON || !mgr->use_heat_gate ||
        frame == NULL || target == NULL ||
        entry->exec == NULL || entry->exec->words == NULL)
    {
        return 1;
    }
    if ((entry->site.mj_loop_flags & _PyJIT_OSR_LOOP_OPT_BUFFER) != 0) {
        blacklist_perm(interp, entry, _PyTRACE_REJECT_SEMANTIC_BARRIER, 1);
        return 0;
    }
    uint32_t header = (uint32_t)(target - frame->ir_words);
    if (header >= entry->word || entry->word >= entry->exec->nwords) {
        return 1;
    }
    uint32_t loop_end = entry->word, n_backedges = 1u;
    if (!check_loop_mean_trip(interp, mgr, entry, frame, target, header,
                              &loop_end, &n_backedges))
    {
        return 0;
    }
    TraceLoopScan s;
    scan_loop_body(entry->exec, header, loop_end, n_backedges, 0, &s);
    int hdr_h = (int)IR_HANDLER(*target);
    if (hdr_h == ROP_HANDLER_ForIter_Generic || hdr_h == ROP_HANDLER_ForIter_Slot) {
        s.has_generic_foriter = 1;
    }
    int is_dict_foriter = header_is_dict_foriter(entry, frame, target);
    int has_scalar_or_container = (s.numeric_ops > 0 || s.container_ops > 0);
    if ((!has_scalar_or_container && s.inlinable_py_calls == 0) ||
        loop_scan_violates_static_bounds(&s) ||
        (is_dict_foriter &&
         ((s.has_build_list && s.has_dict_put) ||
          (s.n_words <= 16u && (s.has_build_list || s.has_dict_put)))) ||
        (s.has_generic_foriter && s.has_poly_generic_call &&
         !has_scalar_or_container) ||
        (!has_scalar_or_container && s.poly_sites > _PyTRACE_MAX_POLY_SITES))
    {
        blacklist_perm(interp, entry, _PyTRACE_REJECT_UNSUPPORTED, 1);
        return 0;
    }
    return 1;
}

int
_PyTracePolicy_CanAdmitRoot(PyInterpreterState *interp, _PyTraceManager *mgr,
                            _PyTraceEntry *entry,
                            const _PyInterpreterFrame *frame,
                            const _PyInstr *target)
{
    if (!_PyJitPolicy_AllowTraceRoot(interp, entry->exec->code)) {
        _PyTrace_Arm(entry, INT32_MAX);
        return 0;
    }
    if (mgr->mode == _PyTRACE_ON && entry->header != UINT32_MAX) {
        _PyTraceEntry *sib;
        _Py_DLIST_FOR_EACH(sib, entry->exec->trace_entries, code_next) {
            if (sib == entry || entry_header_word(sib) != entry->header) {
                continue;
            }
            if (sib->state == _PyTRACE_BLACKLISTED && sib->retired > 0) {
                _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED,
                                  (_PyTraceBlacklistState)sib->blacklist_state);
                entry->reject_reason = sib->reject_reason;
                entry->temp_resamples = sib->temp_resamples;
                entry->short_trip_probing = 0;
                entry->retired = sib->retired;
                _PyTrace_ArmEntry(entry);
                _PyTrace_VerifyOsrState(interp, entry->exec);
                return 0;
            }
            if (sib->trace != NULL) {
                entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
                _PyTrace_ArmEntry(entry);
                return 0;
            }
        }
    }
    if (!score_loop_pre_admission(interp, mgr, entry, frame, target) ||
        !prefilter_short_foriter(interp, mgr, entry, frame, target))
    {
        return 0;
    }
    if (!_PyTracePolicy_GlobalBudgetFull(mgr, 1)) {
        return 1;
    }
    if (mgr->code_budget == 0) {
        _PyTrace_Arm(entry, INT32_MAX);
    }
    else {
        entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
        _PyTrace_ArmEntry(entry);
    }
    return 0;
}

/* ---- Side-exit arming & clean side admission ---- */

static void
try_prelink_method_exit(_PyTraceManager *mgr, _PyCompiledTrace *trace,
                        uint32_t exit, _PyCodeExec *exec)
{
    _PyTraceExitInfo *info = &trace->exits[exit];
    if (trace->kernel || trace->stress_state != NULL ||
        info->nframes != 1 || info->nreleases != 0 ||
        (info->kind != _PyJIT_SNAP_BEFORE && info->kind != _PyJIT_SNAP_AT) ||
        info->link != NULL || info->fast_link.start != NULL ||
        info->stub == NULL || exec == NULL || exec->jit_entries == NULL ||
        exec->jit_unit == NULL || info->word >= exec->nwords ||
        !_PyJitUnit_CanRejoin(exec->jit_unit, info->word))
    {
        return;
    }
    const void *dest = exec->jit_entries[info->word];
    if (dest == NULL ||
        (trace->base.tree != NULL &&
         (_PyTracePolicy_GlobalBudgetFull(mgr, _PyTRACE_METHOD_EXIT_EST_BYTES) ||
          _PyTracePolicy_TreeBudgetFull(mgr, trace->base.tree,
                                        _PyTRACE_METHOD_EXIT_EST_BYTES))))
    {
        return;
    }
    _PyTraceTarget_LinkMethodExit(mgr, trace, exit, exec, dest);
    if (info->fast_link.size > 0) {
        if (trace->base.tree != NULL) {
            trace->base.tree->method_links++;
        }
        _PyTrace_AccountExitCode(mgr, trace, info->fast_link.size);
    }
}

void
_PyTracePolicy_ArmExits(_PyTraceManager *mgr, _PyCompiledTrace *trace)
{
    int32_t t_side = _PyTracePolicy_IsEnabled(mgr) ? mgr->t_side : 0;
    if (mgr->use_depth_scale && t_side > 0 && trace->base.depth > 0) {
        int mult = 1 + (trace->base.depth > 4 ? 4 : trace->base.depth);
        t_side = t_side <= (INT32_MAX / mult) ? (t_side * mult) : INT32_MAX;
    }
    uint8_t max_depth = _PyTracePolicy_MaxSideDepth(mgr);
    _PyCodeExec *root_exec = (trace->base.tree != NULL &&
                              trace->base.tree->owner != NULL)
        ? trace->base.tree->owner->exec : NULL;
    int is_root_on = (mgr->mode == _PyTRACE_ON && trace->base.depth == 0);
    int enclosed = 0;
    uint32_t loop_end = 0;
    if (is_root_on && root_exec != NULL) {
        uint32_t fallback = trace->base.tree->owner->word;
        find_loop_extent(root_exec, trace->anchor, fallback,
                         &loop_end, NULL, &enclosed);
    }
    int root_anchor_for_iter = is_root_on && !enclosed &&
                               code_word_is_for_iter(trace->root, trace->anchor);
    int saw_peeled_anchor = 0, prelinked = 0;
    for (uint32_t e = 0; e < trace->nexits; e++) {
        _PyTraceExitInfo *info = &trace->exits[e];
        info->side_threshold = t_side;
        info->side_return_aborts = 0;
        if (info->peeled_dup && info->word == trace->anchor) {
            saw_peeled_anchor = 1;
        }
        int for_iter_end = root_anchor_for_iter &&
                           info->nframes == 1 && info->word == trace->anchor;
        int leaves_loop = is_root_on && !enclosed && info->nframes == 1 &&
                          (info->word < trace->anchor ||
                           (loop_end > trace->anchor && info->word > loop_end));
        int ineligible = t_side <= 0 ||
                         info->kind == _PyJIT_SNAP_RAISE ||
                         info->kind == _PyJIT_SNAP_COMPLETE ||
                         info->kind == _PyJIT_SNAP_CONT ||
                         info->end ||
                         trace->base.depth >= max_depth ||
                         for_iter_end || leaves_loop ||
                         (mgr->mode == _PyTRACE_ON && info->peeled_dup &&
                          info->word == trace->anchor);
        if (ineligible) {
            info->side_state = _PyTRACE_SIDE_INELIGIBLE;
            info->side_count = 0;
            if (root_exec != NULL && !info->peeled_dup && prelinked < 2 &&
                ((for_iter_end && saw_peeled_anchor) || leaves_loop))
            {
                try_prelink_method_exit(mgr, trace, e, root_exec);
                prelinked += (info->fast_link.size > 0);
            }
        }
        else {
            info->side_state = _PyTRACE_SIDE_COUNTING;
            info->side_count = t_side;
            if (trace->base.tree != NULL) {
                trace->base.tree->side_eligible_exits++;
            }
        }
    }
}

int
_PyTracePolicy_CanAdmitSideExit(const _PyTraceManager *mgr,
                                _PyCompiledTrace *trace, uint32_t exit)
{
    _PyTraceExitInfo *info = &trace->exits[exit];
    _PyTrace *root = trace->base.tree;
    if (root == NULL) {
        info->side_state = _PyTRACE_SIDE_UNLINKED;
        info->side_count = 0;
        return 0;
    }
    if (!_PyTracePolicy_IsEnabled(mgr) ||
        root->nsides >= _PyTracePolicy_MaxSides(mgr) ||
        _PyTracePolicy_TreeBudgetFull(mgr, root, 1) ||
        _PyTracePolicy_GlobalBudgetFull(mgr, 1) ||
        (mgr->use_heat_gate &&
         (root->has_mat_residual || root->l3_residual_calls > 0)))
    {
        info->side_state = _PyTRACE_SIDE_INELIGIBLE;
        info->side_count = 0;
        return 0;
    }
    if (mgr->use_heat_gate) {
        uint64_t iters = _PyTrace_TreeCompletedIterations(root);
        uint64_t need = (uint64_t)info->side_threshold *
                        (1u + (uint64_t)(root->nsides / 4));
        uint64_t ratio_mul = info->peeled_dup ? 200u : 400u;
        if (info->count < need || (iters > 0 && info->count * ratio_mul < iters)) {
            info->side_state = _PyTRACE_SIDE_COUNTING;
            info->side_count = info->side_threshold;
            return 0;
        }
    }
    return 1;
}

int
_PyTracePolicy_CheckSideGlobalBudget(PyInterpreterState *Py_UNUSED(interp),
                                     _PyTraceManager *mgr,
                                     const _PyTrace *Py_UNUSED(root),
                                     _PyTraceExitInfo *info)
{
    if (!_PyTracePolicy_GlobalBudgetFull(mgr, 1)) {
        return 1;
    }
    info->side_state = _PyTRACE_SIDE_INELIGIBLE;
    info->side_count = 0;
    return 0;
}

int
_PyTracePolicy_CanInstallSide(const _PyTraceManager *mgr, const _PyTrace *root,
                              size_t side_bytes)
{
    return root->nsides < _PyTracePolicy_MaxSides(mgr) &&
           !_PyTracePolicy_TreeBudgetFull(mgr, root, side_bytes) &&
           !_PyTracePolicy_GlobalBudgetFull(mgr, side_bytes);
}

/* ---- Window lifecycle hooks & structured retirement dumps ---- */

static void
tree_window_free(TraceTreeWindow *ws)
{
    if (ws == NULL) {
        return;
    }
    for (uint32_t i = 0; i < ws->nnodes; i++) {
        PyMem_RawFree(ws->nodes[i].baseline);
        PyMem_RawFree(ws->nodes[i].is_terminal);
    }
    PyMem_RawFree(ws->nodes);
    PyMem_RawFree(ws);
}

static TraceTreeWindow *
tree_window_find(const _PyTraceManager *mgr, const _PyTrace *root)
{
    const _PyTracePolicyState *st = mgr != NULL ? mgr->policy_state : NULL;
    for (TraceTreeWindow *ws = st != NULL ? st->trees : NULL;
         ws != NULL; ws = ws->next)
    {
        if (ws->root == root) {
            return ws;
        }
    }
    return NULL;
}

static TraceNodeWindow *
tree_window_find_node(TraceTreeWindow *ws, const _PyCompiledTrace *trace,
                      uint32_t exit)
{
    for (uint32_t i = 0; i < ws->nnodes; i++) {
        if (ws->nodes[i].trace == trace && exit < ws->nodes[i].nexits) {
            return &ws->nodes[i];
        }
    }
    return NULL;
}

static uint8_t
classify_exit_terminal(const TraceTreeWindow *ws,
                       const _PyCompiledTrace *ct,
                       const _PyTraceExitInfo *info)
{
    if (info->nframes != 1) {
        return 0;
    }
    if (ct->base.depth == 0) {
        if (info->kind != _PyJIT_SNAP_BEFORE && info->kind != _PyJIT_SNAP_AT) {
            return 0;
        }
        return (ws->anchor_is_for_iter && !info->peeled_dup &&
                info->word == ct->anchor) ||
               info->word < ct->anchor ||
               (ws->loop_end > ct->anchor && info->word > ws->loop_end);
    }
    return (info->end && info->link == NULL) ? 1 : 0;
}

static int
tree_window_add_node(TraceTreeWindow *ws, const _PyCompiledTrace *ct)
{
    if (ws->nnodes >= ws->cap_nodes) {
        uint32_t new_cap = ws->cap_nodes ? ws->cap_nodes * 2u : 4u;
        TraceNodeWindow *grown = PyMem_RawRealloc(
            ws->nodes, (size_t)new_cap * sizeof(*grown));
        if (grown == NULL) {
            return -1;
        }
        ws->nodes = grown;
        ws->cap_nodes = new_cap;
    }
    uint32_t nexits = ct->nexits;
    uint64_t *baseline = NULL;
    uint8_t *is_terminal = NULL;
    if (nexits > 0) {
        baseline = PyMem_RawCalloc(nexits, sizeof(*baseline));
        is_terminal = PyMem_RawCalloc(nexits, sizeof(*is_terminal));
        if (baseline == NULL || is_terminal == NULL) {
            PyMem_RawFree(baseline);
            PyMem_RawFree(is_terminal);
            return -1;
        }
        for (uint32_t e = 0; e < nexits; e++) {
            baseline[e] = ct->exits[e].count;
            is_terminal[e] = classify_exit_terminal(ws, ct, &ct->exits[e]);
        }
    }
    ws->nodes[ws->nnodes++] = (TraceNodeWindow){
        .trace = ct, .nexits = nexits,
        .baseline = baseline, .is_terminal = is_terminal,
    };
    return 0;
}

static void
tree_window_advance(TraceTreeWindow *ws, const _PyTrace *root, uint64_t now_iters)
{
    if (ws == NULL) {
        return;
    }
    for (uint32_t i = 0; i < ws->nnodes; i++) {
        TraceNodeWindow *node = &ws->nodes[i];
        for (uint32_t e = 0; e < node->nexits; e++) {
            node->baseline[e] = node->trace->exits[e].count;
        }
    }
    ws->win_start_iters = now_iters;
    ws->win_start_mat_frames = root->mat_frames;
    ws->accum_expensive = 0;
    ws->accum_terminal = 0;
    ws->window_num++;
}

void
_PyTracePolicy_OnRootInstalled(_PyTraceManager *mgr, _PyTrace *root)
{
    if (mgr == NULL || mgr->mode != _PyTRACE_ON || root == NULL) {
        return;
    }
    _PyTracePolicyState *st = policy_state_get(mgr, 1);
    if (st == NULL) {
        return;
    }
    const _PyCompiledTrace *ct_root = (const _PyCompiledTrace *)root;
    TraceTreeWindow *ws = PyMem_RawCalloc(1, sizeof(*ws));
    if (ws == NULL) {
        return;
    }
    _PyCodeExec *root_exec = root->owner != NULL ? root->owner->exec : NULL;
    uint32_t backedge = root->owner != NULL ? root->owner->word : ct_root->anchor;
    ws->root = root;
    if (st->pending_root == root) {
        ws->is_numeric = st->pending_is_numeric;
        st->pending_root = NULL;
        st->pending_is_numeric = 0;
    }
    ws->anchor_is_for_iter = (uint8_t)code_word_is_for_iter(ct_root->root,
                                                            ct_root->anchor);
    find_loop_extent(root_exec, ct_root->anchor, backedge,
                     &ws->loop_end, NULL, NULL);
    ws->win_start_mat_frames = root->mat_frames;
    if (tree_window_add_node(ws, ct_root) < 0) {
        tree_window_free(ws);
        return;
    }
    ws->next = st->trees;
    st->trees = ws;
}

void
_PyTracePolicy_OnSideInstalled(_PyTraceManager *mgr, _PyTrace *root,
                               const _PyCompiledTrace *parent, uint32_t exit,
                               const _PyCompiledTrace *side)
{
    _PyCompiledTrace *ct_root = (_PyCompiledTrace *)root;
    TraceTreeWindow *ws = tree_window_find(mgr, root);
    if (ws != NULL) {
        TraceNodeWindow *node = tree_window_find_node(ws, parent, exit);
        if (node != NULL) {
            node->baseline[exit] = parent->exits[exit].count;
        }
        (void)tree_window_add_node(ws, side);
    }
    uint64_t now = _PyTrace_TreeCompletedIterations(root);
    uint64_t win_start = ws != NULL ? ws->win_start_iters : ct_root->seen_iters;
    if (now > win_start && root->nsides <= 3) {
        ct_root->window_exits /= 2;
    }
}

void
_PyTracePolicy_OnMethodExitLinked(_PyTraceManager *mgr,
                                  const _PyCompiledTrace *trace,
                                  uint32_t exit)
{
    if (trace == NULL || trace->base.tree == NULL) {
        return;
    }
    TraceTreeWindow *ws = tree_window_find(mgr, trace->base.tree);
    TraceNodeWindow *node = ws != NULL ? tree_window_find_node(ws, trace, exit) : NULL;
    if (node != NULL) {
        uint64_t cur = trace->exits[exit].count;
        if (cur > node->baseline[exit]) {
            uint64_t delta = cur - node->baseline[exit];
            ws->accum_expensive += delta;
            if (node->is_terminal[exit]) {
                ws->accum_terminal += delta;
            }
            node->baseline[exit] = cur;
        }
    }
}

void
_PyTracePolicy_OnTreeUnlinked(_PyTraceManager *mgr, const _PyTrace *root,
                              _PyTraceUnlink cause)
{
    (void)cause;
    _PyTracePolicyState *st = policy_state_get(mgr, 0);
    if (st == NULL || root == NULL) {
        return;
    }
    for (TraceTreeWindow **link = &st->trees; *link != NULL; link = &(*link)->next) {
        if ((*link)->root == root) {
            TraceTreeWindow *ws = *link;
            *link = ws->next;
            tree_window_free(ws);
            return;
        }
    }
}

static void
record_retirement(_PyTraceManager *mgr, const _PyCompiledTrace *root,
                  const TraceTreeWindow *ws, const TraceWindowMetrics *wm,
                  const char *reason, uint64_t min_iters, uint64_t total_iters,
                  uint8_t retired_count)
{
    if (!mgr->dump_summary) {
        return;
    }
    _PyTracePolicyState *st = policy_state_get(mgr, 1);
    if (st == NULL) {
        return;
    }
    st->total_retirements++;
    if (st->nretirements >= _PyTRACE_MAX_RETIREMENT_RECORDS) {
        return;
    }
    if (st->retirements == NULL) {
        st->retirements = PyMem_RawCalloc(
            _PyTRACE_MAX_RETIREMENT_RECORDS, sizeof(*st->retirements));
        if (st->retirements == NULL) {
            return;
        }
    }
    TraceRetirementRecord *rec = &st->retirements[st->nretirements++];
    *rec = (TraceRetirementRecord){
        .reason = reason,
        .window_num = ws != NULL ? ws->window_num : 0u,
        .total_iters = total_iters,
        .window_iters = wm->iters,
        .window_unlinked = wm->unlinked,
        .window_method = wm->method_exits,
        .window_terminal = wm->terminal_exits,
        .window_expensive = wm->expensive_exits,
        .window_linked = wm->linked,
        .window_mat_frames = wm->mat_frames,
        .min_iters = min_iters,
        .dom_word = wm->dom_word,
        .dom_count = wm->dom_count,
        .nsides = root->base.nsides,
        .code_bytes = root->base.tree_code_bytes,
        .retired_count = retired_count,
    };
    PyOS_snprintf(rec->name, sizeof(rec->name), "%s", root->name);
}

void
_PyTracePolicy_DumpRetirements(FILE *out, const _PyTraceManager *mgr)
{
    const _PyTracePolicyState *st = mgr != NULL ? mgr->policy_state : NULL;
    if (st == NULL || st->nretirements == 0 || st->retirements == NULL) {
        return;
    }
    if (st->total_retirements > st->nretirements) {
        fprintf(out, "Retirements (shown %" PRIu32 " of %" PRIu64 "):\n",
                st->nretirements, st->total_retirements);
    }
    else {
        fprintf(out, "Retirements (%" PRIu32 "):\n", st->nretirements);
    }
    for (uint32_t i = 0; i < st->nretirements; i++) {
        const TraceRetirementRecord *r = &st->retirements[i];
        fprintf(out,
                "  win=%" PRIu32 " reason=%s window_iters=%" PRIu64
                " window_unlinked=%" PRIu64 " (method=%" PRIu64
                " terminal=%" PRIu64 " expensive=%" PRIu64 ")"
                " window_linked=%" PRIu64 " mat_frames=%" PRIu64
                " min_iters=%" PRIu64 " dom_word=%" PRIu32 "(%" PRIu64 ")"
                " total_iters=%" PRIu64 " sides=%u bytes=%zu retired=%u"
                " trace=%s\n",
                r->window_num, r->reason, r->window_iters,
                r->window_unlinked, r->window_method,
                r->window_terminal, r->window_expensive,
                r->window_linked, r->window_mat_frames,
                r->min_iters, r->dom_word, r->dom_count,
                r->total_iters, (unsigned)r->nsides, r->code_bytes,
                (unsigned)r->retired_count, r->name);
    }
    fflush(out);
}

void
_PyTracePolicy_Fini(_PyTraceManager *mgr)
{
    if (mgr == NULL || mgr->policy_state == NULL) {
        return;
    }
    _PyTracePolicyState *st = mgr->policy_state;
    mgr->policy_state = NULL;
    for (TraceTreeWindow *ws = st->trees; ws != NULL; ) {
        TraceTreeWindow *next = ws->next;
        tree_window_free(ws);
        ws = next;
    }
    PyMem_RawFree(st->retirements);
    PyMem_RawFree(st);
}

/* ---- Two-checkpoint tree retirement (64 probation / 256 steady-state) ---- */

static int
exit_materializes_frames(const _PyTraceExitInfo *info)
{
    for (uint32_t i = 1; i < info->nframes; i++) {
        if (info->frames[i].exec != NULL) {
            return 1;
        }
    }
    return 0;
}

static void
measure_window_deltas(const _PyCompiledTrace *root, const TraceTreeWindow *ws,
                      uint64_t now_iters, TraceWindowMetrics *wm)
{
    memset(wm, 0, sizeof(*wm));
    wm->dom_word = UINT32_MAX;
    if (ws == NULL) {
        wm->iters = now_iters >= root->seen_iters ? (now_iters - root->seen_iters) : 0u;
        wm->expensive_exits = root->window_exits;
        wm->unlinked = root->window_exits;
        return;
    }
    wm->iters = now_iters >= ws->win_start_iters ? (now_iters - ws->win_start_iters) : 0u;
    wm->mat_frames = root->base.mat_frames >= ws->win_start_mat_frames
        ? (root->base.mat_frames - ws->win_start_mat_frames) : 0u;
    wm->expensive_exits = ws->accum_expensive;
    wm->terminal_exits = ws->accum_terminal;
    for (uint32_t n = 0; n < ws->nnodes; n++) {
        const TraceNodeWindow *node = &ws->nodes[n];
        const _PyCompiledTrace *ct = node->trace;
        for (uint32_t e = 0; e < node->nexits; e++) {
            const _PyTraceExitInfo *info = &ct->exits[e];
            uint64_t cur = info->count;
            uint64_t delta = cur >= node->baseline[e] ? (cur - node->baseline[e]) : 0u;
            if (delta == 0) {
                continue;
            }
            if (info->link != NULL) {
                wm->linked += delta;
                if (!info->end) {
                    wm->linked_entries += delta;
                }
                if (exit_materializes_frames(info)) {
                    wm->expensive_exits += delta;
                }
                continue;
            }
            if (info->fast_link.start != NULL) {
                wm->method_exits += delta;
            }
            else {
                wm->expensive_exits += delta;
            }
            if (node->is_terminal[e]) {
                wm->terminal_exits += delta;
            }
            if (delta > wm->dom_count) {
                wm->dom_count = delta;
                wm->dom_word = info->word;
            }
        }
    }
    wm->unlinked = wm->method_exits + wm->expensive_exits;
}

static int
has_dominant_warming_side_exit(const _PyTraceManager *mgr,
                               const _PyCompiledTrace *root,
                               const TraceTreeWindow *ws,
                               const TraceWindowMetrics *wm)
{
    if (mgr->t_side <= 0 || root->base.nsides != 0 ||
        root->base.has_mat_residual || root->base.l3_residual_calls > 0 ||
        ws == NULL || ws->nnodes == 0 || ws->nodes[0].trace != root ||
        wm->unlinked == 0)
    {
        return 0;
    }
    const TraceNodeWindow *node = &ws->nodes[0];
    uint64_t best = 0;
    for (uint32_t e = 0; e < node->nexits; e++) {
        const _PyTraceExitInfo *info = &root->exits[e];
        if (info->link != NULL || info->end || node->is_terminal[e] ||
            info->side_state != _PyTRACE_SIDE_COUNTING ||
            info->side_aborts != 0 || info->side_count <= 0)
        {
            continue;
        }
        uint64_t cur = info->count;
        uint64_t delta = cur >= node->baseline[e] ? (cur - node->baseline[e]) : 0u;
        if (delta > best) {
            best = delta;
        }
    }
    return best * 10u >= wm->unlinked * 7u;
}

static int
tree_exit_account(PyInterpreterState *interp, _PyCompiledTrace *trace,
                  int count_to_copy)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    if (count_to_copy) {
        mgr->exits_to_copy++;
    }
    if (mgr->mode != _PyTRACE_ON || trace->base.tree == NULL) {
        return 0;
    }
    _PyCompiledTrace *root = (_PyCompiledTrace *)trace->base.tree;
    uint32_t w = ++root->window_exits;
    if (root->iterations == NULL) {
        if (w >= _PyTRACE_THRASH_WINDOW) {
            root->window_exits = 0;
        }
        return 0;
    }

    TraceTreeWindow *ws = NULL;
    TraceWindowMetrics wm;
    const char *retire_reason = NULL;
    uint64_t min_iters = 0, now = 0;

    if (mgr->use_heat_gate && root->seen_iters == 0 &&
        w == _PyTRACE_PROBATION_WINDOW)
    {
        now = _PyTrace_TreeCompletedIterations(&root->base);
        ws = tree_window_find(mgr, &root->base);
        measure_window_deltas(root, ws, now, &wm);
        min_iters = (uint64_t)_PyTRACE_PROBATION_EXP_ITERS * wm.expensive_exits;
        if (wm.expensive_exits == 0 || wm.iters >= min_iters ||
            has_dominant_warming_side_exit(mgr, root, ws, &wm))
        {
            return 0;
        }
        retire_reason = "early_thrash";
        root->window_exits = 0;
        root->seen_iters = now;
        root->seen_linked = _PyTrace_TreeLinkedExits(&root->base);
    }
    else if (w < _PyTRACE_THRASH_WINDOW) {
        return 0;
    }
    else {
        root->window_exits = 0;
        uint64_t prev_seen = root->seen_iters;
        now = _PyTrace_TreeCompletedIterations(&root->base);
        uint64_t iterations = now - prev_seen;
        root->seen_iters = now;
        root->seen_linked = _PyTrace_TreeLinkedExits(&root->base);
        ws = tree_window_find(mgr, &root->base);
        measure_window_deltas(root, ws, now, &wm);
        if (mgr->use_heat_gate) {
            uint64_t linked_non_num = (ws != NULL && !ws->is_numeric)
                ? wm.linked_entries : 0u;
            min_iters =
                (uint64_t)_PyTRACE_STEADY_EXP_ITERS * wm.expensive_exits +
                (uint64_t)_PyTRACE_STEADY_METH_ITERS * wm.method_exits +
                (uint64_t)_PyTRACE_STEADY_LINKED_NON_NUM * linked_non_num;
        }
        else {
            min_iters = (uint64_t)_PyTRACE_THRASH_ITERS * _PyTRACE_THRASH_WINDOW;
        }
        if (iterations >= min_iters) {
            tree_window_advance(ws, &root->base, now);
            if (root->base.owner != NULL && now >= 65536u) {
                root->base.owner->retired = 0;
            }
            return 0;
        }
        retire_reason = "low_iters";
    }

    _PyTraceEntry *entry = root->base.owner;
    uint8_t next_retired = entry->retired < UINT8_MAX
        ? (uint8_t)(entry->retired + 1u) : UINT8_MAX;
    record_retirement(mgr, root, ws, &wm, retire_reason, min_iters, now,
                      next_retired);
    mgr->aborts[_PyTrace_ABORT_THRASH]++;
    _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_EXITS);
    entry->retired = next_retired;
    entry->short_trip_probing = 0;

    if (entry->retired >= _PyTRACE_COOLDOWN_MAX_FAILS) {
        blacklist_perm(interp, entry, _PyTRACE_REJECT_SEMANTIC_BARRIER, 1);
        return 1;
    }
    if (mgr->use_heat_gate) {
        if (entry->temp_resamples <= _PyTRACE_COOLDOWN_MAX_STEP) {
            entry->temp_resamples++;
        }
        entry->reject_reason = _PyTRACE_REJECT_UNSTABLE_FEEDBACK;
        _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_COOLDOWN_THRASH);
        propagate_header_retirement(interp, entry, 1);
    }
    else {
        entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
        propagate_header_retirement(interp, entry, 0);
    }
    _PyTrace_ArmEntry(entry);
    _PyTrace_VerifyOsrState(interp, entry->exec);
    return 1;
}

int
_PyTrace_TreeExit(PyInterpreterState *interp, _PyCompiledTrace *trace)
{
    return tree_exit_account(interp, trace, 1);
}

int
_PyTrace_TreeMaterializedExit(PyInterpreterState *interp,
                              _PyCompiledTrace *trace)
{
    return tree_exit_account(interp, trace, 0);
}

void
_PyTracePolicy_OnRootUnprofitable(PyInterpreterState *interp,
                                  _PyTraceEntry *entry)
{
    _PyTraceManager *mgr = _PyTrace_ManagerOf(interp);
    assert(entry->trace == NULL);
    mgr->aborts[_PyTrace_ABORT_DECLINED]++;
    entry->retired = _PyTRACE_MAX_RETIREMENTS;
    blacklist_perm(interp, entry, _PyTRACE_REJECT_SEMANTIC_BARRIER, 1);
}

void
_PyTracePolicy_RecordUnlink(_PyTraceManager *mgr, _PyTraceUnlink cause)
{
    assert((unsigned)cause < _PyTRACE_UNLINK_COUNT);
    mgr->trees_unlinked++;
    mgr->unlinks_by_cause[cause]++;
}

#endif  /* _PY_JIT_SUPPORTED */
