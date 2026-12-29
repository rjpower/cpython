/*
 * Trace-JIT admission, code-byte budget, eviction, backoff, and retirement
 * policy (_PyTracePolicy_*) consulted by manager.c, record.c, tree.c, and
 * reduce.c.
 *
 * Centralizes root heat/mean-trip/complexity pre-filters, global and
 * per-tree code budgets, cold-tree eviction, abort backoff, thrash
 * retirement, residual call-site demotion, and side-exit admission so the
 * other trace modules act as pure executors. Entry storage and OSR site
 * patching live in manager.c.
 */

#include "Python.h"
#include "pycore_code.h"            // _PyCode_GetExec()
#include "pycore_dict.h"            // _PyDictIterObject
#include "pycore_feedback.h"        // FB_MEGA, FB_POLY, _PyFbCall, _PyFb_PolyOf()
#include "pycore_function.h"        // _PyFunction_IsVersionValid()
#include "pycore_honesty.h"         // Py_HONESTY_SCOPES
#include "pycore_interpframe.h"     // _PyFrame_NumSlotsForCodeObject()
#include "pycore_jit.h"             // _PyJIT_OFF
#include "pycore_lock.h"            // PyMutex
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_range.h"           // _PyRangeIterObject
#include "pycore_rop_metadata.h"    // ROP_HANDLER_Call_Generic, ROP_FAMILY_ForIter
#include "pycore_setobject.h"       // _PySetIterObject
#include "pycore_value.h"           // PyValue_IsTaggedIndex(), PyValue_UntagIndex()
#define PYJIT_ALLOW_TRACE_MANAGER_IMPL 1
#include "manager_impl.h"
#include "jit_ir.h"          // _PyJitIR, _PyJit_Ops, _PyJitOp_TransfersCallHomes()
#include "jit_policy.h"      // _PyJitPolicy_AllowTraceRoot()
#include "jit_trace_target.h" // _PyTraceTarget_LinkMethodExit()

#include <inttypes.h>
#include <string.h>

#ifdef _PY_JIT_SUPPORTED

/* Declarative pre-admission cost policy table (default heat-gated mode).
 * Centralizes all root admission thresholds so trace recording is only
 * triggered when expected steady-state gain beats Tier-2 Method JIT. */
typedef struct {
    /* Mean loop trip count (backedges / completed preheader entries) gates. */
    uint32_t min_mean_trip_top_level;
    uint32_t min_mean_trip_severe_top_level;
    uint32_t min_mean_trip_nested;
    uint32_t min_mean_trip_severe_nested;
    uint8_t  max_short_trip_windows;
    /* Static & feedback complexity gates over full [header, loop_end). */
    uint32_t max_loop_words;
    uint32_t max_loop_branches;
    uint32_t max_dispatch_backedges;
    uint32_t max_dispatch_branches;
    uint32_t max_path_fanout;
    uint32_t max_mega_sites;
    uint32_t max_poly_sites;
    uint32_t max_mega_call_sites;
    /* ForIter container pre-filter bounds. */
    Py_ssize_t foriter_nested_min_len;
    Py_ssize_t foriter_top_level_min_len;
    uint8_t  foriter_max_indexed_short_trips;
    uint8_t  foriter_range_defer_limit;
    uint8_t  foriter_max_range_short_trips;
} _PyTraceRootCostPolicy;

static const _PyTraceRootCostPolicy TRACE_ROOT_COST_POLICY = {
    .min_mean_trip_top_level         = 18u,
    .min_mean_trip_severe_top_level  = 12u,
    .min_mean_trip_nested            = 8u,
    .min_mean_trip_severe_nested     = 4u,
    .max_short_trip_windows          = 2u,
    .max_loop_words                  = 128u,
    .max_loop_branches               = 10u,
    .max_dispatch_backedges          = 4u,
    .max_dispatch_branches           = 5u,
    .max_path_fanout                 = 6u,
    .max_mega_sites                  = 0u,
    .max_poly_sites                  = 3u,
    .max_mega_call_sites             = 0u,
    .foriter_nested_min_len          = 8,
    .foriter_top_level_min_len       = 20,
    .foriter_max_indexed_short_trips = 3u,
    .foriter_range_defer_limit       = 4u,
    .foriter_max_range_short_trips   = 5u,
};

/* ---- Names for diagnostics & telemetry ---- */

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
    if (cause < 0 || cause >= _PyTRACE_UNLINK_COUNT) {
        return "?";
    }
    return unlink_names[cause];
}

const char *
_PyTrace_SideStateName(int state)
{
    if (state < 0 || state >= _PyTRACE_SIDE_STATE_COUNT) {
        return "?";
    }
    return side_state_names[state];
}

/* ---- Initialization, configuration & mode predicates ---- */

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
        /* Explicit threshold override disables default-mode heat ratio gating
         * and depth/peel threshold scaling so the configured count applies
         * directly. */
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
    return mgr->mode == _PyTRACE_ON
           ? _PyTRACE_MAX_SIDES : _PyTRACE_TEST_MAX_SIDES;
}

uint8_t
_PyTracePolicy_MaxSideDepth(const _PyTraceManager *mgr)
{
    return mgr->mode == _PyTRACE_ON
           ? _PyTRACE_MAX_SIDE_DEPTH : _PyTRACE_TEST_MAX_SIDE_DEPTH;
}

/* ---- Recorder & reducer inlining/residual policies ---- */

/* A callee that dominated an over-long log stays opaque in default mode; test
 * modes record it again so its own loops can still be exercised. */
int
_PyTracePolicy_CalleeMarkedResidual(PyInterpreterState *interp,
                                    const _PyCodeExec *exec)
{
    const _PyTraceManager *mgr = interp->ceval.trace;
    return mgr != NULL && mgr->mode == _PyTRACE_ON &&
           exec != NULL && (exec->trace_flags & _PyTRACE_F_RESIDUAL) != 0;
}

/* Default mode keeps non-inlinable callees opaque during recording rather than
 * recording and skipping their entries in the reducer. */
int
_PyTracePolicy_KeepOpaqueUninlinable(PyInterpreterState *interp)
{
    const _PyTraceManager *mgr = interp->ceval.trace;
    return mgr != NULL && mgr->mode == _PyTRACE_ON;
}

/* Default mode allows bounded residual retries so loops calling an inlined
 * callee that hits a refusal (such as an inner Jump.Warm loop) retry with that
 * call site running residually instead of permanently blacklisting the outer
 * loop.  Test modes keep the full retry cap. */
#define _PyTRACE_DEFAULT_RESIDUAL_RETRIES 3

int
_PyTracePolicy_AllowResidualRetry(PyInterpreterState *interp)
{
    const _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL || mgr->mode != _PyTRACE_ON) {
        return 4;
    }
    return _PyTRACE_DEFAULT_RESIDUAL_RETRIES;
}

/* Default mode caps inlining depth and distinct inlined code objects per
 * recording to bound trace code size, snapshot count, and compile time on
 * deep/branchy call graphs; test and stress modes keep the full log bounds. */
#define _PyTRACE_DEFAULT_MAX_INLINE_DEPTH 4
#define _PyTRACE_DEFAULT_MAX_INLINE_CODES 6

int
_PyTracePolicy_MaxInlineDepth(PyInterpreterState *interp)
{
    const _PyTraceManager *mgr = interp->ceval.trace;
    return (mgr != NULL && mgr->mode == _PyTRACE_ON)
           ? _PyTRACE_DEFAULT_MAX_INLINE_DEPTH : _PyTrace_MAX_DEPTH;
}

int
_PyTracePolicy_MaxInlineCodes(PyInterpreterState *interp)
{
    const _PyTraceManager *mgr = interp->ceval.trace;
    return (mgr != NULL && mgr->mode == _PyTRACE_ON)
           ? _PyTRACE_DEFAULT_MAX_INLINE_CODES : _PyTrace_MAX_CODES;
}

/* Whether the recorder should classify and inline a generic or polymorphic
 * call word.  In default mode, avoid specializing megamorphic call sites
 * (FB_MEGA, 5+ observed targets) at any depth, and polymorphic call sites
 * inside already-inlined callees (depth > 0 with >= 2 observed targets) or
 * saturated 4-way depth-0 sites, which otherwise materialize frames or
 * guard-exit-thrash.  At depth 0, 2-3 way polymorphic call sites (such as
 * tight dispatch loops) remain eligible so root + side traces can inline
 * each callee instead of falling back to nested residual call.Native. */
int
_PyTracePolicy_ShouldInlineCall(PyInterpreterState *interp, int arm,
                                const _PyIRWord *words, const _PyInstr *word,
                                int depth)
{
    const _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL || mgr->mode != _PyTRACE_ON) {
        return 1;
    }
    if (arm != ROP_HANDLER_Call_Generic && arm != ROP_HANDLER_Call_PolyExact) {
        return 1;
    }
    uint32_t fb_idx = (uint32_t)IR_D(word[0]);
    const _PyFbHeader *fb = _PyIR_FbEntry(words, fb_idx);
    if (fb == _PyIR_FbEntry(words, IR_FB_SHARED)) {
        return 1;
    }
    if (fb->state == FB_MEGA) {
        return 0;
    }
    if (fb->state == FB_POLY && fb->poly != 0) {
        const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(words), fb);
        int occupied = 0;
        for (int i = 0; i < FB_POLY_SIZE; i++) {
            if (poly->handler[i] != 0) {
                occupied++;
            }
        }
        int limit = depth > 0 ? 2 : FB_POLY_SIZE;
        if (occupied >= limit) {
            return 0;
        }
    }
    return 1;
}

/* Peeling caps: pure/flush-free loops peel up to 4000 IR ops (admitting large
 * numeric kernels like nbody), whereas default-mode loops containing flushes /
 * Python calls cap peeling at 900 ops so peeling does not double a huge
 * call-heavy body past L1i (e.g. raytrace Scene.render at ~1550 ops -> 52 KB)
 * when runs_python kills mutable loads anyway. */
#define _PyTRACE_PEEL_MAX_INS 4000u
#define _PyTRACE_PEEL_FLUSH_MAX_INS 900u

int
_PyTracePolicy_ShouldPeel(PyInterpreterState *interp,
                          uint32_t carry_length, int carry_flushes)
{
    const _PyTraceManager *mgr = interp != NULL ? interp->ceval.trace : NULL;
    if (mgr != NULL && mgr->mode == _PyTRACE_ON && carry_flushes &&
        carry_length > _PyTRACE_PEEL_FLUSH_MAX_INS) {
        return 0;
    }
    return carry_length <= _PyTRACE_PEEL_MAX_INS;
}

/* Default mode aborts outer-loop recordings that unroll a nested inner loop
 * (> 1 inner backedge without returning to the root header). */
int
_PyTracePolicy_ForbidInnerLoopUnroll(PyInterpreterState *interp)
{
    const _PyTraceManager *mgr = interp != NULL ? interp->ceval.trace : NULL;
    return mgr != NULL && mgr->mode == _PyTRACE_ON;
}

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
is_opaque_c_call_op(uint16_t op, const _PyJitOpInfo *info)
{
    return info->lowering == _PyJIT_LOWER_CALL &&
           _PyJitOp_EntersPythonDirectly(info) &&
           info->dead_frame == 0 &&
           !is_residual_py_call_op(op);
}

static int
is_unboxed_arith_op(uint16_t op)
{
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

/* Return 1 if SSA ref `r` directly comes from an unboxed integer value
 * (val.IntScaled / val.IntIndex / unboxed integer arithmetic) rather than
 * tag-bit masking on a boxed PyValue word. */
static int
is_unboxed_int_ref(JitInsSpan sp, _PyJitRef r)
{
    if (r == _PyJIT_NO_REF || r >= sp.n) {
        return 0;
    }
    uint16_t op = sp.ins[r].op;
    return op == _PyJIT_OP_val_IntScaled ||
           op == _PyJIT_OP_val_IntIndex ||
           op == _PyJIT_OP_arith_AddChecked ||
           op == _PyJIT_OP_arith_SubChecked ||
           op == _PyJIT_OP_arith_MulChecked ||
           op == _PyJIT_OP_arith_NegChecked ||
           op == _PyJIT_OP_arith_LshiftChecked ||
           op == _PyJIT_OP_arith_RshiftScaled ||
           op == _PyJIT_OP_arith_FloorDivChecked ||
           op == _PyJIT_OP_arith_ModScaled ||
           op == _PyJIT_OP_arith_AbsChecked ||
           op == _PyJIT_OP_arith_MinScaled ||
           op == _PyJIT_OP_arith_MaxScaled;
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
        return is_unboxed_int_ref(sp, args[0]) ||
               is_unboxed_int_ref(sp, args[1]);
    }
    return 0;
}

/* Explicit container, buffer, and typed-sequence fast-path IR ops.
 * Deliberately excludes blanket _PyJitOp_IsRawMem() so incidental refcount
 * reads, frame out-slot loads, and fixed-offset object metadata accesses
 * never grant spurious container credit to call-heavy traces. */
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

static int
is_vm_root_ptr_op(uint16_t op)
{
    return op == _PyJIT_OP_core_Frame || op == _PyJIT_OP_core_Thread;
}

/* Return 1 if `ins` is a dynamic indexed raw-memory element load/store on a
 * typed buffer or container ring buffer (e.g. array.array, memoryview,
 * bytearray, deque block): imm == 0 with a dynamic address computation
 * (arith.Add or obj.AddressAt with a non-prelude dynamic index/offset) whose
 * base is not rooted directly in core.Frame or core.Thread. */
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
    if (addr->op == _PyJIT_OP_arith_Add && addr->nargs >= 2) {
        const _PyJitRef *aargs = _PyJitSpan_Operands(sp, addr);
        for (int i = 0; i < 2; i++) {
            _PyJitRef r = aargs[i];
            if (r != _PyJIT_NO_REF && r < sp.n &&
                is_vm_root_ptr_op(sp.ins[r].op))
            {
                return 0;
            }
        }
        return 1;
    }
    if (addr->op == _PyJIT_OP_obj_AddressAt && addr->nargs >= 2) {
        const _PyJitRef *aargs = _PyJitSpan_Operands(sp, addr);
        _PyJitRef r_base = aargs[0];
        _PyJitRef r_off = aargs[1];
        if (r_base != _PyJIT_NO_REF && r_base < sp.n &&
            is_vm_root_ptr_op(sp.ins[r_base].op))
        {
            return 0;
        }
        if (r_off != _PyJIT_NO_REF && r_off < sp.n &&
            !_PyJitOp_IsBlockPrelude(sp.ins[r_off].op))
        {
            return 1;
        }
    }
    return 0;
}

/* Classify genuine container/buffer fast-path IR instructions.
 * Returns 2 for explicit container mutations/lookups/typed-buffer element ops,
 * 1 for indexed List.items/Tuple.items loads (which also occur in ForIter.List
 * headers and therefore do not count as explicit body work alone), and 0
 * otherwise. */
static int
classify_container_fast_ins(const _PyJitIns *ins)
{
    if (is_explicit_container_fast_op(ins->op)) {
        return 2;
    }
    if (ins->op == _PyJIT_OP_obj_LoadField ||
        ins->op == _PyJIT_OP_obj_StoreField)
    {
        switch (ins->field) {
            case _PyJIT_FIELD_Bytes_sval:
            case _PyJIT_FIELD_ByteArray_start:
            case _PyJIT_FIELD_MemoryView_buf:
            case _PyJIT_FIELD_BufferLeaseView_buf:
                return 2;
            case _PyJIT_FIELD_List_items:
            case _PyJIT_FIELD_Tuple_items:
                if (ins->op == _PyJIT_OP_obj_StoreField) {
                    return 2;
                }
                return ins->nargs >= 2 ? 1 : 0;
            default:
                break;
        }
    }
    return 0;
}

/* Honesty-scope instrumentation in assertion builds emits ~95 bytes of
 * enter/leave code per C helper call; scale code-size gates accordingly so
 * release-sized roots are not falsely declined in assertion builds. */
#ifdef Py_HONESTY_SCOPES
#  define _PyTRACE_CODE_LEN_SCALE 2u
#else
#  define _PyTRACE_CODE_LEN_SCALE 1u
#endif
#define _PyTRACE_MAX_ROOT_CODE_LEN          (36864u * _PyTRACE_CODE_LEN_SCALE)
#define _PyTRACE_MAX_NON_NUMERIC_CODE_LEN   (16384u * _PyTRACE_CODE_LEN_SCALE)
#define _PyTRACE_HEAVY_SPILLS               36u
#define _PyTRACE_MAX_REAL_FRAMES            3u
#define _PyTRACE_REAL_FRAME_CODE_LEN        (16384u * _PyTRACE_CODE_LEN_SCALE)
#define _PyTRACE_MAT_RESIDUAL_CODE_LEN      (8192u * _PyTRACE_CODE_LEN_SCALE)
#define _PyTRACE_RESIDUAL_CALL_CODE_LEN     (20480u * _PyTRACE_CODE_LEN_SCALE)
/* Positive-signal Tier-ROI acceptance thresholds (default heat-gated mode). */
#define _PyTRACE_ROI_UNBOXED_KERNEL_OPS     4u
#define _PyTRACE_ROI_CONTAINER_FAST_OPS     4u
#define _PyTRACE_ROI_MAX_C_EXT_CALLS        2u
#define _PyTRACE_ROI_INLINED_MAX_INSNS      450u
#define _PyTRACE_ROI_TIGHT_NUMERIC_INSNS    160u
#define _PyTRACE_ROI_TIGHT_CONTAINER_INSNS  120u
#define _PyTRACE_ROI_NUMERIC_INIT_OPS       6u
#define _PyTRACE_ROI_NUMERIC_INIT_INSNS     256u

static void
compute_trace_tier_roi(const _PyTraceLog *log, const _PyJitIR *ir,
                       _PyTraceTierROI *b)
{
    memset(b, 0, sizeof(*b));
    if (log != NULL) {
        uint32_t entered = 0;
        for (int i = 0; i < log->nentries; i++) {
            if (log->entries[i].event == _PyTrace_EVENT_ENTER) {
                entered++;
            }
        }
        if (entered == 0 && log->ncodes > 1) {
            entered = (uint32_t)(log->ncodes - 1);
        }
        b->inlined_py_calls = entered;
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
        if (info->lowering == _PyJIT_LOWER_CALL) {
            b->c_calls++;
            if (_PyJitOp_EntersPythonDirectly(info)) {
                b->python_calls++;
            }
        }
        if (is_opaque_c_call_op(op, info) && !is_explicit_container_fast_op(op)) {
            b->c_ext_calls++;
        }
        if (is_residual_py_call_op(op)) {
            b->residual_py_calls++;
        }
        if (info->dead_frame != 0) {
            b->real_frames++;
        }
        if (info->new_frame ||
            op == _PyJIT_OP_frame_Materialize ||
            op == _PyJIT_OP_frame_InitImage)
        {
            b->frame_pushes++;
        }
        if (op == _PyJIT_OP_core_Guard) {
            b->guards++;
        }
        if (is_unboxed_arith_ins(ir, ins)) {
            b->unboxed_arith_ops++;
        }
        if (is_indexed_buffer_raw_mem_ins(ir, ins)) {
            /* A dynamic indexed element load/store on a typed buffer or
             * container ring buffer (e.g. array, memoryview, deque.append)
             * replaces an entire Python subscript/append operation. */
            b->container_fast_ops += 2u;
            b->explicit_container_ops += 2u;
        }
        else {
            int ckind = classify_container_fast_ins(ins);
            if (ckind > 0) {
                b->container_fast_ops++;
                if (ckind >= 2) {
                    b->explicit_container_ops++;
                }
            }
        }
    }
}

/* Positive-signal Trace-vs-Method Tier-ROI gate evaluated on optimized IR
 * BEFORE native emission.  Unlike a default-accept negative filter, a trace
 * in default heat-gated mode must prove positive value over the enclosing
 * Method-JIT unit through one of three signals:
 *  (a) unboxed numeric kernel (or tight call-free scalar loop),
 *  (b) genuine container/buffer fast-op loop (excluding raw-mem noise), or
 *  (c) frameless pure-Python inlined loop with zero residual/C calls. */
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
        /* Explicit trace_configure() override: preserve test-mode flexibility
         * while keeping post-emission physical limits active. */
        return 1;
    }
    /* Reject call-wrapper thrash and residual Python call bounces before
     * spending native backend compile time. */
    if (b->residual_py_calls > 0 ||
        b->c_ext_calls > _PyTRACE_ROI_MAX_C_EXT_CALLS)
    {
        return 0;
    }
    /* Materialized callee frames defeat frameless tracing; allow only a single
     * constructor frame when the loop executes a heavy unboxed numeric kernel
     * with zero residual Python calls. */
    if (eff_frames > 0) {
        return eff_frames == 1u &&
               b->unboxed_arith_ops >= _PyTRACE_ROI_NUMERIC_INIT_OPS &&
               b->loop_insns <= _PyTRACE_ROI_NUMERIC_INIT_INSNS;
    }
    /* Signal (a): Unboxed numeric kernel (or tight call-free scalar loop). */
    if (b->unboxed_arith_ops >= _PyTRACE_ROI_UNBOXED_KERNEL_OPS) {
        return 1;
    }
    if (b->c_ext_calls == 0 &&
        b->unboxed_arith_ops >= 1u &&
        b->loop_insns <= _PyTRACE_ROI_TIGHT_NUMERIC_INSNS)
    {
        return 1;
    }
    /* Signal (b): Genuine container/buffer fast-op loop. */
    if (b->container_fast_ops >= _PyTRACE_ROI_CONTAINER_FAST_OPS &&
        b->explicit_container_ops >= 2u)
    {
        return 1;
    }
    if (b->c_ext_calls <= 1u &&
        b->unboxed_arith_ops >= 2u &&
        b->container_fast_ops >= 2u &&
        b->explicit_container_ops >= 1u)
    {
        return 1;
    }
    if (b->c_ext_calls == 0 &&
        b->explicit_container_ops >= 2u &&
        b->loop_insns <= _PyTRACE_ROI_TIGHT_CONTAINER_INSNS)
    {
        return 1;
    }
    /* Signal (c): Frameless pure-Python inlined loop with zero residual/C calls. */
    if (b->inlined_py_calls >= 1u &&
        b->c_ext_calls == 0 &&
        b->loop_insns <= _PyTRACE_ROI_INLINED_MAX_INSNS)
    {
        return 1;
    }
    /* Default-reject: stay in Method-JIT when no positive trace payoff exists. */
    return 0;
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
    /* Subtract root call sites intentionally demoted to residual by
     * reactive polymorphic demotion so demoted loops still retain
     * their trace while frame-materializing traces are rejected. */
    uint32_t unexp_residual = residual_calls > entry->nresidual_words
        ? (residual_calls - entry->nresidual_words) : 0u;
    if (trace_frames + unexp_residual >
        (uint32_t)entry->site.mj_uninlined_py_calls)
    {
        return 0;
    }
    return 1;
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

/* Forward declaration for per-manager policy state shared between
 * _PyTracePolicy_AcceptCompiledRoot() and _PyTracePolicy_OnRootInstalled(). */
typedef struct TraceTreeWindow TraceTreeWindow;

static void policy_record_pending_roi(const _PyTraceManager *mgr,
                                      const _PyTrace *root,
                                      const _PyTraceTierROI *roi);
static TraceTreeWindow *tree_window_find(const _PyTraceManager *mgr,
                                         const _PyTrace *root);
static int trace_is_non_numeric_call_bearing(const TraceTreeWindow *ws);
static int tree_window_side_grace_used(const TraceTreeWindow *ws);
static void window_iters_and_total_exits(const _PyCompiledTrace *ct_root,
                                         const TraceTreeWindow *ws,
                                         uint64_t now_iters,
                                         uint64_t *out_iters,
                                         uint64_t *out_total_exits);

int
_PyTracePolicy_AcceptCompiledRoot(PyInterpreterState *interp,
                                  const _PyTraceEntry *entry,
                                  _PyCompiledTrace *trace,
                                  const _PyTraceTierROI *roi)
{
    (void)entry;
    const _PyTraceManager *mgr = interp != NULL ? interp->ceval.trace : NULL;
    if (mgr == NULL || mgr->mode != _PyTRACE_ON) {
        return 1;
    }
    uint32_t trace_frames = roi != NULL ? roi->real_frames : 0u;
    if (roi != NULL && roi->frame_pushes > 0 && trace_frames == 0) {
        trace_frames = 1u;
    }
    uint32_t residual_calls = roi != NULL ? roi->residual_py_calls : 0u;
    /* Retain frame and residual counts on trace->base so unit republication
     * re-applies the Method-vs-Trace frameless-inline gate and runtime
     * retirement can distinguish call-bouncing traces. */
    trace->base.l3_trace_frames =
        (uint8_t)(trace_frames > UINT8_MAX ? UINT8_MAX : trace_frames);
    trace->base.l3_residual_calls =
        (uint8_t)(residual_calls > UINT8_MAX ? UINT8_MAX : residual_calls);
    if (residual_calls > 0 && trace_frames > 0) {
        trace->base.has_mat_residual = 1;
    }
    if (trace->code_len > _PyTRACE_MAX_ROOT_CODE_LEN) {
        return 0;
    }
    if (roi == NULL) {
        return 1;
    }
    if (mgr->use_heat_gate &&
        roi->unboxed_arith_ops < _PyTRACE_ROI_UNBOXED_KERNEL_OPS &&
        trace->code_len > _PyTRACE_MAX_NON_NUMERIC_CODE_LEN)
    {
        return 0;
    }
    if (trace_frames >= _PyTRACE_MAX_REAL_FRAMES &&
        (trace->code_len > _PyTRACE_REAL_FRAME_CODE_LEN ||
         (residual_calls > 0 &&
          trace->code_len > _PyTRACE_MAT_RESIDUAL_CODE_LEN)))
    {
        return 0;
    }
    if (residual_calls > 0 &&
        trace->code_len > _PyTRACE_RESIDUAL_CALL_CODE_LEN)
    {
        return 0;
    }
    if (trace->nspills >= _PyTRACE_HEAVY_SPILLS &&
        (roi->python_calls > 0 || trace_frames >= 1u))
    {
        return 0;
    }
    policy_record_pending_roi(mgr, &trace->base, roi);
    return 1;
}

/* Method-exit fast-link eligibility: lazily link repeatedly-taken unlinked
 * root-frame exits whose side-trace lifecycle is terminal (INELIGIBLE or
 * BLACKLISTED) when code budgets permit. */
#define _PyTRACE_METHOD_EXIT_MIN_HITS 4u
#define _PyTRACE_METHOD_EXIT_EST_BYTES 256u
#define _PyTRACE_METHOD_EXIT_MIN_ITERS 20u

int
_PyTracePolicy_CanLinkMethodExit(const _PyTraceManager *mgr,
                                 const _PyCompiledTrace *trace,
                                 const _PyTraceExitInfo *info)
{
    if (mgr == NULL || trace->kernel || trace->stress_state != NULL) {
        return 0;
    }
    if (info->nframes != 1 || info->nreleases != 0 ||
        info->link != NULL || info->fast_link.start != NULL ||
        info->stub == NULL || info->count < _PyTRACE_METHOD_EXIT_MIN_HITS) {
        return 0;
    }
    if (info->side_state != _PyTRACE_SIDE_INELIGIBLE &&
        info->side_state != _PyTRACE_SIDE_BLACKLISTED) {
        return 0;
    }
    /* Under default heat gating, wait until an unproven root (seen_iters == 0)
     * demonstrates steady-state profitability before emitting a method-exit
     * fast-link: otherwise the fast-link stub skips early-thrash / mean-trip
     * windows (64 / 128 exits) and lets 0-iter roots run to 256 exits. */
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
    if (trace->base.tree != NULL &&
        (_PyTracePolicy_GlobalBudgetFull(mgr, _PyTRACE_METHOD_EXIT_EST_BYTES) ||
         _PyTracePolicy_TreeBudgetFull(mgr, trace->base.tree,
                                       _PyTRACE_METHOD_EXIT_EST_BYTES))) {
        return 0;
    }
    return 1;
}

/* When a code object is re-specialised and publishes a new method-JIT unit, a
 * backedge blacklisted only by the return-abort streak is re-enabled because
 * its calls and returns may now differ. */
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

/* ---- Unified abort classification, rules & backoff ---- */

typedef struct {
    uint8_t at_first;       // first abort blacklists in _PyTRACE_ON
    uint8_t streak;         // consecutive/bounded aborts that blacklist in _PyTRACE_ON (0: none)
    uint8_t heat_gate_only; // apply streak only under default heat-gated _PyTRACE_ON
} abort_rule;

/* Per-cause abort policy table shared by root loops and side exits in default
 * mode.  Every abort counts toward _PyTRACE_MAX_ABORTS; a cause may also
 * blacklist at the first occurrence (generators, fiber switches), after a
 * consecutive return streak (which any other cause or a compile resets), or
 * after a fast streak of leaves/refused aborts under default heat-gated
 * _PyTRACE_ON so unviable trace loops promptly bypass OSR gates. */
static const abort_rule abort_rules[_PyTrace_STATUS_COUNT] = {
    [_PyTrace_ABORT_GENERATOR]    = {.at_first = 1},
    [_PyTrace_ABORT_FIBER_SWITCH] = {.at_first = 1},
    [_PyTrace_ABORT_RETURN]       = {.streak = _PyTRACE_MAX_RETURN_ABORTS},
    [_PyTrace_ABORT_LEAVES]       = {.streak = 2, .heat_gate_only = 1},
    [_PyTrace_ABORT_REFUSED]      = {.streak = 2, .heat_gate_only = 1},
};

/* Doubling warm-up backoff (used for retired/evicted roots and side aborts). */
int32_t
_PyTracePolicy_Backoff(int32_t threshold)
{
    return threshold > INT32_MAX / 4 ? INT32_MAX / 2 : 2 * threshold;
}

/* Randomized abort backoff for roots: doubled plus up to half the old
 * threshold via a deterministic per-interpreter xorshift. */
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

/* Classify a backend _PyTrace_Compile() failure (clears the current error). */
_PyTraceStatus
_PyTracePolicy_ClassifyCompileError(void)
{
    int too_large = PyErr_ExceptionMatches(PyExc_OverflowError);
    PyErr_Clear();
    return too_large ? _PyTrace_ABORT_FRAME : _PyTrace_ABORT_BACKEND;
}

/* Apply abort_rules to a root entry or side exit.  Returns 1 if blacklisted. */
static int
apply_abort_rule(const _PyTraceManager *mgr, _PyTraceStatus cause,
                 uint8_t *aborts, uint8_t *return_aborts)
{
    int on = mgr->mode == _PyTRACE_ON;
    const abort_rule *rule = &abort_rules[cause];
    *aborts = (uint8_t)(*aborts + (on && rule->at_first ? _PyTRACE_MAX_ABORTS : 1));
    if (cause == _PyTrace_ABORT_RETURN) {
        *return_aborts = (uint8_t)(*return_aborts + 1);
    }
    else {
        *return_aborts = 0;
    }
    if (*aborts >= _PyTRACE_MAX_ABORTS) {
        return 1;
    }
    if (!on || !rule->streak) {
        return 0;
    }
    if (cause == _PyTrace_ABORT_RETURN) {
        return *return_aborts >= rule->streak;
    }
    if (rule->heat_gate_only && !mgr->use_heat_gate) {
        return 0;
    }
    return *aborts >= rule->streak;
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
        _PyTraceBlacklistState bl;
        if (entry->observed_aborted) {
            bl = _PyTRACE_BL_OBSERVED_PAUSED;
        }
        else if (cause == _PyTrace_ABORT_RETURN &&
                 entry->aborts < _PyTRACE_MAX_ABORTS)
        {
            bl = _PyTRACE_BL_RETURN_REPRIEVE;
        }
        else {
            bl = _PyTRACE_BL_PERM;
        }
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
                         &info->side_return_aborts)) {
        info->side_state = _PyTRACE_SIDE_BLACKLISTED;
        info->side_count = 0;
        return;
    }
    /* Deterministic doubling so side recordings do not perturb the root
     * backoff xorshift sequence. */
    info->side_threshold = _PyTracePolicy_Backoff(info->side_threshold);
    info->side_state = _PyTRACE_SIDE_COUNTING;
    info->side_count = info->side_threshold;
}

/* ---- Unified global & per-tree code-byte budgets and eviction ---- */

static inline int
global_budget_enforced(const _PyTraceManager *mgr)
{
    return mgr->mode == _PyTRACE_ON || mgr->code_budget_explicit;
}

/* Canonical global code-budget predicate:
 * - pending_bytes == 1 (pre-admission): true when code_budget == 0 or
 *   trace_code_bytes >= code_budget.
 * - pending_bytes == 0 (post-install): true when code_budget == 0 or
 *   trace_code_bytes > code_budget.
 * - pending_bytes == N: true when trace_code_bytes + N > code_budget. */
int
_PyTracePolicy_GlobalBudgetFull(const _PyTraceManager *mgr, size_t pending_bytes)
{
    if (!global_budget_enforced(mgr)) {
        return 0;
    }
    if (mgr->code_budget == 0) {
        return 1;
    }
    if (pending_bytes > mgr->code_budget) {
        return 1;
    }
    return mgr->trace_code_bytes > mgr->code_budget - pending_bytes;
}

/* Default-mode per-tree code budget: keep a single trace tree within 48 KiB
 * (L1i/L2 friendly; prevents branchy roots like OptionParser from growing to
 * 100+ KiB while preserving hot trees like mako ~40 KiB and nbody ~27 KiB). */
#define _PyTRACE_HEAT_TREE_CODE_BUDGET (48u * 1024u)

/* Canonical per-tree code-budget predicate (checked in both SideHot and
 * SideInstall). */
int
_PyTracePolicy_TreeBudgetFull(const _PyTraceManager *mgr, const _PyTrace *root,
                              size_t pending_bytes)
{
    if (mgr->mode != _PyTRACE_ON) {
        return 0;
    }
    size_t cap = mgr->use_heat_gate ? _PyTRACE_HEAT_TREE_CODE_BUDGET
                                    : _PyTRACE_TREE_CODE_BUDGET;
    if (pending_bytes > cap) {
        return 1;
    }
    return root->tree_code_bytes > cap - pending_bytes;
}

#define MAX_EVICT_PER_CALL 2

/* Evict the coldest active root tree (excluding exclude_root) to make room
 * under mgr->code_budget.  Scores each tree by recent activity per KiB of
 * code while avoiding trees compiled/active in the immediate burst unless no
 * colder tree exists.  Evicted entries are re-armed with a backed-off
 * threshold (never blacklisted) so they can recompile if they turn hot again. */
static int
evict_coldest_tree(PyInterpreterState *interp, _PyTraceManager *mgr,
                   const _PyTrace *exclude_root, uint64_t now_epoch)
{
    _PyTrace *best = NULL;
    int best_burst = 1;
    uint64_t best_rate = UINT64_MAX;
    size_t best_bytes = 0;
    uint64_t best_epoch = UINT64_MAX;

    _PyListNode *node;
    _Py_LIST_FOR_EACH(node, &mgr->active_roots) {
        _PyTrace *t = _Py_LIST_ENTRY(node, _PyTrace, active_node);
        if (t == exclude_root || t->owner == NULL) {
            continue;
        }
        uint64_t now_iters = _PyTrace_TreeCompletedIterations(t);
        uint64_t now_exits = _PyTrace_TreeLinkedExits(t);
        uint64_t d_iters = now_iters >= t->last_iters ? now_iters - t->last_iters : 0;
        uint64_t d_exits = now_exits >= t->last_exits ? now_exits - t->last_exits : 0;
        uint64_t delta = d_iters + d_exits;

        size_t bytes = t->tree_code_bytes > 0 ? t->tree_code_bytes : 1;
        uint64_t rate = delta <= (UINT64_MAX / 1024u)
                        ? (delta * 1024u) / bytes
                        : delta / (bytes / 1024u + 1u);
        uint64_t epoch = t->evict_epoch;
        int in_burst = (now_epoch - epoch) <= 1;

        int better = 0;
        if (best == NULL) {
            better = 1;
        }
        else if (in_burst != best_burst) {
            better = !in_burst;
        }
        else if (rate != best_rate) {
            better = rate < best_rate;
        }
        else if (bytes != best_bytes) {
            better = bytes > best_bytes;
        }
        else {
            better = epoch < best_epoch;
        }
        if (better) {
            best = t;
            best_burst = in_burst;
            best_rate = rate;
            best_bytes = bytes;
            best_epoch = epoch;
        }
    }
    if (best == NULL) {
        return 0;
    }
    _PyTraceEntry *entry = best->owner;
    _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_EVICT);
    entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
    _PyTrace_ArmEntry(entry);
    mgr->trees_evicted++;
    _PyTrace_DrainDead(interp);
    return 1;
}

static int
evict_for_budget(PyInterpreterState *interp, _PyTraceManager *mgr,
                 const _PyTrace *exclude_root, size_t pending_bytes)
{
    if (mgr->code_budget == 0) {
        return 0;
    }
    uint64_t now_epoch = ++mgr->evict_epoch;
    int evicted = 0;
    for (int attempt = 0;
         attempt < MAX_EVICT_PER_CALL &&
         _PyTracePolicy_GlobalBudgetFull(mgr, pending_bytes);
         attempt++)
    {
        if (!evict_coldest_tree(interp, mgr, exclude_root, now_epoch)) {
            break;
        }
        evicted++;
    }
    if (evicted > 0) {
        _PyListNode *node;
        _Py_LIST_FOR_EACH(node, &mgr->active_roots) {
            _PyTrace *t = _Py_LIST_ENTRY(node, _PyTrace, active_node);
            uint64_t now_iters = _PyTrace_TreeCompletedIterations(t);
            uint64_t now_exits = _PyTrace_TreeLinkedExits(t);
            uint64_t d_iters = now_iters >= t->last_iters ? now_iters - t->last_iters : 0;
            uint64_t d_exits = now_exits >= t->last_exits ? now_exits - t->last_exits : 0;
            t->last_iters = now_iters;
            t->last_exits = now_exits;
            if (d_iters + d_exits > 0) {
                t->evict_epoch = now_epoch;
            }
        }
    }
    return !_PyTracePolicy_GlobalBudgetFull(mgr, pending_bytes);
}

static int
is_for_iter_handler(int handler)
{
    if (handler < ROP_FIRST_HANDLER ||
        handler >= ROP_FIRST_HANDLER + ROP_NUM_HANDLERS) {
        return 0;
    }
    return _PyRop_Arms[handler - ROP_FIRST_HANDLER].family == ROP_FAMILY_ForIter;
}

static int
is_for_iter_word(PyCodeObject *code, uint32_t word)
{
    if (code == NULL) {
        return 0;
    }
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL || exec->words == NULL || word >= exec->nwords) {
        PyErr_Clear();
        return 0;
    }
    return is_for_iter_handler((int)IR_HANDLER(exec->words[word]));
}

/* Return 1 if `anchor` lies strictly inside an enclosing backward jump in
 * `code`.  When false, exiting a root ForIter at `anchor` can never flow back
 * to `anchor` at depth 0 (so a side trace is guaranteed to abort); when true,
 * exiting the inner ForIter can flow through the enclosing outer loop and
 * bridge cleanly back into `anchor`. */
static int
for_iter_has_enclosing_loop(PyCodeObject *code, uint32_t anchor)
{
    if (code == NULL) {
        return 0;
    }
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL || exec->words == NULL || anchor >= exec->nwords) {
        PyErr_Clear();
        return 0;
    }
    for (uint32_t w = 0; w < exec->nwords; ) {
        _PyIRWord word = exec->words[w];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        if (wlen == 0) {
            break;
        }
        if (w > anchor) {
            int tgt = _PyIR_StaticTarget(exec->words, w);
            if (tgt >= 0 && (uint32_t)tgt < anchor) {
                return 1;
            }
        }
        w += wlen;
    }
    return 0;
}

/* Lightweight O(1) trip-count pre-filter at _PyTrace_Hot (default mode with
 * heat gating, driven by TRACE_ROOT_COST_POLICY):
 *  - Avoids entering the observing evaluator for short-trip loops over exact
 *    indexed containers (list/tuple/str/bytes) or <=1-remaining range_iterator.
 *  - Avoids wasted `return` aborts when a healthy loop happens to exhaust its
 *    warm-up counter (e.g. 500 % T == 0) on its final backedge (<=1 iteration
 *    remaining) by re-arming for 1 more backedge without penalty so the next
 *    call records with >=2 iterations remaining. */

static void propagate_header_retirement(PyInterpreterState *interp,
                                        _PyTraceEntry *entry,
                                        int blacklisted);

/* Bounded saturating resample schedule for temporary short-trip rejections:
 * allow 1 resample after 16384 backedges before permanently blacklisting and
 * bypassing the OSR gate (avoids burning 86k backedges of OSR counter
 * decrements on persistently short-trip loops while still letting
 * warmup-short loops recover when inputs lengthen). */
#define _PyTRACE_SHORT_TRIP_RESAMPLE_LIMIT 1u

static const int32_t SHORT_TRIP_RESAMPLE_DELAYS[_PyTRACE_SHORT_TRIP_MAX_RESAMPLES] = {
    16384, 16384, 16384,
};

/* Exponential backoff cooldown for thrash-retired entries: quadruples from
 * 16384 up to 16777216 backedges (never permanently blacklisting) so genuinely
 * unstable loops stay cool while phase-change loops can recover. */
#define _PyTRACE_THRASH_COOLDOWN_BASE 16384u
#define _PyTRACE_THRASH_COOLDOWN_MAX_STEP 5u

int32_t
_PyTracePolicy_ThrashCooldownDelay(const _PyTraceEntry *entry)
{
    uint8_t step = entry->temp_resamples > 0
        ? (uint8_t)(entry->temp_resamples - 1) : 0;
    if (step > _PyTRACE_THRASH_COOLDOWN_MAX_STEP) {
        step = _PyTRACE_THRASH_COOLDOWN_MAX_STEP;
    }
    return (int32_t)(_PyTRACE_THRASH_COOLDOWN_BASE << (step * 2u));
}

int32_t
_PyTracePolicy_ShortTripDelay(const _PyTraceEntry *entry)
{
    if (entry->short_trip_probing) {
        return _PyTRACE_T_LOOP;
    }
    if (entry->temp_resamples < _PyTRACE_SHORT_TRIP_MAX_RESAMPLES) {
        return SHORT_TRIP_RESAMPLE_DELAYS[entry->temp_resamples];
    }
    return INT32_MAX;
}

static void
reject_short_trip(PyInterpreterState *interp, _PyTraceEntry *entry, int propagate)
{
    entry->short_trip_probing = 0;
    if (entry->reject_reason == _PyTRACE_REJECT_SHORT_TRIP) {
        if (entry->temp_resamples < _PyTRACE_SHORT_TRIP_MAX_RESAMPLES) {
            entry->temp_resamples++;
        }
        if (entry->temp_resamples >= _PyTRACE_SHORT_TRIP_RESAMPLE_LIMIT) {
            entry->temp_resamples = _PyTRACE_SHORT_TRIP_MAX_RESAMPLES;
            entry->reject_reason = _PyTRACE_REJECT_UNSUPPORTED;
            _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
        }
        else {
            _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED,
                              _PyTRACE_BL_COOLDOWN_SHORT_TRIP);
        }
    }
    else {
        entry->reject_reason = _PyTRACE_REJECT_SHORT_TRIP;
        entry->temp_resamples = 0;
        _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED,
                          _PyTRACE_BL_COOLDOWN_SHORT_TRIP);
    }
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
    entry->temp_resamples = 0;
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

static int
prefilter_short_total_and_rem(PyInterpreterState *interp, _PyTraceEntry *entry,
                              Py_ssize_t total, Py_ssize_t rem,
                              Py_ssize_t min_len)
{
    const _PyTraceRootCostPolicy *pol = &TRACE_ROOT_COST_POLICY;
    if (total < min_len) {
        if (++entry->short_trips >= pol->foriter_max_indexed_short_trips) {
            reject_short_trip(interp, entry, 0);
            return 0;
        }
        else {
            entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
        }
        _PyTrace_ArmEntry(entry);
        return 0;
    }
    if (rem <= 1) {
        if (++entry->short_trips <= pol->foriter_range_defer_limit) {
            _PyTrace_Arm(entry, 1);
            return 0;
        }
        if (entry->short_trips >= pol->foriter_max_range_short_trips) {
            reject_short_trip(interp, entry, 0);
            return 0;
        }
        else {
            entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
        }
        _PyTrace_ArmEntry(entry);
        return 0;
    }
    entry->short_trips = 0;
    return 1;
}

/* Inspect a ForIter loop's current container/iterator trip length without
 * mutating entry state.  Returns:
 *   1: inspectable (*out_total, *out_rem, *out_min_len, *out_is_range set)
 *  -1: direct Python generator (permanently unsupported)
 *   0: not inspectable (non-ForIter or custom iterator) */
static int
inspect_foriter_trip(const _PyTraceEntry *entry,
                     const _PyInterpreterFrame *frame,
                     const _PyInstr *target,
                     Py_ssize_t *out_total, Py_ssize_t *out_rem,
                     Py_ssize_t *out_min_len, int *out_is_range)
{
    if (frame == NULL || target == NULL ||
        !is_for_iter_handler((int)IR_HANDLER(*target)))
    {
        return 0;
    }
    int recv_slot = (int)IR_B(*target);
    int cur_slot = recv_slot + 1;
    if (entry->exec == NULL || entry->exec->code == NULL ||
        cur_slot >= _PyFrame_NumSlotsForCodeObject(entry->exec->code))
    {
        return 0;
    }
    PyValue recv = frame->slots[recv_slot];
    PyValue cur = frame->slots[cur_slot];
    if (!PyValue_IsPointerSpace(recv)) {
        return 0;
    }
    uint32_t anchor = (uint32_t)(target - frame->ir_words);
    const _PyTraceRootCostPolicy *pol = &TRACE_ROOT_COST_POLICY;
    Py_ssize_t min_len = for_iter_has_enclosing_loop(entry->exec->code, anchor)
        ? pol->foriter_nested_min_len
        : pol->foriter_top_level_min_len;
    *out_min_len = min_len;
    *out_is_range = 0;
    PyObject *obj = PyValue_AsKnownObjectBorrow(recv);
    if (PyValue_IsTaggedIndex(cur)) {
        Py_ssize_t total = -1;
        Py_ssize_t idx = (Py_ssize_t)PyValue_UntagIndex(cur);
        if (PyList_CheckExact(obj)) {
            total = PyList_GET_SIZE(obj);
        }
        else if (PyTuple_CheckExact(obj)) {
            total = PyTuple_GET_SIZE(obj);
        }
        else if (PyUnicode_CheckExact(obj)) {
            total = PyUnicode_GET_LENGTH(obj);
        }
        else if (PyBytes_CheckExact(obj)) {
            total = PyBytes_GET_SIZE(obj);
        }
        else if (PyDict_CheckExact(obj) ||
                 Py_TYPE(obj) == &PyDictItems_Type ||
                 Py_TYPE(obj) == &PyDictValues_Type)
        {
            Py_ssize_t exp_used = idx >> 24;
            Py_ssize_t pos = idx & 0xFFFFFF;
            *out_total = exp_used;
            *out_rem = (pos >= 0 && pos <= exp_used)
                ? (exp_used - pos) : exp_used;
            return 1;
        }
        else if (PySet_CheckExact(obj) || PyFrozenSet_CheckExact(obj)) {
            Py_ssize_t exp_used = idx >> 24;
            *out_total = exp_used;
            *out_rem = exp_used;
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
    PyTypeObject *tp = Py_TYPE(obj);
    if (tp == &PyRangeIter_Type) {
        long rem = ((const _PyRangeIterObject *)obj)->len;
        *out_total = (Py_ssize_t)rem;
        *out_rem = (Py_ssize_t)rem;
        *out_is_range = 1;
        return 1;
    }
    if (tp == &PyDictIterKey_Type || tp == &PyDictIterValue_Type ||
        tp == &PyDictIterItem_Type)
    {
        const _PyDictIterObject *di = (const _PyDictIterObject *)obj;
        *out_total = (di->di_dict != NULL) ? di->di_used : 0;
        *out_rem = di->len;
        return 1;
    }
    if (tp == &PySetIter_Type &&
        tp->tp_basicsize == (Py_ssize_t)sizeof(_PySetIterObject))
    {
        const _PySetIterObject *si = (const _PySetIterObject *)obj;
        *out_total = (si->si_set != NULL) ? si->si_used : 0;
        *out_rem = si->len;
        return 1;
    }
    if (tp == &PyGen_Type) {
        return -1;
    }
    return 0;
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
        /* Iterating directly over a Python generator enters a generator frame
         * on every iteration and always aborts with _PyTrace_ABORT_GENERATOR. */
        _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
        entry->reject_reason = _PyTRACE_REJECT_UNSUPPORTED;
        entry->short_trip_probing = 0;
        propagate_header_retirement(interp, entry, 1);
        _PyTrace_ArmEntry(entry);
        _PyTrace_VerifyOsrState(interp, entry->exec);
        return 0;
    }
    if (is_range) {
        const _PyTraceRootCostPolicy *pol = &TRACE_ROOT_COST_POLICY;
        if (rem < (min_len - 1)) {
            if (++entry->short_trips <= pol->foriter_range_defer_limit) {
                int32_t skip = (rem >= 0) ? (int32_t)(rem + 1) : 1;
                _PyTrace_Arm(entry, skip);
                return 0;
            }
            if (entry->short_trips >= pol->foriter_max_range_short_trips) {
                reject_short_trip(interp, entry, 0);
                return 0;
            }
            else {
                entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
            }
            _PyTrace_ArmEntry(entry);
            return 0;
        }
        entry->short_trips = 0;
        return 1;
    }
    return prefilter_short_total_and_rem(interp, entry, total, rem, min_len);
}

/* Known-length ForIter handlers whose container/iterator length is directly
 * inspected by inspect_foriter_trip() / prefilter_short_foriter() (fallback
 * when _PyTraceSite.trip_source == _PyJIT_TRIP_UNKNOWN). */
static int
is_peekable_for_iter_handler(int hdr_h)
{
    return hdr_h == ROP_HANDLER_ForIter_List ||
           hdr_h == ROP_HANDLER_ForIter_Tuple ||
           hdr_h == ROP_HANDLER_ForIter_Range ||
           hdr_h == ROP_HANDLER_ForIter_Dict ||
           hdr_h == ROP_HANDLER_ForIter_DictItems ||
           hdr_h == ROP_HANDLER_ForIter_DictValues ||
           hdr_h == ROP_HANDLER_ForIter_Set ||
           hdr_h == ROP_HANDLER_ForIter_FrozenSet ||
           hdr_h == ROP_HANDLER_ForIter_Indexed ||
           hdr_h == ROP_HANDLER_ForIter_Gen;
}

static inline uint32_t
entry_header_word(const _PyTraceEntry *e)
{
    if (e->header != UINT32_MAX) {
        return e->header;
    }
    return e->site.slot != NULL ? e->site.slot->header : UINT32_MAX;
}

/* Authoritative trip-count evidence source for loop `header` across `entry`
 * and its sibling backedges sharing the same header. */
static uint8_t
loop_trip_source(const _PyTraceEntry *entry, uint32_t header)
{
    uint8_t src = (entry->site.has_entry_counter ||
                   entry->site.trip_source == _PyJIT_TRIP_COUNTER)
        ? _PyJIT_TRIP_COUNTER
        : entry->site.trip_source;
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
    const _PyTraceRootCostPolicy *pol = &TRACE_ROOT_COST_POLICY;
    if (entry->short_trip_probing) {
        /* Fresh post-sleep probe window completed: evaluate current mean trip
         * count without any stale history from the sleep interval. */
        entry->short_trip_probing = 0;
        uint64_t took = (entry->armed_count > 0 && entry->armed_count < INT32_MAX)
            ? (uint64_t)entry->armed_count : 0u;
        uint32_t header = (target != NULL && frame != NULL)
            ? (uint32_t)(target - frame->ir_words) : entry->header;
        uint64_t seen_entries = 0u;
        if (entry->site.slot != NULL) {
            seen_entries = entry->site.slot->entries;
            entry->site.slot->entries = 0;
        }
        if (header != UINT32_MAX && entry->exec != NULL) {
            _PyTraceEntry *sib;
            _Py_DLIST_FOR_EACH(sib, entry->exec->trace_entries, code_next) {
                if (sib == entry || entry_header_word(sib) != header) {
                    continue;
                }
                if (sib->site.slot != NULL) {
                    seen_entries += sib->site.slot->entries;
                    sib->site.slot->entries = 0;
                }
            }
        }
        uint64_t mean_trip;
        if (seen_entries > 1u) {
            mean_trip = (took > 0u ? took - 1u : 0u) / (seen_entries - 1u);
        }
        else if (seen_entries == 1u) {
            mean_trip = took;
        }
        else {
            /* seen_entries == 0: treat as a proven uninterrupted trip only
             * when codegen authoritatively emitted a preheader entry counter. */
            mean_trip = (loop_trip_source(entry, header) == _PyJIT_TRIP_COUNTER)
                ? took : 0u;
        }
        int nested = (header != UINT32_MAX)
            ? for_iter_has_enclosing_loop(entry->exec->code, header) : 0;
        uint32_t min_trip = nested ? pol->min_mean_trip_nested
                                   : pol->min_mean_trip_top_level;
        if (mean_trip >= min_trip) {
            reset_short_trip_recovery(entry, mgr);
            return 1;
        }
        reject_short_trip(interp, entry, 1);
        return 0;
    }

    /* Long sleep countdown expired: inspect current container immediately if
     * possible, otherwise arm a clean t_loop probe window. */
    Py_ssize_t total = 0, rem = 0, min_len = 0;
    int is_range = 0;
    int kind = inspect_foriter_trip(entry, frame, target,
                                    &total, &rem, &min_len, &is_range);
    if (kind < 0) {
        _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
        entry->reject_reason = _PyTRACE_REJECT_UNSUPPORTED;
        entry->temp_resamples = _PyTRACE_SHORT_TRIP_MAX_RESAMPLES;
        entry->short_trip_probing = 0;
        propagate_header_retirement(interp, entry, 1);
        _PyTrace_ArmEntry(entry);
        _PyTrace_VerifyOsrState(interp, entry->exec);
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

    /* Non-inspectable loop (e.g. while loop) or range() caught near its end:
     * run one clean t_loop probe window to measure the current mean trip count. */
    entry->short_trip_probing = 1;
    entry->window_backedges = 0;
    entry->window_entries = 0;
    if (entry->site.slot != NULL) {
        entry->site.slot->entries = 0;
    }
    _PyTrace_Arm(entry, mgr->t_loop);
    return 0;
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

static int
check_loop_mean_trip(PyInterpreterState *interp, const _PyTraceManager *mgr,
                     _PyTraceEntry *entry, const _PyInterpreterFrame *frame,
                     const _PyInstr *target, uint32_t header,
                     uint32_t *out_loop_end, uint32_t *out_n_backedges)
{
    const _PyTraceRootCostPolicy *pol = &TRACE_ROOT_COST_POLICY;
    uint32_t loop_end = entry->word;
    uint32_t n_backedges = 1u;
    uint64_t total_backedges = entry->window_backedges;
    uint64_t total_entries = entry->window_entries;
    _PyTraceEntry *sib;
    _Py_DLIST_FOR_EACH(sib, entry->exec->trace_entries, code_next) {
        if (sib == entry || entry_header_word(sib) != header) {
            continue;
        }
        n_backedges++;
        if (sib->word > loop_end && sib->word < entry->exec->nwords) {
            loop_end = sib->word;
        }
        total_entries += sib->window_entries;
        total_backedges += sib->window_backedges;
        if (sib->site.slot == NULL) {
            continue;
        }
        total_entries += sib->site.slot->entries;
        if (sib->armed_count > 0 && sib->armed_count < INT32_MAX &&
            sib->site.slot->count >= 0 &&
            sib->site.slot->count <= sib->armed_count)
        {
            total_backedges += (uint32_t)(sib->armed_count - sib->site.slot->count);
        }
    }
    *out_loop_end = loop_end;
    *out_n_backedges = n_backedges;
    if (total_backedges < (uint64_t)mgr->t_loop) {
        return 1;
    }
    if (total_entries == 0) {
        uint8_t trip_src = loop_trip_source(entry, header);
        if (trip_src == _PyJIT_TRIP_PEEK) {
            /* Codegen marked this loop as a peekable ForIter header: verified
             * directly by prefilter_short_foriter(). */
            return 1;
        }
        if (trip_src == _PyJIT_TRIP_COUNTER) {
            /* Codegen authoritatively emitted a preheader entry counter, so
             * 0 entries across >= t_loop backedges proves a single
             * uninterrupted long trip (e.g. mid-loop OSR entry). */
            return 1;
        }
        /* Fallback when trip_source == _PyJIT_TRIP_UNKNOWN: still permit
         * known-length ForIter headers (including unspecialized
         * ForIter.Generic over built-in containers/ranges) because
         * prefilter_short_foriter() verifies them directly; never assume
         * total_entries == 0 proves infinite trip length without a counter. */
        int hdr_h = (entry->exec != NULL && entry->exec->words != NULL &&
                     header < entry->exec->nwords)
            ? (int)IR_HANDLER(entry->exec->words[header]) : 0;
        Py_ssize_t tmp_total = 0, tmp_rem = 0, tmp_min = 0;
        int tmp_range = 0;
        if (is_peekable_for_iter_handler(hdr_h) ||
            inspect_foriter_trip(entry, frame, target,
                                 &tmp_total, &tmp_rem,
                                 &tmp_min, &tmp_range) != 0)
        {
            return 1;
        }
        reject_short_trip(interp, entry, 1);
        return 0;
    }
    /* Exclude the currently in-progress entry (which may be on iter 1 after a
     * ForIter deferral) so exact-T loops never round down to T-1. */
    uint64_t mean_trip = (total_entries > 1)
        ? ((total_backedges - 1u) / (total_entries - 1u))
        : total_backedges;
    int nested = for_iter_has_enclosing_loop(entry->exec->code, header);
    uint32_t min_trip = nested ? pol->min_mean_trip_nested
                               : pol->min_mean_trip_top_level;
    uint32_t severe_trip = nested ? pol->min_mean_trip_severe_nested
                                  : pol->min_mean_trip_severe_top_level;
    if (mean_trip >= min_trip) {
        entry->short_mean_windows = 0;
        return 1;
    }
    if (mean_trip < severe_trip ||
        ++entry->short_mean_windows >= pol->max_short_trip_windows)
    {
        reject_short_trip(interp, entry, 1);
        return 0;
    }
    else {
        entry->threshold = _PyTracePolicy_Backoff(entry->threshold);
        propagate_header_retirement(interp, entry, 0);
    }
    _PyTrace_ArmEntry(entry);
    return 0;
}

static void
account_word_feedback(const _PyIRWord *words, _PyIRWord word,
                      int handler, int family,
                      uint32_t *mega_sites, uint32_t *mega_call_sites,
                      uint32_t *poly_sites, uint32_t *path_fanout)
{
    /* Note: FB_MEGA and saturated 4-way Call/CallKw sites stay residual inside
     * traces via _PyTracePolicy_ShouldInlineCall(), so only 2..3-way FB_POLY
     * Call/CallKw sites and FB_POLY/FB_MEGA attr/method/iter sites contribute
     * to trace tree path fanout; track poly_sites and mega_call_sites
     * separately so dispatch-heavy loops without numeric/container work are
     * rejected before recording and compiling doomed traces. */
    int is_call = (family == ROP_FAMILY_Call || family == ROP_FAMILY_CallKw);
    int is_dispatch = (family == ROP_FAMILY_GetAttr ||
                       family == ROP_FAMILY_GetMethod ||
                       family == ROP_FAMILY_AttrWrite ||
                       family == ROP_FAMILY_ForIter);
    if (!is_call && !is_dispatch) {
        return;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->fb != _PyIR_LOC_D) {
        return;
    }
    uint32_t fb_idx = (uint32_t)IR_D(word);
    if (fb_idx == IR_FB_SHARED) {
        return;
    }
    const _PyFbHeader *fb = _PyIR_FbEntry(words, fb_idx);
    if (fb == NULL) {
        return;
    }
    if (fb->state == FB_MEGA) {
        if (!is_call) {
            (*mega_sites)++;
        }
        else {
            (*mega_call_sites)++;
        }
        return;
    }
    if (fb->state == FB_POLY) {
        uint32_t arity = fb_poly_arity(words, fb);
        if (arity >= 2u) {
            (*poly_sites)++;
            if (!is_call || arity < FB_POLY_SIZE) {
                uint32_t cur = *path_fanout;
                *path_fanout = (cur <= 1000u / arity) ? (cur * arity) : 1000u;
            }
        }
    }
}

static int
header_is_dict_foriter(const _PyTraceEntry *entry,
                       const _PyInterpreterFrame *frame,
                       const _PyInstr *target)
{
    int h = (int)IR_HANDLER(*target);
    if (!is_for_iter_handler(h)) {
        return 0;
    }
    if (h == ROP_HANDLER_ForIter_Dict ||
        h == ROP_HANDLER_ForIter_DictItems ||
        h == ROP_HANDLER_ForIter_DictValues)
    {
        return 1;
    }
    int recv_slot = (int)IR_B(*target);
    if (entry->exec == NULL || entry->exec->code == NULL ||
        recv_slot + 1 >= _PyFrame_NumSlotsForCodeObject(entry->exec->code))
    {
        return 0;
    }
    PyValue recv = frame->slots[recv_slot];
    if (!PyValue_IsPointerSpace(recv)) {
        return 0;
    }
    PyTypeObject *tp = Py_TYPE(PyValue_AsKnownObjectBorrow(recv));
    return tp == &PyDict_Type ||
           tp == &PyDictItems_Type ||
           tp == &PyDictValues_Type ||
           tp == &PyDictIterKey_Type ||
           tp == &PyDictIterValue_Type ||
           tp == &PyDictIterItem_Type;
}

static int
word_is_poly_generic_call(const _PyIRWord *words, _PyIRWord word,
                          int handler, int family)
{
    if (family != ROP_FAMILY_Call && family != ROP_FAMILY_CallKw) {
        return 0;
    }
    if (handler == ROP_HANDLER_Call_Generic ||
        handler == ROP_HANDLER_CallKw_Generic ||
        handler == ROP_HANDLER_Call_PolyExact) {
        return 1;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
    if (fmt->fb != _PyIR_LOC_D) {
        return 0;
    }
    uint32_t fb_idx = (uint32_t)IR_D(word);
    if (fb_idx == IR_FB_SHARED) {
        return 0;
    }
    const _PyFbHeader *fb = _PyIR_FbEntry(words, fb_idx);
    return fb != NULL && (fb->state == FB_MEGA || fb->state == FB_POLY);
}

/* Positive-signal pre-admission classifiers over [header, loop_end).
 * Iterator bookkeeping (ForIter.*) never counts as productive loop-body work;
 * a candidate loop must exhibit genuine numeric, indexed-container, or
 * non-megamorphic inlinable Python call work and zero megamorphic sites. */
#define _PyTRACE_PRE_ADMIT_MAX_INLINE_WORDS 96u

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
    if (family == ROP_FAMILY_Compare) {
        return handler >= ROP_HANDLER_Compare_Int_LT &&
               handler <= ROP_HANDLER_Compare_Float_GE;
    }
    return 0;
}

static int
is_pre_admission_container_word(int handler, int family)
{
    if (family == ROP_FAMILY_GetItem) {
        return handler != ROP_HANDLER_GetItem_Getitem;
    }
    if (family == ROP_FAMILY_SetItem || family == ROP_FAMILY_AddElement) {
        return 1;
    }
    if (family == ROP_FAMILY_Contains) {
        return handler == ROP_HANDLER_Contains_Set ||
               handler == ROP_HANDLER_Contains_Dict;
    }
    if (family == ROP_FAMILY_TestBranch) {
        return handler == ROP_HANDLER_TestBranch_Set_CONTAINS_TT ||
               handler == ROP_HANDLER_TestBranch_Set_CONTAINS ||
               handler == ROP_HANDLER_TestBranch_Dict_CONTAINS;
    }
    /* Bound/descriptor intrinsic candidates (list.append, deque.append,
     * dict.get, set.add, len, math.*); non-intrinsic C calls are filtered
     * out before native emission by _PyTracePolicy_AcceptRootIR(). */
    switch (handler) {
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

static int
is_pre_admission_inlinable_py_call(const _PyIRWord *words, _PyIRWord word,
                                   int handler)
{
    switch (handler) {
        case ROP_HANDLER_Call_Exact:
        case ROP_HANDLER_Call_BoundExact: {
            const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
            if (fmt->fb == _PyIR_LOC_D) {
                uint32_t fb_idx = (uint32_t)IR_D(word);
                if (fb_idx != IR_FB_SHARED) {
                    const _PyFbHeader *fh = _PyIR_FbEntry(words, fb_idx);
                    if (fh != NULL && fh->state == FB_MEGA) {
                        return 0;
                    }
                    if (fh != NULL && fh->kind == FB_CALL) {
                        const _PyFbCall *cfb = (const _PyFbCall *)fh;
                        uint32_t fver = cfb->func_version;
                        const _PyCodeExec *callee_exec = NULL;
                        if (_PyFunction_IsVersionValid(fver)) {
                            PyInterpreterState *interp = _PyInterpreterState_GET();
                            const struct _func_version_cache_item *vslot =
                                &interp->func_state.func_version_cache[
                                    fver % FUNC_VERSION_CACHE_SIZE];
                            if (vslot->func != NULL &&
                                vslot->func->func_version == fver)
                            {
                                PyObject *co = vslot->func->func_code;
                                callee_exec = (co != NULL && PyCode_Check(co))
                                    ? ((PyCodeObject *)co)->_co_exec : NULL;
                            }
                            else if (vslot->code != NULL &&
                                     PyCode_Check(vslot->code) &&
                                     ((PyCodeObject *)vslot->code)->co_version == fver)
                            {
                                callee_exec = ((PyCodeObject *)vslot->code)->_co_exec;
                            }
                            else if (cfb->callee.exec != NULL &&
                                     _PyJit_IsLiveExec(interp, cfb->callee.exec))
                            {
                                callee_exec = cfb->callee.exec;
                            }
                        }
                        if (callee_exec != NULL &&
                            callee_exec->nwords >
                                _PyTRACE_PRE_ADMIT_MAX_INLINE_WORDS)
                        {
                            return 0;
                        }
                    }
                }
            }
            return 1;
        }
        case ROP_HANDLER_Call_Init:
        case ROP_HANDLER_Call_PyGeneral:
        case ROP_HANDLER_Call_BoundGeneral:
        case ROP_HANDLER_Call_PolyExact: {
            const _PyIRFormat *fmt = _PyIR_FormatOf(handler);
            if (fmt->fb == _PyIR_LOC_D) {
                uint32_t fb_idx = (uint32_t)IR_D(word);
                if (fb_idx != IR_FB_SHARED) {
                    const _PyFbHeader *fh = _PyIR_FbEntry(words, fb_idx);
                    if (fh != NULL && fh->state == FB_MEGA) {
                        return 0;
                    }
                }
            }
            return 1;
        }
        default:
            return 0;
    }
}

static inline int
family_can_have_positive_work(int family)
{
    return family == ROP_FAMILY_Add ||
           family == ROP_FAMILY_AppendText ||
           family == ROP_FAMILY_Binary ||
           family == ROP_FAMILY_Compare ||
           family == ROP_FAMILY_GetItem ||
           family == ROP_FAMILY_SetItem ||
           family == ROP_FAMILY_AddElement ||
           family == ROP_FAMILY_Contains ||
           family == ROP_FAMILY_TestBranch ||
           family == ROP_FAMILY_AttrWrite ||
           family == ROP_FAMILY_Call ||
           family == ROP_FAMILY_CallKw;
}

/* Read-only static & monotonically-irreversible eligibility query over
 * [header_word, loop_end) matching TRACE_ROOT_COST_POLICY.  Returns 1 when
 * the loop can never be admitted under default heat-gated _PyTRACE_ON (already
 * permanently blacklisted, exceeds static size/branch/dispatch bounds,
 * contains generator/yield/send ops, has zero positive-signal op families, or
 * has already reached irreversible FB_MEGA / excessive fanout feedback), so
 * OSR gates can be bypassed immediately at unit publication without wasting
 * counter decrements or recording attempts. */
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
    const _PyTraceRootCostPolicy *pol = &TRACE_ROOT_COST_POLICY;
    const _PyIRWord *words = exec->words;
    uint32_t loop_end = backedge_word;
    uint32_t n_backedges = 0;
    for (uint32_t w = header_word; w < exec->nwords; ) {
        uint32_t wlen = (uint32_t)_PyIR_WordLength(words[w]);
        if (wlen == 0) {
            break;
        }
        int tgt = _PyIR_StaticTarget(words, w);
        if (tgt >= 0 && (uint32_t)tgt == header_word && w > header_word) {
            n_backedges++;
            if (w > loop_end) {
                loop_end = w;
            }
        }
        w += wlen;
    }
    if (n_backedges == 0) {
        n_backedges = 1u;
    }
    uint32_t n_words = loop_end - header_word;
    if (n_words > pol->max_loop_words) {
        return 1;
    }
    uint32_t n_branches = 0;
    uint32_t mega_sites = 0;
    uint32_t mega_call_sites = 0;
    uint32_t poly_sites = 0;
    uint32_t path_fanout = 1u;
    int has_potential_positive = 0;
    for (uint32_t w = header_word; w < loop_end; ) {
        _PyIRWord word = words[w];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        if (wlen == 0) {
            break;
        }
        int handler = (int)IR_HANDLER(word);
        if (handler >= ROP_FIRST_HANDLER &&
            handler < ROP_FIRST_HANDLER + ROP_NUM_HANDLERS)
        {
            int family = _PyRop_Arms[handler - ROP_FIRST_HANDLER].family;
            if (family == ROP_FAMILY_Yield ||
                family == ROP_FAMILY_YieldFrom ||
                family == ROP_FAMILY_Send ||
                handler == ROP_HANDLER_ForIter_Gen)
            {
                return 1;
            }
            if (family_can_have_positive_work(family)) {
                has_potential_positive = 1;
            }
            if (family == ROP_FAMILY_BranchTruth ||
                family == ROP_FAMILY_BranchNone ||
                family == ROP_FAMILY_TestBranch)
            {
                n_branches++;
            }
            account_word_feedback(words, word, handler, family,
                                  &mega_sites, &mega_call_sites,
                                  &poly_sites, &path_fanout);
        }
        w += wlen;
    }
    return !has_potential_positive ||
           mega_sites > pol->max_mega_sites ||
           mega_call_sites > pol->max_mega_call_sites ||
           path_fanout > pol->max_path_fanout ||
           n_branches > pol->max_loop_branches ||
           (n_backedges >= pol->max_dispatch_backedges &&
            n_branches >= pol->max_dispatch_branches);
}

/* Principled positive-signal pre-admission cost model over [header, loop_end)
 * (default heat-gated mode only):
 *  1. Mean loop trip count (total_backedges / completed entries) from
 *     preheader entry counters rejects short-trip `for` and `while` loops
 *     before recording.
 *  2. Static & feedback scan over [header, loop_end) requires genuine positive
 *     loop-body work (specialized int/float ops, indexed container ops, or
 *     non-megamorphic inlinable Python calls — never ForIter bookkeeping
 *     alone) and zero megamorphic sites, while rejecting generators, dict-comp
 *     anti-patterns, and excessive size/branch/fanout loops before recording. */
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
        _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
        entry->reject_reason = _PyTRACE_REJECT_SEMANTIC_BARRIER;
        entry->short_trip_probing = 0;
        propagate_header_retirement(interp, entry, 1);
        _PyTrace_ArmEntry(entry);
        _PyTrace_VerifyOsrState(interp, entry->exec);
        return 0;
    }
    const _PyTraceRootCostPolicy *pol = &TRACE_ROOT_COST_POLICY;
    uint32_t header = (uint32_t)(target - frame->ir_words);
    uint32_t backedge = entry->word;
    if (header >= backedge || backedge >= entry->exec->nwords) {
        return 1;
    }
    uint32_t loop_end = backedge;
    uint32_t n_backedges = 1u;
    if (!check_loop_mean_trip(interp, mgr, entry, frame, target, header,
                              &loop_end, &n_backedges))
    {
        return 0;
    }

    const _PyIRWord *words = entry->exec->words;
    uint32_t n_words = loop_end - header;
    uint32_t n_branches = 0;
    uint32_t mega_sites = 0;
    uint32_t mega_call_sites = 0;
    uint32_t poly_sites = 0;
    uint32_t path_fanout = 1u;
    uint32_t numeric_ops = 0;
    uint32_t container_ops = 0;
    uint32_t inlinable_py_calls = 0;
    int is_dict_foriter = header_is_dict_foriter(entry, frame, target);
    int has_build_list = 0;
    int has_dict_put = 0;
    int hdr_h = (int)IR_HANDLER(*target);
    int has_generic_foriter = (hdr_h == ROP_HANDLER_ForIter_Generic ||
                               hdr_h == ROP_HANDLER_ForIter_Slot);
    int has_poly_generic_call = 0;
    for (uint32_t w = header; w < loop_end; ) {
        _PyIRWord word = words[w];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        if (wlen == 0) {
            break;
        }
        int handler = (int)IR_HANDLER(word);
        if (handler >= ROP_FIRST_HANDLER &&
            handler < ROP_FIRST_HANDLER + ROP_NUM_HANDLERS)
        {
            int family = _PyRop_Arms[handler - ROP_FIRST_HANDLER].family;
            if (family == ROP_FAMILY_Yield ||
                family == ROP_FAMILY_YieldFrom ||
                family == ROP_FAMILY_Send ||
                handler == ROP_HANDLER_ForIter_Gen)
            {
                _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
                entry->reject_reason = _PyTRACE_REJECT_UNSUPPORTED;
                entry->short_trip_probing = 0;
                propagate_header_retirement(interp, entry, 1);
                _PyTrace_ArmEntry(entry);
                _PyTrace_VerifyOsrState(interp, entry->exec);
                return 0;
            }
            if (handler == ROP_HANDLER_ForIter_Generic ||
                handler == ROP_HANDLER_ForIter_Slot) {
                has_generic_foriter = 1;
            }
            if (handler == ROP_HANDLER_Build_List) {
                has_build_list = 1;
            }
            else if (family == ROP_FAMILY_AddEntry) {
                has_dict_put = 1;
            }
            if (is_pre_admission_numeric_word(handler, family)) {
                numeric_ops++;
            }
            if (is_pre_admission_container_word(handler, family)) {
                container_ops++;
            }
            if (is_pre_admission_inlinable_py_call(words, word, handler)) {
                inlinable_py_calls++;
            }
            if (word_is_poly_generic_call(words, word, handler, family)) {
                has_poly_generic_call = 1;
            }
            if (family == ROP_FAMILY_BranchTruth ||
                family == ROP_FAMILY_BranchNone ||
                family == ROP_FAMILY_TestBranch)
            {
                n_branches++;
            }
            account_word_feedback(words, word, handler, family,
                                  &mega_sites, &mega_call_sites,
                                  &poly_sites, &path_fanout);
        }
        w += wlen;
    }
    int has_positive_work = (numeric_ops > 0 || container_ops > 0 ||
                             inlinable_py_calls > 0);
    int has_scalar_or_container = (numeric_ops > 0 || container_ops > 0);
    if (!has_positive_work ||
        (is_dict_foriter &&
         ((has_build_list && has_dict_put) ||
          (n_words <= 16u && (has_build_list || has_dict_put)))) ||
        (has_generic_foriter && has_poly_generic_call &&
         !has_scalar_or_container) ||
        (!has_scalar_or_container && poly_sites > pol->max_poly_sites) ||
        mega_sites > pol->max_mega_sites ||
        mega_call_sites > pol->max_mega_call_sites ||
        path_fanout > pol->max_path_fanout ||
        n_words > pol->max_loop_words ||
        n_branches > pol->max_loop_branches ||
        (n_backedges >= pol->max_dispatch_backedges &&
         n_branches >= pol->max_dispatch_branches))
    {
        _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
        entry->reject_reason = _PyTRACE_REJECT_UNSUPPORTED;
        entry->short_trip_probing = 0;
        propagate_header_retirement(interp, entry, 1);
        _PyTrace_ArmEntry(entry);
        _PyTrace_VerifyOsrState(interp, entry->exec);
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
    /* In default mode, deduplicate sibling backedges (e.g. `continue` paths)
     * that target the same loop header: if a sibling already blacklisted this
     * header for thrashing, blacklist this backedge too; if a sibling already
     * holds a live compiled tree for this header, defer rather than compiling
     * a redundant second tree. */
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
    if (!score_loop_pre_admission(interp, mgr, entry, frame, target)) {
        return 0;
    }
    if (!prefilter_short_foriter(interp, mgr, entry, frame, target)) {
        return 0;
    }
    if (!_PyTracePolicy_GlobalBudgetFull(mgr, 1)) {
        return 1;
    }
    if (evict_for_budget(interp, mgr, NULL, 1)) {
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

void
_PyTracePolicy_OnPostInstallBudget(PyInterpreterState *interp,
                                   _PyTraceManager *mgr,
                                   const _PyTrace *exclude_root)
{
    if (_PyTracePolicy_GlobalBudgetFull(mgr, 0)) {
        (void)evict_for_budget(interp, mgr, exclude_root, 0);
    }
}

/* ---- Side-exit arming, heat gating & admission ---- */

/* Find the furthest backedge targeting `anchor` in `exec` so provably
 * loop-leaving exits (word < anchor or word > loop_end) can be pre-linked
 * directly to Method-JIT continuations at trace installation. */
static uint32_t
find_loop_end_word(const _PyCodeExec *exec, uint32_t anchor, uint32_t fallback)
{
    uint32_t loop_end = fallback;
    if (exec == NULL || exec->words == NULL) {
        return loop_end;
    }
    for (uint32_t w = anchor; w < exec->nwords; ) {
        _PyIRWord word = exec->words[w];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(word);
        if (wlen == 0) {
            break;
        }
        int tgt = _PyIR_StaticTarget(exec->words, w);
        if (tgt >= 0 && (uint32_t)tgt == anchor && w > loop_end) {
            loop_end = w;
        }
        w += wlen;
    }
    return loop_end;
}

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
        exec->jit_unit == NULL || info->word >= exec->nwords)
    {
        return;
    }
    if (!_PyJitUnit_CanRejoin(exec->jit_unit, info->word)) {
        return;
    }
    const void *dest = exec->jit_entries[info->word];
    if (dest == NULL) {
        return;
    }
    if (trace->base.tree != NULL &&
        (_PyTracePolicy_GlobalBudgetFull(mgr, _PyTRACE_METHOD_EXIT_EST_BYTES) ||
         _PyTracePolicy_TreeBudgetFull(mgr, trace->base.tree,
                                       _PyTRACE_METHOD_EXIT_EST_BYTES)))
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

/* Arm the exits of trace, a new node of a tree, for side recordings: mark
 * raise, complete, continuation, end, max-depth, disabled-side, loop-leaving,
 * or default-mode peeled loop-header exits INELIGIBLE; proactively pre-link
 * eligible loop-leaving exits to Method-JIT continuations; arm all others
 * COUNTING. */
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
    int enclosed = is_root_on &&
                   for_iter_has_enclosing_loop(trace->root, trace->anchor);
    int root_anchor_for_iter = is_root_on && !enclosed &&
                               is_for_iter_word(trace->root, trace->anchor);
    uint32_t loop_end = 0;
    if (is_root_on && !enclosed && trace->base.tree != NULL &&
        trace->base.tree->owner != NULL)
    {
        loop_end = find_loop_end_word(root_exec, trace->anchor,
                                      trace->base.tree->owner->word);
    }
    int saw_peeled_anchor = 0;
    int prelinked = 0;
    for (uint32_t e = 0; e < trace->nexits; e++) {
        _PyTraceExitInfo *info = &trace->exits[e];
        int32_t thresh = t_side;
        info->side_threshold = thresh;
        info->side_return_aborts = 0;
        if (info->peeled_dup && info->word == trace->anchor) {
            saw_peeled_anchor = 1;
        }
        int for_iter_end = root_anchor_for_iter &&
                           info->nframes == 1 &&
                           info->word == trace->anchor;
        int leaves_loop = is_root_on && !enclosed &&
                          info->nframes == 1 &&
                          (info->word < trace->anchor ||
                           (loop_end > trace->anchor && info->word > loop_end));
        int ineligible = thresh <= 0 ||
                         info->kind == _PyJIT_SNAP_RAISE ||
                         info->kind == _PyJIT_SNAP_COMPLETE ||
                         info->kind == _PyJIT_SNAP_CONT ||
                         info->end ||
                         trace->base.depth >= max_depth ||
                         for_iter_end ||
                         leaves_loop ||
                         (mgr->mode == _PyTRACE_ON && info->peeled_dup &&
                          info->word == trace->anchor);
        if (ineligible) {
            info->side_state = _PyTRACE_SIDE_INELIGIBLE;
            info->side_count = 0;
            /* Pre-link steady-state loop-leaving exits (post-peel anchor
             * exhaustion or non-peeled post-loop exits) rather than cold
             * entry-prologue type guards, capping cold stub bloat per root. */
            int want_prelink = root_exec != NULL && !info->peeled_dup &&
                               prelinked < 2 &&
                               ((for_iter_end && saw_peeled_anchor) ||
                                leaves_loop);
            if (want_prelink) {
                try_prelink_method_exit(mgr, trace, e, root_exec);
                if (info->fast_link.size > 0) {
                    prelinked++;
                }
            }
        }
        else {
            info->side_state = _PyTRACE_SIDE_COUNTING;
            info->side_count = thresh;
            if (trace->base.tree != NULL) {
                trace->base.tree->side_eligible_exits++;
            }
        }
    }
}

#define _PyTRACE_NON_NUMERIC_SIDE_ADMIT_MIN_ITERS  4u
#define _PyTRACE_NON_NUMERIC_MULTI_SIDE_MIN_ITERS  5u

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
        (_PyTracePolicy_GlobalBudgetFull(mgr, 1) && mgr->code_budget == 0)) {
        info->side_state = _PyTRACE_SIDE_INELIGIBLE;
        info->side_count = 0;
        return 0;
    }
    /* When heat gating is enabled, require at least a 0.25% exit rate (0.5% for
     * peeled-prefix duplicates) relative to the tree's completed iterations
     * and progressively more hits as the tree grows.  Also block side-trace
     * expansion on roots whose loop body already both materializes a real
     * callee frame and executes an opaque residual Python call (so branchy
     * loops retire cleanly to Method JIT instead of multiplying frame push/
     * retire + call.Native across many side traces), and block giant
     * inlined-frame side traces on a large zero-progress root. */
    if (mgr->use_heat_gate) {
        if (root->has_mat_residual || root->l3_residual_calls > 0) {
            info->side_state = _PyTRACE_SIDE_INELIGIBLE;
            info->side_count = 0;
            return 0;
        }
        uint64_t iters = _PyTrace_TreeCompletedIterations(root);
        if (info->nframes > 1 && iters == 0 && root->tree_code_bytes >= 16384u) {
            info->side_state = _PyTRACE_SIDE_INELIGIBLE;
            info->side_count = 0;
            return 0;
        }
        const _PyCompiledTrace *ct_root = (const _PyCompiledTrace *)root;
        const TraceTreeWindow *ws = tree_window_find(mgr, root);
        if (trace_is_non_numeric_call_bearing(ws) && root->nsides >= 1u) {
            uint64_t obs_iters = 0;
            uint64_t obs_total_exits = 0;
            window_iters_and_total_exits(ct_root, ws, iters,
                                         &obs_iters, &obs_total_exits);
            if (obs_total_exits >= 32u &&
                obs_iters < (uint64_t)_PyTRACE_NON_NUMERIC_SIDE_ADMIT_MIN_ITERS *
                            obs_total_exits)
            {
                info->side_state = _PyTRACE_SIDE_INELIGIBLE;
                info->side_count = 0;
                return 0;
            }
        }
        uint64_t win_iters = iters >= ct_root->seen_iters
            ? (iters - ct_root->seen_iters) : 0;
        uint64_t linked_entries = _PyTrace_TreeLinkedSideEntries(root);
        if (((ct_root->seen_iters > 0 || root->has_inlined) &&
             root->nsides >= 1u &&
             linked_entries > 0 &&
             ct_root->window_exits >= 32u &&
             win_iters < (uint64_t)ct_root->window_exits + linked_entries &&
             win_iters < 4u * (uint64_t)ct_root->window_exits) ||
            (ct_root->seen_iters > 0 &&
             ct_root->window_exits >= 32u &&
             (uint64_t)ct_root->window_exits * 2u > win_iters) ||
            (ct_root->seen_iters == 0 &&
             ((((root->has_inlined && !(tree_window_side_grace_used(ws) && root->nsides == 0)) ||
                root->nsides >= 1) &&
               ct_root->window_exits >= 32u &&
               iters < (uint64_t)ct_root->window_exits) ||
              (root->nsides >= 2 &&
               ct_root->window_exits >= 32u &&
               (uint64_t)ct_root->window_exits * 2u > iters))))
        {
            info->side_state = _PyTRACE_SIDE_INELIGIBLE;
            info->side_count = 0;
            return 0;
        }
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
_PyTracePolicy_CheckSideGlobalBudget(PyInterpreterState *interp,
                                     _PyTraceManager *mgr,
                                     const _PyTrace *root,
                                     _PyTraceExitInfo *info)
{
    if (!_PyTracePolicy_GlobalBudgetFull(mgr, 1)) {
        return 1;
    }
    if (evict_for_budget(interp, mgr, root, 1)) {
        return 1;
    }
    info->side_threshold = _PyTracePolicy_Backoff(info->side_threshold);
    info->side_state = _PyTRACE_SIDE_COUNTING;
    info->side_count = info->side_threshold;
    return 0;
}

int
_PyTracePolicy_CanInstallSide(const _PyTraceManager *mgr, const _PyTrace *root,
                              size_t side_bytes)
{
    /* Enforce the per-tree compiled code cap including side_bytes so a single
     * large side trace cannot push a tree past the 48/64 KiB cap. */
    return root->nsides < _PyTracePolicy_MaxSides(mgr) &&
           !_PyTracePolicy_TreeBudgetFull(mgr, root, side_bytes);
}

/* ---- Window-local exit accounting & structured retirement records ---- */

#define _PyTRACE_MAX_RETIREMENT_RECORDS 64u

typedef struct {
    const _PyCompiledTrace *trace;
    uint32_t nexits;
    uint64_t *baseline;     /* snapshot of ct->exits[e].count at window start */
    uint8_t *is_terminal;   /* 1 if exit e is a normal loop-completion exit */
} TraceNodeWindow;

typedef struct TraceTreeWindow {
    struct TraceTreeWindow *next;
    const _PyTrace *root;
    uint32_t nnodes;
    uint32_t cap_nodes;
    TraceNodeWindow *nodes;
    uint64_t win_start_iters;
    uint64_t win_start_mat_frames;
    uint64_t win_start_switch_exits;
    uint64_t accum_expensive;
    uint64_t accum_terminal;
    uint64_t accum_warmup_linked;
    uint32_t window_num;
    uint32_t loop_end;
    uint16_t unboxed_arith_ops;
    uint16_t c_calls;
    uint8_t enclosed;
    uint8_t anchor_is_for_iter;
    uint8_t side_grace_used;
} TraceTreeWindow;

typedef struct {
    uint64_t iters;
    uint64_t linked;
    uint64_t linked_entries;
    uint64_t unlinked;
    uint64_t method_exits;
    uint64_t terminal_exits;
    uint64_t method_terminal;
    uint64_t expensive_exits;
    uint64_t switch_exits;
    uint64_t mat_frames;
    uint32_t dom_word;
    uint64_t dom_count;
    uint8_t dom_is_method;
    uint8_t dom_is_terminal;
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
    uint64_t window_switch_exits;
    uint64_t window_mat_frames;
    uint64_t min_iters;
    uint32_t dom_word;
    uint64_t dom_count;
    uint16_t nsides;
    size_t code_bytes;
    uint8_t retired_count;
    char name[160];
} TraceRetirementRecord;

typedef struct TracePolicyState {
    struct TracePolicyState *next;
    const _PyTraceManager *mgr;
    TraceTreeWindow *trees;
    const _PyTrace *pending_root;
    uint16_t pending_unboxed_ops;
    uint16_t pending_c_calls;
    uint32_t nretirements;
    uint64_t total_retirements;
    TraceRetirementRecord *retirements;
} TracePolicyState;

static PyMutex policy_state_lock = {0};
static TracePolicyState *policy_states = NULL;

static TracePolicyState *
policy_state_find(const _PyTraceManager *mgr, int create)
{
    if (mgr == NULL) {
        return NULL;
    }
    PyMutex_Lock(&policy_state_lock);
    TracePolicyState *st = policy_states;
    while (st != NULL && st->mgr != mgr) {
        st = st->next;
    }
    if (st == NULL && create) {
        st = PyMem_RawCalloc(1, sizeof(*st));
        if (st != NULL) {
            st->mgr = mgr;
            st->next = policy_states;
            policy_states = st;
        }
    }
    PyMutex_Unlock(&policy_state_lock);
    return st;
}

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

static void
policy_record_pending_roi(const _PyTraceManager *mgr,
                          const _PyTrace *root,
                          const _PyTraceTierROI *roi)
{
    TracePolicyState *st = policy_state_find(mgr, 1);
    if (st == NULL || roi == NULL) {
        return;
    }
    st->pending_root = root;
    st->pending_unboxed_ops = roi->unboxed_arith_ops > UINT16_MAX
        ? UINT16_MAX : (uint16_t)roi->unboxed_arith_ops;
    st->pending_c_calls = roi->c_calls > UINT16_MAX
        ? UINT16_MAX : (uint16_t)roi->c_calls;
}

/* Return 1 when the root trace lacks a strong unboxed numeric kernel and
 * executes C helper calls in its loop body (e.g. dict/list/allocation loops):
 * churning across multiple linked side traces at low iters/exit cannot beat
 * Method JIT, whereas pure call-free register loops pay only direct jumps. */
static int
trace_is_non_numeric_call_bearing(const TraceTreeWindow *ws)
{
    return ws != NULL &&
           ws->unboxed_arith_ops < _PyTRACE_ROI_UNBOXED_KERNEL_OPS &&
           ws->c_calls > 0u;
}

static int
tree_window_side_grace_used(const TraceTreeWindow *ws)
{
    return ws != NULL && ws->side_grace_used != 0;
}

static void
window_iters_and_total_exits(const _PyCompiledTrace *ct_root,
                             const TraceTreeWindow *ws,
                             uint64_t now_iters,
                             uint64_t *out_iters,
                             uint64_t *out_total_exits)
{
    if (ws != NULL) {
        uint64_t win_iters = now_iters >= ws->win_start_iters
            ? (now_iters - ws->win_start_iters) : 0u;
        uint64_t win_exits = ws->accum_expensive;
        for (uint32_t n = 0; n < ws->nnodes; n++) {
            const TraceNodeWindow *node = &ws->nodes[n];
            const _PyCompiledTrace *ct = node->trace;
            for (uint32_t e = 0; e < node->nexits; e++) {
                const _PyTraceExitInfo *info = &ct->exits[e];
                uint64_t cur = info->count;
                uint64_t delta = cur >= node->baseline[e]
                    ? (cur - node->baseline[e]) : 0u;
                if (delta == 0u) {
                    continue;
                }
                if (info->link != NULL) {
                    if (!info->end) {
                        win_exits += delta;
                    }
                }
                else {
                    win_exits += delta;
                }
            }
        }
        *out_iters = win_iters;
        *out_total_exits = win_exits;
        return;
    }
    uint64_t win_iters = now_iters >= ct_root->seen_iters
        ? (now_iters - ct_root->seen_iters) : 0u;
    uint64_t total_exits = (uint64_t)ct_root->window_exits +
                           _PyTrace_TreeLinkedSideEntries(&ct_root->base);
    *out_iters = win_iters;
    *out_total_exits = total_exits;
}

static TraceTreeWindow *
tree_window_find(const _PyTraceManager *mgr, const _PyTrace *root)
{
    TracePolicyState *st = policy_state_find(mgr, 0);
    if (st == NULL) {
        return NULL;
    }
    for (TraceTreeWindow *ws = st->trees; ws != NULL; ws = ws->next) {
        if (ws->root == root) {
            return ws;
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
        if (ws->anchor_is_for_iter && !info->peeled_dup &&
            info->word == ct->anchor)
        {
            return 1;
        }
        if (info->word < ct->anchor ||
            (ws->loop_end > ct->anchor && info->word > ws->loop_end))
        {
            return 1;
        }
        return 0;
    }
    /* Side-trace end exits whose link is NULL close at an enclosing or sibling
     * loop header (productive finite-trip inner-loop completion). */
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
        .trace = ct,
        .nexits = nexits,
        .baseline = baseline,
        .is_terminal = is_terminal,
    };
    return 0;
}

static void
tree_window_advance(const PyInterpreterState *interp, TraceTreeWindow *ws,
                    const _PyTrace *root, uint64_t now_iters)
{
    if (ws == NULL) {
        return;
    }
    for (uint32_t i = 0; i < ws->nnodes; i++) {
        TraceNodeWindow *node = &ws->nodes[i];
        const _PyCompiledTrace *ct = node->trace;
        for (uint32_t e = 0; e < node->nexits; e++) {
            node->baseline[e] = ct->exits[e].count;
        }
    }
    ws->win_start_iters = now_iters;
    ws->win_start_mat_frames = root->mat_frames;
    ws->win_start_switch_exits = interp != NULL
        ? interp->ceval.jit_exits[_PyJIT_EXIT_SWITCH] : 0u;
    ws->accum_expensive = 0;
    ws->accum_terminal = 0;
    ws->accum_warmup_linked = 0;
    ws->window_num++;
}

void
_PyTracePolicy_OnRootInstalled(_PyTraceManager *mgr, _PyTrace *root)
{
    TracePolicyState *st = policy_state_find(mgr, 1);
    if (st == NULL || root == NULL) {
        return;
    }
    const _PyCompiledTrace *ct_root = (const _PyCompiledTrace *)root;
    TraceTreeWindow *ws = PyMem_RawCalloc(1, sizeof(*ws));
    if (ws == NULL) {
        return;
    }
    _PyCodeExec *root_exec = root->owner != NULL ? root->owner->exec : NULL;
    uint32_t backedge = root->owner != NULL ? root->owner->word : ct_root->anchor;
    PyInterpreterState *interp = _PyInterpreterState_GET();
    ws->root = root;
    if (st->pending_root == root) {
        ws->unboxed_arith_ops = st->pending_unboxed_ops;
        ws->c_calls = st->pending_c_calls;
        st->pending_root = NULL;
        st->pending_unboxed_ops = 0u;
        st->pending_c_calls = 0u;
    }
    ws->enclosed = (uint8_t)for_iter_has_enclosing_loop(ct_root->root, ct_root->anchor);
    ws->anchor_is_for_iter = (uint8_t)is_for_iter_word(ct_root->root, ct_root->anchor);
    ws->loop_end = find_loop_end_word(root_exec, ct_root->anchor, backedge);
    ws->win_start_iters = 0;
    ws->win_start_mat_frames = root->mat_frames;
    ws->win_start_switch_exits = interp != NULL
        ? interp->ceval.jit_exits[_PyJIT_EXIT_SWITCH] : 0u;
    if (tree_window_add_node(ws, ct_root) < 0) {
        tree_window_free(ws);
        return;
    }
    ws->next = st->trees;
    st->trees = ws;
}

/* Installing a side trace changes a tree's exit profile.  Re-baseline the
 * newly linked parent exit so its pre-link warmup hits neither leak into
 * window_linked nor poison steady-state unlinked exit accounting, attach a
 * window node for the new side trace, and grant partial window_exits grace
 * only when the tree averages >= 2 iterations per total exit (including
 * linked side entries), so low-trip dispatchers never evade retirement. */
void
_PyTracePolicy_OnSideInstalled(_PyTraceManager *mgr, _PyTrace *root,
                               const _PyCompiledTrace *parent, uint32_t exit,
                               const _PyCompiledTrace *side)
{
    _PyCompiledTrace *ct_root = (_PyCompiledTrace *)root;
    TraceTreeWindow *ws = tree_window_find(mgr, root);
    if (ws != NULL) {
        for (uint32_t i = 0; i < ws->nnodes; i++) {
            TraceNodeWindow *node = &ws->nodes[i];
            if (node->trace == parent && exit < node->nexits) {
                uint64_t cur = parent->exits[exit].count;
                if (cur > node->baseline[exit]) {
                    ws->accum_warmup_linked += (cur - node->baseline[exit]);
                }
                node->baseline[exit] = cur;
                break;
            }
        }
        (void)tree_window_add_node(ws, side);
    }
    uint64_t now = _PyTrace_TreeCompletedIterations(root);
    uint64_t delta_iters = 0;
    uint64_t total_exits = 0;
    window_iters_and_total_exits(ct_root, ws, now, &delta_iters, &total_exits);
    int non_numeric_multi = trace_is_non_numeric_call_bearing(ws) &&
                            root->nsides >= 2u;
    uint64_t grace_mul = non_numeric_multi
        ? (uint64_t)_PyTRACE_NON_NUMERIC_MULTI_SIDE_MIN_ITERS : 2u;
    if (delta_iters > 0 &&
        (delta_iters >= grace_mul * total_exits ||
         (!non_numeric_multi && !root->has_inlined && root->nsides <= 3 &&
          (delta_iters >= (uint64_t)ct_root->window_exits ||
           root->nsides == 1))))
    {
        ct_root->window_exits /= 2;
    }
}

/* When an unlinked exit is lazily fast-linked to Method JIT, bank its pre-link
 * slow hits into the current window's accum_expensive and re-baseline it so
 * subsequent fast-link hits count strictly as window_method. */
void
_PyTracePolicy_OnMethodExitLinked(_PyTraceManager *mgr,
                                  const _PyCompiledTrace *trace,
                                  uint32_t exit)
{
    if (trace == NULL || trace->base.tree == NULL) {
        return;
    }
    TraceTreeWindow *ws = tree_window_find(mgr, trace->base.tree);
    if (ws == NULL) {
        return;
    }
    for (uint32_t i = 0; i < ws->nnodes; i++) {
        TraceNodeWindow *node = &ws->nodes[i];
        if (node->trace == trace && exit < node->nexits) {
            uint64_t cur = trace->exits[exit].count;
            if (cur > node->baseline[exit]) {
                uint64_t delta = cur - node->baseline[exit];
                ws->accum_expensive += delta;
                if (node->is_terminal[exit]) {
                    ws->accum_terminal += delta;
                }
                node->baseline[exit] = cur;
            }
            break;
        }
    }
}

void
_PyTracePolicy_OnTreeUnlinked(_PyTraceManager *mgr, const _PyTrace *root,
                              _PyTraceUnlink cause)
{
    (void)cause;
    TracePolicyState *st = policy_state_find(mgr, 0);
    if (st == NULL || root == NULL) {
        return;
    }
    TraceTreeWindow **link = &st->trees;
    while (*link != NULL) {
        if ((*link)->root == root) {
            TraceTreeWindow *ws = *link;
            *link = ws->next;
            tree_window_free(ws);
            return;
        }
        link = &(*link)->next;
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
    TracePolicyState *st = policy_state_find(mgr, 1);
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
        .window_switch_exits = wm->switch_exits,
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
    TracePolicyState *st = policy_state_find(mgr, 0);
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
                " window_linked=%" PRIu64 " switch_exits=%" PRIu64
                " mat_frames=%" PRIu64
                " min_iters=%" PRIu64 " dom_word=%" PRIu32 "(%" PRIu64 ")"
                " total_iters=%" PRIu64 " sides=%u bytes=%zu retired=%u"
                " trace=%s\n",
                r->window_num, r->reason, r->window_iters,
                r->window_unlinked, r->window_method,
                r->window_terminal, r->window_expensive,
                r->window_linked, r->window_switch_exits,
                r->window_mat_frames,
                r->min_iters, r->dom_word, r->dom_count,
                r->total_iters, (unsigned)r->nsides, r->code_bytes,
                (unsigned)r->retired_count, r->name);
    }
    fflush(out);
}

void
_PyTracePolicy_Fini(_PyTraceManager *mgr)
{
    if (mgr == NULL) {
        return;
    }
    TracePolicyState *found = NULL;
    PyMutex_Lock(&policy_state_lock);
    TracePolicyState **link = &policy_states;
    while (*link != NULL) {
        if ((*link)->mgr == mgr) {
            found = *link;
            *link = found->next;
            break;
        }
        link = &(*link)->next;
    }
    PyMutex_Unlock(&policy_state_lock);
    if (found == NULL) {
        return;
    }
    TraceTreeWindow *ws = found->trees;
    while (ws != NULL) {
        TraceTreeWindow *next = ws->next;
        tree_window_free(ws);
        ws = next;
    }
    PyMem_RawFree(found->retirements);
    PyMem_RawFree(found);
}

/* ---- Thrash retirement & unlink accounting ---- */

/* Propagate thrash retirement or blacklisting to sibling backedges of the
 * same loop header so multi-backedge loops (`continue` paths) share a single
 * retirement budget instead of compiling and thrashing independently. */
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

#define _PyTRACE_DEMOTE_MAX_SITES 16

static int
is_residualizable_call_word(const _PyCodeExec *exec, uint32_t word)
{
    if (exec == NULL || exec->words == NULL || word >= exec->nwords) {
        return 0;
    }
    int handler = (int)IR_HANDLER(exec->words[word]);
    if (handler < ROP_FIRST_HANDLER ||
        handler >= ROP_FIRST_HANDLER + ROP_NUM_HANDLERS) {
        return 0;
    }
    int family = _PyRop_Arms[handler - ROP_FIRST_HANDLER].family;
    return family == ROP_FAMILY_Call || family == ROP_FAMILY_CallKw;
}

static int
entry_has_residual_word(const _PyTraceEntry *entry, uint32_t word)
{
    for (uint8_t i = 0; i < entry->nresidual_words; i++) {
        if (entry->residual_words[i] == word) {
            return 1;
        }
    }
    return 0;
}

/* Identify a dominant offending root call word when a compiled tree thrashes:
 * a depth-0 call-site guard exit (nframes == 1 at a residualizable call word),
 * which indicates genuine callee polymorphism at the root call site rather
 * than branch/type polymorphism inside a monomorphic callee.  Uses window-local
 * exit deltas when window state is available so historical warmup exits do not
 * misattribute the current failing window.  Returns 1 with *out_word set if a
 * new call word accounts for >= 25% of the window's unlinked exits. */
static int
find_thrashing_call_word(const _PyCompiledTrace *root,
                         const TraceTreeWindow *ws,
                         const _PyTraceEntry *entry,
                         uint32_t *out_word)
{
    if (entry->nresidual_words >= _PyTRACE_MAX_RESIDUAL_SITES) {
        return 0;
    }
    uint32_t site_words[_PyTRACE_DEMOTE_MAX_SITES];
    uint64_t site_counts[_PyTRACE_DEMOTE_MAX_SITES];
    int nsites = 0;
    uint64_t total_unlinked = 0;

    if (ws != NULL) {
        for (uint32_t n = 0; n < ws->nnodes; n++) {
            const TraceNodeWindow *node = &ws->nodes[n];
            const _PyCompiledTrace *ct = node->trace;
            for (uint32_t e = 0; e < node->nexits; e++) {
                const _PyTraceExitInfo *info = &ct->exits[e];
                if (info->link != NULL) {
                    continue;
                }
                uint64_t cur = info->count;
                uint64_t delta = cur >= node->baseline[e]
                    ? (cur - node->baseline[e]) : 0;
                if (delta == 0) {
                    continue;
                }
                total_unlinked += delta;
                uint32_t call_word = UINT32_MAX;
                if (info->nframes == 1 &&
                    info->kind == _PyJIT_SNAP_BEFORE &&
                    is_residualizable_call_word(entry->exec, info->word))
                {
                    call_word = info->word;
                }
                if (call_word == UINT32_MAX) {
                    continue;
                }
                int found = -1;
                for (int i = 0; i < nsites; i++) {
                    if (site_words[i] == call_word) {
                        found = i;
                        break;
                    }
                }
                if (found >= 0) {
                    site_counts[found] += delta;
                }
                else if (nsites < _PyTRACE_DEMOTE_MAX_SITES) {
                    site_words[nsites] = call_word;
                    site_counts[nsites] = delta;
                    nsites++;
                }
            }
        }
    }
    else {
        for (const _PyTrace *t = &root->base; t != NULL;
             t = (t == &root->base) ? root->base.sides : t->next_side)
        {
            const _PyCompiledTrace *ct = (const _PyCompiledTrace *)t;
            for (uint32_t e = 0; e < ct->nexits; e++) {
                const _PyTraceExitInfo *info = &ct->exits[e];
                if (info->link != NULL || info->count == 0) {
                    continue;
                }
                total_unlinked += info->count;
                uint32_t call_word = UINT32_MAX;
                if (info->nframes == 1 &&
                    info->kind == _PyJIT_SNAP_BEFORE &&
                    is_residualizable_call_word(entry->exec, info->word))
                {
                    call_word = info->word;
                }
                if (call_word == UINT32_MAX) {
                    continue;
                }
                int found = -1;
                for (int i = 0; i < nsites; i++) {
                    if (site_words[i] == call_word) {
                        found = i;
                        break;
                    }
                }
                if (found >= 0) {
                    site_counts[found] += info->count;
                }
                else if (nsites < _PyTRACE_DEMOTE_MAX_SITES) {
                    site_words[nsites] = call_word;
                    site_counts[nsites] = info->count;
                    nsites++;
                }
            }
        }
    }
    if (total_unlinked == 0 || nsites == 0) {
        return 0;
    }
    uint32_t best_word = UINT32_MAX;
    uint64_t best_count = 0;
    for (int i = 0; i < nsites; i++) {
        if (site_counts[i] > best_count &&
            is_residualizable_call_word(entry->exec, site_words[i]) &&
            !entry_has_residual_word(entry, site_words[i]))
        {
            best_count = site_counts[i];
            best_word = site_words[i];
        }
    }
    if (best_word == UINT32_MAX || best_count * 4 < total_unlinked) {
        return 0;
    }
    *out_word = best_word;
    return 1;
}

/* Early-thrash windows under default heat gating retire severely unprofitable
 * trees (heavy guard-exit thrash before the full 256-exit window) promptly. */
#define _PyTRACE_FAST_THRASH_WINDOW     32
#define _PyTRACE_FAST_THRASH_ZERO_ITERS 8
#define _PyTRACE_EARLY_THRASH_WINDOW    64
/* At 64 unlinked exits, a healthy multi-branch or bimorphic-call tree may still
 * be attaching its 2nd/3rd side trace (side threshold = 40 exits), so require
 * 5 iters/exit for a single-root trace without sides (retiring branchy
 * backtracking loops twice as early) and 3 iters/exit once side traces are
 * attached, letting the 128-exit mean-trip gate enforce steady-state payoff. */
#define _PyTRACE_EARLY_THRASH_ROOT_ITERS 5
#define _PyTRACE_EARLY_THRASH_SIDE_ITERS 3
/* Mean-trip-count gate: after 128 unlinked exits in the first window, a root
 * tree averaging fewer than 12 completed iterations per expensive exit (weighted
 * down toward 5 for fast method-linked loop completions) is retired promptly. */
#define _PyTRACE_MEAN_TRIP_WINDOW       128
#define _PyTRACE_MEAN_TRIP_MIN_ITERS    12
/* Steady-state Tier-2 profitability thresholds (default heat-gated mode only):
 * expensive interpreter-recovery / frame-materialization exits must earn at
 * least 20 completed iterations per exit (28 when a tree with side traces
 * churns >50% linked exits), whereas cheap method-linked fast-exits that jump
 * directly to a compiled Method-JIT continuation require only 5 completed
 * iterations per exit. */
#define _PyTRACE_HEAT_THRASH_ITERS        20
#define _PyTRACE_HEAT_SIDE_THRASH_ITERS   28
#define _PyTRACE_METHOD_EXIT_THRASH_ITERS 5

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
measure_window_deltas(const PyInterpreterState *interp,
                      const _PyCompiledTrace *root,
                      const TraceTreeWindow *ws,
                      uint64_t now_iters,
                      TraceWindowMetrics *wm)
{
    memset(wm, 0, sizeof(*wm));
    wm->dom_word = UINT32_MAX;
    if (ws != NULL) {
        wm->iters = now_iters >= ws->win_start_iters
            ? (now_iters - ws->win_start_iters) : 0;
        wm->mat_frames = root->base.mat_frames >= ws->win_start_mat_frames
            ? (root->base.mat_frames - ws->win_start_mat_frames) : 0;
        if (interp != NULL) {
            uint64_t now_sw = interp->ceval.jit_exits[_PyJIT_EXIT_SWITCH];
            wm->switch_exits = now_sw >= ws->win_start_switch_exits
                ? (now_sw - ws->win_start_switch_exits) : 0;
        }
        wm->expensive_exits = ws->accum_expensive;
        wm->terminal_exits = ws->accum_terminal;
        for (uint32_t n = 0; n < ws->nnodes; n++) {
            const TraceNodeWindow *node = &ws->nodes[n];
            const _PyCompiledTrace *ct = node->trace;
            for (uint32_t e = 0; e < node->nexits; e++) {
                const _PyTraceExitInfo *info = &ct->exits[e];
                uint64_t cur = info->count;
                uint64_t delta = cur >= node->baseline[e]
                    ? (cur - node->baseline[e]) : 0;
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
                    if (node->is_terminal[e]) {
                        wm->terminal_exits += delta;
                        wm->method_terminal += delta;
                    }
                }
                else {
                    wm->expensive_exits += delta;
                    if (node->is_terminal[e]) {
                        wm->terminal_exits += delta;
                    }
                }
                if (delta > wm->dom_count) {
                    wm->dom_count = delta;
                    wm->dom_word = info->word;
                    wm->dom_is_method = (info->fast_link.start != NULL) ? 1 : 0;
                    wm->dom_is_terminal = node->is_terminal[e];
                }
            }
        }
        wm->unlinked = wm->method_exits + wm->expensive_exits;
        return;
    }

    /* OOM fallback when window state could not be allocated. */
    wm->iters = now_iters >= root->seen_iters
        ? (now_iters - root->seen_iters) : 0;
    uint64_t total_linked = _PyTrace_TreeLinkedExits(&root->base);
    wm->linked = total_linked >= root->seen_linked
        ? (total_linked - root->seen_linked) : 0;
    wm->linked_entries = _PyTrace_TreeLinkedSideEntries(&root->base);
    for (const _PyTrace *t = &root->base; t != NULL;
         t = (t == &root->base) ? root->base.sides : t->next_side)
    {
        const _PyCompiledTrace *ct = (const _PyCompiledTrace *)t;
        for (uint32_t e = 0; e < ct->nexits; e++) {
            const _PyTraceExitInfo *info = &ct->exits[e];
            if (info->link != NULL || info->count == 0) {
                continue;
            }
            if (info->fast_link.start != NULL) {
                wm->method_exits += info->count;
            }
            else {
                wm->expensive_exits += info->count;
            }
            if (info->count > wm->dom_count) {
                wm->dom_count = info->count;
                wm->dom_word = info->word;
                wm->dom_is_method = (info->fast_link.start != NULL) ? 1 : 0;
            }
        }
    }
    wm->unlinked = wm->method_exits + wm->expensive_exits;
}

/* Switch-aware and total-exit (unlinked + linked side-entry) low-trip
 * retirement predicate.  Catches two pathologies missed by unlinked-only
 * exit windows:
 *  1. Traces with residual calls or materialized frames that bounce out into
 *     uncompiled callees via frame switches on every iteration (>= 1 switch
 *     per completed iteration).
 *  2. Low-trip indirect/polymorphic dispatchers (such as event loops or
 *     multi-side non-numeric branching loops) that stay pinned by linked side
 *     exits at low iterations per total exit (< 5 iters/total-exit for
 *     non-numeric traces with >= 2 side traces, or < 1..2 for numeric/1-side
 *     dispatchers). */
static const char *
check_switch_or_dispatch_thrash(const _PyCompiledTrace *root,
                                const TraceTreeWindow *ws,
                                const TraceWindowMetrics *wm,
                                uint32_t window_hits,
                                uint64_t *out_min_iters)
{
    if ((root->base.l3_residual_calls > 0 || root->base.has_mat_residual) &&
        wm->switch_exits >= (uint64_t)window_hits &&
        wm->switch_exits >= wm->iters)
    {
        *out_min_iters = wm->switch_exits;
        return "switch_thrash";
    }
    uint64_t total_exits = wm->unlinked + wm->linked_entries;
    if ((root->seen_iters > 0 || root->base.has_inlined ||
         root->base.nsides >= 2u) &&
        root->base.nsides >= 1u &&
        wm->linked_entries > 0 &&
        total_exits >= (uint64_t)_PyTRACE_FAST_THRASH_WINDOW)
    {
        if (wm->iters < total_exits && wm->iters < 4u * wm->unlinked) {
            *out_min_iters = total_exits;
            return "low_trip_dispatch";
        }
        if (trace_is_non_numeric_call_bearing(ws) &&
            root->base.nsides >= 2u &&
            wm->iters < (uint64_t)_PyTRACE_NON_NUMERIC_MULTI_SIDE_MIN_ITERS *
                        total_exits)
        {
            *out_min_iters = (uint64_t)_PyTRACE_NON_NUMERIC_MULTI_SIDE_MIN_ITERS *
                             total_exits;
            return "low_trip_dispatch";
        }
        if ((root->seen_iters > 0 || root->base.has_inlined) &&
            root->base.nsides >= 2u &&
            wm->iters < 2u * total_exits &&
            wm->iters < 8u * wm->unlinked)
        {
            *out_min_iters = 2u * total_exits;
            return "low_trip_dispatch";
        }
    }
    return NULL;
}

static uint64_t
weighted_window_min_iters(const TraceWindowMetrics *wm,
                          uint64_t exp_req, uint64_t meth_req,
                          uint64_t window_size)
{
    if (wm->unlinked > 0 && wm->method_exits > 0) {
        uint64_t weighted = (wm->expensive_exits * exp_req +
                             wm->method_exits * meth_req) / wm->unlinked;
        if (weighted < meth_req) {
            weighted = meth_req;
        }
        return weighted * window_size;
    }
    return exp_req * window_size;
}

/* One-shot Side-Before-Thrash grace window for newly compiled roots with
 * nsides == 0: when >= 70% of unlinked exits in the first window concentrate
 * on <= 2 non-terminal, side-eligible COUNTING exits that have not yet had a
 * chance to record & attach a side trace (e.g. a 2-way loop whose root
 * recorded on the minority arm before reaching t_side = 40), accelerate those
 * dominant exit(s) to record on their very next firing and defer early thrash
 * by one checkpoint.  Chaotic / multi-exit / terminal / residual-call roots
 * still retire immediately. */
static int
try_grant_side_before_thrash_grace(const _PyTraceManager *mgr,
                                   _PyCompiledTrace *root,
                                   TraceTreeWindow *ws,
                                   const TraceWindowMetrics *wm,
                                   uint32_t window_hits)
{
    if (mgr == NULL || mgr->mode != _PyTRACE_ON || !mgr->use_heat_gate ||
        mgr->t_side <= 0 || root == NULL || ws == NULL || ws->side_grace_used ||
        root->seen_iters != 0 || root->base.nsides != 0 ||
        root->base.has_mat_residual || root->base.l3_residual_calls > 0 ||
        wm->unlinked == 0 || ws->nnodes == 0 ||
        _PyTracePolicy_TreeBudgetFull(mgr, &root->base, 1))
    {
        return 0;
    }
    const TraceNodeWindow *node = &ws->nodes[0];
    if (node->trace != root) {
        return 0;
    }
    uint32_t top1_e = UINT32_MAX, top2_e = UINT32_MAX;
    uint64_t top1_cnt = 0, top2_cnt = 0;
    for (uint32_t e = 0; e < node->nexits; e++) {
        const _PyTraceExitInfo *info = &root->exits[e];
        if (info->link != NULL || info->end || node->is_terminal[e] ||
            info->side_state != _PyTRACE_SIDE_COUNTING)
        {
            continue;
        }
        uint64_t cur = info->count;
        uint64_t delta = cur >= node->baseline[e] ? (cur - node->baseline[e]) : 0u;
        if (delta == 0) {
            continue;
        }
        if (delta > top1_cnt) {
            top2_cnt = top1_cnt;
            top2_e = top1_e;
            top1_cnt = delta;
            top1_e = e;
        }
        else if (delta > top2_cnt) {
            top2_cnt = delta;
            top2_e = e;
        }
    }
    if (top1_e == UINT32_MAX || top1_cnt < 12u ||
        (top1_cnt + top2_cnt) * 10u < wm->unlinked * 7u)
    {
        return 0;
    }
    if (window_hits == _PyTRACE_FAST_THRASH_WINDOW &&
        top1_cnt * 2u < wm->unlinked && wm->iters < 4u)
    {
        return 0;
    }
    ws->side_grace_used = 1;
    uint32_t accel[2] = {top1_e, UINT32_MAX};
    if (top2_e != UINT32_MAX && top2_cnt * 4u >= wm->unlinked) {
        accel[1] = top2_e;
    }
    for (int i = 0; i < 2; i++) {
        uint32_t e = accel[i];
        if (e == UINT32_MAX) {
            continue;
        }
        _PyTraceExitInfo *info = &root->exits[e];
        info->side_count = 1;
        int32_t cap = info->count >= (uint64_t)INT32_MAX
            ? INT32_MAX : (int32_t)info->count;
        if (cap < 1) {
            cap = 1;
        }
        if (info->side_threshold > cap) {
            info->side_threshold = cap;
        }
    }
    return 1;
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
    int early_thrash = 0;
    int permanent_retire = 0;
    const char *retire_reason = NULL;
    uint64_t early_min_iters = 0;
    TraceTreeWindow *ws = NULL;
    if (mgr->use_heat_gate && root->iterations != NULL &&
        (w == _PyTRACE_FAST_THRASH_WINDOW ||
         w == _PyTRACE_EARLY_THRASH_WINDOW ||
         w == _PyTRACE_MEAN_TRIP_WINDOW))
    {
        uint64_t early_iters = _PyTrace_TreeCompletedIterations(&root->base);
        ws = tree_window_find(mgr, &root->base);
        TraceWindowMetrics early_wm;
        measure_window_deltas(interp, root, ws, early_iters, &early_wm);
        const char *sw_reason = check_switch_or_dispatch_thrash(
            root, ws, &early_wm, w, &early_min_iters);
        if (sw_reason != NULL) {
            early_thrash = 1;
            retire_reason = sw_reason;
            if (strcmp(sw_reason, "switch_thrash") == 0) {
                permanent_retire = 1;
            }
        }
        else if (root->seen_iters == 0) {
            if (w == _PyTRACE_FAST_THRASH_WINDOW) {
                if (early_iters < (uint64_t)_PyTRACE_FAST_THRASH_ZERO_ITERS) {
                    early_thrash = 1;
                    retire_reason = "fast_thrash_zero";
                    early_min_iters = (uint64_t)_PyTRACE_FAST_THRASH_ZERO_ITERS;
                }
                else if ((root->base.has_inlined || root->base.has_mat_residual ||
                          root->base.tree_code_bytes >= 8192u) &&
                         early_iters < (uint64_t)_PyTRACE_FAST_THRASH_WINDOW)
                {
                    early_thrash = 1;
                    retire_reason = "fast_thrash_heavy";
                    early_min_iters = (uint64_t)_PyTRACE_FAST_THRASH_WINDOW;
                }
            }
            else if (w == _PyTRACE_EARLY_THRASH_WINDOW) {
                uint64_t early_min = (root->base.nsides >= 1)
                    ? ((uint64_t)_PyTRACE_EARLY_THRASH_SIDE_ITERS *
                       _PyTRACE_EARLY_THRASH_WINDOW)
                    : ((uint64_t)_PyTRACE_EARLY_THRASH_ROOT_ITERS *
                       _PyTRACE_EARLY_THRASH_WINDOW);
                if (early_iters < early_min) {
                    early_thrash = 1;
                    retire_reason = "early_thrash";
                    early_min_iters = early_min;
                }
            }
            else if (w == _PyTRACE_MEAN_TRIP_WINDOW) {
                uint64_t mean_min = weighted_window_min_iters(
                    &early_wm,
                    (uint64_t)_PyTRACE_MEAN_TRIP_MIN_ITERS,
                    (uint64_t)_PyTRACE_METHOD_EXIT_THRASH_ITERS,
                    (uint64_t)_PyTRACE_MEAN_TRIP_WINDOW);
                if (early_iters < mean_min) {
                    early_thrash = 1;
                    retire_reason = "mean_trip";
                    early_min_iters = mean_min;
                }
            }
            if (early_thrash &&
                (w == _PyTRACE_FAST_THRASH_WINDOW ||
                 w == _PyTRACE_EARLY_THRASH_WINDOW) &&
                try_grant_side_before_thrash_grace(mgr, root, ws, &early_wm, w))
            {
                early_thrash = 0;
                retire_reason = NULL;
                early_min_iters = 0;
            }
        }
    }
    if (!early_thrash && w < _PyTRACE_THRASH_WINDOW) {
        return 0;
    }
    root->window_exits = 0;
    if (root->iterations == NULL) {
        return 0;
    }
    uint64_t prev_seen = root->seen_iters;
    uint64_t now = _PyTrace_TreeCompletedIterations(&root->base);
    uint64_t iterations = now - prev_seen;
    root->seen_iters = now;
    uint64_t linked = _PyTrace_TreeLinkedExits(&root->base);
    if (ws == NULL) {
        ws = tree_window_find(mgr, &root->base);
    }
    TraceWindowMetrics wm;
    measure_window_deltas(interp, root, ws, now, &wm);
    uint64_t window_linked = wm.linked;
    root->seen_linked = linked;
    uint64_t min_iters = early_thrash
        ? early_min_iters
        : (uint64_t)_PyTRACE_THRASH_ITERS * _PyTRACE_THRASH_WINDOW;
    int linked_churn = 0;
    if (!early_thrash && mgr->use_heat_gate) {
        uint64_t sw_min = 0;
        const char *sw_reason = check_switch_or_dispatch_thrash(
            root, ws, &wm, _PyTRACE_THRASH_WINDOW, &sw_min);
        if (sw_reason != NULL) {
            linked_churn = 1;
            retire_reason = sw_reason;
            min_iters = sw_min;
            if (strcmp(sw_reason, "switch_thrash") == 0) {
                permanent_retire = 1;
            }
        }
        else {
            uint64_t exp_req = (prev_seen < 65536u)
                ? (uint64_t)_PyTRACE_HEAT_THRASH_ITERS
                : (uint64_t)_PyTRACE_THRASH_ITERS;
            uint64_t meth_req = (uint64_t)_PyTRACE_METHOD_EXIT_THRASH_ITERS;
            min_iters = weighted_window_min_iters(
                &wm, exp_req, meth_req, (uint64_t)_PyTRACE_THRASH_WINDOW);
            if (root->base.nsides >= 1) {
                /* After the initial 65536-iteration probation window, retire
                 * non-inlined trace trees that exit to linked side traces on
                 * >80% of completed iterations: each linked exit pays a frame
                 * transition where displaced Method JIT executes an in-loop
                 * branch. */
                if (!root->base.has_inlined &&
                    prev_seen >= 65536u &&
                    iterations >= _PyTRACE_THRASH_WINDOW &&
                    window_linked * 5u > iterations * 4u)
                {
                    linked_churn = 1;
                    retire_reason = "linked_churn";
                }
                if (window_linked * 2u > iterations) {
                    uint64_t side_min = (uint64_t)_PyTRACE_HEAT_SIDE_THRASH_ITERS *
                                        _PyTRACE_THRASH_WINDOW;
                    if (side_min > min_iters) {
                        min_iters = side_min;
                    }
                }
            }
        }
    }
    if (!early_thrash && !linked_churn && iterations >= min_iters) {
        tree_window_advance(interp, ws, &root->base, now);
        if (root->base.owner != NULL && now >= 65536u) {
            root->base.owner->temp_resamples = 0;
            root->base.owner->retired = 0;
        }
        return 0;
    }
    _PyTraceEntry *entry = root->base.owner;
    uint32_t demote_word = UINT32_MAX;
    int demoted = (!early_thrash && !linked_churn)
                  ? find_thrashing_call_word(root, ws, entry, &demote_word) : 0;
    if (demoted) {
        retire_reason = "demote_call";
    }
    else if (retire_reason == NULL) {
        retire_reason = "low_iters";
    }
    uint8_t next_retired = entry->retired;
    if (!demoted && next_retired < UINT8_MAX) {
        next_retired++;
    }
    record_retirement(mgr, root, ws, &wm, retire_reason, min_iters, now,
                      next_retired);
    mgr->aborts[_PyTrace_ABORT_THRASH]++;
    _PyTrace_Unlink(interp, entry, _PyTRACE_UNLINK_EXITS);
    if (demoted) {
        /* Reactive polymorphic call/callee demotion: mark the offending root
         * call word residual on this loop entry and retrace promptly instead
         * of cooling down the loop. */
        entry->residual_words[entry->nresidual_words++] = demote_word;
        _PyTrace_SetState(entry, _PyTRACE_COUNTING, _PyTRACE_BL_NONE);
        _PyTrace_ArmEntry(entry);
        _PyTrace_VerifyOsrState(interp, entry->exec);
        return 1;
    }
    if (mgr->use_heat_gate) {
        /* First thrash retirement enters exponential-backoff cooldown so
         * phase-change loops can recover once their input profile stabilizes.
         * Switch-bouncing call wrappers or loops failing their very first
         * window twice in a row graduate to a permanent blacklist so the OSR
         * gate is bypassed and Method JIT runs without further overhead. */
        if (entry->retired < UINT8_MAX) {
            entry->retired++;
        }
        entry->short_trip_probing = 0;
        if (permanent_retire ||
            (prev_seen == 0 && entry->retired >= _PyTRACE_MAX_RETIREMENTS) ||
            entry->retired > _PyTRACE_MAX_RETIREMENTS)
        {
            entry->reject_reason = _PyTRACE_REJECT_SEMANTIC_BARRIER;
            _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
        }
        else {
            if (entry->temp_resamples <= _PyTRACE_THRASH_COOLDOWN_MAX_STEP) {
                entry->temp_resamples++;
            }
            entry->reject_reason = _PyTRACE_REJECT_UNSTABLE_FEEDBACK;
            _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED,
                              _PyTRACE_BL_COOLDOWN_THRASH);
        }
        propagate_header_retirement(interp, entry, 1);
        _PyTrace_ArmEntry(entry);
        _PyTrace_VerifyOsrState(interp, entry->exec);
        return 1;
    }
    if (++entry->retired >= _PyTRACE_MAX_RETIREMENTS) {
        entry->reject_reason = _PyTRACE_REJECT_SEMANTIC_BARRIER;
        entry->short_trip_probing = 0;
        _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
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
    _PyTrace_SetState(entry, _PyTRACE_BLACKLISTED, _PyTRACE_BL_PERM);
    entry->reject_reason = _PyTRACE_REJECT_SEMANTIC_BARRIER;
    entry->short_trip_probing = 0;
    entry->retired = _PyTRACE_MAX_RETIREMENTS;
    propagate_header_retirement(interp, entry, 1);
    _PyTrace_ArmEntry(entry);
    _PyTrace_VerifyOsrState(interp, entry->exec);
}

void
_PyTracePolicy_RecordUnlink(_PyTraceManager *mgr, _PyTraceUnlink cause)
{
    assert((unsigned)cause < _PyTRACE_UNLINK_COUNT);
    mgr->trees_unlinked++;
    mgr->unlinks_by_cause[cause]++;
}

#endif  /* _PY_JIT_SUPPORTED */
