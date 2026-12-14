/* Hand-lowered freelist + mimalloc inline allocator pops and compact-ASCII
 * string concat/alloc fast paths for the method JIT (Python/jit/method/special_alloc.c). */

#include "Python.h"
#include "pycore_dict.h"
#include "pycore_freelist_state.h"
#include "pycore_gc.h"
#include "pycore_global_objects.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_ir.h"
#include "pycore_list.h"
#include "pycore_object.h"
#include "pycore_object_alloc.h"
#include "pycore_runtime.h"
#include "pycore_setobject.h"
#include "pycore_tuple.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "special.h"

/* ---- tstate->freelists inline allocation pops -------------------------- */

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
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = ok_bid;
    return m->failed ? -1 : 1;
}

/* ---- Thread-direct freelist + mimalloc pages_free_direct fast pop ------ */

#if defined(WITH_MIMALLOC) && \
    !defined(Py_TRACE_REFS) && defined(_Py_NO_GC_HEAD) && \
    !defined(MI_ENCODE_FREELIST) && !MI_PADDING && !MI_DEBUG && \
    !MI_STAT && !MI_SECURE && !MI_GUARDED && !MI_TRACK_ENABLED && !MI_TSAN
#  define MJ_CAN_INLINE_MI_HEAP 1
#else
#  define MJ_CAN_INLINE_MI_HEAP 0
#endif

static int
be_emit_gc_count_bump_or_slow(MJBlockEmit *be, int32_t slow_bid)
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
    _PyJitRef cnt1 = be_arith_i64(
        be, _PyJIT_OP_arith_Add, cnt,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreU32At(be, interp, cnt_off, cnt1);
    return 0;
}

static int
emit_freelist_or_mi_heap_pop_ex(MJMethod *m, uint32_t py_word,
                                MJFramePhase phase, MJBlockEmit *be,
                                size_t fl_offset, int heap_id,
                                size_t alloc_bytes, int is_gc,
                                int fl_uncounted_gc,
                                int16_t obj_slot, int32_t init_bid,
                                int32_t slow_bid)
{
    static_assert(offsetof(PyObject, ob_refcnt_full) == 0,
                  "freelist pop expects ob_refcnt_full at offset 0");
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "freelist pop expects ob_refcnt at offset 0");
    static_assert(offsetof(PyObject, ob_flags) == 6,
                  "freelist pop expects ob_flags at offset 6");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt_full) == 8,
                  "freelist pop expects 8-byte ob_refcnt_full");
    static_assert(sizeof(((struct _Py_freelist *)0)->size) == 8,
                  "freelist pop expects 8-byte _Py_freelist.size");
    int32_t empty_bid = slow_bid;
#if MJ_CAN_INLINE_MI_HEAP
    size_t wsize = (alloc_bytes + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    if (m->tier != MJ_TIER_BASELINE &&
        alloc_bytes > 0 && alloc_bytes <= MI_SMALL_SIZE_MAX &&
        wsize < MI_PAGES_DIRECT && heap_id >= 0 &&
        heap_id < _Py_MIMALLOC_HEAP_COUNT)
    {
        static_assert(offsetof(_PyThreadStateImpl, base) == 0,
                      "mi_heap pop requires _PyThreadStateImpl.base at 0");
        static_assert(sizeof(((mi_page_t *)0)->used) == 2,
                      "mi_heap pop expects 16-bit mi_page_t.used");
        static_assert(offsetof(mi_block_t, next) == 0 &&
                      sizeof(mi_encoded_t) == 8,
                      "mi_heap pop expects 64-bit mi_block_t.next at 0");
        empty_bid = _PyMethodJit_NewBlock(m, -1, 1);
        if (empty_bid < 0) {
            return -1;
        }
        MJBlockEmit mbe;
        _PyMethodJit_BeInit(&mbe, m, empty_bid, py_word, phase, NULL);
        _PyJitRef tstate = _PyMethodJit_BeThread(&mbe);

        /* Guard default mimalloc object allocator (catches PYTHONMALLOC=debug,
         * tracemalloc, and custom PyMem_SetAllocator hooks) and ref tracer. */
        _PyJitRef alloc_slot = _PyMethodJit_BeConst(
            &mbe, _PyJIT_REP_PTR,
            (int64_t)(uintptr_t)&_PyRuntime.allocators.standard.obj.malloc);
        _PyJitRef cur_alloc = _PyMethodJit_BeLoadAtOff(
            &mbe, alloc_slot, 0, _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Eq, cur_alloc,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_PTR,
                                              (int64_t)(uintptr_t)_PyObject_MiMalloc),
                         slow_bid) < 0) {
            return -1;
        }
        _PyJitRef tracer_addr = _PyMethodJit_BeConst(
            &mbe, _PyJIT_REP_PTR,
            (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
        _PyJitRef tracer = _PyMethodJit_BeLoadAtOff(
            &mbe, tracer_addr, 0, _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Eq, tracer,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_PTR, 0),
                         slow_bid) < 0) {
            return -1;
        }
        _PyJitRef mi_init = _PyMethodJit_BeLoadU32At(
            &mbe, tstate,
            (int64_t)offsetof(_PyThreadStateImpl, mimalloc.initialized));
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Ne, mi_init,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 0),
                         slow_bid) < 0) {
            return -1;
        }

        int64_t page_off =
            (int64_t)offsetof(_PyThreadStateImpl, mimalloc.heaps) +
            (int64_t)heap_id * (int64_t)sizeof(mi_heap_t) +
            (int64_t)offsetof(mi_heap_t, pages_free_direct) +
            (int64_t)wsize * (int64_t)sizeof(mi_page_t *);
        _PyJitRef page = _PyMethodJit_BeLoadAtOff(
            &mbe, tstate, page_off, _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Ne, page,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_PTR, 0),
                         slow_bid) < 0) {
            return -1;
        }
        _PyJitRef block = _PyMethodJit_BeLoadAtOff(
            &mbe, page, (int64_t)offsetof(mi_page_t, free), _PyJIT_REP_PTR);
        if (be_guard_cmp(&mbe, _PyJIT_OP_arith_Ne, block,
                         _PyMethodJit_BeConst(&mbe, _PyJIT_REP_PTR, 0),
                         slow_bid) < 0) {
            return -1;
        }

        /* Mirror _PyObject_GC_Link before mutating page->free: guard
         * 0 <= count < threshold < 0x80000000 so count + 1 <= threshold. */
        if (is_gc && be_emit_gc_count_bump_or_slow(&mbe, slow_bid) < 0) {
            return -1;
        }

        /* Commit mimalloc fast pop: page->free = block->next; page->used++; */
        _PyJitRef next = _PyMethodJit_BeLoadAtOff(&mbe, block, 0, _PyJIT_REP_PTR);
        (void)_PyMethodJit_BeEmitOp(
            &mbe, _PyJIT_OP_mem_Prefetch, _PyJIT_REP_NONE, 0, 0, &next, 1);
        _PyMethodJit_BeStoreAtOff(
            &mbe, page, (int64_t)offsetof(mi_page_t, free), next);
        _PyJitRef used = _PyMethodJit_BeLoadU16At(
            &mbe, page, (int64_t)offsetof(mi_page_t, used));
        _PyJitRef used1 = be_arith_i64(
            &mbe, _PyJIT_OP_arith_Add, used,
            _PyMethodJit_BeConst(&mbe, _PyJIT_REP_I64, 1));
        _PyJitRef st_args[2] = {page, used1};
        (void)_PyMethodJit_BeEmitOp(
            &mbe, _PyJIT_OP_mem_Store16, _PyJIT_REP_NONE, 0,
            (int64_t)offsetof(mi_page_t, used), st_args, 2);
        be_emit_inc_reftotal(&mbe);
        _PyMethodJit_BeStoreTpl(&mbe, (uint16_t)obj_slot, block);
        be_block(&mbe)->term = MJ_TERM_JUMP;
        be_block(&mbe)->succ[0] = init_bid;
    }
#else
    (void)py_word; (void)phase; (void)heap_id; (void)alloc_bytes; (void)is_gc;
#endif

    /* Fast path: pop from tstate->freelists + fl_offset; on empty freelist
     * fall into empty_bid (mi_heap pop or slow_bid), on active ref tracer
     * jump directly to slow_bid. */
    _PyJitRef fls = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, freelists), _PyJIT_REP_PTR);
    int64_t head_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, freelist));
    int64_t size_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, size));
    _PyJitRef head = _PyMethodJit_BeLoadAtOff(be, fls, head_off, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, head,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     empty_bid) < 0) {
        return -1;
    }
    _PyJitRef fl_tracer_addr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR,
        (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    _PyJitRef fl_tracer = _PyMethodJit_BeLoadAtOff(
        be, fl_tracer_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, fl_tracer,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     slow_bid) < 0) {
        return -1;
    }
    /* When popping from an uncounted container freelist for an immediately
     * tracked allocation, bump generations[0].count before committing pop. */
    if (fl_uncounted_gc && be_emit_gc_count_bump_or_slow(be, slow_bid) < 0) {
        return -1;
    }
    _PyJitRef fl_next = _PyMethodJit_BeLoadAtOff(be, head, 0, _PyJIT_REP_PTR);
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Prefetch, _PyJIT_REP_NONE, 0, 0, &fl_next, 1);
    _PyMethodJit_BeStoreAtOff(be, fls, head_off, fl_next);
    _PyJitRef sz = _PyMethodJit_BeLoadAtOff(be, fls, size_off, _PyJIT_REP_I64);
    _PyJitRef sz1 = be_arith_i64(
        be, _PyJIT_OP_arith_Sub, sz,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, fls, size_off, sz1);
    be_emit_inc_reftotal(be);
    _PyMethodJit_BeStoreTpl(be, (uint16_t)obj_slot, head);
    be_block(be)->term = MJ_TERM_JUMP;
    be_block(be)->succ[0] = init_bid;
    be_block(be)->succ[1] = -1;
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

int
_PyMethodSpecial_TryInlineBuildList(const MJInlineSite *site, uint16_t *next_slot,
                      MJBlockEmit *be, const _PyJitRef *args,
                      int32_t ok_bid, int16_t ok_pslot, int32_t err_bid)
{
    static_assert(sizeof(PyListObject) % sizeof(PyValue) == 0,
                  "inline embedded list expects PyValue-aligned PyListObject");
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "inline embedded list expects ob_refcnt at offset 0");
    static_assert(offsetof(PyObject, ob_flags) == 6,
                  "inline embedded list expects ob_flags at offset 6");
    static_assert(sizeof(((PyObject *)0)->ob_refcnt_full) == 8,
                  "inline embedded list expects 8-byte ob_refcnt_full");
    if (!mj_can_inline_freelist_alloc() || ok_pslot < 0 ||
        be_block(be)->nguards >= MJ_MAX_BLOCK_GUARDS - 8) {
        return 0;
    }
    const _PyJitIR *ir = be_block(be)->ir;
    if (args[1] >= ir->nins || ir->ins[args[1]].op != _PyJIT_OP_trace_Const) {
        return 0;
    }
    int64_t n = ir->ins[args[1]].imm;
    if (n < 0 || n > _Py_LIST_EMBEDDED_CAPACITY) {
        return 0;
    }
    MJMethod *m = site->m;
    int16_t items_slot = -1;
    if (n > 0) {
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
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_BuildList;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 0;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = n > 0
        ? _PyMethodJit_BeLoadTpl(&sbe, (uint16_t)items_slot, _PyJIT_REP_PTR)
        : _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, 0);
    sb->u.cases.call_args[1] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, n);
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

    size_t emb_bytes = sizeof(PyListObject) +
                       _Py_LIST_EMBEDDED_CAPACITY * sizeof(PyValue);
#ifdef _Py_NO_GC_HEAD
    int is_counted = (n > 0) ? 1 : 0;
    if (emit_freelist_or_mi_heap_pop_ex(
            m, site->py_word, be->frame_phase, be,
            offsetof(struct _Py_freelists, embedded_lists),
            (int)_Py_MIMALLOC_HEAP_GC, emb_bytes, is_counted, is_counted,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
#else
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, be->frame_phase, be,
            offsetof(struct _Py_freelists, embedded_lists),
            (int)_Py_MIMALLOC_HEAP_GC, emb_bytes, 1,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
#endif

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef emb = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    int64_t rc_full = mj_pack_refcnt_full(
        1, (uint16_t)(_Py_OBJ_HAVE_GC | _Py_OBJ_LIST_EMBEDDED));
#ifdef _Py_NO_GC_HEAD
    if (n == 0) {
        static_assert(offsetof(PyObject, ob_gc_bits) == 5,
                      "inline uncounted rc_full expects ob_gc_bits at byte 5");
        rc_full |= ((int64_t)_PyGC_BITS_UNCOUNTED << 40);
    }
#endif
    _PyMethodJit_BeStoreAtOff(
        &ibe, emb, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeInitField(
        &ibe, emb, _PyJIT_FIELD_Object_type, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyList_Type));
    _PyMethodJit_BeInitField(
        &ibe, emb, _PyJIT_FIELD_List_size, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, n));
    _PyJitRef inline_items = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, emb,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)sizeof(PyListObject)));
    _PyMethodJit_BeInitField(
        &ibe, emb, _PyJIT_FIELD_List_items, -1, inline_items);
    _PyMethodJit_BeInitField(
        &ibe, emb, _PyJIT_FIELD_List_allocated, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, _Py_LIST_EMBEDDED_CAPACITY));
    if (n > 0) {
        _PyJitRef src_items = _PyMethodJit_BeLoadTpl(
            &ibe, (uint16_t)items_slot, _PyJIT_REP_PTR);
        for (int64_t k = 0; k < n; k++) {
            int64_t src_off = k * (int64_t)sizeof(PyValue);
            int64_t dst_off = (int64_t)sizeof(PyListObject) + src_off;
            _PyJitRef v = _PyMethodJit_BeLoadAtOff(&ibe, src_items, src_off, _PyJIT_REP_WORD);
            _PyMethodJit_BeStoreAtOff(&ibe, emb, dst_off, v);
        }
    }
#ifdef _Py_NO_GC_HEAD
    else {
        /* Empty `[]` starts untracked and uncounted via ob_refcnt_full. */
        MJBlock *ib = be_block(&ibe);
        ib->term = MJ_TERM_JUMP;
        ib->succ[0] = ok_bid;
        return m->failed ? -1 : 1;
    }
#endif
    if (_PyMethodSpecial_EmitGcTrackFreshTo(&ibe, emb, (uint16_t)ok_pslot, ok_bid) < 0) {
        return -1;
    }
    return m->failed ? -1 : 1;
}

/* Inline empty `{}` allocation (obj.BuildMap with count == 0) via
 * tstate->freelists->dicts with mi_heap GC fallback. */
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
    if (args[1] >= ir->nins || ir->ins[args[1]].op != _PyJIT_OP_trace_Const ||
        ir->ins[args[1]].imm != 0) {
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
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_obj_BuildMap;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = site_needs_drain(site, _PyJIT_OP_obj_BuildMap);
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, 0);
    sb->u.cases.call_args[1] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, 0);
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

#ifdef _Py_NO_GC_HEAD
    if (emit_freelist_or_mi_heap_pop_ex(
            m, site->py_word, be->frame_phase, be,
            offsetof(struct _Py_freelists, dicts),
            (int)_Py_MIMALLOC_HEAP_GC, sizeof(PyDictObject), 0, 0,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
#else
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, be->frame_phase, be,
            offsetof(struct _Py_freelists, dicts),
            (int)_Py_MIMALLOC_HEAP_GC, sizeof(PyDictObject), 1,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
#endif

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef mp = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    int64_t rc_full = mj_pack_refcnt_full(1, _Py_OBJ_HAVE_GC);
#ifdef _Py_NO_GC_HEAD
    static_assert(offsetof(PyObject, ob_gc_bits) == 5,
                  "inline uncounted rc_full expects ob_gc_bits at byte 5");
    rc_full |= ((int64_t)_PyGC_BITS_UNCOUNTED << 40);
#endif
    _PyJitRef zero = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0);
    _PyMethodJit_BeStoreAtOff(
        &ibe, mp, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeInitField(
        &ibe, mp, _PyJIT_FIELD_Object_type, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PyDict_Type));
    _PyMethodJit_BeStoreAtOff(
        &ibe, mp, (int64_t)offsetof(PyDictObject, ma_used), zero);
    _PyMethodJit_BeInitField(
        &ibe, mp, _PyJIT_FIELD_Dict_watcher_tag, -1, zero);
    _PyMethodJit_BeInitField(
        &ibe, mp, _PyJIT_FIELD_Dict_keys, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)empty_keys));
    _PyMethodJit_BeInitField(
        &ibe, mp, _PyJIT_FIELD_Dict_values, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR, 0));
#ifdef _Py_NO_GC_HEAD
    MJBlock *ib = be_block(&ibe);
    ib->term = MJ_TERM_JUMP;
    ib->succ[0] = ok_bid;
#else
    if (_PyMethodSpecial_EmitGcTrackFreshTo(&ibe, mp, (uint16_t)ok_pslot, ok_bid) < 0) {
        return -1;
    }
#endif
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
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = call_op;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = site_needs_drain(site, call_op);
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    if (!is_ctor) {
        sb->u.cases.call_nargs = 2;
        sb->u.cases.call_args[0] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_PTR, 0);
        sb->u.cases.call_args[1] = _PyMethodJit_BeConst(&sbe, _PyJIT_REP_SIZE, 0);
    }
    else {
        int fn_slot = (int)IR_B(wp[0]);
        sb->u.cases.call_nargs = 4;
        sb->u.cases.call_args[0] = _PyMethodJit_BeThread(&sbe);
        sb->u.cases.call_args[1] = _PyMethodJit_BeFrame(&sbe);
        sb->u.cases.call_args[2] = site_load_slot(site, &sbe, fn_slot);
        sb->u.cases.call_args[3] = _PyMethodJit_BeConst(
            &sbe, _PyJIT_REP_PTR, (int64_t)(uintptr_t)wp);
    }
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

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

#ifdef _Py_NO_GC_HEAD
    if (emit_freelist_or_mi_heap_pop_ex(
            m, site->py_word, be->frame_phase, be,
            offsetof(struct _Py_freelists, sets),
            (int)_Py_MIMALLOC_HEAP_GC, sizeof(PySetObject), 0, 0,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
#else
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, be->frame_phase, be,
            offsetof(struct _Py_freelists, sets),
            (int)_Py_MIMALLOC_HEAP_GC, sizeof(PySetObject), 1,
            ok_pslot, init_bid, slow_bid) < 0) {
        return -1;
    }
#endif

    MJBlockEmit ibe;
    _PyMethodJit_BeInit(&ibe, m, init_bid, site->py_word, be->frame_phase, NULL);
    _PyJitRef sp = _PyMethodJit_BeLoadTpl(&ibe, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    int64_t rc_full = mj_pack_refcnt_full(1, _Py_OBJ_HAVE_GC);
#ifdef _Py_NO_GC_HEAD
    rc_full |= ((int64_t)_PyGC_BITS_UNCOUNTED << 40);
#endif
    _PyJitRef zero = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, 0);
    _PyJitRef neg1 = _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, -1);
    _PyJitRef small_off = _PyMethodJit_BeConst(
        &ibe, _PyJIT_REP_I64, (int64_t)offsetof(PySetObject, smalltable));
    _PyJitRef small_ptr = _PyMethodJit_BeEmitBinop(
        &ibe, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, sp, small_off);
    _PyMethodJit_BeStoreAtOff(
        &ibe, sp, (int64_t)offsetof(PyObject, ob_refcnt_full),
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, rc_full));
    _PyMethodJit_BeInitField(
        &ibe, sp, _PyJIT_FIELD_Object_type, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR,
                             (int64_t)(uintptr_t)&PySet_Type));
    _PyMethodJit_BeInitField(&ibe, sp, _PyJIT_FIELD_Set_fill, -1, zero);
    _PyMethodJit_BeInitField(&ibe, sp, _PyJIT_FIELD_Set_used, -1, zero);
    _PyMethodJit_BeInitField(
        &ibe, sp, _PyJIT_FIELD_Set_mask, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_I64, (int64_t)(PySet_MINSIZE - 1)));
    _PyMethodJit_BeInitField(&ibe, sp, _PyJIT_FIELD_Set_table, -1, small_ptr);
    _PyMethodJit_BeInitField(&ibe, sp, _PyJIT_FIELD_Set_hash, -1, neg1);
    _PyMethodJit_BeInitField(&ibe, sp, _PyJIT_FIELD_Set_finger, -1, zero);
    _PyMethodJit_BeInitField(
        &ibe, sp, _PyJIT_FIELD_Set_weakreflist, -1,
        _PyMethodJit_BeConst(&ibe, _PyJIT_REP_PTR, 0));
    static_assert(sizeof(((PySetObject *)0)->smalltable) == PySet_MINSIZE * 16,
                  "inline set() init assumes 16-byte setentry smalltable");
    for (int i = 0; i < PySet_MINSIZE * 2; i++) {
        _PyMethodJit_BeStoreAtOff(
            &ibe, sp,
            (int64_t)offsetof(PySetObject, smalltable) + (int64_t)i * 8,
            zero);
    }
#ifdef _Py_NO_GC_HEAD
    MJBlock *ib = be_block(&ibe);
    ib->term = MJ_TERM_JUMP;
    ib->succ[0] = ok_bid;
#else
    if (_PyMethodSpecial_EmitGcTrackFreshTo(&ibe, sp, (uint16_t)ok_pslot, ok_bid) < 0) {
        return -1;
    }
#endif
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
    MJBlock *sb = &m->blocks[slow_bid];
    sb->term = MJ_TERM_CASES;
    sb->u.cases.call_op = _PyJIT_OP_arith_ConcatText;
    sb->u.cases.call_nargs = 2;
    sb->u.cases.ncases = 2;
    sb->u.cases.drain_after = 0;
    sb->u.cases.call_out_slot = _PyJIT_NO_REF;
    sb->u.cases.call_args[0] = site_load_slot(site, &sbe, lhs_slot);
    sb->u.cases.call_args[1] = site_load_slot(site, &sbe, rhs_slot);
    sb->succ[0] = ok_bid;
    sb->succ[1] = err_bid;
    sb->u.cases.payload_slot[0] = ok_pslot;
    sb->u.cases.payload_slot[1] = -1;
    sb->u.cases.second_slot[0] = -1;
    sb->u.cases.second_slot[1] = -1;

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

    MJBlockEmit a48;
    _PyMethodJit_BeInit(&a48, m, alloc48_bid, site->py_word, phase, NULL);
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, phase, &a48,
            offsetof(struct _Py_freelists, ascii_48),
            (int)_Py_MIMALLOC_HEAP_OBJECT, 48, 0,
            ok_pslot, init48_bid, slow_bid) < 0) {
        return -1;
    }
    MJBlockEmit i48;
    _PyMethodJit_BeInit(&i48, m, init48_bid, site->py_word, phase, NULL);
    _PyJitRef u48 = _PyMethodJit_BeLoadTpl(&i48, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(&i48, u48, (int64_t)offsetof(PyObject, ob_refcnt_full),
                              _PyMethodJit_BeConst(&i48, _PyJIT_REP_I64, rc48));
    be_block(&i48)->term = MJ_TERM_JUMP;
    be_block(&i48)->succ[0] = copy_bid;

    MJBlockEmit a64;
    _PyMethodJit_BeInit(&a64, m, alloc64_bid, site->py_word, phase, NULL);
    if (_PyMethodSpecial_EmitFreelistOrMiHeapPop(
            m, site->py_word, phase, &a64,
            offsetof(struct _Py_freelists, ascii_64),
            (int)_Py_MIMALLOC_HEAP_OBJECT, 64, 0,
            ok_pslot, init64_bid, slow_bid) < 0) {
        return -1;
    }
    MJBlockEmit i64;
    _PyMethodJit_BeInit(&i64, m, init64_bid, site->py_word, phase, NULL);
    _PyJitRef u64 = _PyMethodJit_BeLoadTpl(&i64, (uint16_t)ok_pslot, _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(&i64, u64, (int64_t)offsetof(PyObject, ob_refcnt_full),
                              _PyMethodJit_BeConst(&i64, _PyJIT_REP_I64, rc64));
    be_block(&i64)->term = MJ_TERM_JUMP;
    be_block(&i64)->succ[0] = copy_bid;

    return emit_concat_copy_body(site, next_slot, phase, copy_bid,
                                 lhs_slot, rhs_slot,
                                 lhs_const, c1_obj, c1_len,
                                 rhs_const, c2_obj, c2_len,
                                 ok_pslot, ok_bid);
}

/* ---- Inline GC tracking & tuple2 freelist recycle (single JIT owner) --- */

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
    _PyJitRef slice0;
    if ((sizeof(mi_slice_t) & (sizeof(mi_slice_t) - 1)) == 0) {
        slice0 = be_ptr_at_indexed_off(
            be, seg, idx, __builtin_ctz((unsigned)sizeof(mi_slice_t)),
            (int64_t)offsetof(mi_segment_t, slices));
    }
    else {
        _PyJitRef slice_off = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_arith_Mul, _PyJIT_REP_PTR, idx,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)sizeof(mi_slice_t)));
        _PyJitRef slices_base = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, seg,
            _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                 (int64_t)offsetof(mi_segment_t, slices)));
        slice0 = _PyMethodJit_BeEmitBinop(
            be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, slices_base, slice_off);
    }
    _PyJitRef page_off = _PyMethodJit_BeLoadU32At(
        be, slice0, (int64_t)offsetof(mi_slice_t, slice_offset));
    *out_page = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_arith_Sub, _PyJIT_REP_PTR, slice0, page_off);
    _PyJitRef card_sh = be_ptr_shr_imm(be, diff,
                                       (int64_t)(MI_SMALL_PAGE_SHIFT - 6));
    _PyJitRef card_idx = be_ptr_and_imm(be, card_sh, 63);
    *out_card_bit = be_arith_i64(
        be, _PyJIT_OP_arith_Shl,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1), card_idx);
}
#endif

void
_PyMethodSpecial_EmitGcTrackFresh(MJBlockEmit *be, _PyJitRef obj_ptr)
{
#ifdef _Py_NO_GC_HEAD
    _PyJitRef track_args[2] = {
        obj_ptr,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyGC_BITS_TRACKED),
    };
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE, 0,
        (int64_t)offsetof(PyObject, ob_gc_bits), track_args, 2);
    _PyJitRef page = _PyJIT_NO_REF;
    _PyJitRef card_bit = _PyJIT_NO_REF;
    be_emit_gc_card_page_and_bit(be, obj_ptr, &page, &card_bit);
    int64_t cards_off = (int64_t)offsetof(mi_page_t, py_gen0_cards);
    _PyJitRef cards = _PyMethodJit_BeLoadAtOff(be, page, cards_off, _PyJIT_REP_I64);
    _PyJitRef cards_new = be_arith_i64(be, _PyJIT_OP_arith_Or, cards, card_bit);
    _PyMethodJit_BeStoreAtOff(be, page, cards_off, cards_new);
#else
    _PyJitRef gc = _PyMethodJit_BeEmitBinop(
        be, _PyJIT_OP_obj_AddressAt, _PyJIT_REP_PTR, obj_ptr,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, -(int64_t)sizeof(PyGC_Head)));
    _PyJitRef interp = _PyMethodJit_BeLoadFieldCached(
        be, _PyMethodJit_BeThread(be), _PyJIT_FIELD_Thread_interp,
        _PyJIT_REP_PTR, -1);
    _PyJitRef gen0 = _PyMethodJit_BeLoadAtOff(
        be, interp, (int64_t)offsetof(PyInterpreterState, gc.generation0),
        _PyJIT_REP_PTR);
    _PyJitRef last = _PyMethodJit_BeLoadAtOff(
        be, gen0, (int64_t)offsetof(PyGC_Head, _gc_prev), _PyJIT_REP_PTR);
    _PyMethodJit_BeStoreAtOff(
        be, last, (int64_t)offsetof(PyGC_Head, _gc_next), gc);
    _PyMethodJit_BeStoreAtOff(
        be, gc, (int64_t)offsetof(PyGC_Head, _gc_prev), last);
    _PyMethodJit_BeStoreAtOff(
        be, gc, (int64_t)offsetof(PyGC_Head, _gc_next), gen0);
    _PyMethodJit_BeStoreAtOff(
        be, gen0, (int64_t)offsetof(PyGC_Head, _gc_prev), gc);
    int64_t hs_off = (int64_t)offsetof(PyInterpreterState, gc.heap_size);
    _PyJitRef hs = _PyMethodJit_BeLoadAtOff(be, interp, hs_off, _PyJIT_REP_I64);
    _PyJitRef hs1 = be_arith_i64(be, _PyJIT_OP_arith_Add, hs,
                                 _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, interp, hs_off, hs1);
#endif
}

int
_PyMethodSpecial_EmitGcTrackFreshTo(MJBlockEmit *be, _PyJitRef obj_ptr,
                                    uint16_t obj_tpl_slot, int32_t next_bid)
{
#ifdef _Py_NO_GC_HEAD
    _PyJitRef track_args[2] = {
        obj_ptr,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyGC_BITS_TRACKED),
    };
    (void)_PyMethodJit_BeEmitOp(
        be, _PyJIT_OP_mem_Store8, _PyJIT_REP_NONE, 0,
        (int64_t)offsetof(PyObject, ob_gc_bits), track_args, 2);
    _PyJitRef page = _PyJIT_NO_REF;
    _PyJitRef card_bit = _PyJIT_NO_REF;
    be_emit_gc_card_page_and_bit(be, obj_ptr, &page, &card_bit);
    int64_t cards_off = (int64_t)offsetof(mi_page_t, py_gen0_cards);
    _PyJitRef cards = _PyMethodJit_BeLoadAtOff(be, page, cards_off, _PyJIT_REP_I64);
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
    _PyJitRef mcards = _PyMethodJit_BeLoadAtOff(&mbe, mpage, cards_off, _PyJIT_REP_I64);
    _PyJitRef mnew = be_arith_i64(&mbe, _PyJIT_OP_arith_Or, mcards, mbit);
    _PyMethodJit_BeStoreAtOff(&mbe, mpage, cards_off, mnew);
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
    MJBlock *b = be_block(be);
    b->term = MJ_TERM_JUMP;
    b->succ[0] = next_bid;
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
    static_assert(offsetof(PyObject, ob_refcnt_full) == 0,
                  "tuple2 recycle expects ob_refcnt_full at offset 0");
    static_assert(offsetof(PyObject, ob_refcnt) == 0,
                  "tuple2 recycle expects ob_refcnt at offset 0");
    static_assert(sizeof(((struct _Py_freelist *)0)->size) == 8,
                  "tuple2 recycle expects 8-byte _Py_freelist.size");

    _PyJitRef rc = _PyMethodJit_BeLoadU32At(
        be, obj, (int64_t)offsetof(PyObject, ob_refcnt));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, rc,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1),
                     slow_bid) < 0) {
        return -1;
    }
#ifdef _Py_NO_GC_HEAD
    /* Only recycle uncounted 2-tuples inline; tracked/counted 2-tuples fall
     * back to own.Close -> tuple_dealloc to decrement generations[0].count. */
    _PyJitRef gc_bits = _PyMethodJit_BeLoadU8At(
        be, obj, (int64_t)offsetof(PyObject, ob_gc_bits));
    _PyJitRef is_uncounted = be_arith_i64(
        be, _PyJIT_OP_arith_And, gc_bits,
        _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_PyGC_BITS_UNCOUNTED));
    if (be_guard_cmp(be, _PyJIT_OP_arith_Ne, is_uncounted,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0),
                     slow_bid) < 0) {
        return -1;
    }
#endif
    _PyJitRef tracer_addr = _PyMethodJit_BeConst(
        be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&_PyRuntime.ref_tracer.tracer_func);
    _PyJitRef tracer = _PyMethodJit_BeLoadAtOff(be, tracer_addr, 0, _PyJIT_REP_PTR);
    if (be_guard_cmp(be, _PyJIT_OP_arith_Eq, tracer,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, 0),
                     slow_bid) < 0) {
        return -1;
    }
    _PyJitRef fls = _PyMethodJit_BeLoadAtOff(
        be, _PyMethodJit_BeThread(be),
        (int64_t)offsetof(PyThreadState, freelists), _PyJIT_REP_PTR);
    const size_t fl_offset = offsetof(struct _Py_freelists, tuples[1]);
    int64_t head_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, freelist));
    int64_t size_off = (int64_t)(fl_offset + offsetof(struct _Py_freelist, size));
    _PyJitRef fl_sz = _PyMethodJit_BeLoadAtOff(be, fls, size_off, _PyJIT_REP_I64);
    if (be_guard_cmp(be, _PyJIT_OP_arith_LtU, fl_sz,
                     _PyMethodJit_BeConst(be, _PyJIT_REP_I64,
                                          (int64_t)Py_tuple_MAXFREELIST),
                     slow_bid) < 0) {
        return -1;
    }
    out->fls = fls;
    out->fl_sz = fl_sz;
    out->head_off = head_off;
    out->size_off = size_off;
    return 0;
}

void
_PyMethodSpecial_CommitTuple2FreelistRecycle(MJBlockEmit *be, _PyJitRef obj,
                                             const MJTuple2Freelist *fl)
{
    _PyJitRef head = _PyMethodJit_BeLoadAtOff(be, fl->fls, fl->head_off, _PyJIT_REP_PTR);
    /* Writing head at offset 0 links the freelist AND zeroes ob_flags (bytes
     * 6..7 = 0 for canonical pointers, clearing _Py_OBJ_HAVE_GC so GC skips
     * freelist blocks; ob_gc_bits at byte 5 is overwritten by head and cleared
     * when the tuple is popped and re-initialized). */
    _PyMethodJit_BeStoreAtOff(be, obj, 0, head);
    _PyMethodJit_BeStoreAtOff(be, fl->fls, fl->head_off, obj);
    _PyJitRef fl_sz1 = be_arith_i64(be, _PyJIT_OP_arith_Add, fl->fl_sz,
                                    _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1));
    _PyMethodJit_BeStoreAtOff(be, fl->fls, fl->size_off, fl_sz1);
    /* Stealing elem0/elem1 leaves their refcounts unchanged and drops obj's
     * sole refcount by 1. */
    be_emit_dec_reftotal(be);
}
#endif  /* _PY_JIT_SUPPORTED */
