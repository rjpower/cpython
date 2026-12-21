/*
 * Specialized container, sequence-unpack, binary/subscript, string/buffer,
 * and virtual-iterator emitters for the Method JIT.
 *
 * Lowered during word expansion (expand.c) and finalized post-expansion when
 * virtual-iterator loop regions are rewritten; any side exit or body gate
 * leaving a virtual-iterator region must route through a materialization
 * trampoline that constructs the real iterator before entering cold code.
 */

#include "Python.h"
#include "pycore_backoff.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_collections.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_finalizer_queue.h"
#include "pycore_frame.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_genobject.h"
#include "pycore_global_objects.h"
#include "pycore_interp_structs.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "jit_intrinsic_emit.h"
#include "jit_intrinsics.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_long_value.h"
#include "pycore_object.h"
#include "pycore_object_alloc.h"
#include "pycore_pyhash.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_tuple.h"
#include "pycore_typeobject.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"
#include "pycore_value_call.h"
#include "pycore_value_ops.h"

#ifdef _PY_JIT_SUPPORTED

#include "special.h"

/* Inline _PyFb_TickQuiet(fb): fast-path decrement when counter >= (1 << BACKOFF_BITS)
 * (value >= 1), else check cold whether counter == UNREACHABLE_BACKOFF (7, quiet
 * without storing) or < UNREACHABLE_BACKOFF (0..6, jump to due_bid). Prevents
 * wrapping UNREACHABLE_BACKOFF to 0xFFFF. */
static int
be_emit_fb_tick(MJBlockEmit *be, _PyFbHeader *fb, int32_t due_bid)
{
    if (fb == NULL || fb == _PyIR_FbEntry(be->m->words, IR_FB_SHARED) ||
        backoff_counter_is_unreachable(fb->counter)) {
        return 0;
    }
    static_assert(sizeof(fb->counter.value_and_backoff) == 2,
                  "fb.Tick inline assumes 16-bit backoff counter");
    MJMethod *m = be->m;
    uint32_t w = be->py_word;
    MJFramePhase phase = be->frame_phase;
    uint8_t is_cold = be_block(be)->is_cold;
    int32_t low_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t cont_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (low_bid < 0 || cont_bid < 0) {
        return -1;
    }
    _PyJitRef fb_ptr = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)fb);
    _PyJitRef cur = _PyMethodJit_BeLoadFieldCached(
        be, fb_ptr, _PyJIT_FIELD_FbHeader_counter, _PyJIT_REP_I64, -1);
    _PyJitRef dec_ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS), cur);
    if (_PyMethodJit_BeEmitGuard(be, dec_ok, low_bid) < 0) {
        return -1;
    }
    _PyJitRef next = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
        cur, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1 << BACKOFF_BITS));
    be_store_field(be, fb_ptr, _PyJIT_FIELD_FbHeader_counter, -1, next);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = cont_bid;

    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, m, low_bid, w, phase, NULL);
    _PyJitRef l_fb = _PyMethodJit_BeConst(&lbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)fb);
    _PyJitRef l_cur = _PyMethodJit_BeLoadFieldCached(
        &lbe, l_fb, _PyJIT_FIELD_FbHeader_counter, _PyJIT_REP_I64, -1);
    _PyJitRef is_unreach = _PyMethodJit_BeEmitBinop(
        &lbe, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        l_cur, _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, UNREACHABLE_BACKOFF));
    if (_PyMethodJit_BeEmitGuard(&lbe, is_unreach, due_bid) < 0) {
        return -1;
    }
    be_block(&lbe)->term = MJ_TERM_JUMP;
    be_block(&lbe)->succ[0] = cont_bid;

    _PyMethodJit_BeInit(be, m, cont_bid, w, phase, NULL);
    return m->failed ? -1 : 0;
}

/* Shared Unpack publish/retire epilogue: take temp source, duplicate all n
 * items from items[0..n-1] up front, close optional staging tuple first and
 * temp source second before overwriting destinations (so a dying source
 * iterable's __del__ sees exact element refcounts and pre-assignment locals,
 * and runs before old-target __del__s), then publish each destination home
 * and close its displaced owner sequentially. */
static void
be_emit_unpack_publish(MJBlockEmit *be, uint32_t w, int src_slot, int src_local,
                       int n, _PyJitRef items, _PyJitRef held_ref,
                       int32_t next_bid)
{
    const _PyIRWord *head = &be->m->words[w];
    _PyJitRef taken_src = _PyJIT_NO_REF;
    if (!src_local) {
        taken_src = _PyMethodJit_BeLoadHome(be, src_slot);
        _PyMethodJit_BeStoreHome(be, src_slot,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    }

    _PyJitRef new_refs[_PY_ROP_PARK];
    for (int k = 0; k < n; k++) {
        _PyJitRef item = _PyMethodJit_BeLoadAtOff(
            be, items, (int64_t)((size_t)k * sizeof(PyValue)), _PyJIT_REP_WORD);
        new_refs[k] = _PyMethodJit_BeDup(be, item);
    }

    if (held_ref != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(be, held_ref);
    }
    if (taken_src != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(be, taken_src);
    }
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        _PyJitRef old = _PyMethodJit_BeLoadHome(be, slot);
        _PyMethodJit_BeStoreHome(be, slot, new_refs[k]);
        _PyMethodJit_BeClose(be, old);
    }

    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;
}

static int
mj_unpack_all_dsts_local(const MJMethod *m, uint32_t w, int n)
{
    if ((m->code->co_flags & CO_OPTIMIZED) == 0) {
        return 0;
    }
    int nfixed = (int)m->exec->nfixed;
    const _PyIRWord *head = &m->words[w];
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        if (slot >= nfixed) {
            return 0;
        }
    }
    return 1;
}

/* Compact polymorphic unpack helper invoked via _PyJIT_OP_call_CValue0 when
 * a method exceeds its inline unpack expansion budget (or for wide/cold
 * unpacks with all-local destinations).  Handles exact tuples, exact lists,
 * and arbitrary iterables in one shared L1i-resident routine so repetitive
 * unpack functions avoid L1i blowup and tuple<->list recompile thrashing. */
static Py_NO_INLINE int
mj_unpack_one_slow(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   const _PyIRWord *head, PyValueBorrow src_v,
                   PyValue *slots, int n, int nhead, int fixed,
                   int mark_disturbed, int publish_ip_on_slow)
{
    if (publish_ip_on_slow) {
        frame->instr_ptr = (_PyInstr *)head;
    }
    if (!PyValue_IsObject(src_v)) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "cannot unpack non-iterable %.200s object",
                      PyValue_TYPE(src_v)->tp_name);
        return -1;
    }
    PyValue tmp_items[_PY_ROP_PARK];
    PyValue seq = PyValue_DUP(src_v);
    int ok = _PyEval_UnpackIterableValue(
        tstate, PyValue_AsKnownObjectBorrow(PyValue_Borrow(seq)),
        n, -1, tmp_items);
    PyValue_CLOSE(seq);
    if (!ok) {
        return -1;
    }
    int disturbed = 0;
    if ((head[0] & IR_F_LOCAL_B) == 0) {
        int src_slot = (int)IR_B(head[0]);
        PyValue taken = _PyFrame_TakeHome(frame, &slots[src_slot]);
        if (mark_disturbed && !disturbed) {
#ifdef Py_GIL_DISABLED
            _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
            frame->flags |= _PyFRAME_F_DISTURBED;
#endif
            disturbed = 1;
        }
        _PyValue_XCloseDraining(taken);
    }
    /* A local source rebound via f_locals during iteration can drop to
     * refcount 0 in PyValue_CLOSE(seq) above; drain before publishing dst 0. */
    if (Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate))) {
        if (mark_disturbed && !disturbed) {
#ifdef Py_GIL_DISABLED
            _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
            frame->flags |= _PyFRAME_F_DISTURBED;
#endif
            disturbed = 1;
        }
        _PyFinalizerQueue_Drain(tstate);
    }
    if (n == 0) {
        return 0;
    }
    for (int k = 0; k < n; k++) {
        int dst = _PyIR_SpanElementAt(head, nhead, fixed, k);
        PyValue o = slots[dst];
        slots[dst] = tmp_items[k];
        if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
            _PyValue_RestoreLast(o);
            if (mark_disturbed && !disturbed) {
#ifdef Py_GIL_DISABLED
                _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
                frame->flags |= _PyFRAME_F_DISTURBED;
#endif
                disturbed = 1;
            }
            _PyValue_XCloseDraining(o);
        }
    }
    return 0;
}

static Py_NO_INLINE void
mj_unpack_one_word_rest(_PyInterpreterFrame *frame, const _PyIRWord *head,
                        const PyValue *items, PyValue *slots, int n,
                        int nhead, int fixed, int k, PyValue last,
                        int mark_disturbed, int publish_ip_on_slow)
{
    _PyValue_RestoreLast(last);
    PyValue rem[_PY_ROP_PARK];
    for (int j = k + 1; j < n; j++) {
        rem[j - (k + 1)] = PyValue_DUP(items[j]);
    }
    if (publish_ip_on_slow) {
        frame->instr_ptr = (_PyInstr *)head;
    }
    if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
        frame->flags |= _PyFRAME_F_DISTURBED;
#endif
    }
    _PyValue_XCloseDraining(last);
    for (int j = k + 1; j < n; j++) {
        int dst = _PyIR_SpanElementAt(head, nhead, fixed, j);
        PyValue o = slots[dst];
        slots[dst] = rem[j - (k + 1)];
        _PyValue_XCloseDraining(o);
    }
}

static inline Py_ALWAYS_INLINE int
mj_unpack_one_word(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   const _PyIRWord *head, PyValueBorrow src_v,
                   PyValue *slots, int nhead, int fixed,
                   int mark_disturbed, int publish_ip_on_slow,
                   int known_local)
{
    int n = (int)IR_A(*head);
    assert(n >= 0 && n <= _PY_ROP_PARK);
    const PyValue *items = NULL;

    if (PyValue_IsObject(src_v)) {
        PyObject *obj = PyValue_AsKnownObjectBorrow(src_v);
        PyTypeObject *tp = Py_TYPE(obj);
        if (tp == &PyTuple_Type) {
            if (PyTuple_GET_SIZE(obj) == (Py_ssize_t)n) {
                items = _PyTuple_ITEMS(obj);
            }
        }
#ifndef Py_GIL_DISABLED
        else if (tp == &PyList_Type) {
            if (PyList_GET_SIZE(obj) == (Py_ssize_t)n) {
                items = _PyList_ITEMS(obj);
            }
        }
#endif
    }
    if (items == NULL) {
        return mj_unpack_one_slow(tstate, frame, head, src_v, slots, n,
                                  nhead, fixed, mark_disturbed,
                                  publish_ip_on_slow);
    }
    if (!known_local && (head[0] & IR_F_LOCAL_B) == 0) {
        PyValue tmp_items[_PY_ROP_PARK];
        for (int k = 0; k < n; k++) {
            tmp_items[k] = PyValue_DUP(items[k]);
        }
        int src_slot = (int)IR_B(head[0]);
        PyValue taken = _PyFrame_TakeHome(frame, &slots[src_slot]);
        _PyValue_XCloseDraining(taken);
        for (int k = 0; k < n; k++) {
            int dst = _PyIR_SpanElementAt(head, nhead, fixed, k);
            PyValue o = slots[dst];
            slots[dst] = tmp_items[k];
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
                _PyValue_RestoreLast(o);
                if (publish_ip_on_slow) {
                    frame->instr_ptr = (_PyInstr *)head;
                }
                if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
                    _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
                    frame->flags |= _PyFRAME_F_DISTURBED;
#endif
                }
                _PyValue_XCloseDraining(o);
            }
        }
        return 0;
    }
    if (n == 0) {
        return 0;
    }

    if (fixed == 0 && (nhead == 1 || nhead == 0)) {
        int k = 0;
        if (nhead == 1) {
            int d = (int)(head[0] >> 52);
            PyValue o = slots[d];
            slots[d] = PyValue_DUP(items[0]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, 0, o,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            k = 1;
        }
        const _PyIRWord *ow = head + 1;
        while (k + 4 <= n) {
            uint64_t w = (*ow++) >> 16;
            int d0 = (int)(w & IR_FIELD_MAX);
            int d1 = (int)((w >> 12) & IR_FIELD_MAX);
            int d2 = (int)((w >> 24) & IR_FIELD_MAX);
            int d3 = (int)((w >> 36) & IR_FIELD_MAX);
            PyValue o0 = slots[d0];
            slots[d0] = PyValue_DUP(items[k]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o0))) {
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k, o0,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            PyValue o1 = slots[d1];
            slots[d1] = PyValue_DUP(items[k + 1]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o1))) {
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k + 1, o1,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            PyValue o2 = slots[d2];
            slots[d2] = PyValue_DUP(items[k + 2]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o2))) {
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k + 2, o2,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            PyValue o3 = slots[d3];
            slots[d3] = PyValue_DUP(items[k + 3]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o3))) {
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k + 3, o3,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
            k += 4;
        }
        if (k < n) {
            uint64_t w = (*ow) >> 16;
            for (; k < n; k++, w >>= 12) {
                int d = (int)(w & IR_FIELD_MAX);
                PyValue o = slots[d];
                slots[d] = PyValue_DUP(items[k]);
                if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
                    mj_unpack_one_word_rest(frame, head, items, slots, n,
                                            nhead, fixed, k, o,
                                            mark_disturbed, publish_ip_on_slow);
                    return 0;
                }
            }
        }
    }
    else {
        for (int k = 0; k < n; k++) {
            int dst = _PyIR_SpanElementAt(head, nhead, fixed, k);
            PyValue o = slots[dst];
            slots[dst] = PyValue_DUP(items[k]);
            if (Py_UNLIKELY(_PyValue_DropNoDealloc(o))) {
                mj_unpack_one_word_rest(frame, head, items, slots, n,
                                        nhead, fixed, k, o,
                                        mark_disturbed, publish_ip_on_slow);
                return 0;
            }
        }
    }
    return 0;
}

static inline Py_ALWAYS_INLINE PyValue
mj_unpack_compact_impl(PyValueBorrow src_v, int mark_disturbed)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *frame = tstate->current_frame;
    const _PyIRWord *head = frame->instr_ptr;
    PyValue *slots = _PyFrame_Slots(frame);
    const _PyIRFormat *fmt = _PyIR_FormatOf(ROP_HANDLER_Unpack_Generic);
    int nhead = _PyIR_SpanHeadElements(fmt);
    int fixed = fmt->fixed_words;
    if (mj_unpack_one_word(tstate, frame, head, src_v, slots,
                           nhead, fixed, mark_disturbed, 0, 0) < 0)
    {
        return PyValue_NULL;
    }
    if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
        frame->flags |= _PyFRAME_F_DISTURBED;
#endif
    }
    return PyValue_None;
}

static inline Py_ALWAYS_INLINE PyValue
mj_unpack_compact_run_impl(const PyValue *args, int mark_disturbed)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *frame = tstate->current_frame;
    const _PyIRWord *head = frame->instr_ptr;
    Py_ssize_t count = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    PyValue *slots = _PyFrame_Slots(frame);
    const _PyIRFormat *fmt = _PyIR_FormatOf(ROP_HANDLER_Unpack_Generic);
    int nhead = _PyIR_SpanHeadElements(fmt);
    int fixed = fmt->fixed_words;
    for (Py_ssize_t r = 0; r < count; r++) {
        int n = (int)IR_A(*head);
        int src_slot = (int)IR_B(*head);
        if (mj_unpack_one_word(tstate, frame, head,
                               PyValue_Borrow(slots[src_slot]), slots,
                               nhead, fixed, mark_disturbed, 1, 1) < 0)
        {
            return PyValue_NULL;
        }
        /* Drain pending finalizers between logical unpack words so
         * displaced values' __del__ executes strictly before the next unpack
         * reads its source (matching per-word interpreter drain semantics). */
        if (Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate))) {
            frame->instr_ptr = (_PyInstr *)head;
#ifdef Py_GIL_DISABLED
            _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
            frame->flags |= _PyFRAME_F_DISTURBED;
#endif
            _PyFinalizerQueue_Drain(tstate);
        }
        int extra = n > nhead ? ((n - nhead + 3) >> 2) : 0;
        head += (size_t)(1 + fixed + extra);
    }
    if (mark_disturbed) {
#ifdef Py_GIL_DISABLED
        _Py_atomic_or_uint8(&frame->flags, _PyFRAME_F_DISTURBED);
#else
        frame->flags |= _PyFRAME_F_DISTURBED;
#endif
    }
    return PyValue_None;
}

static PyValue
mj_unpack_compact_disturb(PyValueBorrow src_v, const PyValue *args,
                          Py_ssize_t nargs, PyObject *kwnames)
{
    (void)args;
    (void)nargs;
    (void)kwnames;
    return mj_unpack_compact_impl(src_v, 1);
}

static PyValue
mj_unpack_compact_nodisturb(PyValueBorrow src_v, const PyValue *args,
                            Py_ssize_t nargs, PyObject *kwnames)
{
    (void)args;
    (void)nargs;
    (void)kwnames;
    return mj_unpack_compact_impl(src_v, 0);
}

static PyValue
mj_unpack_compact_run_disturb(PyValueBorrow src_v, const PyValue *args,
                              Py_ssize_t nargs, PyObject *kwnames)
{
    (void)src_v;
    (void)nargs;
    (void)kwnames;
    return mj_unpack_compact_run_impl(args, 1);
}

static PyValue
mj_unpack_compact_run_nodisturb(PyValueBorrow src_v, const PyValue *args,
                                Py_ssize_t nargs, PyObject *kwnames)
{
    (void)src_v;
    (void)nargs;
    (void)kwnames;
    return mj_unpack_compact_run_impl(args, 0);
}

static int
mj_unpack_dsts_may_be_pinned(const MJMethod *m, uint32_t w, int n)
{
    const _PyIRWord *head = &m->words[w];
    uint64_t rmask = m->local_read_mask;
    for (int k = 0; k < n; k++) {
        int slot = _PyIR_SpanElement(head, ROP_HANDLER_Unpack_Generic, k);
        if (slot < 64 && (rmask & (1ULL << slot)) != 0) {
            return 1;
        }
    }
    return 0;
}

#define MJ_UNPACK_COMPACT_MAX_RUN 64

static int
be_emit_unpack_compact(MJBlockEmit *be, uint32_t w, int src_slot,
                       int src_local, int n, int32_t next_bid)
{
    MJMethod *m = be->m;
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (failed_bid < 0) {
        return -1;
    }

    int disturb = mj_unpack_dsts_may_be_pinned(m, w, n);
    int run_count = 1;
    uint32_t run_end_w = w + (uint32_t)_PyIR_WordLength(m->words[w]);
    if (m->compact_unpack && src_local && !be_block(be)->is_cold) {
        int32_t host_bid = be->bid;
        while (run_count < MJ_UNPACK_COMPACT_MAX_RUN && run_end_w < m->nwords) {
            uint32_t u = run_end_w;
            if (!m->winfo[u].is_head || !m->winfo[u].lowered ||
                m->winfo[u].ebb_head != u ||
                m->winfo[u].is_leader || m->winfo[u].is_exc_handler ||
                m->winfo[u].buf_set2d_consumed || m->winfo[u].buf_in_lease_win ||
                m->winfo[u].viter_role != MJ_VITER_ROLE_NONE ||
                m->winfo[u].entry_block < 0)
            {
                break;
            }
            uint16_t uh = m->winfo[u].handler;
            if (uh != ROP_HANDLER_Unpack_Tuple &&
                uh != ROP_HANDLER_Unpack_List &&
                uh != ROP_HANDLER_Unpack_Generic)
            {
                break;
            }
            _PyIRWord uhead = m->words[u];
            if ((uhead & IR_F_LOCAL_B) == 0) {
                break;
            }
            int un = (int)IR_A(uhead);
            if (!mj_unpack_all_dsts_local(m, u, un)) {
                break;
            }
            int32_t u_bid = m->winfo[u].entry_block;
            _PyMethodJit_HoistBodyGate(m, (uint32_t)u_bid, host_bid);
            m->blocks[u_bid].no_ext_entry = 1;
            m->blocks[u_bid].is_cold = 1;
            m->blocks[u_bid].py_word = -1;
            m->blocks[u_bid].term = MJ_TERM_EXIT_INTERPRET;
            m->blocks[u_bid].u.exit.word = u;
            m->winfo[u].ebb_head = w;
            m->winfo[u].entry_block = -1;
            if (!disturb && mj_unpack_dsts_may_be_pinned(m, u, un)) {
                disturb = 1;
            }
            run_count++;
            run_end_w = u + (uint32_t)_PyIR_WordLength(uhead);
        }
    }

    int32_t ok_bid = next_bid;
    if (run_count > 1) {
        ok_bid = _PyMethodJit_TargetWordBlock(m, run_end_w);
        if (ok_bid < 0) {
            return -1;
        }
    }

    _PyJitRef v = _PyMethodJit_BeLoadHome(be, src_slot);
    _PyMethodJit_BePublishIp(be);

    MJBlock *cb = be_block(be);
    cb->term = MJ_TERM_CASES;
    cb->u.cases.ncases = 2;
    cb->u.cases.drain_after = 1;
    cb->u.cases.call_out_slot = _PyJIT_NO_REF;
    if (run_count > 1) {
        const void *helper = disturb
            ? (const void *)&mj_unpack_compact_run_disturb
            : (const void *)&mj_unpack_compact_run_nodisturb;
        cb->u.cases.call_op = _PyJIT_OP_call_CValue1;
        cb->u.cases.call_nargs = 3;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)helper);
        cb->u.cases.call_args[1] = v;
        cb->u.cases.call_args[2] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_WORD,
            (int64_t)_PyValue_IntBits((int64_t)run_count));
    }
    else {
        const void *helper = disturb
            ? (const void *)&mj_unpack_compact_disturb
            : (const void *)&mj_unpack_compact_nodisturb;
        cb->u.cases.call_op = _PyJIT_OP_call_CValue0;
        cb->u.cases.call_nargs = 2;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)helper);
        cb->u.cases.call_args[1] = v;
    }
    cb->succ[0] = ok_bid;
    cb->succ[1] = failed_bid;
    cb->u.cases.payload_slot[0] = -1;
    cb->u.cases.payload_slot[1] = -1;
    cb->u.cases.second_slot[0] = -1;
    cb->u.cases.second_slot[1] = -1;

    MJBlock *fb_blk = &m->blocks[failed_bid];
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = ROP_POINT_Unpack_Failed;
    fb_blk->u.exit_raise.use_frame_ip = (run_count > 1) ? 1 : 0;
    return m->failed ? -1 : 0;
}

#if defined(_Py_NO_GC_HEAD) && !defined(Py_TRACE_REFS) && !defined(Py_STATS)
/* Return 1 when Unpack.Tuple(2) at `bid` cannot receive a PEA-sinkable local
 * or inlined tuple allocation (e.g. direct resume from an out-of-line call or
 * dict.items() step), so inline refcnt-1 tuples[1] freelist recycle is safe
 * without interfering with PEA. */
static int
unpack_allow_inline_tuple2_recycle(const MJMethod *m, int32_t bid)
{
    int has_jump_pred = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->succ[0] == bid || b->succ[1] == bid || b->succ[2] == bid) {
            if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
                uint32_t h = IR_HANDLER(m->words[b->py_word]);
                if (h == ROP_HANDLER_ForIter_List ||
                    h == ROP_HANDLER_ForIter_Tuple ||
                    h == ROP_HANDLER_ForIter_Indexed) {
                    /* Elements yielded from a list/tuple/indexed sequence are
                     * owned by the container (refcnt >= 2), so inline refcnt-1
                     * recycle can never hit. */
                    return 0;
                }
            }
            if (b->term == MJ_TERM_CASES) {
                if (b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple) {
                    return 0;
                }
            }
            else {
                has_jump_pred = 1;
            }
        }
    }
    if (!has_jump_pred) {
        return 1;
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        if (b->term == MJ_TERM_CASES &&
            b->u.cases.call_op == _PyJIT_OP_obj_AllocTuple) {
            return 0;
        }
        if (b->ir != NULL) {
            for (uint32_t k = 0; k < b->ir->nins; k++) {
                uint16_t op = b->ir->ins[k].op;
                if (op == _PyJIT_OP_obj_AllocTuple) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

/* Inline refcnt-1 exact 2-tuple consumption for Unpack.Tuple(2): steal both
 * elements without INCREF/DECREF and push the tuple straight to
 * r12->freelists->tuples[1], skipping _Py_Dealloc / tuple_dealloc. */
static int
be_emit_unpack_tuple2_recycle(MJBlockEmit *be, uint32_t w, int src_slot,
                              _PyJitRef obj, int32_t next_bid)
{
    MJMethod *m = be->m;
    int32_t slow_pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_pub_bid < 0) {
        return -1;
    }

    MJTuple2Freelist fl;
    if (_PyMethodSpecial_GuardTuple2FreelistRecycle(be, obj, slow_pub_bid, &fl) < 0) {
        return -1;
    }

    /* Commit: steal ob_item[0..1], clear src_slot, push tuple to tuples[1]. */
    _PyJitRef elem0 = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
    _PyJitRef elem1 = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
    _PyMethodJit_BeStoreHome(be, src_slot,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    _PyMethodSpecial_CommitTuple2FreelistRecycle(be, obj, &fl);

    const _PyIRWord *whead = &m->words[w];
    int dst0 = _PyIR_SpanElement(whead, ROP_HANDLER_Unpack_Generic, 0);
    int dst1 = _PyIR_SpanElement(whead, ROP_HANDLER_Unpack_Generic, 1);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(be, dst0);
    _PyMethodJit_BeStoreHome(be, dst0, elem0);
    _PyMethodJit_BeClose(be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(be, dst1);
    _PyMethodJit_BeStoreHome(be, dst1, elem1);
    _PyMethodJit_BeClose(be, old1);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;

    /* Cold fallback when refcnt > 1, freelist full, or ref_tracer active. */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_pub_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&sbe, src_slot);
    _PyJitRef sobj = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    _PyJitRef sitems = _PyMethodJit_BeEmitBinop(
        &sbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, sobj,
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64,
                             (int64_t)offsetof(PyTupleObject, ob_item)));
    be_emit_unpack_publish(&sbe, w, src_slot, 0, 2, sitems,
                           _PyJIT_NO_REF, next_bid);
    return m->failed ? -1 : 0;
}
#endif

#if !defined(Py_GIL_DISABLED)
/* Fuse `ForIter.List` / `ForIter.Tuple` immediately followed by `Unpack.Tuple(2)`:
 * fetch ob_item[i] borrowed from the container, guard exact 2-tuple, and unpack
 * ob_item[0..1] directly into dst0/dst1 without DUP/Close or temp-slot churn on
 * the 2-tuple.  Non-2-tuple elements fall back to the original ForIter step
 * block (which still sees untouched tpl[0..2]) -> cold Unpack.Tuple -> miss. */
static int
try_fuse_foriter_seq_unpack2(MJMethod *m, uint32_t w, int src_slot,
                             int32_t bid, int32_t next_bid)
{
    if (w == 0 || m->tier == MJ_TIER_BASELINE || m->blocks[bid].is_cold ||
        m->winfo[w].ebb_head != w || m->winfo[w].is_exc_handler)
    {
        return 0;
    }
    uint32_t w0 = w - 1;
    if (!m->winfo[w0].is_head || !m->winfo[w0].lowered ||
        _PyIR_WordLength(m->words[w0]) != 1)
    {
        return 0;
    }
    uint16_t h0 = m->winfo[w0].handler;
    if (h0 != ROP_HANDLER_ForIter_List && h0 != ROP_HANDLER_ForIter_Tuple) {
        return 0;
    }
    if ((int)IR_A(m->words[w0]) != src_slot) {
        return 0;
    }
    int32_t w0_bid = m->winfo[w0].entry_block;
    if (w0_bid < 0 || m->blocks[w0_bid].is_cold ||
        !m->blocks[w0_bid].has_body_gate ||
        m->blocks[w0_bid].term != MJ_TERM_BRANCH)
    {
        return 0;
    }
    int32_t step_bid = m->blocks[w0_bid].succ[0];
    if (step_bid < 0 || (uint32_t)step_bid >= m->nblocks ||
        m->blocks[step_bid].term != MJ_TERM_JUMP ||
        m->blocks[step_bid].succ[0] != bid)
    {
        return 0;
    }
    for (uint32_t u = 0; u < m->nwords; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (_PyMethodJit_StaticTarget(m->words, u) == (int)w) {
            return 0;
        }
        u += ulen ? ulen : 1;
    }
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        const MJBlock *b = &m->blocks[bi];
        for (int s = 0; s < 3; s++) {
            if (b->succ[s] == bid && (int32_t)bi != step_bid) {
                return 0;
            }
            if (b->succ[s] == step_bid && (int32_t)bi != w0_bid) {
                return 0;
            }
        }
        for (uint16_t g = 0; g < b->nguards; g++) {
            if (b->guard_targets[g] == bid || b->guard_targets[g] == step_bid) {
                return 0;
            }
        }
    }
    int recv_slot = (int)IR_B(m->words[w0]);
    int cur_slot = recv_slot + 1;
    uint16_t hw = m->winfo[w].handler;
    int dst0 = _PyIR_SpanElement(&m->words[w], hw, 0);
    int dst1 = _PyIR_SpanElement(&m->words[w], hw, 1);
    if (dst0 == recv_slot || dst0 == cur_slot || dst0 == src_slot ||
        dst1 == recv_slot || dst1 == cur_slot || dst1 == src_slot)
    {
        return 0;
    }

    int32_t fused_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fused_bid < 0) {
        return -1;
    }
    _PyMethodJit_HoistBodyGate(m, (uint32_t)bid, w0_bid);
    m->blocks[bid].no_ext_entry = 1;
    m->blocks[bid].is_cold = 1;
    m->blocks[step_bid].is_cold = 1;
    m->blocks[w0_bid].succ[0] = fused_bid;

    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fused_bid, w0, MJ_FRAME_LIVE, NULL);
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&fbe, recv_slot);
    _PyJitRef recv_obj = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, recv);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&fbe, cur_slot);
    _PyJitRef idx = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_SIZE, cur);
    _PyJitRef elem = _PyMethodJit_BeLoadFieldIndexed(
        &fbe, recv_obj, idx,
        (h0 == ROP_HANDLER_ForIter_List) ? _PyJIT_FIELD_List_items
                                         : _PyJIT_FIELD_Tuple_items,
        _PyJIT_REP_WORD);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, elem);
    if (_PyMethodJit_BeEmitGuard(&fbe, is_obj, step_bid) < 0) {
        return -1;
    }
    _PyJitRef tup = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, elem);
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&fbe, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     step_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&fbe, _PyJIT_OP_arith_Eq, tsz,
                     _PyMethodJit_BeConst(&fbe, _PyJIT_REP_SIZE, 2),
                     step_bid) < 0) {
        return -1;
    }

    /* Commit: advance cursor, dup ob_item[0..1], publish dst0/dst1, clear src_slot */
    _PyJitRef e0 = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
    _PyJitRef e1 = _PyMethodJit_BeLoadFieldCached(
        &fbe, tup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
    _PyJitRef d0 = _PyMethodJit_BeDup(&fbe, e0);
    _PyJitRef d1 = _PyMethodJit_BeDup(&fbe, e1);
    _PyJitRef next_i = be_arith_i64(
        &fbe, _PyJIT_OP_arith_Add, idx,
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_I64, 1));
    _PyJitRef next_cur = _PyMethodJit_BeEmitUnary(
        &fbe, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, next_i);
    _PyMethodJit_BeStoreHome(&fbe, cur_slot, next_cur);
    _PyJitRef old_src = _PyMethodJit_BeLoadHome(&fbe, src_slot);
    _PyMethodJit_BeStoreHome(&fbe, src_slot,
                             _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, 0));
    fbe.py_word = w;
    _PyMethodJit_BeClose(&fbe, old_src);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(&fbe, dst0);
    _PyMethodJit_BeStoreHome(&fbe, dst0, d0);
    _PyMethodJit_BeClose(&fbe, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(&fbe, dst1);
    _PyMethodJit_BeStoreHome(&fbe, dst1, d1);
    _PyMethodJit_BeClose(&fbe, old1);
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = next_bid;
    return m->failed ? -1 : 1;
}
#endif

/* Unpack.Tuple / Unpack.List (GIL, n <= _PY_ROP_PARK): single hot block */
int
_PyMethodSpecial_ExpandUnpackSeq(MJMethod *m, uint32_t w, int is_list)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int n = (int)IR_A(head);
    int src_slot = (int)IR_B(head);
    int src_local = (head & IR_F_LOCAL_B) != 0;
    assert(n >= 0 && n <= _PY_ROP_PARK);

    int32_t bid = m->winfo[w].entry_block;
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    if (next_bid < 0) {
        return -1;
    }

    if ((m->compact_unpack || n > MJ_UNPACK_SINGLE_INLINE_MAX) &&
        mj_unpack_all_dsts_local(m, w, n))
    {
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
        return be_emit_unpack_compact(&be, w, src_slot, src_local, n, next_bid);
    }

    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    if (miss_bid < 0) {
        return -1;
    }

#if !defined(Py_GIL_DISABLED)
    if (!is_list && n == 2 && !src_local) {
        int fr = try_fuse_foriter_seq_unpack2(m, w, src_slot, bid, next_bid);
        if (fr < 0) {
            return -1;
        }
    }
#endif

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, src_slot);

    /* Guard 1: val.IsObject(v) */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, miss_bid) < 0) {
        return -1;
    }

    /* Guard 2: ob_type == &PyList_Type / &PyTuple_Type */
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef want_tp = _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)(is_list ? &PyList_Type : &PyTuple_Type));
    _PyJitRef tp_ok = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp, want_tp);
    if (_PyMethodJit_BeEmitGuard(&be, tp_ok, miss_bid) < 0) {
        return -1;
    }

    /* Guard 3: ob_size == n */
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, is_list ? _PyJIT_FIELD_List_size : _PyJIT_FIELD_Tuple_size,
        _PyJIT_REP_SIZE, -1);
    _PyJitRef want_sz = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n);
    _PyJitRef sz_ok = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, sz, want_sz);
    if (_PyMethodJit_BeEmitGuard(&be, sz_ok, miss_bid) < 0) {
        return -1;
    }

    /* Items pointer: list->ob_item or &tuple->ob_item[0] */
    _PyJitRef items;
    if (is_list) {
        items = _PyMethodJit_BeLoadFieldCached(
            &be, obj, _PyJIT_FIELD_List_items, _PyJIT_REP_PTR, -1);
    }
    else {
#if defined(_Py_NO_GC_HEAD) && !defined(Py_TRACE_REFS) && !defined(Py_STATS)
        if (n == 2 && !src_local && m->tier != MJ_TIER_BASELINE &&
            !m->blocks[bid].is_cold &&
            unpack_allow_inline_tuple2_recycle(m, bid))
        {
            return be_emit_unpack_tuple2_recycle(&be, w, src_slot, obj, next_bid);
        }
#endif
        items = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                 (int64_t)offsetof(PyTupleObject, ob_item)));
    }

    be_emit_unpack_publish(&be, w, src_slot, src_local, n, items,
                           _PyJIT_NO_REF, next_bid);
    return m->failed ? -1 : 0;
}

/* Unpack.Generic (standalone or cold miss_copy, n <= _PY_ROP_PARK):
 * inline fb.Tick, exact tuple/list fast paths (when hot), and
 * obj.UnpackIterable C helper fallback for arbitrary iterables / errors. */
int
_PyMethodSpecial_ExpandUnpackGeneric(MJMethod *m, uint32_t w, int32_t entry_bid,
                      uint8_t force_cold, int32_t due_bid)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int n = (int)IR_A(head);
    int src_slot = (int)IR_B(head);
    int src_local = (head & IR_F_LOCAL_B) != 0;
    assert(n >= 0 && n <= _PY_ROP_PARK);

    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    if (next_bid < 0) {
        return -1;
    }

    if ((m->compact_unpack || n > MJ_UNPACK_SINGLE_INLINE_MAX) &&
        mj_unpack_all_dsts_local(m, w, n))
    {
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
        return be_emit_unpack_compact(&be, w, src_slot, src_local, n, next_bid);
    }

    int32_t items_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t staged_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (items_bid < 0 || staged_bid < 0 || failed_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    int32_t iter_bid = entry_bid;

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    if (be_emit_fb_tick(&be, fb, due_bid) < 0) {
        return -1;
    }

    if (!force_cold) {
        int32_t list_bid = _PyMethodJit_NewBlock(m, -1, 0);
        iter_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (list_bid < 0 || iter_bid < 0) {
            return -1;
        }
        /* Fast path 1 (inline in entry): exact tuple of length n */
        _PyJitRef v = _PyMethodJit_BeLoadHome(&be, src_slot);
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, v);
        if (_PyMethodJit_BeEmitGuard(&be, is_obj, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef obj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, v);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef is_tuple = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
        if (_PyMethodJit_BeEmitGuard(&be, is_tuple, list_bid) < 0) {
            return -1;
        }
        _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
            &be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
        _PyJitRef tsz_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tsz,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n));
        if (_PyMethodJit_BeEmitGuard(&be, tsz_ok, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef titems = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                 (int64_t)offsetof(PyTupleObject, ob_item)));
        be_emit_unpack_publish(&be, w, src_slot, src_local, n, titems,
                               _PyJIT_NO_REF, next_bid);

        /* Fast path 2: exact list of length n */
        _PyMethodJit_BeInit(&be, m, list_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef lv = _PyMethodJit_BeLoadHome(&be, src_slot);
        _PyJitRef lobj = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, lv);
        _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef is_list = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ltp,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type));
        if (_PyMethodJit_BeEmitGuard(&be, is_list, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
        _PyJitRef lsz_ok = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, lsz,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n));
        if (_PyMethodJit_BeEmitGuard(&be, lsz_ok, iter_bid) < 0) {
            return -1;
        }
        _PyJitRef litems = _PyMethodJit_BeLoadFieldCached(
            &be, lobj, _PyJIT_FIELD_List_items, _PyJIT_REP_PTR, -1);
        be_emit_unpack_publish(&be, w, src_slot, src_local, n, litems,
                               _PyJIT_NO_REF, next_bid);

        _PyMethodJit_BeInit(&be, m, iter_bid, w, MJ_FRAME_LIVE, NULL);
    }

    /* Iterable fallback: call obj.UnpackIterable(source, n, &area) */
    _PyJitRef iv = _PyMethodJit_BeLoadHome(&be, src_slot);
    _PyJitRef cnt = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, (int64_t)n);
    _PyMethodJit_BePublishIp(&be);

    MJBlock *ib = be_block(&be);
    ib->term = MJ_TERM_CASES;
    ib->u.cases.call_op = _PyJIT_OP_obj_UnpackIterable;
    ib->u.cases.call_nargs = 2;
    ib->u.cases.ncases = 3;
    ib->u.cases.drain_after = 1;
    ib->u.cases.call_out_slot = _PyJIT_NO_REF;
    ib->u.cases.call_args[0] = iv;
    ib->u.cases.call_args[1] = cnt;
    ib->succ[0] = items_bid;
    ib->succ[1] = failed_bid;
    ib->succ[2] = staged_bid;
    ib->u.cases.payload_slot[0] = 0;
    ib->u.cases.payload_slot[1] = -1;
    ib->u.cases.payload_slot[2] = 0;
    ib->u.cases.second_slot[0] = -1;
    ib->u.cases.second_slot[1] = -1;
    ib->u.cases.second_slot[2] = -1;

    /* Case 0 (unheld items pointer) */
    _PyMethodJit_BeInit(&be, m, items_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef raw_items = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_PTR);
    be_emit_unpack_publish(&be, w, src_slot, src_local, n, raw_items,
                           _PyJIT_NO_REF, next_bid);

    /* Case 2 (staged tuple in held owner) */
    _PyMethodJit_BeInit(&be, m, staged_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef held = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_WORD);
    _PyJitRef staged_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, held);
    _PyJitRef staged_items = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, staged_obj,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                             (int64_t)offsetof(PyTupleObject, ob_item)));
    be_emit_unpack_publish(&be, w, src_slot, src_local, n, staged_items,
                           held, next_bid);

    /* Case 1 (error: py.Unpack.Failed keeps source in its home) */
    MJBlock *fb_blk = &m->blocks[failed_bid];
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = ROP_POINT_Unpack_Failed;
    fb_blk->u.exit_raise.use_frame_ip = 0;

    return m->failed ? -1 : 0;
}

static void
be_emit_binary_inline_publish(MJBlockEmit *be, int dst_slot,
                              int x_slot, int x_local,
                              int y_slot, int y_local,
                              _PyJitRef res, int32_t next_bid)
{
    int dst_cleared = (!x_local && dst_slot == x_slot) ||
                      (!y_local && dst_slot == y_slot);
    _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    if (!x_local && x_slot != dst_slot) {
        _PyMethodJit_BeStoreHome(be, x_slot, zword);
    }
    if (!y_local && y_slot != dst_slot) {
        _PyMethodJit_BeStoreHome(be, y_slot, zword);
    }
    if (dst_cleared) {
        _PyMethodJit_BeStoreHome(be, dst_slot, res);
    }
    else {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, res);
        _PyMethodJit_BeClose(be, old_dst);
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;
}

/* Binary.Generic / Add.Generic (standalone hot or compact cold miss_copy):
 * inline fb.Tick, compile-time-op-specialized int51 + float fast paths when
 * hot, and arith.BinaryOpValue (_PyEval_value_binary_op) fallback for general
 * objects / overflows / exceptions. */
int
_PyMethodSpecial_ExpandBinaryGeneric(MJMethod *m, uint32_t w, int is_add, int32_t entry_bid,
                      uint8_t force_cold, int32_t due_bid)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int x_slot = (int)IR_B(head);
    int y_slot = (int)IR_C(head);
    int x_local = (head & IR_F_LOCAL_B) != 0;
    int y_local = (head & IR_F_LOCAL_C) != 0;
    uint32_t nb_op = is_add ? ROP_NUMERIC_NB_ADD : (uint32_t)IR_D(head);
    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);

    const _PyJitNumericBinop *binop = force_cold ? NULL : _PyJit_NumericBinopInfo((int)nb_op);
    uint16_t int_op = binop != NULL ? binop->int_op : 0;
    int int_guard = binop != NULL ? binop->int_guard : 0;
    int int_checked = binop != NULL ? binop->int_checked : 0;
    uint16_t float_op = binop != NULL ? binop->float_op : 0;
    int float_checked = binop != NULL ? binop->float_checked : 0;
    uint8_t lookup_cold = (force_cold || int_op != 0 || float_op != 0) ? 1 : 0;

    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    int32_t result_bid = _PyMethodJit_NewBlock(m, -1, lookup_cold);
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (next_bid < 0 || result_bid < 0 || failed_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    if (be_emit_fb_tick(&be, fb, due_bid) < 0) {
        return -1;
    }

    int32_t lookup_bid = entry_bid;
    if (int_op != 0 || float_op != 0) {
        lookup_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (lookup_bid < 0) {
            return -1;
        }
        int both_paths = (int_op != 0 && float_op != 0);
        int32_t float_bid = both_paths ? _PyMethodJit_NewBlock(m, -1, 1) : lookup_bid;
        int32_t inline_pub_bid = both_paths ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
        if (float_bid < 0 || (both_paths && inline_pub_bid < 0)) {
            return -1;
        }

        if (int_op != 0) {
            _PyJitRef lx = _PyMethodJit_BeLoadHome(&be, x_slot);
            _PyJitRef ly = _PyMethodJit_BeLoadHome(&be, y_slot);
            _PyJitRef both_int = _PyMethodJit_BeEmitBinop(
                &be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, lx, ly);
            if (_PyMethodJit_BeEmitGuard(&be, both_int, float_bid) < 0) {
                return -1;
            }
            _PyJitRef a = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_IntScaled, _PyJIT_REP_SCALED, lx);
            _PyJitRef b = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_IntScaled, _PyJIT_REP_SCALED, ly);
            if (int_guard == 1) {
                _PyJitRef nz = _PyMethodJit_BeEmitBinop(
                    &be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
                    b, _PyMethodJit_BeConst(&be, _PyJIT_REP_SCALED, 0));
                if (_PyMethodJit_BeEmitGuard(&be, nz, lookup_bid) < 0) {
                    return -1;
                }
            }
            else if (int_guard == 2) {
                _PyJitRef ge = _PyMethodJit_BeEmitBinop(
                    &be, _PyJIT_OP_arith_Le, _PyJIT_REP_BOOL,
                    _PyMethodJit_BeConst(&be, _PyJIT_REP_SCALED, 0), b);
                if (_PyMethodJit_BeEmitGuard(&be, ge, lookup_bid) < 0) {
                    return -1;
                }
            }
            _PyJitRef s;
            if (int_checked) {
                _PyJitRef ab[2] = {a, b};
                s = be_emit_checked_op(&be, int_op, _PyJIT_REP_SCALED, ab, 2, lookup_bid);
            }
            else {
                s = _PyMethodJit_BeEmitBinop(&be, int_op, _PyJIT_REP_SCALED, a, b);
            }
            _PyJitRef res = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_FromIntScaled, _PyJIT_REP_WORD, s);
            if (both_paths) {
                _PyMethodJit_BeStoreTpl(&be, 0, res);
                be_block(&be)->term = MJ_TERM_JUMP;
                be_block(&be)->succ[0] = inline_pub_bid;
            }
            else {
                be_emit_binary_inline_publish(&be, dst_slot, x_slot, x_local,
                                              y_slot, y_local, res, next_bid);
            }
        }

        if (float_op != 0) {
            if (int_op != 0) {
                _PyMethodJit_BeInit(&be, m, float_bid, w, MJ_FRAME_LIVE, NULL);
            }
            _PyJitRef fx = _PyMethodJit_BeLoadHome(&be, x_slot);
            _PyJitRef fy = _PyMethodJit_BeLoadHome(&be, y_slot);
            _PyJitRef is_flt = _PyMethodJit_BeEmitBinop(
                &be, _PyJIT_OP_val_FloatOperands, _PyJIT_REP_BOOL, fx, fy);
            if (_PyMethodJit_BeEmitGuard(&be, is_flt, lookup_bid) < 0) {
                return -1;
            }
            _PyJitRef ad = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, fx);
            _PyJitRef bd = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, fy);
            _PyJitRef d;
            if (float_checked) {
                _PyJitRef ab[2] = {ad, bd};
                d = be_emit_checked_op(&be, float_op, _PyJIT_REP_F64, ab, 2, lookup_bid);
            }
            else {
                d = _PyMethodJit_BeEmitBinop(&be, float_op, _PyJIT_REP_F64, ad, bd);
            }
            _PyJitRef da[1] = {d};
            _PyJitRef res = be_emit_checked_op(&be, _PyJIT_OP_val_FloatWord,
                                               _PyJIT_REP_WORD, da, 1, lookup_bid);
            if (both_paths) {
                _PyMethodJit_BeStoreTpl(&be, 0, res);
                be_block(&be)->term = MJ_TERM_JUMP;
                be_block(&be)->succ[0] = inline_pub_bid;
            }
            else {
                be_emit_binary_inline_publish(&be, dst_slot, x_slot, x_local,
                                              y_slot, y_local, res, next_bid);
            }
        }

        if (both_paths) {
            _PyMethodJit_BeInit(&be, m, inline_pub_bid, w, MJ_FRAME_LIVE, NULL);
            _PyJitRef res = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_WORD);
            be_emit_binary_inline_publish(&be, dst_slot, x_slot, x_local,
                                          y_slot, y_local, res, next_bid);
        }

        _PyMethodJit_BeInit(&be, m, lookup_bid, w, MJ_FRAME_LIVE, NULL);
    }

    /* General lookup: call arith.BinaryOpValue(nb_op, x, y) */
    _PyJitRef op_ref = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, (int64_t)nb_op);
    _PyJitRef lhs = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef rhs = _PyMethodJit_BeLoadHome(&be, y_slot);
    _PyMethodJit_BePublishIp(&be);

    MJBlock *lb = be_block(&be);
    lb->term = MJ_TERM_CASES;
    lb->u.cases.call_op = _PyJIT_OP_arith_BinaryOpValue;
    lb->u.cases.call_nargs = 3;
    lb->u.cases.ncases = 2;
    lb->u.cases.drain_after = 1;
    lb->u.cases.call_out_slot = _PyJIT_NO_REF;
    lb->u.cases.call_args[0] = op_ref;
    lb->u.cases.call_args[1] = lhs;
    lb->u.cases.call_args[2] = rhs;
    lb->succ[0] = result_bid;
    lb->succ[1] = failed_bid;
    lb->u.cases.payload_slot[0] = 0;
    lb->u.cases.payload_slot[1] = -1;
    lb->u.cases.second_slot[0] = -1;
    lb->u.cases.second_slot[1] = -1;

    /* Result: take temp operands, publish dst, close taken temps + old dst */
    _PyMethodJit_BeInit(&be, m, result_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_WORD);
    _PyJitRef zword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef taken_x = _PyJIT_NO_REF;
    _PyJitRef taken_y = _PyJIT_NO_REF;
    if (!x_local) {
        taken_x = _PyMethodJit_BeLoadHome(&be, x_slot);
        _PyMethodJit_BeStoreHome(&be, x_slot, zword);
    }
    if (!y_local && (x_local || y_slot != x_slot)) {
        taken_y = _PyMethodJit_BeLoadHome(&be, y_slot);
        _PyMethodJit_BeStoreHome(&be, y_slot, zword);
    }
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, res);
    if (taken_y != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_y);
    }
    if (taken_x != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&be, taken_x);
    }
    _PyMethodJit_BeClose(&be, old_dst);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    /* Failed: retire temporary operands [y, x] before raising */
    _PyMethodJit_BeInit(&be, m, failed_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef fzword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef to_close[2];
    int nc = 0;
    if (!y_local) {
        to_close[nc++] = _PyMethodJit_BeLoadHome(&be, y_slot);
        _PyMethodJit_BeStoreHome(&be, y_slot, fzword);
    }
    if (!x_local && (y_local || x_slot != y_slot)) {
        to_close[nc++] = _PyMethodJit_BeLoadHome(&be, x_slot);
        _PyMethodJit_BeStoreHome(&be, x_slot, fzword);
    }
    _PyMethodJit_BeEmitNodrainClosesPreservingExc(&be, to_close, nc, 1);
    MJBlock *fb_blk = be_block(&be);
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = is_add ? ROP_POINT_Add_OpFailed : ROP_POINT_Binary_OpFailed;
    fb_blk->u.exit_raise.use_frame_ip = 0;

    return m->failed ? -1 : 0;
}

static void
be_emit_unary_inline_publish(MJBlockEmit *be, int dst_slot,
                             int x_slot, int x_local,
                             _PyJitRef res, int32_t next_bid)
{
    int dst_cleared = (!x_local && dst_slot == x_slot);
    if (!x_local && x_slot != dst_slot) {
        _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
        _PyMethodJit_BeStoreHome(be, x_slot, zword);
    }
    if (dst_cleared) {
        _PyMethodJit_BeStoreHome(be, dst_slot, res);
    }
    else {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, res);
        _PyMethodJit_BeClose(be, old_dst);
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = next_bid;
}

/* Fast hot-path specialization for Unary.Generic(NEGATIVE): keeps both
 * inline float and inline int negation hot without cross-block TplLoad
 * (so dom can fold the type test) and marks the general arith.UnaryOp
 * fallback cold so PEA and LICM can optimize across `-x`. */
int
_PyMethodSpecial_ExpandUnaryNegFast(MJMethod *m, uint32_t w,
                                    int32_t entry_bid, MJBlockEmit *ebb_be)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int x_slot = (int)IR_B(head);
    int x_local = (head & IR_F_LOCAL_B) != 0;

    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + wlen);
    int32_t float_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t int_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t slots_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t result_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t failed_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (next_bid < 0 || float_bid < 0 || int_bid < 0 ||
        slots_bid < 0 || result_bid < 0 || failed_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    MJBlockEmit be;
    if (ebb_be != NULL) {
        be = *ebb_be;
        be.py_word = w;
        be.frame_phase = MJ_FRAME_LIVE;
        if (be.ebb != NULL) {
            _PyMethodJit_EbbClearTpl(be.ebb);
        }
    }
    else {
        _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    }

    _PyJitRef v = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef is_flt = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_val_BothInlineFloat, _PyJIT_REP_BOOL, v, v);
    MJBlock *eb = be_block(&be);
    eb->term = MJ_TERM_BRANCH;
    eb->u.branch.cond = is_flt;
    eb->succ[0] = float_bid;
    eb->succ[1] = int_bid;
    if (ebb_be != NULL) {
        *ebb_be = be;
    }

    /* Hot inline float negation */
    _PyMethodJit_BeInit(&be, m, float_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef fv = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef d = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsDouble, _PyJIT_REP_F64, fv);
    _PyJitRef nd = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_arith_NegDouble, _PyJIT_REP_F64, d);
    _PyJitRef nd_arg[1] = {nd};
    _PyJitRef fres = be_emit_checked_op(
        &be, _PyJIT_OP_val_FloatWord, _PyJIT_REP_WORD, nd_arg, 1, slots_bid);
    be_emit_unary_inline_publish(&be, dst_slot, x_slot, x_local, fres, next_bid);

    /* Hot inline int negation */
    _PyMethodJit_BeInit(&be, m, int_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef iv = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, iv, iv);
    if (_PyMethodJit_BeEmitGuard(&be, is_int, slots_bid) < 0) {
        return -1;
    }
    _PyJitRef s = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IntScaled, _PyJIT_REP_SCALED, iv);
    _PyJitRef s_arg[1] = {s};
    _PyJitRef ns = be_emit_checked_op(
        &be, _PyJIT_OP_arith_NegChecked, _PyJIT_REP_SCALED, s_arg, 1, slots_bid);
    _PyJitRef ires = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromIntScaled, _PyJIT_REP_WORD, ns);
    be_emit_unary_inline_publish(&be, dst_slot, x_slot, x_local, ires, next_bid);

    /* Cold fallback: arith.UnaryOp(NEGATIVE, xo) */
    _PyMethodJit_BeInit(&be, m, slots_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef xv = _PyMethodJit_BeLoadHome(&be, x_slot);
    _PyJitRef xo;
    if (x_local) {
        xo = _PyMethodJit_BeDup(&be, xv);
    }
    else {
        _PyJitRef zword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
        _PyMethodJit_BeStoreHome(&be, x_slot, zword);
        xo = xv;
    }
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef op_ref = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_I64, (int64_t)ROP_UNARYOP_NEGATIVE);
    MJBlock *sb = be_block(&be);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_arith_UnaryOp;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 1;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = op_ref;
    sb->u.cases.call_args[1] = xo;
    sb->succ[0] = result_bid;
    sb->succ[1] = failed_bid;
    sb->u.cases.payload_slot[0] = 0;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, result_bid, w, MJ_FRAME_IP_PUBLISHED, NULL);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(&be, 0, _PyJIT_REP_WORD);
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, res);
    _PyMethodJit_BeClose(&be, old_dst);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    MJBlock *fb_blk = &m->blocks[failed_bid];
    fb_blk->term = MJ_TERM_EXIT_RAISE;
    fb_blk->u.exit_raise.word = w;
    fb_blk->u.exit_raise.entry = ROP_POINT_Unary_Failed;
    fb_blk->u.exit_raise.use_frame_ip = 0;

    return m->failed ? -1 : 0;
}


int
_PyMethodSpecial_ResolveConstOrHintWord(const MJInlineSite *site, const MJBlockEmit *be,
                           _PyJitRef ref, int slot,
                           int64_t *out_word, int *out_from_hint,
                           int *out_hint_builtin)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (ref < ir->nins && ir->ins[ref].op == _PyJIT_OP_trace_Const &&
        ir->ins[ref].rep == _PyJIT_REP_WORD) {
        *out_word = ir->ins[ref].imm;
        *out_from_hint = 0;
        *out_hint_builtin = 0;
        return 1;
    }
    if (site->ic != NULL) {
        if (_PyMethodInline_ConstWord(site->ic, slot, out_word)) {
            *out_from_hint = 0;
            *out_hint_builtin = 0;
            return 1;
        }
        return 0;
    }
    if (be->ebb != NULL && slot >= 0 && slot < MJ_EBB_MAX_SLOTS &&
        (be->ebb->baked_hint_mask & (UINT64_C(1) << slot))) {
        *out_word = be->ebb->baked_hint_val[slot];
        *out_from_hint = 1;
        *out_hint_builtin = be->ebb->baked_hint_builtin[slot];
        return 1;
    }
    return 0;
}

int
_PyMethodSpecial_EmitBakedHintGuard(MJBlockEmit *be, _PyJitRef val_ref, int64_t hint_word,
                      int is_builtin, int need_cell_guard, int32_t fallback_bid)
{
    MJMethod *m = be->m;
    if (need_cell_guard) {
        MJDictCell *cell = is_builtin ? m->builtins_cell : m->globals_cell;
        if (cell == NULL) {
            return -1;
        }
        _PyJitRef vptr = _PyMethodJit_BeConst(
            be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&cell->valid);
        _PyJitRef vbyte = _PyMethodJit_BeLoadU8At(be, vptr, 0);
        _PyJitRef vok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL,
            vbyte, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
        if (_PyMethodJit_BeEmitGuard(be, vok, fallback_bid) < 0) {
            return -1;
        }
    }
    _PyJitRef eq = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        val_ref, _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, hint_word));
    return _PyMethodJit_BeEmitGuard(be, eq, fallback_bid);
}


#if SIZEOF_VOID_P > 4 && defined(_Py_COMPACT_ASCII_OBJECT) && !defined(WORDS_BIGENDIAN)
/* Shared Method-JIT 1-char ASCII bitmap check matching Objects/setobject.c
 * (MASK128 in so->smalltable[0..1], MASK64 in so->finger).  On entry, `so`
 * is a known PySetObject* and `ko` is an exact PyUnicodeObject*.  Terminates
 * `be` by jumping to yes_bid/no_bid if the bitmap is ready, or guarding to
 * probe0_bid if the set is not bitmap-ready. */
int
_PyMethodSpecial_EmitSetAsciiBitmapFastpath(MJMethod *m, uint32_t py_word,
                                            MJFramePhase phase,
                                            uint16_t *next_slot,
                                            MJBlockEmit *be,
                                            _PyJitRef so, _PyJitRef ko,
                                            int32_t yes_bid, int32_t no_bid,
                                            int32_t probe0_bid)
{
    static_assert(sizeof(PyASCIIObject) == 32,
                  "Set ASCII fast path assumes 32B PyASCIIObject");
    _PyJitRef sflags = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Set_flags, _PyJIT_REP_I64, -1);
    _PyJitRef state = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, sflags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_SET_ASCII_STATE_MASK));
    _PyJitRef rbit = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, state,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)_Py_SET_ASCII_STATE_READY_BIT));
    _PyJitRef is_ready = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, rbit,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    if (_PyMethodJit_BeEmitGuard(be, is_ready, probe0_bid) < 0) {
        return -1;
    }

    /* Any non-1-char or non-compact-ASCII str cannot match a MASK64/MASK128 set. */
    _PyJitRef klen = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    _PyJitRef len1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        klen, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    if (_PyMethodJit_BeEmitGuard(be, len1, no_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(be, ko, no_bid) < 0) {
        return -1;
    }

    uint16_t tpl_base = 0;
    int32_t m128_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t m64_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (m128_bid < 0 || m64_bid < 0 ||
        !special_try_alloc_tpl(m, next_slot, 2, &tpl_base)) {
        m->failed = 1;
        return -1;
    }
    int16_t so_slot = (int16_t)tpl_base;
    int16_t ch_slot = (int16_t)(tpl_base + 1u);
    _PyJitRef ch = _PyMethodJit_BeLoadU8At(be, ko, (int64_t)sizeof(PyASCIIObject));
    _PyMethodJit_BeStoreTpl(be, (uint16_t)so_slot, so);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ch_slot, ch);
    _PyJitRef is_m128 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, state,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)_Py_SET_ASCII_STATE_MASK128));
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_m128;
    be_block(be)->succ[0] = m128_bid;
    be_block(be)->succ[1] = m64_bid;

    /* MASK128: 128-bit bitmap in so->smalltable[0..1] (2 uint64_t words) */
    MJBlockEmit b128;
    _PyMethodJit_BeInit(&b128, m, m128_bid, py_word, phase, NULL);
    _PyJitRef s128 = _PyMethodJit_BeLoadTpl(&b128, (uint16_t)so_slot, _PyJIT_REP_PTR);
    _PyJitRef c128 = _PyMethodJit_BeLoadTpl(&b128, (uint16_t)ch_slot, _PyJIT_REP_I64);
    MJIntrinsicSinkCtx sctx128 = { .be = &b128, .fallback_bid = no_bid };
    _PyJitEmitSink sink128 = mj_make_intrinsic_sink(&sctx128);
    _PyJitRef hit128 = _PyJitIntrinsic_EmitSetAsciiMask128Bit(&sink128, s128, c128);
    be_block(&b128)->term = MJ_TERM_BRANCH;
    be_block(&b128)->u.branch.cond = hit128;
    be_block(&b128)->succ[0] = yes_bid;
    be_block(&b128)->succ[1] = no_bid;

    /* MASK64 (cold): if ch >= 64 -> no_bid; else (so->finger >> ch) & 1 */
    MJBlockEmit b64;
    _PyMethodJit_BeInit(&b64, m, m64_bid, py_word, phase, NULL);
    _PyJitRef s64 = _PyMethodJit_BeLoadTpl(&b64, (uint16_t)so_slot, _PyJIT_REP_PTR);
    _PyJitRef c64 = _PyMethodJit_BeLoadTpl(&b64, (uint16_t)ch_slot, _PyJIT_REP_I64);
    _PyJitRef lt64 = _PyMethodJit_BeEmitBinop(
        &b64, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
        c64, _PyMethodJit_BeConst(&b64, _PyJIT_REP_I64, 64));
    if (_PyMethodJit_BeEmitGuard(&b64, lt64, no_bid) < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx sctx64 = { .be = &b64, .fallback_bid = no_bid };
    _PyJitEmitSink sink64 = mj_make_intrinsic_sink(&sctx64);
    _PyJitRef hit64 = _PyJitIntrinsic_EmitSetAsciiMask64Bit(&sink64, s64, c64);
    be_block(&b64)->term = MJ_TERM_BRANCH;
    be_block(&b64)->u.branch.cond = hit64;
    be_block(&b64)->succ[0] = yes_bid;
    be_block(&b64)->succ[1] = no_bid;
    return m->failed ? -1 : 0;
}
#endif

/* Note: Runtime SetContains probe 0..1 lives in Python/register_ops/tests.rop
 * (obj.SetContainsFast), shared across Interpreter, JIT-M, and JIT-T. */

/* ---- Profile-directed container specialization planning ---- */

static const _PyFbHeader *
site_lookup_fb(const MJInlineSite *site, const _PyFbHeader *fh)
{
    if (fh != NULL) {
        return fh;
    }
    if (site == NULL || site->words == NULL) {
        return NULL;
    }
    const _PyIRFormat *fmt = _PyIR_FormatOf(site->handler);
    if (fmt->fb == _PyIR_LOC_NONE) {
        return NULL;
    }
    _PyIRWord word = site->words[site->word_idx];
    uint32_t fb_idx = IR_FB_SHARED;
    switch (fmt->fb) {
        case _PyIR_LOC_A: fb_idx = (uint32_t)IR_A(word); break;
        case _PyIR_LOC_B: fb_idx = (uint32_t)IR_B(word); break;
        case _PyIR_LOC_C: fb_idx = (uint32_t)IR_C(word); break;
        case _PyIR_LOC_D: fb_idx = (uint32_t)IR_D(word); break;
        default: return NULL;
    }
    if (fb_idx == IR_FB_SHARED) {
        return NULL;
    }
    return _PyIR_FbEntry(site->words, fb_idx);
}

static MJContainerShape
mj_read_container_shape(const MJInlineSite *site, const _PyFbHeader *fh,
                        uint8_t cur_cold, MJContainerOpKind op_kind)
{
    const _PyFbHeader *resolved = site_lookup_fb(site, fh);
    uint32_t raw = _PyFb_ContainerShape(resolved);
    MJMethod *m = site != NULL ? site->m : NULL;
    uint8_t in_loop = (m != NULL && site->py_word < m->nwords &&
                       m->winfo[site->py_word].in_loop) ? 1 : 0;
    MJContainerShape sh = {
        .raw_bits = raw,
        .key_mask = (uint8_t)(raw & _Py_FB_CSHAPE_KEY_MASK),
        .idx_mask = (uint8_t)((raw & _Py_FB_CSHAPE_IDX_MASK) >> 4),
        .dk_mask = (uint8_t)((raw & _Py_FB_CSHAPE_DK_MASK) >> 7),
        .in_loop = in_loop,
        .is_cold = cur_cold ? 1 : 0,
        .op_kind = (uint8_t)op_kind,
    };
    return sh;
}

/* Compute a budgeted, profile-directed specialization plan BEFORE emitting any
 * CFG blocks.  Monomorphic observed key kinds, dict index widths, and dict
 * layouts emit only their dominant fast path in .hot and route unexpected
 * shapes to a single shared helper fallback. */
static MJContainerPlan
mj_plan_container_op(const MJContainerShape *sh, MJDictKeyKind static_kkind)
{
    MJContainerPlan p = {
        .key_plan = MJ_CKEY_POLY_STR_INT,
        .hot_width = MJ_CDICT_W_U8,
        .dk_layout = MJ_CDICT_DK_ANY,
        .emit_u16_sibling = 1,
        .u16_cold = 1,
        .emit_u32_sibling = 0,
        .u32_cold = 1,
        .emit_probe1 = 0,
        .probe1_cold = 1,
        .emit_ptr_cold = 0,
        .secondary_cold = 1,
    };

    if (sh->op_kind == MJ_COP_DICT_ITER) {
        if (sh->dk_mask == 4u) {
            p.dk_layout = MJ_CDICT_DK_SPLIT;
        }
        else if (sh->dk_mask == 1u) {
            p.dk_layout = MJ_CDICT_DK_UNICODE;
        }
        else if (sh->dk_mask == 2u) {
            p.dk_layout = MJ_CDICT_DK_GENERAL;
        }
        else {
            p.dk_layout = MJ_CDICT_DK_ANY;
            p.secondary_cold = 1;
        }
        return p;
    }

    if (sh->op_kind == MJ_COP_SET_CONTAINS) {
        if (sh->key_mask != 0 &&
            (sh->key_mask & _Py_FB_CSHAPE_KEY_INT51) == 0)
        {
            p.key_plan = MJ_CKEY_NONE;
        }
        else {
            p.key_plan = MJ_CKEY_INT51;
        }
        return p;
    }

    if (sh->op_kind == MJ_COP_SET_ADD) {
        if (static_kkind == MJ_DKEY_CONST_STR) {
            p.key_plan = MJ_CKEY_STR;
        }
        else if (static_kkind == MJ_DKEY_CONST_INT ||
                 static_kkind == MJ_DKEY_KNOWN_INT)
        {
            p.key_plan = MJ_CKEY_INT51;
        }
        else if (static_kkind == MJ_DKEY_UNSUPPORTED ||
                 static_kkind == MJ_DKEY_CONST_PTR)
        {
            p.key_plan = MJ_CKEY_NONE;
        }
        else if (sh->key_mask == _Py_FB_CSHAPE_KEY_STR) {
            p.key_plan = MJ_CKEY_STR;
        }
        else if (sh->key_mask == _Py_FB_CSHAPE_KEY_INT51) {
            p.key_plan = MJ_CKEY_INT51;
        }
        else if (sh->key_mask != 0 &&
                 (sh->key_mask & (_Py_FB_CSHAPE_KEY_STR |
                                  _Py_FB_CSHAPE_KEY_INT51)) == 0)
        {
            p.key_plan = MJ_CKEY_NONE;
        }
        else {
            p.key_plan = MJ_CKEY_POLY_STR_INT;
            p.secondary_cold = 1;
        }
        return p;
    }

    /* Dict GET / CONTAINS / STORE */
    int is_store = (sh->op_kind == MJ_COP_DICT_STORE);
    int is_get = (sh->op_kind == MJ_COP_DICT_GET);

    /* Combined-table probe0 always fails ma_values == NULL on split dicts. */
    if (sh->dk_mask == 4u) {
        p.key_plan = MJ_CKEY_NONE;
        return p;
    }

    if (static_kkind == MJ_DKEY_CONST_STR) {
        p.key_plan = MJ_CKEY_STR;
    }
    else if (static_kkind == MJ_DKEY_CONST_INT ||
             static_kkind == MJ_DKEY_KNOWN_INT)
    {
        p.key_plan = MJ_CKEY_INT51;
    }
    else if (static_kkind == MJ_DKEY_CONST_PTR) {
        p.key_plan = MJ_CKEY_PTR;
    }
    else if (static_kkind == MJ_DKEY_UNSUPPORTED) {
        p.key_plan = MJ_CKEY_NONE;
        return p;
    }
    else {
        uint8_t km = sh->key_mask;
        if (km == _Py_FB_CSHAPE_KEY_OTHER) {
            p.key_plan = MJ_CKEY_NONE;
            return p;
        }
        else if (km == _Py_FB_CSHAPE_KEY_STR) {
            p.key_plan = MJ_CKEY_STR;
        }
        else if (km == _Py_FB_CSHAPE_KEY_INT51) {
            p.key_plan = MJ_CKEY_INT51;
        }
        else if (km == _Py_FB_CSHAPE_KEY_PTR) {
            p.key_plan = is_store ? MJ_CKEY_NONE : MJ_CKEY_PTR;
            if (p.key_plan == MJ_CKEY_NONE) {
                return p;
            }
        }
        else if (km == (_Py_FB_CSHAPE_KEY_STR | _Py_FB_CSHAPE_KEY_INT51)) {
            p.key_plan = MJ_CKEY_POLY_STR_INT;
            p.secondary_cold = 1;
            p.emit_ptr_cold = 0;
        }
        else if (km == 0) {
            p.key_plan = MJ_CKEY_POLY_STR_INT;
            p.secondary_cold = 1;
            p.emit_ptr_cold = (!is_store && sh->in_loop && !sh->is_cold) ? 1 : 0;
        }
        else {
            /* Megamorphic or mixed with OTHER: keep at most one primary fast path. */
            if (km & _Py_FB_CSHAPE_KEY_STR) {
                p.key_plan = MJ_CKEY_STR;
            }
            else if (km & _Py_FB_CSHAPE_KEY_INT51) {
                p.key_plan = MJ_CKEY_INT51;
            }
            else if (!is_store && (km & _Py_FB_CSHAPE_KEY_PTR)) {
                p.key_plan = MJ_CKEY_PTR;
            }
            else {
                p.key_plan = MJ_CKEY_NONE;
                return p;
            }
        }
    }

    if (is_store) {
        p.hot_width = MJ_CDICT_W_U8;
        p.emit_u16_sibling = 1;
        p.u16_cold = ((sh->idx_mask & (2u | 4u)) != 0 ||
                      (sh->idx_mask == 0 && p.key_plan == MJ_CKEY_INT51 &&
                       sh->in_loop))
            ? sh->is_cold : 1;
        p.emit_u32_sibling = (sh->idx_mask & 4u) != 0 ? 1 : 0;
        p.u32_cold = 1;
        p.emit_probe1 = 0;
        p.probe1_cold = 1;
        return p;
    }

    int can_probe1 = (p.key_plan != MJ_CKEY_PTR);
    if (p.key_plan == MJ_CKEY_PTR) {
        /* Pointer-hash fast path assumes log2 < 16 (u8/u16 only). */
        if (sh->idx_mask == 4u) {
            p.key_plan = MJ_CKEY_NONE;
            return p;
        }
        p.hot_width = (sh->idx_mask == 2u) ? MJ_CDICT_W_U16 : MJ_CDICT_W_U8;
        p.emit_u16_sibling = (p.hot_width == MJ_CDICT_W_U8) ? 1 : 0;
        p.u16_cold = 1;
        p.emit_u32_sibling = 0;
        p.emit_probe1 = 0;
        p.probe1_cold = 1;
        return p;
    }
    if (sh->idx_mask == 4u) {
        /* Monomorphic u32 (dk_log2_size >= 16): probe u32 directly in .hot. */
        p.hot_width = MJ_CDICT_W_U32;
        p.emit_u16_sibling = 0;
        p.emit_u32_sibling = 0;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = (sh->in_loop && !sh->is_cold && is_get) ? 0 : 1;
    }
    else if (sh->idx_mask == 2u) {
        /* Monomorphic u16 (8 <= dk_log2_size <= 15): probe u16 directly in .hot. */
        p.hot_width = MJ_CDICT_W_U16;
        p.emit_u16_sibling = 0;
        p.emit_u32_sibling = (sh->in_loop && !sh->is_cold) ? 1 : 0;
        p.u32_cold = 1;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = (sh->in_loop && !sh->is_cold && is_get) ? 0 : 1;
    }
    else if (sh->idx_mask == 1u) {
        /* Monomorphic u8 (dk_log2_size <= 7): probe u8 in .hot, keep u16 cold. */
        p.hot_width = MJ_CDICT_W_U8;
        p.emit_u16_sibling = 1;
        p.u16_cold = 1;
        p.emit_u32_sibling = (sh->in_loop && !sh->is_cold) ? 1 : 0;
        p.u32_cold = 1;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = 1;
    }
    else if ((sh->idx_mask & 4u) != 0) {
        /* Polymorphic widths including u32: prioritize u32 hot + fallback. */
        p.hot_width = MJ_CDICT_W_U32;
        p.emit_u16_sibling = 0;
        p.emit_u32_sibling = 0;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = 1;
    }
    else {
        /* Unobserved (0) or polymorphic u8|u16: u8 hot + u16 cold (unless u8|u16 loop). */
        p.hot_width = MJ_CDICT_W_U8;
        p.emit_u16_sibling = 1;
        p.u16_cold = (((sh->idx_mask == (1u | 2u)) ||
                       (sh->idx_mask == 0 && p.key_plan == MJ_CKEY_INT51)) &&
                      sh->in_loop && !sh->is_cold && is_get)
            ? 0 : 1;
        p.emit_u32_sibling = (sh->in_loop && !sh->is_cold) ? 1 : 0;
        p.u32_cold = 1;
        p.emit_probe1 = can_probe1 ? 1 : 0;
        p.probe1_cold = 1;
    }
    return p;
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
/* Shared inline set.add(k) / SET_ADD probe 0..1 for exact str & inline int51
 * keys on an exact PySetObject.  Slot-0 and slot-1 empty inserts share one
 * CommitEmpty block via ep_tpl so probe-1 never duplicates the commit sequence. */
static int
emit_set_add_linear_probe01(const MJInlineSite *site, uint16_t tpl_base,
                            MJBlockEmit *be, _PyJitRef so, _PyJitRef key_val,
                            _PyJitRef hash, int take_key, int is_int51,
                            int32_t ok_bid, int16_t ok_pslot,
                            int32_t fallback_bid)
{
    static_assert(sizeof(setentry) == 16,
                  "Set add probe01 assumes 16-byte setentry");
    MJMethod *m = site->m;
    MJFramePhase phase = be->frame_phase;
    uint8_t blk_cold = be_block(be)->is_cold;
    int32_t hit_bid = _PyMethodJit_NewBlock(m, -1, blk_cold);
    int32_t miss0_bid = _PyMethodJit_NewBlock(m, -1, blk_cold);
    int32_t ins_bid = _PyMethodJit_NewBlock(m, -1, blk_cold);
    int32_t probe1_bid = _PyMethodJit_NewBlock(m, -1, blk_cold);
    int32_t miss1_bid = _PyMethodJit_NewBlock(m, -1, blk_cold);
    if (hit_bid < 0 || miss0_bid < 0 || ins_bid < 0 ||
        probe1_bid < 0 || miss1_bid < 0) {
        return -1;
    }

    _PyJitRef mask = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Set_mask, _PyJIT_REP_I64, -1);
    _PyJitRef table = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Set_table, _PyJIT_REP_PTR, -1);
    _PyJitRef hmix = _PyMethodJit_BeMixHash(be, hash);
    _PyJitRef idx = be_arith_i64(be, _PyJIT_OP_arith_And, hmix, mask);
    MJIntrinsicSinkCtx sctx = { .be = be, .fallback_bid = fallback_bid };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef ep0 = _PyJitIntrinsic_EmitSetEntryPtr(&sink, table, idx);
    _PyJitRef ekey0 = _PyMethodJit_BeLoadFieldCached(
        be, ep0, _PyJIT_FIELD_SetEntry_key, _PyJIT_REP_WORD, -1);

    int16_t so_tpl = (int16_t)tpl_base;
    int16_t key_tpl = (int16_t)(tpl_base + 1u);
    int16_t hash_tpl = (int16_t)(tpl_base + 2u);
    int16_t mask_tpl = (int16_t)(tpl_base + 3u);
    int16_t idx_tpl = (int16_t)(tpl_base + 4u);
    int16_t ep_tpl = (int16_t)(tpl_base + 5u);
    int16_t ekey0_tpl = (int16_t)(tpl_base + 6u);
    int16_t ekey1_tpl = (int16_t)(tpl_base + 7u);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)so_tpl, so);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, key_val);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)hash_tpl, hash);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)mask_tpl, mask);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)idx_tpl, idx);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ep_tpl, ep0);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ekey0_tpl, ekey0);

    _PyJitRef hit0 = be_cmp_bool(be, _PyJIT_OP_arith_Eq, ekey0, key_val);
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = hit0;
    be_block(be)->succ[0] = hit_bid;
    be_block(be)->succ[1] = miss0_bid;

    /* Already present: release owned key if take_key, return None if call. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hit_bid, site->py_word, phase, NULL);
    if (take_key && !is_int51) {
        _PyJitRef hk = _PyMethodJit_BeLoadTpl(&hbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
        _PyMethodJit_BeCloseEx(&hbe, hk, site->ic != NULL);
    }
    if (ok_pslot >= 0) {
        _PyMethodJit_BeStoreTpl(
            &hbe, (uint16_t)ok_pslot,
            _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_None)));
    }
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;

    /* Slot 0 miss: NULL -> ins_bid (ep_tpl holds ep0); else try probe 1. */
    MJBlockEmit m0;
    _PyMethodJit_BeInit(&m0, m, miss0_bid, site->py_word, phase, NULL);
    _PyJitRef mk0 = _PyMethodJit_BeLoadTpl(&m0, (uint16_t)ekey0_tpl, _PyJIT_REP_WORD);
    _PyJitRef is_empty0 = be_cmp_bool(
        &m0, _PyJIT_OP_arith_Eq, mk0,
        _PyMethodJit_BeConst(&m0, _PyJIT_REP_WORD, 0));
    be_block(&m0)->term = MJ_TERM_BRANCH;
    be_block(&m0)->u.branch.cond = is_empty0;
    be_block(&m0)->succ[0] = ins_bid;
    be_block(&m0)->succ[1] = probe1_bid;

    /* Shared CommitEmpty block for empty slot 0 or slot 1 (target in ep_tpl). */
    MJBlockEmit ins_be;
    _PyMethodJit_BeInit(&ins_be, m, ins_bid, site->py_word, phase, NULL);
    MJIntrinsicSinkCtx i0ctx = { .be = &ins_be, .fallback_bid = fallback_bid };
    _PyJitEmitSink i0sink = mj_make_intrinsic_sink(&i0ctx);
    if (_PyJitIntrinsic_EmitSetAddCommitEmpty(
            &i0sink, take_key, is_int51,
            _PyMethodJit_BeLoadTpl(&ins_be, (uint16_t)so_tpl, _PyJIT_REP_PTR),
            _PyMethodJit_BeLoadTpl(&ins_be, (uint16_t)mask_tpl, _PyJIT_REP_I64),
            _PyMethodJit_BeLoadTpl(&ins_be, (uint16_t)ep_tpl, _PyJIT_REP_PTR),
            _PyMethodJit_BeLoadTpl(&ins_be, (uint16_t)hash_tpl, _PyJIT_REP_I64),
            _PyMethodJit_BeLoadTpl(&ins_be, (uint16_t)key_tpl, _PyJIT_REP_WORD)) < 0) {
        return -1;
    }
    if (ok_pslot >= 0) {
        _PyMethodJit_BeStoreTpl(
            &ins_be, (uint16_t)ok_pslot,
            _PyMethodJit_BeConst(&ins_be, _PyJIT_REP_WORD,
                                 (int64_t)_PyValue_Word(PyValue_None)));
    }
    be_block(&ins_be)->term = MJ_TERM_JUMP;
    be_block(&ins_be)->succ[0] = ok_bid;

    /* Linear probe-1: require _PySET_LINEAR_PROBES >= 1,
     * idx + _PySET_LINEAR_PROBES <= mask, ep0->hash != -1 (not dummy,
     * so freeslot == NULL), and ep0->hash != hash (cannot match key). */
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, probe1_bid, site->py_word, phase, NULL);
#if _PySET_LINEAR_PROBES >= 1
    _PyJitRef p1_idx = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)idx_tpl, _PyJIT_REP_I64);
    _PyJitRef p1_mask = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)mask_tpl, _PyJIT_REP_I64);
    _PyJitRef idx_lin = be_arith_i64(
        &p1, _PyJIT_OP_arith_Add, p1_idx,
        _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, _PySET_LINEAR_PROBES));
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Le, idx_lin, p1_mask, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef p1_ep0 = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)ep_tpl, _PyJIT_REP_PTR);
    _PyJitRef p1_hash = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)hash_tpl, _PyJIT_REP_I64);
    _PyJitRef ehash0 = _PyMethodJit_BeLoadFieldCached(
        &p1, p1_ep0, _PyJIT_FIELD_SetEntry_hash, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ehash0,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0 ||
        be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ehash0, p1_hash, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ep1 = _PyMethodJit_BeEmitBinop(
        &p1, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR,
        p1_ep0, _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)sizeof(setentry)));
    _PyJitRef ekey1 = _PyMethodJit_BeLoadFieldCached(
        &p1, ep1, _PyJIT_FIELD_SetEntry_key, _PyJIT_REP_WORD, -1);
    _PyMethodJit_BeStoreTpl(&p1, (uint16_t)ep_tpl, ep1);
    _PyMethodJit_BeStoreTpl(&p1, (uint16_t)ekey1_tpl, ekey1);
    _PyJitRef p1_key = _PyMethodJit_BeLoadTpl(&p1, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    _PyJitRef hit1 = be_cmp_bool(&p1, _PyJIT_OP_arith_Eq, ekey1, p1_key);
    be_block(&p1)->term = MJ_TERM_BRANCH;
    be_block(&p1)->u.branch.cond = hit1;
    be_block(&p1)->succ[0] = hit_bid;
    be_block(&p1)->succ[1] = miss1_bid;
#else
    be_block(&p1)->term = MJ_TERM_JUMP;
    be_block(&p1)->succ[0] = fallback_bid;
#endif

    MJBlockEmit m1;
    _PyMethodJit_BeInit(&m1, m, miss1_bid, site->py_word, phase, NULL);
    _PyJitRef mk1 = _PyMethodJit_BeLoadTpl(&m1, (uint16_t)ekey1_tpl, _PyJIT_REP_WORD);
    _PyJitRef is_empty1 = be_cmp_bool(
        &m1, _PyJIT_OP_arith_Eq, mk1,
        _PyMethodJit_BeConst(&m1, _PyJIT_REP_WORD, 0));
    be_block(&m1)->term = MJ_TERM_BRANCH;
    be_block(&m1)->u.branch.cond = is_empty1;
    be_block(&m1)->succ[0] = ins_bid;
    be_block(&m1)->succ[1] = fallback_bid;
    return m->failed ? -1 : 0;
}

static int
emit_inline_set_add_dispatch(const MJInlineSite *site, uint16_t *next_slot,
                             MJBlockEmit *be, int16_t set_tpl, int16_t key_tpl,
                             int take_key, const MJContainerPlan *plan,
                             int32_t ok_bid, int16_t ok_pslot,
                             int32_t fallback_bid)
{
    MJMethod *m = site->m;
    MJFramePhase phase = be->frame_phase;
    _PyJitRef set_v = _PyMethodJit_BeLoadTpl(be, (uint16_t)set_tpl, _PyJIT_REP_WORD);
    _PyJitRef set_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, set_v);
    if (_PyMethodJit_BeEmitGuard(be, set_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, set_v);
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PySet_Type),
                     fallback_bid) < 0) {
        return -1;
    }

    /* Share one 8-slot probe scratch range across mutually exclusive str and
     * inline-int branches so the int path never overflows MJ_EBB_MAX_TPL. */
    uint16_t probe_tpl_base = 0;
    if (!special_try_alloc_tpl(m, next_slot, 8, &probe_tpl_base)) {
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = fallback_bid;
        return m->failed ? -1 : 0;
    }

    if (plan->key_plan == MJ_CKEY_INT51) {
        _PyJitRef i_key = _PyMethodJit_BeLoadTpl(be, (uint16_t)key_tpl, _PyJIT_REP_WORD);
        MJIntrinsicSinkCtx isctx = { .be = be, .fallback_bid = fallback_bid };
        _PyJitEmitSink isink = mj_make_intrinsic_sink(&isctx);
        _PyJitRef ihash = _PyJIT_NO_REF;
        if (_PyJitIntrinsic_GuardNonNegInlineInt(&isink, i_key, fallback_bid, &ihash) < 0) {
            return -1;
        }
        return emit_set_add_linear_probe01(
            site, probe_tpl_base, be, so, i_key, ihash, take_key, 1,
            ok_bid, ok_pslot, fallback_bid);
    }

    int emit_int_branch = (plan->key_plan == MJ_CKEY_POLY_STR_INT);
    int32_t non_obj_bid = fallback_bid;
    if (emit_int_branch) {
        non_obj_bid = _PyMethodJit_NewBlock(m, -1, plan->secondary_cold);
        if (non_obj_bid < 0) {
            return -1;
        }
    }

    _PyJitRef key_v = _PyMethodJit_BeLoadTpl(be, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    _PyJitRef k_is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, key_v);
    if (_PyMethodJit_BeEmitGuard(be, k_is_obj, non_obj_bid) < 0) {
        return -1;
    }
    _PyJitRef ko = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, key_v);
    _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef shash = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, shash,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    if (emit_set_add_linear_probe01(
            site, probe_tpl_base, be, so, key_v, shash, take_key, 0,
            ok_bid, ok_pslot, fallback_bid) < 0) {
        return -1;
    }

    if (!emit_int_branch) {
        return m->failed ? -1 : 0;
    }

    /* Secondary inline int51 branch (cold when polymorphic/unobserved). */
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, non_obj_bid, site->py_word, phase, NULL);
    _PyJitRef i_key = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    MJIntrinsicSinkCtx isctx = { .be = &ibe, .fallback_bid = fallback_bid };
    _PyJitEmitSink isink = mj_make_intrinsic_sink(&isctx);
    _PyJitRef ihash = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_GuardNonNegInlineInt(&isink, i_key, fallback_bid, &ihash) < 0) {
        return -1;
    }
    _PyJitRef i_set = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)set_tpl, _PyJIT_REP_WORD);
    _PyJitRef i_so = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, i_set);
    return emit_set_add_linear_probe01(
        site, probe_tpl_base, &ibe, i_so, i_key, ihash, take_key, 1,
        ok_bid, ok_pslot, fallback_bid);
}

static int
try_inline_set_add(const MJInlineSite *site, uint16_t *next_slot,
                   MJBlockEmit *be, const _PyJitRef *args,
                   int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || be_block(be)->is_cold ||
        *next_slot + 10u > MJ_EBB_MAX_TPL ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 14) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(
        be, args[1], &const_ko, &const_hash);
    MJContainerShape sh = mj_read_container_shape(
        site, NULL, be_block(be)->is_cold, MJ_COP_SET_ADD);
    MJContainerPlan plan = mj_plan_container_op(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }
    uint16_t tpl_base = 0;
    if (!special_try_alloc_tpl(m, next_slot, 2, &tpl_base)) {
        return 0;
    }
    int16_t set_tpl = (int16_t)tpl_base;
    int16_t key_tpl = (int16_t)(tpl_base + 1u);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)set_tpl, args[0]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, args[1]);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_SetAdd;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_SetAdd);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)set_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = -1;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    if (emit_inline_set_add_dispatch(
            site, next_slot, be, set_tpl, key_tpl, 1, &plan,
            ok_bid, -1, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
try_inline_set_add_call(const MJInlineSite *site, uint16_t *next_slot,
                        MJBlockEmit *be, const _PyJitRef *args,
                        const _PyFbHeader *fh,
                        int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || be_block(be)->is_cold || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 14) {
        return 0;
    }
    int arm = _PyIR_DeclaredArm(site->handler);
    int is_descr = (arm == ROP_HANDLER_Call_DescriptorFast ||
                    arm == ROP_HANDLER_Call_DescriptorFastKeywords);
    int is_builtin = (arm == ROP_HANDLER_Call_BuiltinFast ||
                      arm == ROP_HANDLER_Call_BuiltinFastKeywords);
    if (!is_descr && !is_builtin) {
        return 0;
    }

    const _PyIRWord *wp = &site->words[site->word_idx];
    const _PyFbCall *cfb = (fh != NULL && fh->kind == FB_CALL)
        ? (const _PyFbCall *)fh : NULL;
    if (cfb == NULL && IR_D(wp[0]) != IR_FB_SHARED) {
        const _PyFbHeader *dfh = _PyIR_FbEntry(site->words, (uint32_t)IR_D(wp[0]));
        if (dfh != NULL && dfh->kind == FB_CALL) {
            cfb = (const _PyFbCall *)dfh;
        }
    }

    _PyJitIntrinsicMatch im;
    uint8_t match_kind = is_descr ? _PyJIT_INTRIN_DESCR_FAST
                                  : _PyJIT_INTRIN_BOUND_CFUNC;
    if (!_PyJitIntrinsic_Match(_PyInterpreterState_GET(), _PyJIT_INTRIN_METHOD,
                               match_kind, 1, be_block(be)->ir,
                               args[0], cfb, &im) ||
        im.desc->id != _PyJIT_INTRIN_SET_ADD || im.meth == NULL)
    {
        return 0;
    }
    PyCFunction meth = im.meth;

    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(
        be, args[2], &const_ko, &const_hash);
    MJContainerShape sh = mj_read_container_shape(
        site, cfb != NULL ? &cfb->h : fh, be_block(be)->is_cold,
        MJ_COP_SET_ADD);
    MJContainerPlan plan = mj_plan_container_op(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    if (*next_slot + 11u > MJ_EBB_MAX_TPL) {
        return 0;
    }
    uint16_t tpl_base = 0;
    if (!special_try_alloc_tpl(m, next_slot, 3, &tpl_base)) {
        return 0;
    }
    int16_t meth_tpl = (int16_t)tpl_base;
    int16_t set_tpl = (int16_t)(tpl_base + 1u);
    int16_t key_tpl = (int16_t)(tpl_base + 2u);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)meth_tpl, args[0]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)set_tpl, args[1]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, args[2]);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_call_CValue1;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_call_CValue1);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)meth_tpl, _PyJIT_REP_PTR);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)set_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[2] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, args[0],
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)meth),
                     fallback_bid) < 0) {
        return -1;
    }
    if (is_builtin) {
        _PyJitRef has_self = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, args[1]);
        if (_PyMethodJit_BeEmitGuard(be, has_self, fallback_bid) < 0) {
            return -1;
        }
    }
    if (emit_inline_set_add_dispatch(
            site, next_slot, be, set_tpl, key_tpl, 0, &plan,
            ok_bid, ok_pslot, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}
#endif

static int32_t
make_contains_fallback_block(const MJInlineSite *site, MJBlockEmit *be,
                             uint16_t call_op, int container_slot,
                             int item_slot, int use_const_cword, int64_t cword,
                             int32_t yes_bid, int32_t no_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = call_op;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 3;
    fb_blk->u.cases.drain_after = site_needs_drain(site, call_op);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = use_const_cword
        ? _PyMethodJit_BeConst(&fbe, _PyJIT_REP_WORD, cword)
        : site_load_slot(site, &fbe, container_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, item_slot);
    fb_blk->succ[0] = yes_bid;
    fb_blk->succ[1] = no_bid;
    fb_blk->succ[2] = err_bid;
    for (int ci = 0; ci < 3; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }
    return fallback_bid;
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
static int
try_inline_set_int_contains(const MJInlineSite *site, uint16_t *next_slot,
                            MJBlockEmit *be, uint16_t call_op,
                            _PyJitRef container, _PyJitRef item,
                            int container_slot, int item_slot,
                            int have_cword, int64_t cword,
                            int from_hint, int hint_builtin,
                            const _PyFbHeader *fh,
                            int32_t yes_bid, int32_t no_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (be_block(be)->is_cold) {
        return 0;
    }
    if (have_cword) {
        PyValueBorrow cv = { (uintptr_t)cword };
        PyObject *fs = PyValue_IsObject(cv) ? PyValue_AsKnownObjectBorrow(cv) : NULL;
        if (fs != NULL && PyFrozenSet_CheckExact(fs) && PySet_GET_SIZE(fs) > 0) {
            uint64_t imask0 = 0, imask1 = 0;
            int all_small_int = 1;
            Py_ssize_t pos = 0;
            PyValueBorrow elem;
            while (_PySet_NextBorrowed(fs, &pos, &elem)) {
                if (!PyValue_IsInlineInt(elem)) {
                    all_small_int = 0;
                    break;
                }
                int64_t v = PyValue_InlineInt64(elem);
                if (v < 0 || v >= 128) {
                    all_small_int = 0;
                    break;
                }
                if (v < 64) {
                    imask0 |= (UINT64_C(1) << v);
                }
                else {
                    imask1 |= (UINT64_C(1) << (v - 64));
                }
            }
            if (all_small_int && (imask0 != 0 || imask1 != 0)) {
                int32_t fallback_bid = make_contains_fallback_block(
                    site, be, call_op, container_slot, item_slot,
                    !(from_hint || site->ic != NULL), cword,
                    yes_bid, no_bid, err_bid);
                if (fallback_bid < 0) {
                    return -1;
                }
                if (from_hint &&
                    _PyMethodSpecial_EmitBakedHintGuard(
                        be, container, cword, hint_builtin, 1, fallback_bid) < 0) {
                    return -1;
                }
                /* Non-inline-int keys (bool, float, bigint) bail to C so
                 * True in {1} / 1.0 in {1} / False in {0} stay 100% exact. */
                _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, item, item);
                if (_PyMethodJit_BeEmitGuard(be, is_int, fallback_bid) < 0) {
                    return -1;
                }
                _PyJitRef iv = _PyMethodJit_BeEmitUnary(
                    be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, item);
                _PyJitRef hit;
                if (imask1 == 0) {
                    _PyJitRef lo = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
                        iv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64));
                    if (_PyMethodJit_BeEmitGuard(be, lo, no_bid) < 0) {
                        return -1;
                    }
                    hit = be_test_bit_in_mask(
                        be, iv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)imask0));
                }
                else {
                    _PyJitRef in128 = _PyMethodJit_BeEmitBinop(
                        be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
                        iv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 128));
                    if (_PyMethodJit_BeEmitGuard(be, in128, no_bid) < 0) {
                        return -1;
                    }
                    hit = be_test_bit_in_mask128(be, iv, imask0, imask1);
                }
                be_block(be)->term = MJ_TERM_BRANCH;
                be_block(be)->u.branch.cond = hit;
                be_block(be)->succ[0] = yes_bid;
                be_block(be)->succ[1] = no_bid;
                return m->failed ? -1 : 1;
            }
        }
    }

    int is_fb_set = 0;
    if (call_op == _PyJIT_OP_obj_ValueContains &&
        m->tier != MJ_TIER_BASELINE &&
        *next_slot + 6u <= MJ_EBB_MAX_TPL &&
        be_block(be)->nguards < MJ_MAX_BLOCK_GUARDS - 14)
    {
        if (have_cword) {
            PyValueBorrow cv = { (uintptr_t)cword };
            if (PyValue_IsObject(cv)) {
                PyObject *co = PyValue_AsKnownObjectBorrow(cv);
                is_fb_set = (PySet_CheckExact(co) || PyFrozenSet_CheckExact(co));
            }
        }
        else if (fh != NULL && fh->kind == FB_CONTAINS) {
            uint32_t ver = ((const _PyFbContains *)fh)->type_version;
            if (ver != 0) {
                PyTypeObject *ctp = _PyType_LookupByVersion(ver);
                is_fb_set = (ctp != NULL && ctp->tp_version_tag == ver &&
                             (ctp == &PySet_Type || ctp == &PyFrozenSet_Type));
            }
        }
    }
    if (!is_fb_set) {
        return 0;
    }
    MJContainerShape csh = mj_read_container_shape(
        site, fh, be_block(be)->is_cold, MJ_COP_SET_CONTAINS);
    MJContainerPlan cplan = mj_plan_container_op(&csh, MJ_DKEY_DYNAMIC);
    if (cplan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }
    int32_t fallback_bid = make_contains_fallback_block(
        site, be, call_op, container_slot, item_slot, 0, 0,
        yes_bid, no_bid, err_bid);
    if (fallback_bid < 0) {
        return -1;
    }
    MJIntrinsicSinkCtx sctx = {
        .be = be,
        .fallback_bid = fallback_bid,
        .next_slot = next_slot,
    };
    _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
    if (_PyJitIntrinsic_EmitSetContainsIntCfg(
            &sink, 0, container, item, yes_bid, no_bid, fallback_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}
#endif

/* Inline `x in <const frozenset of 1-char ASCII strings>` and inline-int
 * `x in <set/frozenset>` fast paths. */
static int
try_inline_frozenset_contains(const MJInlineSite *site, uint16_t *next_slot,
                              MJBlockEmit *be, uint16_t call_op,
                              const _PyJitRef *args, const _PyFbHeader *fh,
                              int32_t yes_bid, int32_t no_bid,
                              int32_t err_bid)
{
    MJMethod *m = site->m;
    _PyJitRef container = args[0];
    _PyJitRef item = args[1];
    int item_slot = site_find_src_slot(site, 0);
    int container_slot = site_find_src_slot(site, 1);
    if (item_slot < 0 || container_slot < 0) {
        return 0;
    }
    int64_t cword = 0;
    int from_hint = 0, hint_builtin = 0;
    int have_cword = _PyMethodSpecial_ResolveConstOrHintWord(
        site, be, container, container_slot, &cword, &from_hint, &hint_builtin);
#ifdef _Py_COMPACT_ASCII_OBJECT
    if (have_cword) {
        PyValueBorrow cv = { (uintptr_t)cword };
        PyObject *fs = PyValue_IsObject(cv) ? PyValue_AsKnownObjectBorrow(cv) : NULL;
        uint64_t mask0 = 0, mask1 = 0;
        int all_ascii1 = (fs != NULL && PyFrozenSet_CheckExact(fs) &&
                          PySet_GET_SIZE(fs) > 0);
        if (all_ascii1) {
            Py_ssize_t pos = 0;
            PyValueBorrow elem;
            while (_PySet_NextBorrowed(fs, &pos, &elem)) {
                if (!PyValue_IsObject(elem)) {
                    all_ascii1 = 0;
                    break;
                }
                PyObject *eo = PyValue_AsKnownObjectBorrow(elem);
                if (!PyUnicode_CheckExact(eo) || !PyUnicode_IS_COMPACT_ASCII(eo) ||
                    PyUnicode_GET_LENGTH(eo) != 1) {
                    all_ascii1 = 0;
                    break;
                }
                unsigned char ch = ((const unsigned char *)((const PyASCIIObject *)eo + 1))[0];
                if (ch >= 128) {
                    all_ascii1 = 0;
                    break;
                }
                if (ch < 64) {
                    mask0 |= (UINT64_C(1) << ch);
                }
                else {
                    mask1 |= (UINT64_C(1) << (ch - 64));
                }
            }
        }
        if (all_ascii1 && (mask0 != 0 || mask1 != 0)) {
            int32_t fallback_bid = make_contains_fallback_block(
                site, be, call_op, container_slot, item_slot,
                !(from_hint || site->ic != NULL), cword,
                yes_bid, no_bid, err_bid);
            if (fallback_bid < 0) {
                return -1;
            }
            if (from_hint &&
                _PyMethodSpecial_EmitBakedHintGuard(be, container, cword, hint_builtin, 1, fallback_bid) < 0) {
                return -1;
            }

            _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                                        _PyJIT_REP_BOOL, item);
            if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef obj = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                                     _PyJIT_REP_PTR, item);
            _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, obj,
                                                          _PyJIT_FIELD_Object_type,
                                                          _PyJIT_REP_PTR, -1);
            _PyJitRef is_str = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                tp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyUnicode_Type));
            if (_PyMethodJit_BeEmitGuard(be, is_str, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
                be, obj, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
            _PyJitRef len1 = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
                len, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
            if (_PyMethodJit_BeEmitGuard(be, len1, no_bid) < 0) {
                return -1;
            }
            if (be_guard_compact_ascii(be, obj, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef ch = _PyMethodJit_BeLoadU8At(be, obj, (int64_t)sizeof(PyASCIIObject));
            _PyJitRef hit;
            if (mask1 == 0) {
                _PyJitRef lo = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
                    ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64));
                if (_PyMethodJit_BeEmitGuard(be, lo, no_bid) < 0) {
                    return -1;
                }
                hit = be_test_bit_in_mask(
                    be, ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask0));
            }
            else if (mask0 == 0) {
                _PyJitRef ch_hi = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_Sub, _PyJIT_REP_I64,
                    ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64));
                _PyJitRef hi = _PyMethodJit_BeEmitBinop(
                    be, _PyJIT_OP_arith_LtU, _PyJIT_REP_BOOL,
                    ch_hi, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64));
                if (_PyMethodJit_BeEmitGuard(be, hi, no_bid) < 0) {
                    return -1;
                }
                hit = be_test_bit_in_mask(
                    be, ch_hi, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask1));
            }
            else {
                /* Branchless 128-bit bitmap lookup for compact ASCII byte 0..127 */
                hit = be_test_bit_in_mask128(be, ch, mask0, mask1);
            }
            be_block(be)->term = MJ_TERM_BRANCH;
            be_block(be)->u.branch.cond = hit;
            be_block(be)->succ[0] = yes_bid;
            be_block(be)->succ[1] = no_bid;
            return m->failed ? -1 : 1;
        }
    }
#endif
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    return try_inline_set_int_contains(
        site, next_slot, be, call_op, container, item,
        container_slot, item_slot, have_cword, cword,
        from_hint, hint_builtin, fh, yes_bid, no_bid, err_bid);
#else
    (void)fh;
    (void)next_slot;
    return 0;
#endif
}

MJDictKeyKind
_PyMethodSpecial_DictClassifyKey(const MJBlockEmit *be, _PyJitRef key_ref,
                         PyObject **out_ko, Py_hash_t *out_hash)
{
    *out_ko = NULL;
    *out_hash = -1;
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (key_ref >= ir->nins) {
        return MJ_DKEY_DYNAMIC;
    }
    uint16_t kop = ir->ins[key_ref].op;
    if (kop == _PyJIT_OP_val_FromInlineInt || kop == _PyJIT_OP_val_FromIntScaled) {
        return MJ_DKEY_KNOWN_INT;
    }
    if (kop != _PyJIT_OP_trace_Const || ir->ins[key_ref].rep != _PyJIT_REP_WORD) {
        return MJ_DKEY_DYNAMIC;
    }
    PyValueBorrow kv = { (uintptr_t)ir->ins[key_ref].imm };
    if (PyValue_IsInlineInt(kv)) {
        *out_hash = _PyLong_WordHash(PyValue_InlineInt64(kv));
        return MJ_DKEY_CONST_INT;
    }
    if (!PyValue_IsObject(kv)) {
        return MJ_DKEY_UNSUPPORTED;
    }
    PyObject *ko = PyValue_AsKnownObjectBorrow(kv);
    if (PyUnicode_CheckExact(ko)) {
        *out_ko = ko;
        *out_hash = PyUnstable_Unicode_GET_CACHED_HASH(ko);
        return MJ_DKEY_CONST_STR;
    }
    if (Py_TYPE(ko)->tp_hash == PyObject_GenericHash) {
        *out_ko = ko;
        *out_hash = _Py_HashPointerInline(ko);
        return MJ_DKEY_CONST_PTR;
    }
    return MJ_DKEY_UNSUPPORTED;
}

static inline _PyJitRef
dict_spec_load(MJBlockEmit *be, const MJDictProbeSpec *spec, int slot)
{
    return spec->use_tpl_slots
        ? _PyMethodJit_BeLoadTpl(be, (uint16_t)slot, _PyJIT_REP_WORD)
        : site_load_slot(spec->site, be, slot);
}

enum {
    MJ_DICT_KMODE_STR = 0,
    MJ_DICT_KMODE_INT = 1,
    MJ_DICT_KMODE_PTR = 2,
};

typedef struct {
    MJBlockEmit *be;
    const MJDictProbeSpec *spec;
} MJDictStoreReloadCtx;

static void
mj_dict_store_reload_dkv(void *cb_ctx, _PyJitRef *out_d,
                         _PyJitRef *out_k, _PyJitRef *out_v)
{
    MJDictStoreReloadCtx *rc = (MJDictStoreReloadCtx *)cb_ctx;
    *out_d = dict_spec_load(rc->be, rc->spec, rc->spec->dict_slot);
    *out_k = dict_spec_load(rc->be, rc->spec, rc->spec->key_slot);
    *out_v = dict_spec_load(rc->be, rc->spec, rc->spec->val_slot);
}

_PyJitRef
_PyMethodJit_BeMixHash(MJBlockEmit *be, _PyJitRef hash)
{
    uint8_t rep = be_block(be)->ir->ins[hash].rep;
    _PyJitRef h1 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_ShrU, rep, hash,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 17));
    _PyJitRef ht = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Xor, rep, hash, h1);
    _PyJitRef h2 = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_ShrU, rep, ht,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 8));
    return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_arith_Xor, rep, ht, h2);
}

static inline _PyJitRef
be_dict_bucket_hash(MJBlockEmit *be, int is_general, _PyJitRef hash,
                    Py_hash_t const_hash)
{
    if (!is_general) {
        return hash;
    }
    if (const_hash != -1) {
        return _PyMethodJit_BeConst(
            be, _PyJIT_REP_I64, (int64_t)_PyHash_MixIndex(const_hash));
    }
    return _PyMethodJit_BeMixHash(be, hash);
}

static int32_t
emit_dict_int_probe1_block(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                           int width_log2, uint8_t is_cold);
static int32_t
emit_dict_int_wide_blocks(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                          uint8_t is_cold, int emit_probe1);
static int32_t
emit_dict_str_probe1_block(const MJDictProbeSpec *spec, PyObject *const_ko,
                           Py_hash_t const_hash, int width_log2,
                           uint8_t is_cold);
#ifdef _Py_COMPACT_ASCII_OBJECT
static int32_t
emit_dict_str_const_eq_block(const MJDictProbeSpec *spec, PyObject *const_ko,
                             Py_hash_t const_hash, int width_log2);
#endif

/* Shared width-specialized (u8, u16, or u32) dict probe-0 tail for GET / CONTAINS:
 * loads 1/2/4-byte index via _PyJitIntrinsic_EmitDictLoadIndexWidth
 * (~12 insns, 1 shift, 0 OOB read), verifies key/value, and commits GET/CONTAINS. */
static int
be_emit_dict_probe0_tail(MJBlockEmit *be, const MJDictProbeSpec *spec,
                         _PyJitRef keys, _PyJitRef size, _PyJitRef slot,
                         _PyJitRef key_cmp, int is_general, int width_log2,
                         int32_t empty_bid, int32_t key_mismatch_bid)
{
    int32_t fb = spec->fallback_bid;
    MJIntrinsicSinkCtx dsctx = { .be = be, .fallback_bid = fb };
    _PyJitEmitSink dsink = mj_make_intrinsic_sink(&dsctx);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &dsink, keys, size, slot, width_log2, &idx_bytes, &empty_val, &limit);
    if (empty_bid >= 0) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ix,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, empty_val),
                         empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, ix,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, limit), fb) < 0) {
        return -1;
    }
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &dsink, keys, idx_bytes, ix, is_general, &key_disp, &val_disp);
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(
        be, ep_base, key_disp, is_general ? _PyJIT_REP_WORD : _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, me_key, key_cmp,
                     key_mismatch_bid >= 0 ? key_mismatch_bid : fb) < 0) {
        return -1;
    }
    _PyJitRef me_val = _PyMethodJit_BeLoadAtOff(be, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, me_val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(be, (uint16_t)spec->hit_pslot, me_val);
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = spec->hit_bid;
    return be->m->failed ? -1 : 0;
}

/* Emit the planned probe-1 (or constant-ASCII equality) mismatch target for a
 * single dict index width (0=u8, 1=u16, 2=u32).  Returns fallback_bid when
 * probe-1 is disabled by plan or key_mode, or -1 on allocation failure. */
static int32_t
emit_dict_probe1_for_width(const MJDictProbeSpec *spec, int key_mode,
                           PyObject *const_ko, Py_hash_t const_hash,
                           int width_log2, int emit_probe1,
                           uint8_t probe1_cold)
{
    if (!emit_probe1 || spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    if (key_mode == MJ_DICT_KMODE_INT) {
        return emit_dict_int_probe1_block(spec, const_hash, width_log2,
                                          probe1_cold);
    }
    if (key_mode == MJ_DICT_KMODE_STR) {
        if (const_ko == NULL) {
            return emit_dict_str_probe1_block(spec, const_ko, const_hash,
                                              width_log2, probe1_cold);
        }
#ifdef _Py_COMPACT_ASCII_OBJECT
        if (mj_has_compact_ascii_layout() &&
            PyUnicode_IS_COMPACT_ASCII(const_ko) &&
            PyUnicode_GET_LENGTH(const_ko) >= 1 &&
            PyUnicode_GET_LENGTH(const_ko) <= 16)
        {
            return emit_dict_str_const_eq_block(spec, const_ko, const_hash,
                                                width_log2);
        }
#endif
    }
    return spec->fallback_bid;
}

/* Profile-directed dict probe-0 core for GET, CONTAINS, and STORE.
 * Emits only the planned primary width (u8, u16, or u32) in `be`, plus an
 * optional cold u16 sibling when `plan->hot_width == MJ_CDICT_W_U8` and
 * `plan->emit_u16_sibling` is set.  STORE delegates to shared
 * _PyJitIntrinsic_EmitDictSetItemCfg with `plan->u16_cold`. */
static int
be_emit_dict_probe0_core(MJBlockEmit *be, const MJDictProbeSpec *spec,
                         const MJContainerPlan *plan,
                         _PyJitRef dict_ref, _PyJitRef hash,
                         _PyJitRef key_cmp, _PyJitRef val_ref,
                         int key_mode, PyObject *const_ko, Py_hash_t const_hash,
                         int32_t log2_fail_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "Dict probe0 assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "Dict probe0 assumes 24-byte PyDictKeyEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Dict probe0 assumes DKIX_EMPTY == -1");
    MJMethod *m = spec->site->m;
    uint8_t cur_cold = be_block(be)->is_cold;
    uint8_t u16_cold = cur_cold ? 1 : plan->u16_cold;

    if (spec->op_kind == MJ_DICT_OP_STORE) {
        MJIntrinsicSinkCtx sctx = {
            .be = be,
            .fallback_bid = spec->fallback_bid,
            .next_slot = spec->next_slot,
            .close_inlined = (spec->site->ic != NULL),
        };
        _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
        MJDictStoreReloadCtx rctx = { .be = be, .spec = spec };
        _PyJitDictSetItemCfg dcfg = {
            .key_mode = key_mode,
            .take_kv = spec->take_kv,
            .allow_empty_insert = spec->allow_empty_insert,
            .allow_dict_subclass = spec->allow_dict_subclass,
            .u16_cold = u16_cold,
            .cur_cold = cur_cold,
            .ok_bid = spec->hit_bid,
            .fallback_bid = spec->fallback_bid,
            .log2_fail_bid = log2_fail_bid,
            .const_ko = const_ko,
            .const_hash = const_hash,
            .reload_dkv = mj_dict_store_reload_dkv,
            .cb_ctx = &rctx,
        };
        if (_PyJitIntrinsic_EmitDictSetItemCfg(
                &sink, &dcfg, dict_ref, hash, key_cmp, val_ref) < 0) {
            return -1;
        }
        return m->failed ? -1 : 0;
    }

    int is_general = (key_mode != MJ_DICT_KMODE_STR);
    int32_t fb = spec->fallback_bid;
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, dict_ref);
    _PyJitRef dtp = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (spec->allow_dict_subclass) {
        _PyJitRef tflags = _PyMethodJit_BeLoadFieldCached(
            be, dtp, _PyJIT_FIELD_Type_flags, _PyJIT_REP_I64, -1);
        _PyJitRef is_dsub = be_arith_i64(
            be, _PyJIT_OP_arith_And, tflags,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 (int64_t)Py_TPFLAGS_DICT_SUBCLASS));
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, is_dsub,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), fb) < 0) {
            return -1;
        }
    }
    else {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dtp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyDict_Type),
                         fb) < 0) {
            return -1;
        }
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), fb) < 0) {
        return -1;
    }
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        be, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        be, keys, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
    int want_kind = is_general ? DICT_KEYS_GENERAL : DICT_KEYS_UNICODE;
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)want_kind),
                     fb) < 0) {
        return -1;
    }

    int primary_w = (int)plan->hot_width;
    if (key_mode == MJ_DICT_KMODE_PTR && primary_w == MJ_CDICT_W_U32) {
        primary_w = MJ_CDICT_W_U8;
    }
    int emit_u16_sib = (primary_w == MJ_CDICT_W_U8 && plan->emit_u16_sibling);
    int32_t u16_bid = log2_fail_bid;
    if (emit_u16_sib) {
        u16_bid = _PyMethodJit_NewBlock(m, -1, u16_cold);
        if (u16_bid < 0) {
            return -1;
        }
    }

    uint8_t p1_primary_cold = cur_cold ? 1 : plan->probe1_cold;
    int32_t p1_primary = emit_dict_probe1_for_width(
        spec, key_mode, const_ko, const_hash, primary_w,
        plan->emit_probe1, p1_primary_cold);
    if (p1_primary < 0) {
        return -1;
    }

    /* Primary hot width guard:
     *   u8  (0): 3 <= log2 <= 7  -> (log2 - 3) <u 5
     *   u16 (1): 8 <= log2 <= 15 -> (log2 - 8) <u 8
     *   u32 (2): 16 <= log2 <= 31 -> (log2 - 16) <u 16 */
    int64_t lo_base = (primary_w == 0) ? 3 : ((primary_w == 1) ? 8 : 16);
    int64_t lo_span = (primary_w == 0) ? 5 : ((primary_w == 1) ? 8 : 16);
    int32_t primary_fail = emit_u16_sib ? u16_bid : log2_fail_bid;
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        be, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_rel = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, log2,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, lo_base));
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, log2_rel,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, lo_span),
                     primary_fail) < 0) {
        return -1;
    }
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef bhash = be_dict_bucket_hash(be, is_general, hash, const_hash);
    _PyJitRef slot = be_pow2_mask_slot(be, log2, bhash, &size);
    if (be_emit_dict_probe0_tail(be, spec, keys, size, slot, key_cmp,
                                 is_general, primary_w, spec->empty_bid,
                                 p1_primary) < 0) {
        return -1;
    }

    if (!emit_u16_sib) {
        return m->failed ? -1 : 0;
    }

    int emit_p1_u16 = plan->emit_probe1 &&
                      (!u16_cold || key_mode == MJ_DICT_KMODE_INT);
    int32_t p1_u16 = emit_dict_probe1_for_width(
        spec, key_mode, const_ko, const_hash, 1, emit_p1_u16, u16_cold);
    if (p1_u16 < 0) {
        return -1;
    }

    /* Sibling u16 path: 8 <= dk_log2_size <= 15 (else log2_fail_bid). */
    MJBlockEmit u16;
    _PyMethodJit_BeInit(&u16, m, u16_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef ud = dict_spec_load(&u16, spec, spec->dict_slot);
    _PyJitRef uk = dict_spec_load(&u16, spec, spec->key_slot);
    _PyJitRef udo = _PyMethodJit_BeEmitUnary(&u16, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, ud);
    _PyJitRef ukeys = _PyMethodJit_BeLoadFieldCached(
        &u16, udo, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef ulog2 = _PyMethodJit_BeLoadFieldCached(
        &u16, ukeys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_u16 = be_arith_i64(
        &u16, _PyJIT_OP_arith_Sub, ulog2,
        _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, 8));
    if (be_guard_cmp(&u16, _PyJIT_OP_arith_LtU, log2_u16,
                     _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, 8),
                     log2_fail_bid) < 0) {
        return -1;
    }
    _PyJitRef ukey_cmp = _PyJIT_NO_REF, uhash;
    if (key_mode == MJ_DICT_KMODE_STR) {
        ukey_cmp = (const_ko != NULL)
            ? _PyMethodJit_BeConst(&u16, _PyJIT_REP_PTR, (int64_t)(uintptr_t)const_ko)
            : _PyMethodJit_BeEmitUnary(&u16, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, uk);
        uhash = (const_hash != -1)
            ? _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, (int64_t)const_hash)
            : _PyMethodJit_BeLoadFieldCached(&u16, ukey_cmp,
                                             _PyJIT_FIELD_Unicode_hash,
                                             _PyJIT_REP_I64, -1);
    }
    else if (key_mode == MJ_DICT_KMODE_INT) {
        ukey_cmp = uk;
        uhash = (const_hash != -1)
            ? _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, (int64_t)const_hash)
            : _PyMethodJit_BeEmitUnary(&u16, _PyJIT_OP_val_IntIndex,
                                       _PyJIT_REP_I64, uk);
    }
    else {
        ukey_cmp = uk;
        if (const_hash != -1) {
            uhash = _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, (int64_t)const_hash);
        }
        else {
            _PyJitRef upko = _PyMethodJit_BeEmitUnary(&u16, _PyJIT_OP_val_AsObject,
                                                      _PyJIT_REP_PTR, uk);
            uhash = _PyMethodJit_BeEmitBinop(
                &u16, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, upko,
                _PyMethodJit_BeConst(&u16, _PyJIT_REP_I64, 4));
        }
    }
    _PyJitRef usize = _PyJIT_NO_REF;
    _PyJitRef ubhash = be_dict_bucket_hash(&u16, is_general, uhash, const_hash);
    _PyJitRef uslot = be_pow2_mask_slot(&u16, ulog2, ubhash, &usize);
    if (be_emit_dict_probe0_tail(&u16, spec, ukeys, usize, uslot, ukey_cmp,
                                 is_general, 1, spec->empty_bid, p1_u16) < 0) {
        return -1;
    }
    return m->failed ? -1 : 0;
}

static int
be_emit_dict_str_hash(MJBlockEmit *be, _PyJitRef ko, Py_hash_t const_hash,
                      int32_t fallback_bid, _PyJitRef *out_hash)
{
    if (const_hash != -1) {
        *out_hash = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)const_hash);
        return 0;
    }
    _PyJitRef hash = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, hash,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0) {
        return -1;
    }
    *out_hash = hash;
    return 0;
}

/* Width-specialized (u8, u16, or u32) probe-1 fallback for inline int51 keys on
 * combined DICT_KEYS_GENERAL tables. Sole predecessor is be_emit_dict_probe0_core
 * or emit_dict_int_wide_blocks after verifying PyDict_Type, ma_values == NULL,
 * DICT_KEYS_GENERAL, exact width width_log2, inline int51 key != -1, and
 * 0 <= ix0 < limit with me_key0 != key. */
static int32_t
emit_dict_int_probe1_block(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                           int width_log2, uint8_t is_cold)
{
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&p1, spec, spec->dict_slot);
    _PyJitRef k = dict_spec_load(&p1, spec, spec->key_slot);
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &p1, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &p1, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    _PyJitRef bhash = be_dict_bucket_hash(&p1, 1, hash, const_hash);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = be_pow2_mask_slot(&p1, log2, bhash, &size);
    MJIntrinsicSinkCtx p1sctx = { .be = &p1, .fallback_bid = fb };
    _PyJitEmitSink p1sink = mj_make_intrinsic_sink(&p1sctx);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix0 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &p1sink, keys, size, slot0, width_log2, &idx_bytes, &empty_val, &limit);
    /* Soundness guard: if ep0->me_hash == hash (e.g. 1.0/True/custom __eq__),
     * defer to C lookup instead of advancing past slot 0. */
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix0, 1, NULL, NULL);
    int64_t hash_disp = (int64_t)offsetof(PyDictKeysObject, dk_indices) +
                        (int64_t)offsetof(PyDictKeyEntry, me_hash);
    _PyJitRef me_hash0 = _PyMethodJit_BeLoadAtOff(&p1, ep0, hash_disp, _PyJIT_REP_I64);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_hash0, hash, fb) < 0) {
        return -1;
    }

    /* Probe-1: slot1 = (slot0 * 5 + (hash >> 5) + 1) & (size - 1). */
    _PyJitRef slot1 = be_dict_probe1_slot(&p1, slot0, hash, size);
    _PyJitRef ix1 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &p1sink, keys, size, slot1, width_log2, NULL, NULL, NULL);
    if (spec->empty_bid >= 0) {
        if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ix1,
                         _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, empty_val),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_LtU, ix1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, limit), fb) < 0) {
        return -1;
    }
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep1 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix1, 1, &key_disp, &val_disp);
    _PyJitRef me_key1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, key_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Eq, me_key1, k, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_val1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)spec->hit_pslot, me_val1);
    }
    be_block(&p1)->term = MJ_TERM_JUMP;
    be_block(&p1)->succ[0] = spec->hit_bid;
    return m->failed ? -1 : bid;
}

/* Width-specialized (u8, u16, or u32) probe-1 fallback for exact str keys on
 * combined DICT_KEYS_UNICODE tables (GET / CONTAINS). Sole predecessor is
 * be_emit_dict_probe0_core after verifying dict/subclass, ma_values == NULL,
 * DICT_KEYS_UNICODE, exact width width_log2, exact str key with hash != -1,
 * and 0 <= ix0 < limit with me_key0 != ko. */
static int32_t
emit_dict_str_probe1_block(const MJDictProbeSpec *spec, PyObject *const_ko,
                           Py_hash_t const_hash, int width_log2,
                           uint8_t is_cold)
{
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&p1, spec, spec->dict_slot);
    _PyJitRef ko;
    if (const_ko != NULL) {
        ko = _PyMethodJit_BeConst(&p1, _PyJIT_REP_PTR, (int64_t)(uintptr_t)const_ko);
    }
    else {
        _PyJitRef k = dict_spec_load(&p1, spec, spec->key_slot);
        ko = _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, k);
    }
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&p1, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &p1, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &p1, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeLoadFieldCached(&p1, ko, _PyJIT_FIELD_Unicode_hash,
                                         _PyJIT_REP_I64, -1);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = be_pow2_mask_slot(&p1, log2, hash, &size);
    MJIntrinsicSinkCtx p1sctx = { .be = &p1, .fallback_bid = fb };
    _PyJitEmitSink p1sink = mj_make_intrinsic_sink(&p1sctx);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix0 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &p1sink, keys, size, slot0, width_log2, &idx_bytes, &empty_val, &limit);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix0, 0, &key_disp, &val_disp);
    _PyJitRef me_key0 = _PyMethodJit_BeLoadAtOff(&p1, ep0, key_disp, _PyJIT_REP_PTR);
    _PyJitRef me_hash0 = _PyMethodJit_BeLoadFieldCached(
        &p1, me_key0, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    int32_t same_hash_bid = fb;
#ifdef _Py_COMPACT_ASCII_OBJECT
    uint16_t eq_tpl = 0;
    int32_t eq_bid = -1;
    int32_t eq4_bid = -1;
    int32_t p1_eq_bid = -1;
    if (const_ko == NULL && mj_has_compact_ascii_layout() &&
        spec->next_slot != NULL &&
        special_try_alloc_tpl(m, spec->next_slot, 2, &eq_tpl))
    {
        /* Keep non-interned string equality at the same hotness as probe-1 so
         * hot dynamic-str dicts with non-interned keys stay in .hot without
         * hot->cold page bounces. */
        eq_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
        eq4_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
        p1_eq_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
        if (eq_bid < 0 || eq4_bid < 0 || p1_eq_bid < 0) {
            return -1;
        }
        same_hash_bid = eq_bid;
        _PyMethodJit_BeStoreTpl(&p1, eq_tpl, ep0);
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)(eq_tpl + 1), me_key0);
    }
#endif
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_hash0, hash, same_hash_bid) < 0) {
        return -1;
    }

    _PyJitRef slot1 = be_dict_probe1_slot(&p1, slot0, hash, size);
    _PyJitRef ix1 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &p1sink, keys, size, slot1, width_log2, NULL, NULL, NULL);
    if (spec->empty_bid >= 0) {
        if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ix1,
                         _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, empty_val),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_LtU, ix1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, limit), fb) < 0) {
        return -1;
    }
    _PyJitRef ep1 = _PyJitIntrinsic_EmitDictEntryAddr(
        &p1sink, keys, idx_bytes, ix1, 0, NULL, NULL);
    _PyJitRef me_key1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, key_disp, _PyJIT_REP_PTR);
    int32_t p1_mismatch_bid = fb;
#ifdef _Py_COMPACT_ASCII_OBJECT
    if (p1_eq_bid >= 0) {
        _PyMethodJit_BeStoreTpl(&p1, eq_tpl, ep1);
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)(eq_tpl + 1), me_key1);
        p1_mismatch_bid = p1_eq_bid;
    }
#endif
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Eq, me_key1, ko, p1_mismatch_bid) < 0) {
        return -1;
    }
    _PyJitRef me_val1 = _PyMethodJit_BeLoadAtOff(&p1, ep1, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, me_val1,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&p1, (uint16_t)spec->hit_pslot, me_val1);
    }
    be_block(&p1)->term = MJ_TERM_JUMP;
    be_block(&p1)->succ[0] = spec->hit_bid;

#ifdef _Py_COMPACT_ASCII_OBJECT
    if (eq_bid >= 0) {
        /* Probe-1 hash check feeding the shared compact-ASCII equality block. */
        MJBlockEmit p1eq;
        _PyMethodJit_BeInit(&p1eq, m, p1_eq_bid, spec->site->py_word,
                            spec->phase, NULL);
        _PyJitRef p1_mk = _PyMethodJit_BeLoadTpl(
            &p1eq, (uint16_t)(eq_tpl + 1), _PyJIT_REP_PTR);
        _PyJitRef p1_k = dict_spec_load(&p1eq, spec, spec->key_slot);
        _PyJitRef p1_ko = _PyMethodJit_BeEmitUnary(
            &p1eq, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, p1_k);
        _PyJitRef p1_mh = _PyMethodJit_BeLoadFieldCached(
            &p1eq, p1_mk, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
        _PyJitRef p1_kh = (const_hash != -1)
            ? _PyMethodJit_BeConst(&p1eq, _PyJIT_REP_I64, (int64_t)const_hash)
            : _PyMethodJit_BeLoadFieldCached(&p1eq, p1_ko,
                                             _PyJIT_FIELD_Unicode_hash,
                                             _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&p1eq, _PyJIT_OP_arith_Eq, p1_mh, p1_kh, fb) < 0) {
            return -1;
        }
        be_block(&p1eq)->term = MJ_TERM_JUMP;
        be_block(&p1eq)->succ[0] = eq_bid;

        /* Same 64-bit hash, distinct exact-str pointers: inline compact-ASCII
         * overlapping word equality for 4..7 bytes (two 32-bit loads) and
         * 8..16 bytes (two 64-bit loads) with zero OOB reads to hit without C
         * lookup/memcmp on non-interned keys (graphs/YAML/JSON/SQL/URLs). */
        MJBlockEmit eq;
        _PyMethodJit_BeInit(&eq, m, eq_bid, spec->site->py_word, spec->phase, NULL);
        _PyJitRef e_ep = _PyMethodJit_BeLoadTpl(&eq, eq_tpl, _PyJIT_REP_PTR);
        _PyJitRef e_mk = _PyMethodJit_BeLoadTpl(&eq, (uint16_t)(eq_tpl + 1), _PyJIT_REP_PTR);
        _PyJitRef ek = dict_spec_load(&eq, spec, spec->key_slot);
        _PyJitRef eko = _PyMethodJit_BeEmitUnary(&eq, _PyJIT_OP_val_AsObject,
                                                 _PyJIT_REP_PTR, ek);
        _PyJitRef f0 = _PyMethodJit_BeLoadFieldCached(
            &eq, e_mk, _PyJIT_FIELD_Unicode_flags, _PyJIT_REP_I64, -1);
        _PyJitRef f1 = _PyMethodJit_BeLoadFieldCached(
            &eq, eko, _PyJIT_FIELD_Unicode_flags, _PyJIT_REP_I64, -1);
        _PyJitRef fboth = be_arith_i64(&eq, _PyJIT_OP_arith_And, f0, f1);
        _PyJitRef mask = _PyMethodJit_BeConst(
            &eq, _PyJIT_REP_I64, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
        _PyJitRef masked = be_arith_i64(&eq, _PyJIT_OP_arith_And, fboth, mask);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, masked, mask, fb) < 0) {
            return -1;
        }
        _PyJitRef len0 = _PyMethodJit_BeLoadFieldCached(
            &eq, e_mk, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
        _PyJitRef len1 = _PyMethodJit_BeLoadFieldCached(
            &eq, eko, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, len0, len1, fb) < 0) {
            return -1;
        }
        _PyJitRef tail = be_arith_i64(
            &eq, _PyJIT_OP_arith_Sub, len0,
            _PyMethodJit_BeConst(&eq, _PyJIT_REP_I64, 8));
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_LtU, tail,
                         _PyMethodJit_BeConst(&eq, _PyJIT_REP_I64, 9),
                         eq4_bid) < 0) {
            return -1;
        }
        int64_t data_off = (int64_t)sizeof(PyASCIIObject);
        _PyJitRef a0 = _PyMethodJit_BeLoadAtOff(&eq, e_mk, data_off, _PyJIT_REP_I64);
        _PyJitRef b0 = _PyMethodJit_BeLoadAtOff(&eq, eko, data_off, _PyJIT_REP_I64);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, a0, b0, fb) < 0) {
            return -1;
        }
        _PyJitRef p0 = _PyMethodJit_BeEmitBinop(
            &eq, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, e_mk, tail);
        _PyJitRef p1p = _PyMethodJit_BeEmitBinop(
            &eq, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, eko, tail);
        _PyJitRef a1 = _PyMethodJit_BeLoadAtOff(&eq, p0, data_off, _PyJIT_REP_I64);
        _PyJitRef b1 = _PyMethodJit_BeLoadAtOff(&eq, p1p, data_off, _PyJIT_REP_I64);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, a1, b1, fb) < 0) {
            return -1;
        }
        _PyJitRef ev = _PyMethodJit_BeLoadAtOff(&eq, e_ep, val_disp, _PyJIT_REP_WORD);
        if (be_guard_cmp(&eq, _PyJIT_OP_arith_Ne, ev,
                         _PyMethodJit_BeConst(&eq, _PyJIT_REP_WORD, 0), fb) < 0) {
            return -1;
        }
        if (spec->op_kind == MJ_DICT_OP_GET) {
            _PyMethodJit_BeStoreTpl(&eq, (uint16_t)spec->hit_pslot, ev);
        }
        be_block(&eq)->term = MJ_TERM_JUMP;
        be_block(&eq)->succ[0] = spec->hit_bid;

        /* 4..7-byte compact-ASCII equality via two overlapping 32-bit loads.
         * Sole predecessor is eq_bid after verifying both strings are compact
         * ASCII with equal length outside 8..16. */
        MJBlockEmit eq4;
        _PyMethodJit_BeInit(&eq4, m, eq4_bid, spec->site->py_word,
                            spec->phase, NULL);
        _PyJitRef e4_ep = _PyMethodJit_BeLoadTpl(&eq4, eq_tpl, _PyJIT_REP_PTR);
        _PyJitRef e4_mk = _PyMethodJit_BeLoadTpl(
            &eq4, (uint16_t)(eq_tpl + 1), _PyJIT_REP_PTR);
        _PyJitRef e4_k = dict_spec_load(&eq4, spec, spec->key_slot);
        _PyJitRef e4_ko = _PyMethodJit_BeEmitUnary(
            &eq4, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, e4_k);
        _PyJitRef e4_len = _PyMethodJit_BeLoadFieldCached(
            &eq4, e4_mk, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
        _PyJitRef tail4 = be_arith_i64(
            &eq4, _PyJIT_OP_arith_Sub, e4_len,
            _PyMethodJit_BeConst(&eq4, _PyJIT_REP_I64, 4));
        if (be_guard_cmp(&eq4, _PyJIT_OP_arith_LtU, tail4,
                         _PyMethodJit_BeConst(&eq4, _PyJIT_REP_I64, 4), fb) < 0) {
            return -1;
        }
        _PyJitRef w0 = _PyMethodJit_BeLoadU32At(&eq4, e4_mk, data_off);
        _PyJitRef z0 = _PyMethodJit_BeLoadU32At(&eq4, e4_ko, data_off);
        if (be_guard_cmp(&eq4, _PyJIT_OP_arith_Eq, w0, z0, fb) < 0) {
            return -1;
        }
        _PyJitRef q0 = _PyMethodJit_BeEmitBinop(
            &eq4, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, e4_mk, tail4);
        _PyJitRef q1 = _PyMethodJit_BeEmitBinop(
            &eq4, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, e4_ko, tail4);
        _PyJitRef w1 = _PyMethodJit_BeLoadU32At(&eq4, q0, data_off);
        _PyJitRef z1 = _PyMethodJit_BeLoadU32At(&eq4, q1, data_off);
        if (be_guard_cmp(&eq4, _PyJIT_OP_arith_Eq, w1, z1, fb) < 0) {
            return -1;
        }
        _PyJitRef ev4 = _PyMethodJit_BeLoadAtOff(&eq4, e4_ep, val_disp, _PyJIT_REP_WORD);
        if (be_guard_cmp(&eq4, _PyJIT_OP_arith_Ne, ev4,
                         _PyMethodJit_BeConst(&eq4, _PyJIT_REP_WORD, 0), fb) < 0) {
            return -1;
        }
        if (spec->op_kind == MJ_DICT_OP_GET) {
            _PyMethodJit_BeStoreTpl(&eq4, (uint16_t)spec->hit_pslot, ev4);
        }
        be_block(&eq4)->term = MJ_TERM_JUMP;
        be_block(&eq4)->succ[0] = spec->hit_bid;
    }
#endif
    return m->failed ? -1 : bid;
}

#ifdef _Py_COMPACT_ASCII_OBJECT
/* Compact cold block for constant 1..16-byte compact-ASCII dict lookups when
 * probe-0 finds a non-identical string key (e.g., YAML/JSON/msgspec-decoded
 * records): checks compact-ASCII flag, length, and 1-2 immediate word compares
 * to hit directly without a C lookup or memcmp. */
static int32_t
emit_dict_str_const_eq_block(const MJDictProbeSpec *spec, PyObject *const_ko,
                             Py_hash_t const_hash, int width_log2)
{
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit eq;
    _PyMethodJit_BeInit(&eq, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&eq, spec, spec->dict_slot);
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&eq, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &eq, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &eq, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&eq, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeLoadFieldCached(
              &eq,
              _PyMethodJit_BeConst(&eq, _PyJIT_REP_PTR,
                                   (int64_t)(uintptr_t)const_ko),
              _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot0 = be_pow2_mask_slot(&eq, log2, hash, &size);
    MJIntrinsicSinkCtx sctx = { .be = &eq, .fallback_bid = fb };
    _PyJitEmitSink sink = mj_make_intrinsic_sink(&sctx);
    _PyJitRef idx_bytes = _PyJIT_NO_REF;
    int64_t empty_val = 0, limit = 0;
    _PyJitRef ix0 = _PyJitIntrinsic_EmitDictLoadIndexWidth(
        &sink, keys, size, slot0, width_log2, &idx_bytes, &empty_val, &limit);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep0 = _PyJitIntrinsic_EmitDictEntryAddr(
        &sink, keys, idx_bytes, ix0, 0, &key_disp, &val_disp);
    _PyJitRef me_key0 = _PyMethodJit_BeLoadAtOff(&eq, ep0, key_disp, _PyJIT_REP_PTR);
    _PyJitRef f0 = _PyMethodJit_BeLoadFieldCached(
        &eq, me_key0, _PyJIT_FIELD_Unicode_flags, _PyJIT_REP_I64, -1);
    _PyJitRef mask = _PyMethodJit_BeConst(
        &eq, _PyJIT_REP_I64, (int64_t)_PyUnicode_STATE_COMPACT_ASCII_MASK);
    _PyJitRef masked = be_arith_i64(&eq, _PyJIT_OP_arith_And, f0, mask);
    if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, masked, mask, fb) < 0) {
        return -1;
    }
    Py_ssize_t clen = PyUnicode_GET_LENGTH(const_ko);
    _PyJitRef len0 = _PyMethodJit_BeLoadFieldCached(
        &eq, me_key0, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&eq, _PyJIT_OP_arith_Eq, len0,
                     _PyMethodJit_BeConst(&eq, _PyJIT_REP_I64, (int64_t)clen),
                     fb) < 0) {
        return -1;
    }
    const uint8_t *cdata = (const uint8_t *)PyUnicode_1BYTE_DATA(const_ko);
    _PyJitRef ok = _PyJitIntrinsic_EmitAsciiBytesEq(
        &sink, me_key0, (int64_t)sizeof(PyASCIIObject), cdata, clen);
    if (_PyMethodJit_BeEmitGuard(&eq, ok, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val0 = _PyMethodJit_BeLoadAtOff(&eq, ep0, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&eq, _PyJIT_OP_arith_Ne, me_val0,
                     _PyMethodJit_BeConst(&eq, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&eq, (uint16_t)spec->hit_pslot, me_val0);
    }
    be_block(&eq)->term = MJ_TERM_JUMP;
    be_block(&eq)->succ[0] = spec->hit_bid;
    return m->failed ? -1 : bid;
}
#endif

/* Out-of-line 32-bit index (16 <= log2 <= 31) string-key dict probe block.
 * Sole predecessor is the unified u8/u16 hot block after verifying
 * PyDict_Type, watcher mask (for STORE), ma_values == NULL,
 * DICT_KEYS_UNICODE, exact str key, hash != -1, and failing 3 <= log2 <= 15. */
static int32_t
emit_dict_str_wide_blocks(const MJDictProbeSpec *spec,
                          PyObject *const_ko, Py_hash_t const_hash)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "Wide str dict probe assumes 16-byte PyDictUnicodeEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Wide str dict probe assumes DKIX_EMPTY == -1");
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (bid < 0) {
        return -1;
    }
    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&wbe, spec, spec->dict_slot);
    _PyJitRef ko;
    if (const_ko != NULL) {
        ko = _PyMethodJit_BeConst(&wbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)const_ko);
    }
    else {
        _PyJitRef k = dict_spec_load(&wbe, spec, spec->key_slot);
        ko = _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_AsObject,
                                      _PyJIT_REP_PTR, k);
    }
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &wbe, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &wbe, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_u32 = be_arith_i64(
        &wbe, _PyJIT_OP_arith_Sub, log2,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 16));
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, log2_u32,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 16), fb) < 0) {
        return -1;
    }
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeLoadFieldCached(&wbe, ko, _PyJIT_FIELD_Unicode_hash,
                                         _PyJIT_REP_I64, -1);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(&wbe, log2, hash, &size);
    _PyJitRef ix_ptr = be_ptr_at_indexed_off(&wbe, keys, slot, 2, 0);
    _PyJitRef ix = _PyMethodJit_BeLoadU32At(
        &wbe, ix_ptr, (int64_t)offsetof(PyDictKeysObject, dk_indices));
    if (spec->empty_bid >= 0) {
        if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Ne, ix,
                         _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 0xFFFFFFFFLL),
                         spec->empty_bid) < 0) {
            return -1;
        }
    }
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, ix, size, fb) < 0) {
        return -1;
    }
    _PyJitRef idx_bytes = be_arith_i64(
        &wbe, _PyJIT_OP_arith_Shl, size,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 2));
    MJIntrinsicSinkCtx wsctx = { .be = &wbe, .fallback_bid = fb };
    _PyJitEmitSink wsink = mj_make_intrinsic_sink(&wsctx);
    int64_t key_disp = 0, val_disp = 0;
    _PyJitRef ep_base = _PyJitIntrinsic_EmitDictEntryAddr(
        &wsink, keys, idx_bytes, ix, 0, &key_disp, &val_disp);
    _PyJitRef me_key = _PyMethodJit_BeLoadAtOff(&wbe, ep_base, key_disp, _PyJIT_REP_PTR);
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Eq, me_key, ko, fb) < 0) {
        return -1;
    }
    _PyJitRef me_val = _PyMethodJit_BeLoadAtOff(&wbe, ep_base, val_disp, _PyJIT_REP_WORD);
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_Ne, me_val,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_WORD, 0), fb) < 0) {
        return -1;
    }
    if (spec->op_kind == MJ_DICT_OP_GET) {
        _PyMethodJit_BeStoreTpl(&wbe, (uint16_t)spec->hit_pslot, me_val);
    }
    else if (spec->op_kind == MJ_DICT_OP_STORE) {
        _PyJitRef v = site_load_slot(spec->site, &wbe, spec->val_slot);
        _PyJitRef nv = _PyMethodJit_BeDup(&wbe, v);
        _PyMethodJit_BeStoreOwnedAtOff(&wbe, ep_base, val_disp, nv);
        _PyMethodJit_BeCloseEx(&wbe, me_val, spec->site->ic != NULL);
    }
    be_block(&wbe)->term = MJ_TERM_JUMP;
    be_block(&wbe)->succ[0] = spec->hit_bid;
    return m->failed ? -1 : bid;
}

/* Out-of-line 32-bit index (16 <= log2 <= 31) integer-key dict probe block
 * for GET / CONTAINS / dict.get (stores are handled directly inside
 * _PyJitIntrinsic_EmitDictSetItemCfg). Sole predecessor is the u16 block of
 * be_emit_dict_probe0_core after verifying PyDict_Type/subclass, ma_values == NULL,
 * DICT_KEYS_GENERAL, inline int51 key != -1, and failing 3 <= log2 <= 15. */
static int32_t
emit_dict_int_wide_blocks(const MJDictProbeSpec *spec, Py_hash_t const_hash,
                          uint8_t is_cold, int emit_probe1)
{
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "Wide int dict probe assumes 24-byte PyDictKeyEntry");
    static_assert(DKIX_EMPTY == -1,
                  "Wide int dict probe assumes DKIX_EMPTY == -1");
    if (spec->op_kind == MJ_DICT_OP_STORE) {
        return spec->fallback_bid;
    }
    MJMethod *m = spec->site->m;
    int32_t fb = spec->fallback_bid;
    int32_t bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (bid < 0) {
        return -1;
    }
    int32_t p1_u32 = fb;
    if (emit_probe1) {
        p1_u32 = emit_dict_int_probe1_block(spec, const_hash, 2, 1);
        if (p1_u32 < 0) {
            return -1;
        }
    }
    MJBlockEmit wbe;
    _PyMethodJit_BeInit(&wbe, m, bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef d = dict_spec_load(&wbe, spec, spec->dict_slot);
    _PyJitRef k = dict_spec_load(&wbe, spec, spec->key_slot);
    _PyJitRef do_ = _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, d);
    _PyJitRef keys = _PyMethodJit_BeLoadFieldCached(
        &wbe, do_, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef log2 = _PyMethodJit_BeLoadFieldCached(
        &wbe, keys, _PyJIT_FIELD_DictKeys_log2_size, _PyJIT_REP_I64, -1);
    _PyJitRef log2_u32 = be_arith_i64(
        &wbe, _PyJIT_OP_arith_Sub, log2,
        _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 16));
    if (be_guard_cmp(&wbe, _PyJIT_OP_arith_LtU, log2_u32,
                     _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, 16), fb) < 0) {
        return -1;
    }
    _PyJitRef hash = (const_hash != -1)
        ? _PyMethodJit_BeConst(&wbe, _PyJIT_REP_I64, (int64_t)const_hash)
        : _PyMethodJit_BeEmitUnary(&wbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, k);
    _PyJitRef bhash = be_dict_bucket_hash(&wbe, 1, hash, const_hash);
    _PyJitRef size = _PyJIT_NO_REF;
    _PyJitRef slot = be_pow2_mask_slot(&wbe, log2, bhash, &size);
    if (be_emit_dict_probe0_tail(&wbe, spec, keys, size, slot, k,
                                 1, 2, spec->empty_bid, p1_u32) < 0) {
        return -1;
    }
    return m->failed ? -1 : bid;
}

static inline MJContainerOpKind
dict_op_to_container_op(MJDictOpKind op_kind)
{
    if (op_kind == MJ_DICT_OP_CONTAINS) {
        return MJ_COP_DICT_CONTAINS;
    }
    if (op_kind == MJ_DICT_OP_STORE) {
        return MJ_COP_DICT_STORE;
    }
    return MJ_COP_DICT_GET;
}

int
_PyMethodSpecial_EmitDictProbe0(MJBlockEmit *be, const MJDictProbeSpec *spec,
                          _PyJitRef dict_ref, _PyJitRef key_ref,
                          _PyJitRef val_ref, MJDictKeyKind kkind,
                          PyObject *const_ko, Py_hash_t const_hash)
{
    MJMethod *m = spec->site->m;
    int allow_empty = (spec->op_kind == MJ_DICT_OP_STORE && spec->allow_empty_insert);
    MJContainerShape sh = mj_read_container_shape(
        spec->site, spec->fb, be_block(be)->is_cold,
        dict_op_to_container_op(spec->op_kind));
    MJContainerPlan plan = mj_plan_container_op(&sh, kkind);

    if (plan.key_plan == MJ_CKEY_NONE) {
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = spec->fallback_bid;
        return m->failed ? -1 : 0;
    }

    if (kkind == MJ_DKEY_CONST_STR) {
        int32_t log2_fail = spec->fallback_bid;
        if (!allow_empty && plan.emit_u32_sibling) {
            log2_fail = emit_dict_str_wide_blocks(spec, const_ko, const_hash);
            if (log2_fail < 0) {
                return -1;
            }
        }
        _PyJitRef ko = _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                            (int64_t)(uintptr_t)const_ko);
        _PyJitRef hash = _PyJIT_NO_REF;
        if (be_emit_dict_str_hash(be, ko, const_hash, spec->fallback_bid, &hash) < 0) {
            return -1;
        }
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, hash, ko, val_ref,
            MJ_DICT_KMODE_STR, const_ko, const_hash, log2_fail);
    }
    if (kkind == MJ_DKEY_CONST_INT || kkind == MJ_DKEY_CONST_PTR) {
        int kmode = (kkind == MJ_DKEY_CONST_INT)
            ? MJ_DICT_KMODE_INT : MJ_DICT_KMODE_PTR;
        int32_t log2_fail = spec->fallback_bid;
        if (kkind == MJ_DKEY_CONST_INT && spec->op_kind != MJ_DICT_OP_STORE &&
            plan.emit_u32_sibling)
        {
            log2_fail = emit_dict_int_wide_blocks(
                spec, const_hash, plan.u32_cold, plan.emit_probe1);
            if (log2_fail < 0) {
                return -1;
            }
        }
        _PyJitRef hash = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)const_hash);
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, hash, key_ref, val_ref,
            kmode, NULL, const_hash, log2_fail);
    }
    if (kkind == MJ_DKEY_KNOWN_INT) {
        int32_t log2_fail = spec->fallback_bid;
        if (spec->op_kind != MJ_DICT_OP_STORE && plan.emit_u32_sibling) {
            log2_fail = emit_dict_int_wide_blocks(
                spec, -1, plan.u32_cold, plan.emit_probe1);
            if (log2_fail < 0) {
                return -1;
            }
        }
        _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, key_ref);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ihash,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                         spec->fallback_bid) < 0) {
            return -1;
        }
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, ihash, key_ref, val_ref,
            MJ_DICT_KMODE_INT, NULL, -1, log2_fail);
    }

    /* Dynamic key: emit only the planned key variant(s) and index width(s). */
    if (plan.key_plan == MJ_CKEY_INT51) {
        int32_t int_wide = spec->fallback_bid;
        if (spec->op_kind != MJ_DICT_OP_STORE && plan.emit_u32_sibling) {
            int_wide = emit_dict_int_wide_blocks(
                spec, -1, plan.u32_cold, plan.emit_probe1);
            if (int_wide < 0) {
                return -1;
            }
        }
        _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, key_ref, key_ref);
        if (_PyMethodJit_BeEmitGuard(be, is_int, spec->fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, key_ref);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, ihash,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                         spec->fallback_bid) < 0) {
            return -1;
        }
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, ihash, key_ref, val_ref,
            MJ_DICT_KMODE_INT, NULL, -1, int_wide);
    }

    if (plan.key_plan == MJ_CKEY_PTR) {
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, key_ref);
        if (_PyMethodJit_BeEmitGuard(be, is_obj, spec->fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef pko = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                                 _PyJIT_REP_PTR, key_ref);
        _PyJitRef pktp = _PyMethodJit_BeLoadFieldCached(
            be, pko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef phfn = _PyMethodJit_BeLoadFieldCached(
            be, pktp, _PyJIT_FIELD_Type_hash, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, phfn,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)PyObject_GenericHash),
                         spec->fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef phash = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, pko,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 4));
        return be_emit_dict_probe0_core(
            be, spec, &plan, dict_ref, phash, key_ref, _PyJIT_NO_REF,
            MJ_DICT_KMODE_PTR, NULL, -1, spec->fallback_bid);
    }

    int emit_int_branch = (plan.key_plan == MJ_CKEY_POLY_STR_INT);
    int emit_ptr_branch = (emit_int_branch && plan.emit_ptr_cold &&
                           spec->op_kind != MJ_DICT_OP_STORE);
    int32_t str_wide = spec->fallback_bid;
    if (!allow_empty && plan.emit_u32_sibling) {
        str_wide = emit_dict_str_wide_blocks(spec, NULL, -1);
        if (str_wide < 0) {
            return -1;
        }
    }
    int32_t int_bid = spec->fallback_bid;
    if (emit_int_branch) {
        int_bid = _PyMethodJit_NewBlock(m, -1, plan.secondary_cold);
        if (int_bid < 0) {
            return -1;
        }
    }
    int32_t ptr_bid = spec->fallback_bid;
    if (emit_ptr_branch) {
        ptr_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (ptr_bid < 0) {
            return -1;
        }
    }

    /* Hot block: exact str -> DICT_KEYS_UNICODE with planned width. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, key_ref);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, int_bid) < 0) {
        return -1;
    }
    _PyJitRef ko = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, key_ref);
    _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     ptr_bid) < 0) {
        return -1;
    }
    _PyJitRef shash = _PyJIT_NO_REF;
    if (be_emit_dict_str_hash(be, ko, -1, spec->fallback_bid, &shash) < 0 ||
        be_emit_dict_probe0_core(be, spec, &plan, dict_ref, shash, ko, val_ref,
                                 MJ_DICT_KMODE_STR, NULL, -1, str_wide) < 0) {
        return -1;
    }

    if (!emit_int_branch) {
        return m->failed ? -1 : 0;
    }

    /* Secondary cold int51 block (polymorphic/unobserved only). */
    MJContainerPlan cold_plan = plan;
    cold_plan.u16_cold = 1;
    cold_plan.u32_cold = 1;
    cold_plan.probe1_cold = 1;
    int32_t int_wide = spec->fallback_bid;
    if (spec->op_kind != MJ_DICT_OP_STORE && cold_plan.emit_u32_sibling) {
        int_wide = emit_dict_int_wide_blocks(spec, -1, 1, 0);
        if (int_wide < 0) {
            return -1;
        }
    }
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, int_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef id = dict_spec_load(&ibe, spec, spec->dict_slot);
    _PyJitRef ik = dict_spec_load(&ibe, spec, spec->key_slot);
    _PyJitRef iv_val = spec->val_slot >= 0
        ? dict_spec_load(&ibe, spec, spec->val_slot) : _PyJIT_NO_REF;
    _PyJitRef is_int = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, ik, ik);
    if (_PyMethodJit_BeEmitGuard(&ibe, is_int, spec->fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ihash = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, ik);
    if (be_guard_cmp(&ibe, _PyJIT_OP_arith_Ne, ihash,
                     _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1),
                     spec->fallback_bid) < 0 ||
        be_emit_dict_probe0_core(&ibe, spec, &cold_plan, id, ihash, ik, iv_val,
                                 MJ_DICT_KMODE_INT, NULL, -1, int_wide) < 0) {
        return -1;
    }

    if (!emit_ptr_branch) {
        return m->failed ? -1 : 0;
    }

    /* Cold pointer-hashed object block (unobserved loops only). */
    MJContainerPlan ptr_plan = cold_plan;
    ptr_plan.hot_width = MJ_CDICT_W_U8;
    ptr_plan.emit_u16_sibling = 1;
    ptr_plan.emit_u32_sibling = 0;
    ptr_plan.emit_probe1 = 0;
    MJBlockEmit pbe;
    _PyMethodJit_BeInit(&pbe, m, ptr_bid, spec->site->py_word, spec->phase, NULL);
    _PyJitRef pd = dict_spec_load(&pbe, spec, spec->dict_slot);
    _PyJitRef pk = dict_spec_load(&pbe, spec, spec->key_slot);
    _PyJitRef pko = _PyMethodJit_BeEmitUnary(&pbe, _PyJIT_OP_val_AsObject,
                                             _PyJIT_REP_PTR, pk);
    _PyJitRef pktp = _PyMethodJit_BeLoadFieldCached(
        &pbe, pko, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef phfn = _PyMethodJit_BeLoadFieldCached(
        &pbe, pktp, _PyJIT_FIELD_Type_hash, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&pbe, _PyJIT_OP_arith_Eq, phfn,
                     _PyMethodJit_BeConst(&pbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)PyObject_GenericHash),
                     spec->fallback_bid) < 0) {
        return -1;
    }
    /* For 8-byte aligned pointers, _Py_HashPointerInline(p) & ((1<<log2)-1)
     * equals ((intptr_t)p >> 4) & ((1<<log2)-1) for all log2 < 16. */
    _PyJitRef phash = _PyMethodJit_BeEmitBinop(
        &pbe, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, pko,
        _PyMethodJit_BeConst(&pbe, _PyJIT_REP_I64, 4));
    return be_emit_dict_probe0_core(&pbe, spec, &ptr_plan, pd, phash, pk,
                                    _PyJIT_NO_REF, MJ_DICT_KMODE_PTR,
                                    NULL, -1, spec->fallback_bid);
}

static int
dict_fb_wants_subclass(const _PyFbHeader *fh)
{
    if (fh == NULL || fh->kind != FB_BINARY) {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 ||
        fb->lhs_version == PyDict_Type.tp_version_tag)
    {
        return 0;
    }
    PyTypeObject *tp = _PyType_LookupByVersion(fb->lhs_version);
    return tp != NULL && (tp->tp_flags & Py_TPFLAGS_DICT_SUBCLASS) != 0;
}

static int
try_inline_dict_first_probe(const MJInlineSite *site, uint16_t *next_slot,
                            MJBlockEmit *be,
                            const _PyJitRef *args, const _PyFbHeader *fh,
                            int32_t hit_bid, int16_t hit_pslot,
                            int32_t absent_bid)
{
    MJMethod *m = site->m;
    if (hit_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (dict_slot < 0 || key_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }
    MJContainerShape sh = mj_read_container_shape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_GET);
    MJContainerPlan plan = mj_plan_container_op(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictFirstProbe;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictFirstProbe);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = hit_bid;
    fb_blk->succ[1] = absent_bid;
    fb_blk->u.cases.payload_slot[0] = hit_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    int32_t empty_bid = absent_bid;
    if (site->ic == NULL && !be_block(be)->is_cold) {
        const MJTryHandlerInfo *th = _PyMethodJit_FindTryHandler(
            m, site->py_word, PyExc_KeyError);
        if (th != NULL) {
            empty_bid = _PyMethodJit_EmitTryElideBlock(
                m, site->py_word, be->frame_phase, th, absent_bid);
            if (empty_bid < 0) {
                return -1;
            }
        }
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = hit_bid,
        .hit_pslot = hit_pslot,
        .empty_bid = empty_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .allow_dict_subclass = (empty_bid == absent_bid &&
                                dict_fb_wants_subclass(fh)) ? 1 : 0,
        .fb = fh,
        .next_slot = next_slot,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline exact-dict lookup for GetItem.Generic (obj.Subscript) inside a pure
 * `try: d[k] except KeyError:` region so miss-heavy dict sites that deoptimized
 * from GetItem.Dict still elide KeyError allocation and unwinding. */
static int
try_inline_dict_subscript_try(const MJInlineSite *site, MJBlockEmit *be,
                              const _PyJitRef *args, const _PyFbHeader *fh,
                              int32_t ok_bid, int16_t ok_pslot,
                              int32_t err_bid)
{
    MJMethod *m = site->m;
    if (site->ic != NULL || be_block(be)->is_cold || ok_pslot < 0 ||
        fh == NULL || fh->kind != FB_BINARY ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 20)
    {
        return 0;
    }
    const MJTryHandlerInfo *th = _PyMethodJit_FindTryHandler(
        m, site->py_word, PyExc_KeyError);
    if (th == NULL) {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 ||
        _PyType_LookupByVersion(fb->lhs_version) != &PyDict_Type) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (dict_slot < 0 || key_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(
        be, args[1], &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }
    MJContainerShape sh = mj_read_container_shape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_GET);
    MJContainerPlan plan = mj_plan_container_op(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_Subscript;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_Subscript);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    int32_t elide_bid = _PyMethodJit_EmitTryElideBlock(
        m, site->py_word, be->frame_phase, th, fallback_bid);
    if (elide_bid < 0) {
        return -1;
    }

    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef dobj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, dobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyDict_Type),
                     fallback_bid) < 0) {
        return -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_GET,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = -1,
        .hit_bid = ok_bid,
        .hit_pslot = ok_pslot,
        .empty_bid = elide_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .fb = fh,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                        kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
try_inline_dict_contains(const MJInlineSite *site, MJBlockEmit *be,
                         const _PyJitRef *args, const _PyFbHeader *fh,
                         int32_t yes_bid, int32_t no_bid,
                         int32_t err_bid)
{
    MJMethod *m = site->m;
    if (be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int item_slot = site_find_src_slot(site, 0);
    int dict_slot = site_find_src_slot(site, 1);
    if (item_slot < 0 || dict_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }
    MJContainerShape sh = mj_read_container_shape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_CONTAINS);
    MJContainerPlan plan = mj_plan_container_op(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictContains;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 3;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictContains);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, item_slot);
    fb_blk->succ[0] = yes_bid;
    fb_blk->succ[1] = no_bid;
    fb_blk->succ[2] = err_bid;
    for (int ci = 0; ci < 3; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_CONTAINS,
        .dict_slot = dict_slot,
        .key_slot = item_slot,
        .val_slot = -1,
        .hit_bid = yes_bid,
        .hit_pslot = -1,
        .empty_bid = no_bid,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .fb = fh,
    };
    if (_PyMethodSpecial_EmitDictProbe0(be, &spec, args[0], args[1], _PyJIT_NO_REF,
                                  kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

#ifdef _Py_NO_GC_HEAD
static int
dict_store_val_is_const_non_gc(const MJBlockEmit *be, _PyJitRef val_ref)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (val_ref >= ir->nins || ir->ins[val_ref].op != _PyJIT_OP_trace_Const ||
        ir->ins[val_ref].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    PyValueBorrow v = { (uintptr_t)ir->ins[val_ref].imm };
    if (!PyValue_IsObject(v)) {
        return 1;
    }
    PyObject *vo = PyValue_AsKnownObjectBorrow(v);
    return (vo->ob_flags & _Py_OBJ_HAVE_GC) == 0;
}

static int
be_guard_obj_flag_bits(MJBlockEmit *be, _PyJitRef obj_val, uint16_t field,
                       int64_t mask, uint16_t cmp_op, int32_t fail_bid)
{
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_val);
    _PyJitRef bits = _PyMethodJit_BeLoadFieldCached(
        be, obj, field, _PyJIT_REP_I64, -1);
    _PyJitRef masked = be_arith_i64(
        be, _PyJIT_OP_arith_And, bits,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, mask));
    return be_guard_cmp(be, cmp_op, masked,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                        fail_bid);
}
#endif

static inline _PyJitRef
dict_store_reload_slot(const MJDictProbeSpec *spec, MJBlockEmit *be, int16_t slot)
{
    return spec->use_tpl_slots
        ? _PyMethodJit_BeLoadTpl(be, (uint16_t)slot, _PyJIT_REP_WORD)
        : site_load_slot(spec->site, be, slot);
}

static int
be_emit_dict_store_with_gc_guard(MJBlockEmit *be, const MJDictProbeSpec *spec,
                                 _PyJitRef dict_ref, _PyJitRef key_ref,
                                 _PyJitRef val_ref, MJDictKeyKind kkind,
                                 PyObject *const_ko, Py_hash_t const_hash)
{
    MJMethod *m = spec->site->m;
#ifdef _Py_NO_GC_HEAD
    if (!dict_store_val_is_const_non_gc(be, val_ref)) {
        /* Soundness guard for primitive-only dict GC untracking:
         * if val is a heap object and dict is untracked, check whether val
         * carries _Py_OBJ_HAVE_GC in a cold block and bail to C fallback
         * (which re-tracks dict) before mutating me_value. Primitive values
         * (int51/float/bool/None) skip all memory loads and stay inline. */
        int32_t probe_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t untracked_chk_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (probe_bid < 0 || untracked_chk_bid < 0) {
            return -1;
        }
        _PyJitRef val_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, val_ref);
        if (_PyMethodJit_BeEmitGuard(be, val_is_obj, probe_bid) < 0) {
            return -1;
        }
        if (be_guard_obj_flag_bits(be, dict_ref,
                                   _PyJIT_FIELD_Object_gc_bits,
                                   (int64_t)_PyGC_BITS_TRACKED,
                                   _PyJIT_OP_arith_Ne, untracked_chk_bid) < 0) {
            return -1;
        }
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = probe_bid;

        MJBlockEmit ube;
        _PyMethodJit_BeInit(&ube, m, untracked_chk_bid, spec->site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef uv = dict_store_reload_slot(spec, &ube, spec->val_slot);
        if (be_guard_obj_flag_bits(&ube, uv,
                                   _PyJIT_FIELD_Object_ob_flags,
                                   (int64_t)_Py_OBJ_HAVE_GC,
                                   _PyJIT_OP_arith_Eq, spec->fallback_bid) < 0) {
            return -1;
        }
        be_block(&ube)->term = MJ_TERM_JUMP;
        be_block(&ube)->succ[0] = probe_bid;

        MJBlockEmit pbe;
        _PyMethodJit_BeInit(&pbe, m, probe_bid, spec->site->py_word,
                            be->frame_phase, NULL);
        _PyJitRef pd = dict_store_reload_slot(spec, &pbe, spec->dict_slot);
        _PyJitRef pk = dict_store_reload_slot(spec, &pbe, spec->key_slot);
        _PyJitRef pv = dict_store_reload_slot(spec, &pbe, spec->val_slot);
        if (_PyMethodSpecial_EmitDictProbe0(&pbe, spec, pd, pk, pv,
                                            kkind, const_ko, const_hash) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
#endif
    if (_PyMethodSpecial_EmitDictProbe0(be, spec, dict_ref, key_ref, val_ref,
                                        kkind, const_ko, const_hash) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
try_inline_dict_store(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      const _PyFbHeader *fh,
                      int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int dict_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    int val_slot = site_find_src_slot(site, 2);
    if (dict_slot < 0 || key_slot < 0 || val_slot < 0) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED) {
        return 0;
    }
    MJContainerShape sh = mj_read_container_shape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_STORE);
    MJContainerPlan plan = mj_plan_container_op(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictStore;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictStore);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, dict_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, val_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_STORE,
        .dict_slot = dict_slot,
        .key_slot = key_slot,
        .val_slot = val_slot,
        .hit_bid = ok_bid,
        .hit_pslot = -1,
        .empty_bid = -1,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .use_tpl_slots = 0,
        .take_kv = 0,
        .allow_empty_insert = (kkind != MJ_DKEY_CONST_PTR),
        .allow_dict_subclass = dict_fb_wants_subclass(fh) ? 1 : 0,
        .fb = fh,
        .next_slot = next_slot,
    };
    return be_emit_dict_store_with_gc_guard(
        be, &spec, args[0], args[1], args[2], kkind, const_ko, const_hash);
}

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
/* Inline obj.DictPut (AddEntry.Put for dict comprehensions `{k: v for ...}`):
 * key and value are already owned (taken by own.Take), so empty-slot insert
 * moves them straight into dk_entries with zero dup/close overhead. */
static int
try_inline_dict_put(const MJInlineSite *site, uint16_t *next_slot,
                    MJBlockEmit *be, const _PyJitRef *args,
                    int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || be_block(be)->is_cold ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    PyObject *const_ko = NULL;
    Py_hash_t const_hash = -1;
    MJDictKeyKind kkind = _PyMethodSpecial_DictClassifyKey(be, args[1],
                                                   &const_ko, &const_hash);
    if (kkind == MJ_DKEY_UNSUPPORTED || kkind == MJ_DKEY_CONST_PTR) {
        return 0;
    }
    uint16_t tpl_base = 0;
    if (!special_try_alloc_tpl(m, next_slot, 3, &tpl_base)) {
        return 0;
    }
    int16_t dict_tpl = (int16_t)tpl_base;
    int16_t key_tpl = (int16_t)(tpl_base + 1u);
    int16_t val_tpl = (int16_t)(tpl_base + 2u);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)dict_tpl, args[0]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)key_tpl, args[1]);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)val_tpl, args[2]);

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_DictPut;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_DictPut);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)dict_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[1] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)key_tpl, _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[2] = _PyMethodJit_BeLoadTpl(&fbe, (uint16_t)val_tpl, _PyJIT_REP_WORD);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    for (int ci = 0; ci < 2; ci++) {
        fb_blk->u.cases.payload_slot[ci] = -1;
        fb_blk->u.cases.second_slot[ci] = -1;
    }

    MJDictProbeSpec spec = {
        .site = site,
        .op_kind = MJ_DICT_OP_STORE,
        .dict_slot = dict_tpl,
        .key_slot = key_tpl,
        .val_slot = val_tpl,
        .hit_bid = ok_bid,
        .hit_pslot = -1,
        .empty_bid = -1,
        .fallback_bid = fallback_bid,
        .phase = be->frame_phase,
        .use_tpl_slots = 1,
        .take_kv = 1,
        .allow_empty_insert = 1,
        .next_slot = next_slot,
    };
    return be_emit_dict_store_with_gc_guard(
        be, &spec, args[0], args[1], args[2], kkind, const_ko, const_hash);
}
#endif

/* Inline guard-predicates immediately consumed by _PyJIT_TPL_CHECK:
 * obj.DictSubscriptSlot, obj.DictAssignSlot, obj.ExactAnyDict,
 * obj.ExactAnySet, obj.ExactSequence, obj.ExactRangeIter,
 * call.CalleeBound, and call.CalleeBoundMethod. */
int
_PyMethodJit_TryInlineCheckPredicateAt(MJMethod *m, MJBlockEmit *be,
                                       uint16_t op, const _PyJitRef *args,
                                       int nargs, int32_t miss_bid)
{
    if (miss_bid < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    int supported =
        (nargs == 1 && (op == _PyJIT_OP_obj_DictSubscriptSlot ||
                        op == _PyJIT_OP_obj_DictAssignSlot ||
                        op == _PyJIT_OP_obj_ExactAnyDict ||
                        op == _PyJIT_OP_obj_ExactAnySet ||
                        op == _PyJIT_OP_obj_ExactSequence
#ifndef Py_GIL_DISABLED
                        || op == _PyJIT_OP_obj_ExactRangeIter
#endif
                        )) ||
        (nargs == 2 && (op == _PyJIT_OP_call_CalleeBound ||
                        op == _PyJIT_OP_call_CalleeBoundMethod));
    if (!supported) {
        return 0;
    }
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, miss_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (op == _PyJIT_OP_obj_DictSubscriptSlot ||
        op == _PyJIT_OP_obj_DictAssignSlot) {
        int is_sub = (op == _PyJIT_OP_obj_DictSubscriptSlot);
        int64_t slot_off = is_sub
            ? (int64_t)offsetof(PyMappingMethods, mp_subscript)
            : (int64_t)offsetof(PyMappingMethods, mp_ass_subscript);
        void *want_fn = is_sub
            ? (void *)_PyDict_Subscript
            : (void *)_PyDict_StoreSubscript;
        _PyJitRef am = _PyMethodJit_BeLoadFieldCached(
            be, tp, _PyJIT_FIELD_Type_as_mapping, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, am,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                         miss_bid) < 0) {
            return -1;
        }
        _PyJitRef slot_fn = _PyMethodJit_BeLoadAtOff(
            be, am, slot_off, _PyJIT_REP_PTR);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, slot_fn,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)want_fn),
                         miss_bid) < 0) {
            return -1;
        }
    }
    else if (op == _PyJIT_OP_call_CalleeBound ||
             op == _PyJIT_OP_call_CalleeBoundMethod) {
        int is_md = (op == _PyJIT_OP_call_CalleeBoundMethod);
        PyTypeObject *want_tp = is_md ? &PyMethodDescr_Type : &PyCFunction_Type;
        uint16_t ml_field = is_md
            ? _PyJIT_FIELD_MethodDescr_method
            : _PyJIT_FIELD_CFunction_ml;
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)want_tp),
                         miss_bid) < 0) {
            return -1;
        }
        _PyJitRef ml = _PyMethodJit_BeLoadFieldCached(
            be, obj, ml_field, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ml, args[1], miss_bid) < 0) {
            return -1;
        }
    }
    else if (op == _PyJIT_OP_obj_ExactRangeIter) {
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyRangeIter_Type),
                         miss_bid) < 0) {
            return -1;
        }
    }
    else if (op == _PyJIT_OP_obj_ExactSequence) {
        _PyJitRef eq0 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyUnicode_Type));
        _PyJitRef eq1 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyTuple_Type));
        _PyJitRef eq2 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)&PyList_Type));
        _PyJitRef ok01 = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, eq0, eq1);
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, ok01, eq2);
        if (_PyMethodJit_BeEmitGuard(be, ok, miss_bid) < 0) {
            return -1;
        }
    }
    else {
        PyTypeObject *t0 = (op == _PyJIT_OP_obj_ExactAnyDict)
            ? &PyDict_Type : &PySet_Type;
        PyTypeObject *t1 = (op == _PyJIT_OP_obj_ExactAnyDict)
            ? &PyFrozenDict_Type : &PyFrozenSet_Type;
        _PyJitRef eq0 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)t0));
        _PyJitRef eq1 = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, tp,
            _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)t1));
        _PyJitRef ok = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, eq0, eq1);
        if (_PyMethodJit_BeEmitGuard(be, ok, miss_bid) < 0) {
            return -1;
        }
    }
    return m->failed ? -1 : 1;
}

int
_PyMethodJit_TryInlineCheckPredicate(MJMethod *m, uint32_t w, MJBlockEmit *be,
                                     uint16_t op, const _PyJitRef *args,
                                     int nargs)
{
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    if (miss_bid < 0) {
        return -1;
    }
    return _PyMethodJit_TryInlineCheckPredicateAt(m, be, op, args, nargs, miss_bid);
}

static _PyJitRef
be_emit_ascii_singleton_from_code(MJBlockEmit *be, _PyJitRef ch)
{
    static_assert(Py_ARRAY_LENGTH(_Py_SINGLETON(strings).ascii) == 128,
                  "AsciiChar inline assumes 128 ASCII singletons");
    int64_t stride = (int64_t)sizeof(_Py_SINGLETON(strings).ascii[0]);
    _PyJitRef off = be_arith_i64(
        be, _PyJIT_OP_arith_Mul, ch,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, stride));
    uintptr_t base_tagged = _PyValue_Word(
        _PyValue_FromImmortalNonNumberBorrow(
            (PyObject *)&_Py_SINGLETON(strings).ascii[0]));
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Add, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, (int64_t)base_tagged), off);
}

static int
emit_inline_unicode_ascii_char(const MJInlineSite *site, MJBlockEmit *be,
                               const _PyJitRef *args, int16_t res_slot,
                               int32_t cont_bid)
{
    static_assert(sizeof(PyCompactUnicodeObject) == 48,
                  "UCS4 AsciiChar inline assumes 48-byte PyCompactUnicodeObject");
    static_assert(sizeof(Py_UCS4) == 4,
                  "UCS4 AsciiChar inline assumes 4-byte Py_UCS4");
    MJMethod *m = site->m;
    int str_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (str_slot < 0 || key_slot < 0) {
        return 0;
    }
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t ucs4_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fallback_bid < 0 || ucs4_bid < 0) {
        return -1;
    }
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fargs[2] = {
        site_load_slot(site, &fbe, str_slot),
        site_load_slot(site, &fbe, key_slot),
    };
    _PyJitRef fres = _PyMethodJit_BeEmitOp(
        &fbe, _PyJIT_OP_obj_UnicodeAsciiChar, _PyJIT_REP_WORD, 0, 0, fargs, 2);
    _PyMethodJit_BeStoreTpl(&fbe, (uint16_t)res_slot, fres);
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = cont_bid;

    /* Compact UCS4 fast path: guard kind == 4 && compact == 1 && !ascii,
     * load Py_UCS4 at sizeof(PyCompactUnicodeObject) + idx*4, and return
     * the immortal ASCII singleton when ch < 128. */
    MJBlockEmit ube;
    _PyMethodJit_BeInit(&ube, m, ucs4_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef us = site_load_slot(site, &ube, str_slot);
    _PyJitRef uk = site_load_slot(site, &ube, key_slot);
    _PyJitRef uso = _PyMethodJit_BeEmitUnary(
        &ube, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, us);
    if (be_guard_compact_ucs4(&ube, uso, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ulen = _PyMethodJit_BeLoadFieldCached(
        &ube, uso, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    _PyJitRef uidx_raw = _PyMethodJit_BeEmitUnary(
        &ube, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, uk);
    _PyJitRef uidx = _PyMethodJit_BeEmitBinop(
        &ube, _PyJIT_OP_arith_FoldFromEnd, _PyJIT_REP_SIZE, uidx_raw, ulen);
    _PyJitRef uch_ptr = be_ptr_at_indexed_off(
        &ube, uso, uidx, 2, (int64_t)sizeof(PyCompactUnicodeObject));
    _PyJitRef uch = _PyMethodJit_BeLoadU32At(&ube, uch_ptr, 0);
    if (be_guard_cmp(&ube, _PyJIT_OP_arith_Lt, uch,
                     _PyMethodJit_BeConst(&ube, _PyJIT_REP_I64, 128),
                     fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ures = be_emit_ascii_singleton_from_code(&ube, uch);
    _PyMethodJit_BeStoreTpl(&ube, (uint16_t)res_slot, ures);
    be_block(&ube)->term = MJ_TERM_JUMP;
    be_block(&ube)->succ[0] = cont_bid;

    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    if (be_guard_compact_ascii(be, so, ucs4_bid) < 0) {
        return -1;
    }
    _PyJitRef slen = _PyMethodJit_BeLoadFieldCached(
        be, so, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    _PyJitRef sidx_raw = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, args[1]);
    _PyJitRef sidx = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_FoldFromEnd, _PyJIT_REP_SIZE, sidx_raw, slen);
    _PyJitRef res = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AsciiCharAt, _PyJIT_REP_WORD, so, sidx);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)res_slot, res);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = cont_bid;
    return m->failed ? -1 : 1;
}

int
_PyMethodSpecial_ExtractConstCompactAscii(const MJBlockEmit *be, _PyJitRef ref,
                            PyObject **out_obj, Py_ssize_t *out_len,
                            uint8_t *out_ch0, Py_hash_t *out_hash)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (ref >= ir->nins || ir->ins[ref].op != _PyJIT_OP_trace_Const ||
        ir->ins[ref].rep != _PyJIT_REP_WORD) {
        return 0;
    }
    PyValueBorrow v = { (uintptr_t)ir->ins[ref].imm };
    if (!PyValue_IsObject(v)) {
        return 0;
    }
    PyObject *o = PyValue_AsKnownObjectBorrow(v);
    if (!PyUnicode_CheckExact(o) || !PyUnicode_IS_COMPACT_ASCII(o)) {
        return 0;
    }
    Py_ssize_t len = PyUnicode_GET_LENGTH(o);
    *out_obj = o;
    *out_len = len;
    *out_ch0 = len > 0 ? ((const uint8_t *)((const PyASCIIObject *)o + 1))[0] : 0;
    *out_hash = PyUnstable_Unicode_GET_CACHED_HASH(o);
    return 1;
}

static int
emit_bool_const_block(MJMethod *m, uint32_t w, MJFramePhase phase,
                      int32_t bid, int16_t res_slot, int val, int32_t cont_bid)
{
    MJBlockEmit b;
    _PyMethodJit_BeInit(&b, m, bid, w, phase, NULL);
    _PyMethodJit_BeStoreTpl(
        &b, (uint16_t)res_slot,
        _PyMethodJit_BeConst(&b, _PyJIT_REP_BOOL, val));
    be_block(&b)->term = MJ_TERM_JUMP;
    be_block(&b)->succ[0] = cont_bid;
    return m->failed ? -1 : 0;
}

static int
emit_inline_equal_strings(const MJInlineSite *site, MJBlockEmit *be,
                          const _PyJitRef *args, int is_eq,
                          int16_t res_slot, int32_t cont_bid)
{
    MJMethod *m = site->m;
    int x_slot = site_find_src_slot(site, 0);
    int y_slot = site_find_src_slot(site, 1);
    if (x_slot < 0 || y_slot < 0) {
        return 0;
    }
    int32_t eq_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t ne_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (eq_bid < 0 || ne_bid < 0 || fallback_bid < 0) {
        return -1;
    }
    if (emit_bool_const_block(m, site->py_word, be->frame_phase, eq_bid, res_slot,
                              is_eq ? 1 : 0, cont_bid) < 0 ||
        emit_bool_const_block(m, site->py_word, be->frame_phase, ne_bid, res_slot,
                              is_eq ? 0 : 1, cont_bid) < 0) {
        return -1;
    }

    /* Cold fallback: call _PyRop_EqualStrings for multi-char matching strings */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fargs[3] = {
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_I64,
                             is_eq ? ROP_RELATION_EQ : ROP_RELATION_NE),
        site_load_slot(site, &fbe, x_slot),
        site_load_slot(site, &fbe, y_slot),
    };
    _PyJitRef fres = _PyMethodJit_BeEmitOp(
        &fbe, _PyJIT_OP_obj_EqualStrings, _PyJIT_REP_BOOL, 0, 0, fargs, 3);
    _PyMethodJit_BeStoreTpl(&fbe, (uint16_t)res_slot, fres);
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = cont_bid;

    /* Fast specialized path when one side is a compile-time compact ASCII str */
    PyObject *co = NULL;
    Py_ssize_t clen = 0;
    uint8_t cch0 = 0;
    Py_hash_t chash = -1;
    _PyJitRef dyn_v = _PyJIT_NO_REF;
    if (_PyMethodSpecial_ExtractConstCompactAscii(be, args[2], &co, &clen, &cch0, &chash)) {
        dyn_v = args[1];
    }
    else if (_PyMethodSpecial_ExtractConstCompactAscii(be, args[1], &co, &clen, &cch0, &chash)) {
        dyn_v = args[2];
    }
    if (dyn_v != _PyJIT_NO_REF) {
        _PyJitRef s1 = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, dyn_v);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, s1,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)co),
                         eq_bid) < 0) {
            return -1;
        }
        _PyJitRef len1 = _PyMethodJit_BeLoadFieldCached(
            be, s1, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, len1,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)clen),
                         ne_bid) < 0) {
            return -1;
        }
        if (clen == 0) {
            be_block(be)->term = MJ_TERM_JUMP;
            be_block(be)->succ[0] = eq_bid;
            return m->failed ? -1 : 1;
        }
        if (be_guard_compact_ascii(be, s1, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef b1 = _PyMethodJit_BeLoadU8At(be, s1, (int64_t)sizeof(PyASCIIObject));
        _PyJitRef b_eq = be_cmp_bool(
            be, _PyJIT_OP_arith_Eq, b1,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)cch0));
        if (clen == 1) {
            be_block(be)->term = MJ_TERM_BRANCH;
            be_block(be)->u.branch.cond = b_eq;
            be_block(be)->succ[0] = eq_bid;
            be_block(be)->succ[1] = ne_bid;
            return m->failed ? -1 : 1;
        }
        if (_PyMethodJit_BeEmitGuard(be, b_eq, ne_bid) < 0) {
            return -1;
        }
        if (chash != -1) {
            _PyJitRef h1 = _PyMethodJit_BeLoadFieldCached(
                be, s1, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
            if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, h1,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1),
                             fallback_bid) < 0) {
                return -1;
            }
            if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, h1,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)chash),
                             ne_bid) < 0) {
                return -1;
            }
        }
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = fallback_bid;
        return m->failed ? -1 : 1;
    }

    /* Dynamic exact str vs exact str: identity -> length -> empty -> 1st byte
     * -> len==1 -> cached-hash mismatch -> cold _PyRop_EqualStrings. */
    _PyJitRef s1 = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[1]);
    _PyJitRef s2 = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[2]);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, s1, s2, eq_bid) < 0) {
        return -1;
    }
    _PyJitRef len1 = _PyMethodJit_BeLoadFieldCached(
        be, s1, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    _PyJitRef len2 = _PyMethodJit_BeLoadFieldCached(
        be, s2, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, len1, len2, ne_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, len1,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), eq_bid) < 0) {
        return -1;
    }
    if (be_guard_both_compact_ascii(be, s1, s2, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef b1 = _PyMethodJit_BeLoadU8At(be, s1, (int64_t)sizeof(PyASCIIObject));
    _PyJitRef b2 = _PyMethodJit_BeLoadU8At(be, s2, (int64_t)sizeof(PyASCIIObject));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, b1, b2, ne_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, len1,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1), eq_bid) < 0) {
        return -1;
    }
    _PyJitRef h1 = _PyMethodJit_BeLoadFieldCached(
        be, s1, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    _PyJitRef neg1 = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, h1, neg1, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef h2 = _PyMethodJit_BeLoadFieldCached(
        be, s2, _PyJIT_FIELD_Unicode_hash, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, h2, neg1, fallback_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, h1, h2, ne_bid) < 0) {
        return -1;
    }
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = fallback_bid;
    return m->failed ? -1 : 1;
}


/* ---- Unified dispatchers shared by expand.c and inline_vframe.c ---- */

/* Inline obj.AttrFrameClaimable(tstate, owner, const_name):
 * Fast-path non-object owners, types with _Py_TPATTR_NO_FRAME_TARGET (~95%),
 * and types with _Py_TPATTR_PROP_BLOOM whose bloom misses name's cached hash
 * (~4.5%), returning 0 without a C call.  Only possible property/__getattribute__
 * hits or uninitialized _tp_attr_flags fall back to _PyAttr_FrameClaimable. */
static int
emit_inline_attr_frame_claimable(const MJInlineSite *site, MJBlockEmit *be,
                                 const _PyJitRef *args, int16_t res_slot,
                                 int32_t cont_bid)
{
    MJMethod *m = site->m;
    int obj_slot = site_find_src_slot(site, 0);
    if (obj_slot < 0) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[2] >= ir->nins || ir->ins[args[2]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    PyObject *name = (PyObject *)(uintptr_t)ir->ins[args[2]].imm;
    if (name == NULL) {
        return 0;
    }

    int32_t false_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (false_bid < 0 || fallback_bid < 0) {
        return -1;
    }
    if (emit_bool_const_block(m, site->py_word, be->frame_phase, false_bid,
                              res_slot, 0, cont_bid) < 0) {
        return -1;
    }

    /* Cold fallback: call _PyAttr_FrameClaimable(tstate, owner, name). */
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef fargs[3] = {
        _PyMethodJit_BeThread(&fbe),
        site_load_slot(site, &fbe, obj_slot),
        _PyMethodJit_BeConst(&fbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)name),
    };
    _PyJitRef fres = _PyMethodJit_BeEmitOp(
        &fbe, _PyJIT_OP_obj_AttrFrameClaimable, _PyJIT_REP_BOOL, 0, 0, fargs, 3);
    _PyMethodJit_BeStoreTpl(&fbe, (uint16_t)res_slot, fres);
    be_block(&fbe)->term = MJ_TERM_JUMP;
    be_block(&fbe)->succ[0] = cont_bid;

    int32_t miss_no_ft_bid = fallback_bid;
    Py_hash_t name_hash = PyUnicode_CheckExact(name)
        ? PyUnstable_Unicode_GET_CACHED_HASH(name) : -1;
    if (name_hash != -1) {
        int32_t bloom_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (bloom_bid < 0) {
            return -1;
        }
        miss_no_ft_bid = bloom_bid;
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, bloom_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef bv = site_load_slot(site, &bbe, obj_slot);
        _PyJitRef bo = _PyMethodJit_BeEmitUnary(
            &bbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, bv);
        _PyJitRef btp = _PyMethodJit_BeLoadFieldCached(
            &bbe, bo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        _PyJitRef baflags = _PyMethodJit_BeLoadFieldCached(
            &bbe, btp, _PyJIT_FIELD_Type_attr_flags, _PyJIT_REP_I64, -1);
        _PyJitRef has_bloom = be_arith_i64(
            &bbe, _PyJIT_OP_arith_And, baflags,
            _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64, (int64_t)_Py_TPATTR_PROP_BLOOM));
        if (be_guard_cmp(&bbe, _PyJIT_OP_arith_Ne, has_bloom,
                         _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef bloom = _PyMethodJit_BeLoadFieldCached(
            &bbe, btp, _PyJIT_FIELD_Type_prop_bloom, _PyJIT_REP_I64, -1);
        _PyJitRef bit_hit = be_arith_i64(
            &bbe, _PyJIT_OP_arith_And, bloom,
            _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64,
                                 (int64_t)_PyType_PropBloomBit(name_hash)));
        if (be_guard_cmp(&bbe, _PyJIT_OP_arith_Eq, bit_hit,
                         _PyMethodJit_BeConst(&bbe, _PyJIT_REP_I64, 0),
                         fallback_bid) < 0) {
            return -1;
        }
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = false_bid;
    }

    /* Hot check: !IsObject(owner) or (_tp_attr_flags & NO_FRAME_TARGET) != 0 -> 0 */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[1]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, false_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[1]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef aflags = _PyMethodJit_BeLoadFieldCached(
        be, tp, _PyJIT_FIELD_Type_attr_flags, _PyJIT_REP_I64, -1);
    _PyJitRef no_ft = be_arith_i64(
        be, _PyJIT_OP_arith_And, aflags,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_TPATTR_NO_FRAME_TARGET));
    _PyJitRef is_no_ft = be_cmp_bool(
        be, _PyJIT_OP_arith_Ne, no_ft,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_no_ft;
    be_block(be)->succ[0] = false_bid;
    be_block(be)->succ[1] = miss_no_ft_bid;
    return m->failed ? -1 : 1;
}

int
_PyMethodJit_CanInlineSplitStrOp(const MJInlineSite *site,
                                 const MJBlockEmit *be, uint16_t op,
                                 const _PyJitRef *args, int nargs,
                                 uint8_t *out_res_rep)
{
    if (be_block((MJBlockEmit *)be)->nguards >= MJ_MAX_BLOCK_GUARDS - 16) {
        return 0;
    }
    if (op == _PyJIT_OP_obj_AttrFrameClaimable && nargs == 3) {
        const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
        if (args[2] < ir->nins && ir->ins[args[2]].op == _PyJIT_OP_trace_Const &&
            ir->ins[args[2]].imm != 0 && site_find_src_slot(site, 0) >= 0)
        {
            *out_res_rep = _PyJIT_REP_BOOL;
            return 1;
        }
        return 0;
    }
    if (!mj_has_compact_ascii_layout()) {
        return 0;
    }
    if (op == _PyJIT_OP_obj_UnicodeAsciiChar && nargs == 2) {
        if (site_find_src_slot(site, 0) < 0 || site_find_src_slot(site, 1) < 0) {
            return 0;
        }
        *out_res_rep = _PyJIT_REP_WORD;
        return 1;
    }
    if (op == _PyJIT_OP_obj_EqualStrings && nargs == 3) {
        const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
        if (args[0] >= ir->nins || ir->ins[args[0]].op != _PyJIT_OP_trace_Const) {
            return 0;
        }
        int64_t rel = ir->ins[args[0]].imm;
        if (rel != ROP_RELATION_EQ && rel != ROP_RELATION_NE) {
            return 0;
        }
        if (site_find_src_slot(site, 0) < 0 || site_find_src_slot(site, 1) < 0) {
            return 0;
        }
        *out_res_rep = _PyJIT_REP_BOOL;
        return 1;
    }
    return 0;
}

int
_PyMethodJit_EmitInlineSplitStrOp(const MJInlineSite *site, uint16_t *next_slot,
                                  MJBlockEmit *be, uint16_t op,
                                  const _PyJitRef *args, int nargs,
                                  int16_t res_slot, int32_t cont_bid)
{
    (void)next_slot;
    if (op == _PyJIT_OP_obj_AttrFrameClaimable && nargs == 3) {
        return emit_inline_attr_frame_claimable(site, be, args, res_slot, cont_bid);
    }
    if (op == _PyJIT_OP_obj_UnicodeAsciiChar && nargs == 2) {
        return emit_inline_unicode_ascii_char(site, be, args, res_slot, cont_bid);
    }
    if (op == _PyJIT_OP_obj_EqualStrings && nargs == 3) {
        const _PyJitIR *ir = be_block(be)->ir;
        int is_eq = (ir->ins[args[0]].imm == ROP_RELATION_EQ);
        return emit_inline_equal_strings(site, be, args, is_eq, res_slot, cont_bid);
    }
    return 0;
}


/* ---- ForIter.Generic inline fast-path lowering ---- */

#if !defined(Py_GIL_DISABLED)
typedef struct {
    MJMethod *m;
    uint32_t w;
    int is_cold;
    int recv_slot;
    int cur_slot;
    int16_t item_tpl;
    int16_t cur_tpl;
    int16_t obj_tpl;
    int16_t tp_tpl;
    int32_t pub_step_bid;
    int32_t pub_adv_bid;
    int32_t exhaust_bid;
    int32_t generic_bid;
    int32_t due_bid;
} MJForIterCtx;

static int
foriter_emit_indexed_fast(const MJForIterCtx *fc, int32_t bid)
{
    int32_t tup_bid = _PyMethodJit_NewBlock(fc->m, -1, fc->is_cold);
    if (tup_bid < 0) {
        return -1;
    }
    /* List virtual indexed pair: (PyListObject, TagIndex(i)) */
    MJBlockEmit lbe;
    _PyMethodJit_BeInit(&lbe, fc->m, bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ltp = _PyMethodJit_BeLoadTpl(&lbe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&lbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lobj = _PyMethodJit_BeLoadTpl(&lbe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef lcur = _PyMethodJit_BeLoadHome(&lbe, fc->cur_slot);
    _PyJitRef li = _PyMethodJit_BeEmitUnary(&lbe, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_SIZE, lcur);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(&lbe, lobj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&lbe, _PyJIT_OP_arith_LtU, li, lsz, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le = _PyMethodJit_BeLoadFieldIndexed(&lbe, lobj, li, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD);
    _PyJitRef lv = _PyMethodJit_BeDup(&lbe, le);
    _PyJitRef lj = be_arith_i64(&lbe, _PyJIT_OP_arith_Add, li, _PyMethodJit_BeConst(&lbe, _PyJIT_REP_I64, 1));
    _PyJitRef lnc = _PyMethodJit_BeEmitUnary(&lbe, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, lj);
    _PyMethodJit_BeStoreTpl(&lbe, (uint16_t)fc->item_tpl, lv);
    _PyMethodJit_BeStoreTpl(&lbe, (uint16_t)fc->cur_tpl, lnc);
    be_block(&lbe)->term = MJ_TERM_JUMP;
    be_block(&lbe)->succ[0] = fc->pub_step_bid;

    /* Tuple virtual indexed pair: (PyTupleObject, TagIndex(i)) */
    MJBlockEmit tbe;
    _PyMethodJit_BeInit(&tbe, fc->m, tup_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ttp = _PyMethodJit_BeLoadTpl(&tbe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&tbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type),
                     fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tobj = _PyMethodJit_BeLoadTpl(&tbe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef tcur = _PyMethodJit_BeLoadHome(&tbe, fc->cur_slot);
    _PyJitRef ti = _PyMethodJit_BeEmitUnary(&tbe, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_SIZE, tcur);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(&tbe, tobj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&tbe, _PyJIT_OP_arith_LtU, ti, tsz, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te = _PyMethodJit_BeLoadFieldIndexed(&tbe, tobj, ti, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
    _PyJitRef tv = _PyMethodJit_BeDup(&tbe, te);
    _PyJitRef tj = be_arith_i64(&tbe, _PyJIT_OP_arith_Add, ti, _PyMethodJit_BeConst(&tbe, _PyJIT_REP_I64, 1));
    _PyJitRef tnc = _PyMethodJit_BeEmitUnary(&tbe, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, tj);
    _PyMethodJit_BeStoreTpl(&tbe, (uint16_t)fc->item_tpl, tv);
    _PyMethodJit_BeStoreTpl(&tbe, (uint16_t)fc->cur_tpl, tnc);
    be_block(&tbe)->term = MJ_TERM_JUMP;
    be_block(&tbe)->succ[0] = fc->pub_step_bid;
    return fc->m->failed ? -1 : 0;
}

static int
foriter_emit_plain_fast(const MJForIterCtx *fc, int32_t bid)
{
    static_assert(sizeof(((_PyRangeIterObject *)0)->start) == 8 &&
                  sizeof(((_PyRangeIterObject *)0)->step) == 8 &&
                  sizeof(((_PyRangeIterObject *)0)->len) == 8,
                  "ForIter.Generic range_iterator fast path requires 64-bit long");
    int32_t rng_bid = _PyMethodJit_NewBlock(fc->m, -1, fc->is_cold);
    int32_t ti_bid = _PyMethodJit_NewBlock(fc->m, -1, fc->is_cold);
    if (rng_bid < 0 || ti_bid < 0) {
        return -1;
    }

    /* Check generator (enter via interpreter), then list_iterator inline. */
    MJBlockEmit libe;
    _PyMethodJit_BeInit(&libe, fc->m, bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef litp = _PyMethodJit_BeLoadTpl(&libe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_Ne, litp,
                     _PyMethodJit_BeConst(&libe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyGen_Type),
                     fc->due_bid) < 0) {
        return -1;
    }
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_Eq, litp,
                     _PyMethodJit_BeConst(&libe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyListIter_Type),
                     rng_bid) < 0) {
        return -1;
    }
    _PyJitRef liobj = _PyMethodJit_BeLoadTpl(&libe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef liseq = _PyMethodJit_BeLoadFieldCached(&libe, liobj, _PyJIT_FIELD_ListIter_seq, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_Ne, liseq,
                     _PyMethodJit_BeConst(&libe, _PyJIT_REP_PTR, 0), fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef liidx = _PyMethodJit_BeLoadFieldCached(&libe, liobj, _PyJIT_FIELD_ListIter_index, _PyJIT_REP_SIZE, -1);
    _PyJitRef lisz = _PyMethodJit_BeLoadFieldCached(&libe, liseq, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&libe, _PyJIT_OP_arith_LtU, liidx, lisz, fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef lie = _PyMethodJit_BeLoadFieldIndexed(&libe, liseq, liidx, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD);
    _PyJitRef liv = _PyMethodJit_BeDup(&libe, lie);
    _PyJitRef linext = be_arith_i64(&libe, _PyJIT_OP_arith_Add, liidx, _PyMethodJit_BeConst(&libe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeInitField(&libe, liobj, _PyJIT_FIELD_ListIter_index, -1, linext);
    _PyMethodJit_BeStoreTpl(&libe, (uint16_t)fc->item_tpl, liv);
    be_block(&libe)->term = MJ_TERM_JUMP;
    be_block(&libe)->succ[0] = fc->pub_adv_bid;

    /* range_iterator */
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, fc->m, rng_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef rtp = _PyMethodJit_BeLoadTpl(&rbe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&rbe, _PyJIT_OP_arith_Eq, rtp,
                     _PyMethodJit_BeConst(&rbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyRangeIter_Type),
                     ti_bid) < 0) {
        return -1;
    }
    _PyJitRef robj = _PyMethodJit_BeLoadTpl(&rbe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef rlen = _PyMethodJit_BeLoadFieldCached(&rbe, robj, _PyJIT_FIELD_RangeIter_len, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&rbe, _PyJIT_OP_arith_Lt, _PyMethodJit_BeConst(&rbe, _PyJIT_REP_I64, 0),
                     rlen, fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef rstart = _PyMethodJit_BeLoadFieldCached(&rbe, robj, _PyJIT_FIELD_RangeIter_start, _PyJIT_REP_I64, -1);
    if (be_guard_inline_i64(&rbe, rstart, fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef rstep = _PyMethodJit_BeLoadFieldCached(&rbe, robj, _PyJIT_FIELD_RangeIter_step, _PyJIT_REP_I64, -1);
    _PyJitRef rnext = be_arith_i64(&rbe, _PyJIT_OP_arith_Add, rstart, rstep);
    _PyJitRef rleft = be_arith_i64(&rbe, _PyJIT_OP_arith_Sub, rlen, _PyMethodJit_BeConst(&rbe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeInitField(&rbe, robj, _PyJIT_FIELD_RangeIter_start, -1, rnext);
    _PyMethodJit_BeInitField(&rbe, robj, _PyJIT_FIELD_RangeIter_len, -1, rleft);
    _PyJitRef rval = _PyMethodJit_BeEmitUnary(&rbe, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, rstart);
    _PyMethodJit_BeStoreTpl(&rbe, (uint16_t)fc->item_tpl, rval);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = fc->pub_adv_bid;

    /* tuple_iterator */
    MJBlockEmit tibe;
    _PyMethodJit_BeInit(&tibe, fc->m, ti_bid, fc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef titp = _PyMethodJit_BeLoadTpl(&tibe, (uint16_t)fc->tp_tpl, _PyJIT_REP_PTR);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_Eq, titp,
                     _PyMethodJit_BeConst(&tibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTupleIter_Type),
                     fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tiobj = _PyMethodJit_BeLoadTpl(&tibe, (uint16_t)fc->obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef tiseq = _PyMethodJit_BeLoadFieldCached(&tibe, tiobj, _PyJIT_FIELD_TupleIter_seq, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_Ne, tiseq,
                     _PyMethodJit_BeConst(&tibe, _PyJIT_REP_PTR, 0), fc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef tiidx = _PyMethodJit_BeLoadFieldCached(&tibe, tiobj, _PyJIT_FIELD_TupleIter_index, _PyJIT_REP_SIZE, -1);
    _PyJitRef tisz = _PyMethodJit_BeLoadFieldCached(&tibe, tiseq, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&tibe, _PyJIT_OP_arith_LtU, tiidx, tisz, fc->generic_bid) < 0) {
        return -1;
    }
    _PyJitRef tie = _PyMethodJit_BeLoadFieldIndexed(&tibe, tiseq, tiidx, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
    _PyJitRef tiv = _PyMethodJit_BeDup(&tibe, tie);
    _PyJitRef tinext = be_arith_i64(&tibe, _PyJIT_OP_arith_Add, tiidx, _PyMethodJit_BeConst(&tibe, _PyJIT_REP_I64, 1));
    be_store_field(&tibe, tiobj, _PyJIT_FIELD_TupleIter_index, -1, tinext);
    _PyMethodJit_BeStoreTpl(&tibe, (uint16_t)fc->item_tpl, tiv);
    be_block(&tibe)->term = MJ_TERM_JUMP;
    be_block(&tibe)->succ[0] = fc->pub_adv_bid;
    return fc->m->failed ? -1 : 0;
}
#endif

int
_PyMethodSpecial_ExpandForIterGeneric(MJMethod *m, uint32_t w,
                                      int32_t entry_bid, int32_t raw_miss_bid)
{
    _PyIRWord word = m->words[w];
    int dst_slot = (int)IR_A(word);
    int recv_slot = (int)IR_B(word);
    int cur_slot = recv_slot + 1;
    int done_w = _PyMethodJit_StaticTarget(m->words, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, (uint32_t)done_w);
    int32_t due_bid = (raw_miss_bid >= 0)
        ? raw_miss_bid : _PyMethodJit_GetInterpretBlock(m, w);
    if (next_bid < 0 || done_bid < 0 || due_bid < 0) {
        return -1;
    }
    int is_cold = m->blocks[entry_bid].is_cold;
    int32_t pub_step_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t pub_adv_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_ev_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t generic_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (pub_step_bid < 0 || pub_adv_bid < 0 || exhaust_bid < 0 ||
        exhaust_ev_bid < 0 || generic_bid < 0 || err_bid < 0) {
        return -1;
    }

    uint16_t next_slot = 0;
    uint16_t tpl_base = 0;
    if (!special_try_alloc_tpl(m, &next_slot, 4, &tpl_base)) {
        m->failed = 1;
        return -1;
    }
    int16_t item_tpl = (int16_t)tpl_base;
    int16_t cur_tpl = (int16_t)(tpl_base + 1u);
    int16_t obj_tpl = (int16_t)(tpl_base + 2u);
    int16_t tp_tpl = (int16_t)(tpl_base + 3u);

    /* Publish (item, next_cursor) -> next_bid */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, pub_step_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef iv = _PyMethodJit_BeLoadTpl(&be, (uint16_t)item_tpl, _PyJIT_REP_WORD);
    _PyJitRef nc = _PyMethodJit_BeLoadTpl(&be, (uint16_t)cur_tpl, _PyJIT_REP_WORD);
    _PyJitRef old = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, iv);
    _PyMethodJit_BeStoreHome(&be, cur_slot, nc);
    _PyMethodJit_BeClose(&be, old);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    /* Publish (item only, cursor stays vacant) -> next_bid */
    _PyMethodJit_BeInit(&be, m, pub_adv_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef aiv = _PyMethodJit_BeLoadTpl(&be, (uint16_t)item_tpl, _PyJIT_REP_WORD);
    _PyJitRef aold = _PyMethodJit_BeLoadHome(&be, dst_slot);
    _PyMethodJit_BeStoreHome(&be, dst_slot, aiv);
    _PyMethodJit_BeClose(&be, aold);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;

    /* Exhausted (inline fast path, completion value is immortal None) */
    _PyMethodJit_BeInit(&be, m, exhaust_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef zword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef er = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyMethodJit_BeStoreHome(&be, recv_slot, zword);
    _PyMethodJit_BeStoreHome(&be, cur_slot, zword);
    _PyMethodJit_BeClose(&be, er);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = done_bid;

    /* Exhausted (obj.GenericStep end(%ev)) */
    _PyMethodJit_BeInit(&be, m, exhaust_ev_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ezword = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef ev = _PyMethodJit_BeLoadTpl(&be, (uint16_t)item_tpl, _PyJIT_REP_WORD);
    _PyJitRef evr = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyMethodJit_BeStoreHome(&be, recv_slot, ezword);
    _PyMethodJit_BeStoreHome(&be, cur_slot, ezword);
    _PyMethodJit_BeClose(&be, evr);
    _PyMethodJit_BeClose(&be, ev);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = done_bid;

    /* Error path */
    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;

    /* C fallback: obj.GenericStep(tstate, frame, recv, cur, out_slot) */
    _PyMethodJit_BeInit(&be, m, generic_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef out_slot = _PyMethodJit_BeEmitOp(
        &be, _PyJIT_OP_trace_Slot, _PyJIT_REP_PTR, 0,
        (int64_t)sizeof(uint64_t), NULL, 0);
    MJBlock *gb = be_block(&be);
    gb->term = MJ_TERM_CASES;
    gb->u.cases.call_op = _PyJIT_OP_obj_GenericStep;
    gb->u.cases.call_nargs = 5;
    gb->u.cases.ncases = 3;
    gb->u.cases.drain_after = 1;
    gb->u.cases.call_out_slot = out_slot;
    gb->u.cases.call_args[0] = _PyMethodJit_BeThread(&be);
    gb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&be);
    gb->u.cases.call_args[2] = _PyMethodJit_BeLoadHome(&be, recv_slot);
    gb->u.cases.call_args[3] = _PyMethodJit_BeLoadHome(&be, cur_slot);
    gb->u.cases.call_args[4] = out_slot;
    gb->succ[0] = pub_step_bid;
    gb->succ[1] = exhaust_ev_bid;
    gb->succ[2] = err_bid;
    gb->u.cases.payload_slot[0] = item_tpl;
    gb->u.cases.second_slot[0] = cur_tpl;
    gb->u.cases.payload_slot[1] = item_tpl;
    gb->u.cases.second_slot[1] = -1;
    gb->u.cases.payload_slot[2] = -1;
    gb->u.cases.second_slot[2] = -1;

    /* Entry: tick feedback, load obj & tp once, dispatch indexed vs plain. */
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
#if !defined(Py_GIL_DISABLED)
    _PyFbHeader *fb = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (be_emit_fb_tick(&be, fb, due_bid) < 0) {
        return -1;
    }
    int32_t indexed_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t plain_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (indexed_bid < 0 || plain_bid < 0) {
        return -1;
    }
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, recv);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, generic_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, recv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(&be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyMethodJit_BeStoreTpl(&be, (uint16_t)obj_tpl, obj);
    _PyMethodJit_BeStoreTpl(&be, (uint16_t)tp_tpl, tp);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&be, cur_slot);
    _PyJitRef is_vacant = _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_CursorIsVacant, _PyJIT_REP_BOOL, cur);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_vacant;
    be_block(&be)->succ[0] = plain_bid;
    be_block(&be)->succ[1] = indexed_bid;

    MJForIterCtx fc = {
        .m = m, .w = w, .is_cold = is_cold,
        .recv_slot = recv_slot, .cur_slot = cur_slot,
        .item_tpl = item_tpl, .cur_tpl = cur_tpl,
        .obj_tpl = obj_tpl, .tp_tpl = tp_tpl,
        .pub_step_bid = pub_step_bid, .pub_adv_bid = pub_adv_bid,
        .exhaust_bid = exhaust_bid, .generic_bid = generic_bid,
        .due_bid = due_bid,
    };
    if (foriter_emit_indexed_fast(&fc, indexed_bid) < 0 ||
        foriter_emit_plain_fast(&fc, plain_bid) < 0) {
        return -1;
    }
#else
    be_block(&be)->term = MJ_TERM_EXIT_INTERPRET;
    be_block(&be)->u.exit.word = w;
#endif
    return m->failed ? -1 : 0;
}

/* Specialized ForIter.Range lowering:
 * Emits the exact inline int51 fast path with `IntOutsideInline` exiting
 * directly to `exit_interpret(w)` (restartable before mutating RangeIter or
 * dst_slot) instead of an inline cold BoxI64 rejoin into the hot loop body.
 * Keeping the boxed >51-bit path out of the loop CFG allows dom_opt +
 * ElideRcPost to prove dst_slot is always_uncounted / always_int across the
 * loop, eliminating the per-iteration dynamic own.Close(old_dst) and redundant
 * BothInlineInt(i) guards in loop bodies.
 * Returns 1 if handled, 0 to fall back to generic template, -1 on error. */
int
_PyMethodSpecial_ExpandForIterRange(MJMethod *m, uint32_t w, int32_t entry_bid)
{
#if SIZEOF_VOID_P > 4
    static_assert(sizeof(((_PyRangeIterObject *)0)->start) == 8 &&
                  sizeof(((_PyRangeIterObject *)0)->step) == 8 &&
                  sizeof(((_PyRangeIterObject *)0)->len) == 8,
                  "ForIter.Range lowering requires 64-bit long");
    _PyIRWord word = m->words[w];
    int dst_slot = (int)IR_A(word);
    int recv_slot = (int)IR_B(word);
    int cur_slot = recv_slot + 1;
    if (dst_slot == recv_slot || dst_slot == cur_slot) {
        return 0;
    }
    int done_w = _PyMethodJit_StaticTarget(m->words, w);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, w + 1);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, (uint32_t)done_w);
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t interp_bid = _PyMethodJit_GetInterpretBlock(m, w);
    if (next_bid < 0 || done_bid < 0 || miss_bid < 0 || interp_bid < 0) {
        return -1;
    }
    int is_cold = m->blocks[entry_bid].is_cold;
    int32_t step_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    int32_t exhaust_bid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (step_bid < 0 || exhaust_bid < 0) {
        return -1;
    }
    uint16_t next_slot = 0;
    uint16_t tpl_base = 0;
    if (!special_try_alloc_tpl(m, &next_slot, 2, &tpl_base)) {
        m->failed = 1;
        return -1;
    }
    uint16_t obj_tpl = tpl_base;
    uint16_t len_tpl = (uint16_t)(tpl_base + 1u);

    /* Entry: check exact range_iterator and len > 0. */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef recv = _PyMethodJit_BeLoadHome(&be, recv_slot);
    if (_PyMethodJit_BeEmitGuard(
            &be,
            _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_IsObject,
                                     _PyJIT_REP_BOOL, recv),
            miss_bid) < 0)
    {
        return -1;
    }
    _PyJitRef robj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, recv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, robj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyRangeIter_Type),
                     miss_bid) < 0)
    {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&be, obj_tpl, robj);
    _PyJitRef rlen = _PyMethodJit_BeLoadFieldCached(
        &be, robj, _PyJIT_FIELD_RangeIter_len, _PyJIT_REP_I64, -1);
    _PyMethodJit_BeStoreTpl(&be, len_tpl, rlen);
    _PyJitRef more = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0), rlen);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = more;
    be_block(&be)->succ[0] = step_bid;
    be_block(&be)->succ[1] = exhaust_bid;

    /* Step: guard int51 (restartable -> interp_bid before mutating RangeIter),
     * advance start/len, and publish inline int to dst_slot. */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, step_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sobj = _PyMethodJit_BeLoadTpl(&sbe, obj_tpl, _PyJIT_REP_PTR);
    _PyJitRef rstart = _PyMethodJit_BeLoadFieldCached(
        &sbe, sobj, _PyJIT_FIELD_RangeIter_start, _PyJIT_REP_I64, -1);
    if (be_guard_inline_i64(&sbe, rstart, interp_bid) < 0) {
        return -1;
    }
    _PyJitRef rstep = _PyMethodJit_BeLoadFieldCached(
        &sbe, sobj, _PyJIT_FIELD_RangeIter_step, _PyJIT_REP_I64, -1);
    _PyJitRef rnext = be_arith_i64(&sbe, _PyJIT_OP_arith_Add, rstart, rstep);
    _PyMethodJit_BeInitField(&sbe, sobj, _PyJIT_FIELD_RangeIter_start, -1, rnext);
    _PyJitRef slen = _PyMethodJit_BeLoadTpl(&sbe, len_tpl, _PyJIT_REP_I64);
    _PyJitRef rleft = be_arith_i64(&sbe, _PyJIT_OP_arith_Sub, slen,
                                   _PyMethodJit_BeConst(&sbe, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeInitField(&sbe, sobj, _PyJIT_FIELD_RangeIter_len, -1, rleft);
    _PyJitRef rval = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, rstart);
    _PyJitRef old_dst = _PyMethodJit_BeLoadHome(&sbe, dst_slot);
    _PyMethodJit_BeStoreHome(&sbe, dst_slot, rval);
    _PyMethodJit_BeClose(&sbe, old_dst);
    be_block(&sbe)->term = MJ_TERM_JUMP;
    be_block(&sbe)->succ[0] = next_bid;

    /* Exhausted: retire spent iterator pair -> done_bid. */
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, exhaust_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef zword = _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD, 0);
    _PyJitRef er = _PyMethodJit_BeLoadHome(&ebe, recv_slot);
    _PyMethodJit_BeStoreHome(&ebe, recv_slot, zword);
    _PyJitRef ec = _PyMethodJit_BeLoadHome(&ebe, cur_slot);
    _PyMethodJit_BeStoreHome(&ebe, cur_slot, zword);
    _PyMethodJit_BeClose(&ebe, er);
    _PyMethodJit_BeClose(&ebe, ec);
    be_block(&ebe)->term = MJ_TERM_JUMP;
    be_block(&ebe)->succ[0] = done_bid;
    return m->failed ? -1 : 1;
#else
    (void)m;
    (void)w;
    (void)entry_bid;
    return 0;
#endif
}

/* ---- Unboxed ForIter.DictItems + Unpack(2) and ForIter.Slot DictKeys/Values ---- */

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
typedef struct {
    uint32_t w;
    uint32_t w1;
    int dst_slot;
    int iter_slot;
    int dst0;
    int dst1;
    int32_t after_bid;
    int32_t slow_bid;
    int32_t exhaust_null_bid;
    int32_t exhaust_d_bid;
    int32_t end_bid;
    int16_t end_pslot;
    MJFramePhase phase;
} MJDictItemsUnpackSpec;

static int
match_dict_items_unpack2(MJMethod *m, uint32_t w,
                         MJDictItemsUnpackSpec *sp)
{
    if (PyDictIterItem_Type.tp_basicsize != (Py_ssize_t)sizeof(_PyDictIterObject) ||
        w >= m->nwords || !m->winfo[w].is_head ||
        m->winfo[w].handler != ROP_HANDLER_ForIter_DictItemIter ||
        m->winfo[w].entry_block < 0 ||
        !m->blocks[m->winfo[w].entry_block].has_body_gate)
    {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    uint32_t w1 = w + wlen;
    if (w1 >= m->nwords || !m->winfo[w1].is_head || !m->winfo[w1].lowered ||
        m->winfo[w1].ebb_head != w1 || m->winfo[w1].is_exc_handler ||
        m->winfo[w1].entry_block < 0)
    {
        return 0;
    }
    for (uint32_t u = 0; u < m->nwords; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (_PyMethodJit_StaticTarget(m->words, u) == (int)w1) {
            return 0;
        }
        u += ulen ? ulen : 1;
    }
    uint16_t h1 = m->winfo[w1].handler;
    if (h1 != ROP_HANDLER_Unpack_Tuple && h1 != ROP_HANDLER_Unpack_Generic) {
        return 0;
    }
    _PyIRWord uw = m->words[w1];
    int dst_slot = (int)IR_A(m->words[w]);
    int iter_slot = (int)IR_B(m->words[w]);
    if (IR_A(uw) != 2 || (int)IR_B(uw) != dst_slot || (uw & IR_F_LOCAL_B) != 0) {
        return 0;
    }
    uint32_t w1len = (uint32_t)_PyIR_WordLength(uw);
    if (w1 + w1len >= m->nwords) {
        return 0;
    }
    int32_t after_bid = _PyMethodJit_TargetWordBlock(m, w1 + w1len);
    if (after_bid < 0) {
        return 0;
    }
    sp->w = w;
    sp->w1 = w1;
    sp->dst_slot = dst_slot;
    sp->iter_slot = iter_slot;
    sp->dst0 = _PyIR_SpanElement(&m->words[w1], h1, 0);
    sp->dst1 = _PyIR_SpanElement(&m->words[w1], h1, 1);
    sp->after_bid = after_bid;
    return 1;
}

static _PyJitRef
be_tag_nonnum_obj_value(MJBlockEmit *be, _PyJitRef obj_word)
{
    static_assert(_Py_IMMORTAL_FLAGS == 1,
                  "dict_items immortal tag expects _Py_IMMORTAL_FLAGS == 1");
    static_assert(_Py_IMMORTAL_MINIMUM_REFCNT == (1ULL << 31),
                  "dict_items immortal tag expects bit 31 in ob_refcnt");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
                  "dict_items immortal tag expects 32-bit ob_refcnt");
    _PyJitRef obj_ptr = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_word);
    _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
        be, obj_ptr, (int64_t)offsetof(PyObject, ob_refcnt));
    _PyJitRef imm = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, rc32,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 31));
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_WORD, obj_word, imm);
}

static _PyJitRef
be_dict_entries_base(MJBlockEmit *be, _PyJitRef dk)
{
    _PyJitRef log2_ib = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_index_bytes, _PyJIT_REP_I64, -1);
    _PyJitRef idx_bytes = be_arith_i64(
        be, _PyJIT_OP_arith_Shl,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1), log2_ib);
    _PyJitRef ent_off = be_arith_i64(
        be, _PyJIT_OP_arith_Add, idx_bytes,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                             (int64_t)offsetof(PyDictKeysObject, dk_indices)));
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, dk, ent_off);
}

static void
emit_dict_items_commit_kv(MJBlockEmit *be, const MJDictItemsUnpackSpec *sp,
                          _PyJitRef it_obj, _PyJitRef i_ref, _PyJitRef len_ref,
                          _PyJitRef key_val, _PyJitRef val_val)
{
    _PyJitRef next_i = be_arith_i64(
        be, _PyJIT_OP_arith_Add, i_ref,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyJitRef next_len = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, len_ref,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_pos, -1, next_i);
    be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_len, -1, next_len);

    _PyJitRef k_dup = _PyMethodJit_BeDup(be, key_val);
    _PyJitRef v_dup = _PyMethodJit_BeDup(be, val_val);

    _PyJitRef old_item = _PyMethodJit_BeLoadHome(be, sp->dst_slot);
    _PyMethodJit_BeStoreHome(be, sp->dst_slot,
                             _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0));
    be->py_word = sp->w1;
    _PyMethodJit_BeClose(be, old_item);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(be, sp->dst0);
    _PyMethodJit_BeStoreHome(be, sp->dst0, k_dup);
    _PyMethodJit_BeClose(be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(be, sp->dst1);
    _PyMethodJit_BeStoreHome(be, sp->dst1, v_dup);
    _PyMethodJit_BeClose(be, old1);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = sp->after_bid;
}

static int
emit_dict_iter_exhaust_blocks(MJMethod *m, uint32_t w, int iter_slot,
                              MJFramePhase phase, int32_t exhaust_null_bid,
                              int32_t exhaust_d_bid, int32_t slow_bid,
                              int32_t end_bid, int16_t end_pslot)
{
    /* Exhausted with di_dict == NULL */
    MJBlockEmit nbe;
    _PyMethodJit_BeInit(&nbe, m, exhaust_null_bid, w, phase, NULL);
    _PyMethodJit_BeStoreTpl(&nbe, (uint16_t)end_pslot,
                            _PyMethodJit_BeConst(&nbe, _PyJIT_REP_WORD,
                                                 (int64_t)_PyValue_Word(PyValue_None)));
    be_block(&nbe)->term = MJ_TERM_JUMP;
    be_block(&nbe)->succ[0] = end_bid;

    /* Exhausted with di_pos >= dk_nentries (guard di_pos >= 0, clear di_dict, close d) */
    MJBlockEmit ebe;
    _PyMethodJit_BeInit(&ebe, m, exhaust_d_bid, w, phase, NULL);
    _PyJitRef it = _PyMethodJit_BeEmitUnary(
        &ebe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&ebe, iter_slot));
    _PyJitRef pos = _PyMethodJit_BeLoadFieldCached(
        &ebe, it, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&ebe, _PyJIT_OP_arith_Le,
                     _PyMethodJit_BeConst(&ebe, _PyJIT_REP_I64, 0), pos,
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef d_ptr = _PyMethodJit_BeLoadFieldCached(
        &ebe, it, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    be_store_field(&ebe, it, _PyJIT_FIELD_DictIter_dict, -1,
                   _PyMethodJit_BeConst(&ebe, _PyJIT_REP_PTR, 0));
    _PyJitRef d_val = _PyMethodJit_BeEmitUnary(
        &ebe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, d_ptr);
    _PyMethodJit_BeClose(&ebe, d_val);
    _PyMethodJit_BeStoreTpl(&ebe, (uint16_t)end_pslot,
                            _PyMethodJit_BeConst(&ebe, _PyJIT_REP_WORD,
                                                 (int64_t)_PyValue_Word(PyValue_None)));
    be_block(&ebe)->term = MJ_TERM_JUMP;
    be_block(&ebe)->succ[0] = end_bid;
    return m->failed ? -1 : 0;
}

static int
emit_dict_items_cold_blocks(MJMethod *m, const MJDictItemsUnpackSpec *sp,
                            int32_t item_bid, int16_t item_pslot,
                            int32_t err_bid)
{
    /* Slow fallback: call _PyRop_DictItemsStep -> ^Item / ^Exhausted / ^Failed */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, sp->slow_bid, sp->w, sp->phase, NULL);
    MJBlock *sb = &m->blocks[sp->slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_DictItemsStep;
    sb->u.cases.call_nargs = 1;
    sb->u.cases.ncases = 3;
    sb->u.cases.drain_after = (uint8_t)_PyMethodPlan_NeedsDrainAfter(_PyJIT_OP_obj_DictItemsStep);
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeLoadHome(&sbe, sp->iter_slot);
    sb->succ[0] = item_bid;
    sb->succ[1] = sp->end_bid;
    sb->succ[2] = err_bid;
    sb->u.cases.payload_slot[0] = item_pslot;
    sb->u.cases.payload_slot[1] = sp->end_pslot;
    sb->u.cases.payload_slot[2] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;
    sb->u.cases.second_slot[2] = -1;

    return emit_dict_iter_exhaust_blocks(
        m, sp->w, sp->iter_slot, sp->phase,
        sp->exhaust_null_bid, sp->exhaust_d_bid, sp->slow_bid,
        sp->end_bid, sp->end_pslot);
}

static int
emit_dict_items_general_block(MJMethod *m, const MJDictItemsUnpackSpec *sp,
                              int32_t gen_bid)
{
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "dict_items general fast path assumes 24-byte PyDictKeyEntry");
    MJBlockEmit gbe;
    _PyMethodJit_BeInit(&gbe, m, gen_bid, sp->w, sp->phase, NULL);
    _PyJitRef it_obj = _PyMethodJit_BeEmitUnary(
        &gbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&gbe, sp->iter_slot));
    _PyJitRef d = _PyMethodJit_BeLoadFieldCached(
        &gbe, it_obj, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    _PyJitRef dk = _PyMethodJit_BeLoadFieldCached(
        &gbe, d, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef i = _PyMethodJit_BeLoadFieldCached(
        &gbe, it_obj, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    _PyJitRef entries = be_dict_entries_base(&gbe, dk);
    _PyJitRef eoff = be_arith_i64(
        &gbe, _PyJIT_OP_arith_Mul, i,
        _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
    _PyJitRef ep = _PyMethodJit_BeEmitBinop(
        &gbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, entries, eoff);
    _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
        &gbe, ep, _PyJIT_FIELD_DictKeyEntry_value, _PyJIT_REP_WORD, -1);
    if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_WORD, 0),
                     sp->slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
        &gbe, it_obj, _PyJIT_FIELD_DictIter_len, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, len,
                     _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 0),
                     sp->slow_bid) < 0) {
        return -1;
    }
    _PyJitRef key_val = _PyMethodJit_BeLoadFieldCached(
        &gbe, ep, _PyJIT_FIELD_DictKeyEntry_key, _PyJIT_REP_WORD, -1);
    emit_dict_items_commit_kv(&gbe, sp, it_obj, i, len, key_val, val);
    return m->failed ? -1 : 0;
}

typedef struct {
    _PyJitRef pos;
    _PyJitRef entry;
    _PyJitRef val;
    _PyJitRef len;
} MJDictUnicodeProbe;

/* Guard and probe the next combined-Unicode entry of a _PyDictIterObject:
 * verifies non-exhausted dict, unchanged ma_used, combined table (ma_values ==
 * NULL), pos < dk_nentries, Unicode keys table (general tables branch to
 * gen_bid), non-empty slot value, and non-zero remaining length. */
static int
be_probe_dict_iter_unicode(MJBlockEmit *be, _PyJitRef it_obj,
                           int32_t exhaust_null_bid, int32_t exhaust_d_bid,
                           int32_t gen_bid, int32_t slow_bid,
                           MJDictUnicodeProbe *out)
{
    _PyJitRef d = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, d,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     exhaust_null_bid) < 0) {
        return -1;
    }
    _PyJitRef di_used = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_used, _PyJIT_REP_I64, -1);
    _PyJitRef ma_used = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_used, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, di_used, ma_used, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef dk = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef n = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_nentries, _PyJIT_REP_I64, -1);
    _PyJitRef i = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i, n, exhaust_d_bid) < 0) {
        return -1;
    }
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)DICT_KEYS_GENERAL),
                     gen_bid) < 0) {
        return -1;
    }
    _PyJitRef entries = be_dict_entries_base(be, dk);
    _PyJitRef ep = be_ptr_at_indexed_off(be, entries, i, 4, 0);
    _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
        be, ep, _PyJIT_FIELD_UnicodeEntry_value, _PyJIT_REP_WORD, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_len, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, len,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), slow_bid) < 0) {
        return -1;
    }
    out->pos = i;
    out->entry = ep;
    out->val = val;
    out->len = len;
    return 0;
}

/* Guard and probe the next combined-General entry of a _PyDictIterObject:
 * verifies non-exhausted dict, unchanged ma_used, combined table (ma_values ==
 * NULL), pos < dk_nentries, General keys table (Unicode tables branch to
 * non_gen_bid), non-empty slot value, and non-zero remaining length. */
static int
be_probe_dict_iter_general(MJBlockEmit *be, _PyJitRef it_obj,
                           int32_t exhaust_null_bid, int32_t exhaust_d_bid,
                           int32_t non_gen_bid, int32_t slow_bid,
                           MJDictUnicodeProbe *out)
{
    _PyJitRef d = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, d,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     exhaust_null_bid) < 0) {
        return -1;
    }
    _PyJitRef di_used = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_used, _PyJIT_REP_I64, -1);
    _PyJitRef ma_used = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_used, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, di_used, ma_used, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef ma_values = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_values, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ma_values,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef dk = _PyMethodJit_BeLoadFieldCached(
        be, d, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
    _PyJitRef n = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_nentries, _PyJIT_REP_I64, -1);
    _PyJitRef i = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, i, n, exhaust_d_bid) < 0) {
        return -1;
    }
    _PyJitRef dk_kind = _PyMethodJit_BeLoadFieldCached(
        be, dk, _PyJIT_FIELD_DictKeys_kind, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, dk_kind,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)DICT_KEYS_GENERAL),
                     non_gen_bid) < 0) {
        return -1;
    }
    _PyJitRef entries = be_dict_entries_base(be, dk);
    _PyJitRef eoff = be_arith_i64(
        be, _PyJIT_OP_arith_Mul, i,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
    _PyJitRef ep = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, entries, eoff);
    _PyJitRef val = _PyMethodJit_BeLoadFieldCached(
        be, ep, _PyJIT_FIELD_DictKeyEntry_value, _PyJIT_REP_WORD, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, val,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0), slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_DictIter_len, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, len,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0), slow_bid) < 0) {
        return -1;
    }
    out->pos = i;
    out->entry = ep;
    out->val = val;
    out->len = len;
    return 0;
}

static int
try_inline_dict_items_step(const MJInlineSite *site, MJBlockEmit *be,
                           const _PyJitRef *args, const _PyFbHeader *fh,
                           int32_t item_bid, int16_t item_pslot,
                           int32_t end_bid, int16_t end_pslot,
                           int32_t err_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "dict_items unicode fast path assumes 16-byte PyDictUnicodeEntry");
    MJMethod *m = site->m;
    if (site->ic != NULL || m->tier == MJ_TIER_BASELINE ||
        be_block(be)->is_cold || item_pslot < 0 || end_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 10)
    {
        return 0;
    }
    MJDictItemsUnpackSpec sp = {0};
    if (!match_dict_items_unpack2(m, site->py_word, &sp)) {
        return 0;
    }
    if (be->bid != m->winfo[sp.w].entry_block) {
        return 0;
    }
    MJContainerShape sh = mj_read_container_shape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_ITER);
    MJContainerPlan plan = mj_plan_container_op(&sh, MJ_DKEY_DYNAMIC);
    if (plan.dk_layout == MJ_CDICT_DK_SPLIT) {
        return 0;
    }
    int emit_gen_sib = (plan.dk_layout == MJ_CDICT_DK_ANY);
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_null_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_d_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t gen_bid = slow_bid;
    if (emit_gen_sib) {
        gen_bid = _PyMethodJit_NewBlock(m, -1, 1);
    }
    if (slow_bid < 0 || exhaust_null_bid < 0 || exhaust_d_bid < 0 || gen_bid < 0) {
        return -1;
    }
    sp.slow_bid = slow_bid;
    sp.exhaust_null_bid = exhaust_null_bid;
    sp.exhaust_d_bid = exhaust_d_bid;
    sp.end_bid = end_bid;
    sp.end_pslot = end_pslot;
    sp.phase = be->frame_phase;

    /* Hoist w1's body gate onto w so any respecialization/monitoring of
     * Unpack diverts before ForIter.DictItems runs. */
    int32_t w1_bid = m->winfo[sp.w1].entry_block;
    _PyMethodJit_HoistBodyGate(m, (uint32_t)w1_bid, m->winfo[sp.w].entry_block);
    m->blocks[w1_bid].no_ext_entry = 1;

    if (emit_dict_items_cold_blocks(m, &sp, item_bid, item_pslot, err_bid) < 0) {
        return -1;
    }
    if (emit_gen_sib && emit_dict_items_general_block(m, &sp, gen_bid) < 0) {
        return -1;
    }

    _PyJitRef it_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    MJDictUnicodeProbe probe;
    if (plan.dk_layout == MJ_CDICT_DK_GENERAL) {
        if (be_probe_dict_iter_general(be, it_obj, exhaust_null_bid,
                                       exhaust_d_bid, slow_bid, slow_bid,
                                       &probe) < 0)
        {
            return -1;
        }
        _PyJitRef key_val = _PyMethodJit_BeLoadFieldCached(
            be, probe.entry, _PyJIT_FIELD_DictKeyEntry_key, _PyJIT_REP_WORD, -1);
        emit_dict_items_commit_kv(be, &sp, it_obj, probe.pos, probe.len,
                                  key_val, probe.val);
        return m->failed ? -1 : 1;
    }

    /* Hot combined-Unicode fast path directly in `be` (0 tpl spills!) */
    if (be_probe_dict_iter_unicode(be, it_obj, exhaust_null_bid, exhaust_d_bid,
                                   gen_bid, slow_bid, &probe) < 0)
    {
        return -1;
    }
    _PyJitRef key_word = _PyMethodJit_BeLoadAtOff(
        be, probe.entry, _PyJit_Fields[_PyJIT_FIELD_UnicodeEntry_key].offset,
        _PyJIT_REP_WORD);
    _PyJitRef key_val = be_tag_nonnum_obj_value(be, key_word);
    emit_dict_items_commit_kv(be, &sp, it_obj, probe.pos, probe.len,
                              key_val, probe.val);
    return m->failed ? -1 : 1;
}

/* Inline combined-Unicode or General dict iteration for ForIter.Slot when
 * the iterator is PyDictIterKey_Type (for k in d / d.keys()) or
 * PyDictIterValue_Type (for v in d.values()). */
static int
try_inline_dict_slot_step(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
                          const _PyFbHeader *fh,
                          int32_t item_bid, int16_t item_pslot,
                          int32_t end_bid, int16_t end_pslot,
                          int32_t err_bid)
{
    static_assert(sizeof(PyDictUnicodeEntry) == 16,
                  "dict_slot unicode fast path assumes 16-byte PyDictUnicodeEntry");
    static_assert(sizeof(PyDictKeyEntry) == 24,
                  "dict_slot general fast path assumes 24-byte PyDictKeyEntry");
    MJMethod *m = site->m;
    if (site->ic != NULL || m->tier == MJ_TIER_BASELINE ||
        be_block(be)->is_cold || site->handler != ROP_HANDLER_ForIter_Slot ||
        item_pslot < 0 || end_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 12 ||
        PyDictIterKey_Type.tp_basicsize != (Py_ssize_t)sizeof(_PyDictIterObject) ||
        PyDictIterValue_Type.tp_basicsize != (Py_ssize_t)sizeof(_PyDictIterObject))
    {
        return 0;
    }
    MJContainerShape sh = mj_read_container_shape(
        site, fh, be_block(be)->is_cold, MJ_COP_DICT_ITER);
    MJContainerPlan plan = mj_plan_container_op(&sh, MJ_DKEY_DYNAMIC);
    if (plan.dk_layout == MJ_CDICT_DK_SPLIT) {
        return 0;
    }
    uint32_t w = site->py_word;
    int iter_slot = (int)IR_B(m->words[site->word_idx]);
    MJFramePhase phase = be->frame_phase;

    uint16_t val_tpl_u16 = 0;
    if (!special_try_alloc_tpl(m, next_slot, 1, &val_tpl_u16)) {
        return 0;
    }
    int16_t val_tpl = (int16_t)val_tpl_u16;
    int emit_gen_sib = (plan.dk_layout == MJ_CDICT_DK_ANY);
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_null_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t exhaust_d_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t gen_bid = slow_bid;
    if (emit_gen_sib) {
        gen_bid = _PyMethodJit_NewBlock(m, -1, 1);
    }
    int32_t val_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (slow_bid < 0 || exhaust_null_bid < 0 || exhaust_d_bid < 0 ||
        gen_bid < 0 || val_bid < 0)
    {
        return -1;
    }

    /* Cold fallback: call _PyRop_SlotStep(thread, frame, iter) */
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, w, phase, NULL);
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_SlotStep;
    sb->u.cases.call_nargs = 3;
    sb->u.cases.ncases = 3;
    sb->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_SlotStep);
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeThread(&sbe);
    sb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&sbe);
    sb->u.cases.call_args[2] = _PyMethodJit_BeLoadHome(&sbe, iter_slot);
    sb->succ[0] = item_bid;
    sb->succ[1] = end_bid;
    sb->succ[2] = err_bid;
    sb->u.cases.payload_slot[0] = item_pslot;
    sb->u.cases.payload_slot[1] = end_pslot;
    sb->u.cases.payload_slot[2] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;
    sb->u.cases.second_slot[2] = -1;

    if (emit_dict_iter_exhaust_blocks(m, w, iter_slot, phase,
                                      exhaust_null_bid, exhaust_d_bid, slow_bid,
                                      end_bid, end_pslot) < 0)
    {
        return -1;
    }

    /* Publish dict value (shared by Unicode & General tables) */
    MJBlockEmit vbe;
    _PyMethodJit_BeInit(&vbe, m, val_bid, w, phase, NULL);
    _PyJitRef v_val = _PyMethodJit_BeLoadTpl(&vbe, (uint16_t)val_tpl, _PyJIT_REP_WORD);
    _PyJitRef v_dup = _PyMethodJit_BeDup(&vbe, v_val);
    _PyMethodJit_BeStoreTpl(&vbe, (uint16_t)item_pslot, v_dup);
    be_block(&vbe)->term = MJ_TERM_JUMP;
    be_block(&vbe)->succ[0] = item_bid;

    if (emit_gen_sib) {
        /* General-keys cold sibling (polymorphic/unobserved tables only) */
        MJBlockEmit gbe;
        _PyMethodJit_BeInit(&gbe, m, gen_bid, w, phase, NULL);
        _PyJitRef git = _PyMethodJit_BeEmitUnary(
            &gbe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            _PyMethodJit_BeLoadHome(&gbe, iter_slot));
        _PyJitRef gd = _PyMethodJit_BeLoadFieldCached(
            &gbe, git, _PyJIT_FIELD_DictIter_dict, _PyJIT_REP_PTR, -1);
        _PyJitRef gdk = _PyMethodJit_BeLoadFieldCached(
            &gbe, gd, _PyJIT_FIELD_Dict_keys, _PyJIT_REP_PTR, -1);
        _PyJitRef gi = _PyMethodJit_BeLoadFieldCached(
            &gbe, git, _PyJIT_FIELD_DictIter_pos, _PyJIT_REP_I64, -1);
        _PyJitRef gentries = be_dict_entries_base(&gbe, gdk);
        _PyJitRef geoff = be_arith_i64(
            &gbe, _PyJIT_OP_arith_Mul, gi,
            _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, (int64_t)sizeof(PyDictKeyEntry)));
        _PyJitRef gep = _PyMethodJit_BeEmitBinop(
            &gbe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, gentries, geoff);
        _PyJitRef gval = _PyMethodJit_BeLoadFieldCached(
            &gbe, gep, _PyJIT_FIELD_DictKeyEntry_value, _PyJIT_REP_WORD, -1);
        if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, gval,
                         _PyMethodJit_BeConst(&gbe, _PyJIT_REP_WORD, 0),
                         slow_bid) < 0) {
            return -1;
        }
        _PyJitRef glen = _PyMethodJit_BeLoadFieldCached(
            &gbe, git, _PyJIT_FIELD_DictIter_len, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Ne, glen,
                         _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 0),
                         slow_bid) < 0) {
            return -1;
        }
        be_store_field(&gbe, git, _PyJIT_FIELD_DictIter_pos, -1,
                       be_arith_i64(&gbe, _PyJIT_OP_arith_Add, gi,
                                    _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 1)));
        be_store_field(&gbe, git, _PyJIT_FIELD_DictIter_len, -1,
                       be_arith_i64(&gbe, _PyJIT_OP_arith_Sub, glen,
                                    _PyMethodJit_BeConst(&gbe, _PyJIT_REP_I64, 1)));
        _PyMethodJit_BeStoreTpl(&gbe, (uint16_t)val_tpl, gval);
        _PyJitRef gtp = _PyMethodJit_BeLoadFieldCached(
            &gbe, git, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&gbe, _PyJIT_OP_arith_Eq, gtp,
                         _PyMethodJit_BeConst(&gbe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyDictIterKey_Type),
                         val_bid) < 0) {
            return -1;
        }
        _PyJitRef gk_val = _PyMethodJit_BeLoadFieldCached(
            &gbe, gep, _PyJIT_FIELD_DictKeyEntry_key, _PyJIT_REP_WORD, -1);
        _PyJitRef gk_dup = _PyMethodJit_BeDup(&gbe, gk_val);
        _PyMethodJit_BeStoreTpl(&gbe, (uint16_t)item_pslot, gk_dup);
        be_block(&gbe)->term = MJ_TERM_JUMP;
        be_block(&gbe)->succ[0] = item_bid;
    }

    /* Hot fast path directly in `be` (selected layout only) */
    _PyJitRef it_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[2]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, it_obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_key = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyDictIterKey_Type));
    _PyJitRef is_val = be_cmp_bool(
        be, _PyJIT_OP_arith_Eq, tp,
        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyDictIterValue_Type));
    _PyJitRef is_kv = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Or, _PyJIT_REP_BOOL, is_key, is_val);
    if (_PyMethodJit_BeEmitGuard(be, is_kv, slow_bid) < 0) {
        return -1;
    }
    MJDictUnicodeProbe probe;
    if (plan.dk_layout == MJ_CDICT_DK_GENERAL) {
        if (be_probe_dict_iter_general(be, it_obj, exhaust_null_bid,
                                       exhaust_d_bid, slow_bid, slow_bid,
                                       &probe) < 0)
        {
            return -1;
        }
        be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_pos, -1,
                       be_arith_i64(be, _PyJIT_OP_arith_Add, probe.pos,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
        be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_len, -1,
                       be_arith_i64(be, _PyJIT_OP_arith_Sub, probe.len,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
        _PyMethodJit_BeStoreTpl(be, (uint16_t)val_tpl, probe.val);
        if (_PyMethodJit_BeEmitGuard(be, is_key, val_bid) < 0) {
            return -1;
        }
        _PyJitRef gk_val = _PyMethodJit_BeLoadFieldCached(
            be, probe.entry, _PyJIT_FIELD_DictKeyEntry_key, _PyJIT_REP_WORD, -1);
        _PyJitRef gk_dup = _PyMethodJit_BeDup(be, gk_val);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)item_pslot, gk_dup);
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = item_bid;
        return m->failed ? -1 : 1;
    }

    if (be_probe_dict_iter_unicode(be, it_obj, exhaust_null_bid, exhaust_d_bid,
                                   gen_bid, slow_bid, &probe) < 0)
    {
        return -1;
    }
    be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_pos, -1,
                   be_arith_i64(be, _PyJIT_OP_arith_Add, probe.pos,
                                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
    be_store_field(be, it_obj, _PyJIT_FIELD_DictIter_len, -1,
                   be_arith_i64(be, _PyJIT_OP_arith_Sub, probe.len,
                                _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)));
    _PyMethodJit_BeStoreTpl(be, (uint16_t)val_tpl, probe.val);
    if (_PyMethodJit_BeEmitGuard(be, is_key, val_bid) < 0) {
        return -1;
    }
    _PyJitRef uk_word = _PyMethodJit_BeLoadAtOff(
        be, probe.entry, _PyJit_Fields[_PyJIT_FIELD_UnicodeEntry_key].offset,
        _PyJIT_REP_WORD);
    _PyJitRef uk_val = be_tag_nonnum_obj_value(be, uk_word);
    _PyJitRef uk_dup = _PyMethodJit_BeDup(be, uk_val);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)item_pslot, uk_dup);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = item_bid;
    return m->failed ? -1 : 1;
}

/* collections.deque.append (unbound DescriptorFast & bound BuiltinFast) is
 * handled through special_intrinsics.c via the shared intrinsic registry. */
#endif

/* ---- Generic C Buffer Protocol (1D/2D scalar indexing and lease windows) ---- */

static inline int
be_guard_inline_int(MJBlockEmit *be, _PyJitRef v, int32_t fail_bid)
{
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, v, v);
    return _PyMethodJit_BeEmitGuard(be, ok, fail_bid);
}

static inline int
be_guard_both_inline_int(MJBlockEmit *be, _PyJitRef a, _PyJitRef b,
                         int32_t fail_bid)
{
    _PyJitRef ok = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_val_BothInlineInt, _PyJIT_REP_BOOL, a, b);
    return _PyMethodJit_BeEmitGuard(be, ok, fail_bid);
}

static inline _PyJitRef
be_emit_buf_addr_2d(MJBlockEmit *be, _PyJitRef buf,
                    _PyJitRef idx0, _PyJitRef stride0,
                    _PyJitRef idx1, _PyJitRef stride1)
{
    _PyJitRef o0 = be_arith_i64(be, _PyJIT_OP_arith_Mul, idx0, stride0);
    _PyJitRef o1 = be_arith_i64(be, _PyJIT_OP_arith_Mul, idx1, stride1);
    _PyJitRef off = be_arith_i64(be, _PyJIT_OP_arith_Add, o0, o1);
    return _PyMethodJit_BeEmitBinop(be, _PyJIT_OP_obj_AddressAt,
                                    _PyJIT_REP_PTR, buf, off);
}

/* Inline 1D/2D scalar GetItem for exact Python scalar-returning buffer types:
 * bytearray, bytes, memoryview (1D & 2D), and explicitly opted-in 1D exporters
 * (e.g. array.array via _PyType_EnableDirectBufferLoad). */
static int
try_inline_buffer_getitem(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
                          const _PyFbHeader *fh,
                          int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || fh == NULL || fh->kind != FB_BINARY ||
        ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 24)
    {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return 0;
    }
    PyTypeObject *lhs_tp = _PyType_LookupByVersion(fb->lhs_version);
    PyTypeObject *rhs_tp = _PyType_LookupByVersion(fb->rhs_version);
    if (lhs_tp == NULL || lhs_tp->tp_version_tag != fb->lhs_version ||
        rhs_tp == NULL || rhs_tp->tp_version_tag != fb->rhs_version)
    {
        return 0;
    }
    int is_bytes = (lhs_tp == &PyBytes_Type && rhs_tp == &PyLong_Type);
#ifndef Py_GIL_DISABLED
    int is_ba = (lhs_tp == &PyByteArray_Type && rhs_tp == &PyLong_Type);
    int is_mv1 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyLong_Type);
    int is_mv2 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyTuple_Type);
#else
    int is_ba = 0, is_mv1 = 0, is_mv2 = 0;
#endif
    int is_ext_load = (!is_bytes && !is_ba && !is_mv1 && !is_mv2 &&
                       rhs_tp == &PyLong_Type &&
                       _PyType_IsNativeBufferLoadEligible(lhs_tp));
    if (!is_bytes && !is_ba && !is_mv1 && !is_mv2 && !is_ext_load) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    if (obj_slot < 0 || key_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJFramePhase phase = be->frame_phase;
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_Subscript;
    fb_blk->u.cases.call_nargs = 2;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_Subscript);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = ok_pslot;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

    if (is_bytes || is_ba || is_mv1 || is_mv2) {
        int buf_kind = is_bytes ? _PyJIT_BUF_KIND_BYTES
                     : is_ba    ? _PyJIT_BUF_KIND_BYTEARRAY
                     : is_mv2   ? _PyJIT_BUF_KIND_MEMVIEW_2D
                                : _PyJIT_BUF_KIND_MEMVIEW_1D;
        MJIntrinsicSinkCtx sctx = {
            .be = be,
            .fallback_bid = fallback_bid,
            .next_slot = next_slot,
        };
        _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
        if (_PyJitIntrinsic_EmitBufferScalarGet(
                &sink, buf_kind, _PyJIT_BUF_FMT_ANY, args[0], args[1],
                ok_bid, ok_pslot, fallback_bid, NULL) < 0) {
            return -1;
        }
        if (is_mv2 && site->py_word < m->nwords) {
            m->winfo[site->py_word].buf_2d_opt = 1;
        }
        return m->failed ? -1 : 1;
    }

    /* Opted-in 1D C buffer exporter (e.g. array.array) via .rop extern obj.BufferGet1D. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     fallback_bid) < 0) {
        return -1;
    }
    if (be_guard_inline_int(be, args[1], fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef cargs[2] = {args[0], args[1]};
    _PyJitRef rv = _PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_obj_BufferGet1D, _PyJIT_REP_WORD, 0, 0, cargs, 2);
    _PyJitRef ni = _PyMethodJit_BeConst(
        be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_NotImplemented));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, rv, ni, fallback_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, rv);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* Inline 1D/2D scalar SetItem for bytearray, memoryview, and explicitly
 * opted-in native C Buffer Protocol exporters (array.array, numpy.ndarray, etc.). */
static int
try_inline_buffer_setitem(const MJInlineSite *site, uint16_t *next_slot,
                          MJBlockEmit *be, const _PyJitRef *args,
                          const _PyFbHeader *fh,
                          int32_t ok_bid, int32_t err_bid)
{
    MJMethod *m = site->m;
    if (m->tier == MJ_TIER_BASELINE || fh == NULL || fh->kind != FB_BINARY ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 24)
    {
        return 0;
    }
    const _PyFbBinary *fb = (const _PyFbBinary *)fh;
    if (fb->lhs_version == 0 || fb->rhs_version == 0) {
        return 0;
    }
    PyTypeObject *lhs_tp = _PyType_LookupByVersion(fb->lhs_version);
    PyTypeObject *rhs_tp = _PyType_LookupByVersion(fb->rhs_version);
    if (lhs_tp == NULL || lhs_tp->tp_version_tag != fb->lhs_version ||
        rhs_tp == NULL || rhs_tp->tp_version_tag != fb->rhs_version)
    {
        return 0;
    }
    if (rhs_tp != &PyLong_Type && rhs_tp != &PyTuple_Type) {
        return 0;
    }
#ifndef Py_GIL_DISABLED
    int is_ba = (lhs_tp == &PyByteArray_Type && rhs_tp == &PyLong_Type);
    int is_mv1 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyLong_Type);
    int is_mv2 = (lhs_tp == &PyMemoryView_Type && rhs_tp == &PyTuple_Type);
#else
    int is_ba = 0, is_mv1 = 0, is_mv2 = 0;
#endif
    int is_ext = (!is_ba && !is_mv1 && !is_mv2 &&
                  lhs_tp != &PyByteArray_Type &&
                  lhs_tp != &PyMemoryView_Type &&
                  _PyType_IsNativeBufferStoreEligible(lhs_tp));
    if (!is_ba && !is_mv1 && !is_mv2 && !is_ext) {
        return 0;
    }
    int obj_slot = site_find_src_slot(site, 0);
    int key_slot = site_find_src_slot(site, 1);
    int val_slot = site_find_src_slot(site, 2);
    if (obj_slot < 0 || key_slot < 0 || val_slot < 0) {
        return 0;
    }

    int32_t fallback_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_bid < 0) {
        return -1;
    }
    MJFramePhase phase = be->frame_phase;
    MJBlockEmit fbe;
    _PyMethodJit_BeInit(&fbe, m, fallback_bid, site->py_word, phase, NULL);
    MJBlock *fb_blk = be_block(&fbe);
    fb_blk->term = MJ_TERM_CASES;
    fb_blk->u.cases.call_op = _PyJIT_OP_obj_ValueSetItem;
    fb_blk->u.cases.call_nargs = 3;
    fb_blk->u.cases.ncases = 2;
    fb_blk->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_ValueSetItem);
    fb_blk->u.cases.call_out_slot = _PyJIT_NO_REF;
    fb_blk->u.cases.call_args[0] = site_load_slot(site, &fbe, obj_slot);
    fb_blk->u.cases.call_args[1] = site_load_slot(site, &fbe, key_slot);
    fb_blk->u.cases.call_args[2] = site_load_slot(site, &fbe, val_slot);
    fb_blk->succ[0] = ok_bid;
    fb_blk->succ[1] = err_bid;
    fb_blk->u.cases.payload_slot[0] = -1;
    fb_blk->u.cases.payload_slot[1] = -1;
    fb_blk->u.cases.second_slot[0] = -1;
    fb_blk->u.cases.second_slot[1] = -1;

#ifndef Py_GIL_DISABLED
    if (is_ba || is_mv1 || is_mv2) {
        int buf_kind = is_ba  ? _PyJIT_BUF_KIND_BYTEARRAY
                     : is_mv2 ? _PyJIT_BUF_KIND_MEMVIEW_2D
                              : _PyJIT_BUF_KIND_MEMVIEW_1D;
        MJIntrinsicSinkCtx sctx = {
            .be = be,
            .fallback_bid = fallback_bid,
            .next_slot = next_slot,
        };
        _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
        if (_PyJitIntrinsic_EmitBufferScalarSet(
                &sink, buf_kind, _PyJIT_BUF_FMT_ANY, args[0], args[1], args[2],
                _PyJIT_NO_REF, _PyJIT_NO_REF, ok_bid, fallback_bid) < 0) {
            return -1;
        }
        if (is_mv2 && site->py_word < m->nwords) {
            m->winfo[site->py_word].buf_2d_opt = 1;
        }
        return m->failed ? -1 : 1;
    }
#endif

    /* Opted-in external C Buffer Protocol exporter via .rop externs obj.BufferSet{1D,2D}. */
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[0]);
    if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[0]);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     fallback_bid) < 0) {
        return -1;
    }

    MJBlock *b = be_block(be);
    if (rhs_tp == &PyLong_Type) {
        if (be_guard_inline_int(be, args[1], fallback_bid) < 0) {
            return -1;
        }
        b->term = MJ_TERM_CASES;
        b->u.cases.call_op = _PyJIT_OP_obj_BufferSet1D;
        b->u.cases.call_nargs = 3;
        b->u.cases.ncases = 2;
        b->u.cases.drain_after = 0;
        b->u.cases.call_out_slot = _PyJIT_NO_REF;
        b->u.cases.call_args[0] = args[0];
        b->u.cases.call_args[1] = args[1];
        b->u.cases.call_args[2] = args[2];
    }
    else {
        _PyJitRef k_is_obj = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, args[1]);
        if (_PyMethodJit_BeEmitGuard(be, k_is_obj, fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ktup = _PyMethodJit_BeEmitUnary(
            be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, args[1]);
        _PyJitRef ktp = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ktp,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyTuple_Type),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef ksz = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, ksz,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 2),
                         fallback_bid) < 0) {
            return -1;
        }
        _PyJitRef k0 = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 0);
        _PyJitRef k1 = _PyMethodJit_BeLoadFieldCached(
            be, ktup, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD, 1);
        if (be_guard_both_inline_int(be, k0, k1, fallback_bid) < 0) {
            return -1;
        }
        b->term = MJ_TERM_CASES;
        b->u.cases.call_op = _PyJIT_OP_obj_BufferSet2D;
        if (site->py_word < m->nwords) {
            m->winfo[site->py_word].buf_2d_opt = 1;
        }
        b->u.cases.call_nargs = 4;
        b->u.cases.ncases = 2;
        b->u.cases.drain_after = 0;
        b->u.cases.call_out_slot = _PyJIT_NO_REF;
        b->u.cases.call_args[0] = args[0];
        b->u.cases.call_args[1] = k0;
        b->u.cases.call_args[2] = k1;
        b->u.cases.call_args[3] = args[2];
    }
    b->succ[0] = ok_bid;
    b->succ[1] = fallback_bid;
    b->u.cases.payload_slot[0] = -1;
    b->u.cases.payload_slot[1] = -1;
    b->u.cases.second_slot[0] = -1;
    b->u.cases.second_slot[1] = -1;
    return m->failed ? -1 : 1;
}

/* Helper: retire spent non-local operands of a fused Build.Tuple(2) + SetItem.
 * When `close_values == 0`, callers have already guarded every retired slot to
 * hold NULL (0) or a non-object inline scalar, so no own.Close is emitted. */
static void
be_emit_retire_fused_set2d(MJBlockEmit *be, int nfixed,
                           int dst_slot, int src0, int src1,
                           int obj_slot, int obj_is_local,
                           int val_slot, int val_is_local,
                           int close_values)
{
    _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    if (close_values) {
        _PyJitRef old_dst = _PyMethodJit_BeLoadHome(be, dst_slot);
        _PyMethodJit_BeStoreHome(be, dst_slot, zword);
        _PyMethodJit_BeClose(be, old_dst);
        if (src0 >= nfixed && src0 != dst_slot) {
            _PyJitRef v0 = _PyMethodJit_BeLoadHome(be, src0);
            _PyMethodJit_BeStoreHome(be, src0, zword);
            _PyMethodJit_BeClose(be, v0);
        }
        if (src1 >= nfixed && src1 != dst_slot) {
            _PyJitRef v1 = _PyMethodJit_BeLoadHome(be, src1);
            _PyMethodJit_BeStoreHome(be, src1, zword);
            _PyMethodJit_BeClose(be, v1);
        }
        if (!obj_is_local) {
            _PyJitRef ov = _PyMethodJit_BeLoadHome(be, obj_slot);
            _PyMethodJit_BeStoreHome(be, obj_slot, zword);
            _PyMethodJit_BeClose(be, ov);
        }
        if (!val_is_local) {
            _PyJitRef vv = _PyMethodJit_BeLoadHome(be, val_slot);
            _PyMethodJit_BeStoreHome(be, val_slot, zword);
            _PyMethodJit_BeClose(be, vv);
        }
    }
    else {
        _PyMethodJit_BeStoreHome(be, dst_slot, zword);
        if (src0 >= nfixed && src0 != dst_slot) {
            _PyMethodJit_BeStoreHome(be, src0, zword);
        }
        if (src1 >= nfixed && src1 != dst_slot) {
            _PyMethodJit_BeStoreHome(be, src1, zword);
        }
        if (!obj_is_local) {
            _PyMethodJit_BeStoreHome(be, obj_slot, zword);
        }
        if (!val_is_local) {
            _PyMethodJit_BeStoreHome(be, val_slot, zword);
        }
    }
}

static PyTypeObject *
resolve_fused_set2d_lhs_type(const MJMethod *m, uint32_t sw)
{
    uint32_t fb_idx = IR_D(m->words[sw]);
    const _PyFbBinary *fb = (const _PyFbBinary *)_PyIR_FbEntry(m->words, fb_idx);
    PyTypeObject *ltp = _PyType_LookupByVersion(fb->lhs_version);
    if (ltp == NULL || ltp->tp_version_tag != fb->lhs_version) {
        return NULL;
    }
    return ltp;
}

#ifndef Py_GIL_DISABLED
/* Resolve a compile-time 2D memoryview format hint for `obj_slot` (either a
 * fixed local directly or a temp loaded from a fixed local by an immediately
 * preceding LocalRead in the same straight-line run).  Always runtime-guarded. */
static int
mv2d_scalar_fmt_hint(const MJMethod *m, uint32_t build_w,
                     int obj_slot, int obj_is_local)
{
    int nfixed = _PyCode_IRFixed(m->code);
    if (obj_is_local) {
        if (obj_slot >= 0 && obj_slot < 64 && m->mv2d_fmt_hint[obj_slot] != 0) {
            return (int)m->mv2d_fmt_hint[obj_slot];
        }
        return _PyJIT_BUF_FMT_ANY;
    }
    /* Walk back up to 6 words in the same straight-line run to find a
     * LocalRead into temp `obj_slot`. */
    uint32_t cur = build_w;
    for (int steps = 0; steps < 6 && cur > 0; steps++) {
        if (m->winfo[cur].is_leader || m->winfo[cur].is_exc_handler) {
            break;
        }
        uint32_t prev = cur - 1;
        while (prev > 0 && !m->winfo[prev].is_head) {
            prev--;
        }
        if (!m->winfo[prev].is_head) {
            break;
        }
        uint16_t ph = m->winfo[prev].handler;
        if (ph == ROP_HANDLER_LocalRead_Bound_TL)
        {
            _PyIRWord pw = m->words[prev];
            if ((int)IR_A(pw) == obj_slot) {
                int lslot = (int)IR_B(pw);
                if (lslot >= 0 && lslot < nfixed && lslot < 64 &&
                    m->mv2d_fmt_hint[lslot] != 0)
                {
                    return (int)m->mv2d_fmt_hint[lslot];
                }
                return _PyJIT_BUF_FMT_ANY;
            }
        }
        cur = prev;
    }
    return _PyJIT_BUF_FMT_ANY;
}

int
_PyMethodSpecial_ExpandFusedBufferGet2D(MJMethod *m, uint32_t build_w)
{
    uint32_t gw = m->winfo[build_w].buf_get2d_w;
    assert(gw != UINT32_MAX);
    int32_t entry_bid = m->winfo[build_w].entry_block;
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, build_w);
    if (bail_bid < 0) {
        return -1;
    }

    int first = 0, is_src = 0;
    (void)_PyIR_SpanBounds(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                           0, &first, &is_src);
    int src0 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 0);
    int src1 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 1);
    int build_dst = (int)IR_A(m->words[build_w]);
    _PyIRWord gword = m->words[gw];
    int get_dst = (int)IR_A(gword);
    int obj_slot = (int)IR_B(gword);
    int obj_is_local = (gword & IR_F_LOCAL_B) != 0;
    int nfixed = _PyCode_IRFixed(m->code);

    uint32_t next_w = gw + (uint32_t)_PyIR_WordLength(gword);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, next_w);
    if (next_bid < 0) {
        return -1;
    }
    int32_t retire_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (retire_bid < 0) {
        return -1;
    }

    uint16_t mv_slot = 0;
    uint16_t res_slot = 0;
    if (!special_try_alloc_tpl(m, &mv_slot, 1, &res_slot)) {
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = bail_bid;
        return m->failed ? -1 : 0;
    }

    int scalar_fmt = mv2d_scalar_fmt_hint(m, build_w, obj_slot, obj_is_local);

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&be, obj_slot);
    _PyJitRef k0 = _PyMethodJit_BeLoadHome(&be, src0);
    _PyJitRef k1 = _PyMethodJit_BeLoadHome(&be, src1);
    MJIntrinsicSinkCtx sctx = {
        .be = &be,
        .fallback_bid = bail_bid,
        .next_slot = &mv_slot,
    };
    _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
    if (_PyJitIntrinsic_EmitBufferScalarGet2D(
            &sink, scalar_fmt, obj_v, k0, k1,
            retire_bid, (int16_t)res_slot, bail_bid) < 0) {
        return -1;
    }

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, retire_bid, gw, MJ_FRAME_LIVE, NULL);
    _PyJitRef res = _PyMethodJit_BeLoadTpl(&rbe, res_slot, _PyJIT_REP_WORD);
    _PyJitRef zword = _PyMethodJit_BeConst(&rbe, _PyJIT_REP_WORD, 0);

    /* Load old get_dst and any spent temps before publishing res and clearing.
     * src0/src1 are guarded BothInlineInt on entry to retire_bid so they never
     * need own.Close, only clearing to 0 when they are temps. */
    int get_dst_is_guarded_int = (get_dst == src0 || get_dst == src1);
    _PyJitRef old_get_dst = get_dst_is_guarded_int
        ? _PyJIT_NO_REF : _PyMethodJit_BeLoadHome(&rbe, get_dst);

    int need_close_build = (build_dst != get_dst &&
                            build_dst != src0 && build_dst != src1);
    _PyJitRef old_build = need_close_build
        ? _PyMethodJit_BeLoadHome(&rbe, build_dst) : _PyJIT_NO_REF;

    int need_close_obj = (!obj_is_local && obj_slot != get_dst &&
                          obj_slot != build_dst &&
                          obj_slot != src0 && obj_slot != src1);
    _PyJitRef old_obj = need_close_obj
        ? _PyMethodJit_BeLoadHome(&rbe, obj_slot) : _PyJIT_NO_REF;

    _PyMethodJit_BeStoreHome(&rbe, get_dst, res);
    if (build_dst != get_dst) {
        _PyMethodJit_BeStoreHome(&rbe, build_dst, zword);
    }
    if (src0 >= nfixed && src0 != get_dst && src0 != build_dst) {
        _PyMethodJit_BeStoreHome(&rbe, src0, zword);
    }
    if (src1 >= nfixed && src1 != get_dst && src1 != build_dst && src1 != src0) {
        _PyMethodJit_BeStoreHome(&rbe, src1, zword);
    }
    if (!obj_is_local && obj_slot != get_dst && obj_slot != build_dst &&
        obj_slot != src0 && obj_slot != src1) {
        _PyMethodJit_BeStoreHome(&rbe, obj_slot, zword);
    }
    if (old_build != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&rbe, old_build);
    }
    if (old_obj != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&rbe, old_obj);
    }
    if (old_get_dst != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(&rbe, old_get_dst);
    }
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}
#endif

int
_PyMethodSpecial_ExpandFusedBufferSet2D(MJMethod *m, uint32_t build_w)
{
    uint32_t sw = m->winfo[build_w].buf_set2d_w;
    assert(sw != UINT32_MAX);
    int32_t entry_bid = m->winfo[build_w].entry_block;
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, build_w);
    if (bail_bid < 0) {
        return -1;
    }
    PyTypeObject *lhs_tp = resolve_fused_set2d_lhs_type(m, sw);
    if (lhs_tp == NULL) {
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = bail_bid;
        return 0;
    }

    int first = 0, is_src = 0;
    (void)_PyIR_SpanBounds(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                           0, &first, &is_src);
    int src0 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 0);
    int src1 = _PyIR_SpanElement(&m->words[build_w], ROP_HANDLER_Build_Tuple,
                                 first + 1);
    int dst_slot = (int)IR_A(m->words[build_w]);
    _PyIRWord sword = m->words[sw];
    int obj_slot = (int)IR_A(sword);
    int val_slot = (int)IR_C(sword);
    int obj_is_local = (sword & IR_F_LOCAL_A) != 0;
    int val_is_local = (sword & IR_F_LOCAL_C) != 0;
    int nfixed = _PyCode_IRFixed(m->code);

    uint32_t next_w = sw + (uint32_t)_PyIR_WordLength(sword);
    int32_t next_bid = _PyMethodJit_TargetWordBlock(m, next_w);
    if (next_bid < 0) {
        return -1;
    }

    int32_t retire_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (retire_bid < 0) {
        return -1;
    }

#ifndef Py_GIL_DISABLED
    if (lhs_tp == &PyMemoryView_Type) {
        int scalar_fmt = mv2d_scalar_fmt_hint(m, build_w, obj_slot, obj_is_local);
        MJBlockEmit be;
        _PyMethodJit_BeInit(&be, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&be, obj_slot);
        _PyJitRef k0 = _PyMethodJit_BeLoadHome(&be, src0);
        _PyJitRef k1 = _PyMethodJit_BeLoadHome(&be, src1);
        _PyJitRef val_v = _PyMethodJit_BeLoadHome(&be, val_slot);
        uint16_t mv_slot = 0;
        MJIntrinsicSinkCtx sctx = {
            .be = &be,
            .fallback_bid = bail_bid,
            .next_slot = &mv_slot,
        };
        _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
        if (_PyJitIntrinsic_EmitBufferScalarSet(
                &sink, _PyJIT_BUF_KIND_MEMVIEW_2D, scalar_fmt,
                obj_v, _PyJIT_NO_REF, val_v, k0, k1, retire_bid, bail_bid) < 0) {
            return -1;
        }
        MJBlockEmit rbe;
        _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
        be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                                   obj_slot, obj_is_local, val_slot, val_is_local, 1);
        be_block(&rbe)->term = MJ_TERM_JUMP;
        be_block(&rbe)->succ[0] = next_bid;
        return m->failed ? -1 : 0;
    }
#endif

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, build_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&be, obj_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)lhs_tp),
                     bail_bid) < 0) {
        return -1;
    }
    _PyJitRef k0 = _PyMethodJit_BeLoadHome(&be, src0);
    _PyJitRef k1 = _PyMethodJit_BeLoadHome(&be, src1);
    if (be_guard_both_inline_int(&be, k0, k1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef val_v = _PyMethodJit_BeLoadHome(&be, val_slot);
    MJBlock *b = be_block(&be);
    b->term = MJ_TERM_CASES;
    b->u.cases.call_op = _PyJIT_OP_obj_BufferSet2D;
    b->u.cases.call_nargs = 4;
    b->u.cases.ncases = 2;
    b->u.cases.drain_after = 0;
    b->u.cases.call_out_slot = _PyJIT_NO_REF;
    b->u.cases.call_args[0] = obj_v;
    b->u.cases.call_args[1] = k0;
    b->u.cases.call_args[2] = k1;
    b->u.cases.call_args[3] = val_v;
    b->succ[0] = retire_bid;
    b->succ[1] = bail_bid;
    b->u.cases.payload_slot[0] = -1;
    b->u.cases.payload_slot[1] = -1;
    b->u.cases.second_slot[0] = -1;
    b->u.cases.second_slot[1] = -1;

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
    be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                               obj_slot, obj_is_local, val_slot, val_is_local, 1);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

#ifndef Py_GIL_DISABLED
static inline int
is_lease_exit_term(MJTermKind term)
{
    return term == MJ_TERM_EXIT_INTERPRET ||
           term == MJ_TERM_EXIT_MISS ||
           term == MJ_TERM_EXIT_RAISE ||
           term == MJ_TERM_EXIT_REDIRECT;
}

static inline int
lease_term_nsucc(const MJBlock *b)
{
    switch (b->term) {
        case MJ_TERM_JUMP:
        case MJ_TERM_TAKE_ARGS:
        case MJ_TERM_SPEND_ARGS:
            return 1;
        case MJ_TERM_BRANCH:
        case MJ_TERM_ALLOC_INIT:
            return 2;
        case MJ_TERM_CASES:
            return (int)b->u.cases.ncases;
        default:
            return 0;
    }
}

static int32_t
emit_lease_release_block(MJMethod *m, int32_t target_bid, uint8_t is_cold)
{
    int32_t rbid = _PyMethodJit_NewBlock(m, -1, is_cold);
    if (rbid < 0) {
        return -1;
    }
    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, rbid, -1, MJ_FRAME_LIVE, NULL);
    (void)_PyMethodJit_BeEmitOp(
        &rbe, _PyJIT_OP_obj_BufferLeaseRelease, _PyJIT_REP_NONE, 0, 0, NULL, 0);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = target_bid;
    return rbid;
}

typedef struct {
    int32_t orig[64];
    int32_t tramp[64];
    int count;
} MJLeaseTrampCache;

static int32_t
get_lease_release_tramp(MJMethod *m, MJLeaseTrampCache *cache, int32_t orig_tgt)
{
    for (int i = 0; i < cache->count; i++) {
        if (cache->orig[i] == orig_tgt) {
            return cache->tramp[i];
        }
    }
    int32_t tbid = emit_lease_release_block(m, orig_tgt, 1);
    if (tbid < 0) {
        return -1;
    }
    if (cache->count < 64) {
        cache->orig[cache->count] = orig_tgt;
        cache->tramp[cache->count] = tbid;
        cache->count++;
    }
    return tbid;
}

static int
emit_leased_store2d(MJMethod *m, uint32_t u, uint32_t sw, int32_t ubid,
                    int obj_slot, int nfixed, int32_t next_bid)
{
    _PyIRWord sword = m->words[sw];
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, u);
    int32_t retire_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (bail_bid < 0 || retire_bid < 0) {
        return -1;
    }
    int first = 0, is_src = 0;
    (void)_PyIR_SpanBounds(&m->words[u], ROP_HANDLER_Build_Tuple,
                           0, &first, &is_src);
    int src0 = _PyIR_SpanElement(&m->words[u], ROP_HANDLER_Build_Tuple,
                                 first + 0);
    int src1 = _PyIR_SpanElement(&m->words[u], ROP_HANDLER_Build_Tuple,
                                 first + 1);
    int dst_slot = (int)IR_A(m->words[u]);
    int val_slot = (int)IR_C(sword);
    int val_is_local = (sword & IR_F_LOCAL_C) != 0;

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, ubid, u, MJ_FRAME_LIVE, NULL);
    /* Guard retired slots hold NULL or inline scalar BEFORE writing to the
     * buffer so retiring them requires zero own.Close inside the lease. */
    if (_PyMethodJit_BeEmitSlotNoObjectCloseGuard(&sbe, dst_slot, bail_bid) < 0) {
        return -1;
    }
    if (!val_is_local &&
        _PyMethodJit_BeEmitSlotNoObjectCloseGuard(&sbe, val_slot, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef k0 = _PyMethodJit_BeLoadHome(&sbe, src0);
    _PyJitRef k1 = _PyMethodJit_BeLoadHome(&sbe, src1);
    if (be_guard_both_inline_int(&sbe, k0, k1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef i0 = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k0);
    _PyJitRef i1 = _PyMethodJit_BeEmitUnary(
        &sbe, _PyJIT_OP_val_IntIndex, _PyJIT_REP_SIZE, k1);
    _PyJitRef lptr = _PyMethodJit_BeConst(
        &sbe, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&_PyRop_ActiveBufferLease);
    _PyJitRef sh0 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_shape0, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, i0, sh0, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef sh1 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_shape1, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&sbe, _PyJIT_OP_arith_LtU, i1, sh1, bail_bid) < 0) {
        return -1;
    }
    _PyJitRef buf = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_buf, _PyJIT_REP_PTR, -1);
    _PyJitRef st0 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_stride0, _PyJIT_REP_I64, -1);
    _PyJitRef st1 = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_stride1, _PyJIT_REP_I64, -1);
    _PyJitRef addr = be_emit_buf_addr_2d(&sbe, buf, i0, st0, i1, st1);
    _PyJitRef fmt = _PyMethodJit_BeLoadFieldCached(
        &sbe, lptr, _PyJIT_FIELD_BufferLeaseView_fmt_code, _PyJIT_REP_I64, -1);
    _PyJitRef val_v = _PyMethodJit_BeLoadHome(&sbe, val_slot);
    uint16_t store_slot = 0;
    MJIntrinsicSinkCtx sctx = {
        .be = &sbe,
        .fallback_bid = bail_bid,
        .next_slot = &store_slot,
    };
    _PyJitCfgSink sink = mj_make_cfg_sink(&sctx);
    if (_PyJitIntrinsic_EmitBufScalarAccessByFmt(
            &sink, 1, 1, fmt, _PyJIT_NO_REF, addr, val_v,
            retire_bid, -1, bail_bid) < 0) {
        return -1;
    }

    MJBlockEmit rbe;
    _PyMethodJit_BeInit(&rbe, m, retire_bid, sw, MJ_FRAME_LIVE, NULL);
    be_emit_retire_fused_set2d(&rbe, nfixed, dst_slot, src0, src1,
                               obj_slot, 1, val_slot, val_is_local, 0);
    be_block(&rbe)->term = MJ_TERM_JUMP;
    be_block(&rbe)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

static int
patch_lease_window_exits(MJMethod *m, uint32_t win_b0, uint32_t win_b1,
                         int32_t release_bid)
{
    uint32_t nwin = win_b1 - win_b0;
    uint8_t *is_stub = _PyJitZone_Alloc(&m->zone, nwin ? nwin : 1);
    if (is_stub == NULL) {
        m->failed = 1;
        return -1;
    }
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        const MJBlock *b = &m->blocks[bi];
        is_stub[bi - win_b0] = (b->ir->nins == 0 && b->nguards == 0 &&
                                is_lease_exit_term(b->term)) ? 1 : 0;
    }

    MJLeaseTrampCache cache = { .count = 0 };
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        if (is_stub[bi - win_b0]) {
            continue;
        }
        for (uint16_t g = 0; g < m->blocks[bi].nguards; g++) {
            int32_t tgt = m->blocks[bi].guard_targets[g];
            int exits = (tgt != release_bid) &&
                        (tgt < (int32_t)win_b0 || tgt >= (int32_t)win_b1 ||
                         is_stub[(uint32_t)tgt - win_b0]);
            if (exits) {
                int32_t tbid = get_lease_release_tramp(m, &cache, tgt);
                if (tbid < 0) {
                    return -1;
                }
                m->blocks[bi].guard_targets[g] = tbid;
            }
        }
        if (is_lease_exit_term(m->blocks[bi].term)) {
            int32_t ebid = _PyMethodJit_NewBlock(m, -1, 1);
            if (ebid < 0) {
                return -1;
            }
            m->blocks[ebid].term = m->blocks[bi].term;
            m->blocks[ebid].u = m->blocks[bi].u;
            int32_t tbid = get_lease_release_tramp(m, &cache, ebid);
            if (tbid < 0) {
                return -1;
            }
            m->blocks[bi].term = MJ_TERM_JUMP;
            m->blocks[bi].succ[0] = tbid;
            continue;
        }
        int nsucc = lease_term_nsucc(&m->blocks[bi]);
        for (int s = 0; s < nsucc; s++) {
            int32_t tgt = m->blocks[bi].succ[s];
            int exits = (tgt != release_bid) &&
                        (tgt < (int32_t)win_b0 || tgt >= (int32_t)win_b1 ||
                         is_stub[(uint32_t)tgt - win_b0]);
            if (exits) {
                int32_t tbid = get_lease_release_tramp(m, &cache, tgt);
                if (tbid < 0) {
                    return -1;
                }
                m->blocks[bi].succ[s] = tbid;
            }
        }
    }
    return m->failed ? -1 : 0;
}

int
_PyMethodSpecial_ExpandBufferLeaseWindow(MJMethod *m, uint32_t start_w)
{
    uint32_t end_w = m->winfo[start_w].buf_lease_end_w;
    uint32_t sw0 = m->winfo[start_w].buf_set2d_w;
    assert(end_w != UINT32_MAX && sw0 != UINT32_MAX);
    int32_t entry_bid = m->winfo[start_w].entry_block;
    int32_t acq_fail_bid = _PyMethodJit_GetInterpretBlock(m, start_w);
    if (acq_fail_bid < 0) {
        return -1;
    }
    PyTypeObject *lhs_tp = resolve_fused_set2d_lhs_type(m, sw0);
    if (lhs_tp == NULL) {
        MJBlockEmit bbe;
        _PyMethodJit_BeInit(&bbe, m, entry_bid, start_w, MJ_FRAME_LIVE, NULL);
        be_block(&bbe)->term = MJ_TERM_JUMP;
        be_block(&bbe)->succ[0] = acq_fail_bid;
        return 0;
    }

    int obj_slot = (int)IR_A(m->words[sw0]);
    uint32_t after_w = end_w + (uint32_t)_PyIR_WordLength(m->words[end_w]);
    int32_t after_bid = _PyMethodJit_TargetWordBlock(m, after_w);
    int32_t release_bid = emit_lease_release_block(m, after_bid, 0);
    if (after_bid < 0 || release_bid < 0) {
        return -1;
    }

    /* Lease-active region starts at win_b0. Pre-allocate interior entry blocks
     * so intervening template words resolve TargetWordBlock cleanly. */
    uint32_t win_b0 = m->nblocks;
    int32_t first_store_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (first_store_bid < 0) {
        return -1;
    }
    for (uint32_t u = sw0 + (uint32_t)_PyIR_WordLength(m->words[sw0]); u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (!m->winfo[u].buf_set2d_consumed) {
            int32_t ubid = _PyMethodJit_NewBlock(m, -1, 0);
            if (ubid < 0) {
                return -1;
            }
            m->winfo[u].entry_block = ubid;
        }
        u += ulen;
    }

    /* Acquire Py_buffer lease BEFORE win_b0 (failures jump straight to
     * acq_fail_bid without calling release). */
    {
        MJBlockEmit abe;
        _PyMethodJit_BeInit(&abe, m, entry_bid, start_w, MJ_FRAME_LIVE, NULL);
        _PyJitRef obj_v = _PyMethodJit_BeLoadHome(&abe, obj_slot);
        _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
            &abe, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, obj_v);
        if (_PyMethodJit_BeEmitGuard(&abe, is_obj, acq_fail_bid) < 0) {
            return -1;
        }
        _PyJitRef obj = _PyMethodJit_BeEmitUnary(
            &abe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, obj_v);
        _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
            &abe, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&abe, _PyJIT_OP_arith_Eq, tp,
                         _PyMethodJit_BeConst(&abe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)lhs_tp),
                         acq_fail_bid) < 0) {
            return -1;
        }
        MJBlock *ab = be_block(&abe);
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_obj_BufferLeaseAcquire2D;
        ab->u.cases.call_nargs = 1;
        ab->u.cases.ncases = 2;
        ab->u.cases.drain_after = 0;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.call_args[0] = obj_v;
        ab->succ[0] = first_store_bid;
        ab->succ[1] = acq_fail_bid;
        ab->u.cases.payload_slot[0] = -1;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;
    }

    int nfixed = _PyCode_IRFixed(m->code);
    for (uint32_t u = start_w; u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (m->winfo[u].buf_set2d_consumed) {
            u += ulen;
            continue;
        }
        int32_t ubid = (u == start_w) ? first_store_bid : m->winfo[u].entry_block;
        if (m->winfo[u].buf_set2d_w != UINT32_MAX) {
            uint32_t sw = m->winfo[u].buf_set2d_w;
            uint32_t after_sw = sw + (uint32_t)_PyIR_WordLength(m->words[sw]);
            int32_t next_bid = (sw == end_w) ? release_bid
                                             : m->winfo[after_sw].entry_block;
            if (emit_leased_store2d(m, u, sw, ubid, obj_slot, nfixed,
                                    next_bid) < 0) {
                return -1;
            }
            u = after_sw;
            continue;
        }
        /* Pre-guard every slot that intervening word `u` may overwrite or close
         * so no heap object (which could trigger __del__/weakref callbacks while
         * the buffer lease is active) is ever closed inside the window. */
        uint16_t uh = m->winfo[u].handler;
        int32_t bail_u = _PyMethodJit_GetInterpretBlock(m, u);
        int32_t body_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (bail_u < 0 || body_bid < 0) {
            return -1;
        }
        {
            MJBlockEmit gbe;
            _PyMethodJit_BeInit(&gbe, m, ubid, u, MJ_FRAME_LIVE, NULL);
            _PyIRWord uword = m->words[u];
            const _PyIRFormat *ufmt = _PyIR_FormatOf(uh);
            int udecl = _PyIR_DeclaredArm(uh);
            uint16_t ufields[4] = {
                (uint16_t)IR_A(uword), (uint16_t)IR_B(uword),
                (uint16_t)IR_C(uword), (uint16_t)IR_D(uword),
            };
            for (int f = 0; f < 4; f++) {
                uint8_t r = ufmt->roles[f];
                int may_close = (r == _PyIR_ROLE_DST || r == _PyIR_ROLE_LOCAL_OUT);
                if (!may_close && r >= _PyIR_ROLE_SRC && r < _PyIR_ROLE_SRC + 4 &&
                    udecl != ROP_HANDLER_Move_Transfer &&
                    (uword & (IR_F_LOCAL_A << f)) == 0)
                {
                    may_close = 1;
                }
                if (may_close &&
                    _PyMethodJit_BeEmitSlotNoObjectCloseGuard(&gbe, (int)ufields[f], bail_u) < 0)
                {
                    return -1;
                }
            }
            be_block(&gbe)->term = MJ_TERM_JUMP;
            be_block(&gbe)->succ[0] = body_bid;
        }
        if (_PyMethodJit_ExpandTemplateWord(m, u, uh, body_bid,
                                            0, -1, NULL, UINT32_MAX, NULL) < 0)
        {
            return -1;
        }
        u += ulen;
    }

    uint32_t win_b1 = m->nblocks;
    /* Every own.Close inside the lease window operates only on slots guarded
     * above to hold NULL or an inline scalar, so it can never drain/reenter. */
    for (uint32_t bi = win_b0; bi < win_b1; bi++) {
        _PyJitIR *ir = m->blocks[bi].ir;
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_own_Close) {
                ir->ins[k].imm |= _PyJIT_CLOSE_NODRAIN;
            }
        }
    }
    for (uint32_t u = sw0 + (uint32_t)_PyIR_WordLength(m->words[sw0]); u <= end_w; ) {
        uint32_t ulen = (uint32_t)_PyIR_WordLength(m->words[u]);
        if (ulen == 0) {
            ulen = 1;
        }
        if (m->winfo[u].buf_in_lease_win) {
            m->winfo[u].entry_block = -1;
        }
        u += ulen;
    }

    return patch_lease_window_exits(m, win_b0, win_b1, release_bid);
}
#endif  /* !Py_GIL_DISABLED */

int
_PyMethodSpecial_TryInlineContainerCases(const MJInlineSite *site,
                                         uint16_t *next_slot,
                                         MJBlockEmit *be, uint16_t call_op,
                                         const _PyJitRef *args, int nargs,
                                         int ncases, const _PyFbHeader *fh,
                                         const int32_t *succ,
                                         const int16_t *pslot)
{
    if (call_op == _PyJIT_OP_obj_AllocTuple && ncases == 2 && nargs == 1) {
        return _PyMethodSpecial_TryInlineAllocTuple(site, be, args, succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_BuildList && ncases == 2 && nargs == 2) {
        return _PyMethodSpecial_TryInlineBuildList(site, next_slot, be, args,
                                     succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_BuildMap && ncases == 2 && nargs == 2) {
        return _PyMethodSpecial_TryInlineBuildMapEmpty(site, be, args,
                                          succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_arith_ConcatText && ncases == 2 && nargs == 2) {
        return _PyMethodSpecial_TryInlineConcatText(site, next_slot, be, args,
                                      succ[0], pslot[0], succ[1]);
    }
    if ((call_op == _PyJIT_OP_obj_SetContains ||
         call_op == _PyJIT_OP_obj_ValueContains) &&
        ncases == 3 && nargs == 2) {
        return try_inline_frozenset_contains(site, next_slot, be, call_op, args,
                                             fh, succ[0], succ[1], succ[2]);
    }
    if (call_op == _PyJIT_OP_obj_DictFirstProbe && ncases == 2 && nargs == 2) {
        return try_inline_dict_first_probe(site, next_slot, be, args, fh,
                                           succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_DictContains && ncases == 3 && nargs == 2) {
        return try_inline_dict_contains(site, be, args, fh,
                                        succ[0], succ[1], succ[2]);
    }
    if (call_op == _PyJIT_OP_obj_DictStore && ncases == 2 && nargs == 3) {
        return try_inline_dict_store(site, next_slot, be, args, fh,
                                     succ[0], succ[1]);
    }
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (call_op == _PyJIT_OP_obj_DictPut && ncases == 2 && nargs == 3) {
        return try_inline_dict_put(site, next_slot, be, args, succ[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_SetAdd && ncases == 2 && nargs == 2) {
        return try_inline_set_add(site, next_slot, be, args, succ[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_call_CValue1 && ncases == 2 && nargs == 3) {
        int sret = try_inline_set_add_call(site, next_slot, be, args, fh,
                                           succ[0], pslot[0], succ[1]);
        if (sret != 0) {
            return sret;
        }
    }
#endif
    if ((call_op == _PyJIT_OP_obj_BuildSet && ncases == 2 && nargs == 2) ||
        (call_op == _PyJIT_OP_call_ClassValues && ncases == 2 && nargs == 4)) {
        int sret = _PyMethodSpecial_TryInlineAllocSetEmpty(
            site, be, call_op, args, succ[0], pslot[0], succ[1]);
        if (sret != 0) {
            return sret;
        }
    }
    if (call_op == _PyJIT_OP_obj_Subscript && ncases == 2 && nargs == 2) {
        int dret = try_inline_dict_subscript_try(site, be, args, fh,
                                                 succ[0], pslot[0], succ[1]);
        if (dret != 0) {
            return dret;
        }
        return try_inline_buffer_getitem(site, next_slot, be, args, fh,
                                         succ[0], pslot[0], succ[1]);
    }
    if (call_op == _PyJIT_OP_obj_ValueSetItem && ncases == 2 && nargs == 3) {
        return try_inline_buffer_setitem(site, next_slot, be, args, fh,
                                         succ[0], succ[1]);
    }
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
    if (call_op == _PyJIT_OP_obj_DictItemsStep && ncases == 3 && nargs == 1) {
        return try_inline_dict_items_step(site, be, args, fh,
                                          succ[0], pslot[0],
                                          succ[1], pslot[1], succ[2]);
    }
    if (call_op == _PyJIT_OP_obj_SlotStep && ncases == 3 && nargs == 3) {
        return try_inline_dict_slot_step(site, next_slot, be, args, fh,
                                         succ[0], pslot[0],
                                         succ[1], pslot[1], succ[2]);
    }
#endif
    return 0;
}

/* ---- Zero-alloc virtual iterators (enumerate, zip, adj-zip, slice) ---- */

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4

#define MJ_VITER_TAG_BIT   ((int64_t)1 << 46)
#define MJ_VITER_LEN2_BIT  ((int64_t)1 << 45)
#define MJ_VITER_IDX_MASK  (((int64_t)1 << 45) - 1)

/* Shallow immutable tuple snapshot of a list (1 alloc vs 7 for zip slices). */
static PyValue
mj_viter_snapshot_list(PyValueBorrow seq_v, const PyValue *args,
                       Py_ssize_t nargs, PyObject *kwnames)
{
    (void)args;
    (void)nargs;
    (void)kwnames;
    PyObject *lst = PyValue_AsKnownObjectBorrow(seq_v);
    assert(PyList_CheckExact(lst));
    Py_ssize_t n = PyList_GET_SIZE(lst);
    PyObject *tup = PyTuple_New(n);
    if (tup == NULL) {
        return PyValue_NULL;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        PyTuple_SET_VALUE(tup, i, PyValue_DUP(PyList_GET_VALUE(lst, i)));
    }
    return PyValue_FromObjectSteal(tup);
}

/* Open a real iterator for seq and advance it to idx (cold side-exit only). */
static PyObject *
mj_viter_advance_seq_iter(PyValueBorrow seq_v, Py_ssize_t idx)
{
    PyObject *it = _PyValue_GetIter(seq_v);
    if (it == NULL) {
        return NULL;
    }
    if (idx <= 0) {
        return it;
    }
    if (Py_IS_TYPE(it, &PyListIter_Type)) {
        _PyListIterObject *li = (_PyListIterObject *)it;
        if (li->it_seq != NULL) {
            /* Keep it_seq alive with it_index = idx even when
             * idx >= len(seq), matching CPython's listiterator before next()
             * observes exhaustion so regrown lists still yield appended items. */
            li->it_index = idx;
        }
        return it;
    }
    if (Py_IS_TYPE(it, &PyTupleIter_Type)) {
        _PyTupleIterObject *ti = (_PyTupleIterObject *)it;
        if (ti->it_seq != NULL) {
            if (idx >= PyTuple_GET_SIZE(ti->it_seq)) {
                Py_CLEAR(ti->it_seq);
            }
            else {
                ti->it_index = idx;
            }
        }
        return it;
    }
    if (Py_IS_TYPE(it, &PyRangeIter_Type)) {
        _PyRangeIterObject *ri = (_PyRangeIterObject *)it;
        if (idx >= ri->len) {
            ri->len = 0;
        }
        else {
            ri->start += (long)idx * ri->step;
            ri->len -= (long)idx;
        }
        return it;
    }
    for (Py_ssize_t i = 0; i < idx; i++) {
        _PyStatusValue step = _PyValue_IterStep(it);
        PyValue_XCLOSE(step.value);
        if (step.status == PYGEN_ERROR) {
            Py_DECREF(it);
            return NULL;
        }
        if (step.status != PYGEN_NEXT) {
            break;
        }
    }
    return it;
}

static PyValue
mj_viter_materialize_enum(PyValueBorrow seq_v, const PyValue *args,
                          Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    Py_ssize_t idx = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    PyValueBorrow start_v = PyValue_Borrow(args[1]);
    PyObject *sit = mj_viter_advance_seq_iter(seq_v, idx);
    if (sit == NULL) {
        return PyValue_NULL;
    }
    PyValue idx_v = PyValue_FromInt64((int64_t)idx);
    if (PyValue_IsNull(idx_v)) {
        Py_DECREF(sit);
        return PyValue_NULL;
    }
    PyValue cur_count = _PyValue_Add(start_v, PyValue_Borrow(idx_v));
    PyValue_CLOSE(idx_v);
    if (PyValue_IsNull(cur_count)) {
        Py_DECREF(sit);
        return PyValue_NULL;
    }
    PyValue call_args[2];
    _PyValue_WindowPut(&call_args[0], PyValue_FromObjectBorrow(sit));
    _PyValue_WindowPut(&call_args[1], PyValue_Borrow(cur_count));
    PyValue res = _PyValue_Vectorcall(
        PyValue_FromObjectBorrow((PyObject *)&PyEnum_Type),
        call_args, 2, NULL);
    PyValue_CLOSE(cur_count);
    Py_DECREF(sit);
    return res;
}

static PyValue
mj_viter_materialize_zip2(PyValueBorrow pair_v, const PyValue *args,
                          Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    if (!PyValue_IsObject(pair_v)) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }
    PyObject *pair = PyValue_AsKnownObjectBorrow(pair_v);
    if (!PyTuple_CheckExact(pair) || PyTuple_GET_SIZE(pair) != 2) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }
    PyValueBorrow seq1_v = PyValue_Borrow(((PyTupleObject *)pair)->ob_item[0]);
    PyValueBorrow seq2_v = PyValue_Borrow(((PyTupleObject *)pair)->ob_item[1]);
    Py_ssize_t idx = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    PyObject *it0 = mj_viter_advance_seq_iter(seq1_v, idx);
    if (it0 == NULL) {
        return PyValue_NULL;
    }
    PyObject *it1 = mj_viter_advance_seq_iter(seq2_v, idx);
    if (it1 == NULL) {
        Py_DECREF(it0);
        return PyValue_NULL;
    }
    PyValue call_args[2];
    _PyValue_WindowPut(&call_args[0], PyValue_FromObjectBorrow(it0));
    _PyValue_WindowPut(&call_args[1], PyValue_FromObjectBorrow(it1));
    PyValue res = _PyValue_Vectorcall(
        PyValue_FromObjectBorrow((PyObject *)&PyZip_Type),
        call_args, 2, NULL);
    Py_DECREF(it1);
    Py_DECREF(it0);
    return res;
}

static PyValue
mj_viter_materialize_adj_zip(PyValueBorrow seq_v, const PyValue *args,
                             Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    Py_ssize_t idx = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    int is_enum = (int)PyValue_InlineInt64(PyValue_Borrow(args[1]));
    PyObject *seq = PyValue_AsKnownObjectBorrow(seq_v);
    Py_ssize_t len = PyList_CheckExact(seq)
        ? PyList_GET_SIZE(seq) : PyTuple_GET_SIZE(seq);
    PyValue s0, s1;
    if (idx + 1 >= len) {
        s0 = PyValue_DUP(PyValue_FromObjectBorrow(
            (PyObject *)&_Py_SINGLETON(tuple_empty)));
        s1 = PyValue_DUP(PyValue_FromObjectBorrow(
            (PyObject *)&_Py_SINGLETON(tuple_empty)));
    }
    else {
        s0 = _PyValue_SequenceGetSlice(seq_v, idx, len - 1);
        if (PyValue_IsNull(s0)) {
            return PyValue_NULL;
        }
        s1 = _PyValue_SequenceGetSlice(seq_v, idx + 1, len);
        if (PyValue_IsNull(s1)) {
            PyValue_CLOSE(s0);
            return PyValue_NULL;
        }
    }
    PyValue zargs[2];
    _PyValue_WindowPut(&zargs[0], PyValue_Borrow(s0));
    _PyValue_WindowPut(&zargs[1], PyValue_Borrow(s1));
    PyValue z = _PyValue_Vectorcall(
        PyValue_FromObjectBorrow((PyObject *)&PyZip_Type), zargs, 2, NULL);
    PyValue_CLOSE(s1);
    PyValue_CLOSE(s0);
    if (PyValue_IsNull(z) || !is_enum) {
        return z;
    }
    PyValue idx_v = PyValue_FromInt64((int64_t)idx);
    if (PyValue_IsNull(idx_v)) {
        PyValue_CLOSE(z);
        return PyValue_NULL;
    }
    PyValue eargs[2];
    _PyValue_WindowPut(&eargs[0], PyValue_Borrow(z));
    _PyValue_WindowPut(&eargs[1], PyValue_Borrow(idx_v));
    PyValue en = _PyValue_Vectorcall(
        PyValue_FromObjectBorrow((PyObject *)&PyEnum_Type), eargs, 2, NULL);
    PyValue_CLOSE(idx_v);
    PyValue_CLOSE(z);
    return en;
}

static PyValue
mj_viter_snapshot_list_slice(PyValueBorrow seq_v, const PyValue *args,
                             Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    PyListObject *lst = (PyListObject *)PyValue_AsKnownObjectBorrow(seq_v);
    Py_ssize_t len = Py_SIZE(lst);
    Py_ssize_t st = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[0]));
    Py_ssize_t en = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[1]));
    int open_stop = (int)PyValue_InlineInt64(PyValue_Borrow(args[2]));
    if (st < 0) {
        st += len;
        if (st < 0) st = 0;
    }
    else if (st > len) {
        st = len;
    }
    if (open_stop) {
        en = len;
    }
    else if (en < 0) {
        en += len;
        if (en < 0) en = 0;
    }
    else if (en > len) {
        en = len;
    }
    Py_ssize_t n = (en > st) ? (en - st) : 0;
    PyObject *tup = PyTuple_New(n);
    if (tup == NULL) {
        return PyValue_NULL;
    }
    PyValue *src = lst->ob_item + st;
    PyValue *dst = ((PyTupleObject *)tup)->ob_item;
    for (Py_ssize_t i = 0; i < n; i++) {
        dst[i] = PyValue_DUP(PyValue_Borrow(src[i]));
    }
    return PyValue_FromObjectSteal(tup);
}

static PyValue
mj_viter_materialize_slice(PyValueBorrow seq_v, const PyValue *args,
                           Py_ssize_t nargs, PyObject *kwnames)
{
    (void)nargs;
    (void)kwnames;
    int64_t raw = PyValue_InlineInt64(PyValue_Borrow(args[0]));
    Py_ssize_t idx = (Py_ssize_t)(raw & MJ_VITER_IDX_MASK);
    int is_sliced = (raw & MJ_VITER_LEN2_BIT) != 0;
    if (is_sliced) {
        PyObject *it = mj_viter_advance_seq_iter(seq_v, idx);
        return it != NULL ? PyValue_FromObjectSteal(it) : PyValue_NULL;
    }
    Py_ssize_t stop_arg = (Py_ssize_t)PyValue_InlineInt64(PyValue_Borrow(args[1]));
    int open_stop = (int)PyValue_InlineInt64(PyValue_Borrow(args[2]));
    Py_ssize_t len = _PyValue_Size(seq_v);
    if (len < 0) {
        return PyValue_NULL;
    }
    Py_ssize_t stop;
    if (open_stop) {
        stop = len;
    }
    else {
        stop = (stop_arg < 0) ? (len + stop_arg) : stop_arg;
        if (stop < 0) stop = 0;
        if (stop > len) stop = len;
    }
    if (idx < 0) idx = 0;
    if (idx > stop) idx = stop;
    PyValue sl = _PyValue_SequenceGetSlice(seq_v, idx, stop);
    if (PyValue_IsNull(sl)) {
        return PyValue_NULL;
    }
    PyObject *it = _PyValue_GetIter(PyValue_Borrow(sl));
    PyValue_CLOSE(sl);
    if (it == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal(it);
}

static _PyJitRef
viter_neg_part(MJBlockEmit *be, _PyJitRef x)
{
    _PyJitRef mask = be_arith_i64(
        be, _PyJIT_OP_arith_Shr, x,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 63));
    return be_arith_i64(be, _PyJIT_OP_arith_And, x, mask);
}

static _PyJitRef
viter_clamp_pos(MJBlockEmit *be, _PyJitRef len_ref, int64_t bound)
{
    _PyJitRef b = _PyMethodJit_BeConst(be, _PyJIT_REP_I64, bound);
    _PyJitRef diff = be_arith_i64(be, _PyJIT_OP_arith_Sub, b, len_ref);
    return be_arith_i64(be, _PyJIT_OP_arith_Add, len_ref, viter_neg_part(be, diff));
}

static _PyJitRef
viter_clamp_neg(MJBlockEmit *be, _PyJitRef len_ref, int64_t bound)
{
    _PyJitRef sum = be_arith_i64(
        be, _PyJIT_OP_arith_Add, len_ref,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, bound));
    return be_arith_i64(be, _PyJIT_OP_arith_Sub, sum, viter_neg_part(be, sum));
}

/* Clamp a constant slice bound (start or stop) against len_ref in IR. */
static _PyJitRef
viter_emit_clamp_bound(MJBlockEmit *be, _PyJitRef len_ref, int64_t bound)
{
    if (bound == 0) {
        return _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0);
    }
    return bound > 0
        ? viter_clamp_pos(be, len_ref, bound)
        : viter_clamp_neg(be, len_ref, bound);
}

static inline int
viter_uses_capture_pair(const MJVirtualIterLoop *vl)
{
    return vl->kind == MJ_VITER_ZIP2 ||
           (vl->kind == MJ_VITER_ENUM && !vl->has_const_start);
}

/* Guard that it_slot holds an exact 2-tuple before reading Tuple_items. */
static int
viter_emit_guard_capture_pair(MJBlockEmit *be, int it_slot, int32_t fail_bid)
{
    _PyJitRef sv = _PyMethodJit_BeLoadHome(be, it_slot);
    if (_PyMethodJit_BeEmitGuard(
            be, _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_IsObject,
                                         _PyJIT_REP_BOOL, sv),
            fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     fail_bid) < 0) {
        return -1;
    }
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, sz,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, 2),
                     fail_bid) < 0) {
        return -1;
    }
    return 0;
}

static int
viter_emit_guard_viter_tag(MJBlockEmit *be, int cur_slot, int32_t fail_bid,
                           _PyJitRef *out_raw)
{
    _PyJitRef cur = _PyMethodJit_BeLoadHome(be, cur_slot);
    _PyJitRef is_vac = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_CursorIsVacant, _PyJIT_REP_BOOL, cur);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, is_vac,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0),
                     fail_bid) < 0) {
        return -1;
    }
    _PyJitRef raw = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_I64, cur);
    _PyJitRef bit = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64, raw,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 46));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, bit,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1),
                     fail_bid) < 0) {
        return -1;
    }
    if (out_raw != NULL) {
        *out_raw = raw;
    }
    return 0;
}

/* Emit type-guard accepting exact list / tuple / compact ASCII str / inline
 * range (depending on allow_str / allow_range). Branches to ok_bid or fail_bid. */
static int
viter_emit_seq_type_guard(MJMethod *m, uint32_t w, int32_t start_bid,
                          int seq_slot, int allow_str, int allow_range,
                          int32_t ok_bid, int32_t fail_bid)
{
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t str_bid = allow_str ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
    int32_t rng_bid = allow_range ? _PyMethodJit_NewBlock(m, -1, 0) : -1;
    if (tup_bid < 0 || (allow_str && str_bid < 0) || (allow_range && rng_bid < 0)) {
        return -1;
    }
    int32_t after_tup = allow_str ? str_bid : (allow_range ? rng_bid : fail_bid);
    int32_t after_str = allow_range ? rng_bid : fail_bid;

    /* List check */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, start_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, seq_slot);
    _PyJitRef is_obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IsObject, _PyJIT_REP_BOOL, sv);
    if (_PyMethodJit_BeEmitGuard(&be, is_obj, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_list = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, tp,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyList_Type));
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_list;
    be_block(&be)->succ[0] = ok_bid;
    be_block(&be)->succ[1] = tup_bid;

    /* Tuple check */
    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, seq_slot));
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    _PyJitRef is_tup = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL, ttp,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyTuple_Type));
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_tup;
    be_block(&be)->succ[0] = ok_bid;
    be_block(&be)->succ[1] = after_tup;

    if (allow_str) {
        _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef so = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            _PyMethodJit_BeLoadHome(&be, seq_slot));
        _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
            &be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyUnicode_Type),
                         after_str) < 0) {
            return -1;
        }
        if (be_guard_compact_ascii(&be, so, after_str) < 0) {
            return -1;
        }
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = ok_bid;
    }

    if (allow_range) {
        _PyMethodJit_BeInit(&be, m, rng_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef ro = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            _PyMethodJit_BeLoadHome(&be, seq_slot));
        _PyJitRef rtp = _PyMethodJit_BeLoadFieldCached(
            &be, ro, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, rtp,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)&PyRange_Type),
                         fail_bid) < 0) {
            return -1;
        }
        _PyJitRef rstart = _PyMethodJit_BeLoadAtOff(
            &be, ro, (int64_t)offsetof(_PyRangeObject, start), _PyJIT_REP_WORD);
        _PyJitRef rstep = _PyMethodJit_BeLoadAtOff(
            &be, ro, (int64_t)offsetof(_PyRangeObject, step), _PyJIT_REP_WORD);
        _PyJitRef rlen = _PyMethodJit_BeLoadAtOff(
            &be, ro, (int64_t)offsetof(_PyRangeObject, length), _PyJIT_REP_WORD);
        if (_PyMethodJit_BeEmitGuard(
                &be, _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_val_BothInlineInt,
                                              _PyJIT_REP_BOOL, rstart, rstep),
                fail_bid) < 0 ||
            _PyMethodJit_BeEmitGuard(
                &be, _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_val_BothInlineInt,
                                              _PyJIT_REP_BOOL, rlen, rlen),
                fail_bid) < 0)
        {
            return -1;
        }
        /* Decline virtualization for ranges whose length cannot fit in
         * the 45-bit virtual cursor index without overflowing on advance. */
        _PyJitRef rlen_i = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, rlen);
        if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, rlen_i,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK),
                         fail_bid) < 0) {
            return -1;
        }
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = ok_bid;
    }
    return m->failed ? -1 : 0;
}

static _PyJitRef
viter_load_seq_val(MJBlockEmit *be, int seq_slot, int pair_idx)
{
    _PyJitRef sv = _PyMethodJit_BeLoadHome(be, seq_slot);
    if (pair_idx < 0) {
        return sv;
    }
    _PyJitRef pv = _PyMethodJit_BeEmitUnary(
        be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    return _PyMethodJit_BeLoadFieldIndexed(
        be, pv, _PyMethodJit_BeConst(be, _PyJIT_REP_SIZE, pair_idx),
        _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
}

/* Emit a sequence element step for list/tuple/ASCII str/inline range.
 * Expects idx in idx_tpl (I64) and seq either directly in seq_slot
 * (pair_idx < 0) or at Tuple_items[pair_idx] of the owned 2-tuple in seq_slot.
 * Stores owned element into out_tpl (WORD) and jumps to cont_bid; jumps to
 * exhaust_bid when idx >= len, or fail_bid on unexpected type/overflow. */
static int
viter_emit_seq_step_ex(MJMethod *m, uint32_t w, int32_t bid,
                       int seq_slot, int pair_idx, int vid,
                       uint16_t idx_tpl, uint16_t out_tpl,
                       int32_t cont_bid, int32_t exhaust_bid, int32_t fail_bid)
{
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t str_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t rng_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (tup_bid < 0 || str_bid < 0 || rng_bid < 0) {
        return -1;
    }
    if (vid >= 0) {
        m->blocks[bid].viter_hdr_id = (int8_t)vid;
        m->blocks[tup_bid].viter_hdr_id = (int8_t)vid;
        m->blocks[str_bid].viter_hdr_id = (int8_t)vid;
        m->blocks[rng_bid].viter_hdr_id = (int8_t)vid;
    }

    /* List */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = viter_load_seq_val(&be, seq_slot, pair_idx);
    if (_PyMethodJit_BeEmitGuard(
            &be, _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_IsObject,
                                          _PyJIT_REP_BOOL, sv),
            fail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef idx = _PyMethodJit_BeLoadTpl(&be, idx_tpl, _PyJIT_REP_SIZE);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, idx, lsz, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le = _PyMethodJit_BeLoadFieldIndexed(
        &be, obj, idx, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreTpl(&be, out_tpl, _PyMethodJit_BeDup(&be, le));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = cont_bid;

    /* Tuple */
    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef tobj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        viter_load_seq_val(&be, seq_slot, pair_idx));
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, tobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    _PyJitRef tidx = _PyMethodJit_BeLoadTpl(&be, idx_tpl, _PyJIT_REP_SIZE);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, tobj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, tidx, tsz, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te = _PyMethodJit_BeLoadFieldIndexed(
        &be, tobj, tidx, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD);
    _PyMethodJit_BeStoreTpl(&be, out_tpl, _PyMethodJit_BeDup(&be, te));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = cont_bid;

    /* Compact ASCII str */
    _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sobj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        viter_load_seq_val(&be, seq_slot, pair_idx));
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, sobj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     rng_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(&be, sobj, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef sidx = _PyMethodJit_BeLoadTpl(&be, idx_tpl, _PyJIT_REP_SIZE);
    _PyJitRef slen = _PyMethodJit_BeLoadFieldCached(
        &be, sobj, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, sidx, slen, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef ch = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_obj_AsciiCharAt, _PyJIT_REP_WORD, sobj, sidx);
    _PyMethodJit_BeStoreTpl(&be, out_tpl, ch);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = cont_bid;

    /* Inline range */
    _PyMethodJit_BeInit(&be, m, rng_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef robj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        viter_load_seq_val(&be, seq_slot, pair_idx));
    _PyJitRef rtp = _PyMethodJit_BeLoadFieldCached(
        &be, robj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, rtp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyRange_Type),
                     fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rlen_w = _PyMethodJit_BeLoadAtOff(
        &be, robj, (int64_t)offsetof(_PyRangeObject, length), _PyJIT_REP_WORD);
    if (_PyMethodJit_BeEmitGuard(
            &be, _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_val_BothInlineInt,
                                          _PyJIT_REP_BOOL, rlen_w, rlen_w),
            fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rlen = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, rlen_w);
    _PyJitRef ridx = _PyMethodJit_BeLoadTpl(&be, idx_tpl, _PyJIT_REP_I64);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, ridx, rlen, exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef rstart_w = _PyMethodJit_BeLoadAtOff(
        &be, robj, (int64_t)offsetof(_PyRangeObject, start), _PyJIT_REP_WORD);
    _PyJitRef rstep_w = _PyMethodJit_BeLoadAtOff(
        &be, robj, (int64_t)offsetof(_PyRangeObject, step), _PyJIT_REP_WORD);
    if (_PyMethodJit_BeEmitGuard(
            &be, _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_val_BothInlineInt,
                                          _PyJIT_REP_BOOL, rstart_w, rstep_w),
            fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rstart = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, rstart_w);
    _PyJitRef rstep = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, rstep_w);
    _PyJitRef off = be_arith_i64(&be, _PyJIT_OP_arith_Mul, ridx, rstep);
    _PyJitRef rval = be_arith_i64(&be, _PyJIT_OP_arith_Add, rstart, off);
    if (be_guard_inline_i64(&be, rval, fail_bid) < 0) {
        return -1;
    }
    _PyJitRef rword = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, rval);
    _PyMethodJit_BeStoreTpl(&be, out_tpl, rword);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = cont_bid;
    return m->failed ? -1 : 0;
}

static int
viter_emit_adj_zip_prologue(MJMethod *m, uint32_t w, const MJVirtualIterLoop *vl,
                            int32_t check_bid, int32_t header_bid,
                            int32_t done_bid, int32_t bail_bid)
{
    MJBlockEmit be;
    /* Handle exact list and exact tuple:
     *   len <= 1 -> done_bid (0 allocs)
     *   tuple -> direct zero-copy
     *   list len == 2 -> LEN2_BIT zero-copy (100% mutation-safe)
     *   list len >= 3 && !seq_ref_in_body && refcnt == 1 -> direct zero-copy
     *   list len >= 3 shared -> 1-alloc tuple snapshot (vs 7 allocs!) */
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t list_ge2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t list_len2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t list_ge3_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t snap_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t snap_ok_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t direct_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (tup_bid < 0 || list_ge2_bid < 0 || list_len2_bid < 0 ||
        list_ge3_bid < 0 || snap_bid < 0 || snap_ok_bid < 0 ||
        direct_bid < 0 || err_bid < 0)
    {
        return -1;
    }
    uint16_t next_slot = 0, snap_tpl = 0;
    if (!special_try_alloc_tpl(m, &next_slot, 1, &snap_tpl)) {
        m->failed = 1;
        return -1;
    }

    _PyMethodJit_BeInit(&be, m, check_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, vl->seq1_slot);
    if (_PyMethodJit_BeEmitGuard(
            &be, _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_IsObject,
                                          _PyJIT_REP_BOOL, sv),
            bail_bid) < 0) {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef has_pairs = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1), lsz);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = has_pairs;
    be_block(&be)->succ[0] = list_ge2_bid;
    be_block(&be)->succ[1] = done_bid;

    _PyMethodJit_BeInit(&be, m, list_ge2_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef lo = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef lsz2 = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef is_len2 = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
        lsz2, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2));
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_len2;
    be_block(&be)->succ[0] = list_len2_bid;
    be_block(&be)->succ[1] = list_ge3_bid;

    _PyMethodJit_BeInit(&be, m, list_len2_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef l2v = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef l2cur = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE,
                             MJ_VITER_TAG_BIT | MJ_VITER_LEN2_BIT));
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, l2v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, l2cur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;

    _PyMethodJit_BeInit(&be, m, list_ge3_bid, w, MJ_FRAME_LIVE, NULL);
    if (!vl->seq_ref_in_body) {
        _PyJitRef l3o = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
            _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
        _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
            &be, l3o, (int64_t)offsetof(PyObject, ob_refcnt));
        _PyJitRef is_uniq = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Eq, _PyJIT_REP_BOOL,
            rc32, _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
        be_block(&be)->term = MJ_TERM_BRANCH;
        be_block(&be)->u.branch.cond = is_uniq;
        be_block(&be)->succ[0] = direct_bid;
        be_block(&be)->succ[1] = snap_bid;
    }
    else {
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = snap_bid;
    }

    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     bail_bid) < 0) {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef thas = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1), tsz);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = thas;
    be_block(&be)->succ[0] = direct_bid;
    be_block(&be)->succ[1] = done_bid;

    _PyMethodJit_BeInit(&be, m, direct_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef dv = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef dcur = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, dv);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, dcur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;

    _PyMethodJit_BeInit(&be, m, snap_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    MJBlock *sb = be_block(&be);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_call_CValue0;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 1;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&mj_viter_snapshot_list);
    sb->u.cases.call_args[1] = _PyMethodJit_BeLoadHome(&be, vl->seq1_slot);
    sb->succ[0] = snap_ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = (int16_t)snap_tpl;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, snap_ok_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef snap_v = _PyMethodJit_BeLoadTpl(&be, snap_tpl, _PyJIT_REP_WORD);
    _PyJitRef scur = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, snap_v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, scur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;

    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = vl->prologue_w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;
    return m->failed ? -1 : 0;
}

static int
viter_emit_slice_prologue(MJMethod *m, uint32_t w, const MJVirtualIterLoop *vl,
                          int32_t check_bid, int32_t header_bid,
                          int32_t done_bid, int32_t bail_bid)
{
    MJBlockEmit be;
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t str_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t snap_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t snap_ok_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t bounds_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (tup_bid < 0 || str_bid < 0 || snap_bid < 0 || snap_ok_bid < 0 ||
        err_bid < 0 || bounds_bid < 0 || init_bid < 0) {
        return -1;
    }
    uint16_t next_slot = 0, len_tpl = 0;
    if (!special_try_alloc_tpl(m, &next_slot, 3, &len_tpl)) {
        m->failed = 1;
        return -1;
    }
    uint16_t start_tpl = (uint16_t)(len_tpl + 1u);
    uint16_t snap_tpl = (uint16_t)(len_tpl + 2u);

    _PyMethodJit_BeInit(&be, m, check_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, vl->seq1_slot);
    if (_PyMethodJit_BeEmitGuard(
            &be, _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_IsObject,
                                          _PyJIT_REP_BOOL, sv),
            bail_bid) < 0) {
        return -1;
    }
    _PyJitRef lo = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, lsz,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 0),
                     done_bid) < 0) {
        return -1;
    }
    if (vl->seq_ref_in_body) {
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = snap_bid;
    }
    else {
        _PyJitRef rc32 = _PyMethodJit_BeLoadU32At(
            &be, lo, (int64_t)offsetof(PyObject, ob_refcnt));
        if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, rc32,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1),
                         snap_bid) < 0) {
            return -1;
        }
        _PyMethodJit_BeStoreTpl(&be, len_tpl, lsz);
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = bounds_bid;
    }

    /* Snapshot shared list slice into a single tuple (0 allocs if empty). */
    _PyMethodJit_BeInit(&be, m, snap_bid, w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef s_start_w = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_start));
    _PyJitRef s_stop_w = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_stop));
    _PyJitRef s_open_w = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->slice_open_stop));
    MJBlock *sb = be_block(&be);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_call_CValue3;
    sb->u.cases.call_nargs = 5;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 1;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeConst(
        &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&mj_viter_snapshot_list_slice);
    sb->u.cases.call_args[1] = _PyMethodJit_BeLoadHome(&be, vl->seq1_slot);
    sb->u.cases.call_args[2] = s_start_w;
    sb->u.cases.call_args[3] = s_stop_w;
    sb->u.cases.call_args[4] = s_open_w;
    sb->succ[0] = snap_ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = (int16_t)snap_tpl;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, snap_ok_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef snap_v = _PyMethodJit_BeLoadTpl(&be, snap_tpl, _PyJIT_REP_WORD);
    _PyJitRef snap_o = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, snap_v);
    _PyJitRef snap_sz = _PyMethodJit_BeLoadFieldCached(
        &be, snap_o, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Ne, snap_sz,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 0),
                     done_bid) < 0) {
        return -1;
    }
    _PyJitRef snap_cur = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE,
                             MJ_VITER_TAG_BIT | MJ_VITER_LEN2_BIT));
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, snap_v);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, snap_cur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;

    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = vl->prologue_w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;

    _PyMethodJit_BeInit(&be, m, tup_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&be, len_tpl,
        _PyMethodJit_BeLoadFieldCached(&be, to, _PyJIT_FIELD_Tuple_size,
                                       _PyJIT_REP_SIZE, -1));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = bounds_bid;

    _PyMethodJit_BeInit(&be, m, str_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     bail_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(&be, so, bail_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&be, len_tpl,
        _PyMethodJit_BeLoadFieldCached(&be, so, _PyJIT_FIELD_Unicode_length,
                                       _PyJIT_REP_SIZE, -1));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = bounds_bid;

    _PyMethodJit_BeInit(&be, m, bounds_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef slen = _PyMethodJit_BeLoadTpl(&be, len_tpl, _PyJIT_REP_I64);
    _PyJitRef st = viter_emit_clamp_bound(&be, slen, vl->const_start);
    _PyJitRef en = vl->slice_open_stop
        ? slen : viter_emit_clamp_bound(&be, slen, vl->const_stop);
    _PyMethodJit_BeStoreTpl(&be, start_tpl, st);
    _PyJitRef non_empty = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Lt, _PyJIT_REP_BOOL, st, en);
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = non_empty;
    be_block(&be)->succ[0] = init_bid;
    be_block(&be)->succ[1] = done_bid;

    _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv_dup = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
    _PyJitRef st_i = _PyMethodJit_BeLoadTpl(&be, start_tpl, _PyJIT_REP_I64);
    _PyJitRef tagged = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Or, _PyJIT_REP_SIZE, st_i,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
    _PyJitRef cur = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, tagged);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, sv_dup);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = header_bid;
    return m->failed ? -1 : 0;
}

int
_PyMethodSpecial_ExpandVirtualIterPrologue(MJMethod *m, uint32_t w)
{
    int vid = m->winfo[w].viter_id;
    assert(vid >= 0 && vid < m->nviter_loops);
    MJVirtualIterLoop *vl = &m->viters[vid];
    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t bail_bid = _PyMethodJit_GetInterpretBlock(m, vl->prologue_w);
    int32_t header_bid = _PyMethodJit_TargetWordBlock(m, vl->for_w);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, vl->done_w);
    if (bail_bid < 0 || header_bid < 0 || done_bid < 0) {
        return -1;
    }
    vl->header_bid = header_bid;
    vl->done_bid = done_bid;

    int32_t check_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (check_bid < 0) {
        return -1;
    }
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    if (vl->kind != MJ_VITER_SLICE) {
        int need_b = vl->is_builtin_fn ||
            (vl->kind == MJ_VITER_ENUM_ADJ_ZIP && vl->is_builtin_fn2);
        if (_PyMethodJit_EmitBakedGlobalGuards(&be, need_b, _PyJIT_NO_REF, bail_bid) < 0) {
            return -1;
        }
    }
    uint16_t enum_start_tpl = 0;
    if (vl->kind == MJ_VITER_ENUM && !vl->has_const_start) {
        uint16_t next_slot = 0;
        if (!special_try_alloc_tpl(m, &next_slot, 1, &enum_start_tpl)) {
            m->failed = 1;
            return -1;
        }
        _PyJitRef st = _PyMethodJit_BeLoadHome(&be, vl->start_slot);
        if (_PyMethodJit_BeEmitGuard(
                &be, _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_val_BothInlineInt,
                                              _PyJIT_REP_BOOL, st, st),
                bail_bid) < 0) {
            return -1;
        }
        /* Capture validated inline int start before any allocation or guard. */
        _PyMethodJit_BeStoreTpl(&be, enum_start_tpl, st);
    }
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = check_bid;

    if (vl->kind == MJ_VITER_ENUM) {
        if (vl->has_const_start) {
            int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
            if (init_bid < 0 ||
                viter_emit_seq_type_guard(m, w, check_bid, vl->seq1_slot, 1, 1,
                                          init_bid, bail_bid) < 0) {
                return -1;
            }
            _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
            _PyJitRef sv = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
            _PyJitRef cur = _PyMethodJit_BeEmitUnary(
                &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD,
                _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
            _PyMethodJit_BeStoreHome(&be, vl->it_slot, sv);
            _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
            be_block(&be)->term = MJ_TERM_JUMP;
            be_block(&be)->succ[0] = header_bid;
            return m->failed ? -1 : 0;
        }
        /* Capture both seq1 and dynamic start into an owned immutable
         * 2-tuple in vl->it_slot so mutating start_slot via frame.f_locals or
         * rebinding never alters virtual enumerate or materialization. */
        int32_t alloc_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (alloc_bid < 0 || init_bid < 0 || err_bid < 0 ||
            viter_emit_seq_type_guard(m, w, check_bid, vl->seq1_slot, 1, 1,
                                      alloc_bid, bail_bid) < 0) {
            return -1;
        }
        uint16_t next_slot = (uint16_t)(enum_start_tpl + 1u), pair_tpl = 0;
        if (!special_try_alloc_tpl(m, &next_slot, 1, &pair_tpl)) {
            m->failed = 1;
            return -1;
        }
        _PyMethodJit_BeInit(&be, m, alloc_bid, w, MJ_FRAME_LIVE, NULL);
        _PyMethodJit_BePublishIp(&be);
        MJBlock *ab = be_block(&be);
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
        ab->u.cases.call_nargs = 1;
        ab->u.cases.ncases = 2;
        ab->u.cases.drain_after = 0;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.call_args[0] = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
        ab->succ[0] = init_bid;
        ab->succ[1] = err_bid;
        ab->u.cases.payload_slot[0] = (int16_t)pair_tpl;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;

        MJBlock *eb = &m->blocks[err_bid];
        eb->term = MJ_TERM_EXIT_RAISE;
        eb->u.exit_raise.word = vl->prologue_w;
        eb->u.exit_raise.entry = 0;
        eb->u.exit_raise.use_frame_ip = 0;

        _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef pair = _PyMethodJit_BeLoadTpl(&be, pair_tpl, _PyJIT_REP_WORD);
        _PyJitRef pv = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, pair);
        _PyJitRef s1 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
        _PyJitRef st_cap = _PyMethodJit_BeLoadTpl(&be, enum_start_tpl, _PyJIT_REP_WORD);
        _PyMethodJit_BeInitField(&be, pv, _PyJIT_FIELD_Tuple_items, 0, s1);
        _PyMethodJit_BeInitField(&be, pv, _PyJIT_FIELD_Tuple_items, 1, st_cap);
        _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_obj_TupleTrack, _PyJIT_REP_NONE, pv);
        _PyJitRef cur = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
        _PyMethodJit_BeStoreHome(&be, vl->it_slot, pair);
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
        _PyMethodOpt_BlockSetTermJump(m, init_bid, header_bid);
        return m->failed ? -1 : 0;
    }

    if (vl->kind == MJ_VITER_ZIP2) {
        int32_t check2_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t alloc_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
        int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (check2_bid < 0 || alloc_bid < 0 || init_bid < 0 || err_bid < 0 ||
            viter_emit_seq_type_guard(m, w, check_bid, vl->seq1_slot, 1, 1,
                                      check2_bid, bail_bid) < 0 ||
            viter_emit_seq_type_guard(m, w, check2_bid, vl->seq2_slot, 1, 1,
                                      alloc_bid, bail_bid) < 0) {
            return -1;
        }
        uint16_t next_slot = 0, pair_tpl = 0;
        if (!special_try_alloc_tpl(m, &next_slot, 1, &pair_tpl)) {
            m->failed = 1;
            return -1;
        }
        /* Capture both seq1 and seq2 into an owned 2-tuple in vl->it_slot
         * so mutating seq2_slot via frame.f_locals or rebinding never alters
         * virtual iteration or materialization. */
        _PyMethodJit_BeInit(&be, m, alloc_bid, w, MJ_FRAME_LIVE, NULL);
        _PyMethodJit_BePublishIp(&be);
        MJBlock *ab = be_block(&be);
        ab->term = MJ_TERM_CASES;
        ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
        ab->u.cases.call_nargs = 1;
        ab->u.cases.ncases = 2;
        ab->u.cases.drain_after = 0;
        ab->u.cases.call_out_slot = _PyJIT_NO_REF;
        ab->u.cases.call_args[0] = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
        ab->succ[0] = init_bid;
        ab->succ[1] = err_bid;
        ab->u.cases.payload_slot[0] = (int16_t)pair_tpl;
        ab->u.cases.payload_slot[1] = -1;
        ab->u.cases.second_slot[0] = -1;
        ab->u.cases.second_slot[1] = -1;

        MJBlock *eb = &m->blocks[err_bid];
        eb->term = MJ_TERM_EXIT_RAISE;
        eb->u.exit_raise.word = vl->prologue_w;
        eb->u.exit_raise.entry = 0;
        eb->u.exit_raise.use_frame_ip = 0;

        _PyMethodJit_BeInit(&be, m, init_bid, w, MJ_FRAME_LIVE, NULL);
        _PyJitRef pair = _PyMethodJit_BeLoadTpl(&be, pair_tpl, _PyJIT_REP_WORD);
        _PyJitRef pv = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, pair);
        _PyJitRef s1 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq1_slot));
        _PyJitRef s2 = _PyMethodJit_BeDup(&be, _PyMethodJit_BeLoadHome(&be, vl->seq2_slot));
        _PyMethodJit_BeInitField(&be, pv, _PyJIT_FIELD_Tuple_items, 0, s1);
        _PyMethodJit_BeInitField(&be, pv, _PyJIT_FIELD_Tuple_items, 1, s2);
        _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_obj_TupleTrack, _PyJIT_REP_NONE, pv);
        _PyJitRef cur = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
        _PyMethodJit_BeStoreHome(&be, vl->it_slot, pair);
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot, cur);
        _PyMethodOpt_BlockSetTermJump(m, init_bid, header_bid);
        return m->failed ? -1 : 0;
    }

    if (vl->kind == MJ_VITER_ADJ_ZIP || vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        return viter_emit_adj_zip_prologue(
            m, w, vl, check_bid, header_bid, done_bid, bail_bid);
    }
    return viter_emit_slice_prologue(
        m, w, vl, check_bid, header_bid, done_bid, bail_bid);
}

/* Emit a cold materialization trampoline for vl that replaces (it_slot, cur_slot)
 * with a real Python iterator before jumping to target_exit_bid. */
static int32_t
viter_emit_materialize_tramp(MJMethod *m, int vid, const MJVirtualIterLoop *vl,
                             uint32_t exit_w, int32_t target_exit_bid)
{
    int32_t entry_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t call_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t ok_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (entry_bid < 0 || call_bid < 0 || ok_bid < 0 || err_bid < 0) {
        return -1;
    }
    m->blocks[entry_bid].viter_mat_id = (int8_t)vid;
    m->blocks[call_bid].viter_mat_id = (int8_t)vid;
    uint16_t next_slot = 0, mat_tpl = 0;
    if (!special_try_alloc_tpl(m, &next_slot, 1, &mat_tpl)) {
        m->failed = 1;
        return -1;
    }

    /* Guard: only materialize if cur_slot still carries MJ_VITER_TAG_BIT
     * (and for pair-captured viters, it_slot is an exact 2-tuple). */
    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, entry_bid, exit_w, MJ_FRAME_LIVE, NULL);
    if (viter_emit_guard_viter_tag(&be, vl->cur_slot, target_exit_bid, NULL) < 0) {
        return -1;
    }
    if (viter_uses_capture_pair(vl) &&
        viter_emit_guard_capture_pair(&be, vl->it_slot, target_exit_bid) < 0) {
        return -1;
    }
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = call_bid;

    /* Call the appropriate materializer via _PyJIT_OP_call_CValue2 / 3. */
    _PyMethodJit_BeInit(&be, m, call_bid, exit_w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    _PyJitRef cur2 = _PyMethodJit_BeLoadHome(&be, vl->cur_slot);
    _PyJitRef raw2 = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_I64, cur2);
    _PyJitRef idx = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, raw2,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK));
    _PyJitRef idx_w = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, idx);
    _PyJitRef seq_w = _PyMethodJit_BeLoadHome(&be, vl->it_slot);

    MJBlock *cb = be_block(&be);
    cb->term = MJ_TERM_CASES;
    cb->u.cases.ncases = 2;
    cb->u.cases.drain_after = 1;
    cb->u.cases.call_out_slot = _PyJIT_NO_REF;
    cb->succ[0] = ok_bid;
    cb->succ[1] = err_bid;
    cb->u.cases.payload_slot[0] = (int16_t)mat_tpl;
    cb->u.cases.payload_slot[1] = -1;
    cb->u.cases.second_slot[0] = -1;
    cb->u.cases.second_slot[1] = -1;

    if (vl->kind == MJ_VITER_ENUM) {
        _PyJitRef enum_seq_w = vl->has_const_start
            ? seq_w : viter_load_seq_val(&be, vl->it_slot, 0);
        _PyJitRef start_w = vl->has_const_start
            ? _PyMethodJit_BeEmitUnary(
                  &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD,
                  _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_start))
            : viter_load_seq_val(&be, vl->it_slot, 1);
        cb->u.cases.call_op = _PyJIT_OP_call_CValue2;
        cb->u.cases.call_nargs = 4;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&mj_viter_materialize_enum);
        cb->u.cases.call_args[1] = enum_seq_w;
        cb->u.cases.call_args[2] = idx_w;
        cb->u.cases.call_args[3] = start_w;
    }
    else if (vl->kind == MJ_VITER_ZIP2) {
        cb->u.cases.call_op = _PyJIT_OP_call_CValue1;
        cb->u.cases.call_nargs = 3;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&mj_viter_materialize_zip2);
        cb->u.cases.call_args[1] = seq_w;
        cb->u.cases.call_args[2] = idx_w;
    }
    else if (vl->kind == MJ_VITER_ADJ_ZIP || vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        _PyJitRef is_en = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64,
                                 vl->kind == MJ_VITER_ENUM_ADJ_ZIP ? 1 : 0));
        cb->u.cases.call_op = _PyJIT_OP_call_CValue2;
        cb->u.cases.call_nargs = 4;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&mj_viter_materialize_adj_zip);
        cb->u.cases.call_args[1] = seq_w;
        cb->u.cases.call_args[2] = idx_w;
        cb->u.cases.call_args[3] = is_en;
    }
    else {
        _PyJitRef raw_w = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, raw2);
        _PyJitRef stop_w = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_stop));
        _PyJitRef open_w = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->slice_open_stop));
        cb->u.cases.call_op = _PyJIT_OP_call_CValue3;
        cb->u.cases.call_nargs = 5;
        cb->u.cases.call_args[0] = _PyMethodJit_BeConst(
            &be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&mj_viter_materialize_slice);
        cb->u.cases.call_args[1] = seq_w;
        cb->u.cases.call_args[2] = raw_w;
        cb->u.cases.call_args[3] = stop_w;
        cb->u.cases.call_args[4] = open_w;
    }

    /* Install materialized real iterator, clear cur_slot, close old it_slot. */
    _PyMethodJit_BeInit(&be, m, ok_bid, exit_w, MJ_FRAME_LIVE, NULL);
    _PyJitRef mat_it = _PyMethodJit_BeLoadTpl(&be, mat_tpl, _PyJIT_REP_WORD);
    _PyJitRef old_it = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, mat_it);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
                             _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0));
    _PyMethodJit_BeClose(&be, old_it);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = target_exit_bid;

    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = exit_w;
    /* Only attach ROP_POINT_ForIter_Failed when raising at vl->for_w;
     * body exit words use generic raise ingress (0) to avoid mismatched
     * checkpoint metadata. */
    eb->u.exit_raise.entry = (exit_w == vl->for_w) ? ROP_POINT_ForIter_Failed : 0;
    eb->u.exit_raise.use_frame_ip = 0;
    return entry_bid;
}

typedef struct {
    uint32_t w;
    int32_t step_bid;
    int32_t body_bid;
    int32_t exhaust_bid;
    int32_t mat_for_bid;
    int32_t err_bid;
    uint16_t idx_tpl;
    uint16_t raw_tpl;
    uint16_t e0_tpl;
    uint16_t e1_tpl;
    uint16_t tup_tpl;
} MJViterHdrCtx;

static int
viter_emit_enum_header(MJMethod *m, int vid, const MJVirtualIterLoop *vl,
                       const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t ovf_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (pub_bid < 0 || ovf_bid < 0 ||
        viter_emit_seq_step_ex(m, hc->w, hc->step_bid, vl->it_slot,
                               vl->has_const_start ? -1 : 0, vid,
                               hc->idx_tpl, hc->e1_tpl,
                               pub_bid, hc->exhaust_bid, hc->mat_for_bid) < 0) {
        return -1;
    }
    m->blocks[pub_bid].viter_hdr_id = (int8_t)vid;
    m->blocks[ovf_bid].viter_hdr_id = (int8_t)vid;
    _PyMethodJit_BeInit(&be, m, ovf_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, _PyMethodJit_BeLoadTpl(&be, hc->e1_tpl, _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->mat_for_bid;

    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef si = _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_I64);
    _PyJitRef st_i;
    if (vl->has_const_start) {
        st_i = _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, vl->const_start);
    }
    else {
        /* Load captured immutable start from it_slot 2-tuple (never start_slot). */
        _PyJitRef st_w = viter_load_seq_val(&be, vl->it_slot, 1);
        if (_PyMethodJit_BeEmitGuard(
                &be, _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_val_BothInlineInt,
                                              _PyJIT_REP_BOOL, st_w, st_w),
                ovf_bid) < 0) {
            return -1;
        }
        st_i = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_IntIndex, _PyJIT_REP_I64, st_w);
    }
    _PyJitRef cnt = be_arith_i64(&be, _PyJIT_OP_arith_Add, st_i, si);
    if (be_guard_inline_i64(&be, cnt, ovf_bid) < 0) {
        return -1;
    }
    _PyJitRef cnt_w = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD, cnt);
    _PyJitRef next_i = be_arith_i64(
        &be, _PyJIT_OP_arith_Add, si,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef next_raw = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Or, _PyJIT_REP_SIZE, next_i,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
    _PyJitRef next_cur = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, next_raw);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, next_cur);
    _PyJitRef elem = _PyMethodJit_BeLoadTpl(&be, hc->e1_tpl, _PyJIT_REP_WORD);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, cnt_w);
    _PyMethodJit_BeClose(&be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, elem);
    _PyMethodJit_BeClose(&be, old1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
    return m->failed ? -1 : 0;
}

static int
viter_emit_zip2_header(MJMethod *m, int vid, const MJVirtualIterLoop *vl,
                       const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t step2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t exhaust2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t fail2_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (step2_bid < 0 || exhaust2_bid < 0 || fail2_bid < 0 || pub_bid < 0) {
        return -1;
    }
    if (viter_emit_seq_step_ex(m, hc->w, hc->step_bid, vl->it_slot, 0, vid,
                               hc->idx_tpl, hc->e0_tpl,
                               step2_bid, hc->exhaust_bid, hc->mat_for_bid) < 0 ||
        viter_emit_seq_step_ex(m, hc->w, step2_bid, vl->it_slot, 1, vid,
                               hc->idx_tpl, hc->e1_tpl,
                               pub_bid, exhaust2_bid, fail2_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, exhaust2_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->exhaust_bid;

    _PyMethodJit_BeInit(&be, m, fail2_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->mat_for_bid;

    if (vl->has_unpack2) {
        _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef si = _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_I64);
        _PyJitRef next_i = be_arith_i64(
            &be, _PyJIT_OP_arith_Add, si,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
        _PyJitRef next_raw = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_Or, _PyJIT_REP_SIZE, next_i,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
        _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
            _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_TagIndex,
                                     _PyJIT_REP_WORD, next_raw));
        _PyJitRef v0 = _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD);
        _PyJitRef v1 = _PyMethodJit_BeLoadTpl(&be, hc->e1_tpl, _PyJIT_REP_WORD);
        _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, v0);
        _PyMethodJit_BeClose(&be, old0);
        _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, v1);
        _PyMethodJit_BeClose(&be, old1);
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = hc->body_bid;
        return m->failed ? -1 : 0;
    }

    int32_t fill_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t alloc_err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fill_bid < 0 || alloc_err_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    MJBlock *ab = be_block(&be);
    ab->term = MJ_TERM_CASES;
    ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
    ab->u.cases.call_nargs = 1;
    ab->u.cases.ncases = 2;
    ab->u.cases.drain_after = 0;
    ab->u.cases.call_out_slot = _PyJIT_NO_REF;
    ab->u.cases.call_args[0] = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
    ab->succ[0] = fill_bid;
    ab->succ[1] = alloc_err_bid;
    ab->u.cases.payload_slot[0] = (int16_t)hc->tup_tpl;
    ab->u.cases.payload_slot[1] = -1;
    ab->u.cases.second_slot[0] = -1;
    ab->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, alloc_err_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeCloseEx(&be, _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD), 1);
    _PyMethodJit_BeCloseEx(&be, _PyMethodJit_BeLoadTpl(&be, hc->e1_tpl, _PyJIT_REP_WORD), 1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->err_bid;

    _PyMethodJit_BeInit(&be, m, fill_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef t = _PyMethodJit_BeLoadTpl(&be, hc->tup_tpl, _PyJIT_REP_WORD);
    _PyJitRef tv = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, t);
    _PyMethodJit_BeInitField(&be, tv, _PyJIT_FIELD_Tuple_items, 0,
        _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD));
    _PyMethodJit_BeInitField(&be, tv, _PyJIT_FIELD_Tuple_items, 1,
        _PyMethodJit_BeLoadTpl(&be, hc->e1_tpl, _PyJIT_REP_WORD));
    _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_obj_TupleTrack, _PyJIT_REP_NONE, tv);
    _PyJitRef si = _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_I64);
    _PyJitRef next_i = be_arith_i64(
        &be, _PyJIT_OP_arith_Add, si,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef next_raw = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Or, _PyJIT_REP_SIZE, next_i,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_TagIndex,
                                 _PyJIT_REP_WORD, next_raw));
    _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
    _PyMethodJit_BeStoreHome(&be, vl->item_slot, t);
    _PyMethodJit_BeClose(&be, old_item);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
    return m->failed ? -1 : 0;
}

static int
viter_emit_adj_zip_header(MJMethod *m, const MJVirtualIterLoop *vl, const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t tup_step_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t adv_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t adv_len2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t adv_norm_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (tup_step_bid < 0 || adv_bid < 0 || adv_len2_bid < 0 ||
        adv_norm_bid < 0 || pub_bid < 0)
    {
        return -1;
    }

    _PyMethodJit_BeInit(&be, m, hc->step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef sv = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, sv);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     tup_step_bid) < 0) {
        return -1;
    }
    _PyJitRef ti = _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_SIZE);
    _PyJitRef ti1 = be_arith_i64(&be, _PyJIT_OP_arith_Add, ti,
                                 _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, ti1, tsz, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef te0 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, obj, ti, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD));
    _PyJitRef te1 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, obj, ti1, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD));
    _PyMethodJit_BeStoreTpl(&be, hc->e0_tpl, te0);
    _PyMethodJit_BeStoreTpl(&be, hc->e1_tpl, te1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = adv_bid;

    _PyMethodJit_BeInit(&be, m, tup_step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef lo = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, vl->it_slot));
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     hc->mat_for_bid) < 0) {
        return -1;
    }
    _PyJitRef li = _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_SIZE);
    _PyJitRef li1 = be_arith_i64(&be, _PyJIT_OP_arith_Add, li,
                                 _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, li1, lsz, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyJitRef le0 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, lo, li, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD));
    _PyJitRef le1 = _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, lo, li1, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD));
    _PyMethodJit_BeStoreTpl(&be, hc->e0_tpl, le0);
    _PyMethodJit_BeStoreTpl(&be, hc->e1_tpl, le1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = adv_bid;

    _PyMethodJit_BeInit(&be, m, adv_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef rcur = _PyMethodJit_BeLoadTpl(&be, hc->raw_tpl, _PyJIT_REP_I64);
    _PyJitRef is_l2 = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, rcur,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_LEN2_BIT));
    _PyJitRef is_l2_b = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Ne, _PyJIT_REP_BOOL, is_l2,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0));
    be_block(&be)->term = MJ_TERM_BRANCH;
    be_block(&be)->u.branch.cond = is_l2_b;
    be_block(&be)->succ[0] = adv_len2_bid;
    be_block(&be)->succ[1] = adv_norm_bid;

    _PyMethodJit_BeInit(&be, m, adv_len2_bid, hc->w, MJ_FRAME_LIVE, NULL);
    int64_t empty_tup_w = (int64_t)_PyValue_Word(
        PyValue_FromObjectBorrow((PyObject *)&_Py_SINGLETON(tuple_empty)));
    _PyJitRef old_l2 = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, empty_tup_w));
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT)));
    _PyMethodJit_BeClose(&be, old_l2);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

    _PyMethodJit_BeInit(&be, m, adv_norm_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef ni = be_arith_i64(&be, _PyJIT_OP_arith_Add,
        _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_I64),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyJitRef nraw = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Or, _PyJIT_REP_SIZE, ni,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, MJ_VITER_TAG_BIT));
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_TagIndex,
                                 _PyJIT_REP_WORD, nraw));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

    if (vl->kind == MJ_VITER_ADJ_ZIP && vl->has_unpack2) {
        _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef v0 = _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD);
        _PyJitRef v1 = _PyMethodJit_BeLoadTpl(&be, hc->e1_tpl, _PyJIT_REP_WORD);
        _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, v0);
        _PyMethodJit_BeClose(&be, old0);
        _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, v1);
        _PyMethodJit_BeClose(&be, old1);
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = hc->body_bid;
        return m->failed ? -1 : 0;
    }

    int32_t fill_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t alloc_err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (fill_bid < 0 || alloc_err_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BePublishIp(&be);
    MJBlock *ab = be_block(&be);
    ab->term = MJ_TERM_CASES;
    ab->u.cases.call_op = _PyJIT_OP_obj_AllocTuple;
    ab->u.cases.call_nargs = 1;
    ab->u.cases.ncases = 2;
    ab->u.cases.drain_after = 0;
    ab->u.cases.call_out_slot = _PyJIT_NO_REF;
    ab->u.cases.call_args[0] = _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2);
    ab->succ[0] = fill_bid;
    ab->succ[1] = alloc_err_bid;
    ab->u.cases.payload_slot[0] = (int16_t)hc->tup_tpl;
    ab->u.cases.payload_slot[1] = -1;
    ab->u.cases.second_slot[0] = -1;
    ab->u.cases.second_slot[1] = -1;

    _PyMethodJit_BeInit(&be, m, alloc_err_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeCloseEx(&be, _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD), 1);
    _PyMethodJit_BeCloseEx(&be, _PyMethodJit_BeLoadTpl(&be, hc->e1_tpl, _PyJIT_REP_WORD), 1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->err_bid;

    _PyMethodJit_BeInit(&be, m, fill_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef t = _PyMethodJit_BeLoadTpl(&be, hc->tup_tpl, _PyJIT_REP_WORD);
    _PyJitRef tv = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, t);
    _PyMethodJit_BeInitField(&be, tv, _PyJIT_FIELD_Tuple_items, 0,
        _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD));
    _PyMethodJit_BeInitField(&be, tv, _PyJIT_FIELD_Tuple_items, 1,
        _PyMethodJit_BeLoadTpl(&be, hc->e1_tpl, _PyJIT_REP_WORD));
    _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_obj_TupleTrack, _PyJIT_REP_NONE, tv);
    if (vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        _PyJitRef i_w = _PyMethodJit_BeEmitUnary(
            &be, _PyJIT_OP_val_FromInlineInt, _PyJIT_REP_WORD,
            _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_I64));
        _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, i_w);
        _PyMethodJit_BeClose(&be, old0);
        _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
        _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, t);
        _PyMethodJit_BeClose(&be, old1);
    }
    else {
        _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
        _PyMethodJit_BeStoreHome(&be, vl->item_slot, t);
        _PyMethodJit_BeClose(&be, old_item);
    }
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
    return m->failed ? -1 : 0;
}

static int
viter_emit_slice_header(MJMethod *m, const MJVirtualIterLoop *vl, const MJViterHdrCtx *hc)
{
    MJBlockEmit be;
    int32_t tup_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t str_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t pub_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (tup_bid < 0 || str_bid < 0 || pub_bid < 0) {
        return -1;
    }

    _PyMethodJit_BeInit(&be, m, hc->step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef lo = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, vl->it_slot));
    _PyJitRef ltp = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ltp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyList_Type),
                     tup_bid) < 0) {
        return -1;
    }
    _PyJitRef li = _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_I64);
    _PyJitRef lsz = _PyMethodJit_BeLoadFieldCached(
        &be, lo, _PyJIT_FIELD_List_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef lstop = vl->slice_open_stop
        ? lsz : viter_emit_clamp_bound(&be, lsz, vl->const_stop);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, li, lstop, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&be, hc->e0_tpl, _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, lo, li, _PyJIT_FIELD_List_items, _PyJIT_REP_WORD)));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

    _PyMethodJit_BeInit(&be, m, tup_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef to = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, vl->it_slot));
    _PyJitRef ttp = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, ttp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     str_bid) < 0) {
        return -1;
    }
    _PyJitRef ti = _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_I64);
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, to, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    _PyJitRef tstop;
    if (vl->slice_open_stop) {
        tstop = tsz;
    }
    else {
        /* If LEN2_BIT is set, it_slot is an already-sliced tuple snapshot so
         * stop is tsz directly; otherwise clamp vl->const_stop against tsz. */
        _PyJitRef clamped = viter_emit_clamp_bound(&be, tsz, vl->const_stop);
        _PyJitRef sbit = _PyMethodJit_BeEmitBinop(
            &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64,
            _PyMethodJit_BeLoadTpl(&be, hc->raw_tpl, _PyJIT_REP_I64),
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_LEN2_BIT));
        _PyJitRef smask = be_arith_i64(
            &be, _PyJIT_OP_arith_Sub,
            _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 0),
            be_arith_i64(&be, _PyJIT_OP_arith_Shr, sbit,
                         _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 45)));
        _PyJitRef sdiff = be_arith_i64(&be, _PyJIT_OP_arith_Sub, tsz, clamped);
        tstop = be_arith_i64(&be, _PyJIT_OP_arith_Add, clamped,
                             be_arith_i64(&be, _PyJIT_OP_arith_And, sdiff, smask));
    }
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, ti, tstop, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&be, hc->e0_tpl, _PyMethodJit_BeDup(&be,
        _PyMethodJit_BeLoadFieldIndexed(&be, to, ti, _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD)));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

    _PyMethodJit_BeInit(&be, m, str_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef so = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        _PyMethodJit_BeLoadHome(&be, vl->it_slot));
    _PyJitRef stp = _PyMethodJit_BeLoadFieldCached(
        &be, so, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, stp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyUnicode_Type),
                     hc->mat_for_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(&be, so, hc->mat_for_bid) < 0) {
        return -1;
    }
    _PyJitRef si = _PyMethodJit_BeLoadTpl(&be, hc->idx_tpl, _PyJIT_REP_I64);
    _PyJitRef slen = _PyMethodJit_BeLoadFieldCached(
        &be, so, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_SIZE, -1);
    _PyJitRef sstop = vl->slice_open_stop
        ? slen : viter_emit_clamp_bound(&be, slen, vl->const_stop);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, si, sstop, hc->exhaust_bid) < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(&be, hc->e0_tpl,
        _PyMethodJit_BeEmitBinop(&be, _PyJIT_OP_obj_AsciiCharAt, _PyJIT_REP_WORD, so, si));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = pub_bid;

    _PyMethodJit_BeInit(&be, m, pub_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef praw = be_arith_i64(
        &be, _PyJIT_OP_arith_Add,
        _PyMethodJit_BeLoadTpl(&be, hc->raw_tpl, _PyJIT_REP_I64),
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot,
        _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_TagIndex, _PyJIT_REP_WORD, praw));
    _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
    _PyMethodJit_BeStoreHome(&be, vl->item_slot,
        _PyMethodJit_BeLoadTpl(&be, hc->e0_tpl, _PyJIT_REP_WORD));
    _PyMethodJit_BeClose(&be, old_item);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
    return m->failed ? -1 : 0;
}

/* Emit cold in-unit _PyRop_SlotStep fallback for when a virtual iterator
 * loop's (it_slot, cur_slot) holds a real materialized iterator (cur_slot is
 * vacant, e.g. after a mid-loop Jump.Warm / eval_breaker materialization).
 * Keeps the remaining iterations inside the compiled unit without ping-ponging
 * to the interpreter on every step. */
static int32_t
viter_emit_slot_fallback(MJMethod *m, const MJVirtualIterLoop *vl,
                         const MJViterHdrCtx *hc, int32_t interp_for)
{
    int32_t slot_step_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t slot_item_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t slot_end_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (slot_step_bid < 0 || slot_item_bid < 0 || slot_end_bid < 0) {
        return -1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, slot_step_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef it_v = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    if (_PyMethodJit_BeEmitGuard(
            &be, _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_IsObject,
                                          _PyJIT_REP_BOOL, it_v),
            interp_for) < 0)
    {
        return -1;
    }
    _PyMethodJit_BePublishIp(&be);
    MJBlock *sb = be_block(&be);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_SlotStep;
    sb->u.cases.call_nargs = 3;
    sb->u.cases.ncases = 3;
    sb->u.cases.drain_after = 1;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeThread(&be);
    sb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&be);
    sb->u.cases.call_args[2] = it_v;
    sb->succ[0] = slot_item_bid;
    sb->succ[1] = slot_end_bid;
    sb->succ[2] = hc->err_bid;
    sb->u.cases.payload_slot[0] = (int16_t)hc->tup_tpl;
    sb->u.cases.payload_slot[1] = (int16_t)hc->tup_tpl;
    sb->u.cases.payload_slot[2] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;
    sb->u.cases.second_slot[2] = -1;

    _PyMethodJit_BeInit(&be, m, slot_end_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyMethodJit_BeClose(&be, _PyMethodJit_BeLoadTpl(&be, hc->tup_tpl, _PyJIT_REP_WORD));
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->exhaust_bid;

    if (!vl->has_unpack2) {
        _PyMethodJit_BeInit(&be, m, slot_item_bid, hc->w, MJ_FRAME_LIVE, NULL);
        _PyJitRef item = _PyMethodJit_BeLoadTpl(&be, hc->tup_tpl, _PyJIT_REP_WORD);
        _PyJitRef old_item = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
        _PyMethodJit_BeStoreHome(&be, vl->item_slot, item);
        _PyMethodJit_BeClose(&be, old_item);
        be_block(&be)->term = MJ_TERM_JUMP;
        be_block(&be)->succ[0] = hc->body_bid;
        return m->failed ? -1 : slot_step_bid;
    }

    int32_t interp_unpack = _PyMethodJit_GetInterpretBlock(m, vl->unpack_w);
    int32_t unpack_bail_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (interp_unpack < 0 || unpack_bail_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeInit(&be, m, unpack_bail_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef bitem = _PyMethodJit_BeLoadTpl(&be, hc->tup_tpl, _PyJIT_REP_WORD);
    _PyJitRef bold = _PyMethodJit_BeLoadHome(&be, vl->item_slot);
    _PyMethodJit_BeStoreHome(&be, vl->item_slot, bitem);
    _PyMethodJit_BeClose(&be, bold);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = interp_unpack;

    _PyMethodJit_BeInit(&be, m, slot_item_bid, hc->w, MJ_FRAME_LIVE, NULL);
    _PyJitRef item = _PyMethodJit_BeLoadTpl(&be, hc->tup_tpl, _PyJIT_REP_WORD);
    if (_PyMethodJit_BeEmitGuard(
            &be, _PyMethodJit_BeEmitUnary(&be, _PyJIT_OP_val_IsObject,
                                          _PyJIT_REP_BOOL, item),
            unpack_bail_bid) < 0)
    {
        return -1;
    }
    _PyJitRef obj = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, item);
    _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Object_type, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tp,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)&PyTuple_Type),
                     unpack_bail_bid) < 0)
    {
        return -1;
    }
    _PyJitRef tsz = _PyMethodJit_BeLoadFieldCached(
        &be, obj, _PyJIT_FIELD_Tuple_size, _PyJIT_REP_SIZE, -1);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, tsz,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 2),
                     unpack_bail_bid) < 0)
    {
        return -1;
    }
    _PyJitRef e0 = _PyMethodJit_BeDup(
        &be, _PyMethodJit_BeLoadFieldIndexed(
            &be, obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 0),
            _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD));
    _PyJitRef e1 = _PyMethodJit_BeDup(
        &be, _PyMethodJit_BeLoadFieldIndexed(
            &be, obj, _PyMethodJit_BeConst(&be, _PyJIT_REP_SIZE, 1),
            _PyJIT_FIELD_Tuple_items, _PyJIT_REP_WORD));
    _PyMethodJit_BeClose(&be, item);
    _PyJitRef old0 = _PyMethodJit_BeLoadHome(&be, vl->dst0_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst0_slot, e0);
    _PyMethodJit_BeClose(&be, old0);
    _PyJitRef old1 = _PyMethodJit_BeLoadHome(&be, vl->dst1_slot);
    _PyMethodJit_BeStoreHome(&be, vl->dst1_slot, e1);
    _PyMethodJit_BeClose(&be, old1);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = hc->body_bid;
    return m->failed ? -1 : slot_step_bid;
}

static int
viter_is_exit_to_interp(MJTermKind term)
{
    return term == MJ_TERM_EXIT_INTERPRET || term == MJ_TERM_EXIT_MISS;
}

int
_PyMethodSpecial_ExpandVirtualIterHeader(MJMethod *m, uint32_t w)
{
    int vid = m->winfo[w].viter_id;
    assert(vid >= 0 && vid < m->nviter_loops);
    MJVirtualIterLoop *vl = &m->viters[vid];
    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t body_bid = _PyMethodJit_TargetWordBlock(m, vl->body_start_w);
    int32_t done_bid = _PyMethodJit_TargetWordBlock(m, vl->done_w);
    int32_t interp_for = _PyMethodJit_GetInterpretBlock(m, vl->for_w);
    if (body_bid < 0 || done_bid < 0 || interp_for < 0) {
        return -1;
    }
    /* body_entry_bid must be a lowered block, never a direct unlowered
     * interpreter exit that would bypass virtual-iterator finalization. */
    if (viter_is_exit_to_interp(m->blocks[body_bid].term)) {
        m->failed = 1;
        return -1;
    }
    vl->header_bid = entry_bid;
    vl->body_entry_bid = body_bid;
    vl->done_bid = done_bid;
    vl->expanded = 1;
    m->blocks[entry_bid].viter_hdr_id = (int8_t)vid;

    int32_t mat_for_bid = viter_emit_materialize_tramp(m, vid, vl, vl->for_w, interp_for);
    int32_t exhaust_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t step_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t err_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (mat_for_bid < 0 || exhaust_bid < 0 || step_bid < 0 || err_bid < 0) {
        return -1;
    }
    vl->step_bid = step_bid;

    uint16_t next_slot = 0, idx_tpl = 0;
    if (!special_try_alloc_tpl(m, &next_slot, 5, &idx_tpl)) {
        m->failed = 1;
        return -1;
    }
    MJViterHdrCtx hc = {
        .w = w,
        .step_bid = step_bid,
        .body_bid = body_bid,
        .exhaust_bid = exhaust_bid,
        .mat_for_bid = mat_for_bid,
        .err_bid = err_bid,
        .idx_tpl = idx_tpl,
        .raw_tpl = (uint16_t)(idx_tpl + 1u),
        .e0_tpl = (uint16_t)(idx_tpl + 2u),
        .e1_tpl = (uint16_t)(idx_tpl + 3u),
        .tup_tpl = (uint16_t)(idx_tpl + 4u),
    };

    int32_t slot_fb_bid = viter_emit_slot_fallback(m, vl, &hc, interp_for);
    if (slot_fb_bid < 0) {
        return -1;
    }

    MJBlockEmit be;
    _PyMethodJit_BeInit(&be, m, exhaust_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef zw = _PyMethodJit_BeConst(&be, _PyJIT_REP_WORD, 0);
    _PyJitRef er = _PyMethodJit_BeLoadHome(&be, vl->it_slot);
    _PyMethodJit_BeStoreHome(&be, vl->it_slot, zw);
    _PyMethodJit_BeStoreHome(&be, vl->cur_slot, zw);
    _PyMethodJit_BeClose(&be, er);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = done_bid;

    MJBlock *eb = &m->blocks[err_bid];
    eb->term = MJ_TERM_EXIT_RAISE;
    eb->u.exit_raise.word = vl->for_w;
    eb->u.exit_raise.entry = ROP_POINT_ForIter_Failed;
    eb->u.exit_raise.use_frame_ip = 0;

    _PyMethodJit_BeInit(&be, m, entry_bid, w, MJ_FRAME_LIVE, NULL);
    _PyJitRef cur = _PyMethodJit_BeLoadHome(&be, vl->cur_slot);
    _PyJitRef is_vac = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_CursorIsVacant, _PyJIT_REP_BOOL, cur);
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, is_vac,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_BOOL, 0),
                     slot_fb_bid) < 0) {
        return -1;
    }
    _PyJitRef raw = _PyMethodJit_BeEmitUnary(
        &be, _PyJIT_OP_val_UntagIndex, _PyJIT_REP_I64, cur);
    _PyJitRef bit = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_Shr, _PyJIT_REP_I64, raw,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 46));
    if (be_guard_cmp(&be, _PyJIT_OP_arith_Eq, bit,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, 1),
                     interp_for) < 0) {
        return -1;
    }
    if (viter_uses_capture_pair(vl) &&
        viter_emit_guard_capture_pair(&be, vl->it_slot, interp_for) < 0) {
        return -1;
    }
    _PyJitRef idx = _PyMethodJit_BeEmitBinop(
        &be, _PyJIT_OP_arith_And, _PyJIT_REP_I64, raw,
        _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK));
    /* Guard 45-bit virtual cursor index against overflow before advancing
     * (idx == (1<<45)-1 would wrap next_i into bit 45 and decode as 0). */
    if (be_guard_cmp(&be, _PyJIT_OP_arith_LtU, idx,
                     _PyMethodJit_BeConst(&be, _PyJIT_REP_I64, MJ_VITER_IDX_MASK),
                     mat_for_bid) < 0) {
        return -1;
    }
    _PyJitRef idx_stored = idx;
    _PyMethodJit_BeStoreTpl(&be, hc.raw_tpl, raw);
    _PyMethodJit_BeStoreTpl(&be, hc.idx_tpl, idx_stored);
    be_block(&be)->term = MJ_TERM_JUMP;
    be_block(&be)->succ[0] = step_bid;

    if (vl->kind == MJ_VITER_ENUM) {
        return viter_emit_enum_header(m, vid, vl, &hc);
    }
    if (vl->kind == MJ_VITER_ZIP2) {
        return viter_emit_zip2_header(m, vid, vl, &hc);
    }
    if (vl->kind == MJ_VITER_ADJ_ZIP || vl->kind == MJ_VITER_ENUM_ADJ_ZIP) {
        return viter_emit_adj_zip_header(m, vl, &hc);
    }
    return viter_emit_slice_header(m, vl, &hc);
}

static int
viter_block_retires_iter(const MJMethod *m, int32_t bid, int it_slot)
{
    const MJBlock *b = &m->blocks[bid];
    return b->py_word >= 0 && (uint32_t)b->py_word < m->nwords &&
           m->winfo[b->py_word].handler == ROP_HANDLER_IterClose_Retire &&
           (int)IR_A(m->words[b->py_word]) == it_slot;
}

typedef struct {
    const MJMethod *m;
    const MJVirtualIterLoop *vl;
    int vid;
    uint32_t orig_nblocks;
    uint8_t *in_body;
    int32_t *queue;
    uint32_t *qt;
    uint8_t *needs_mat;
    int32_t *exit_list;
    uint32_t *n_exits;
} MJViterBfsCtx;

static void
viter_bfs_edge_cb(const MJBlockEdge *edge, void *vctx)
{
    MJViterBfsCtx *ctx = (MJViterBfsCtx *)vctx;
    int32_t tgt = edge->target;
    if (tgt < 0 || (uint32_t)tgt >= ctx->orig_nblocks) {
        return;
    }
    if (tgt == ctx->vl->header_bid || tgt == ctx->vl->done_bid) {
        return;
    }
    if (ctx->m->blocks[tgt].viter_mat_id == ctx->vid) {
        return;
    }
    if (viter_is_exit_to_interp(ctx->m->blocks[tgt].term)) {
        if (!ctx->needs_mat[tgt]) {
            ctx->needs_mat[tgt] = 1;
            ctx->exit_list[(*ctx->n_exits)++] = tgt;
        }
        return;
    }
    if (!ctx->in_body[tgt]) {
        ctx->in_body[tgt] = 1;
        ctx->queue[(*ctx->qt)++] = tgt;
    }
}

typedef struct {
    const MJVirtualIterLoop *vl;
    uint32_t orig_nblocks;
    const int32_t *mat_map;
} MJViterRemapCtx;

static int32_t
viter_remap_edge_cb(int32_t target, void *vctx)
{
    const MJViterRemapCtx *ctx = (const MJViterRemapCtx *)vctx;
    if (target >= 0 && (uint32_t)target < ctx->orig_nblocks &&
        target != ctx->vl->done_bid && ctx->mat_map[target] >= 0)
    {
        return ctx->mat_map[target];
    }
    return target;
}

int
_PyMethodSpecial_FinalizeVirtualIters(MJMethod *m)
{
    for (int vid = 0; vid < m->nviter_loops; vid++) {
        const MJVirtualIterLoop *vl = &m->viters[vid];
        if (!vl->expanded || vl->body_entry_bid < 0) {
            continue;
        }
        uint32_t orig_nblocks = m->nblocks;
        uint8_t *in_body = _PyJitZone_Alloc(&m->zone, orig_nblocks);
        uint8_t *needs_mat = _PyJitZone_Alloc(&m->zone, orig_nblocks);
        int32_t *queue = _PyJitZone_Alloc(&m->zone, (size_t)orig_nblocks * sizeof(int32_t));
        int32_t *exit_list = _PyJitZone_Alloc(&m->zone, (size_t)orig_nblocks * sizeof(int32_t));
        int32_t *mat_map = _PyJitZone_Alloc(&m->zone, (size_t)orig_nblocks * sizeof(int32_t));
        int32_t *gate_list = _PyJitZone_Alloc(&m->zone, (size_t)orig_nblocks * sizeof(int32_t));
        if (in_body == NULL || needs_mat == NULL || queue == NULL ||
            exit_list == NULL || mat_map == NULL || gate_list == NULL)
        {
            m->failed = 1;
            return -1;
        }
        memset(in_body, 0, orig_nblocks);
        memset(needs_mat, 0, orig_nblocks);
        for (uint32_t i = 0; i < orig_nblocks; i++) {
            mat_map[i] = -1;
        }

        /* Phase 1: Discover all blocks in the live virtual region (including
         * the post-tag-check header-step subgraph and auxiliary/guard edges on
         * EXIT_DISPATCH/EXIT_RAISE/EXIT_REDIRECT blocks) and all
         * reachable interpreter exits using shared _PyMethodOpt_BlockForEachEdge. */
        uint32_t qh = 0, qt = 0, n_exits = 0, n_gates = 0;
        MJViterBfsCtx bctx = {
            .m = m,
            .vl = vl,
            .vid = vid,
            .orig_nblocks = orig_nblocks,
            .in_body = in_body,
            .queue = queue,
            .qt = &qt,
            .needs_mat = needs_mat,
            .exit_list = exit_list,
            .n_exits = &n_exits,
        };
        if ((uint32_t)vl->body_entry_bid < orig_nblocks &&
            vl->body_entry_bid != vl->header_bid &&
            vl->body_entry_bid != vl->done_bid &&
            m->blocks[vl->body_entry_bid].viter_mat_id != vid)
        {
            in_body[vl->body_entry_bid] = 1;
            queue[qt++] = vl->body_entry_bid;
        }
        if (vl->header_bid >= 0 && (uint32_t)vl->header_bid < orig_nblocks) {
            const MJBlock *hb = &m->blocks[vl->header_bid];
            int32_t step_bid = vl->step_bid;
            if (step_bid >= 0 && (uint32_t)step_bid < orig_nblocks &&
                step_bid != vl->header_bid && step_bid != vl->done_bid &&
                m->blocks[step_bid].viter_mat_id != vid &&
                !in_body[step_bid])
            {
                in_body[step_bid] = 1;
                queue[qt++] = step_bid;
            }
            /* header_bid itself may carry a body gate (e.g. from fused
             * Unpack). If an outer viter already attached viter_divert_bid,
             * seed it into BFS so this viter chains onto the diversion path;
             * otherwise record header_bid in gate_list for new diversion wrap. */
            if (hb->has_body_gate && hb->py_word >= 0) {
                if (hb->has_viter_divert) {
                    int32_t db = hb->viter_divert_bid;
                    if (db >= 0 && (uint32_t)db < orig_nblocks &&
                        m->blocks[db].viter_mat_id != vid && !in_body[db])
                    {
                        in_body[db] = 1;
                        queue[qt++] = db;
                    }
                }
                else {
                    gate_list[n_gates++] = vl->header_bid;
                }
            }
        }
        while (qh < qt) {
            int32_t bid = queue[qh++];
            const MJBlock *b = &m->blocks[bid];
            if (viter_is_exit_to_interp(b->term)) {
                continue;
            }
            if (viter_block_retires_iter(m, bid, vl->it_slot)) {
                continue;
            }
            if (b->has_body_gate && b->py_word >= 0 && !b->has_viter_divert) {
                gate_list[n_gates++] = bid;
            }
            _PyMethodOpt_BlockForEachEdge(b, viter_bfs_edge_cb, &bctx);
        }

        /* Phase 2: Pre-allocate every required materialization trampoline
         * before mutating any block edges so block growth never invalidates
         * live pointers. */
        for (uint32_t ei = 0; ei < n_exits; ei++) {
            int32_t exit_bid = exit_list[ei];
            uint32_t ew = m->blocks[exit_bid].u.exit.word;
            int32_t mb = viter_emit_materialize_tramp(m, vid, vl, ew, exit_bid);
            if (mb < 0) {
                return -1;
            }
            mat_map[exit_bid] = mb;
        }

        /* Phase 3: Atomically redirect every outgoing edge (succ, guard, aux)
         * via the shared _PyMethodOpt_BlockRemapEdges() mutator. */
        if (n_exits > 0) {
            MJViterRemapCtx rctx = {
                .vl = vl,
                .orig_nblocks = orig_nblocks,
                .mat_map = mat_map,
            };
            for (uint32_t qi = 0; qi < qt; qi++) {
                int32_t bid = queue[qi];
                if (viter_block_retires_iter(m, bid, vl->it_slot)) {
                    continue;
                }
                (void)_PyMethodOpt_BlockRemapEdges(
                    &m->blocks[bid], viter_remap_edge_cb, &rctx);
            }
        }

        /* Phase 4: Attach materialization trampolines to every body
         * gate in this live virtual region that does not yet have one. */
        for (uint32_t gi = 0; gi < n_gates; gi++) {
            int32_t gbid = gate_list[gi];
            uint32_t gw = (uint32_t)m->blocks[gbid].py_word;
            int32_t dexit = _PyMethodJit_NewBlock(m, -1, 1);
            if (dexit < 0) {
                return -1;
            }
            m->blocks[dexit].term = MJ_TERM_EXIT_INTERPRET;
            m->blocks[dexit].u.exit.word = gw;
            int32_t mb = viter_emit_materialize_tramp(m, vid, vl, gw, dexit);
            if (mb < 0) {
                return -1;
            }
            m->blocks[gbid].viter_divert_bid = mb;
            m->blocks[gbid].has_viter_divert = 1;
        }
    }
    return m->failed ? -1 : 0;
}

#else

int
_PyMethodSpecial_ExpandVirtualIterPrologue(MJMethod *m, uint32_t w)
{
    (void)m; (void)w;
    return -1;
}

int
_PyMethodSpecial_ExpandVirtualIterHeader(MJMethod *m, uint32_t w)
{
    (void)m; (void)w;
    return -1;
}

int
_PyMethodSpecial_FinalizeVirtualIters(MJMethod *m)
{
    (void)m;
    return 0;
}

#endif  /* !Py_GIL_DISABLED && SIZEOF_VOID_P > 4 */
#endif  /* _PY_JIT_SUPPORTED */
