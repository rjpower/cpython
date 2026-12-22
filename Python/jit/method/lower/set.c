/*
 * Inline set and frozenset lowering for the Method JIT: 1-char compact-ASCII
 * bitmap membership checks, int51/frozenset contains, and linear probe 0..1
 * set.add / SET_ADD fast paths.
 *
 * Uses _PyMethodLower_PlanContainerOp() from lower/dict.c to prune cold key
 * branches on monomorphic sites and shares CommitEmpty across probe-0 and
 * probe-1 inserts.
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_code.h"
#include "pycore_feedback.h"
#include "pycore_gc.h"
#include "pycore_interp_structs.h"
#include "pycore_ir.h"
#include "jit_intrinsic_emit.h"
#include "jit_intrinsics.h"
#include "jit_ir.h"
#include "pycore_long_value.h"
#include "pycore_object.h"
#include "pycore_pyhash.h"
#include "pycore_rop_metadata.h"
#include "pycore_setobject.h"
#include "pycore_typeobject.h"
#include "pycore_unicodeobject.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "lower.h"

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
    _PyJitRef state = mj_emit_node(
                          be,
                          _PyJitB_arith_And(sflags, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_SET_ASCII_STATE_MASK)),
                          _PyJIT_REP_I64);
    _PyJitRef rbit = mj_emit_node(
                         be,
                         _PyJitB_arith_And(state, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_SET_ASCII_STATE_READY_BIT)),
                         _PyJIT_REP_I64);
    _PyJitRef is_ready = mj_emit_node(
                             be,
                             _PyJitB_arith_Ne(rbit, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 0)),
                             _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, is_ready, probe0_bid) < 0) {
        return -1;
    }

    /* Any non-1-char or non-compact-ASCII str cannot match a MASK64/MASK128 set. */
    _PyJitRef klen = _PyMethodJit_BeLoadFieldCached(
        be, ko, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
    _PyJitRef len1 = mj_emit_node(
                         be,
                         _PyJitB_arith_Eq(klen, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)),
                         _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, len1, no_bid) < 0) {
        return -1;
    }
    if (be_guard_compact_ascii(be, ko, no_bid) < 0) {
        return -1;
    }

    JitTplSlot tpl_base = JIT_TPL_SLOT_NONE;
    int32_t m128_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t m64_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (m128_bid < 0 || m64_bid < 0 ||
        !special_try_alloc_tpl(m, next_slot, 2, &tpl_base)) {
        m->failed = 1;
        return -1;
    }
    int16_t so_slot = (int16_t)tpl_base.idx;
    int16_t ch_slot = (int16_t)(tpl_base.idx + 1u);
    _PyJitRef ch = _PyMethodJit_BeLoadU8At(be, ko, (int64_t)sizeof(PyASCIIObject));
    mj_store_tpl(be, JIT_TPL_SLOT(so_slot), so);
    mj_store_tpl(be, JIT_TPL_SLOT(ch_slot), ch);
    _PyJitRef is_m128 = mj_emit_node(
                            be,
                            _PyJitB_arith_Eq(state, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)_Py_SET_ASCII_STATE_MASK128)),
                            _PyJIT_REP_BOOL);
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = is_m128;
    be_block(be)->succ[0] = m128_bid;
    be_block(be)->succ[1] = m64_bid;

    /* MASK128: 128-bit bitmap in so->smalltable[0..1] (2 uint64_t words) */
    MJBlockEmit b128;
    _PyMethodJit_BeInit(&b128, m, m128_bid, py_word, phase, NULL);
    _PyJitRef s128 = mj_load_tpl(&b128, JIT_TPL_SLOT(so_slot), _PyJIT_REP_PTR);
    _PyJitRef c128 = mj_load_tpl(&b128, JIT_TPL_SLOT(ch_slot), _PyJIT_REP_I64);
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
    _PyJitRef s64 = mj_load_tpl(&b64, JIT_TPL_SLOT(so_slot), _PyJIT_REP_PTR);
    _PyJitRef c64 = mj_load_tpl(&b64, JIT_TPL_SLOT(ch_slot), _PyJIT_REP_I64);
    _PyJitRef lt64 = mj_emit_node(
                         &b64,
                         _PyJitB_arith_LtU(c64, _PyMethodJit_BeConst(&b64, _PyJIT_REP_I64, 64)),
                         _PyJIT_REP_BOOL);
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
    mj_store_tpl(be, JIT_TPL_SLOT(so_tpl), so);
    mj_store_tpl(be, JIT_TPL_SLOT(key_tpl), key_val);
    mj_store_tpl(be, JIT_TPL_SLOT(hash_tpl), hash);
    mj_store_tpl(be, JIT_TPL_SLOT(mask_tpl), mask);
    mj_store_tpl(be, JIT_TPL_SLOT(idx_tpl), idx);
    mj_store_tpl(be, JIT_TPL_SLOT(ep_tpl), ep0);
    mj_store_tpl(be, JIT_TPL_SLOT(ekey0_tpl), ekey0);

    _PyJitRef hit0 = be_cmp_bool(be, _PyJIT_OP_arith_Eq, ekey0, key_val);
    be_block(be)->term = MJ_TERM_BRANCH;
    be_block(be)->u.branch.cond = hit0;
    be_block(be)->succ[0] = hit_bid;
    be_block(be)->succ[1] = miss0_bid;

    /* Already present: release owned key if take_key, return None if call. */
    MJBlockEmit hbe;
    _PyMethodJit_BeInit(&hbe, m, hit_bid, site->py_word, phase, NULL);
    if (take_key && !is_int51) {
        _PyJitRef hk = mj_load_tpl(&hbe, JIT_TPL_SLOT(key_tpl), _PyJIT_REP_WORD);
        _PyMethodJit_BeCloseEx(&hbe, hk, site->ic != NULL);
    }
    if (ok_pslot >= 0) {
        mj_store_tpl(&hbe, JIT_TPL_SLOT(ok_pslot),
            _PyMethodJit_BeConst(&hbe, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
    }
    be_block(&hbe)->term = MJ_TERM_JUMP;
    be_block(&hbe)->succ[0] = ok_bid;

    /* Slot 0 miss: NULL -> ins_bid (ep_tpl holds ep0); else try probe 1. */
    MJBlockEmit m0;
    _PyMethodJit_BeInit(&m0, m, miss0_bid, site->py_word, phase, NULL);
    _PyJitRef mk0 = mj_load_tpl(&m0, JIT_TPL_SLOT(ekey0_tpl), _PyJIT_REP_WORD);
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
            mj_load_tpl(&ins_be, JIT_TPL_SLOT(so_tpl), _PyJIT_REP_PTR),
            mj_load_tpl(&ins_be, JIT_TPL_SLOT(mask_tpl), _PyJIT_REP_I64),
            mj_load_tpl(&ins_be, JIT_TPL_SLOT(ep_tpl), _PyJIT_REP_PTR),
            mj_load_tpl(&ins_be, JIT_TPL_SLOT(hash_tpl), _PyJIT_REP_I64),
            mj_load_tpl(&ins_be, JIT_TPL_SLOT(key_tpl), _PyJIT_REP_WORD)) < 0) {
        return -1;
    }
    if (ok_pslot >= 0) {
        mj_store_tpl(&ins_be, JIT_TPL_SLOT(ok_pslot),
            _PyMethodJit_BeConst(&ins_be, _PyJIT_REP_WORD, (int64_t)_PyValue_Word(PyValue_None)));
    }
    be_block(&ins_be)->term = MJ_TERM_JUMP;
    be_block(&ins_be)->succ[0] = ok_bid;

    /* Linear probe-1: require _PySET_LINEAR_PROBES >= 1,
     * idx + _PySET_LINEAR_PROBES <= mask, ep0->hash != -1 (not dummy,
     * so freeslot == NULL), and ep0->hash != hash (cannot match key). */
    MJBlockEmit p1;
    _PyMethodJit_BeInit(&p1, m, probe1_bid, site->py_word, phase, NULL);
#if _PySET_LINEAR_PROBES >= 1
    _PyJitRef p1_idx = mj_load_tpl(&p1, JIT_TPL_SLOT(idx_tpl), _PyJIT_REP_I64);
    _PyJitRef p1_mask = mj_load_tpl(&p1, JIT_TPL_SLOT(mask_tpl), _PyJIT_REP_I64);
    _PyJitRef idx_lin = be_arith_i64(
        &p1, _PyJIT_OP_arith_Add, p1_idx,
        _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, _PySET_LINEAR_PROBES));
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Le, idx_lin, p1_mask, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef p1_ep0 = mj_load_tpl(&p1, JIT_TPL_SLOT(ep_tpl), _PyJIT_REP_PTR);
    _PyJitRef p1_hash = mj_load_tpl(&p1, JIT_TPL_SLOT(hash_tpl), _PyJIT_REP_I64);
    _PyJitRef ehash0 = _PyMethodJit_BeLoadFieldCached(
        &p1, p1_ep0, _PyJIT_FIELD_SetEntry_hash, _PyJIT_REP_I64, -1);
    if (be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ehash0,
                     _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, -1),
                     fallback_bid) < 0 ||
        be_guard_cmp(&p1, _PyJIT_OP_arith_Ne, ehash0, p1_hash, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef ep1 = mj_emit_node(
                        &p1,
                        _PyJitB_obj_AddressAt(p1_ep0, _PyMethodJit_BeConst(&p1, _PyJIT_REP_I64, (int64_t)sizeof(setentry))),
                        _PyJIT_REP_PTR);
    _PyJitRef ekey1 = _PyMethodJit_BeLoadFieldCached(
        &p1, ep1, _PyJIT_FIELD_SetEntry_key, _PyJIT_REP_WORD, -1);
    mj_store_tpl(&p1, JIT_TPL_SLOT(ep_tpl), ep1);
    mj_store_tpl(&p1, JIT_TPL_SLOT(ekey1_tpl), ekey1);
    _PyJitRef p1_key = mj_load_tpl(&p1, JIT_TPL_SLOT(key_tpl), _PyJIT_REP_WORD);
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
    _PyJitRef mk1 = mj_load_tpl(&m1, JIT_TPL_SLOT(ekey1_tpl), _PyJIT_REP_WORD);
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
    _PyJitRef set_v = mj_load_tpl(be, JIT_TPL_SLOT(set_tpl), _PyJIT_REP_WORD);
    _PyJitRef set_is_obj = mj_emit_node(be, _PyJitB_val_IsObject(set_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, set_is_obj, fallback_bid) < 0) {
        return -1;
    }
    _PyJitRef so = mj_emit_node(be, _PyJitB_val_AsObject(set_v), _PyJIT_REP_PTR);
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
    JitTplSlot probe_tpl_slot = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, 8, &probe_tpl_slot)) {
        be_block(be)->term = MJ_TERM_JUMP;
        be_block(be)->succ[0] = fallback_bid;
        return m->failed ? -1 : 0;
    }
    uint16_t probe_tpl_base = probe_tpl_slot.idx;

    if (plan->key_plan == MJ_CKEY_INT51) {
        _PyJitRef i_key = mj_load_tpl(be, JIT_TPL_SLOT(key_tpl), _PyJIT_REP_WORD);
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

    _PyJitRef key_v = mj_load_tpl(be, JIT_TPL_SLOT(key_tpl), _PyJIT_REP_WORD);
    _PyJitRef k_is_obj = mj_emit_node(be, _PyJitB_val_IsObject(key_v), _PyJIT_REP_BOOL);
    if (_PyMethodJit_BeEmitGuard(be, k_is_obj, non_obj_bid) < 0) {
        return -1;
    }
    _PyJitRef ko = mj_emit_node(be, _PyJitB_val_AsObject(key_v), _PyJIT_REP_PTR);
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
    _PyJitRef i_key = mj_load_tpl(&ibe, JIT_TPL_SLOT(key_tpl), _PyJIT_REP_WORD);
    MJIntrinsicSinkCtx isctx = { .be = &ibe, .fallback_bid = fallback_bid };
    _PyJitEmitSink isink = mj_make_intrinsic_sink(&isctx);
    _PyJitRef ihash = _PyJIT_NO_REF;
    if (_PyJitIntrinsic_GuardNonNegInlineInt(&isink, i_key, fallback_bid, &ihash) < 0) {
        return -1;
    }
    _PyJitRef i_set = mj_load_tpl(&ibe, JIT_TPL_SLOT(set_tpl), _PyJIT_REP_WORD);
    _PyJitRef i_so = mj_emit_node(&ibe, _PyJitB_val_AsObject(i_set), _PyJIT_REP_PTR);
    return emit_set_add_linear_probe01(
        site, probe_tpl_base, &ibe, i_so, i_key, ihash, take_key, 1,
        ok_bid, ok_pslot, fallback_bid);
}

int
_PyMethodLower_TryInlineSetAdd(const MJInlineSite *site, uint16_t *next_slot,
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
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        site, NULL, be_block(be)->is_cold, MJ_COP_SET_ADD);
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }
    JitTplSlot tpl_base = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, 2, &tpl_base)) {
        return 0;
    }
    int16_t set_tpl = (int16_t)tpl_base.idx;
    int16_t key_tpl = (int16_t)(tpl_base.idx + 1u);
    mj_store_tpl(be, JIT_TPL_SLOT(set_tpl), args[0]);
    mj_store_tpl(be, JIT_TPL_SLOT(key_tpl), args[1]);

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
    fb_blk->u.cases.call_args[0] = mj_load_tpl(&fbe, JIT_TPL_SLOT(set_tpl), _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[1] = mj_load_tpl(&fbe, JIT_TPL_SLOT(key_tpl), _PyJIT_REP_WORD);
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

int
_PyMethodLower_TryInlineSetAddCall(const MJInlineSite *site, uint16_t *next_slot,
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
    MJContainerShape sh = _PyMethodLower_ReadContainerShape(
        site, cfb != NULL ? &cfb->h : fh, be_block(be)->is_cold,
        MJ_COP_SET_ADD);
    MJContainerPlan plan = _PyMethodLower_PlanContainerOp(&sh, kkind);
    if (plan.key_plan == MJ_CKEY_NONE) {
        return 0;
    }

    if (*next_slot + 11u > MJ_EBB_MAX_TPL) {
        return 0;
    }
    JitTplSlot tpl_base = JIT_TPL_SLOT_NONE;
    if (!special_try_alloc_tpl(m, next_slot, 3, &tpl_base)) {
        return 0;
    }
    int16_t meth_tpl = (int16_t)tpl_base.idx;
    int16_t set_tpl = (int16_t)(tpl_base.idx + 1u);
    int16_t key_tpl = (int16_t)(tpl_base.idx + 2u);
    mj_store_tpl(be, JIT_TPL_SLOT(meth_tpl), args[0]);
    mj_store_tpl(be, JIT_TPL_SLOT(set_tpl), args[1]);
    mj_store_tpl(be, JIT_TPL_SLOT(key_tpl), args[2]);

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
    fb_blk->u.cases.call_args[0] = mj_load_tpl(&fbe, JIT_TPL_SLOT(meth_tpl), _PyJIT_REP_PTR);
    fb_blk->u.cases.call_args[1] = mj_load_tpl(&fbe, JIT_TPL_SLOT(set_tpl), _PyJIT_REP_WORD);
    fb_blk->u.cases.call_args[2] = mj_load_tpl(&fbe, JIT_TPL_SLOT(key_tpl), _PyJIT_REP_WORD);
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
        _PyJitRef has_self = mj_emit_node(be, _PyJitB_val_Present(args[1]), _PyJIT_REP_BOOL);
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
                _PyJitRef is_int = mj_emit_node(be, _PyJitB_val_BothInlineInt(item, item),
                                       _PyJIT_REP_BOOL);
                if (_PyMethodJit_BeEmitGuard(be, is_int, fallback_bid) < 0) {
                    return -1;
                }
                _PyJitRef iv = mj_emit_node(be, _PyJitB_val_IntIndex(item), _PyJIT_REP_I64);
                _PyJitRef hit;
                if (imask1 == 0) {
                    _PyJitRef lo = mj_emit_node(
                                       be,
                                       _PyJitB_arith_LtU(iv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64)),
                                       _PyJIT_REP_BOOL);
                    if (_PyMethodJit_BeEmitGuard(be, lo, no_bid) < 0) {
                        return -1;
                    }
                    hit = be_test_bit_in_mask(
                        be, iv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)imask0));
                }
                else {
                    _PyJitRef in128 = mj_emit_node(
                                          be,
                                          _PyJitB_arith_LtU(iv, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 128)),
                                          _PyJIT_REP_BOOL);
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
    MJContainerShape csh = _PyMethodLower_ReadContainerShape(
        site, fh, be_block(be)->is_cold, MJ_COP_SET_CONTAINS);
    MJContainerPlan cplan = _PyMethodLower_PlanContainerOp(&csh, MJ_DKEY_DYNAMIC);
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
int
_PyMethodLower_TryInlineFrozensetContains(const MJInlineSite *site, uint16_t *next_slot,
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

            _PyJitRef is_obj = mj_emit_node(be, _PyJitB_val_IsObject(item), _PyJIT_REP_BOOL);
            if (_PyMethodJit_BeEmitGuard(be, is_obj, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef obj = mj_emit_node(be, _PyJitB_val_AsObject(item), _PyJIT_REP_PTR);
            _PyJitRef tp = _PyMethodJit_BeLoadFieldCached(be, obj,
                                                          _PyJIT_FIELD_Object_type,
                                                          _PyJIT_REP_PTR, -1);
            _PyJitRef is_str = mj_emit_node(
                                   be,
                                   _PyJitB_arith_Eq(tp, _PyMethodJit_BeConst(be, _PyJIT_REP_PTR, (int64_t)(uintptr_t)&PyUnicode_Type)),
                                   _PyJIT_REP_BOOL);
            if (_PyMethodJit_BeEmitGuard(be, is_str, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef len = _PyMethodJit_BeLoadFieldCached(
                be, obj, _PyJIT_FIELD_Unicode_length, _PyJIT_REP_I64, -1);
            _PyJitRef len1 = mj_emit_node(
                                 be,
                                 _PyJitB_arith_Eq(len, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 1)),
                                 _PyJIT_REP_BOOL);
            if (_PyMethodJit_BeEmitGuard(be, len1, no_bid) < 0) {
                return -1;
            }
            if (be_guard_compact_ascii(be, obj, fallback_bid) < 0) {
                return -1;
            }
            _PyJitRef ch = _PyMethodJit_BeLoadU8At(be, obj, (int64_t)sizeof(PyASCIIObject));
            _PyJitRef hit;
            if (mask1 == 0) {
                _PyJitRef lo = mj_emit_node(
                                   be,
                                   _PyJitB_arith_LtU(ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64)),
                                   _PyJIT_REP_BOOL);
                if (_PyMethodJit_BeEmitGuard(be, lo, no_bid) < 0) {
                    return -1;
                }
                hit = be_test_bit_in_mask(
                    be, ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, (int64_t)mask0));
            }
            else if (mask0 == 0) {
                _PyJitRef ch_hi = mj_emit_node(
                                      be,
                                      _PyJitB_arith_Sub(ch, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64)),
                                      _PyJIT_REP_I64);
                _PyJitRef hi = mj_emit_node(
                                   be,
                                   _PyJitB_arith_LtU(ch_hi, _PyMethodJit_BeConst(be, _PyJIT_REP_I64, 64)),
                                   _PyJIT_REP_BOOL);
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

#endif  /* _PY_JIT_SUPPORTED */
