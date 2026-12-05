/* The registry of the trace compiler's passes and the driver that runs the
   whole-trace ones (Include/internal/pycore_trace_pass.h,
   InternalDocs/trace_passes.md).

   The registry is a static table in pipeline order: the emitter's rule
   passes, which run as the builder emits, then the whole-trace passes,
   then the mandatory compaction and verification.  A pass with a mask bit
   is optional and runs when its bit is set; mask 0 runs only the mandatory
   steps.  From the table, the driver gives every pass a commit of its
   edits, a dump after it (-X trace_dump=passes) and, in assert builds, the
   verifier after it, and the scaling test gives it its cost check.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_interp.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

static int
pass_verify(_PyTracePass *p)
{
    return _PyTraceIR_Verify(p->ir, p->why, p->whysize);
}

/* In pipeline order: the emitter's rules (Python/trace_fold.c,
 * Python/trace_mem.c), whose bits select rules in _PyTrace_Rules, then the
 * whole-trace passes.  The emitter's mandatory lowering (the log
 * compiler's, and the "evaluate" rule) has no row. */
const _PyTracePassInfo _PyTrace_Passes[] = {
    {"fold", _PyTRACE_PASS_FOLD, _PyTRACE_FORM_RULES, _PyTRACE_COST_LINEAR,
     _PyTRACE_AN_FACTS, 0, NULL, "folds"},
    {"cse", _PyTRACE_PASS_CSE, _PyTRACE_FORM_RULES, _PyTRACE_COST_LINEAR, 0, 0, NULL,
     "pure_cse"},
    {"guards", _PyTRACE_PASS_GUARDS, _PyTRACE_FORM_RULES, _PyTRACE_COST_LINEAR,
     _PyTRACE_AN_FACTS, 0, NULL, "guards_elided"},
    {"load_cse", _PyTRACE_PASS_LOAD_CSE, _PyTRACE_FORM_RULES, _PyTRACE_COST_NLOGN,
     _PyTRACE_AN_ROOTS | _PyTRACE_AN_WRITES, 0, NULL, "loads_cse"},
    {"forward", _PyTRACE_PASS_FORWARD, _PyTRACE_FORM_RULES, _PyTRACE_COST_NLOGN,
     _PyTRACE_AN_ROOTS | _PyTRACE_AN_WRITES, 0, NULL, "loads_forwarded"},
    {"peel", _PyTRACE_PASS_PEEL, _PyTRACE_FORM_RULES, _PyTRACE_COST_NLOGN,
     _PyTRACE_AN_ROOTS | _PyTRACE_AN_WRITES, 0, NULL, "hoisted"},
    /* Placement at emission (Python/trace_vframe.c): where an inlined
     * frame materializes */
    {"vframe", _PyTRACE_PASS_VFRAME, _PyTRACE_FORM_RULES, _PyTRACE_COST_LINEAR, 0, 0, NULL,
     "materialized"},
    {"sink", _PyTRACE_PASS_SINK, _PyTRACE_FORM_TRACE, _PyTRACE_COST_LINEAR,
     _PyTRACE_AN_FACTS | _PyTRACE_AN_USES, 0, _PyTracePass_Sink, "sunk"},
    {"refcount", _PyTRACE_PASS_REFCOUNT, _PyTRACE_FORM_TRACE, _PyTRACE_COST_NLOGN,
     _PyTRACE_AN_ROOTS | _PyTRACE_AN_FACTS | _PyTRACE_AN_USES | _PyTRACE_AN_WRITES, 0,
     _PyTracePass_Refcount, "dups closes pairs"},
    {"dce", _PyTRACE_PASS_DCE, _PyTRACE_FORM_TRACE, _PyTRACE_COST_LINEAR, 0, 0,
     _PyTracePass_Dce, "dead dead_loads"},
    {"nan", _PyTRACE_PASS_NAN, _PyTRACE_FORM_TRACE, _PyTRACE_COST_LINEAR, 0, 0,
     _PyTracePass_Nan, "nan_checks"},
    {"share", _PyTRACE_PASS_SHARE, _PyTRACE_FORM_TRACE, _PyTRACE_COST_LINEAR, 0, 0,
     _PyTracePass_Share, "snaps_shared"},
    /* Mandatory: the trace without unused snapshots, then the checks */
    {"compact", 0, _PyTRACE_FORM_TRACE, _PyTRACE_COST_LINEAR, 0, 0, NULL, ""},
    {"verify", 0, _PyTRACE_FORM_TRACE, _PyTRACE_COST_NLOGN,
     _PyTRACE_AN_ROOTS | _PyTRACE_AN_FACTS | _PyTRACE_AN_WRITES, _PyTRACE_AN_ALL,
     pass_verify, ""},
};

const int _PyTrace_NPasses = (int)Py_ARRAY_LENGTH(_PyTrace_Passes);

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

static int run_pass_work(const _PyTracePassInfo *info, _PyTraceIR **ir, unsigned mask,
                         _PyTraceOptStats *stats, int *edited, char *why, size_t size);

/* Run one whole-trace pass on *ir and commit it, recording its work in
 * stats: 0, or -1 with why set */
static int
run_pass(const _PyTracePassInfo *info, _PyTraceIR **ir, unsigned mask,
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
run_pass_work(const _PyTracePassInfo *info, _PyTraceIR **ir, unsigned mask,
              _PyTraceOptStats *stats, int *edited, char *why, size_t size)
{
    _PyTracePass p;
    if (edited != NULL) {
        *edited = 0;
    }
    if (_PyTracePass_Begin(&p, *ir, mask, stats) < 0) {
        PyOS_snprintf(why, size, "%s: out of memory", info->name);
        return -1;
    }
    p.why = why;
    p.whysize = size;
    int rc = info->run != NULL ? info->run(&p) : 0;
    if (rc < 0) {
        if (why[0] == '\0') {
            PyOS_snprintf(why, size, "%s: out of memory", info->name);
        }
        return -1;
    }
    if (edited != NULL) {
        *edited = p.edited;
    }
    /* A pass that edited, and the compaction, commit */
    if (p.edited || info->run == NULL) {
        _PyTraceIR *out = _PyTraceRw_Commit(&p);
        if (out == NULL) {
            PyOS_snprintf(why, size, "%s: out of memory", info->name);
            return -1;
        }
        *ir = out;
    }
    return 0;
}

/* The verifier (with pass 7) after a pass, naming it (no-op in release) */
static inline int
verify_after(const char *name, const _PyTraceIR *ir, char *why, size_t size)
{
#ifndef NDEBUG
    char msg[256];
    if (_PyTraceIR_Verify(ir, msg, sizeof(msg)) < 0) {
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
dump_after(FILE *dump, const char *name, const _PyTraceIR *ir,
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
        (void)_PyTraceIR_WriteEx(dump, ir, 1);
    }
}

int
_PyTracePasses_Run(_PyTraceIR **ir, unsigned mask, _PyTraceOptStats *stats, FILE *dump,
                   char *why, size_t size)
{
    why[0] = '\0';
    dump_after(dump, "emission", *ir, 0, (*ir)->nins, 0, stats->emit_work);
    if (verify_after("emission", *ir, why, size) < 0) {
        return -1;
    }
    for (int i = 0; i < _PyTrace_NPasses; i++) {
        const _PyTracePassInfo *info = &_PyTrace_Passes[i];
        if (info->form != _PyTRACE_FORM_TRACE || (info->bit && !(mask & info->bit))) {
            continue;
        }
        uint32_t prev_nins = (*ir)->nins;
        int edited = 0;
        if (run_pass(info, ir, mask, stats, &edited, why, size) < 0) {
            return -1;
        }
        if (info->run == pass_verify) {
            continue;
        }
        dump_after(dump, info->name, *ir, 1, prev_nins, edited, stats->work[i]);
        if (verify_after(info->name, *ir, why, size) < 0) {
            return -1;
        }
    }
    return 0;
}

int
_PyTracePasses_RunOne(_PyTraceIR **ir, const char *name, _PyTraceOptStats *stats)
{
    char why[256];
    for (int i = 0; i < _PyTrace_NPasses; i++) {
        const _PyTracePassInfo *info = &_PyTrace_Passes[i];
        if (info->form == _PyTRACE_FORM_TRACE && strcmp(info->name, name) == 0) {
            why[0] = '\0';
            return run_pass(info, ir, _PyTRACE_PASS_ALL, stats, NULL, why, sizeof(why));
        }
    }
    return -1;
}

#endif  /* _PY_JIT_SUPPORTED */
