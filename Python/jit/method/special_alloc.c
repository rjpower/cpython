/*
 * Inline allocation fast paths (thread-state freelist pops and mimalloc small
 * object allocation) and short compact-ASCII string concatenation emitters
 * invoked during Method JIT template and call lowering.
 *
 * Callers reserve template slots and guard headroom before emitting allocation
 * IR; empty tuples fold to the singleton here while 2- and 3-tuple allocations
 * stay canonical until PEA (passes/pea.c) and post-PEA lowering
 * (_PyMethodPass_LowerTuple).
 */

#include "Python.h"
#include "pycore_dict.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_global_objects.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "pycore_ir_outcomes.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_object_alloc.h"
#include "pycore_pymem_init.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_tuple.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "special.h"

/* ---- Thread-state freelist inline allocation pops ---- */

int
_PyMethodSpecial_TryInlineAllocTuple(const MJInlineSite *site, MJBlockEmit *be,
                       const _PyJitRef *args, int32_t ok_bid,
                       int16_t ok_pslot, int32_t err_bid)
{
    (void)err_bid;
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[0] >= ir->nins || ir->ins[args[0]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    /* Inline only the empty-tuple singleton during expansion; 2- and 3-tuple
     * allocations stay canonical through PEA (mj_sink_non_escaping_tuples)
     * and surviving escaping allocations are lowered post-PEA by
     * _PyMethodPass_LowerTuple(). */
    if (ir->ins[args[0]].imm != 0) {
        return 0;
    }
    MJMethod *m = site->m;
    int64_t empty_word = (int64_t)_PyValue_Word(
        PyValue_FromObjectBorrow((PyObject *)&_Py_SINGLETON(tuple_empty)));
    _PyMethodJit_BeStoreTpl(
        be, (uint16_t)ok_pslot,
        _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, empty_word));
    _PyMethodOpt_BlockSetTermJump(m, be->bid, ok_bid);
    return m->failed ? -1 : 1;
}

/* ---- Thread-direct freelist and mimalloc pages_free_direct fast pop ---- */

#if defined(WITH_MIMALLOC) && \
    !defined(Py_TRACE_REFS) && defined(_Py_NO_GC_HEAD) && \
    !defined(MI_ENCODE_FREELIST) && !MI_PADDING && !MI_DEBUG && \
    !MI_STAT && !MI_SECURE && !MI_GUARDED && !MI_TRACK_ENABLED && !MI_TSAN
#  define MJ_CAN_INLINE_MI_HEAP 1
#else
#  define MJ_CAN_INLINE_MI_HEAP 0
#endif

static int
be_guard_gc_count_below_thr(MJBlockEmit *be, int32_t slow_bid)
{
    static_assert(sizeof(((struct gc_generation *)0)->count) == 4 &&
                  sizeof(((struct gc_generation *)0)->threshold) == 4,
                  "inline GC link expects 32-bit gen0 count/threshold");
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_interp, _PyJIT_REP_PTR, -1);
    int64_t cnt_off = (int64_t)offsetof(
        PyInterpreterState, gc.generations[0].count);
    int64_t thr_off = (int64_t)offsetof(
        PyInterpreterState, gc.generations[0].threshold);
    _PyJitRef thr = _PyMethodJit_BeLoadU32At(be, interp, thr_off);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, thr,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)0x80000000u),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef cnt = _PyMethodJit_BeLoadU32At(be, interp, cnt_off);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, cnt, thr,
                     slow_bid) < 0) {
        return -1;
    }
    return 0;
}

static void
be_emit_gc_count_inc_unchecked(MJBlockEmit *be)
{
    _PyJitRef tstate = _PyMethodJit_BeThread(be);
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, tstate, _PyJIT_FIELD_Thread_interp, _PyJIT_REP_PTR, -1);
    int64_t cnt_off = (int64_t)offsetof(
        PyInterpreterState, gc.generations[0].count);
    _PyJitRef cnt = _PyMethodJit_BeLoadU32At(be, interp, cnt_off);
    _PyJitRef cnt1 = be_arith_i64(
        be, _PyJIT_OP_arith_Add, cnt,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreU32At(be, interp, cnt_off, cnt1);
}

static int
be_emit_gc_count_bump_or_slow(MJBlockEmit *be, int32_t slow_bid)
{
    if (be_guard_gc_count_below_thr(be, slow_bid) < 0) {
        return -1;
    }
    be_emit_gc_count_inc_unchecked(be);
    return 0;
}

static inline void
be_store_refcnt_full(MJBlockEmit *be, _PyJitRef obj, int64_t rc_full)
{
    _PyMethodJit_BeInitField(
        be, obj, _PyJIT_FIELD_Object_refcnt_full, -1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, rc_full));
}

static inline _PyJitRef
be_load_refcnt(MJBlockEmit *be, _PyJitRef obj)
{
    _PyJitRef rc_full = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_refcnt_full, _PyJIT_REP_I64, -1);
    return be_arith_i64(
        be, _PyJIT_OP_arith_And, rc_full,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0xFFFFFFFFLL));
}

static int
be_guard_no_ref_tracer(MJBlockEmit *be, int32_t slow_bid)
{
    static_assert(sizeof(_PyRuntime.tracemalloc.config.tracing) == 4,
                  "tracemalloc tracing guard assumes 32-bit int flag");
    _PyJitRef tracer_addr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    _PyJitRef tracer = _PyMethodJit_BeLoadAtOff(
        be, tracer_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tracer,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     slow_bid) < 0)
    {
        return -1;
    }
    /* When tracemalloc is active, inline freelist pops must fall back to the
     * C allocator so _PyTraceMalloc_NewReference records the live traceback. */
    _PyJitRef tm_addr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&_PyRuntime.tracemalloc.config.tracing);
    _PyJitRef tm = _PyMethodJit_BeLoadU32At(be, tm_addr, 0);
    return be_guard_cmp(be, _PyJIT_OP_arith_Eq, tm,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                        slow_bid);
}

static _PyJitRef
be_load_freelist_ptr(MJBlockEmit *be, size_t fl_offset)
{
    _PyJitRef fls = _PyMethodJit_BeLoadFieldCached(
        be, _PyMethodJit_BeThread(be), _PyJIT_FIELD_Thread_freelists,
        _PyJIT_REP_PTR, -1);
    if (fl_offset == 0) {
        return fls;
    }
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, fls,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)fl_offset));
}

static void
init_alloc_slow_cases_block(MJBlockEmit *sbe,
                            uint16_t call_op, uint8_t drain_after,
                            const _PyJitRef *call_args, int nargs,
                            int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    /* Publish frame->instr_ptr on the cold allocation fallback so tracemalloc
     * records the allocation's current line number when tracing is enabled. */
    _PyMethodJit_BePublishIp(sbe);
    MJBlock *sb = be_block(sbe);
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = call_op;
    sb->u.cases.call_nargs = (uint8_t)nargs;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = drain_after;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    for (int i = 0; i < nargs; i++) {
        sb->u.cases.call_args[i] = call_args[i];
    }
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;
}

#if MJ_CAN_INLINE_MI_HEAP
static int
emit_mi_heap_pop_in_block(MJBlockEmit *mbe, int heap_id, size_t alloc_bytes,
                          int is_gc, int16_t obj_slot, int32_t init_bid,
                          int32_t slow_bid)
{
    size_t wsize = (alloc_bytes + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    _PyJitRef tstate = _PyMethodJit_BeThread(mbe);

    /* Guard default mimalloc object allocator (catches PYTHONMALLOC=debug,
     * tracemalloc, and custom PyMem_SetAllocator hooks) and ref tracer. */
    _PyJitRef alloc_slot = _PyMethodJit_BeConst(
        mbe, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&_PyRuntime.allocators.standard.obj.malloc);
    _PyJitRef cur_alloc = _PyMethodJit_BeLoadAtOff(
        mbe, alloc_slot, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Eq, cur_alloc,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_PTR,
                                          (int64_t)(uintptr_t)_PyObject_MiMalloc),
                     slow_bid) < 0 ||
        be_guard_no_ref_tracer(mbe, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef mi_init = _PyMethodJit_BeLoadFieldCached(
        mbe, tstate, _PyJIT_FIELD_ThreadImpl_mi_initialized, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Ne, mi_init,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 0),
                     slow_bid) < 0) {
        return -1;
    }

    const int64_t page_off =
        (int64_t)offsetof(_PyThreadStateImpl, mimalloc.heaps) +
        (int64_t)heap_id * (int64_t)sizeof(mi_heap_t) +
        (int64_t)_PyJit_Fields[_PyJIT_FIELD_MiHeap_pages_free_direct].offset +
        (int64_t)wsize * (int64_t)sizeof(mi_page_t *);
    _PyJitRef page = _PyMethodJit_BeLoadAtOff(
        mbe, tstate, page_off, _PyJIT_REP_PTR);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Ne, page,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_PTR, 0),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef block = _PyMethodJit_BeLoadFieldCached(
        mbe, page, _PyJIT_FIELD_MiPage_free, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Ne, block,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_PTR, 0),
                     slow_bid) < 0) {
        return -1;
    }

    /* Mirror _PyObject_GC_Link before mutating page->free: guard
     * 0 <= count < threshold < 0x80000000 so count + 1 <= threshold.
     * is_gc == 1 increments eagerly; is_gc == 2 checks the threshold now and
     * defers the increment to a dynamic-tracking block. */
    if (is_gc == 1 && be_emit_gc_count_bump_or_slow(mbe, slow_bid) < 0) {
        return -1;
    }
    if (is_gc == 2 && be_guard_gc_count_below_thr(mbe, slow_bid) < 0) {
        return -1;
    }

    /* Commit mimalloc fast pop: page->free = block->next; page->used++; */
    _PyJitRef next = _PyMethodJit_BeLoadFieldCached(
        mbe, block, _PyJIT_FIELD_MiBlock_next, _PyJIT_REP_PTR, -1);
    (void)_PyMethodJit_BeEmitOp(
        mbe, _PyJIT_OP_mem_Prefetch, _PyJIT_REP_NONE, 0, 0, &next, 1);
    be_store_field(mbe, page, _PyJIT_FIELD_MiPage_free, -1, next);
    _PyJitRef used = _PyMethodJit_BeLoadFieldCached(
        mbe, page, _PyJIT_FIELD_MiPage_used, _PyJIT_REP_I64, -1);
    _PyJitRef used1 = be_arith_i64(
        mbe, _PyJIT_OP_arith_Add, used,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 1));
    be_store_field(mbe, page, _PyJIT_FIELD_MiPage_used, -1, used1);
    be_emit_inc_reftotal(mbe);
    _PyMethodJit_BeStoreTpl(mbe, (uint16_t)obj_slot, block);
    _PyMethodOpt_BlockSetTermJump(mbe->m, mbe->bid, init_bid);
    return 0;
}
#endif

static int
emit_freelist_or_mi_heap_pop_ex(MJMethod *m, uint32_t py_word,
                                MJFramePhase phase, MJBlockEmit *be,
                                size_t fl_offset, int heap_id,
                                size_t alloc_bytes, int is_gc,
                                int fl_uncounted_gc,
                                int16_t obj_slot, int32_t init_bid,
                                int32_t slow_bid)
{
    int32_t empty_bid = slow_bid;
#if MJ_CAN_INLINE_MI_HEAP
    size_t wsize = (alloc_bytes + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    if (m->tier != MJ_TIER_BASELINE &&
        alloc_bytes > 0 && alloc_bytes <= MI_SMALL_SIZE_MAX &&
        wsize < MI_PAGES_DIRECT && heap_id >= 0 &&
        heap_id < _Py_MIMALLOC_HEAP_COUNT)
    {
        empty_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (empty_bid < 0) {
            return -1;
        }
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, empty_bid, py_word, phase, NULL);
        if (emit_mi_heap_pop_in_block(&mbe, heap_id, alloc_bytes, is_gc,
                                      obj_slot, init_bid, slow_bid) < 0) {
            return -1;
        }
    }
#else
    (void)py_word; (void)phase; (void)heap_id; (void)alloc_bytes; (void)is_gc;
#endif

    /* Fast path: pop from tstate->freelists + fl_offset; on empty freelist
     * fall into empty_bid (mi_heap pop or slow_bid), on active ref tracer
     * jump directly to slow_bid. */
    _PyJitRef fl = be_load_freelist_ptr(be, fl_offset);
    _PyJitRef head = _PyMethodJit_BeLoadFieldCached(
        be, fl, _PyJIT_FIELD_FreeList_freelist, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, head,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     empty_bid) < 0 ||
        be_guard_no_ref_tracer(be, slow_bid) < 0) {
        return -1;
    }
    /* When popping from an uncounted container freelist for a tracked
     * allocation, verify (and for eager tracking, bump) generations[0].count
     * before committing the pop. */
    if (fl_uncounted_gc == 1 && be_emit_gc_count_bump_or_slow(be, slow_bid) < 0) {
        return -1;
    }
    if (fl_uncounted_gc == 2 && be_guard_gc_count_below_thr(be, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef fl_next = _PyMethodJit_BeLoadFieldCached(
        be, head, _PyJIT_FIELD_MiBlock_next, _PyJIT_REP_PTR, -1);
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Prefetch, _PyJIT_REP_NONE, 0, 0, &fl_next, 1);
    be_store_field(be, fl, _PyJIT_FIELD_FreeList_freelist, -1, fl_next);
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, fl, _PyJIT_FIELD_FreeList_size, _PyJIT_REP_I64, -1);
    _PyJitRef sz1 = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, sz,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    be_store_field(be, fl, _PyJIT_FIELD_FreeList_size, -1, sz1);
    be_emit_inc_reftotal(be);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)obj_slot, head);
    _PyMethodOpt_BlockSetTermJump(m, be->bid, init_bid);
    return m->failed ? -1 : 0;
}

int
_PyMethodSpecial_EmitFreelistOrMiHeapPop(MJMethod *m, uint32_t py_word,
                                         MJFramePhase phase, MJBlockEmit *be,
                                         size_t fl_offset, int heap_id,
                                         size_t alloc_bytes, int is_gc,
                                         int16_t obj_slot, int32_t init_bid,
                                         int32_t slow_bid)
{
    return emit_freelist_or_mi_heap_pop_ex(
        m, py_word, phase, be, fl_offset, heap_id, alloc_bytes, is_gc, 0,
        obj_slot, init_bid, slow_bid);
}

typedef enum {
    MJ_INIT_CONST_I64 = 0,
    MJ_INIT_CONST_PTR = 1,
    MJ_INIT_OBJ_ADDR = 2,
} MJAllocInitKind;

typedef struct {
    uint16_t field_id;
    uint8_t kind;
    int64_t val;
} MJAllocFieldInit;

typedef struct {
    size_t fl_offset;
    size_t alloc_bytes;
    PyTypeObject *type;
    uint16_t extra_obj_flags;
    uint8_t uncounted_gc;
    uint8_t dyn_track;
    uint8_t nfields;
    uint16_t zero_tail_off;
    uint16_t zero_tail_qwords;
    MJAllocFieldInit fields[8];
} MJAllocLayoutDesc;

/* Emit freelist/mi_heap pop plus header and descriptor-driven field stores.
 * Populates `*ibe_out` on `init_bid` and returns the loaded object ref in
 * `*obj_out`. Callers with no custom tail pass `finish_to_ok = 1`. */
static int
emit_inline_gc_alloc_desc(const MJInlineSite *site, MJBlockEmit *be,
                          const MJAllocLayoutDesc *desc, int16_t ok_pslot,
                          int32_t init_bid, int32_t slow_bid, int32_t ok_bid,
                          int finish_to_ok, MJBlockEmit *ibe_out,
                          _PyJitRef *obj_out)
{
    MJMethod *m = site->m;
#ifdef _Py_NO_GC_HEAD
    int gc_mode = desc->uncounted_gc ? 0 : (desc->dyn_track ? 2 : 1);
    if (emit_freelist_or_mi_heap_pop_ex(
            m, site->py_word, be->frame_phase, be,
            desc->fl_offset, (int)_Py_MIMALLOC_HEAP_GC, desc->alloc_bytes,
            gc_mode, gc_mode, ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
#else
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, be->frame_phase, be,
            desc->fl_offset, (int)_Py_MIMALLOC_HEAP_GC, desc->alloc_bytes, 1,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
#endif

    MJBlockEmit local_ibe;
    MJBlockEmit *ibe = ibe_out != NULL ? ibe_out : &local_ibe;
    _PyMethodJit_BeInit(ibe, m, init_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef obj = _PyMethodJit_BeLoadTpl(ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    int64_t rc_full = mj_pack_refcnt_full(
        1, (uint16_t)(_Py_OBJ_HAVE_GC | desc->extra_obj_flags));
#ifdef _Py_NO_GC_HEAD
    if (desc->uncounted_gc || desc->dyn_track) {
        rc_full |= ((int64_t)_PyGC_BITS_UNCOUNTED << 40);
    }
#endif
    be_store_refcnt_full(ibe, obj, rc_full);
    _PyMethodJit_BeInitField(
        ibe, obj, _PyJIT_FIELD_Object_type, -1,
        _PyMethodJit_BeConst(ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)desc->type));
    for (uint8_t i = 0; i < desc->nfields; i++) {
        const MJAllocFieldInit *fi = &desc->fields[i];
        _PyJitRef v;
        if (fi->kind == MJ_INIT_CONST_I64) {
            v = _PyMethodJit_BeConst(ibe, _PyJIT_REP_I64, fi->val);
        }
        else if (fi->kind == MJ_INIT_CONST_PTR) {
            v = _PyMethodJit_BeConst(ibe, _PyJIT_REP_PTR, fi->val);
        }
        else {
            v = _PyMethodJit_BeEmitBinop(
                ibe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj,
                _PyMethodJit_BeConst(ibe, _PyJIT_REP_I64, fi->val));
        }
        _PyMethodJit_BeInitField(ibe, obj, fi->field_id, -1, v);
    }
    if (desc->zero_tail_qwords > 0) {
        _PyJitRef zero = _PyMethodJit_BeConst(ibe, _PyJIT_REP_I64, 0);
        for (uint16_t i = 0; i < desc->zero_tail_qwords; i++) {
            _PyMethodJit_BeStoreAtOff(
                ibe, obj, (int64_t)desc->zero_tail_off + (int64_t)i * 8, zero);
        }
    }
    if (obj_out != NULL) {
        *obj_out = obj;
    }
    if (finish_to_ok) {
#ifdef _Py_NO_GC_HEAD
        if (desc->uncounted_gc) {
            _PyMethodOpt_BlockSetTermJump(m, ibe->bid, ok_bid);
            return m->failed ? -1 : 0;
        }
#endif
        if (_PyMethodSpecial_EmitGcTrackFreshTo(
                ibe, obj, (uint16_t)ok_pslot, ok_bid) < 0) {
            return -1;
        }
    }
    return m->failed ? -1 : 0;
}

int
_PyMethodSpecial_TryInlineBuildList(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    static_assert(sizeof(PyListObject) % sizeof(PyValue) == 0,
                  "inline embedded list expects PyValue-aligned PyListObject");
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[1] >= ir->nins || ir->ins[args[1]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = ir->ins[args[1]].imm;
    if (n < 0 || n > _Py_LIST_EMBEDDED_CAPACITY ||
        (n > 0 && *next_slot + 1u > MJ_EBB_MAX_TPL)) {
        return 0;
    }
    MJMethod *m = site->m;
    int16_t items_slot = -1;
    if (n > 0) {
        /* Enclosing check verified *next_slot + 1u <= MJ_EBB_MAX_TPL when n > 0. */
        items_slot = special_alloc_tpl(m, next_slot);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)items_slot, args[0]);
    }
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || init_bid < 0) {
        return -1;
    }
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef slow_args[2] = {
        n > 0 ? _PyMethodJit_BeLoadTpl(&sbe, (uint16_t)items_slot, _PyJIT_REP_PTR)
              : _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, 0),
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, n),
    };
    init_alloc_slow_cases_block(
        &sbe, _PyJIT_OP_obj_BuildList, 0, slow_args, 2,
        ok_bid, ok_pslot, err_bid);

    MJAllocLayoutDesc desc = {
        .fl_offset = _PyJit_Fields[_PyJIT_FIELD_FreeLists_embedded_lists].offset,
        .alloc_bytes = sizeof(PyListObject) +
                       _Py_LIST_EMBEDDED_CAPACITY * sizeof(PyValue),
        .type = &PyList_Type,
        .extra_obj_flags = _Py_OBJ_LIST_EMBEDDED,
        .uncounted_gc = (n == 0) ? 1 : 0,
#if defined(_Py_NO_GC_HEAD) && SIZEOF_VOID_P == 8 && !defined(WORDS_BIGENDIAN) && !defined(Py_GIL_DISABLED)
        .dyn_track = (n > 0) ? 1 : 0,
#endif
        .nfields = 3,
        .fields = {
            { _PyJIT_FIELD_List_size, MJ_INIT_CONST_I64, n },
            { _PyJIT_FIELD_List_items, MJ_INIT_OBJ_ADDR,
              (int64_t)sizeof(PyListObject) },
            { _PyJIT_FIELD_List_allocated, MJ_INIT_CONST_I64,
              _Py_LIST_EMBEDDED_CAPACITY },
        },
    };
    MJBlockEmit ibe;
    _PyJitRef emb = _PyJIT_NO_REF;
    if (emit_inline_gc_alloc_desc(site, be, &desc, ok_pslot, init_bid,
                                  slow_bid, ok_bid, n == 0, &ibe, &emb) < 0) {
        return -1;
    }
    if (n > 0) {
        _PyJitRef src_items = _PyMethodJit_BeLoadTpl(
            &ibe, (uint16_t)items_slot, _PyJIT_REP_PTR);
        for (int64_t k = 0; k < n; k++) {
            int64_t src_off = k * (int64_t)sizeof(PyValue);
            int64_t dst_off = (int64_t)sizeof(PyListObject) + src_off;
            _PyJitRef v = _PyMethodJit_BeLoadAtOff(&ibe, src_items, src_off, _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreOwnedAtOff(&ibe, emb, dst_off, v);
        }
#if defined(_Py_NO_GC_HEAD) && SIZEOF_VOID_P == 8 && !defined(WORDS_BIGENDIAN) && !defined(Py_GIL_DISABLED)
        /* Match _PyList_FromValueStealOnSuccess: leave lists of non-GC values
         * (inline ints/floats, immortals, strings, etc.) untracked and
         * uncounted; only track when an element is a mortal GC object. */
        int32_t track_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (track_bid < 0) {
            return -1;
        }
        MJBlockEmit tbe;
        _PyMethodJit_BeInit(&tbe, m, track_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef tlist = _PyMethodJit_BeLoadTpl(&tbe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
        be_store_refcnt_full(
            &tbe, tlist,
            mj_pack_refcnt_full(1, (uint16_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_LIST_EMBEDDED)));
        be_emit_gc_count_inc_unchecked(&tbe);
        if (_PyMethodSpecial_EmitGcTrackFreshTo(
                &tbe, tlist, (uint16_t)ok_pslot, ok_bid) < 0)
        {
            return -1;
        }

        MJBlockEmit cur_be = ibe;
        for (int64_t k = 0; k < n; k++) {
            int32_t next_bid = (k + 1 < n)
                ? _PyMethodJit_NewBlock(m, -1, 0) : ok_bid;
            int32_t chk_gc_bid = _PyMethodJit_NewBlock(m, -1, 0);
            if (next_bid < 0 || chk_gc_bid < 0) {
                return -1;
            }
            int64_t src_off = k * (int64_t)sizeof(PyValue);
            _PyJitRef dv = _PyMethodJit_BeLoadAtOff(
                &cur_be,
                (k == 0) ? src_items
                         : _PyMethodJit_BeLoadTpl(&cur_be, (uint16_t)items_slot, _PyJIT_REP_PTR),
                src_off, _PyJIT_REP_I64);
            _PyJitRef tag_bits = be_arith_i64(
                &cur_be, _PyJIT_OP_arith_And, dv,
                _PyMethodJit_BeConst(&cur_be, _PyJIT_REP_I64, (int64_t)Py_OWNED_MASK));
            _PyJitRef is_mortal = be_cmp_bool(
                &cur_be, _PyJIT_OP_arith_Eq, tag_bits,
                _PyMethodJit_BeConst(&cur_be, _PyJIT_REP_I64, 0));
            be_block(&cur_be)->term = MJ_TERM_BRANCH;
            be_block(&cur_be)->u.branch.cond = is_mortal;
            be_block(&cur_be)->succ[0] = chk_gc_bid;
            be_block(&cur_be)->succ[1] = next_bid;

            MJBlockEmit cbe;
            _PyMethodJit_BeInit(&cbe, m, chk_gc_bid, site->py_word, be->frame_phase, NULL);
            _PyJitRef obj_w = _PyMethodJit_BeLoadAtOff(
                &cbe,
                _PyMethodJit_BeLoadTpl(&cbe, (uint16_t)items_slot, _PyJIT_REP_PTR),
                src_off, _PyJIT_REP_PTR);
            _PyJitRef need_trk = _PyMethodSpecial_EmitObjHasGcFlag(&cbe, obj_w);
            be_block(&cbe)->term = MJ_TERM_BRANCH;
            be_block(&cbe)->u.branch.cond = need_trk;
            be_block(&cbe)->succ[0] = track_bid;
            be_block(&cbe)->succ[1] = next_bid;

            if (k + 1 < n) {
                _PyMethodJit_BeInit(&cur_be, m, next_bid, site->py_word, be->frame_phase, NULL);
            }
        }
#else
        if (_PyMethodSpecial_EmitGcTrackFreshTo(
                &ibe, emb, (uint16_t)ok_pslot, ok_bid) < 0) {
            return -1;
        }
#endif
    }
    return m->failed ? -1 : 1;
}

/* Helpers for inline fixed-key nonempty dict literals (1..8 distinct
 * compile-time exact pre-hashed Unicode keys). */
#if SIZEOF_VOID_P == 8 && !defined(WORDS_BIGENDIAN) && !defined(Py_GIL_DISABLED)
static int
val_ref_is_static_non_gc(const MJBlockEmit *be, _PyJitRef vref)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (vref >= ir->nins) {
        return 0;
    }
    if (ir->ins[vref].op == _PyJIT_OP_own_Dup && ir->ins[vref].nargs == 1) {
        vref = _PyJitIR_Operands(ir, &ir->ins[vref])[0];
        if (vref >= ir->nins) {
            return 0;
        }
    }
    if (be->ebb != NULL &&
        (_PyMethodJit_EbbFlags(be->ebb, vref) &
         (MJ_FACT_INT | MJ_FACT_FLOAT | MJ_FACT_NUMBER | MJ_FACT_UNCOUNTED)) != 0)
    {
        return 1;
    }
    const _PyJitIns *vi = &ir->ins[vref];
    if (vi->op == _PyJIT_OP_trace_Const && vi->rep == _PyJIT_REP_WORD) {
        PyValueBorrow cv = { (uintptr_t)vi->imm };
        return !_PyGC_ValueMayBeTracked(cv);
    }
    return 0;
}

#if MJ_CAN_INLINE_MI_HEAP
static int
emit_mi_page_guard_pop_prep(MJBlockEmit *mbe, int heap_id, size_t alloc_bytes,
                            int32_t slow_bid, _PyJitRef *page_out,
                            _PyJitRef *block_out)
{
    size_t wsize = (alloc_bytes + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    _PyJitRef tstate = _PyMethodJit_BeThread(mbe);
    const int64_t page_off =
        (int64_t)offsetof(_PyThreadStateImpl, mimalloc.heaps) +
        (int64_t)heap_id * (int64_t)sizeof(mi_heap_t) +
        (int64_t)_PyJit_Fields[_PyJIT_FIELD_MiHeap_pages_free_direct].offset +
        (int64_t)wsize * (int64_t)sizeof(mi_page_t *);
    _PyJitRef page = _PyMethodJit_BeLoadAtOff(
        mbe, tstate, page_off, _PyJIT_REP_PTR);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Ne, page,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_PTR, 0),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef block = _PyMethodJit_BeLoadFieldCached(
        mbe, page, _PyJIT_FIELD_MiPage_free, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(mbe, _PyJIT_OP_arith_Ne, block,
                     _PyMethodJit_BeConst(mbe, _PyJIT_REP_PTR, 0),
                     slow_bid) < 0) {
        return -1;
    }
    *page_out = page;
    *block_out = block;
    return 0;
}

static void
emit_mi_page_commit_pop(MJBlockEmit *mbe, _PyJitRef page, _PyJitRef block)
{
    _PyJitRef next = _PyMethodJit_BeLoadFieldCached(
        mbe, block, _PyJIT_FIELD_MiBlock_next, _PyJIT_REP_PTR, -1);
    (void)_PyMethodJit_BeEmitOp(
        mbe, _PyJIT_OP_mem_Prefetch, _PyJIT_REP_NONE, 0, 0, &next, 1);
    be_store_field(mbe, page, _PyJIT_FIELD_MiPage_free, -1, next);
    _PyJitRef used = _PyMethodJit_BeLoadFieldCached(
        mbe, page, _PyJIT_FIELD_MiPage_used, _PyJIT_REP_I64, -1);
    _PyJitRef used1 = be_arith_i64(
        mbe, _PyJIT_OP_arith_Add, used,
        _PyMethodJit_BeConst(mbe, _PyJIT_REP_I64, 1));
    be_store_field(mbe, page, _PyJIT_FIELD_MiPage_used, -1, used1);
}

static int
emit_guard_std_allocator(MJBlockEmit *be, void *const *slot_addr,
                         void *expected_fn, int32_t slow_bid)
{
    _PyJitRef slot = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)slot_addr);
    _PyJitRef cur = _PyMethodJit_BeLoadAtOff(be, slot, 0, _PyJIT_REP_PTR);
    return be_guard_cmp(be, _PyJIT_OP_arith_Eq, cur,
                        _PyMethodJit_BeConst(be, _PyJIT_REP_PTR,
                                             (int64_t)(uintptr_t)expected_fn),
                        slow_bid);
}
#endif

static void
emit_freelist_commit_pop(MJBlockEmit *be, _PyJitRef fl, _PyJitRef head)
{
    _PyJitRef fl_next = _PyMethodJit_BeLoadFieldCached(
        be, head, _PyJIT_FIELD_MiBlock_next, _PyJIT_REP_PTR, -1);
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Prefetch, _PyJIT_REP_NONE, 0, 0, &fl_next, 1);
    be_store_field(be, fl, _PyJIT_FIELD_FreeList_freelist, -1, fl_next);
    _PyJitRef sz = _PyMethodJit_BeLoadFieldCached(
        be, fl, _PyJIT_FIELD_FreeList_size, _PyJIT_REP_I64, -1);
    _PyJitRef sz1 = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, sz,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    be_store_field(be, fl, _PyJIT_FIELD_FreeList_size, -1, sz1);
}

typedef struct {
    _PyDictFixedKeysDesc desc;
    size_t dk_bytes;
    int64_t entries_off;
    uint64_t hdr_w0;
    uint64_t hdr_w1;
    uint64_t hdr_w2;
    uint64_t idx_w0;
    uint64_t idx_w1;
    uint8_t dyn_indices[2];
    uint8_t n_dyn_vals;
    int uncounted_gc;
    int dyn_track;
} MJFixedMapPlan;

static int
word_touches_temp_slot(const _PyIRWord *words, uint32_t w, uint16_t handler,
                       int target_slot)
{
    return _PyIR_HomeAccessAt(&words[w], (int)handler, target_slot) != IR_ACCESS_NONE;
}

static int
resolve_map_key_const_word(const MJInlineSite *site, const MJBlockEmit *be,
                           _PyJitRef kref, int64_t *out_word)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (kref >= ir->nins) {
        return 0;
    }
    if (ir->ins[kref].op == _PyJIT_OP_own_Dup && ir->ins[kref].nargs == 1) {
        kref = _PyJitIR_Operands(ir, &ir->ins[kref])[0];
        if (kref >= ir->nins) {
            return 0;
        }
    }
    const _PyJitIns *ki = &ir->ins[kref];
    if (ki->op == _PyJIT_OP_trace_Const && ki->rep == _PyJIT_REP_WORD) {
        *out_word = ki->imm;
        return 1;
    }
    if (ki->op != _PyJIT_OP_obj_LoadField ||
        ki->field != _PyJIT_FIELD_Frame_slots ||
        ki->nargs != 1)
    {
        return 0;
    }
    _PyJitRef fref = _PyJitIR_Operands(ir, ki)[0];
    if (fref >= ir->nins || ir->ins[fref].op != _PyJIT_OP_trace_Frame) {
        return 0;
    }
    int slot = (int)ki->imm;
    if (site->ic != NULL) {
        return _PyMethodInline_ConstWord(site->ic, slot, out_word);
    }
    MJMethod *m = site->m;
    if (m->exec != NULL && m->exec->const_image != NULL &&
        slot >= (int)m->exec->const_first &&
        slot < (int)(m->exec->const_first + m->exec->nconst))
    {
        PyValueBorrow cv = m->exec->const_image[slot - m->exec->const_first];
        *out_word = (int64_t)_PyValue_Word(cv);
        return 1;
    }
    if (m->code == NULL || m->code->co_consts == NULL ||
        !PyTuple_CheckExact(m->code->co_consts) ||
        slot < _PyCode_IRFixed(m->code))
    {
        return 0;
    }
    /* Compiler temp slot >= nfixed: walk backward within the same register-IR
     * basic block to find its dominating Const.Pool / Const.Pool_T definition
     * across intervening value expressions (globals, subscripts, nested dicts). */
    uint32_t cur = site->word_idx;
    for (int steps = 0; steps < 64 && cur > 0 && !m->winfo[cur].is_leader; steps++) {
        uint32_t pw = cur - 1;
        while (pw > 0 && !m->winfo[pw].is_head) {
            pw--;
        }
        if (!m->winfo[pw].is_head) {
            break;
        }
        uint16_t ph = m->winfo[pw].handler;
        if ((ph == ROP_HANDLER_Const_Pool || ph == ROP_HANDLER_Const_Pool_T) &&
            (int)IR_A(m->words[pw]) == slot)
        {
            Py_ssize_t cidx = (Py_ssize_t)IR_B(m->words[pw]);
            if (cidx >= 0 && cidx < PyTuple_GET_SIZE(m->code->co_consts)) {
                *out_word = (int64_t)_PyValue_Word(
                    PyTuple_GET_VALUE(m->code->co_consts, cidx));
                return 1;
            }
            return 0;
        }
        if (word_touches_temp_slot(m->words, pw, ph, slot)) {
            return 0;
        }
        cur = pw;
    }
    return 0;
}

static int
extract_fixed_map_plan(const MJInlineSite *site, const MJBlockEmit *be,
                       _PyJitRef sref, int64_t npairs, MJFixedMapPlan *plan)
{
    const _PyJitIR *ir = be_block((MJBlockEmit *)be)->ir;
    if (sref >= ir->nins || ir->ins[sref].op != _PyJIT_OP_trace_Slot) {
        return 0;
    }
    int nitems = (int)(npairs * 2);
    _PyJitRef stored[16];
    uint32_t seen_mask = 0;
    for (uint32_t k = (uint32_t)sref + 1; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op == _PyJIT_OP_mem_Store64 && ins->nargs == 2) {
            const _PyJitRef *ops = _PyJitIR_Operands(ir, ins);
            if (ops[0] == sref && ins->imm >= 0 &&
                (ins->imm % (int64_t)sizeof(PyValue)) == 0)
            {
                int idx = (int)(ins->imm / (int64_t)sizeof(PyValue));
                if (idx >= 0 && idx < nitems) {
                    stored[idx] = ops[1];
                    seen_mask |= (1u << idx);
                }
            }
        }
    }
    if (seen_mask != ((1u << nitems) - 1u)) {
        return 0;
    }

    PyObject *keys[8];
    uint8_t dyn_indices[2] = {0, 0};
    uint8_t n_dyn_vals = 0;
    for (int i = 0; i < (int)npairs; i++) {
        int64_t kword = 0;
        if (!resolve_map_key_const_word(site, be, stored[2 * i], &kword)) {
            return 0;
        }
        PyValueBorrow kv = { (uintptr_t)kword };
        if (!PyValue_IsObject(kv)) {
            return 0;
        }
        keys[i] = PyValue_AsKnownObjectBorrow(kv);
        if (!val_ref_is_static_non_gc(be, stored[2 * i + 1])) {
            if (n_dyn_vals < 2) {
                dyn_indices[n_dyn_vals] = (uint8_t)i;
            }
            n_dyn_vals++;
        }
    }

    if (!_PyDict_BuildFixedKeysDesc(keys, (Py_ssize_t)npairs, &plan->desc)) {
        return 0;
    }

    size_t table_size = (size_t)1u << plan->desc.log2_size;
    int64_t usable = (int64_t)plan->desc.n + (int64_t)plan->desc.usable_rem;
    plan->dk_bytes = sizeof(PyDictKeysObject) + table_size +
                     (size_t)usable * sizeof(PyDictUnicodeEntry);
    plan->entries_off = (int64_t)(sizeof(PyDictKeysObject) + table_size);
    plan->hdr_w0 = 1ULL;  /* dk_refcnt=1, dk_version=0 */
    plan->hdr_w1 = (uint64_t)plan->desc.log2_size |
                   ((uint64_t)plan->desc.log2_index_bytes << 8) |
                   ((uint64_t)DICT_KEYS_UNICODE << 16) |
                   ((uint64_t)(uint32_t)plan->desc.usable_rem << 32);
    plan->hdr_w2 = (uint64_t)plan->desc.n;
    plan->idx_w0 = 0;
    plan->idx_w1 = 0;
    memcpy(&plan->idx_w0, &plan->desc.indices[0], sizeof(plan->idx_w0));
    if (table_size > sizeof(plan->idx_w0)) {
        memcpy(&plan->idx_w1, &plan->desc.indices[8], sizeof(plan->idx_w1));
    }
    plan->dyn_indices[0] = dyn_indices[0];
    plan->dyn_indices[1] = dyn_indices[1];
    plan->n_dyn_vals = n_dyn_vals;
#ifdef _Py_NO_GC_HEAD
    plan->uncounted_gc = (n_dyn_vals == 0) ? 1 : 0;
    plan->dyn_track = (n_dyn_vals >= 1 && n_dyn_vals <= 2) ? 1 : 0;
#else
    plan->uncounted_gc = 0;
    plan->dyn_track = 0;
#endif
    return 1;
}

static int
emit_fixed_map_init_block(const MJInlineSite *site, MJFramePhase phase,
                          const MJFixedMapPlan *plan, int32_t init_bid,
                          uint16_t items_slot, uint16_t dk_slot,
                          int16_t ok_pslot, int32_t ok_bid)
{
    static_assert(offsetof(PyObject, ob_flags) == 6,
                  "inline dynamic GC flag check expects ob_flags at byte 6");
    MJMethod *m = site->m;
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, site->py_word, phase, NULL);
    _PyJitRef dict = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    _PyJitRef dk = _PyMethodJit_BeLoadTpl(&ibe, dk_slot, _PyJIT_REP_PTR);
    _PyJitRef src_items = _PyMethodJit_BeLoadTpl(&ibe, items_slot, _PyJIT_REP_PTR);

    _PyMethodJit_BeStoreAtOff(
        &ibe, dk, (int64_t)offsetof(PyDictKeysObject, dk_refcnt),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)plan->hdr_w0));
    _PyMethodJit_BeStoreAtOff(
        &ibe, dk, (int64_t)offsetof(PyDictKeysObject, dk_log2_size),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)plan->hdr_w1));
    _PyMethodJit_BeStoreAtOff(
        &ibe, dk, (int64_t)offsetof(PyDictKeysObject, dk_nentries),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)plan->hdr_w2));
    _PyMethodJit_BeStoreAtOff(
        &ibe, dk, (int64_t)offsetof(PyDictKeysObject, dk_indices),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)plan->idx_w0));
    if (((size_t)1u << plan->desc.log2_index_bytes) > sizeof(plan->idx_w0)) {
        _PyMethodJit_BeStoreAtOff(
            &ibe, dk,
            (int64_t)(offsetof(PyDictKeysObject, dk_indices) + sizeof(uint64_t)),
            _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)plan->idx_w1));
    }
    for (int i = 0; i < (int)plan->desc.n; i++) {
        int64_t ep_off = plan->entries_off +
                         (int64_t)i * (int64_t)sizeof(PyDictUnicodeEntry);
        _PyMethodJit_BeStoreAtOff(
            &ibe, dk, ep_off + (int64_t)offsetof(PyDictUnicodeEntry, me_key),
            _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                                 (int64_t)(uintptr_t)plan->desc.keys[i]));
        _PyJitRef v = _PyMethodJit_BeLoadAtOff(
            &ibe, src_items, (int64_t)(2 * i + 1) * (int64_t)sizeof(PyValue),
            _PyJIT_REP_WORD);
        _PyMethodJit_BeStoreOwnedAtOff(
            &ibe, dk, ep_off + (int64_t)offsetof(PyDictUnicodeEntry, me_value), v);
    }

    int64_t rc_full = mj_pack_refcnt_full(1, _Py_OBJ_HAVE_GC);
#ifdef _Py_NO_GC_HEAD
    if (plan->uncounted_gc || plan->dyn_track) {
        rc_full |= ((int64_t)_PyGC_BITS_UNCOUNTED << 40);
    }
#endif
    be_store_refcnt_full(&ibe, dict, rc_full);
    _PyMethodJit_BeInitField(
        &ibe, dict, _PyJIT_FIELD_Object_type, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyDict_Type));
    _PyMethodJit_BeInitField(
        &ibe, dict, _PyJIT_FIELD_Dict_used, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)plan->desc.n));
    _PyMethodJit_BeInitField(
        &ibe, dict, _PyJIT_FIELD_Dict_watcher_tag, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0));
    _PyMethodJit_BeInitField(&ibe, dict, _PyJIT_FIELD_Dict_keys, -1, dk);
    _PyMethodJit_BeInitField(
        &ibe, dict, _PyJIT_FIELD_Dict_values, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR, 0));

#ifdef _Py_NO_GC_HEAD
    if (plan->uncounted_gc) {
        _PyMethodOpt_BlockSetTermJump(m, init_bid, ok_bid);
        return m->failed ? -1 : 1;
    }
    if (plan->dyn_track) {
        int32_t track_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (track_bid < 0) {
            return -1;
        }
        MJBlockEmit tbe;
        _PyMethodJit_BeInit(&tbe, m, track_bid, site->py_word, phase, NULL);
        _PyJitRef tdict = _PyMethodJit_BeLoadTpl(&tbe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
        be_store_refcnt_full(&tbe, tdict, mj_pack_refcnt_full(1, _Py_OBJ_HAVE_GC));
        be_emit_gc_count_inc_unchecked(&tbe);
        if (_PyMethodSpecial_EmitGcTrackFreshTo(
                &tbe, tdict, (uint16_t)ok_pslot, ok_bid) < 0)
        {
            return -1;
        }

        /* Check the 1..2 dynamic values: if none is a mortal heap object with
         * _Py_OBJ_HAVE_GC, leave dict untracked/uncounted (zero gen0 cost). */
        MJBlockEmit cur_be = ibe;
        for (uint8_t di = 0; di < plan->n_dyn_vals; di++) {
            int32_t next_bid = (di + 1u < plan->n_dyn_vals)
                ? _PyMethodJit_NewBlock(m, -1, 0) : ok_bid;
            int32_t chk_gc_bid = _PyMethodJit_NewBlock(m, -1, 0);
            if (next_bid < 0 || chk_gc_bid < 0) {
                return -1;
            }
            _PyJitRef dv = _PyMethodJit_BeLoadAtOff(
                &cur_be,
                (di == 0) ? src_items
                          : _PyMethodJit_BeLoadTpl(&cur_be, items_slot, _PyJIT_REP_PTR),
                (int64_t)(2 * plan->dyn_indices[di] + 1) * (int64_t)sizeof(PyValue),
                _PyJIT_REP_I64);
            _PyJitRef tag_bits = be_arith_i64(
                &cur_be, _PyJIT_OP_arith_And, dv,
                _PyMethodJit_BeConst(&cur_be, _PyJIT_REP_I64, (int64_t)Py_OWNED_MASK));
            _PyJitRef is_mortal = be_cmp_bool(
                &cur_be, _PyJIT_OP_arith_Eq, tag_bits,
                _PyMethodJit_BeConst(&cur_be, _PyJIT_REP_I64, 0));
            be_block(&cur_be)->term = MJ_TERM_BRANCH;
            be_block(&cur_be)->u.branch.cond = is_mortal;
            be_block(&cur_be)->succ[0] = chk_gc_bid;
            be_block(&cur_be)->succ[1] = next_bid;

            MJBlockEmit cbe;
            _PyMethodJit_BeInit(&cbe, m, chk_gc_bid, site->py_word, phase, NULL);
            _PyJitRef obj_w = _PyMethodJit_BeLoadAtOff(
                &cbe,
                _PyMethodJit_BeLoadTpl(&cbe, items_slot, _PyJIT_REP_PTR),
                (int64_t)(2 * plan->dyn_indices[di] + 1) * (int64_t)sizeof(PyValue),
                _PyJIT_REP_PTR);
            _PyJitRef need_trk = _PyMethodSpecial_EmitObjHasGcFlag(&cbe, obj_w);
            be_block(&cbe)->term = MJ_TERM_BRANCH;
            be_block(&cbe)->u.branch.cond = need_trk;
            be_block(&cbe)->succ[0] = track_bid;
            be_block(&cbe)->succ[1] = next_bid;

            if (di + 1u < plan->n_dyn_vals) {
                _PyMethodJit_BeInit(&cur_be, m, next_bid, site->py_word, phase, NULL);
            }
        }
        return m->failed ? -1 : 1;
    }
#endif
    if (_PyMethodSpecial_EmitGcTrackFreshTo(
            &ibe, dict, (uint16_t)ok_pslot, ok_bid) < 0)
    {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline nonempty fixed-key dict literals `{"k0": v0, ..., "kN-1": vN-1}`
 * (1 <= npairs <= 8 distinct compile-time exact Unicode keys):
 * precomputes dk_indices at compile time, pops PyDictObject + PyDictKeysObject
 * from freelists or mimalloc direct pages, and writes pre-hashed keys and
 * stolen span values directly without probing or resizing. */
static int
try_inline_build_map_fixed_keys(const MJInlineSite *site, MJBlockEmit *be,
                                const _PyJitRef *args, int64_t npairs,
                                int32_t ok_bid, int16_t ok_pslot,
                                int32_t err_bid)
{
    static_assert(sizeof(PyDictKeysObject) == 24,
                  "fixed-key dict inline expects 24B PyDictKeysObject header");
    static_assert(offsetof(PyDictKeysObject, dk_refcnt) == 0 &&
                  offsetof(PyDictKeysObject, dk_version) == 4 &&
                  offsetof(PyDictKeysObject, dk_log2_size) == 8 &&
                  offsetof(PyDictKeysObject, dk_log2_index_bytes) == 9 &&
                  offsetof(PyDictKeysObject, dk_kind) == 10 &&
                  offsetof(PyDictKeysObject, dk_usable) == 12 &&
                  offsetof(PyDictKeysObject, dk_nentries) == 16 &&
                  offsetof(PyDictKeysObject, dk_indices) == 24,
                  "fixed-key dict inline expects packed PyDictKeysObject layout");
    static_assert(sizeof(PyDictUnicodeEntry) == 16 &&
                  offsetof(PyDictUnicodeEntry, me_key) == 0 &&
                  offsetof(PyDictUnicodeEntry, me_value) == 8,
                  "fixed-key dict inline expects 16B PyDictUnicodeEntry");

    MJMethod *m = site->m;
    if (npairs < 1 || npairs > 8 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 14 ||
        m->max_tpl_slots + 2u > MJ_EBB_MAX_TPL)
    {
        return 0;
    }
    int use_mi_heap = 0;
#if MJ_CAN_INLINE_MI_HEAP
    use_mi_heap = (m->tier != MJ_TIER_BASELINE);
#endif
    if (npairs > 5 && !use_mi_heap) {
        return 0;
    }

    MJFixedMapPlan plan;
    if (!extract_fixed_map_plan(site, be, args[0], npairs, &plan)) {
        return 0;
    }

#if MJ_CAN_INLINE_MI_HEAP
    size_t dict_wsize = (sizeof(PyDictObject) + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    size_t dk_wsize = (plan.dk_bytes + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    int mi_sizes_ok = (sizeof(PyDictObject) <= MI_SMALL_SIZE_MAX &&
                       plan.dk_bytes <= MI_SMALL_SIZE_MAX &&
                       dict_wsize < MI_PAGES_DIRECT &&
                       dk_wsize < MI_PAGES_DIRECT);
    if (npairs > 5 && (!use_mi_heap || !mi_sizes_ok)) {
        return 0;
    }
#endif

    uint16_t items_slot = (uint16_t)(m->max_tpl_slots++);
    uint16_t dk_slot = (uint16_t)(m->max_tpl_slots++);
    _PyMethodJit_BeStoreTpl(be, items_slot, args[0]);

    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || init_bid < 0) {
        return -1;
    }
    int32_t empty_bid = slow_bid;
#if MJ_CAN_INLINE_MI_HEAP
    if (use_mi_heap && mi_sizes_ok) {
        empty_bid = _PyMethodJit_NewBlock(m, -1, 0);
        if (empty_bid < 0) {
            return -1;
        }
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, empty_bid, site->py_word, be->frame_phase, NULL);
        _PyJitRef tstate = _PyMethodJit_BeThread(&mbe);
        _PyJitRef gc_page = _PyJIT_NO_REF, dict_blk = _PyJIT_NO_REF;
        _PyJitRef mem_page = _PyJIT_NO_REF, dk_blk = _PyJIT_NO_REF;
        if (emit_guard_std_allocator(
                &mbe, (void *const *)&_PyRuntime.allocators.standard.obj.malloc,
                (void *)_PyObject_MiMalloc, slow_bid) < 0 ||
            emit_guard_std_allocator(
                &mbe, (void *const *)&_PyRuntime.allocators.standard.mem.malloc,
                (void *)_PyMem_MiMalloc, slow_bid) < 0 ||
            be_guard_no_ref_tracer(&mbe, slow_bid) < 0)
        {
            return -1;
        }
        _PyJitRef mi_init = _PyMethodJit_BeLoadFieldCached(
            &mbe, tstate, _PyJIT_FIELD_ThreadImpl_mi_initialized, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Ne, mi_init,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 0),
                         slow_bid) < 0 ||
            emit_mi_page_guard_pop_prep(
                &mbe, (int)_Py_MIMALLOC_HEAP_GC, sizeof(PyDictObject),
                slow_bid, &gc_page, &dict_blk) < 0 ||
            emit_mi_page_guard_pop_prep(
                &mbe, (int)_Py_MIMALLOC_HEAP_MEM, plan.dk_bytes,
                slow_bid, &mem_page, &dk_blk) < 0)
        {
            return -1;
        }
        if (!plan.uncounted_gc) {
            int grc = plan.dyn_track
                ? be_guard_gc_count_below_thr(&mbe, slow_bid)
                : be_emit_gc_count_bump_or_slow(&mbe, slow_bid);
            if (grc < 0) {
                return -1;
            }
        }
        emit_mi_page_commit_pop(&mbe, gc_page, dict_blk);
        emit_mi_page_commit_pop(&mbe, mem_page, dk_blk);
        be_emit_inc_reftotal(&mbe);
        be_emit_inc_reftotal(&mbe);
        _PyMethodJit_BeStoreTpl(&mbe, (uint16_t)ok_pslot, dict_blk);
        _PyMethodJit_BeStoreTpl(&mbe, dk_slot, dk_blk);
        _PyMethodOpt_BlockSetTermJump(m, empty_bid, init_bid);
    }
#endif

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef slow_args[2] = {
        _PyMethodJit_BeLoadTpl(&sbe, items_slot, _PyJIT_REP_PTR),
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, npairs * 2),
    };
    init_alloc_slow_cases_block(
        &sbe, _PyJIT_OP_obj_BuildMap,
        site_needs_drain(site, _PyJIT_OP_obj_BuildMap), slow_args, 2,
        ok_bid, ok_pslot, err_bid);

    _PyJitRef fl_d = be_load_freelist_ptr(
        be, _PyJit_Fields[_PyJIT_FIELD_FreeLists_dicts].offset);
    _PyJitRef dict_head = _PyMethodJit_BeLoadFieldCached(
        be, fl_d, _PyJIT_FIELD_FreeList_freelist, _PyJIT_REP_PTR, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, dict_head,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     empty_bid) < 0) {
        return -1;
    }
    if (npairs <= 5) {
        _PyJitRef fl_k = be_load_freelist_ptr(
            be, offsetof(struct _Py_freelists, dictkeys));
        _PyJitRef dk_head = _PyMethodJit_BeLoadFieldCached(
            be, fl_k, _PyJIT_FIELD_FreeList_freelist, _PyJIT_REP_PTR, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, dk_head,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                         empty_bid) < 0 ||
            be_guard_no_ref_tracer(be, slow_bid) < 0)
        {
            return -1;
        }
        if (!plan.uncounted_gc) {
            int grc = plan.dyn_track
                ? be_guard_gc_count_below_thr(be, slow_bid)
                : be_emit_gc_count_bump_or_slow(be, slow_bid);
            if (grc < 0) {
                return -1;
            }
        }
        emit_freelist_commit_pop(be, fl_d, dict_head);
        emit_freelist_commit_pop(be, fl_k, dk_head);
        be_emit_inc_reftotal(be);
        be_emit_inc_reftotal(be);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, dict_head);
        _PyMethodJit_BeStoreTpl(be, dk_slot, dk_head);
        _PyMethodOpt_BlockSetTermJump(m, be->bid, init_bid);
    }
    else {
#if MJ_CAN_INLINE_MI_HEAP
        _PyJitRef tstate = _PyMethodJit_BeThread(be);
        _PyJitRef mem_page = _PyJIT_NO_REF, dk_blk = _PyJIT_NO_REF;
        if (emit_guard_std_allocator(
                be, (void *const *)&_PyRuntime.allocators.standard.mem.malloc,
                (void *)_PyMem_MiMalloc, slow_bid) < 0 ||
            be_guard_no_ref_tracer(be, slow_bid) < 0)
        {
            return -1;
        }
        _PyJitRef mi_init = _PyMethodJit_BeLoadFieldCached(
            be, tstate, _PyJIT_FIELD_ThreadImpl_mi_initialized, _PyJIT_REP_I64, -1);
        if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, mi_init,
                         _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                         slow_bid) < 0 ||
            emit_mi_page_guard_pop_prep(
                be, (int)_Py_MIMALLOC_HEAP_MEM, plan.dk_bytes,
                slow_bid, &mem_page, &dk_blk) < 0)
        {
            return -1;
        }
        if (!plan.uncounted_gc) {
            int grc = plan.dyn_track
                ? be_guard_gc_count_below_thr(be, slow_bid)
                : be_emit_gc_count_bump_or_slow(be, slow_bid);
            if (grc < 0) {
                return -1;
            }
        }
        emit_freelist_commit_pop(be, fl_d, dict_head);
        emit_mi_page_commit_pop(be, mem_page, dk_blk);
        be_emit_inc_reftotal(be);
        be_emit_inc_reftotal(be);
        _PyMethodJit_BeStoreTpl(be, (uint16_t)ok_pslot, dict_head);
        _PyMethodJit_BeStoreTpl(be, dk_slot, dk_blk);
        _PyMethodOpt_BlockSetTermJump(m, be->bid, init_bid);
#endif
    }

    return emit_fixed_map_init_block(site, be->frame_phase, &plan, init_bid,
                                     items_slot, dk_slot, ok_pslot, ok_bid);
}
#endif  /* SIZEOF_VOID_P == 8 && !WORDS_BIGENDIAN && !Py_GIL_DISABLED */

/* Inline empty `{}` allocation (obj.BuildMap with count == 0) via
 * tstate->freelists->dicts with mi_heap GC fallback, and nonempty fixed-key
 * dict literals (1..8 distinct compile-time exact str keys). */
int
_PyMethodSpecial_TryInlineBuildMapEmpty(const MJInlineSite *site, MJBlockEmit *be,
                           const _PyJitRef *args, int32_t ok_bid,
                           int16_t ok_pslot, int32_t err_bid)
{
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[1] >= ir->nins || ir->ins[args[1]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t nitems = ir->ins[args[1]].imm;
    if (nitems != 0) {
#if SIZEOF_VOID_P == 8 && !defined(WORDS_BIGENDIAN) && !defined(Py_GIL_DISABLED)
        if (nitems >= 2 && (nitems % 2) == 0 && nitems <= 16) {
            return try_inline_build_map_fixed_keys(
                site, be, args, nitems / 2, ok_bid, ok_pslot, err_bid);
        }
#endif
        return 0;
    }
    PyDictKeysObject *empty_keys = _PyDict_EmptyKeys();
    MJMethod *m = site->m;
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || init_bid < 0) {
        return -1;
    }
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef slow_args[2] = {
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, 0),
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, 0),
    };
    init_alloc_slow_cases_block(
        &sbe, _PyJIT_OP_obj_BuildMap,
        site_needs_drain(site, _PyJIT_OP_obj_BuildMap), slow_args, 2,
        ok_bid, ok_pslot, err_bid);

    MJAllocLayoutDesc desc = {
        .fl_offset = _PyJit_Fields[_PyJIT_FIELD_FreeLists_dicts].offset,
        .alloc_bytes = sizeof(PyDictObject),
        .type = &PyDict_Type,
        .extra_obj_flags = 0,
        .uncounted_gc = 1,
        .nfields = 4,
        .fields = {
            { _PyJIT_FIELD_Dict_used, MJ_INIT_CONST_I64, 0 },
            { _PyJIT_FIELD_Dict_watcher_tag, MJ_INIT_CONST_I64, 0 },
            { _PyJIT_FIELD_Dict_keys, MJ_INIT_CONST_PTR,
              (int64_t)(uintptr_t)empty_keys },
            { _PyJIT_FIELD_Dict_values, MJ_INIT_CONST_PTR, 0 },
        },
    };
    if (emit_inline_gc_alloc_desc(site, be, &desc, ok_pslot, init_bid,
                                  slow_bid, ok_bid, 1, NULL, NULL) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline empty `set()` allocation for both obj.BuildSet (count == 0) and
 * 0-arg Call.BuiltinClass(set) via tstate->freelists->sets with mi_heap GC
 * fallback. */
int
_PyMethodSpecial_TryInlineAllocSetEmpty(const MJInlineSite *site, MJBlockEmit *be,
                                        uint16_t call_op, const _PyJitRef *args,
                                        int32_t ok_bid, int16_t ok_pslot,
                                        int32_t err_bid)
{
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 10) {
        return 0;
    }
    int is_ctor = (call_op == _PyJIT_OP_call_ClassValues);
    const _PyIRWord *wp = &site->words[site->word_idx];
    int has_self = 0;
    if (!is_ctor) {
        const _PyJitIR *ir = be_block(be)->ir;
        if (args[1] >= ir->nins || ir->ins[args[1]].op != _PyJIT_OP_trace_Const ||
            ir->ins[args[1]].imm != 0) {
            return 0;
        }
    }
    else {
        if (_PyIR_DeclaredArm(site->handler) != ROP_HANDLER_Call_BuiltinClass) {
            return 0;
        }
        has_self = _PyIR_CallHasSelf(wp[0]);
        if ((int)IR_C(wp[0]) != has_self) {
            return 0;
        }
        /* Match only when the call feedback or constant callee proves &PySet_Type. */
        int matched_set = 0;
        const _PyJitIR *ir = be_block(be)->ir;
        if (args[2] < ir->nins && ir->ins[args[2]].op == _PyJIT_OP_trace_Const &&
            ir->ins[args[2]].rep == _PyJIT_REP_WORD)
        {
            PyValueBorrow fv = { (uintptr_t)ir->ins[args[2]].imm };
            if (PyValue_IsObject(fv) &&
                PyValue_AsKnownObjectBorrow(fv) == (PyObject *)&PySet_Type)
            {
                matched_set = 1;
            }
        }
        if (!matched_set && IR_D(wp[0]) != IR_FB_SHARED) {
            const _PyFbHeader *dfh = _PyIR_FbEntry(site->words, (uint32_t)IR_D(wp[0]));
            if (dfh != NULL && dfh->kind == FB_CALL) {
                const _PyFbCall *cfb = (const _PyFbCall *)dfh;
                if (cfb->seen.key == _PyFbCallKey_OBJECT) {
                    PyValueBorrow sv = { (uintptr_t)cfb->seen.last };
                    if (PyValue_IsObject(sv) &&
                        PyValue_AsKnownObjectBorrow(sv) == (PyObject *)&PySet_Type)
                    {
                        matched_set = 1;
                    }
                }
            }
        }
        if (!matched_set) {
            return 0;
        }
    }

    MJMethod *m = site->m;
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || init_bid < 0) {
        return -1;
    }
    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef slow_args[4];
    int slow_nargs;
    if (!is_ctor) {
        slow_nargs = 2;
        slow_args[0] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, 0);
        slow_args[1] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, 0);
    }
    else {
        int fn_slot = (int)IR_B(wp[0]);
        slow_nargs = 4;
        slow_args[0] = _PyMethodJit_BeThread(&sbe);
        slow_args[1] = _PyMethodJit_BeFrame(&sbe);
        slow_args[2] = site_load_slot(site, &sbe, fn_slot);
        slow_args[3] = _PyMethodJit_BeConst(
            &sbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)wp);
    }
    init_alloc_slow_cases_block(
        &sbe, call_op, site_needs_drain(site, call_op),
        slow_args, slow_nargs, ok_bid, ok_pslot, err_bid);

    if (is_ctor) {
        if (has_self) {
            _PyJitRef self_v = site_load_slot(site, be, _PyIR_CallOperand(wp, 0));
            _PyJitRef sp = _PyMethodJit_BeEmitUnary(
                be, _PyJIT_OP_val_Present, _PyJIT_REP_BOOL, self_v);
            _PyJitRef sa = _PyMethodJit_BeEmitBinop(
                be, _PyJIT_OP_arith_SameBool, _PyJIT_REP_BOOL,
                sp, _PyMethodJit_BeConst(be, _PyJIT_REP_BOOL, 0));
            if (_PyMethodJit_BeEmitGuard(be, sa, slow_bid) < 0) {
                return -1;
            }
        }
        int64_t set_word = (int64_t)_PyValue_Word(
            PyValue_FromObjectBorrow((PyObject *)&PySet_Type));
        if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, args[2],
                         _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, set_word),
                         slow_bid) < 0) {
            return -1;
        }
    }

    static_assert(sizeof(((PySetObject *)0)->smalltable) == PySet_MINSIZE * 16,
                  "inline set() init assumes 16-byte setentry smalltable");
    const size_t smalltable_off = offsetof(PySetObject, smalltable);
    const MJAllocLayoutDesc set_desc = {
        .fl_offset = _PyJit_Fields[_PyJIT_FIELD_FreeLists_sets].offset,
        .alloc_bytes = sizeof(PySetObject),
        .type = &PySet_Type,
        .extra_obj_flags = 0,
        .uncounted_gc = 1,
        .nfields = 7,
        .zero_tail_off = (uint16_t)smalltable_off,
        .zero_tail_qwords = (uint16_t)(PySet_MINSIZE * 2),
        .fields = {
            { _PyJIT_FIELD_Set_fill, MJ_INIT_CONST_I64, 0 },
            { _PyJIT_FIELD_Set_used, MJ_INIT_CONST_I64, 0 },
            { _PyJIT_FIELD_Set_mask, MJ_INIT_CONST_I64,
              (int64_t)(PySet_MINSIZE - 1) },
            { _PyJIT_FIELD_Set_table, MJ_INIT_OBJ_ADDR,
              (int64_t)smalltable_off },
            { _PyJIT_FIELD_Set_hash, MJ_INIT_CONST_I64, -1 },
            { _PyJIT_FIELD_Set_finger, MJ_INIT_CONST_I64, 0 },
            { _PyJIT_FIELD_Set_weakreflist, MJ_INIT_CONST_PTR, 0 },
        },
    };
    if (emit_inline_gc_alloc_desc(site, be, &set_desc, ok_pslot, init_bid,
                                  slow_bid, ok_bid, 1, NULL, NULL) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Store a compile-time constant compact ASCII string (1..30 bytes) directly
 * into `dst` (at `base_off`) using immediate stores — zero extra blocks. */
static void
be_store_const_ascii_bytes(MJBlockEmit *be, _PyJitRef dst, int64_t base_off,
                           const uint8_t *src, Py_ssize_t len)
{
    Py_ssize_t pos = 0;
    while (len - pos >= 8) {
        uint64_t w;
        memcpy(&w, src + pos, 8);
        _PyMethodJit_BeStoreAtOff(be, dst, base_off + pos,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)w));
        pos += 8;
    }
    if (len - pos >= 4) {
        uint32_t u;
        memcpy(&u, src + pos, 4);
        _PyMethodJit_BeStoreU32At(be, dst, base_off + pos,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)u));
        pos += 4;
    }
    while (pos < len) {
        _PyJitRef st[2] = {dst, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)src[pos])};
        (void)_PyMethodJit_BeEmitOp(be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE,
                                    0, base_off + pos, st, 2);
        pos++;
    }
}

static inline void
be_store_u8_at(MJBlockEmit *be, _PyJitRef base, int64_t byte_off, _PyJitRef val)
{
    _PyJitRef args[2] = {base, val};
    (void)_PyMethodJit_BeEmitOp(be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE,
                                0, byte_off, args, 2);
}

/* Emit a loop-free overlapping 8/4/1-byte copier for 1 <= len <= max_len
 * (max_len <= 30), never reading or writing outside [0, len). Terminates
 * `cur_be` and jumps to `cont_bid` on completion. */
static int
emit_copy_short_ascii_fast(MJMethod *m, uint32_t py_word, MJFramePhase phase,
                           MJBlockEmit *cur_be, _PyJitRef s0, _PyJitRef d0,
                           _PyJitRef len0, int16_t src_slot, int16_t dst_slot,
                           int16_t len_slot, Py_ssize_t max_len,
                           int32_t cont_bid)
{
    _PyMethodJit_BeStoreTpl(cur_be, (uint16_t)src_slot, s0);
    _PyMethodJit_BeStoreTpl(cur_be, (uint16_t)dst_slot, d0);
    _PyMethodJit_BeStoreTpl(cur_be, (uint16_t)len_slot, len0);

    int32_t lt8_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t lt4_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t ge8_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t gt16_bid = (max_len > 16) ? _PyMethodJit_NewBlock(m, -1, 1) : -1;
    if (lt8_bid < 0 || lt4_bid < 0 || ge8_bid < 0 ||
        (max_len > 16 && gt16_bid < 0)) {
        return -1;
    }

    _PyJitRef is_lt8 = be_cmp_bool(
        cur_be, _PyJIT_OP_arith_LtU, len0,
        _PyMethodJit_BeConst(cur_be, _PyJIT_REP_I64, 8));
    be_block(cur_be)->term = MJ_TERM_BRANCH;
    be_block(cur_be)->u.branch.cond = is_lt8;
    be_block(cur_be)->succ[0] = lt8_bid;
    be_block(cur_be)->succ[1] = ge8_bid;

    /* 4..7 bytes (overlapping two 32-bit loads/stores); guard < 4 -> lt4_bid */
    MJBlockEmit b4;
    _PyMethodJit_BeInit(&b4, m, lt8_bid, py_word, phase, NULL);
    _PyJitRef s4 = _PyMethodJit_BeLoadTpl(&b4, (uint16_t)src_slot, _PyJIT_REP_PTR);
    _PyJitRef d4 = _PyMethodJit_BeLoadTpl(&b4, (uint16_t)dst_slot, _PyJIT_REP_PTR);
    _PyJitRef l4 = _PyMethodJit_BeLoadTpl(&b4, (uint16_t)len_slot, _PyJIT_REP_I64);
    if (be_guard_cmp(&b4, _PyJIT_OP_arith_LtU,
                     _PyMethodJit_BeConst(&b4, _PyJIT_REP_I64, 3), l4,
                     lt4_bid) < 0) {
        return -1;
    }
    _PyJitRef off4 = be_arith_i64(&b4, _PyJIT_OP_arith_Sub, l4,
                                  _PyMethodJit_BeConst(&b4, _PyJIT_REP_I64, 4));
    _PyJitRef w0 = _PyMethodJit_BeLoadU32At(&b4, s4, 0);
    _PyJitRef w1 = _PyMethodJit_BeLoadU32At(
        &b4, _PyMethodJit_BeEmitBinop(&b4, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, s4, off4), 0);
    _PyMethodJit_BeStoreU32At(&b4, d4, 0, w0);
    _PyMethodJit_BeStoreU32At(
        &b4, _PyMethodJit_BeEmitBinop(&b4, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, d4, off4), 0, w1);
    be_block(&b4)->term = MJ_TERM_JUMP;
    be_block(&b4)->succ[0] = cont_bid;

    /* 1..3 bytes: copy [0], [len >> 1], [len - 1] */
    MJBlockEmit b1;
    _PyMethodJit_BeInit(&b1, m, lt4_bid, py_word, phase, NULL);
    _PyJitRef s1 = _PyMethodJit_BeLoadTpl(&b1, (uint16_t)src_slot, _PyJIT_REP_PTR);
    _PyJitRef d1 = _PyMethodJit_BeLoadTpl(&b1, (uint16_t)dst_slot, _PyJIT_REP_PTR);
    _PyJitRef l1 = _PyMethodJit_BeLoadTpl(&b1, (uint16_t)len_slot, _PyJIT_REP_I64);
    _PyJitRef mid = be_arith_i64(&b1, _PyJIT_OP_arith_Shr, l1,
                                 _PyMethodJit_BeConst(&b1, _PyJIT_REP_I64, 1));
    _PyJitRef lst = be_arith_i64(&b1, _PyJIT_OP_arith_Sub, l1,
                                 _PyMethodJit_BeConst(&b1, _PyJIT_REP_I64, 1));
    _PyJitRef c0 = _PyMethodJit_BeLoadU8At(&b1, s1, 0);
    _PyJitRef c1 = _PyMethodJit_BeLoadU8At(
        &b1, _PyMethodJit_BeEmitBinop(&b1, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, s1, mid), 0);
    _PyJitRef c2 = _PyMethodJit_BeLoadU8At(
        &b1, _PyMethodJit_BeEmitBinop(&b1, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, s1, lst), 0);
    be_store_u8_at(&b1, d1, 0, c0);
    be_store_u8_at(
        &b1, _PyMethodJit_BeEmitBinop(&b1, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, d1, mid), 0, c1);
    be_store_u8_at(
        &b1, _PyMethodJit_BeEmitBinop(&b1, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, d1, lst), 0, c2);
    be_block(&b1)->term = MJ_TERM_JUMP;
    be_block(&b1)->succ[0] = cont_bid;

    /* 8..16 bytes (two overlapping 64-bit loads/stores); >16 fills middle */
    MJBlockEmit b8;
    _PyMethodJit_BeInit(&b8, m, ge8_bid, py_word, phase, NULL);
    _PyJitRef s8 = _PyMethodJit_BeLoadTpl(&b8, (uint16_t)src_slot, _PyJIT_REP_PTR);
    _PyJitRef d8 = _PyMethodJit_BeLoadTpl(&b8, (uint16_t)dst_slot, _PyJIT_REP_PTR);
    _PyJitRef l8 = _PyMethodJit_BeLoadTpl(&b8, (uint16_t)len_slot, _PyJIT_REP_I64);
    _PyJitRef off8 = be_arith_i64(&b8, _PyJIT_OP_arith_Sub, l8,
                                  _PyMethodJit_BeConst(&b8, _PyJIT_REP_I64, 8));
    _PyJitRef q0 = _PyMethodJit_BeLoadAtOff(&b8, s8, 0, _PyJIT_REP_I64);
    _PyJitRef q1 = _PyMethodJit_BeLoadAtOff(
        &b8, _PyMethodJit_BeEmitBinop(&b8, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, s8, off8),
        0, _PyJIT_REP_I64);
    _PyMethodJit_BeStoreAtOff(&b8, d8, 0, q0);
    _PyMethodJit_BeStoreAtOff(
        &b8, _PyMethodJit_BeEmitBinop(&b8, _PyJIT_OP_obj_AddressAt,
                                      _PyJIT_REP_PTR, d8, off8), 0, q1);
    if (max_len > 16) {
        if (be_guard_cmp(&b8, _PyJIT_OP_arith_LtU, l8,
                         _PyMethodJit_BeConst(&b8, _PyJIT_REP_I64, 17),
                         gt16_bid) < 0) {
            return -1;
        }
        MJBlockEmit b16;
        _PyMethodJit_BeInit(&b16, m, gt16_bid, py_word, phase, NULL);
        _PyJitRef s16 = _PyMethodJit_BeLoadTpl(&b16, (uint16_t)src_slot, _PyJIT_REP_PTR);
        _PyJitRef d16 = _PyMethodJit_BeLoadTpl(&b16, (uint16_t)dst_slot, _PyJIT_REP_PTR);
        _PyJitRef l16 = _PyMethodJit_BeLoadTpl(&b16, (uint16_t)len_slot, _PyJIT_REP_I64);
        _PyJitRef off16 = be_arith_i64(&b16, _PyJIT_OP_arith_Sub, l16,
                                       _PyMethodJit_BeConst(&b16, _PyJIT_REP_I64, 16));
        _PyJitRef q2 = _PyMethodJit_BeLoadAtOff(
            &b16, s16, (int64_t)sizeof(uint64_t), _PyJIT_REP_I64);
        _PyJitRef q3 = _PyMethodJit_BeLoadAtOff(
            &b16, _PyMethodJit_BeEmitBinop(&b16, _PyJIT_OP_obj_AddressAt,
                                           _PyJIT_REP_PTR, s16, off16),
            0, _PyJIT_REP_I64);
        _PyMethodJit_BeStoreAtOff(&b16, d16, (int64_t)sizeof(uint64_t), q2);
        _PyMethodJit_BeStoreAtOff(
            &b16, _PyMethodJit_BeEmitBinop(&b16, _PyJIT_OP_obj_AddressAt,
                                           _PyJIT_REP_PTR, d16, off16), 0, q3);
        be_block(&b16)->term = MJ_TERM_JUMP;
        be_block(&b16)->succ[0] = cont_bid;
    }
    be_block(&b8)->term = MJ_TERM_JUMP;
    be_block(&b8)->succ[0] = cont_bid;
    return m->failed ? -1 : 0;
}

static int
emit_concat_copy_body(const MJInlineSite *site, uint16_t *next_slot,
                      MJFramePhase phase, int32_t copy_bid,
                      int lhs_slot, int rhs_slot,
                      int lhs_const, PyObject *c1_obj, Py_ssize_t c1_len,
                      int rhs_const, PyObject *c2_obj, Py_ssize_t c2_len,
                      int16_t ok_pslot, int32_t ok_bid)
{
    MJMethod *m = site->m;
    MJBlockEmit cp;
    _PyMethodJit_BeInit(&cp, m, copy_bid, site->py_word, phase, NULL);
    _PyJitRef out = _PyMethodJit_BeLoadTpl(&cp, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    _PyJitRef cs1 = _PyMethodJit_BeEmitUnary(
        &cp, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &cp, lhs_slot));
    _PyJitRef cs2 = _PyMethodJit_BeEmitUnary(
        &cp, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &cp, rhs_slot));
    _PyJitRef cl1 = lhs_const
        ? _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)c1_len)
        : _PyMethodJit_BeLoadFieldCached(&cp, cs1, _PyJIT_FIELD_Unicode_length,
                                         _PyJIT_REP_I64, -1);
    _PyJitRef cl2 = rhs_const
        ? _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)c2_len)
        : _PyMethodJit_BeLoadFieldCached(&cp, cs2, _PyJIT_FIELD_Unicode_length,
                                         _PyJIT_REP_I64, -1);
    _PyJitRef ctot = be_arith_i64(&cp, _PyJIT_OP_arith_Add, cl1, cl2);
    _PyMethodJit_BeInitField(
        &cp, out, _PyJIT_FIELD_Object_type, -1,
        _PyMethodJit_BeConst(&cp, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyUnicode_Type));
    _PyMethodJit_BeInitField(&cp, out, _PyJIT_FIELD_Unicode_length, -1, ctot);
    _PyMethodJit_BeInitField(
        &cp, out, _PyJIT_FIELD_Unicode_hash, -1,
        _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, -1));
    _PyJitRef out_data = _PyMethodJit_BeEmitBinop(
        &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, out,
        _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
    _PyJitRef nul_addr = _PyMethodJit_BeEmitBinop(
        &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, out_data, ctot);
    be_store_u8_at(&cp, nul_addr, 0, _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, 0));

    if (lhs_const) {
        be_store_const_ascii_bytes(
            &cp, out_data, 0, (const uint8_t *)PyUnicode_1BYTE_DATA(c1_obj), c1_len);
    }
    if (rhs_const) {
        _PyJitRef dst2 = _PyMethodJit_BeEmitBinop(
            &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, out_data, cl1);
        be_store_const_ascii_bytes(
            &cp, dst2, 0, (const uint8_t *)PyUnicode_1BYTE_DATA(c2_obj), c2_len);
    }
    if (lhs_const && rhs_const) {
        be_block(&cp)->term = MJ_TERM_JUMP;
        be_block(&cp)->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }

    /* Caller _PyMethodSpecial_TryInlineConcatText reserved 3 tpl slots when
     * non-const (and the constant-both path returned above). */
    int16_t src_slot = special_alloc_tpl(m, next_slot);
    int16_t dst_slot = special_alloc_tpl(m, next_slot);
    int16_t len_slot = special_alloc_tpl(m, next_slot);

    if (!lhs_const && rhs_const) {
        _PyJitRef s1_data = _PyMethodJit_BeEmitBinop(
            &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, cs1,
            _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
        if (emit_copy_short_ascii_fast(m, site->py_word, phase, &cp,
                                       s1_data, out_data, cl1,
                                       src_slot, dst_slot, len_slot,
                                       31 - c2_len, ok_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }
    if (lhs_const && !rhs_const) {
        _PyJitRef dst2 = _PyMethodJit_BeEmitBinop(
            &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, out_data, cl1);
        _PyJitRef s2_data = _PyMethodJit_BeEmitBinop(
            &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, cs2,
            _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
        if (emit_copy_short_ascii_fast(m, site->py_word, phase, &cp,
                                       s2_data, dst2, cl2,
                                       src_slot, dst_slot, len_slot,
                                       31 - c1_len, ok_bid) < 0) {
            return -1;
        }
        return m->failed ? -1 : 1;
    }

    int32_t prep2_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (prep2_bid < 0) {
        return -1;
    }
    _PyJitRef s1_data = _PyMethodJit_BeEmitBinop(
        &cp, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, cs1,
        _PyMethodJit_BeConst(&cp, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
    if (emit_copy_short_ascii_fast(m, site->py_word, phase, &cp,
                                   s1_data, out_data, cl1,
                                   src_slot, dst_slot, len_slot,
                                   30, prep2_bid) < 0) {
        return -1;
    }

    MJBlockEmit cp2;
    _PyMethodJit_BeInit(&cp2, m, prep2_bid, site->py_word, phase, NULL);
    _PyJitRef dst_base = _PyMethodJit_BeLoadTpl(&cp2, (uint16_t)dst_slot, _PyJIT_REP_PTR);
    _PyJitRef prev_len = _PyMethodJit_BeLoadTpl(&cp2, (uint16_t)len_slot, _PyJIT_REP_I64);
    _PyJitRef dst2 = _PyMethodJit_BeEmitBinop(
        &cp2, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, dst_base, prev_len);
    _PyJitRef cs2b = _PyMethodJit_BeEmitUnary(
        &cp2, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR,
        site_load_slot(site, &cp2, rhs_slot));
    _PyJitRef cl2b = _PyMethodJit_BeLoadFieldCached(
        &cp2, cs2b, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    _PyJitRef s2_data = _PyMethodJit_BeEmitBinop(
        &cp2, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, cs2b,
        _PyMethodJit_BeConst(&cp2, _PyJIT_REP_I64, (int64_t)sizeof(PyASCIIObject)));
    if (emit_copy_short_ascii_fast(m, site->py_word, phase, &cp2,
                                   s2_data, dst2, cl2b,
                                   src_slot, dst_slot, len_slot,
                                   30, ok_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

static int
emit_compact_ascii_bucket_alloc(MJMethod *m, uint32_t py_word,
                                MJFramePhase phase, int32_t alloc_bid,
                                int32_t init_bid, size_t fl_offset,
                                size_t alloc_bytes, int64_t rc_full,
                                int16_t ok_pslot, int32_t slow_bid,
                                int32_t copy_bid)
{
    MJBlockEmit abe;
    _PyMethodJit_BeInit(&abe, m, alloc_bid, py_word, phase, NULL);
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, py_word, phase, &abe, fl_offset,
            (int)_Py_MIMALLOC_HEAP_OBJECT, alloc_bytes, 0,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, py_word, phase, NULL);
    _PyJitRef u = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    be_store_refcnt_full(&ibe, u, rc_full);
    be_block(&ibe)->term = MJ_TERM_JUMP;
    be_block(&ibe)->succ[0] = copy_bid;
    return 0;
}

/* Inline short compact-ASCII string concatenation (arith.ConcatText) via
 * r12->freelists->ascii_48 (<=15) / ascii_64 (16..31) with minimal CFG blocks
 * (unrolled immediate stores for constant operands, 1-block loop for dynamic). */
int
_PyMethodSpecial_TryInlineConcatText(const MJInlineSite *site, uint16_t *next_slot,
                       MJBlockEmit *be, const _PyJitRef *args,
                       int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    /* Must match _Py_UNICODE_FL_48 / _Py_UNICODE_FL_64 in Objects/unicodeobject.c */
    const uint16_t fl_tag_48 = (uint16_t)(1u << 6);
    const uint16_t fl_tag_64 = (uint16_t)(2u << 6);
    static_assert(sizeof(PyASCIIObject) + 15 + 1 <= 48,
                  "ascii_48 freelist must fit PyASCIIObject + 15 chars + NUL");
    static_assert(sizeof(PyASCIIObject) + 31 + 1 <= 64,
                  "ascii_64 freelist must fit PyASCIIObject + 31 chars + NUL");
    if (!mj_can_inline_freelist_alloc() || !mj_has_compact_ascii_layout() ||
        ok_pslot < 0 || be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 12) {
        return 0;
    }
    int lhs_slot = site_find_src_slot(site, 0);
    int rhs_slot = site_find_src_slot(site, 1);
    if (lhs_slot < 0 || rhs_slot < 0) {
        return 0;
    }

    PyObject *c1_obj = NULL, *c2_obj = NULL;
    Py_ssize_t c1_len = 0, c2_len = 0;
    uint8_t dummy_ch = 0;
    Py_hash_t dummy_h = 0;
    int lhs_const = _PyMethodSpecial_ExtractConstCompactAscii(
        be, args[0], &c1_obj, &c1_len, &dummy_ch, &dummy_h) &&
        c1_len >= 1 && c1_len <= 30;
    int rhs_const = _PyMethodSpecial_ExtractConstCompactAscii(
        be, args[1], &c2_obj, &c2_len, &dummy_ch, &dummy_h) &&
        c2_len >= 1 && c2_len <= 30;
    if (!(lhs_const && rhs_const) && *next_slot + 3u > MJ_EBB_MAX_TPL) {
        return 0;
    }

    MJMethod *m = site->m;
    MJFramePhase phase = be->frame_phase;
    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t alloc48_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t alloc64_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t copy_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || alloc48_bid < 0 || alloc64_bid < 0 || copy_bid < 0) {
        return -1;
    }

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, site->py_word, phase, NULL);
    _PyJitRef slow_args[2] = {
        site_load_slot(site, &sbe, lhs_slot),
        site_load_slot(site, &sbe, rhs_slot),
    };
    init_alloc_slow_cases_block(
        &sbe, _PyJIT_OP_arith_ConcatText, 0, slow_args, 2,
        ok_bid, ok_pslot, err_bid);

    _PyJitRef s1 = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, args[0]);
    _PyJitRef s2 = _PyMethodJit_BeEmitUnary(be, _PyJIT_OP_val_AsObject,
                                            _PyJIT_REP_PTR, args[1]);
    if (be_guard_both_compact_ascii(be, s1, s2, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len1 = lhs_const
        ? _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)c1_len)
        : _PyMethodJit_BeLoadFieldCached(be, s1, _PyJIT_FIELD_Unicode_length,
                                         _PyJIT_REP_I64, -1);
    if (!lhs_const && be_guard_cmp(be, _PyJIT_OP_arith_Ne, len1,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                                   slow_bid) < 0) {
        return -1;
    }
    _PyJitRef len2 = rhs_const
        ? _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)c2_len)
        : _PyMethodJit_BeLoadFieldCached(be, s2, _PyJIT_FIELD_Unicode_length,
                                         _PyJIT_REP_I64, -1);
    if (!rhs_const && be_guard_cmp(be, _PyJIT_OP_arith_Ne, len2,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                                   slow_bid) < 0) {
        return -1;
    }
    _PyJitRef total = be_arith_i64(be, _PyJIT_OP_arith_Add, len1, len2);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, total,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 32),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef is_48 = be_cmp_bool(
        be, _PyJIT_OP_arith_LtU, total,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 16));
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_48;
    be_block(be)->succ[0] = alloc48_bid;
    be_block(be)->succ[1] = alloc64_bid;

    uint16_t base_state = (uint16_t)_PyUnicode_STATE_PACK(
        0, PyUnicode_1BYTE_KIND, 1, 1);
    int64_t rc48 = mj_pack_refcnt_full(1, (uint16_t)(base_state | fl_tag_48));
    int64_t rc64 = mj_pack_refcnt_full(1, (uint16_t)(base_state | fl_tag_64));

    int32_t init48_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t init64_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (init48_bid < 0 || init64_bid < 0) {
        return -1;
    }
    if (emit_compact_ascii_bucket_alloc(
            m, site->py_word, phase, alloc48_bid, init48_bid,
            _PyJit_Fields[_PyJIT_FIELD_FreeLists_ascii_48].offset, 48, rc48,
            ok_pslot, slow_bid, copy_bid) < 0 ||
        emit_compact_ascii_bucket_alloc(
            m, site->py_word, phase, alloc64_bid, init64_bid,
            _PyJit_Fields[_PyJIT_FIELD_FreeLists_ascii_64].offset, 64, rc64,
            ok_pslot, slow_bid, copy_bid) < 0) {
        return -1;
    }

    return emit_concat_copy_body(site, next_slot, phase, copy_bid,
                                 lhs_slot, rhs_slot,
                                 lhs_const, c1_obj, c1_len,
                                 rhs_const, c2_obj, c2_len,
                                 ok_pslot, ok_bid);
}

/* ---- Inline GC tracking and tuple2 freelist recycle ---- */

#ifdef _Py_NO_GC_HEAD
static inline _PyJitRef
be_ptr_sub_imm(MJBlockEmit *be, _PyJitRef a, int64_t imm)
{
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR, a,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, imm));
}

static inline _PyJitRef
be_ptr_and_imm(MJBlockEmit *be, _PyJitRef a, int64_t imm)
{
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_And, _PyJIT_REP_PTR, a,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, imm));
}

static inline _PyJitRef
be_ptr_shr_imm(MJBlockEmit *be, _PyJitRef a, int64_t shift)
{
    return _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Shr, _PyJIT_REP_PTR, a,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, shift));
}

static void
be_emit_gc_card_page_and_bit(MJBlockEmit *be, _PyJitRef obj_ptr,
                             _PyJitRef *out_page, _PyJitRef *out_card_bit)
{
    static_assert(sizeof(((mi_slice_t *)0)->slice_offset) == 4,
                  "inline GC card mark assumes 32-bit mi_slice_t.slice_offset");
    static_assert(sizeof(((mi_page_t *)0)->py_gen0_cards) == 8,
                  "inline GC card mark assumes 64-bit mi_page_t.py_gen0_cards");
    static_assert(sizeof(((PyObject *)0)->ob_gc_bits) == 1,
                  "inline GC card mark assumes 1-byte PyObject.ob_gc_bits");
    static_assert(MI_SMALL_PAGE_SIZE == 65536,
                  "inline GC card mark assumes 64 KiB MI_SMALL_PAGE_SIZE");
    /* Mirror _PyObject_GC_TRACK's mimalloc 1 KiB gen0 card calculation:
     *   seg    = (op - 1) & ~MI_SEGMENT_MASK
     *   diff   = op - seg
     *   slice0 = &seg->slices[diff >> MI_SEGMENT_SLICE_SHIFT]
     *   page   = (uint8_t *)slice0 - slice0->slice_offset
     *   bit    = 1ULL << ((diff >> (MI_SMALL_PAGE_SHIFT - 6)) & 63) */
    _PyJitRef op_m1 = be_ptr_sub_imm(be, obj_ptr, 1);
    _PyJitRef seg = be_ptr_and_imm(be, op_m1, (int64_t)(~MI_SEGMENT_MASK));
    _PyJitRef diff = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR, obj_ptr, seg);
    _PyJitRef idx = be_ptr_shr_imm(be, diff, (int64_t)MI_SEGMENT_SLICE_SHIFT);
    const int64_t slices_off = (int64_t)offsetof(mi_segment_t, slices);
    _PyJitRef slice0;
    if ((sizeof(mi_slice_t) & (sizeof(mi_slice_t) - 1)) == 0) {
        slice0 = be_ptr_at_indexed_off(
            be, seg, idx, __builtin_ctz((unsigned)sizeof(mi_slice_t)),
            slices_off);
    }
    else {
        _PyJitRef slice_off = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Mul, _PyJIT_REP_PTR, idx,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(mi_slice_t)));
        _PyJitRef slices_base = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, seg,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, slices_off));
        slice0 = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, slices_base, slice_off);
    }
    _PyJitRef page_off = _PyMethodJit_BeLoadFieldCached(
        be, slice0, _PyJIT_FIELD_MiSlice_slice_offset, _PyJIT_REP_I64, -1);
    *out_page = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR, slice0, page_off);
    _PyJitRef card_sh = be_ptr_shr_imm(be, diff,
                                       (int64_t)(MI_SMALL_PAGE_SHIFT - 6));
    _PyJitRef card_idx = be_ptr_and_imm(be, card_sh, 63);
    *out_card_bit = be_arith_i64(
        be, _PyJIT_OP_arith_Shl,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1), card_idx);
}

static inline void
be_emit_set_gc_tracked(MJBlockEmit *be, _PyJitRef obj_ptr)
{
    _PyMethodJit_BeInitField(
        be, obj_ptr, _PyJIT_FIELD_Object_gc_bits, -1,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyGC_BITS_TRACKED));
}

static inline void
be_emit_gc_mark_card_at(MJBlockEmit *be, _PyJitRef page, _PyJitRef card_bit)
{
    _PyJitRef cards = _PyMethodJit_BeLoadFieldCached(
        be, page, _PyJIT_FIELD_MiPage_py_gen0_cards, _PyJIT_REP_I64, -1);
    _PyJitRef cards_new = be_arith_i64(be, _PyJIT_OP_arith_Or, cards, card_bit);
    be_store_field(be, page, _PyJIT_FIELD_MiPage_py_gen0_cards, -1, cards_new);
}
#endif

void
_PyMethodSpecial_EmitGcTrackFresh(MJBlockEmit *be, _PyJitRef obj_ptr)
{
#ifdef _Py_NO_GC_HEAD
    be_emit_set_gc_tracked(be, obj_ptr);
    _PyJitRef page = _PyJIT_NO_REF;
    _PyJitRef card_bit = _PyJIT_NO_REF;
    be_emit_gc_card_page_and_bit(be, obj_ptr, &page, &card_bit);
    be_emit_gc_mark_card_at(be, page, card_bit);
#else
    _PyJitRef gc = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj_ptr,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -(int64_t)sizeof(PyGC_Head)));
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, _PyMethodJit_BeThread(be), _PyJIT_FIELD_Thread_interp,
        _PyJIT_REP_PTR, -1);
    _PyJitRef gen0 = _PyMethodJit_BeLoadFieldCached(
        be, interp, _PyJIT_FIELD_Interp_gc_generation0, _PyJIT_REP_PTR, -1);
    _PyJitRef last = _PyMethodJit_BeLoadFieldCached(
        be, gen0, _PyJIT_FIELD_GcLinks_prev, _PyJIT_REP_PTR, -1);
    be_store_field(be, last, _PyJIT_FIELD_GcLinks_next, -1, gc);
    be_store_field(be, gc, _PyJIT_FIELD_GcLinks_prev, -1, last);
    be_store_field(be, gc, _PyJIT_FIELD_GcLinks_next, -1, gen0);
    be_store_field(be, gen0, _PyJIT_FIELD_GcLinks_prev, -1, gc);
    _PyJitRef hs = _PyMethodJit_BeLoadFieldCached(
        be, interp, _PyJIT_FIELD_Interp_gc_heap_size, _PyJIT_REP_I64, -1);
    _PyJitRef hs1 = be_arith_i64(be, _PyJIT_OP_arith_Add, hs,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    be_store_field(be, interp, _PyJIT_FIELD_Interp_gc_heap_size, -1, hs1);
#endif
}

int
_PyMethodSpecial_EmitGcTrackFreshTo(MJBlockEmit *be, _PyJitRef obj_ptr,
                                    uint16_t obj_tpl_slot, int32_t next_bid)
{
#ifdef _Py_NO_GC_HEAD
    be_emit_set_gc_tracked(be, obj_ptr);
    _PyJitRef page = _PyJIT_NO_REF;
    _PyJitRef card_bit = _PyJIT_NO_REF;
    be_emit_gc_card_page_and_bit(be, obj_ptr, &page, &card_bit);
    _PyJitRef cards = _PyMethodJit_BeLoadFieldCached(
        be, page, _PyJIT_FIELD_MiPage_py_gen0_cards, _PyJIT_REP_I64, -1);
    _PyJitRef already = be_arith_i64(be, _PyJIT_OP_arith_And, cards, card_bit);
    _PyJitRef is_set = be_cmp_bool(be, _PyJIT_OP_arith_Ne, already,
                                   _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0));

    MJMethod *m = be->m;
    int32_t mark_bid = _PyMethodJit_NewBlock(m, -1, 1);
    if (mark_bid < 0) {
        return -1;
    }
    MJBlockEmit mbe;
    _PyMethodJit_BeInit(&mbe, m, mark_bid, be->py_word, be->frame_phase, NULL);
    _PyJitRef mobj = _PyMethodJit_BeLoadTpl(&mbe, obj_tpl_slot, _PyJIT_REP_PTR);
    _PyJitRef mpage = _PyJIT_NO_REF;
    _PyJitRef mbit = _PyJIT_NO_REF;
    be_emit_gc_card_page_and_bit(&mbe, mobj, &mpage, &mbit);
    be_emit_gc_mark_card_at(&mbe, mpage, mbit);
    be_block(&mbe)->term = MJ_TERM_JUMP;
    be_block(&mbe)->succ[0] = next_bid;

    MJBlock *b = be_block(be);
    b->term = MJ_TERM_BRANCH;
    b->u.branch.cond = is_set;
    b->succ[0] = next_bid;
    b->succ[1] = mark_bid;
    return m->failed ? -1 : 0;
#else
    (void)obj_tpl_slot;
    _PyMethodSpecial_EmitGcTrackFresh(be, obj_ptr);
    _PyMethodOpt_BlockSetTermJump(be->m, be->bid, next_bid);
    return be->m->failed ? -1 : 0;
#endif
}

static void
be_emit_dec_reftotal(MJBlockEmit *be)
{
#ifdef Py_REF_DEBUG
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, _PyMethodJit_BeThread(be), _PyJIT_FIELD_Thread_interp,
        _PyJIT_REP_PTR, -1);
    int64_t off = (int64_t)offsetof(PyInterpreterState, object_state.reftotal);
    _PyJitRef tot = _PyMethodJit_BeLoadAtOff(be, interp, off, _PyJIT_REP_I64);
    _PyJitRef next = be_arith_i64(be, _PyJIT_OP_arith_Sub, tot,
                                  _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, interp, off, next);
#else
    (void)be;
#endif
}

int
_PyMethodSpecial_GuardTuple2FreelistRecycle(MJBlockEmit *be, _PyJitRef obj,
                                            int32_t slow_bid,
                                            MJTuple2Freelist *out)
{
    _PyJitRef rc = be_load_refcnt(be, obj);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, rc,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1),
                     slow_bid) < 0) {
        return -1;
    }
#ifdef _Py_NO_GC_HEAD
    /* Only recycle uncounted 2-tuples inline; tracked/counted 2-tuples fall
     * back to own.Close -> tuple_dealloc to decrement generations[0].count. */
    _PyJitRef gc_bits = _PyMethodJit_BeLoadFieldCached(
        be, obj, _PyJIT_FIELD_Object_gc_bits, _PyJIT_REP_I64, -1);
    _PyJitRef is_uncounted = be_arith_i64(
        be, _PyJIT_OP_arith_And, gc_bits,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyGC_BITS_UNCOUNTED));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, is_uncounted,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     slow_bid) < 0) {
        return -1;
    }
#endif
    if (be_guard_no_ref_tracer(be, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef fl = be_load_freelist_ptr(
        be, offsetof(struct _Py_freelists, tuples[1]));
    _PyJitRef fl_sz = _PyMethodJit_BeLoadFieldCached(
        be, fl, _PyJIT_FIELD_FreeList_size, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, fl_sz,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)Py_tuple_MAXFREELIST),
                     slow_bid) < 0) {
        return -1;
    }
    out->fls = fl;
    out->fl_sz = fl_sz;
    out->head_off = 0;
    out->size_off = 0;
    return 0;
}

void
_PyMethodSpecial_CommitTuple2FreelistRecycle(MJBlockEmit *be, _PyJitRef obj,
                                             const MJTuple2Freelist *fl)
{
    _PyJitRef head = _PyMethodJit_BeLoadFieldCached(
        be, fl->fls, _PyJIT_FIELD_FreeList_freelist, _PyJIT_REP_PTR, -1);
    /* Writing head at offset 0 links the freelist AND zeroes ob_flags (bytes
     * 6..7 = 0 for canonical pointers, clearing _Py_OBJ_HAVE_GC so GC skips
     * freelist blocks; ob_gc_bits at byte 5 is overwritten by head and cleared
     * when the tuple is popped and re-initialized). */
    be_store_field(be, obj, _PyJIT_FIELD_MiBlock_next, -1, head);
    be_store_field(be, fl->fls, _PyJIT_FIELD_FreeList_freelist, -1, obj);
    _PyJitRef fl_sz1 = be_arith_i64(be, _PyJIT_OP_arith_Add, fl->fl_sz,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    be_store_field(be, fl->fls, _PyJIT_FIELD_FreeList_size, -1, fl_sz1);
    /* Stealing elem0/elem1 leaves their refcounts unchanged and drops obj's
     * sole refcount by 1. */
    be_emit_dec_reftotal(be);
}

/* Fast inline mimalloc + GC allocation for fixed-size __slots__ heap types
 * (no managed dict / inline values / preheader, tp_itemsize == 0,
 * tp_alloc == PyType_GenericAlloc, tp_new == object_new, PyType_IS_GC).
 * Slow fallback calls call.AllocInit via MJ_TERM_CASES.
 * Returns 1 if emitted, 0 if not eligible, -1 on error. */
int
_PyMethodSpecial_EmitAllocSlotsInit(MJMethod *m, uint32_t py_word,
                                    MJBlockEmit *be, PyTypeObject *tp,
                                    _PyJitRef cls_ptr, uint32_t alloc_word,
                                    int publish_ip_on_slow, int16_t cls_slot,
                                    int16_t self_slot, int32_t post_alloc_bid,
                                    int32_t err_bid)
{
#if MJ_CAN_INLINE_MI_HEAP
    if (!mj_can_inline_freelist_alloc() || m->tier == MJ_TIER_BASELINE ||
        tp == NULL || !PyType_Check(tp) ||
        !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || !PyType_IS_GC(tp) ||
        (tp->tp_flags & (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES |
                         Py_TPFLAGS_MANAGED_WEAKREF | Py_TPFLAGS_PREHEADER)) != 0 ||
        _PyType_PreHeaderSize(tp) != 0 ||
        tp->tp_itemsize != 0 ||
        tp->tp_alloc != PyType_GenericAlloc ||
        tp->tp_new != PyBaseObject_Type.tp_new ||
        cls_slot < 0 || self_slot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 10) {
        return 0;
    }
    size_t alloc_bytes = (size_t)tp->tp_basicsize;
    if (alloc_bytes < sizeof(PyObject) || alloc_bytes > 128 ||
        (alloc_bytes % sizeof(PyValue)) != 0 ||
        alloc_bytes > MI_SMALL_SIZE_MAX) {
        return 0;
    }
    size_t wsize = (alloc_bytes + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    if (wsize >= MI_PAGES_DIRECT) {
        return 0;
    }

    int32_t slow_bid = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t init_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (slow_bid < 0 || init_bid < 0) {
        return -1;
    }
    _PyMethodJit_BeStoreTpl(be, (uint16_t)cls_slot, cls_ptr);

    MJBlockEmit sbe;
    _PyMethodJit_BeInit(&sbe, m, slow_bid, py_word, be->frame_phase, NULL);
    if (publish_ip_on_slow) {
        _PyMethodJit_BePublishIp(&sbe);
    }
    _PyJitRef slow_args[4] = {
        _PyMethodJit_BeThread(&sbe),
        _PyMethodJit_BeFrame(&sbe),
        _PyMethodJit_BeLoadTpl(&sbe, (uint16_t)cls_slot, _PyJIT_REP_PTR),
        _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&m->words[alloc_word]),
    };
    init_alloc_slow_cases_block(
        &sbe, _PyJIT_OP_call_AllocInit, 0, slow_args, 4,
        post_alloc_bid, self_slot, err_bid);

    if (emit_mi_heap_pop_in_block(be, (int)_Py_MIMALLOC_HEAP_GC, alloc_bytes, 1,
                                  self_slot, init_bid, slow_bid) < 0) {
        return -1;
    }

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, py_word, be->frame_phase, NULL);
    _PyJitRef obj = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)self_slot, _PyJIT_REP_PTR);
    be_store_refcnt_full(&ibe, obj, mj_pack_refcnt_full(1, _Py_OBJ_HAVE_GC));
    _PyJitRef cls_p = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)cls_slot, _PyJIT_REP_PTR);
    _PyJitRef cls_w = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_FromObject, _PyJIT_REP_WORD, cls_p);
    _PyJitRef cls_own_w = _PyMethodJit_BeDup(&ibe, cls_w);
    _PyJitRef cls_own_p = _PyMethodJit_BeEmitUnary(
        &ibe, _PyJIT_OP_val_AsObject, _PyJIT_REP_PTR, cls_own_w);
    _PyMethodJit_BeInitField(&ibe, obj, _PyJIT_FIELD_Object_type, -1, cls_own_p);
    size_t nqwords = (alloc_bytes - sizeof(PyObject)) / sizeof(PyValue);
    if (nqwords > 0) {
        _PyJitRef zword = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_WORD, 0);
        for (size_t i = 0; i < nqwords; i++) {
            _PyMethodJit_BeStoreAtOff(
                &ibe, obj, (int64_t)(sizeof(PyObject) + i * sizeof(PyValue)),
                zword);
        }
    }
    if (_PyMethodSpecial_EmitGcTrackFreshTo(
            &ibe, obj, (uint16_t)self_slot, post_alloc_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
#else
    (void)m; (void)py_word; (void)be; (void)tp; (void)cls_ptr;
    (void)alloc_word; (void)publish_ip_on_slow; (void)cls_slot;
    (void)self_slot; (void)post_alloc_bid; (void)err_bid;
    return 0;
#endif
}
#endif  /* _PY_JIT_SUPPORTED */
