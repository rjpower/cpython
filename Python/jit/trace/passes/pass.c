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
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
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

/* Enforce the soundness contract of _PyTraceRule_NoPairRecycling: bypassing
 * en->en_result recycling in obj.EnumerateListStep is observationally sound
 * only when the fresh 2-tuple never escapes to Python (either dissolved by
 * sink.c or unpacked and closed without exposing it in any live snapshot
 * home).  For any escaping obj.AllocTuple belonging to an EnumerateListStep
 * (paired with its following obj.StoreField Enumerate.index), insert an
 * obj.PairIdle(en->en_result) == 0 guard at the allocation's pre-effect
 * snapshot so uniquely-referenced en->en_result exits to ^Refill. */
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
        if (alloc_k == UINT32_MAX || !enumerate_pair_escapes(in, alloc_k)) {
            continue;
        }
        _PyJitRef en_obj = _PyJitV_obj_StoreField_in(in, ins).obj;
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
    }
    if (!started) {
        return 0;
    }
    _PyJitIR *out = _PyTraceRw_Commit(&p);
    if (out == NULL) {
        PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
        return -1;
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
