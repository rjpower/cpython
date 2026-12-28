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
#define PYJIT_ALLOW_TRACE_PASS_IMPL 1
#include "pass_impl.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

typedef enum {
    TRACE_STAGE_EMIT_RULES = 0, /* emit-time FOLD/CSE/mem/vframe rule groups */
    TRACE_STAGE_WHOLE_OPT  = 1, /* whole-trace optimization passes */
    TRACE_STAGE_FINALIZE   = 2, /* mandatory compact + verify */
} TracePassStage;

/* ---- Opaque _PyTracePass accessors & lazy analyses ---- */

const _PyJitIR *
_PyTracePass_IR(const _PyTracePass *p)
{
    return p->ir;
}

JitInsSpan
_PyTracePass_Span(const _PyTracePass *p)
{
    return p->span;
}

uint32_t
_PyTracePass_NIns(const _PyTracePass *p)
{
    return p->n;
}

uint32_t
_PyTracePass_Loop(const _PyTracePass *p)
{
    return p->loop;
}

unsigned
_PyTracePass_Mask(const _PyTracePass *p)
{
    return p->mask;
}

_PyTraceOptStats *
_PyTracePass_Stats(_PyTracePass *p)
{
    return p->stats;
}

JitRewriter *
_PyTracePass_Rw(_PyTracePass *p)
{
    return p->rw;
}

const JitRewriter *
_PyTracePass_RwConst(const _PyTracePass *p)
{
    return p->rw;
}

int
_PyTracePass_HasAnalysis(const _PyTracePass *p, unsigned bit)
{
    return (p->built & bit) != 0;
}

static int
trace_pass_begin(_PyTracePass *p, _PyJitIR *ir, unsigned mask,
                 _PyTraceOptStats *stats)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    uint32_t n = sp.n;
    memset(p, 0, sizeof(*p));
    p->ir = ir;
    p->ir_epoch = _PyJitIR_Epoch(ir);
    p->span = sp;
    p->n = n;
    p->loop = UINT32_MAX;
    p->mask = mask;
    p->stats = stats;
    JitRwHost host = {
        .zone = _PyJitIR_Zone(ir),
        .inplace = 0,
        .copy_snaps = 0,
        .track_work = 1,
        .track_members = 1,
        .target_ir = &p->out_ir,
    };
    p->rw = _PyJitRw_Begin(ir, JIT_RW_EDIT, &host);
    if (p->rw == NULL) {
        return -1;
    }
    for (uint32_t k = 0; k < n; k++) {
        if (sp.ins[k].op == _PyJIT_OP_trace_Loop) {
            p->loop = k;
        }
    }
    return 0;
}

const _PyTraceRoots *
_PyTracePass_Roots(_PyTracePass *p)
{
    assert(_PyJitIR_Epoch(p->ir) == p->ir_epoch);
    if (!(p->built & _PyTRACE_AN_ROOTS)) {
        if (_PyTraceRoots_Build(&p->roots, p->ir) < 0) {
            return NULL;
        }
        p->roots_epoch = p->ir_epoch;
        p->built |= _PyTRACE_AN_ROOTS;
    }
    assert(p->roots_epoch == _PyJitIR_Epoch(p->ir));
    return &p->roots;
}

const _PyJitFacts *
_PyTracePass_Facts(_PyTracePass *p)
{
    assert(_PyJitIR_Epoch(p->ir) == p->ir_epoch);
    if (!(p->built & _PyTRACE_AN_FACTS)) {
        p->facts = _PyJitFacts_BuildNew(p->ir);
        if (p->facts == NULL) {
            return NULL;
        }
        p->facts_epoch = p->ir_epoch;
        p->built |= _PyTRACE_AN_FACTS;
    }
    assert(p->facts_epoch == _PyJitIR_Epoch(p->ir));
    return p->facts;
}

const _PyTraceWrites *
_PyTracePass_Writes(_PyTracePass *p)
{
    assert(_PyJitIR_Epoch(p->ir) == p->ir_epoch);
    if (!(p->built & _PyTRACE_AN_WRITES)) {
        const _PyTraceRoots *roots = _PyTracePass_Roots(p);
        if (roots == NULL || _PyTraceWrites_Build(&p->writes, p->ir, roots, 0) < 0) {
            return NULL;
        }
        p->writes_epoch = p->ir_epoch;
        p->built |= _PyTRACE_AN_WRITES;
    }
    assert(p->writes_epoch == _PyJitIR_Epoch(p->ir));
    return &p->writes;
}

const _PyTraceDefUse *
_PyTracePass_DefUse(_PyTracePass *p)
{
    assert(_PyJitIR_Epoch(p->ir) == p->ir_epoch);
    if (!(p->built & _PyTRACE_AN_USES)) {
        if (_PyTraceDefUse_Build(&p->uses, p->ir) < 0) {
            return NULL;
        }
        p->uses_epoch = p->ir_epoch;
        p->built |= _PyTRACE_AN_USES;
    }
    assert(p->uses_epoch == _PyJitIR_Epoch(p->ir));
    return &p->uses;
}

void
_PyTracePass_UsesOf(_PyTracePass *p, _PyTraceUsesOf *it, _PyJitRef v)
{
    assert((p->built & _PyTRACE_AN_USES) != 0);
    assert(p->uses_epoch == _PyJitIR_Epoch(p->ir));
    it->p = p;
    it->v = _PyJitRw_MemberHead(p->rw, v);
    it->i = it->end = 0;
    if (it->v != _PyJIT_NO_REF) {
        it->i = p->uses.start[it->v];
        it->end = p->uses.start[it->v + 1];
    }
}

int
_PyTracePass_NextUse(_PyTraceUsesOf *it, _PyTraceUseOf *u)
{
    const _PyTracePass *p = it->p;
    for (;;) {
        if (it->v == _PyJIT_NO_REF) {
            return 0;
        }
        while (it->i < it->end) {
            _PyTrace_Work.queries++;
            *u = p->uses.uses[it->i++];
            if (!_PyJitRw_IsErased(p->rw, u->ins)) {
                return 1;
            }
        }
        it->v = _PyJitRw_MemberNext(p->rw, it->v);
        if (it->v != _PyJIT_NO_REF) {
            it->i = p->uses.start[it->v];
            it->end = p->uses.start[it->v + 1];
        }
    }
}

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
    if (trace_pass_begin(&p, *ir, mask, stats) < 0) {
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
     * meta.optional_requires, match the immutable input IR epoch, and cached
     * _PyTracePass_Writes() must always use skip_home_keepers = 0 (never mixed
     * with RC's skip_home_keepers = 1). */
    assert(_PyJitIR_Epoch(p.ir) == p.ir_epoch);
    assert((p.built & ~(unsigned)_PyJitPassMeta_AllConsumed(&info->meta)) == 0);
    assert(!(p.built & _PyTRACE_AN_ROOTS) || p.roots_epoch == p.ir_epoch);
    assert(!(p.built & _PyTRACE_AN_FACTS) || p.facts_epoch == p.ir_epoch);
    assert(!(p.built & _PyTRACE_AN_USES) || p.uses_epoch == p.ir_epoch);
    assert(!(p.built & _PyTRACE_AN_WRITES) ||
           (p.writes_epoch == p.ir_epoch && p.writes.skip_home_keepers == 0));
    unsigned tr_changes = _PyJitRw_HasEdits(p.rw) ? JIT_CHANGE_INSNS : JIT_CHANGE_NONE;
    _PyJitPass_CheckPreservation(&info->meta, tr_changes,
                                 (uint16_t)p.built,
                                 tr_changes ? 0u : (uint16_t)p.built);
#endif
    int has_edits = _PyJitRw_HasEdits(p.rw);
    if (edited != NULL) {
        *edited = has_edits;
    }
    /* A pass that built a full replacement IR or queued rewrites, and the
     * mandatory compaction pass, commit through the unified JitRewriter. */
    if (has_edits || info->run == NULL) {
        JitChange ch = _PyJitRw_Commit(p.rw);
        if ((ch & JIT_CHANGE_ERROR) != 0 || p.out_ir == NULL) {
            PyOS_snprintf(why, size, "%s: out of memory", info->meta.name);
            return -1;
        }
        *ir = p.out_ir;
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
                     name, (unsigned)prev_nins, (unsigned)_PyJitIR_NIns(ir), edited,
                     (unsigned)_PyJitIR_NSnaps(ir), (unsigned)work);
    }
    else {
        ok = fprintf(dump, "=== after %s: nins %u (snapshots=%u, work=%u) ===\n",
                     name, (unsigned)_PyJitIR_NIns(ir), (unsigned)_PyJitIR_NSnaps(ir), (unsigned)work);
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
    JitInsSpan sp = _PyJitIR_Span(in);
    _PyJitRef asobjs[8];
    _PyJitRef addrs[8];
    int nasobjs = 0, naddrs = 0;
    int closed = 0;

    for (uint32_t j = 0; j < alloc_k; j++) {
        const _PyJitIns *ins = &sp.ins[j];
        if (ins->op != _PyJIT_OP_core_Phi) {
            continue;
        }
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
        for (int a = 0; a < ins->nargs; a++) {
            if (args[a] == alloc_k) {
                return 1;
            }
        }
    }
    for (uint32_t j = alloc_k + 1; j < sp.n; j++) {
        const _PyJitIns *ins = &sp.ins[j];
        const _PyJitRef *args = _PyJitSpan_Operands(sp, ins);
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
    uint32_t nsnaps = _PyJitIR_NSnaps(in);
    for (uint32_t j = 0; j < sp.n; j++) {
        uint16_t sid = sp.ins[j].snap;
        if (sid == _PyJIT_NO_SNAP || sid >= nsnaps) {
            continue;
        }
        const _PyJitSnap *s = _PyJitIR_Snap(in, sid);
        const _PyJitHome *sh = _PyJitIR_SnapHomes(in, sid);
        for (uint32_t h = 0; h < s->nhomes; h++) {
            if (sh[h].value == alloc_k) {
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
    JitInsSpan sp = _PyJitIR_Span(ir);
    if (cond >= sp.n || sp.ins[cond].op != _PyJIT_OP_arith_And) {
        return 0;
    }
    const _PyJitRef *a = _PyJitSpan_Operands(sp, &sp.ins[cond]);
    for (int side = 0; side < 2; side++) {
        _PyJitRef u = a[side];
        if (u >= sp.n || sp.ins[u].op != _PyJIT_OP_val_IsUncounted) {
            return 0;
        }
        _PyJitRef nonnull = _PyJitSpan_Operands(sp, &sp.ins[u])[0];
        if (nonnull >= sp.n || sp.ins[nonnull].op != _PyJIT_OP_arith_Or) {
            return 0;
        }
        _PyJitRef ld = _PyJitSpan_Operands(sp, &sp.ins[nonnull])[0];
        if (ld >= sp.n || sp.ins[ld].op != _PyJIT_OP_mem_Load64) {
            return 0;
        }
        _PyJitRef held = _PyJitSpan_Operands(sp, &sp.ins[ld])[0];
        if (held >= sp.n ||
            sp.ins[held].op != _PyJIT_OP_obj_LoadField ||
            sp.ins[held].field != _PyJIT_FIELD_Enumerate_result)
        {
            return 0;
        }
    }
    return 1;
}

static int
keep_non_pair_recycling_elided(const _PyJitIR *ir, const _PyTraceElided *e,
                               void *ctx)
{
    (void)ctx;
    return !is_no_pair_recycling_cond(ir, e->cond);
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
                                 uint32_t step_k, int *out_iter_slot)
{
    JitInsSpan sp = _PyJitIR_Span(in);
    if (!_PyJitIR_IsPeeled(in) ||
        _PyJitIR_NCodes(in) == 0 || _PyJitIR_CodeAt(in, 0) == NULL ||
        en_obj >= sp.n)
    {
        return 0;
    }
    PyCodeObject *root = (PyCodeObject *)_PyJitIR_CodeAt(in, 0);
    if (root->_co_exec == NULL || root->_co_ir == NULL ||
        root->co_exceptiontable == NULL ||
        PyBytes_GET_SIZE(root->co_exceptiontable) != 0)
    {
        return 0;
    }
    if (sp.ins[en_obj].op != _PyJIT_OP_val_AsObject) {
        return 0;
    }
    _PyJitRef slot_load = _PyJitSpan_Operands(sp, &sp.ins[en_obj])[0];
    if (slot_load >= sp.n ||
        sp.ins[slot_load].op != _PyJIT_OP_frame_LoadSlot)
    {
        return 0;
    }
    _PyJitRef fr = _PyJitSpan_Operands(sp, &sp.ins[slot_load])[0];
    if (fr >= sp.n || sp.ins[fr].op != _PyJIT_OP_core_Frame) {
        return 0;
    }
    int iter_slot = (int)sp.ins[slot_load].imm;
    int nfixed = _PyCode_IRFixed(root);
    if (iter_slot < nfixed) {
        return 0;
    }
    for (uint32_t j = 0; j < sp.n; j++) {
        uint16_t op = sp.ins[j].op;
        uint16_t eff = _PyJit_Ops[op].effects;
        if ((eff & (_PyJIT_EFFECT_runs_python | _PyJIT_EFFECT_switches_frame)) != 0) {
            return 0;
        }
        /* Reject container/list mutations so cold-exit restoration of
         * en->en_result from (en_index - 1, list[it_index - 1]) is exact. */
        if ((_PyJit_Ops[op].writes_heap & _PyJIT_HEAP_CONTAINERS) != 0 ||
            (op == _PyJIT_OP_obj_StoreField &&
             (sp.ins[j].field == _PyJIT_FIELD_List_items ||
              sp.ins[j].field == _PyJIT_FIELD_List_size)))
        {
            return 0;
        }
    }
    /* Find the ForIter word in root from the nearest preceding guard snapshot. */
    uint32_t for_w = UINT32_MAX;
    uint32_t nsnaps = _PyJitIR_NSnaps(in);
    for (uint32_t j = step_k; j > 0; j--) {
        uint16_t sid = sp.ins[j - 1].snap;
        if (sid != _PyJIT_NO_SNAP && sid < nsnaps) {
            for_w = _PyJitIR_Snap(in, sid)->word;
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
        uint32_t ci = (uint32_t)IR_BC(w_fn);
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
                PyDictKeysObject *bk = FT_ATOMIC_LOAD_PTR_ACQUIRE(
                    ((PyDictObject *)interp->builtins)->ma_keys);
                if (bk != NULL && DK_IS_UNICODE(bk)) {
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
            if (target == (int32_t)for_w) {
                if (out_iter_slot != NULL) {
                    *out_iter_slot = iter_slot;
                }
                return unescaped_kind;
            }
            return 0;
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
    JitInsSpan sp = _PyJitIR_Span(in);
    *out_n = _PyJIT_NO_REF;
    *out_item = _PyJIT_NO_REF;
    *out_seq = _PyJIT_NO_REF;
    *out_idx = _PyJIT_NO_REF;
    _PyJitRef m = _PyJitV_obj_StoreField_sp(sp, k).value;
    if (m >= k || sp.ins[m].op != _PyJIT_OP_arith_Add) {
        return 0;
    }
    _PyJitRef n = _PyJitSpan_Operands(sp, &sp.ins[m])[0];
    if (n >= m) {
        return 0;
    }
    _PyJitRef idx = _PyJIT_NO_REF;
    _PyJitRef listiter = _PyJIT_NO_REF;
    _PyJitRef seq = _PyJIT_NO_REF;
    uint32_t pos_li = UINT32_MAX;
    for (uint32_t j = k; j > 0; j--) {
        uint32_t pos = j - 1;
        const _PyJitIns *ins = &sp.ins[pos];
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
            _PyJitRef next_i = _PyJitV_obj_StoreField_sp(sp, pos).value;
            if (next_i < pos && sp.ins[next_i].op == _PyJIT_OP_arith_Add) {
                idx = _PyJitSpan_Operands(sp, &sp.ins[next_i])[0];
                listiter = _PyJitV_obj_StoreField_sp(sp, pos).obj;
                pos_li = pos;
                /* Locate ListIter.seq (which may be hoisted before trace.Loop)
                 * so List.items matching verifies list identity. */
                for (uint32_t s = pos_li; s > 0; s--) {
                    uint32_t spos = s - 1;
                    const _PyJitIns *sins = &sp.ins[spos];
                    if (sins->op == _PyJIT_OP_obj_LoadField &&
                        sins->field == _PyJIT_FIELD_ListIter_seq &&
                        sins->nargs >= 1 &&
                        _PyJitSpan_Operands(sp, sins)[0] == listiter)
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
            _PyJitSpan_Operands(sp, ins)[0] == seq &&
            _PyJitSpan_Operands(sp, ins)[1] == idx)
        {
            *out_n = n;
            *out_item = pos;
            return 1;
        }
        if (ins->op == _PyJIT_OP_obj_StoreField &&
            ins->field == _PyJIT_FIELD_List_items &&
            ins->nargs == 3 &&
            _PyJitSpan_Operands(sp, ins)[0] == seq &&
            _PyJitSpan_Operands(sp, ins)[1] == idx)
        {
            *out_n = n;
            *out_item = _PyJitSpan_Operands(sp, ins)[2];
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
    JitRewriter *rw = p->rw;
    if (step_item == _PyJIT_NO_REF) {
        _PyJitNode rel_n = _PyJitB_obj_LoadField(
            step_seq, step_idx, _PyJIT_FIELD_List_items, -1);
        rel_n.ins.rep = _PyJIT_REP_WORD;
        rel_n.ins.own = _PyJIT_OWN_UNCOUNTED;
        step_item = _PyJitRw_InsertBefore(rw, at, &rel_n.ins, rel_n.args);
        if (step_item == _PyJIT_NO_REF) {
            return -1;
        }
    }
    _PyJitNode ld_n = _PyJitB_obj_LoadField(
        en_obj, _PyJIT_NO_REF, _PyJIT_FIELD_Enumerate_result, -1);
    ld_n.ins.rep = _PyJIT_REP_PTR;
    _PyJitRef held = _PyJitRw_InsertBefore(rw, at, &ld_n.ins, ld_n.args);
    _PyJitNode o0_n = _PyJitB_mem_Load64(held, (int64_t)offsetof(PyTupleObject, ob_item));
    o0_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef old0 = _PyJitRw_InsertBefore(rw, at, &o0_n.ins, o0_n.args);
    _PyJitNode o1_n = _PyJitB_mem_Load64(
        held, (int64_t)(offsetof(PyTupleObject, ob_item) + sizeof(PyValue)));
    o1_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef old1 = _PyJitRw_InsertBefore(rw, at, &o1_n.ins, o1_n.args);
    _PyJitNode idle_n = _PyJitB_obj_PairIdle(held);
    idle_n.ins.rep = _PyJIT_REP_BOOL;
    _PyJitRef idle = _PyJitRw_InsertBefore(rw, at, &idle_n.ins, idle_n.args);
    _PyJitNode z_n = _PyJitB_core_Const(0);
    z_n.ins.rep = _PyJIT_REP_I64;
    _PyJitRef zero = _PyJitRw_InsertBefore(rw, at, &z_n.ins, z_n.args);
    _PyJitNode mask_n = _PyJitB_arith_Sub(zero, idle);
    mask_n.ins.rep = _PyJIT_REP_I64;
    _PyJitRef sel = _PyJitRw_InsertBefore(rw, at, &mask_n.ins, mask_n.args);
    _PyJitNode idx_n = _PyJitB_val_FromInlineInt(step_n);
    idx_n.ins.rep = _PyJIT_REP_WORD;
    idx_n.ins.own = _PyJIT_OWN_UNCOUNTED;
    _PyJitRef new0 = _PyJitRw_InsertBefore(rw, at, &idx_n.ins, idx_n.args);
    _PyJitNode d0_n = _PyJitB_arith_Xor(old0, new0);
    d0_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef d0 = _PyJitRw_InsertBefore(rw, at, &d0_n.ins, d0_n.args);
    _PyJitNode m0_n = _PyJitB_arith_And(d0, sel);
    m0_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef m0 = _PyJitRw_InsertBefore(rw, at, &m0_n.ins, m0_n.args);
    _PyJitNode w0_n = _PyJitB_arith_Xor(old0, m0);
    w0_n.ins.rep = _PyJIT_REP_WORD;
    w0_n.ins.own = _PyJIT_OWN_UNCOUNTED;
    _PyJitRef w0 = _PyJitRw_InsertBefore(rw, at, &w0_n.ins, w0_n.args);
    _PyJitNode d1_n = _PyJitB_arith_Xor(old1, step_item);
    d1_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef d1 = _PyJitRw_InsertBefore(rw, at, &d1_n.ins, d1_n.args);
    _PyJitNode m1_n = _PyJitB_arith_And(d1, sel);
    m1_n.ins.rep = _PyJIT_REP_WORD;
    _PyJitRef m1 = _PyJitRw_InsertBefore(rw, at, &m1_n.ins, m1_n.args);
    _PyJitNode w1_n = _PyJitB_arith_Xor(old1, m1);
    w1_n.ins.rep = _PyJIT_REP_WORD;
    w1_n.ins.own = _PyJIT_OWN_UNCOUNTED;
    _PyJitRef w1 = _PyJitRw_InsertBefore(rw, at, &w1_n.ins, w1_n.args);
    _PyJitNode s0_n = _PyJitB_obj_StoreField(
        held, _PyJIT_NO_REF, w0, _PyJIT_FIELD_Tuple_items, 0);
    s0_n.ins.rep = _PyJIT_REP_NONE;
    s0_n.ins.own = _PyJIT_OWN_NONE;
    _PyJitRef s0 = _PyJitRw_InsertBefore(rw, at, &s0_n.ins, s0_n.args);
    _PyJitNode s1_n = _PyJitB_obj_StoreField(
        held, _PyJIT_NO_REF, w1, _PyJIT_FIELD_Tuple_items, 1);
    s1_n.ins.rep = _PyJIT_REP_NONE;
    s1_n.ins.own = _PyJIT_OWN_NONE;
    _PyJitRef s1 = _PyJitRw_InsertBefore(rw, at, &s1_n.ins, s1_n.args);
    /* Reset cached ob_hash = -1 whenever idle == 1 (sel == -1), preserving
     * ob_hash unchanged when idle == 0 (sel == 0).  Use typed Tuple.hash
     * field ops so unrelated field borrows (e.g. UnicodeEntry.value) stay valid. */
    _PyJitNode oh_n = _PyJitB_obj_LoadField(
        held, _PyJIT_NO_REF, _PyJIT_FIELD_Tuple_hash, -1);
    oh_n.ins.rep = _PyJIT_REP_SIZE;
    _PyJitRef old_h = _PyJitRw_InsertBefore(rw, at, &oh_n.ins, oh_n.args);
    _PyJitNode wh_n = _PyJitB_arith_Or(old_h, sel);
    wh_n.ins.rep = _PyJIT_REP_SIZE;
    _PyJitRef new_h = _PyJitRw_InsertBefore(rw, at, &wh_n.ins, wh_n.args);
    _PyJitNode sh_n = _PyJitB_obj_StoreField(
        held, _PyJIT_NO_REF, new_h, _PyJIT_FIELD_Tuple_hash, -1);
    sh_n.ins.rep = _PyJIT_REP_NONE;
    sh_n.ins.own = _PyJIT_OWN_NONE;
    _PyJitRef sh = _PyJitRw_InsertBefore(rw, at, &sh_n.ins, sh_n.args);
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
    _PyJitIR *in = *ir;
    if (_PyJitIR_IsKernel(in)) {
        return 0;
    }
    JitInsSpan sp = _PyJitIR_Span(in);
    uint32_t nsnaps = _PyJitIR_NSnaps(in);
    _PyTracePass p;
    int started = 0;
    int synced_en_result = 0;
    int enum_sync_slot = _PyJitIR_EnumSyncSlot(in);
    _PyJitRef guarded_unescaped_en = _PyJIT_NO_REF;
    for (uint32_t k = 0; k < sp.n; k++) {
        const _PyJitIns *ins = &sp.ins[k];
        if (ins->op != _PyJIT_OP_obj_StoreField ||
            ins->field != _PyJIT_FIELD_Enumerate_index)
        {
            continue;
        }
        uint32_t alloc_k = UINT32_MAX;
        for (uint32_t j = k; j > 0; j--) {
            uint32_t idx = j - 1;
            uint16_t op = sp.ins[idx].op;
            if (op == _PyJIT_OP_obj_AllocTuple) {
                alloc_k = idx;
                break;
            }
            if (op == _PyJIT_OP_trace_Loop || op == _PyJIT_OP_core_Guard ||
                (op == _PyJIT_OP_obj_StoreField &&
                 sp.ins[idx].field == _PyJIT_FIELD_Enumerate_index))
            {
                break;
            }
        }
        _PyJitRef en_obj = _PyJitV_obj_StoreField_sp(sp, k).obj;
        if (alloc_k != UINT32_MAX && enumerate_pair_escapes(in, alloc_k)) {
            uint16_t snap = sp.ins[alloc_k].snap;
            if (en_obj >= alloc_k || snap == _PyJIT_NO_SNAP) {
                PyOS_snprintf(why, size,
                              "enumerate pair escapes without pre-effect snapshot");
                return -1;
            }
            if (!started) {
                if (trace_pass_begin(&p, in, mask, stats) < 0) {
                    PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                    return -1;
                }
                started = 1;
            }
            _PyJitNode ld_n = _PyJitB_obj_LoadField(
                en_obj, _PyJIT_NO_REF, _PyJIT_FIELD_Enumerate_result, -1);
            ld_n.ins.rep = _PyJIT_REP_PTR;
            _PyJitRef held = _PyJitRw_InsertBefore(p.rw, alloc_k, &ld_n.ins, ld_n.args);
            if (held == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            _PyJitNode idle_n = _PyJitB_obj_PairIdle(held);
            idle_n.ins.rep = _PyJIT_REP_BOOL;
            _PyJitRef idle = _PyJitRw_InsertBefore(p.rw, alloc_k, &idle_n.ins, idle_n.args);
            if (idle == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            _PyJitNode z_n = _PyJitB_core_Const(0);
            z_n.ins.rep = _PyJIT_REP_BOOL;
            _PyJitRef zero = _PyJitRw_InsertBefore(p.rw, alloc_k, &z_n.ins, z_n.args);
            if (zero == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            _PyJitNode eq_n = _PyJitB_arith_Eq(idle, zero);
            eq_n.ins.rep = _PyJIT_REP_BOOL;
            _PyJitRef not_idle = _PyJitRw_InsertBefore(p.rw, alloc_k, &eq_n.ins, eq_n.args);
            if (not_idle == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            _PyJitNode g_n = _PyJitB_core_Guard(not_idle);
            g_n.ins.rep = _PyJIT_REP_NONE;
            g_n.ins.snap = snap;
            if (_PyJitRw_InsertBefore(p.rw, alloc_k, &g_n.ins, g_n.args) == _PyJIT_NO_REF) {
                PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                return -1;
            }
            continue;
        }
        /* Non-escaping or sunk EnumerateListStep pair: defer en->en_result
         * sync to cold trace exits (_PyTrace_Exit) only when en_obj is a
         * fresh unescaped temporary iterator created by builtin enumerate
         * over a list that the trace never mutates. */
        int iter_slot = -1;
        int unesc = enumerate_iter_is_unescaped_temp(in, en_obj, k, &iter_slot);
        if (unesc != 0 && enum_sync_slot >= 0 && enum_sync_slot != iter_slot) {
            unesc = 0;
        }
        if (unesc == 1) {
            enum_sync_slot = iter_slot;
            continue;
        }
        if (unesc == 2) {
            if (guarded_unescaped_en == en_obj) {
                enum_sync_slot = iter_slot;
                continue;
            }
            /* Emit a one-time pre-loop PairIdle(en_obj) == 1 guard so later
             * monkey-patching of globals/builtins cannot feed an escaped
             * enumerate iterator into the unsynced loop. */
            uint32_t guard_at = UINT32_MAX;
            uint16_t guard_snap = _PyJIT_NO_SNAP;
            for (uint32_t j = en_obj + 1; j < k; j++) {
                if (sp.ins[j].op == _PyJIT_OP_trace_Loop) {
                    break;
                }
                if (sp.ins[j].op == _PyJIT_OP_core_Guard &&
                    sp.ins[j].snap != _PyJIT_NO_SNAP &&
                    sp.ins[j].snap < nsnaps &&
                    _PyJitIR_Snap(in, sp.ins[j].snap)->kind == _PyJIT_SNAP_BEFORE)
                {
                    guard_at = j;
                    guard_snap = sp.ins[j].snap;
                    break;
                }
            }
            if (guard_at != UINT32_MAX) {
                if (!started) {
                    if (trace_pass_begin(&p, in, mask, stats) < 0) {
                        PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                        return -1;
                    }
                    started = 1;
                }
                _PyJitNode en_idle_n = _PyJitB_obj_PairIdle(en_obj);
                en_idle_n.ins.rep = _PyJIT_REP_BOOL;
                _PyJitRef en_idle = _PyJitRw_InsertBefore(
                    p.rw, guard_at, &en_idle_n.ins, en_idle_n.args);
                _PyJitNode eg_n = _PyJitB_core_Guard(en_idle);
                eg_n.ins.rep = _PyJIT_REP_NONE;
                eg_n.ins.snap = guard_snap;
                _PyJitRef eg = _PyJitRw_InsertBefore(
                    p.rw, guard_at, &eg_n.ins, eg_n.args);
                if (en_idle == _PyJIT_NO_REF || eg == _PyJIT_NO_REF) {
                    PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
                    return -1;
                }
                guarded_unescaped_en = en_obj;
                enum_sync_slot = iter_slot;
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
            if (trace_pass_begin(&p, in, mask, stats) < 0) {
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
        if (enum_sync_slot >= 0) {
            _PyJitIR_SetEnumSyncSlot(in, enum_sync_slot);
        }
        return 0;
    }
    JitChange ch = _PyJitRw_Commit(p.rw);
    if ((ch & JIT_CHANGE_ERROR) != 0 || p.out_ir == NULL) {
        PyOS_snprintf(why, size, "enumerate_pair_guard: out of memory");
        return -1;
    }
    _PyJitIR *out = p.out_ir;
    if (enum_sync_slot >= 0) {
        _PyJitIR_SetEnumSyncSlot(out, enum_sync_slot);
    }
    if (synced_en_result) {
        _PyJitIR_FilterElided(out, keep_non_pair_recycling_elided, NULL);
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
    dump_after(dump, "emission", *ir, 0, _PyJitIR_NIns(*ir), 0, stats->emit_work);
    if (verify_after("emission", *ir, why, size) < 0) {
        return -1;
    }
    for (int i = 0; i < _PyTrace_NPasses; i++) {
        const _PyTracePassInfo *info = &_PyTrace_Passes[i];
        if (_PyJitPassMeta_IsRules(&info->meta)) {
            continue;
        }
        if (_PyJitPassMeta_Enabled(&info->meta, mask)) {
            uint32_t prev_nins = _PyJitIR_NIns(*ir);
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
