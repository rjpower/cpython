/*
 * Ordered trace-JIT pass registry (_PyTrace_Passes[]) and whole-trace pass
 * driver (_PyTracePasses_Run, _PyTracePasses_RunOne, _PyTraceOpt_Passes).
 *
 * Lists emit-time rule rows (fold.c, mem.c, vframe.c) and whole-trace pass
 * callbacks (sink, refcount, dce, nan, share, unroll, mandatory compact and
 * verify). Under debug builds, validates _PyTrace_Passes[] across minimal,
 * single-pass, and full masks, checks that each whole-trace pass only builds
 * declared analyses and preserves _PyTracePass_Writes()'s skip_home_keepers=0
 * contract, and runs _PyJitIR_Verify() after each pass.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_interp.h"
#include "pycore_dict.h"            // PyDict_GetValue()
#include "pycore_ir.h"              // _PyCode_IRFixed(), _PyIR_WordLength()
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_GlobalRead_Builtin
#include "pycore_tuple.h"           // PyTuple_GET_VALUE()
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

typedef enum {
    TRACE_STAGE_EMIT_RULES = 0, /* emit-time FOLD/CSE/mem/vframe rule groups */
    TRACE_STAGE_WHOLE_OPT  = 1, /* whole-trace optimization passes */
    TRACE_STAGE_FINALIZE   = 2, /* mandatory compact + verify */
} TracePassStage;

static int
pass_verify(_PyTracePass *p)
{
    return _PyJitIR_Verify(p->ir, p->why, p->whysize);
}

/* In pipeline order: the emitter's rules (Python/jit/trace/passes/fold.c,
 * Python/jit/trace/passes/mem.c), whose bits select rules in _PyTrace_Rules,
 * then the whole-trace passes.  The emitter's mandatory lowering (the log
 * compiler's, and the "evaluate" rule) has no row. */
const _PyTracePassInfo _PyTrace_Passes[] = {
    {{"fold", _PyTRACE_PASS_FOLD, _PyJIT_PASS_F_RULES,
      _PyTRACE_AN_FACTS, 0, 0, TRACE_STAGE_EMIT_RULES}, NULL, "folds"},
    {{"cse", _PyTRACE_PASS_CSE, _PyJIT_PASS_F_RULES,
      0, 0, 0, TRACE_STAGE_EMIT_RULES}, NULL, "pure_cse"},
    {{"guards", _PyTRACE_PASS_GUARDS, _PyJIT_PASS_F_RULES,
      _PyTRACE_AN_FACTS, 0, 0, TRACE_STAGE_EMIT_RULES}, NULL, "guards_elided"},
    {{"load_cse", _PyTRACE_PASS_LOAD_CSE,
      _PyJIT_PASS_F_RULES | _PyJIT_PASS_F_COST_NLOGN,
      _PyTRACE_AN_ROOTS | _PyTRACE_AN_WRITES, 0, 0, TRACE_STAGE_EMIT_RULES},
     NULL, "loads_cse"},
    {{"forward", _PyTRACE_PASS_FORWARD,
      _PyJIT_PASS_F_RULES | _PyJIT_PASS_F_COST_NLOGN,
      _PyTRACE_AN_ROOTS | _PyTRACE_AN_WRITES, 0, 0, TRACE_STAGE_EMIT_RULES},
     NULL, "loads_forwarded"},
    {{"peel", _PyTRACE_PASS_PEEL,
      _PyJIT_PASS_F_RULES | _PyJIT_PASS_F_COST_NLOGN,
      _PyTRACE_AN_ROOTS | _PyTRACE_AN_WRITES, 0, 0, TRACE_STAGE_EMIT_RULES},
     NULL, "hoisted"},
    /* Placement at emission (Python/jit/trace/passes/vframe.c): where an
     * inlined frame materializes */
    {{"vframe", _PyTRACE_PASS_VFRAME, _PyJIT_PASS_F_RULES,
      0, 0, 0, TRACE_STAGE_EMIT_RULES}, NULL, "materialized"},
    {{"sink", _PyTRACE_PASS_SINK, 0,
      _PyTRACE_AN_FACTS | _PyTRACE_AN_USES, 0, 0, TRACE_STAGE_WHOLE_OPT},
     _PyTracePass_Sink, "sunk"},
    {{"refcount", _PyTRACE_PASS_REFCOUNT, _PyJIT_PASS_F_COST_NLOGN,
      _PyTRACE_AN_ROOTS | _PyTRACE_AN_FACTS | _PyTRACE_AN_USES | _PyTRACE_AN_WRITES,
      0, 0, TRACE_STAGE_WHOLE_OPT},
     _PyTracePass_Refcount, "dups closes pairs"},
    {{"dce", _PyTRACE_PASS_DCE, 0,
      0, 0, 0, TRACE_STAGE_WHOLE_OPT}, _PyTracePass_Dce, "dead dead_loads"},
    {{"nan", _PyTRACE_PASS_NAN, 0,
      0, 0, 0, TRACE_STAGE_WHOLE_OPT}, _PyTracePass_Nan, "nan_checks"},
    {{"share", _PyTRACE_PASS_SHARE, 0,
      0, 0, 0, TRACE_STAGE_WHOLE_OPT}, _PyTracePass_Share, "snaps_shared"},
    {{"unroll", _PyTRACE_PASS_UNROLL, 0,
      0, 0, 0, TRACE_STAGE_WHOLE_OPT}, _PyTracePass_Unroll, ""},
    /* Mandatory: the trace without unused snapshots, then the checks */
    {{"compact", 0, _PyJIT_PASS_F_REQUIRED,
      0, 0, 0, TRACE_STAGE_FINALIZE}, NULL, ""},
    {{"verify", 0, _PyJIT_PASS_F_REQUIRED | _PyJIT_PASS_F_COST_NLOGN,
      _PyTRACE_AN_ROOTS | _PyTRACE_AN_FACTS | _PyTRACE_AN_WRITES,
      _PyTRACE_AN_ALL, 0, TRACE_STAGE_FINALIZE},
     pass_verify, ""},
};

static_assert(offsetof(_PyTracePassInfo, meta) == 0,
              "_PyTracePassInfo must embed _PyJitPassMeta at offset 0");
static_assert(Py_ARRAY_LENGTH(_PyTrace_Passes) <= _PyTRACE_MAX_PASSES,
              "_PyTrace_Passes[] exceeds _PyTRACE_MAX_PASSES");

const int _PyTrace_NPasses = (int)Py_ARRAY_LENGTH(_PyTrace_Passes);

#if !defined(NDEBUG) || defined(Py_DEBUG)
static const _PyJitPassOrderRule trace_order_rules[] = {
    {"sink",     "refcount", _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"refcount", "dce",      _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"nan",      "share",    _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"share",    "unroll",   _PyJIT_ORDER_BEFORE_IF_BOTH},
    {"compact",  "verify",   _PyJIT_ORDER_REQUIRES_PASS},
    {"verify",   NULL,       _PyJIT_ORDER_MUST_BE_LAST},
};

static int trace_pass_registry_validated = 0;

static void
trace_validate_pass_registry_once(void)
{
    if (_Py_atomic_load_int_relaxed(&trace_pass_registry_validated)) {
        return;
    }
    const _PyJitPassRegistrySpec spec = {
        .table = _PyTrace_Passes,
        .count = Py_ARRAY_LENGTH(_PyTrace_Passes),
        .stride = sizeof(_PyTracePassInfo),
        .valid_bits = _PyTRACE_PASS_ALL,
        .shared_bits = 0u,
        .known_analyses = _PyTRACE_AN_ALL,
        .buildable_analyses = _PyTRACE_AN_ALL,
        .cfg_invalidated_analyses = 0u,
        .max_stage = TRACE_STAGE_FINALIZE,
        .rules = trace_order_rules,
        .nrules = Py_ARRAY_LENGTH(trace_order_rules),
    };
    /* Verify stage-to-flag consistency on every row. */
    for (size_t i = 0; i < Py_ARRAY_LENGTH(_PyTrace_Passes); i++) {
        const _PyJitPassMeta *meta = &_PyTrace_Passes[i].meta;
        if (_PyJitPassMeta_IsRules(meta)) {
            assert(meta->stage == TRACE_STAGE_EMIT_RULES);
            assert(_PyTrace_Passes[i].run == NULL);
        }
        else if (_PyJitPassMeta_IsRequired(meta)) {
            assert(meta->stage == TRACE_STAGE_FINALIZE);
        }
        else {
            assert(meta->stage == TRACE_STAGE_WHOLE_OPT);
            assert(_PyTrace_Passes[i].run != NULL);
        }
    }
    /* Validate minimal (mask=0), full (_PyTRACE_PASS_ALL), and every single-pass mask. */
    _PyJitPassRegistry_AssertValid(&spec, 0u, 0u);
    _PyJitPassRegistry_AssertValid(&spec, _PyTRACE_PASS_ALL, 0u);
    for (unsigned bit = 1u; (bit & _PyTRACE_PASS_ALL) != 0; bit <<= 1) {
        _PyJitPassRegistry_AssertValid(&spec, bit, 0u);
    }
    _Py_atomic_store_int_relaxed(&trace_pass_registry_validated, 1);
}
#else
static inline void
trace_validate_pass_registry_once(void)
{
}
#endif

/* The passes compilation runs (per-interpreter; a test hook sets it) */
unsigned
_PyTraceOpt_Passes(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    return interp != NULL ? interp->ceval.jit_config.trace_passes : _PyTRACE_PASS_ALL;
}

void
_PyTraceOpt_SetPasses(unsigned passes)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (interp != NULL) {
        interp->ceval.jit_config.trace_passes = passes & _PyTRACE_PASS_ALL;
    }
}

static int run_pass_work(const _PyTracePassInfo *info, _PyJitIR **ir, unsigned mask,
                         _PyTraceOptStats *stats, int *edited, char *why, size_t size);

/* Run one whole-trace pass on *ir and commit it, recording its work in
 * stats: 0, or -1 with why set */
static int
run_pass(const _PyTracePassInfo *info, _PyJitIR **ir, unsigned mask,
         _PyTraceOptStats *stats, int *edited, char *why, size_t size)
{
    uint64_t before = _PyTraceWork_Total();
    int rc = run_pass_work(info, ir, mask, stats, edited, why, size);
    int i = (int)(info - _PyTrace_Passes);
    if (i < _PyTRACE_MAX_PASSES) {
        stats->work[i] += (uint32_t)(_PyTraceWork_Total() - before);
    }
    return rc;
}

static int
run_pass_work(const _PyTracePassInfo *info, _PyJitIR **ir, unsigned mask,
              _PyTraceOptStats *stats, int *edited, char *why, size_t size)
{
    _PyTracePass p;
    if (edited != NULL) {
        *edited = 0;
    }
    if (_PyTracePass_Begin(&p, *ir, mask, stats) < 0) {
        PyOS_snprintf(why, size, "%s: out of memory", info->meta.name);
        return -1;
    }
    p.why = why;
    p.whysize = size;
    int rc = info->run != NULL ? info->run(&p) : 0;
    if (rc < 0) {
        if (why[0] == '\0') {
            PyOS_snprintf(why, size, "%s: out of memory", info->meta.name);
        }
        return -1;
    }
#if !defined(NDEBUG) || defined(Py_DEBUG)
    /* Every lazily built cached analysis must be declared in meta.requires or
     * meta.optional_requires, and cached _PyTracePass_Writes() must always use
     * skip_home_keepers = 0 (never mixed with RC's skip_home_keepers = 1). */
    assert((p.built & ~(unsigned)_PyJitPassMeta_AllConsumed(&info->meta)) == 0);
    assert(!(p.built & _PyTRACE_AN_WRITES) || p.writes.skip_home_keepers == 0);
#endif
    if (edited != NULL) {
        *edited = p.edited;
    }
    /* A pass that built a full replacement IR adopts it directly; a pass
     * that queued rewrites, and the compaction, commit. */
    if (p.replacement != NULL) {
        *ir = p.replacement;
    }
    else if (p.edited || info->run == NULL) {
        _PyJitIR *out = _PyTraceRw_Commit(&p);
        if (out == NULL) {
            PyOS_snprintf(why, size, "%s: out of memory", info->meta.name);
            return -1;
        }
        *ir = out;
    }
    return 0;
}

/* Run _PyJitIR_Verify() after a pass, naming it in errors (no-op in release). */
static inline int
verify_after(const char *name, const _PyJitIR *ir, char *why, size_t size)
{
#ifndef NDEBUG
    char msg[256];
    if (_PyJitIR_Verify(ir, msg, sizeof(msg)) < 0) {
        PyOS_snprintf(why, size, "after %s: %s", name, msg);
        return -1;
    }
#else
    (void)name;
    (void)ir;
    (void)why;
    (void)size;
#endif
    return 0;
}

/* -X trace_dump=passes: the trace after emission and after each pass */
static void
dump_after(FILE *dump, const char *name, const _PyJitIR *ir,
           int has_prev, uint32_t prev_nins, int edited, uint32_t work)
{
    if (dump == NULL) {
        return;
    }
    int ok;
    if (has_prev) {
        ok = fprintf(dump, "=== after %s: nins %u -> %u (edited=%d, snapshots=%u, work=%u) ===\n",
                     name, (unsigned)prev_nins, (unsigned)ir->nins, edited,
                     (unsigned)ir->nsnaps, (unsigned)work);
    }
    else {
        ok = fprintf(dump, "=== after %s: nins %u (snapshots=%u, work=%u) ===\n",
                     name, (unsigned)ir->nins, (unsigned)ir->nsnaps, (unsigned)work);
    }
    if (ok >= 0) {
        (void)_PyJitIR_WriteEx(dump, ir, 1);
    }
}

/* Return 1 if the obj.AllocTuple at `alloc_k` (from EnumerateListStep) can
 * escape to Python or survive past this trace step; return 0 when it is only
 * initialized, unpacked via Tuple/mem loads, closed within the trace, and not
 * exposed in any live guard snapshot's frame homes. */
static int
enumerate_pair_escapes(const _PyJitIR *in, uint32_t alloc_k)
{
    _PyJitRef asobjs[8];
    _PyJitRef addrs[8];
    int nasobjs = 0, naddrs = 0;
    int closed = 0;

    for (uint32_t j = 0; j < alloc_k; j++) {
        const _PyJitIns *ins = &in->ins[j];
        if (ins->op != _PyJIT_OP_core_Phi) {
            continue;
        }
        const _PyJitRef *args = _PyJitIR_Operands(in, ins);
        for (int a = 0; a < ins->nargs; a++) {
            if (args[a] == alloc_k) {
                return 1;
            }
        }
    }
    for (uint32_t j = alloc_k + 1; j < in->nins; j++) {
        const _PyJitIns *ins = &in->ins[j];
        const _PyJitRef *args = _PyJitIR_Operands(in, ins);
        for (int a = 0; a < ins->nargs; a++) {
            _PyJitRef r = args[a];
            if (r == alloc_k) {
                if (ins->op == _PyJIT_OP_val_AsObject && a == 0) {
                    if (nasobjs >= 8) {
                        return 1;
                    }
                    asobjs[nasobjs++] = j;
                }
                else if (ins->op == _PyJIT_OP_own_Close && a == 0) {
                    closed = 1;
                }
                else {
                    return 1;
                }
                continue;
            }
            int is_asobj = 0;
            for (int ai = 0; ai < nasobjs; ai++) {
                if (r == asobjs[ai]) {
                    is_asobj = 1;
                    break;
                }
            }
            if (is_asobj) {
                if (a != 0) {
                    return 1;
                }
                if ((ins->op == _PyJIT_OP_obj_InitField &&
                     ins->field == _PyJIT_FIELD_Tuple_items) ||
                    ins->op == _PyJIT_OP_obj_TupleTrack ||
                    (ins->op == _PyJIT_OP_obj_LoadField &&
                     (ins->field == _PyJIT_FIELD_Tuple_items ||
                      ins->field == _PyJIT_FIELD_VarObject_size ||
                      ins->field == _PyJIT_FIELD_Object_type)))
                {
                    continue;
                }
                if (ins->op == _PyJIT_OP_obj_AddressAt) {
                    if (naddrs >= 8) {
                        return 1;
                    }
                    addrs[naddrs++] = j;
                    continue;
                }
                return 1;
            }
            for (int di = 0; di < naddrs; di++) {
                if (r == addrs[di]) {
                    if (ins->op != _PyJIT_OP_mem_Load64 || a != 0) {
                        return 1;
                    }
                    break;
                }
            }
        }
    }
    if (!closed) {
        return 1;
    }
    for (uint32_t j = 0; j < in->nins; j++) {
        uint16_t sid = in->ins[j].snap;
        if (sid == _PyJIT_NO_SNAP || sid >= in->nsnaps) {
            continue;
        }
        const _PyJitSnap *s = &in->snaps[sid];
        for (uint32_t h = 0; h < s->nhomes; h++) {
            if (in->homes[s->homes + h].value == alloc_k) {
                return 1;
            }
        }
    }
    return 0;
}

/* Check whether an elided guard condition is a NoPairRecycling uncounted-pair
 * test over en->en_result (arith.And of two val.IsUncounted checks reading
 * mem.Load64 from Enumerate.result at ob_item[0..1]).  Because our branchless
 * en_result update only writes proven-uncounted values or preserves existing
 * slots unchanged, those elided guards remain valid across loop iterations. */
static int
is_no_pair_recycling_cond(const _PyJitIR *ir, _PyJitRef cond)
{
    if (cond >= ir->nins || ir->ins[cond].op != _PyJIT_OP_arith_And) {
        return 0;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, &ir->ins[cond]);
    for (int side = 0; side < 2; side++) {
        _PyJitRef u = a[side];
        if (u >= ir->nins || ir->ins[u].op != _PyJIT_OP_val_IsUncounted) {
            return 0;
        }
        _PyJitRef nonnull = _PyJitIR_Operands(ir, &ir->ins[u])[0];
        if (nonnull >= ir->nins || ir->ins[nonnull].op != _PyJIT_OP_arith_Or) {
            return 0;
        }
        _PyJitRef ld = _PyJitIR_Operands(ir, &ir->ins[nonnull])[0];
        if (ld >= ir->nins || ir->ins[ld].op != _PyJIT_OP_mem_Load64) {
            return 0;
        }
        _PyJitRef held = _PyJitIR_Operands(ir, &ir->ins[ld])[0];
        if (held >= ir->nins ||
            ir->ins[held].op != _PyJIT_OP_obj_LoadField ||
            ir->ins[held].field != _PyJIT_FIELD_Enumerate_result)
        {
            return 0;
        }
    }
    return 1;
}

/* Return non-zero when the enumerate iterator `en_obj` lives exclusively in a
 * fresh unescaped temporary slot created by calling builtin `enumerate`
 * (`&PyEnum_Type`) -> `IterOpen` directly before a branch-free, call-free,
 * exception-table-free root loop (e.g. `for i, x in enumerate(xs): s += i * x`).
 * Returns:
 *   0: not proven unescaped (must keep en->en_result synchronized)
 *   1: callee is an immutable Const(&PyEnum_Type)
 *   2: callee is GlobalRead.Builtin("enumerate") resolving to &PyEnum_Type
 *      (caller must emit a one-time pre-loop PairIdle(en_obj) guard so later
 *      monkey-patching of globals/builtins cannot bypass en_result sync). */
static int
enumerate_iter_is_unescaped_temp(const _PyJitIR *in, _PyJitRef en_obj,
                                 uint32_t step_k)
{
    if (in->ncodes == 0 || in->codes[0] == NULL || en_obj >= in->nins) {
        return 0;
    }
    PyCodeObject *root = (PyCodeObject *)in->codes[0];
    if (root->_co_exec == NULL || root->_co_ir == NULL ||
        root->co_exceptiontable == NULL ||
        PyBytes_GET_SIZE(root->co_exceptiontable) != 0)
    {
        return 0;
    }
    if (in->ins[en_obj].op != _PyJIT_OP_val_AsObject) {
        return 0;
    }
    _PyJitRef slot_load = _PyJitIR_Operands(in, &in->ins[en_obj])[0];
    if (slot_load >= in->nins ||
        in->ins[slot_load].op != _PyJIT_OP_frame_LoadSlot)
    {
        return 0;
    }
    _PyJitRef fr = _PyJitIR_Operands(in, &in->ins[slot_load])[0];
    if (fr >= in->nins || in->ins[fr].op != _PyJIT_OP_core_Frame) {
        return 0;
    }
    int iter_slot = (int)in->ins[slot_load].imm;
    int nfixed = _PyCode_IRFixed(root);
    if (iter_slot < nfixed) {
        return 0;
    }
    for (uint32_t j = 0; j < in->nins; j++) {
        uint16_t eff = _PyJit_Ops[in->ins[j].op].effects;
        if ((eff & (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_switches_frame)) != 0) {
            return 0;
        }
    }
    /* Find the ForIter word in root from the nearest preceding guard snapshot. */
    uint32_t for_w = UINT32_MAX;
    for (uint32_t j = step_k; j > 0; j--) {
        uint16_t sid = in->ins[j - 1].snap;
        if (sid != _PyJIT_NO_SNAP && sid < in->nsnaps) {
            for_w = in->snaps[sid].word;
            break;
        }
    }
    const _PyCodeExec *exec = root->_co_exec;
    if (for_w == UINT32_MAX || for_w >= exec->nwords) {
        return 0;
    }
    const _PyIRWord *words = exec->words;
    if (_PyIR_HandlerFamily[IR_HANDLER(words[for_w])] != IR_FAMILY_ForIter) {
        return 0;
    }
    /* Walk words before for_w to confirm immediate Call -> IterOpen(iter_slot). */
    uint32_t prev1 = UINT32_MAX, prev2 = UINT32_MAX;
    uint32_t w = 0;
    while (w < for_w) {
        uint32_t wlen = (uint32_t)_PyIR_WordLength(words[w]);
        if (wlen == 0) {
            return 0;
        }
        prev2 = prev1;
        prev1 = w;
        w += wlen;
    }
    if (w != for_w || prev1 == UINT32_MAX || prev2 == UINT32_MAX) {
        return 0;
    }
    _PyIRWord w_open = words[prev1];
    _PyIRWord w_call = words[prev2];
    if (_PyIR_HandlerFamily[IR_HANDLER(w_open)] != IR_FAMILY_IterOpen ||
        (int)IR_A(w_open) != iter_slot ||
        (w_open & IR_F_LOCAL_B) != 0 ||
        (int)IR_B(w_open) < nfixed)
    {
        return 0;
    }
    if (_PyIR_HandlerFamily[IR_HANDLER(w_call)] != IR_FAMILY_Call ||
        IR_A(w_call) != IR_B(w_open))
    {
        return 0;
    }
    /* Verify the Call's callee slot comes from builtin `&PyEnum_Type`
     * (either an immutable Const or a GlobalRead.Builtin("enumerate")). */
    int fn_slot = (int)IR_B(w_call);
    if ((w_call & IR_F_LOCAL_B) != 0 || fn_slot < nfixed) {
        return 0;
    }
    uint32_t fn_def_w = UINT32_MAX;
    w = 0;
    while (w < prev2) {
        uint32_t wlen = (uint32_t)_PyIR_WordLength(words[w]);
        if (wlen == 0) {
            return 0;
        }
        int fam = _PyIR_HandlerFamily[IR_HANDLER(words[w])];
        if (fam == IR_FAMILY_Jump || fam == IR_FAMILY_BranchTruth ||
            fam == IR_FAMILY_TestBranch || fam == IR_FAMILY_ForIter ||
            fam == IR_FAMILY_Call || fam == IR_FAMILY_CallKw ||
            fam == IR_FAMILY_CallEx)
        {
            fn_def_w = UINT32_MAX;
        }
        else if ((fam == IR_FAMILY_GlobalRead || fam == IR_FAMILY_Const) &&
                 (int)IR_A(words[w]) == fn_slot)
        {
            fn_def_w = w;
        }
        else if ((int)IR_A(words[w]) == fn_slot) {
            fn_def_w = UINT32_MAX;
        }
        w += wlen;
    }
    if (fn_def_w == UINT32_MAX) {
        return 0;
    }
    _PyIRWord w_fn = words[fn_def_w];
    int fn_fam = _PyIR_HandlerFamily[IR_HANDLER(w_fn)];
    int fn_decl = _PyIR_DeclaredArm(IR_HANDLER(w_fn));
    int unescaped_kind = 0;
    if (fn_fam == IR_FAMILY_Const && fn_decl == ROP_HANDLER_Const_Pool) {
        uint32_t ci = (uint32_t)IR_B(w_fn);
        if (root->co_consts != NULL && PyTuple_Check(root->co_consts) &&
            ci < (uint32_t)PyTuple_GET_SIZE(root->co_consts))
        {
            PyValueBorrow cv = PyTuple_GET_VALUE(root->co_consts, ci);
            if (PyValue_IsObject(cv) &&
                PyValue_AsKnownObjectBorrow(cv) == (PyObject *)&PyEnum_Type)
            {
                unescaped_kind = 1;
            }
        }
    }
    else if (fn_fam == IR_FAMILY_GlobalRead &&
             (fn_decl == ROP_HANDLER_GlobalRead_Builtin ||
              fn_decl == ROP_HANDLER_GlobalRead_Generic))
    {
        uint32_t ni = (uint32_t)IR_B(w_fn);
        if (root->co_names != NULL && PyTuple_Check(root->co_names) &&
            ni < (uint32_t)PyTuple_GET_SIZE(root->co_names))
        {
            PyValueBorrow nv = PyTuple_GET_VALUE(root->co_names, ni);
            PyObject *nm = PyValue_IsObject(nv)
                ? PyValue_AsKnownObjectBorrow(nv) : NULL;
            PyInterpreterState *interp = _PyInterpreterState_GET();
            if (nm != NULL && PyUnicode_Check(nm) &&
                PyUnicode_CompareWithASCIIString(nm, "enumerate") == 0 &&
                interp != NULL && interp->builtins != NULL &&
                PyDict_CheckExact(interp->builtins))
            {
                PyValue bval = PyValue_NULL;
                int rc = PyDict_GetValue(interp->builtins, nv, &bval);
                if (rc > 0 && PyValue_IsObject(PyValue_Borrow(bval)) &&
                    PyValue_AsKnownObjectBorrow(PyValue_Borrow(bval)) ==
                        (PyObject *)&PyEnum_Type)
                {
                    unescaped_kind = 2;
                }
                else if (rc < 0) {
                    PyErr_Clear();
                }
                PyValue_XCLOSE(bval);
            }
        }
    }
    if (unescaped_kind == 0) {
        return 0;
    }
    /* Verify the loop body from for_w to its Jump.Poll backedge has no
     * branches, returns, yields, nested loops, or extra reads of iter_slot.
     * Inlined pure calls are permitted because the loop above already proved
     * the trace IR contains zero runs_python/switches_frame ops, provided
     * the call does not touch iter_slot as dst, callable, or argument. */
    uint32_t cur = for_w + (uint32_t)_PyIR_WordLength(words[for_w]);
    while (cur < exec->nwords) {
        _PyIRWord cw = words[cur];
        uint32_t wlen = (uint32_t)_PyIR_WordLength(cw);
        if (wlen == 0 || cur + wlen > exec->nwords) {
            return 0;
        }
        int fam = _PyIR_HandlerFamily[IR_HANDLER(cw)];
        if (fam == IR_FAMILY_Jump) {
            /* Single backedge Jump.Poll back to for_w ends the loop body. */
            int32_t target = _PyIR_StaticTarget(words, cur);
            return target == (int32_t)for_w ? unescaped_kind : 0;
        }
        if (fam == IR_FAMILY_Call || fam == IR_FAMILY_CallKw ||
            fam == IR_FAMILY_CallEx)
        {
            if ((int)IR_A(cw) == iter_slot || (int)IR_B(cw) == iter_slot) {
                return 0;
            }
            int nops = _PyIR_CallSlotOperands(cw);
            if (nops < 0 ||
                (nops > 0 &&
                 1u + (uint32_t)((nops - 1) / IR_OPERANDS_PER_WORD) >= wlen))
            {
                return 0;
            }
            for (int oi = 0; oi < nops; oi++) {
                if (_PyIR_CallOperand(&words[cur], oi) == iter_slot) {
                    return 0;
                }
            }
            cur += wlen;
            continue;
        }
        if (fam == IR_FAMILY_Return ||
            fam == IR_FAMILY_Yield || fam == IR_FAMILY_YieldFrom ||
            fam == IR_FAMILY_BranchTruth || fam == IR_FAMILY_TestBranch ||
            fam == IR_FAMILY_Raise || fam == IR_FAMILY_ForIter)
        {
            return 0;
        }
        cur += wlen;
    }
    return 0;
}

/* Locate the pre-increment Enumerate.index (`*out_n`) and proven-uncounted
 * List.items value (`*out_item`) belonging to the EnumerateListStep whose
 * obj.StoreField Enumerate.index sits at `k`.  When load_elim/forwarding
 * removed the direct obj.LoadField List.items[idx], also checks forwarded
 * List.items stores, val.IsUncounted(%probe), and as a last resort returns
 * (`*out_seq`, `*out_idx`) so the caller can reload List.items[idx]. */
static int
find_enumerate_step_values(const _PyJitIR *in, uint32_t k,
                           _PyJitRef *out_n, _PyJitRef *out_item,
                           _PyJitRef *out_seq, _PyJitRef *out_idx)
{
    *out_n = _PyJIT_NO_REF;
    *out_item = _PyJIT_NO_REF;
    *out_seq = _PyJIT_NO_REF;
    *out_idx = _PyJIT_NO_REF;
    _PyJitRef m = _PyJitV_obj_StoreField_in(in, &in->ins[k]).value;
    if (m >= k || in->ins[m].op != _PyJIT_OP_arith_Add) {
        return 0;
    }
    _PyJitRef n = _PyJitIR_Operands(in, &in->ins[m])[0];
    if (n >= m) {
        return 0;
    }
    _PyJitRef idx = _PyJIT_NO_REF;
    _PyJitRef listiter = _PyJIT_NO_REF;
    _PyJitRef seq = _PyJIT_NO_REF;
    uint32_t pos_li = UINT32_MAX;
    for (uint32_t j = k; j > 0; j--) {
        uint32_t pos = j - 1;
        const _PyJitIns *ins = &in->ins[pos];
        if (ins->op == _PyJIT_OP_trace_Loop ||
            (ins->op == _PyJIT_OP_obj_StoreField &&
             ins->field == _PyJIT_FIELD_Enumerate_index))
        {
            break;
        }
        if (idx == _PyJIT_NO_REF &&
            ins->op == _PyJIT_OP_obj_StoreField &&
            ins->field == _PyJIT_FIELD_ListIter_index)
        {
            _PyJitRef next_i = _PyJitV_obj_StoreField_in(in, ins).value;
            if (next_i < pos && in->ins[next_i].op == _PyJIT_OP_arith_Add) {
                idx = _PyJitIR_Operands(in, &in->ins[next_i])[0];
                listiter = _PyJitV_obj_StoreField_in(in, ins).obj;
                pos_li = pos;
                /* Locate ListIter.seq (which may be hoisted before trace.Loop)
                 * so List.items matching verifies list identity. */
                for (uint32_t s = pos_li; s > 0; s--) {
                    uint32_t spos = s - 1;
                    const _PyJitIns *sins = &in->ins[spos];
                    if (sins->op == _PyJIT_OP_obj_LoadField &&
                        sins->field == _PyJIT_FIELD_ListIter_seq &&
                        sins->nargs >= 1 &&
                        _PyJitIR_Operands(in, sins)[0] == listiter)
                    {
                        seq = spos;
                        break;
                    }
                }
            }
            continue;
        }
        if (idx == _PyJIT_NO_REF || seq == _PyJIT_NO_REF) {
            continue;
        }
        if (ins->op == _PyJIT_OP_obj_LoadField &&
            ins->field == _PyJIT_FIELD_List_items &&
            ins->nargs == 2 &&
            _PyJitIR_Operands(in, ins)[0] == seq &&
            _PyJitIR_Operands(in, ins)[1] == idx)
        {
            *out_n = n;
            *out_item = pos;
            return 1;
        }
        if (ins->op == _PyJIT_OP_obj_StoreField &&
            ins->field == _PyJIT_FIELD_List_items &&
            ins->nargs == 3 &&
            _PyJitIR_Operands(in, ins)[0] == seq &&
            _PyJitIR_Operands(in, ins)[1] == idx)
        {
            *out_n = n;
            *out_item = _PyJitIR_Operands(in, ins)[2];
            return 1;
        }
    }
    if (seq != _PyJIT_NO_REF && idx != _PyJIT_NO_REF) {
        /* Fallback when load_elim hoisted/folded List.items[idx]: return
         * (seq, idx) so caller can reload List.items[idx] with verified
         * list identity. */
        *out_n = n;
        *out_seq = seq;
        *out_idx = idx;
        return 1;
    }
    return 0;
}

/* Enforce the soundness contract of _PyTraceRule_NoPairRecycling:
 * 1. If an EnumerateListStep's fresh 2-tuple escapes to Python, insert an
 *    obj.PairIdle(en->en_result) == 0 guard at the allocation's pre-effect
 *    snapshot so uniquely-referenced en->en_result exits to ^Refill.
 * 2. If the 2-tuple was dissolved by sink.c or unpacked and closed without
 *    escaping, still keep en->en_result synchronized with (n, item) whenever
 *    en->en_result is uniquely referenced (PairIdle == 1) via a branchless
 *    uncounted pair update so gc.get_referents(it) observes the latest pair
 *    after any loop break or trace exit without clobbering a shared pair
 *    (skipped only when en_obj is proven an unescaped temporary iterator). */
static int
emit_enumerate_result_sync(_PyTracePass *p, uint32_t at, _PyJitRef en_obj,
                           _PyJitRef step_n, _PyJitRef step_item,
                           _PyJitRef step_seq, _PyJitRef step_idx)
{
    if (step_item == _PyJIT_NO_REF) {
        _PyJitNode rel_n = _PyJitB_obj_LoadField(
            step_seq, step_idx, _PyJIT_FIELD_List_items, -1);
        rel_n.ins.rep = _PyJIT_REP_WORD;
        rel_n.ins.own = _PyJIT_OWN_UNCOUNTED;
        step_item = _PyTraceRw_InsertBefore(p, at, &rel_n.ins, rel_n.args);
        if (step_item == _PyJIT_NO_REF) {
            return -1;
        }
    }
    _PyJitNode ld_n = _PyJitB_obj_LoadField(
        en_obj, _PyJIT_NO_REF, _PyJIT_FIELD_Enumerate_result, -1);
    ld_n.ins.rep = _PyJIT_REP_PTR;
    _PyJitRef held = _PyTraceRw_InsertBefore(p, at, &ld_n.ins, ld_n.args);
    _PyJitNode o0_n = _PyJitB_mem_Load64(held, (int64_t)offsetof(PyTupleObject, ob_item));
    o0_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef old0 = _PyTraceRw_InsertBefore(p, at, &o0_n.ins, o0_n.args);
    _PyJitNode o1_n = _PyJitB_mem_Load64(
        held, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)));
    o1_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef old1 = _PyTraceRw_InsertBefore(p, at, &o1_n.ins, o1_n.args);
    _PyJitNode idle_n = _PyJitB_obj_PairIdle(held);
    idle_n.ins.rep = _PyJIT_REP_BOOL;
    _PyJitRef idle = _PyTraceRw_InsertBefore(p, at, &idle_n.ins, idle_n.args);
    _PyJitNode z_n = _PyJitB_core_Const(0);
    z_n.ins.rep = _PyJIT_REP_I64;
    _PyJitRef zero = _PyTraceRw_InsertBefore(p, at, &z_n.ins, z_n.args);
    _PyJitNode mask_n = _PyJitB_arith_Sub(zero, idle);
    mask_n.ins.rep = _PyJIT_REP_I64;
    _PyJitRef sel = _PyTraceRw_InsertBefore(p, at, &mask_n.ins, mask_n.args);
    _PyJitNode idx_n = _PyJitB_val_FromInlineInt(step_n);
    idx_n.ins.rep = _PyJIT_REP_WORD;
    idx_n.ins.own = _PyJIT_OWN_UNCOUNTED;
    _PyJitRef new0 = _PyTraceRw_InsertBefore(p, at, &idx_n.ins, idx_n.args);
    _PyJitNode d0_n = _PyJitB_arith_Xor(old0, new0);
    d0_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef d0 = _PyTraceRw_InsertBefore(p, at, &d0_n.ins, d0_n.args);
    _PyJitNode m0_n = _PyJitB_arith_And(d0, sel);
    m0_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef m0 = _PyTraceRw_InsertBefore(p, at, &m0_n.ins, m0_n.args);
    _PyJitNode w0_n = _PyJitB_arith_Xor(old0, m0);
    w0_n.ins.rep = _PyJIT_REP_WORD;
    w0_n.ins.own = _PyJIT_OWN_UNCOUNTED;
    _PyJitRef w0 = _PyTraceRw_InsertBefore(p, at, &w0_n.ins, w0_n.args);
    _PyJitNode d1_n = _PyJitB_arith_Xor(old1, step_item);
    d1_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef d1 = _PyTraceRw_InsertBefore(p, at, &d1_n.ins, d1_n.args);
    _PyJitNode m1_n = _PyJitB_arith_And(d1, sel);
    m1_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef m1 = _PyTraceRw_InsertBefore(p, at, &m1_n.ins, m1_n.args);
    _PyJitNode w1_n = _PyJitB_arith_Xor(old1, m1);
    w1_n.ins.rep = _PyJIT_REP_WORD;
    w1_n.ins.own = _PyJIT_OWN_UNCOUNTED;
    _PyJitRef w1 = _PyTraceRw_InsertBefore(p, at, &w1_n.ins, w1_n.args);
    _PyJitNode s0_n = _PyJitB_obj_StoreField(
        held, _PyJIT_NO_REF, w0, _PyJIT_FIELD_Tuple_items, 0);
    s0_n.ins.rep = _PyJIT_REP_NONE;
    s0_n.ins.own = _PyJIT_OWN_NONE;
    _PyJitRef s0 = _PyTraceRw_InsertBefore(p, at, &s0_n.ins, s0_n.args);
    _PyJitNode s1_n = _PyJitB_obj_StoreField(
        held, _PyJIT_NO_REF, w1, _PyJIT_FIELD_Tuple_items, 1);
    s1_n.ins.rep = _PyJIT_REP_NONE;
    s1_n.ins.own = _PyJIT_OWN_NONE;
    _PyJitRef s1 = _PyTraceRw_InsertBefore(p, at, &s1_n.ins, s1_n.args);
    /* Reset cached ob_hash = -1 whenever idle == 1 (sel == -1), preserving
     * ob_hash unchanged when idle == 0 (sel == 0).  Use typed Tuple.hash
     * field ops so unrelated field borrows (e.g. UnicodeEntry.value) stay valid. */
    _PyJitNode oh_n = _PyJitB_obj_LoadField(
        held, _PyJIT_NO_REF, _PyJIT_FIELD_Tuple_hash, -1);
    oh_n.ins.rep = _PyJIT_REP_SIZE;
    _PyJitRef old_h = _PyTraceRw_InsertBefore(p, at, &oh_n.ins, oh_n.args);
    _PyJitNode wh_n = _PyJitB_arith_Or(old_h, sel);
    wh_n.ins.rep = _PyJIT_REP_SIZE;
    _PyJitRef new_h = _PyTraceRw_InsertBefore(p, at, &wh_n.ins, wh_n.args);
    _PyJitNode sh_n = _PyJitB_obj_StoreField(
        held, _PyJIT_NO_REF, new_h, _PyJIT_FIELD_Tuple_hash, -1);
    sh_n.ins.rep = _PyJIT_REP_NONE;
    sh_n.ins.own = _PyJIT_OWN_NONE;
    _PyJitRef sh = _PyTraceRw_InsertBefore(p, at, &sh_n.ins, sh_n.args);
    if (held == _PyJIT_NO_REF || old0 == _PyJIT_NO_REF || old1 == _PyJIT_NO_REF ||
        idle == _PyJIT_NO_REF || zero == _PyJIT_NO_REF || sel == _PyJIT_NO_REF ||
        new0 == _PyJIT_NO_REF || d0 == _PyJIT_NO_REF || m0 == _PyJIT_NO_REF ||
        w0 == _PyJIT_NO_REF || d1 == _PyJIT_NO_REF || m1 == _PyJIT_NO_REF ||
        w1 == _PyJIT_NO_REF || s0 == _PyJIT_NO_REF || s1 == _PyJIT_NO_REF ||
        old_h == _PyJIT_NO_REF || new_h == _PyJIT_NO_REF || sh == _PyJIT_NO_REF)
    {
        return -1;
    }
    return 0;
}

static int
guard_escaped_enumerate_pairs(_PyJitIR **ir, unsigned mask,
                              _PyTraceOptStats *stats, char *why, size_t size)
{
    const _PyJitIR *in = *ir;
    if (in->kernel) {
        return 0;
    }
    _PyTracePass p;
    int started = 0;
    int synced_en_result = 0;
    _PyJitRef guarded_unescaped_en = _PyJIT_NO_REF;
    for (uint32_t k = 0; k < in->nins; k++) {
        const _PyJitIns *ins = &in->ins[k];
        if (ins->op != _PyJIT_OP_obj_StoreField ||
            ins->field != _PyJIT_FIELD_Enumerate_index)
        {
            continue;
        }
        uint32_t alloc_k = UINT32_MAX;
        for (uint32_t j = k; j > 0; j--) {
            uint32_t idx = j - 1;
            uint16_t op = in->ins[idx].op;
            if (op == _PyJIT_OP_obj_AllocTuple) {
                alloc_k = idx;
                break;
            }
            if (op == _PyJIT_OP_trace_Loop || op == _PyJIT_OP_core_Guard ||
                (op == _PyJIT_OP_obj_StoreField &&
                 in->ins[idx].field == _PyJIT_FIELD_Enumerate_index))
            {
                break;
            }
        }
        _PyJitRef en_obj = _PyJitV_obj_StoreField_in(in, ins).obj;
        if (alloc_k != UINT32_MAX && enumerate_pair_escapes(in, alloc_k)) {
            uint16_t snap = in->ins[alloc_k].snap;
            if (en_obj >= alloc_k || snap == _PyJIT_NO_SNAP) {
                PyOS_snprintf(why, size,
                              "enumerate pair escapes without pre-effect snapshot");
                return -1;
            }
            if (!started) {
                if (_PyTracePass_Begin(&p, in, mask, stats) < 0) {
                    PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                    return -1;
                }
                started = 1;
            }
            _PyJitNode ld_n = _PyJitB_obj_LoadField(
                en_obj, _PyJIT_NO_REF, _PyJIT_FIELD_Enumerate_result, -1);
            ld_n.ins.rep = _PyJIT_REP_PTR;
            _PyJitRef held = _PyTraceRw_InsertBefore(&p, alloc_k, &ld_n.ins, ld_n.args);
            if (held == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            _PyJitNode idle_n = _PyJitB_obj_PairIdle(held);
            idle_n.ins.rep = _PyJIT_REP_BOOL;
            _PyJitRef idle = _PyTraceRw_InsertBefore(&p, alloc_k, &idle_n.ins, idle_n.args);
            if (idle == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            _PyJitNode z_n = _PyJitB_core_Const(0);
            z_n.ins.rep = _PyJIT_REP_BOOL;
            _PyJitRef zero = _PyTraceRw_InsertBefore(&p, alloc_k, &z_n.ins, z_n.args);
            if (zero == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            _PyJitNode eq_n = _PyJitB_arith_Eq(idle, zero);
            eq_n.ins.rep = _PyJIT_REP_BOOL;
            _PyJitRef not_idle = _PyTraceRw_InsertBefore(&p, alloc_k, &eq_n.ins, eq_n.args);
            if (not_idle == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            _PyJitNode g_n = _PyJitB_core_Guard(not_idle);
            g_n.ins.rep = _PyJIT_REP_NONE;
            g_n.ins.snap = snap;
            if (_PyTraceRw_InsertBefore(&p, alloc_k, &g_n.ins, g_n.args) == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            continue;
        }
        /* Non-escaping or sunk EnumerateListStep pair: skip en->en_result
         * sync only when en_obj is a fresh unescaped temporary iterator
         * created by builtin enumerate. */
        int unesc = enumerate_iter_is_unescaped_temp(in, en_obj, k);
        if (unesc == 1) {
            continue;
        }
        if (unesc == 2) {
            if (guarded_unescaped_en == en_obj) {
                continue;
            }
            /* Emit a one-time pre-loop PairIdle(en_obj) == 1 guard so later
             * monkey-patching of globals/builtins cannot feed an escaped
             * enumerate iterator into the unsynced loop. */
            uint32_t guard_at = UINT32_MAX;
            uint16_t guard_snap = _PyJIT_NO_SNAP;
            for (uint32_t j = en_obj + 1; j < k; j++) {
                if (in->ins[j].op == _PyJIT_OP_trace_Loop) {
                    break;
                }
                if (in->ins[j].op == _PyJIT_OP_core_Guard &&
                    in->ins[j].snap != _PyJIT_NO_SNAP &&
                    in->ins[j].snap < in->nsnaps &&
                    in->snaps[in->ins[j].snap].kind == _PyJIT_SNAP_BEFORE)
                {
                    guard_at = j;
                    guard_snap = in->ins[j].snap;
                    break;
                }
            }
            if (guard_at != UINT32_MAX) {
                if (!started) {
                    if (_PyTracePass_Begin(&p, in, mask, stats) < 0) {
                        PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                        return -1;
                    }
                    started = 1;
                }
                _PyJitNode en_idle_n = _PyJitB_obj_PairIdle(en_obj);
                en_idle_n.ins.rep = _PyJIT_REP_BOOL;
                _PyJitRef en_idle = _PyTraceRw_InsertBefore(
                    &p, guard_at, &en_idle_n.ins, en_idle_n.args);
                _PyJitNode eg_n = _PyJitB_core_Guard(en_idle);
                eg_n.ins.rep = _PyJIT_REP_NONE;
                eg_n.ins.snap = guard_snap;
                _PyJitRef eg = _PyTraceRw_InsertBefore(
                    &p, guard_at, &eg_n.ins, eg_n.args);
                if (en_idle == _PyJIT_NO_REF || eg == _PyJIT_NO_REF) {
                    PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                    return -1;
                }
                guarded_unescaped_en = en_obj;
                continue;
            }
        }
        _PyJitRef step_n = _PyJIT_NO_REF;
        _PyJitRef step_item = _PyJIT_NO_REF;
        _PyJitRef step_seq = _PyJIT_NO_REF;
        _PyJitRef step_idx = _PyJIT_NO_REF;
        if (en_obj >= k ||
            !find_enumerate_step_values(in, k, &step_n, &step_item,
                                        &step_seq, &step_idx))
        {
            PyOS_snprintf(why, size,
                          "enumerate_pair_guard: cannot locate enumerate step item");
            return -1;
        }
        if (!started) {
            if (_PyTracePass_Begin(&p, in, mask, stats) < 0) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            started = 1;
        }
        if (emit_enumerate_result_sync(&p, k + 1, en_obj, step_n, step_item,
                                       step_seq, step_idx) < 0)
        {
            PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
            return -1;
        }
        synced_en_result = 1;
    }
    if (!started) {
        return 0;
    }
    _PyJitIR *out = _PyTraceRw_Commit(&p);
    if (out == NULL) {
        PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
        return -1;
    }
    if (synced_en_result && out->nelided > 0) {
        uint32_t dst = 0;
        for (uint32_t i = 0; i < out->nelided; i++) {
            if (is_no_pair_recycling_cond(out, out->elided[i].cond)) {
                continue;
            }
            out->elided[dst++] = out->elided[i];
        }
        out->nelided = dst;
    }
    *ir = out;
    return 0;
}

int
_PyTracePasses_Run(_PyJitIR **ir, unsigned mask, _PyTraceOptStats *stats, FILE *dump,
                   char *why, size_t size)
{
    trace_validate_pass_registry_once();
    why[0] = '\0';
    dump_after(dump, "emission", *ir, 0, (*ir)->nins, 0, stats->emit_work);
    if (verify_after("emission", *ir, why, size) < 0) {
        return -1;
    }
    for (int i = 0; i < _PyTrace_NPasses; i++) {
        const _PyTracePassInfo *info = &_PyTrace_Passes[i];
        if (_PyJitPassMeta_IsRules(&info->meta)) {
            continue;
        }
        if (_PyJitPassMeta_Enabled(&info->meta, mask)) {
            uint32_t prev_nins = (*ir)->nins;
            int edited = 0;
            if (run_pass(info, ir, mask, stats, &edited, why, size) < 0) {
                return -1;
            }
            if (info->run == pass_verify) {
                continue;
            }
            dump_after(dump, info->meta.name, *ir, 1, prev_nins, edited, stats->work[i]);
            if (verify_after(info->meta.name, *ir, why, size) < 0) {
                return -1;
            }
        }
        if (info->meta.bit == _PyTRACE_PASS_SINK) {
            if (guard_escaped_enumerate_pairs(ir, mask, stats, why, size) < 0) {
                return -1;
            }
            if (verify_after("enumerate_pair_guard", *ir, why, size) < 0) {
                return -1;
            }
        }
    }
    return 0;
}

int
_PyTracePasses_RunOne(_PyJitIR **ir, const char *name, _PyTraceOptStats *stats)
{
    trace_validate_pass_registry_once();
    char why[256];
    for (int i = 0; i < _PyTrace_NPasses; i++) {
        const _PyTracePassInfo *info = &_PyTrace_Passes[i];
        if (!_PyJitPassMeta_IsRules(&info->meta) &&
            strcmp(info->meta.name, name) == 0) {
            why[0] = '\0';
            return run_pass(info, ir, _PyTRACE_PASS_ALL, stats, NULL, why, sizeof(why));
        }
    }
    return -1;
}

#endif  /* _PY_JIT_SUPPORTED */
