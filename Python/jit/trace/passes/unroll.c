/*
 * Cost-directed trace loop unrolling pass (_PyTracePass_Unroll), registered
 * in passes/pass.c after snapshot sharing (share.c) and before final
 * compaction and verification.
 *
 * Unrolls small, call-free, flush-free peeled steady-state loop bodies by 2x
 * (or 4x for compact low-pressure bodies) when estimated GPR/FPR live
 * pressure stays within budget. Each unrolled copy clones SSA instructions,
 * exit snapshots, witnesses, and elided-guard records so every side exit
 * reconstructs the exact interpreter state of its logical iteration.
 *
 * Non-owned scalar field stores (such as RangeIter.start/len and
 * ListIter.index) forward across unrolled copies to eliminate store-to-load
 * stalls, while intermediate trace.PollGuard checks collapse to the backedge
 * and trace.Loop records the unroll factor in its immediate for accurate
 * iteration accounting in trace_lower.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "jit_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <stdlib.h>
#include <string.h>

/* ---- Admission and cost model ---- */

#define UNROLL_MAX_BODY_4X    24u
#define UNROLL_MAX_BODY_2X    72u
#define UNROLL_MAX_PHIS_4X    6u
#define UNROLL_MAX_PHIS_2X    8u
#define UNROLL_MAX_GPR_4X     8u
#define UNROLL_MAX_GPR_2X     11u
#define UNROLL_MAX_FPR_4X     8u
#define UNROLL_MAX_FPR_2X     10u
#define UNROLL_MAX_SNAPS      4096u
#define UNROLL_FWD_MAX        16

static int
unroll_env_enabled(void)
{
    const char *env = getenv("PYTHON_TRACE_UNROLL");
    if (env != NULL && env[0] == '0' && env[1] == '\0') {
        return 0;
    }
    return 1;
}

static int
is_raw_buffer_data_store(const _PyJitIR *ir, _PyJitRef k)
{
    _PyJitMemAccess ma;
    if (!_PyJitIR_MemAccess(ir, k, &ma) || ma.role < _PyJIT_MEM_STORE ||
        ma.kind != _PyJIT_MEMKIND_RAW)
    {
        return 0;
    }
    _PyJitRef root = _PyJitIR_ObjectRoot(ir, ma.base);
    if (root >= ir->nins) {
        return 0;
    }
    const _PyJitIns *rins = &ir->ins[root];
    if (rins->op == _PyJIT_OP_obj_LoadField) {
        return rins->field == _PyJIT_FIELD_MemoryView_buf ||
               rins->field == _PyJIT_FIELD_ByteArray_start;
    }
    if (rins->op == _PyJIT_OP_mem_Load64 && rins->rep == _PyJIT_REP_PTR &&
        rins->own == _PyJIT_OWN_NONE && rins->imm == (int64_t)sizeof(PyVarObject) &&
        rins->nargs == 1)
    {
        _PyJitRef base = _PyJitIR_Operands(ir, rins)[0];
        return base < ir->nins && ir->ins[base].op == _PyJIT_OP_val_AsObject;
    }
    return 0;
}

static int
is_reg_value(const _PyJitIns *ins)
{
    return ins->rep != _PyJIT_REP_NONE &&
           ins->rep != _PyJIT_REP_BOOL &&
           !_PyJitOp_IsBlockPrelude(ins->op);
}

/* Verify that the steady-state loop body [body_start .. n) is call-free,
 * flush-free, allocation-free, and free of counted-owner transfers so each
 * unrolled copy can clone instructions and snapshots cleanly. */
static int
body_is_unrollable(const _PyJitIR *ir, uint32_t loop, uint32_t body_start,
                   uint32_t *out_has_poll, uint32_t *out_body_snaps)
{
    uint32_t n = ir->nins;
    uint32_t has_poll = 0;
    uint32_t has_ilp = 0;
    uint32_t nsnaps = 0;

    for (uint32_t p = loop + 1; p < body_start; p++) {
        const _PyJitIns *phi = &ir->ins[p];
        if (phi->rep == _PyJIT_REP_WORD && phi->own == _PyJIT_OWN_OWNED) {
            return 0;
        }
        _PyJitRef back = _PyJitV_core_Phi_in(ir, phi).back;
        if (back >= n) {
            return 0;
        }
    }

    for (uint32_t k = body_start; k < n; k++) {
        _PyTrace_Work.steps++;
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];

        if (ins->op == _PyJIT_OP_trace_PollGuard) {
            has_poll++;
        }
        else {
            if (info->lowering != _PyJIT_LOWER_MACHINE) {
                return 0;
            }
            if (info->reentry != _PyJIT_REENTRY_NONE) {
                return 0;
            }
            if ((info->effects & (_PyJIT_EFFECT_allocates |
                                  _PyJIT_EFFECT_runs_python |
                                  _PyJIT_EFFECT_switches_frame |
                                  _PyJIT_EFFECT_releases)) != 0)
            {
                return 0;
            }
            switch (ins->op) {
                case _PyJIT_OP_trace_Flush:
                case _PyJIT_OP_core_Slot:
                case _PyJIT_OP_trace_Exit:
                case _PyJIT_OP_trace_Link:
                case _PyJIT_OP_trace_Return:
                case _PyJIT_OP_trace_Loop:
                case _PyJIT_OP_core_Phi:
                case _PyJIT_OP_own_Dup:
                case _PyJIT_OP_own_Close:
                    return 0;
                default:
                    break;
            }
            if (ins->rep == _PyJIT_REP_WORD && ins->own == _PyJIT_OWN_OWNED) {
                return 0;
            }
            if (ins->rep == _PyJIT_REP_F64 ||
                info->mem_kind == _PyJIT_MEMKIND_RAW)
            {
                has_ilp = 1;
            }
        }
        if (ins->snap != _PyJIT_NO_SNAP) {
            if (ins->snap >= ir->nsnaps) {
                return 0;
            }
            const _PyJitSnap *s = &ir->snaps[ins->snap];
            if (s->kind == _PyJIT_SNAP_CONT || s->nreleases != 0) {
                return 0;
            }
            for (uint32_t h = 0; h < s->nhomes; h++) {
                if (ir->homes[s->homes + h].restore == _PyJIT_RESTORE_KEEP) {
                    return 0;
                }
            }
            nsnaps++;
        }
    }

    if (!has_ilp) {
        return 0;
    }
    *out_has_poll = has_poll;
    *out_body_snaps = nsnaps;
    return 1;
}

/* Estimate peak simultaneously live GPR and FPR values inside the steady-state
 * body [body_start .. n), including loop-invariant inputs and live phis. */
static int
estimate_pressure(const _PyJitIR *ir, uint32_t loop, uint32_t body_start,
                  uint32_t *out_peak_gpr, uint32_t *out_peak_fpr)
{
    uint32_t n = ir->nins;
    uint32_t *last_use = _PyJitZone_Alloc(ir->zone, (n + 1) * sizeof(uint32_t));
    if (last_use == NULL) {
        return -1;
    }

    for (uint32_t k = body_start; k < n; k++) {
        _PyTrace_Work.steps++;
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_OPERANDS);
        while (_PyTraceUses_Next(&it, &u)) {
            if (u.value < n && k + 1 > last_use[u.value]) {
                last_use[u.value] = k + 1;
            }
        }
    }
    for (uint32_t p = loop + 1; p < body_start; p++) {
        _PyJitRef back = _PyJitV_core_Phi_of(ir, p).back;
        if (back < n) {
            last_use[back] = n + 1;
        }
    }

    uint32_t live_gpr = 0, live_fpr = 0;
    for (uint32_t v = 0; v < body_start; v++) {
        if (last_use[v] > 0 && is_reg_value(&ir->ins[v])) {
            if (ir->ins[v].rep == _PyJIT_REP_F64) {
                live_fpr++;
            }
            else {
                live_gpr++;
            }
        }
    }

    uint32_t peak_gpr = live_gpr;
    uint32_t peak_fpr = live_fpr;
    for (uint32_t k = body_start; k < n; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (last_use[k] > 0 && is_reg_value(ins)) {
            if (ins->rep == _PyJIT_REP_F64) {
                live_fpr++;
                if (live_fpr > peak_fpr) {
                    peak_fpr = live_fpr;
                }
            }
            else {
                live_gpr++;
                if (live_gpr > peak_gpr) {
                    peak_gpr = live_gpr;
                }
            }
        }
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_OPERANDS);
        while (_PyTraceUses_Next(&it, &u)) {
            if (u.value >= loop && u.value < n && last_use[u.value] == k + 1) {
                last_use[u.value] = 0;
                if (is_reg_value(&ir->ins[u.value])) {
                    if (ir->ins[u.value].rep == _PyJIT_REP_F64) {
                        if (live_fpr > 0) {
                            live_fpr--;
                        }
                    }
                    else if (live_gpr > 0) {
                        live_gpr--;
                    }
                }
            }
        }
    }

    *out_peak_gpr = peak_gpr;
    *out_peak_fpr = peak_fpr;
    return 0;
}

/* ---- Snapshot cloning and inter-iteration scalar forwarding ---- */

typedef struct {
    _PyJitRef obj;
    uint16_t field;
    int64_t at;
    uint8_t rep;
    _PyJitRef value;
} unroll_fwd_entry;

typedef struct {
    unroll_fwd_entry entries[UNROLL_FWD_MAX];
    int count;
} unroll_fwd_table;

static void
fwd_clear(unroll_fwd_table *ft)
{
    ft->count = 0;
}

static void
fwd_record(unroll_fwd_table *ft, _PyJitRef obj, uint16_t field, int64_t at,
           uint8_t rep, _PyJitRef value)
{
    /* Conservatively drop entries for the same field on any other object to
     * preserve aliasing soundness, and update in place on exact match. */
    int found = -1;
    for (int i = 0; i < ft->count; ) {
        if (ft->entries[i].field == field) {
            if (ft->entries[i].obj == obj && ft->entries[i].at == at &&
                ft->entries[i].rep == rep)
            {
                ft->entries[i].value = value;
                found = i;
                i++;
                continue;
            }
            if (ft->entries[i].obj != obj || ft->entries[i].at == at) {
                ft->entries[i] = ft->entries[--ft->count];
                continue;
            }
        }
        i++;
    }
    if (found < 0 && ft->count < UNROLL_FWD_MAX) {
        ft->entries[ft->count++] = (unroll_fwd_entry){
            obj, field, at, rep, value
        };
    }
}

static _PyJitRef
fwd_lookup(const unroll_fwd_table *ft, _PyJitRef obj, uint16_t field,
           int64_t at, uint8_t rep)
{
    for (int i = 0; i < ft->count; i++) {
        if (ft->entries[i].obj == obj && ft->entries[i].field == field &&
            ft->entries[i].at == at && ft->entries[i].rep == rep)
        {
            return ft->entries[i].value;
        }
    }
    return _PyJIT_NO_REF;
}

static uint16_t
clone_snapshot(_PyJitIR *out, const _PyJitIR *ir, uint16_t snap,
               const _PyJitRef *val_map, uint16_t *snap_map)
{
    if (snap == _PyJIT_NO_SNAP) {
        return _PyJIT_NO_SNAP;
    }
    if (snap_map[snap] != _PyJIT_NO_SNAP) {
        return snap_map[snap];
    }
    const _PyJitSnap *s = &ir->snaps[snap];
    uint16_t to_snap = _PyJitIR_Snapshot(out, s->kind, s->word, s->raise_entry,
                                         &ir->frames[s->frames], s->nframes,
                                         &ir->homes[s->homes], s->nhomes,
                                         &ir->releases[s->releases], s->nreleases);
    if (to_snap == _PyJIT_NO_SNAP) {
        return _PyJIT_NO_SNAP;
    }
    out->snaps[to_snap].npre_releases = s->npre_releases;
    if (s->kind == _PyJIT_SNAP_CONT) {
        const _PyTraceCont *ct = &ir->conts[s->cont];
        if (_PyJitIR_Continue(out, to_snap, ct, &ir->cont_values[ct->values],
                              ct->nvalues) < 0)
        {
            return _PyJIT_NO_SNAP;
        }
    }
    _PyTraceUses it;
    _PyTraceUse u;
    _PyTraceUses_Snap(&it, out, to_snap);
    while (_PyTraceUses_Next(&it, &u)) {
        if (u.value < ir->nins) {
            *u.at = val_map[u.value];
        }
    }
    const _PyJitSnap *ns = &out->snaps[to_snap];
    for (uint32_t h = 0; h < ns->nhomes; h++) {
        _PyJitHome *home = &out->homes[ns->homes + h];
        if (home->restore != _PyJIT_RESTORE_KEEP &&
            home->value < out->nins &&
            !(home->restore == _PyJIT_RESTORE_DUP &&
              out->ins[home->value].rep == _PyJIT_REP_WORD &&
              out->ins[home->value].own == _PyJIT_OWN_OWNED))
        {
            home->restore = _PyJitIR_RestoreOf(out, home->value);
        }
    }
    snap_map[snap] = to_snap;
    return to_snap;
}

static int
emit_elided_at(_PyJitIR *out, const _PyJitIR *ir, uint32_t orig_at,
               uint32_t out_at, const _PyJitRef *val_map, uint32_t *e_idx)
{
    while (*e_idx < ir->nelided && ir->elided[*e_idx].at < orig_at) {
        (*e_idx)++;
    }
    while (*e_idx < ir->nelided && ir->elided[*e_idx].at == orig_at) {
        const _PyTraceElided *e = &ir->elided[(*e_idx)++];
        if (e->cond >= ir->nins) {
            continue;
        }
        _PyJitRef cond = val_map[e->cond];
        if (cond == _PyJIT_NO_REF) {
            continue;
        }
        if (_PyJitZone_Reserve(out->zone, (void **)&out->elided, &out->elided_cap,
                               out->nelided, 1, sizeof(_PyTraceElided)) < 0)
        {
            return -1;
        }
        out->elided[out->nelided++] = (_PyTraceElided){out_at, cond, e->want};
    }
    return 0;
}

static int
emit_deps_at(_PyJitIR *out, const _PyJitIR *ir, uint32_t orig_at,
             _PyJitRef out_at, const _PyJitRef *val_map, uint32_t *d_idx)
{
    while (*d_idx < ir->ndeps && ir->deps[*d_idx].at < orig_at) {
        (*d_idx)++;
    }
    while (*d_idx < ir->ndeps && ir->deps[*d_idx].at == orig_at) {
        const _PyTraceDep *d = &ir->deps[(*d_idx)++];
        _PyJitRef by = (d->by < ir->nins) ? val_map[d->by] : _PyJIT_NO_REF;
        if (d->by < ir->nins && by == _PyJIT_NO_REF) {
            continue;
        }
        if (_PyJitIR_Depend(out, out_at, by, d->want) < 0) {
            return -1;
        }
    }
    return 0;
}

static void
unroll_update_fwd(const _PyJitIR *ir, uint32_t k, const _PyJitIns *src,
                  const _PyJitRef *nargs, unroll_fwd_table *ft)
{
    if (_PyJitOp_IsFieldOp(src->op) && _PyJitOp_IsStore(src->op)) {
        if (src->field < _PyJIT_FIELD_COUNT &&
            !_PyJit_Fields[src->field].owned &&
            src->nargs == 2)
        {
            fwd_record(ft, nargs[0], src->field, src->imm,
                       _PyJit_Fields[src->field].rep, nargs[1]);
        }
        else {
            fwd_clear(ft);
        }
    }
    else if (_PyJitOp_IsHeapStore(src->op) &&
             !is_raw_buffer_data_store(ir, (_PyJitRef)k))
    {
        fwd_clear(ft);
    }
}

/* ---- Pass entry point ---- */

int
_PyTracePass_Unroll(_PyTracePass *p)
{
    const _PyJitIR *ir = p->ir;
    uint32_t n = p->n;
    if (!unroll_env_enabled() || ir->kernel || !ir->peeled ||
        p->loop == UINT32_MAX || p->loop + 2 >= n)
    {
        return 0;
    }

    uint32_t loop = p->loop;
    uint32_t body_start = loop + 1;
    while (body_start < n && ir->ins[body_start].op == _PyJIT_OP_core_Phi) {
        body_start++;
    }
    uint32_t nphis = body_start - (loop + 1);
    if (body_start >= n) {
        return 0;
    }
    uint32_t body_len = n - body_start;
    if (body_len < 2 || body_len > UNROLL_MAX_BODY_2X + 1 ||
        nphis > UNROLL_MAX_PHIS_2X)
    {
        return 0;
    }

    uint32_t has_poll = 0, body_snaps = 0;
    if (!body_is_unrollable(ir, loop, body_start, &has_poll, &body_snaps)) {
        return 0;
    }
    uint32_t eff_body = body_len > has_poll ? body_len - has_poll : body_len;

    uint32_t peak_gpr = 0, peak_fpr = 0;
    if (estimate_pressure(ir, loop, body_start, &peak_gpr, &peak_fpr) < 0) {
        return -1;
    }

    uint32_t factor = 0;
    if (eff_body <= UNROLL_MAX_BODY_4X && nphis <= UNROLL_MAX_PHIS_4X &&
        peak_gpr <= UNROLL_MAX_GPR_4X && peak_fpr <= UNROLL_MAX_FPR_4X)
    {
        factor = 4;
    }
    else if (eff_body <= UNROLL_MAX_BODY_2X && nphis <= UNROLL_MAX_PHIS_2X &&
             peak_gpr <= UNROLL_MAX_GPR_2X && peak_fpr <= UNROLL_MAX_FPR_2X)
    {
        factor = 2;
    }
    else {
        return 0;
    }

    if (n + (factor - 1) * body_len >= _PyJIT_MAX_INS - 64 ||
        ir->nsnaps + (factor - 1) * body_snaps >= UNROLL_MAX_SNAPS)
    {
        if (factor == 4 &&
            n + body_len < _PyJIT_MAX_INS - 64 &&
            ir->nsnaps + body_snaps < UNROLL_MAX_SNAPS)
        {
            factor = 2;
        }
        else {
            return 0;
        }
    }

    _PyJitZone *zone = ir->zone;
    _PyJitIR *out = _PyJitIR_New(zone, ir->kernel);
    _PyJitRef *cur_map = _PyJitZone_Alloc(zone, (n + 1) * sizeof(_PyJitRef));
    _PyJitRef *out_phis = _PyJitZone_Alloc(zone, (nphis + 1) * sizeof(_PyJitRef));
    _PyJitRef *next_phis = _PyJitZone_Alloc(zone, (nphis + 1) * sizeof(_PyJitRef));
    uint16_t *snap_map = _PyJitZone_Alloc(zone, (ir->nsnaps + 1) * sizeof(uint16_t));
    if (out == NULL || cur_map == NULL || out_phis == NULL ||
        next_phis == NULL || snap_map == NULL)
    {
        return -1;
    }
    if (_PyJitIR_CopyFrames(out, ir) < 0) {
        return -1;
    }
    out->loctab = ir->loctab;
    out->opt = ir->opt;
    for (uint32_t v = 0; v < n; v++) {
        cur_map[v] = _PyJIT_NO_REF;
    }
    memset(snap_map, 0xFF, (ir->nsnaps + 1) * sizeof(uint16_t));

    /* Copy prefix [0 .. body_start) verbatim; store unroll factor in trace.Loop.imm. */
    uint32_t pre_e = 0, pre_d = 0;
    for (uint32_t k = 0; k < body_start; k++) {
        _PyTrace_Work.steps++;
        if (emit_elided_at(out, ir, k, out->nins, cur_map, &pre_e) < 0) {
            return -1;
        }
        _PyJitIns proto = ir->ins[k];
        const _PyJitRef *src_args = _PyJitIR_Operands(ir, &ir->ins[k]);
        _PyJitRef nargs[_PyJIT_MAX_ARGS + 2];
        for (int i = 0; i < proto.nargs; i++) {
            int is_phi_back = (proto.op == _PyJIT_OP_core_Phi && i == 1);
            nargs[i] = is_phi_back ? 0 : cur_map[src_args[i]];
        }
        if (proto.keeper != _PyJIT_NO_REF) {
            proto.keeper = cur_map[proto.keeper];
        }
        if (proto.op == _PyJIT_OP_trace_Loop) {
            proto.imm = (int64_t)factor;
        }
        proto.snap = clone_snapshot(out, ir, proto.snap, cur_map, snap_map);
        if (ir->ins[k].snap != _PyJIT_NO_SNAP && proto.snap == _PyJIT_NO_SNAP) {
            return -1;
        }
        _PyJitRef nr = _PyJitIR_EmitLike(out, ir, k, &proto, nargs);
        if (nr == _PyJIT_NO_REF) {
            return -1;
        }
        _PyTrace_Work.edits++;
        cur_map[k] = nr;
        if (emit_deps_at(out, ir, k, nr, cur_map, &pre_d) < 0) {
            return -1;
        }
    }

    for (uint32_t i = 0; i < nphis; i++) {
        out_phis[i] = cur_map[loop + 1 + i];
    }

    /* Find first elided/dep entry in the loop body [body_start .. n]. */
    uint32_t body_e_start = pre_e;
    while (body_e_start < ir->nelided && ir->elided[body_e_start].at < body_start) {
        body_e_start++;
    }
    uint32_t body_d_start = pre_d;
    while (body_d_start < ir->ndeps && ir->deps[body_d_start].at < body_start) {
        body_d_start++;
    }

    unroll_fwd_table ft;
    fwd_clear(&ft);

    for (uint32_t u = 0; u < factor; u++) {
        memset(snap_map, 0xFF, (ir->nsnaps + 1) * sizeof(uint16_t));
        if (u > 0) {
            /* Two-step update handles cyclic phi swaps (e.g. a, b = b, a). */
            for (uint32_t i = 0; i < nphis; i++) {
                uint32_t p_idx = loop + 1 + i;
                _PyJitRef orig_back = _PyJitV_core_Phi_of(ir, p_idx).back;
                next_phis[i] = orig_back < loop ? orig_back : cur_map[orig_back];
            }
            for (uint32_t i = 0; i < nphis; i++) {
                cur_map[loop + 1 + i] = next_phis[i];
            }
        }

        uint32_t cur_e = body_e_start;
        uint32_t cur_d = body_d_start;

        for (uint32_t k = body_start; k < n; k++) {
            _PyTrace_Work.steps++;
            if (emit_elided_at(out, ir, k, out->nins, cur_map, &cur_e) < 0) {
                return -1;
            }
            const _PyJitIns *src = &ir->ins[k];
            if (src->op == _PyJIT_OP_trace_PollGuard && u + 1 < factor) {
                cur_map[k] = _PyJIT_NO_REF;
                continue;
            }
            const _PyJitRef *src_args = _PyJitIR_Operands(ir, src);
            _PyJitRef nargs[_PyJIT_MAX_ARGS + 2];
            for (int i = 0; i < src->nargs; i++) {
                nargs[i] = cur_map[src_args[i]];
            }

            /* Forward non-owned scalar field loads (e.g. RangeIter.start/len)
             * directly from the previous unrolled iteration's store. */
            if (u > 0 && _PyJitOp_IsFieldOp(src->op) && _PyJitOp_IsLoad(src->op) &&
                src->nargs == 1 && src->own != _PyJIT_OWN_OWNED &&
                src->field < _PyJIT_FIELD_COUNT &&
                !_PyJit_Fields[src->field].owned)
            {
                _PyJitRef fval = fwd_lookup(&ft, nargs[0], src->field,
                                            src->imm, src->rep);
                if (fval != _PyJIT_NO_REF) {
                    cur_map[k] = fval;
                    continue;
                }
            }

            _PyJitIns proto = *src;
            if (proto.keeper != _PyJIT_NO_REF) {
                proto.keeper = cur_map[proto.keeper];
            }
            proto.snap = clone_snapshot(out, ir, proto.snap, cur_map, snap_map);
            if (src->snap != _PyJIT_NO_SNAP && proto.snap == _PyJIT_NO_SNAP) {
                return -1;
            }
            JitLocId loc = ir->locs != NULL ? ir->locs[k] : JIT_LOC_NONE;
            if (u > 0 && ir->loctab != NULL && loc != JIT_LOC_NONE) {
                loc = _PyJitLoc_Derive(ir->loctab, loc, JIT_LOC_F_CLONED);
            }
            out->loc = loc;
            _PyJitRef nr = _PyJitIR_Emit(out, &proto, nargs);
            if (nr == _PyJIT_NO_REF) {
                return -1;
            }
            _PyTrace_Work.edits++;
            cur_map[k] = nr;
            if (emit_deps_at(out, ir, k, nr, cur_map, &cur_d) < 0) {
                return -1;
            }

            /* Update scalar forwarding table on stores. */
            unroll_update_fwd(ir, k, src, nargs, &ft);
        }
        if (emit_elided_at(out, ir, n, out->nins, cur_map, &cur_e) < 0) {
            return -1;
        }
    }

    /* Wire phi backedges to the final unrolled iteration's outputs. */
    for (uint32_t i = 0; i < nphis; i++) {
        uint32_t p_idx = loop + 1 + i;
        _PyJitRef orig_back = _PyJitV_core_Phi_of(ir, p_idx).back;
        _PyJitRef final_back = cur_map[orig_back];
        _PyJitIR_SetPhiBack(out, out_phis[i], final_back);
    }

    if (out->error) {
        return -1;
    }
    out->opt = ir->opt;
    out->peeled = ir->peeled;
    p->replacement = out;
    p->edited = 1;
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
