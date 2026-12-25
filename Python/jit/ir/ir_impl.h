/*
 * Private concrete layout of _PyJitIR, raw own.Close flag bitmasks, and
 * kernel-only mutable reference walkers shared exclusively by the PyJIT
 * kernel tier (ir/ sources, method/passes/verify.c, trace/passes/verify.c,
 * target/ sources, and backends/ sources).
 *
 * Every non-kernel translation unit sees _PyJitIR as an incomplete opaque
 * type, reads instructions through hoisted const JitInsSpan views, and
 * performs all IR mutations through JitRewriter (_PyJitRw_*) or _PyJitIR_*
 * builders.
 */

#ifndef Py_JIT_IR_IMPL_H
#define Py_JIT_IR_IMPL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef PYJIT_ALLOW_IR_IMPL
#  error "ir/ir_impl.h is private to the PyJIT kernel tier (ir/*.c, verifiers, target/*.c, backends/**)"
#endif

#include "jit_ir.h"

/* WAVE6A_BRIDGE: Temporary include for method/passes/verify.c:1402
 * (`m->loctab->n`); remove once verify.c calls _PyJitLocTable_Count(). */
#define PYJIT_ALLOW_LOC_IMPL 1
#include "loc_impl.h"
#undef PYJIT_ALLOW_LOC_IMPL

/* ---- Kernel-only own.Close immediate flag bits ---- */

#define _PyJIT_CLOSE_NODRAIN      1
#define _PyJIT_CLOSE_SAFE_DEALLOC 8

/* ---- Concrete _PyJitIR container ---- */

struct _PyJitIR {
    /* The compilation's memory (Python/jit/core/api/jit_zone.h) */
    _PyJitZone *zone;
    _PyJitIns *ins;
    uint32_t nins, ins_cap;
    _PyJitRef *operands;
    uint32_t noperands, operands_cap;
    _PyJitSnap *snaps;
    uint32_t nsnaps, snaps_cap;
    _PyJitSnapFrame *frames;
    uint32_t nframes, frames_cap;
    _PyTraceLFrame *lframes;
    uint32_t nlframes, lframes_cap;
    _PyJitHome *homes;
    uint32_t nhomes, homes_cap;
    _PyJitRef *releases;
    uint32_t nreleases, releases_cap;
    _PyTraceCont *conts;
    uint32_t nconts, conts_cap;
    _PyTraceContValue *cont_values;
    uint32_t ncont_values, cont_values_cap;
    _PyTraceElided *elided;
    uint32_t nelided, elided_cap;
    /* The rows' witnesses, in the order of their instructions */
    _PyTraceDep *deps;
    uint32_t ndeps, deps_cap;
    /* The codes of its logical frames, the root's first
     * (PyCodeObject *, borrowed: the log holds them while it compiles; a
     * compiled trace holds the others, the codes it inlines) */
    void **codes;
    uint32_t ncodes, codes_cap;
    /* The feedback entries that the calls of observed callees stand on
     * (_PyTraceReduce, the log's callee records): the constants of the trace
     * point into them, and they are read when it runs.  A block of the zone's
     * that the compiled trace takes (_PyJitZone_AllocOwned); the code of
     * each callee owns the executing copy that a record names, and the trace
     * holds that code (ir->codes) */
    _PyFbCall *callees;
    uint32_t ncallees;
    /* Each instruction's provenance ID (JitLocId in loctab), captured from
     * ir->loc when emitted; 0 (JIT_LOC_NONE) when no location table is attached. */
    JitLocTable *loctab;
    uint32_t *locs;
    uint32_t locs_cap, loc;
    /* Optional optimizer statistics (allocated for Trace IR; NULL in Method blocks). */
    _PyTraceOptStats *opt;
    /* The frameless form that tests compile: int fn(const uint64_t *in,
     * uint64_t *out), with trace.Arg, trace.Result and trace.Return */
    int kernel;
    /* The loop is peeled: the iteration runs once before trace.Loop
     * (jit.md 6.8), and the trace counts that pass of the header at its
     * entry */
    int peeled;
    /* A build step ran out of memory or past _PyJIT_MAX_INS */
    int error;
    /* Synthetic test-only IR (Modules/_testinternalcapi/trace_backend.c) that
     * may intentionally emit invalid refs to test _PyJitIR_Verify() */
    int unchecked;
    /* Monotonic mutation epoch bumped on every IR instruction/snapshot edit. */
    uint32_t epoch;
};

/* ---- Kernel-only mutable operand and snapshot-ref helpers ---- */

static inline _PyJitRef *
_PyJitIR_OperandsMut(_PyJitIR *ir, const _PyJitIns *ins)
{
    return &ir->operands[ins->args];
}

typedef struct {
    _PyJitRef value;
    uint8_t role;           // _PyTraceUseRole
    uint8_t takes;
    uint32_t index;
    _PyJitRef *at;
} _PyTraceUseMut;

typedef struct {
    _PyJitIR *ir;
    uint32_t k;
    const _PyJitSnap *snap;
    uint8_t stage;
    uint32_t i;
} _PyTraceUsesMut;

static inline void
_PyTraceUsesMut_Snap(_PyTraceUsesMut *it, _PyJitIR *ir, uint16_t snap)
{
    *it = (_PyTraceUsesMut){
        ir, UINT32_MAX, &ir->snaps[snap], _PyTRACE_USES_STAGE_FRAMES, 0
    };
}

static inline int
_PyTraceUsesMut_Yield(_PyTraceUseMut *u, _PyJitRef *at, uint8_t role,
                      uint32_t index, int takes)
{
    *u = (_PyTraceUseMut){*at, role, (uint8_t)takes, index, at};
    _PyTrace_Work.visits++;
    return 1;
}

static inline int
_PyTraceUsesMut_Next(_PyTraceUsesMut *it, _PyTraceUseMut *u)
{
    _PyJitIR *ir = it->ir;
    const _PyJitSnap *s = it->snap;
    for (;;) {
        switch (it->stage) {
            case _PyTRACE_USES_STAGE_FRAMES:
                if (s == NULL) {
                    it->stage = _PyTRACE_USES_STAGE_DONE;
                    return 0;
                }
                while (it->i < s->nframes) {
                    uint32_t i = it->i++;
                    if (ir->frames[s->frames + i].frame != _PyJIT_NO_REF) {
                        return _PyTraceUsesMut_Yield(
                            u, &ir->frames[s->frames + i].frame,
                            _PyTRACE_USE_FRAME, i, 0);
                    }
                }
                it->stage = _PyTRACE_USES_STAGE_HOMES;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_HOMES:
                if (it->i < s->nhomes) {
                    _PyJitHome *h = &ir->homes[s->homes + it->i];
                    return _PyTraceUsesMut_Yield(
                        u, &h->value,
                        h->restore == _PyJIT_RESTORE_KEEP
                            ? _PyTRACE_USE_COMMITTED : _PyTRACE_USE_HOME,
                        it->i++, 0);
                }
                it->stage = _PyTRACE_USES_STAGE_RELEASES;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_RELEASES:
                if (it->i < s->nreleases) {
                    uint32_t i = it->i++;
                    return _PyTraceUsesMut_Yield(
                        u, &ir->releases[s->releases + i],
                        _PyTRACE_USE_RELEASE, i, 0);
                }
                it->stage = s->kind == _PyJIT_SNAP_CONT
                    ? _PyTRACE_USES_STAGE_PAYLOAD : _PyTRACE_USES_STAGE_DONE;
                it->i = 0;
                continue;
            case _PyTRACE_USES_STAGE_PAYLOAD: {
                _PyTraceCont *c = &ir->conts[s->cont];
                it->stage = _PyTRACE_USES_STAGE_OUT;
                if (c->payload != _PyJIT_NO_REF) {
                    return _PyTraceUsesMut_Yield(
                        u, &c->payload, _PyTRACE_USE_PAYLOAD, 0, 0);
                }
                continue;
            }
            case _PyTRACE_USES_STAGE_OUT: {
                _PyTraceCont *c = &ir->conts[s->cont];
                it->stage = _PyTRACE_USES_STAGE_CAPTURES;
                if (c->out != _PyJIT_NO_REF) {
                    return _PyTraceUsesMut_Yield(
                        u, &c->out, _PyTRACE_USE_OUT, 0, 0);
                }
                continue;
            }
            case _PyTRACE_USES_STAGE_CAPTURES: {
                _PyTraceCont *c = &ir->conts[s->cont];
                if (it->i < c->nvalues) {
                    uint32_t i = it->i++;
                    return _PyTraceUsesMut_Yield(
                        u, &ir->cont_values[c->values + i].value,
                        _PyTRACE_USE_CAPTURE, i, 0);
                }
                it->stage = _PyTRACE_USES_STAGE_DONE;
                return 0;
            }
            default:
                return 0;
        }
    }
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_IMPL_H */
