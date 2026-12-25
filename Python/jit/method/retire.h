/*
 * Typed operation-specific retirement and prepared-write helpers for the
 * Method JIT.
 *
 * CPython destructor ordering is operation- and exit-specific: leaf calls
 * close consumed caller temporaries in callee-frame order before overwriting
 * dst_slot and closing old_dst; zip2 exhaustion closes sequences and fetched
 * elements in exact zip_next() / zip_dealloc() order; Mode-0 inline commit
 * tails validate both pre-store displaced owners and potentially-aliasing
 * intermediate writes before the first store mutates heap state.
 *
 * Consumed by codegen.c, lower/viter.c, and inline_call.c.
 */

#ifndef Py_JIT_METHOD_RETIRE_H
#define Py_JIT_METHOD_RETIRE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "internal.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Leaf-call result publication and temporary retirement ---- */

/* Release consumed caller temporaries in callee-frame teardown order before
 * loading the protected return value from result_tpl, storing it into
 * dst_slot, and closing any displaced old local value. */
static inline int
mj_retire_leaf_result(MJBlockEmit *be, const int *consumed, int ncons,
                      uint16_t result_tpl, uint16_t dst_slot, int dst_is_temp)
{
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    _PyJitRef old_cons[MJ_LEAF_MAX_ARGS + 3];
    int dst_in_cons = 0;
    for (int i = 0; i < ncons; i++) {
        old_cons[i] = _PyMethodJit_BeLoadHome(be, consumed[i]);
        _PyMethodJit_BeStoreHome(be, consumed[i], zero);
        if (consumed[i] == (int)dst_slot) {
            dst_in_cons = 1;
        }
    }
    for (int i = 0; i < ncons; i++) {
        _PyMethodJit_BeClose(be, old_cons[i]);
    }
    _PyJitRef rv = _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)(result_tpl)), _PyJIT_REP_WORD);
    _PyJitRef old_dst = (!dst_is_temp && !dst_in_cons)
        ? _PyMethodJit_BeLoadHome(be, dst_slot)
        : _PyJIT_NO_REF;
    _PyMethodJit_BeStoreHome(be, dst_slot, rv);
    if (old_dst != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(be, old_dst);
    }
    return be->m->failed ? -1 : 0;
}

/* ---- Virtual zip2 exhaustion teardown (exact zip_next / zip_dealloc order) ---- */

/* Exhaustion on sequence 0 (len(xs) <= len(ys)): clear virtual-iterator homes,
 * drop the capture tuple, then close xs before ys so tuple_dealloc's reverse
 * teardown cannot invert sequence finalizer order. */
static inline int
mj_retire_zip2_first(MJBlockEmit *be, int it_slot, int cur_slot)
{
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    _PyJitRef pv = _PyMethodJit_BeLoadHome(be, it_slot);
    _PyJitRef po = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, pv);
    _PyJitRef s0 = _PyMethodJit_BeDup(be, _PyMethodJit_BeLoadFieldIndexed(
        be, po, _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, 0),
        JIT_FIELD(Tuple_items), _PyJIT_REP_WORD));
    _PyJitRef s1 = _PyMethodJit_BeDup(be, _PyMethodJit_BeLoadFieldIndexed(
        be, po, _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, 1),
        JIT_FIELD(Tuple_items), _PyJIT_REP_WORD));
    _PyMethodJit_BeStoreHome(be, it_slot, zero);
    _PyMethodJit_BeStoreHome(be, cur_slot, zero);
    _PyMethodJit_BeClose(be, pv);
    _PyMethodJit_BeClose(be, s0);
    _PyMethodJit_BeClose(be, s1);
    return be->m->failed ? -1 : 0;
}

/* Exhaustion on sequence 1 after sequence 0 already yielded e0_tpl
 * (len(xs) > len(ys)): match CPython's zip_dealloc() order where lz->ittuple
 * tears down it1 then it0 before lz->result releases the retained e0. */
static inline int
mj_retire_zip2_second(MJBlockEmit *be, int it_slot, int cur_slot,
                      uint16_t e0_tpl)
{
    _PyJitRef zero = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    _PyJitRef pv = _PyMethodJit_BeLoadHome(be, it_slot);
    _PyJitRef po = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, pv);
    _PyJitRef s0 = _PyMethodJit_BeDup(be, _PyMethodJit_BeLoadFieldIndexed(
        be, po, _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, 0),
        JIT_FIELD(Tuple_items), _PyJIT_REP_WORD));
    _PyJitRef s1 = _PyMethodJit_BeDup(be, _PyMethodJit_BeLoadFieldIndexed(
        be, po, _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, 1),
        JIT_FIELD(Tuple_items), _PyJIT_REP_WORD));
    _PyMethodJit_BeStoreHome(be, it_slot, zero);
    _PyMethodJit_BeStoreHome(be, cur_slot, zero);
    _PyMethodJit_BeClose(be, pv);
    _PyMethodJit_BeClose(be, s1);
    _PyMethodJit_BeClose(be, s0);
    _PyMethodJit_BeClose(
        be, _PyMethodJit_BeLoadTpl(be, jit_tpl_slot((uint16_t)(e0_tpl)), _PyJIT_REP_WORD));
    return be->m->failed ? -1 : 0;
}

/* ---- Mode-0 prepared multi-write aliasing guard and commit ---- */

/* Prepared Mode-0 attribute or __slots__ write validated before any store
 * mutates heap state.  When nwrites >= 2, two writes with matching shape and
 * byte offset may target the same runtime field address (e.g. a.x = Victim();
 * b.x = 1 with a is b); mj_prepared_writes_guard_alias() guards that either
 * the field addresses differ or the overwritten intermediate value is
 * uncounted, bailing cleanly to fallback_bid before the first store. */
typedef struct {
    _PyJitRef slot_addr;   /* destination field PyValue* address */
    _PyJitRef new_val;     /* value to dup & store (already guarded Present) */
    uint32_t  shape;       /* inline-attr shape, or UINT32_MAX for __slots__ */
    uint32_t  offset;      /* byte offset within object or inline values */
} MJPreparedWrite;

static inline int
mj_prepared_writes_may_alias(const MJPreparedWrite *a,
                             const MJPreparedWrite *b)
{
    return a->shape == b->shape && a->offset == b->offset;
}

static inline int
mj_prepared_writes_guard_alias(MJBlockEmit *be, const MJPreparedWrite *writes,
                               int nwrites, int32_t fallback_bid)
{
    for (int wi = 0; wi + 1 < nwrites; wi++) {
        int has_alias_cand = 0;
        for (int wj = wi + 1; wj < nwrites; wj++) {
            if (mj_prepared_writes_may_alias(&writes[wi], &writes[wj])) {
                has_alias_cand = 1;
                break;
            }
        }
        if (!has_alias_cand) {
            continue;
        }
        if (be->ebb != NULL &&
            (_PyMethodJit_EbbFlags(be->ebb, writes[wi].new_val) &
             MJ_FACT_UNCOUNTED) != 0)
        {
            continue;
        }
        /* writes[wi].new_val is already guarded val.Present during preflight. */
        _PyJitRef is_unc = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsUncounted, _PyJIT_REP_BOOL, writes[wi].new_val);
        for (int wj = wi + 1; wj < nwrites; wj++) {
            if (!mj_prepared_writes_may_alias(&writes[wi], &writes[wj])) {
                continue;
            }
            _PyJitRef diff_addr = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
                writes[wi].slot_addr, writes[wj].slot_addr);
            _PyJitRef safe = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, diff_addr, is_unc);
            if (_PyMethodJit_BeEmitGuard(be, safe, fallback_bid) < 0) {
                return -1;
            }
        }
    }
    return be->m->failed ? -1 : 0;
}

static inline void
mj_prepared_writes_commit(MJBlockEmit *be, const MJPreparedWrite *writes,
                          int nwrites, _PyJitRef *old_out)
{
    for (int wi = 0; wi < nwrites; wi++) {
        _PyJitRef nv = _PyMethodJit_BeDup(be, writes[wi].new_val);
        old_out[wi] = _PyMethodJit_BeLoadAtOff(
            be, writes[wi].slot_addr, 0, _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreOwnedAtOff(be, writes[wi].slot_addr, 0, nv);
    }
}

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_METHOD_RETIRE_H */
