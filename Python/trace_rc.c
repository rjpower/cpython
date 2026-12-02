/* Refcount elision (pyjit/design/jit.md 6.8, pass 5), a whole-trace pass:
   no own.Dup or own.Close on a value that is uncounted where it runs, and
   an own.Dup/own.Close pair on a value that stays alive in between (a
   borrow whose keeper holds, an owner nothing takes) cancels, the
   duplicate becoming its source.

   Requires ROOTS, FACTS, USES and WRITES; linear in the trace and its
   snapshots' references, with WRITES' bounded queries (n log n).

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

/* Whether the borrow v stays alive and unwritten from its definition to
 * instruction to: each link of its keeper chain is a load of a field that
 * nothing may write in between, and the chain ends at the frame or a
 * kernel's argument (whose homes the IR never writes), an uncounted value,
 * or an owner that nothing takes in between */
static int
borrow_holds(_PyTracePass *p, const _PyTraceWrites *writes, _PyTraceRef v, uint32_t from,
             uint32_t to)
{
    const _PyTraceIR *ir = p->ir;
    for (int depth = 0; depth < 16; depth++) {
        const _PyTraceIns *ins = &ir->ins[v];
        switch (ins->op) {
            case _PyTRACE_OP_trace_Frame:
            case _PyTRACE_OP_trace_Arg:
                return 1;
            case _PyTRACE_OP_val_AsObject:
                v = _PyTraceV_val_AsObject_in(ir, ins).v;
                continue;
            case _PyTRACE_OP_val_FromObject:
                v = _PyTraceV_val_FromObject_in(ir, ins).o;
                continue;
            case _PyTRACE_OP_obj_AddressAt:
                v = _PyTraceV_obj_AddressAt_in(ir, ins).obj;
                continue;
        }
        if (ins->rep == _PyTRACE_REP_WORD && (ins->own == _PyTRACE_OWN_UNCOUNTED ||
                                              _PyTraceFacts_Uncounted(_PyTracePass_Facts(p),
                                                                      v, from))) {
            return 1;
        }
        if (ins->rep == _PyTRACE_REP_WORD && ins->own == _PyTRACE_OWN_OWNED) {
            /* A replaced value is nothing a later instruction takes */
            if (_PyTraceRw_Resolve(p, v) != v) {
                return 1;
            }
            _PyTraceUsesOf it;
            _PyTraceUseOf u;
            _PyTracePass_UsesOf(p, &it, v);
            while (_PyTracePass_NextUse(&it, &u)) {
                if (u.takes && u.ins > v && u.ins < to) {
                    return 0;
                }
            }
            return 1;
        }
        if (ins->op != _PyTRACE_OP_obj_LoadField) {
            return 0;
        }
        _PyTraceAccess a = _PyTraceIR_Access(ir, v);
        if (_PyTraceWrites_Between(writes, &a, v < from ? v : from, to, p->loop,
                                   p->erased) != UINT32_MAX) {
            return 0;
        }
        v = a.obj;
    }
    return 0;
}

/* A pair d = own.Dup s ... own.Close d whose s holds in between: both go
 * and d becomes s.  A borrowed s holds while its keeper chain does.  An
 * owned s holds while nothing takes it and no retirement or binder may
 * close or move it from a frame's slot; no flush may have stored d, and a
 * snapshot home of d becomes a counted home of s (the commit's DUP),
 * since s keeps its one count where it is.  d has one consumer, the
 * close, nothing names it after the close, no continuation before it
 * disposes of it, and the pair lies on one side of the loop header. */
static int
cancel_pair(_PyTracePass *p, const _PyTraceWrites *writes, const uint32_t *moves,
            uint32_t dup)
{
    const _PyTraceIR *ir = p->ir;
    _PyTraceRef s = _PyTraceRw_Resolve(p, _PyTraceV_own_Dup_of(ir, dup).value);
    const _PyTraceIns *src = &ir->ins[s];
    if (src->rep != _PyTRACE_REP_WORD ||
        (src->own != _PyTRACE_OWN_BORROWED && src->own != _PyTRACE_OWN_OWNED)) {
        return 0;
    }
    uint32_t close = UINT32_MAX;
    _PyTraceUsesOf it;
    _PyTraceUseOf u;
    _PyTracePass_UsesOf(p, &it, (_PyTraceRef)dup);
    while (_PyTracePass_NextUse(&it, &u)) {
        if (u.ins <= dup || !u.takes) {
            continue;
        }
        if (ir->ins[u.ins].op != _PyTRACE_OP_own_Close ||
            (close != UINT32_MAX && close != u.ins)) {
            return 0;
        }
        close = u.ins;
    }
    if (close == UINT32_MAX) {
        return 0;
    }
    _PyTracePass_UsesOf(p, &it, (_PyTraceRef)dup);
    while (_PyTracePass_NextUse(&it, &u)) {
        if (u.ins <= dup) {
            continue;
        }
        /* A continuation there disposes of the duplicate itself; a frame
         * slot that a flush gave the duplicate's count holds it (committed)
         * where an owned source has its own; a flush stores words, so the
         * counted home that s would take there is not one it can store */
        if (u.ins > close ||
            u.role == _PyTRACE_USE_PAYLOAD || u.role == _PyTRACE_USE_CAPTURE ||
            (u.role == _PyTRACE_USE_COMMITTED && src->own == _PyTRACE_OWN_OWNED) ||
            (u.role == _PyTRACE_USE_HOME && ir->ins[u.ins].op == _PyTRACE_OP_trace_Flush)) {
            return 0;
        }
    }
    if (p->loop != UINT32_MAX && dup < p->loop && close > p->loop) {
        return 0;
    }
    /* A retirement or a binder in between may close or move an owner that a
     * frame's slot holds, which no use of it shows */
    if (src->own == _PyTRACE_OWN_OWNED && moves[close] != moves[dup]) {
        return 0;
    }
    if (!borrow_holds(p, writes, s, dup, close)) {
        return 0;
    }
    _PyTraceRw_Erase(p, dup);
    _PyTraceRw_Erase(p, close);
    _PyTraceRw_Replace(p, (_PyTraceRef)dup, s);
    return 1;
}

int
_PyTracePass_Refcount(_PyTracePass *p)
{
    const _PyTraceIR *ir = p->ir;
    const _PyTraceFacts *facts = _PyTracePass_Facts(p);
    const _PyTraceWrites *writes = _PyTracePass_Writes(p);
    if (facts == NULL || writes == NULL || _PyTracePass_DefUse(p) == NULL) {
        return -1;
    }
    _PyTracePass_ForIns(p, k) {
        const _PyTraceIns *ins = &ir->ins[k];
        if (ins->op != _PyTRACE_OP_own_Close && ins->op != _PyTRACE_OP_own_Dup) {
            continue;
        }
        _PyTraceRef v = _PyTraceRw_Resolve(p, ins->op == _PyTRACE_OP_own_Dup
                                           ? _PyTraceV_own_Dup_in(ir, ins).value
                                           : _PyTraceV_own_Close_in(ir, ins).value);
        if (_PyTraceFacts_Uncounted(facts, v, k)) {
            _PyTraceRw_Erase(p, k);
            if (ins->op == _PyTRACE_OP_own_Dup) {
                _PyTraceRw_Replace(p, (_PyTraceRef)k, v);
                p->stats->dups++;
            }
            else {
                p->stats->closes++;
            }
        }
    }
    /* moves[k]: the retirements and binders before k */
    uint32_t *moves = _PyTraceZone_Alloc(ir->zone, (ir->nins + 1) * sizeof(uint32_t));
    if (moves == NULL) {
        return -1;
    }
    uint32_t nmoves = 0;
    _PyTracePass_ForIns(p, k) {
        const _PyTraceOpInfo *info = &_PyTrace_Ops[ir->ins[k].op];
        moves[k] = nmoves;
        nmoves += info->dead_frame || (info->new_frame && info->frame_args);
    }
    _PyTracePass_ForIns(p, k) {
        if (!p->erased[k] && ir->ins[k].op == _PyTRACE_OP_own_Dup &&
            cancel_pair(p, writes, moves, k)) {
            p->stats->pairs++;
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
