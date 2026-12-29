/*
 * Cross-TU types and prototypes for Method-JIT domain lowering modules under
 * Python/jit/method/lower/ and live-value runtime helpers under
 * Python/jit/method/runtime/.
 *
 * Consumers outside lower/ (expand.c, inline_call.c, codegen.c) include the
 * thin compatibility forwarder method/special.h, which forwards directly here.
 * Declarative dispatch tables live in lower/handlers.def and
 * lower/operations.def and are instantiated by lower/dispatch.c.
 */

#ifndef Py_JIT_METHOD_LOWER_LOWER_H
#define Py_JIT_METHOD_LOWER_LOWER_H

#include "sink.h"

#ifdef _PY_JIT_SUPPORTED

/* ---- Profile-directed container specialization planning ---- */

typedef enum {
    MJ_CKEY_NONE = 0,         /* Decline inline fast path (e.g. KEY_OTHER only) */
    MJ_CKEY_STR = 1,          /* Monomorphic exact str key */
    MJ_CKEY_INT51 = 2,        /* Monomorphic inline int51 (!= -1) key */
    MJ_CKEY_PTR = 3,          /* Monomorphic PyObject_GenericHash pointer key */
    MJ_CKEY_POLY_STR_INT = 4, /* Unobserved or polymorphic str + int51 */
} MJContainerKeyPlan;

typedef enum {
    MJ_CDICT_W_U8 = 0,        /* Primary hot probe width: u8 (log2 3..7) */
    MJ_CDICT_W_U16 = 1,       /* Primary hot probe width: u16 (log2 8..15) */
    MJ_CDICT_W_U32 = 2,       /* Primary hot probe width: u32 (log2 16..31) */
} MJContainerDictWidth;

typedef enum {
    MJ_CDICT_DK_ANY = 0,      /* Primary UNICODE + cold GENERAL fallback */
    MJ_CDICT_DK_UNICODE = 1,  /* Monomorphic DICT_KEYS_UNICODE only */
    MJ_CDICT_DK_GENERAL = 2,  /* Monomorphic DICT_KEYS_GENERAL only */
    MJ_CDICT_DK_SPLIT = 3,    /* Split dict only -> decline combined fast path */
} MJContainerDictLayout;

typedef enum {
    MJ_COP_DICT_GET = 0,
    MJ_COP_DICT_CONTAINS = 1,
    MJ_COP_DICT_STORE = 2,
    MJ_COP_SET_ADD = 3,
    MJ_COP_SET_CONTAINS = 4,
    MJ_COP_DICT_ITER = 5,
} MJContainerOpKind;

typedef struct {
    uint32_t raw_bits;        /* Accumulated _Py_FB_CSHAPE_* bits (0 if unobserved) */
    uint8_t key_mask;         /* _Py_FB_CSHAPE_KEY_* subset */
    uint8_t idx_mask;         /* (_Py_FB_CSHAPE_IDX_* >> 4): 1=u8, 2=u16, 4=u32 */
    uint8_t dk_mask;          /* (_Py_FB_CSHAPE_DK_* >> 7): 1=uni, 2=gen, 4=split */
    uint8_t in_loop;          /* 1 when site sits inside a loop */
    uint8_t is_cold;          /* 1 when current block is already cold */
    uint8_t op_kind;          /* MJContainerOpKind */
} MJContainerShape;

typedef struct {
    MJContainerKeyPlan key_plan;
    MJContainerDictWidth hot_width;   /* Primary inline dict index width */
    MJContainerDictLayout dk_layout;  /* Dominant dict-keys layout */
    uint8_t emit_u16_sibling;         /* 1 to emit secondary u16 block */
    uint8_t u16_cold;                 /* 1 if secondary u16 block is cold */
    uint8_t emit_u32_sibling;         /* 1 to emit out-of-line u32 block */
    uint8_t u32_cold;                 /* 1 if out-of-line u32 block is cold */
    uint8_t emit_probe1;              /* 1 to emit probe-1 collision block */
    uint8_t probe1_cold;              /* 1 if probe-1 block is cold */
    uint8_t emit_ptr_cold;            /* 1 to emit cold generic-hash ptr branch */
    uint8_t secondary_cold;           /* 1 if secondary key branch is cold */
} MJContainerPlan;

/* ---- Dict Probe-0 shared descriptor ---- */

typedef enum {
    MJ_DICT_OP_GET_BORROWED = 0, /* Store borrowed me_val into hit_pslot (DictFirstProbe) */
    MJ_DICT_OP_GET_OWNED = 1,    /* Dup me_val and store owned value into hit_pslot */
    MJ_DICT_OP_CONTAINS = 2,
    MJ_DICT_OP_STORE = 3,
} MJDictOpKind;

typedef enum {
    MJ_DKEY_UNSUPPORTED = 0,
    MJ_DKEY_DYNAMIC = 1,
    MJ_DKEY_CONST_STR = 2,
    MJ_DKEY_CONST_INT = 3,
    MJ_DKEY_CONST_PTR = 4,
    MJ_DKEY_KNOWN_INT = 5,
} MJDictKeyKind;

typedef struct {
    const MJInlineSite *site;
    MJDictOpKind op_kind;
    int dict_slot;
    int key_slot;
    int val_slot;
    int32_t hit_bid;
    int16_t hit_pslot;
    int32_t empty_bid;
    int32_t fallback_bid;
    MJFramePhase phase;
    uint8_t use_tpl_slots;
    uint8_t take_kv;
    uint8_t allow_empty_insert;
    uint8_t allow_dict_subclass;
    const _PyFbHeader *fb;
    uint16_t *next_slot;
} MJDictProbeSpec;

/* Explicit disposition of the displaced value on a guarded dict overwrite
 * (shared contract across AttrWrite.Hint, materialized __dict__ writes,
 * and fixed-key dict helpers). */
typedef enum {
    MJ_DICT_OLD_RETURN_OWNED = 0,
    MJ_DICT_OLD_CLOSE = 1,
    MJ_DICT_OLD_CLOSE_NODRAIN = 2,
} MJDictOldValueAction;

/* ---- L1 type-cache probe descriptor ---- */

typedef struct {
    int obj_slot;             /* Frame/tpl slot for reloading tp on way 1..WAYS-1 */
    int tp_reload_kind;       /* 0 = AsObject(slot)->ob_type, 1 = AsObject(slot), 2 = tpl PTR */
    int name_slot;            /* Frame/tpl slot for dynamic exact-str name when `name == NULL` */
    _PyJitRef dyn_name_ptr;   /* Pre-extracted AsObject(name) in `be` when `name == NULL` */
    int64_t slot_guard_off;   /* If > 0: guard *(tp + slot_guard_off) == slot_guard_fn */
    uintptr_t slot_guard_fn;  /* Expected tp_value.{getattro,setattro} pointer */
    int use_generic_getattro_flag; /* If 1: guard (tp->_tp_attr_flags & _Py_TPATTR_GENERIC_GETATTRO) != 0 */
    int32_t non_generic_bid;  /* Miss target for slot_guard_off / generic_getattro check */
    int32_t fallback_bid;     /* Miss target for L1 lookup / version==0 / l1==NULL */
    int want_meta;            /* Populate out->meta_slot with u8 set->meta[w] */
    int want_val;             /* Populate out->val_slot with WORD set->value_bits[w] */
    int want_val_ptr;         /* Populate out->val_ptr_slot with PTR &set->value_bits[w] */
} MJL1ProbeSpec;

typedef struct {
    int32_t hit_bid;
    JitTplSlot meta_slot;
    JitTplSlot val_slot;
    JitTplSlot val_ptr_slot;
} MJL1ProbeResult;

/* ---- Freelist recycle descriptor ---- */

typedef struct {
    _PyJitRef fls;
    _PyJitRef fl_sz;
    int64_t head_off;
    int64_t size_off;
} MJTuple2Freelist;

/* ---- Shared feedback-tick and baked-hint helpers (lower/dispatch.c) ---- */

extern int _PyMethodLower_EmitFbTick(MJBlockEmit *be, _PyFbHeader *fb,
                                     int32_t due_bid);
extern int _PyMethodSpecial_ResolveConstOrHintWord(const MJInlineSite *site,
                                                   const MJBlockEmit *be,
                                                   _PyJitRef ref, int slot,
                                                   int64_t *out_word,
                                                   int *out_from_hint,
                                                   int *out_hint_builtin);
extern int _PyMethodSpecial_EmitBakedHintGuard(MJBlockEmit *be,
                                               _PyJitRef val_ref,
                                               int64_t hint_word,
                                               int is_builtin,
                                               int need_cell_guard,
                                               int32_t fallback_bid);

/* ---- Dict guards, container planner, and probe lowering (lower/dict.c) ---- */

extern MJContainerShape _PyMethodLower_ReadContainerShape(
    const MJInlineSite *site, const _PyFbHeader *fh,
    uint8_t cur_cold, MJContainerOpKind op_kind);
extern MJContainerPlan _PyMethodLower_PlanContainerOp(
    const MJContainerShape *sh, MJDictKeyKind static_kkind);
extern int _PyMethodSpecial_GuardDictExactUnwatched(MJBlockEmit *be,
                                                    _PyJitRef dict_ptr,
                                                    int32_t fail_bid);
extern int _PyMethodSpecial_GuardObjFlagBits(MJBlockEmit *be,
                                             _PyJitRef obj_ptr,
                                             uint16_t field, int64_t mask,
                                             uint16_t cmp_op,
                                             int32_t fail_bid);
extern _PyJitRef _PyMethodSpecial_EmitObjHasGcFlag(MJBlockEmit *be,
                                                   _PyJitRef obj_ptr);
extern int _PyMethodSpecial_GuardDictStoreTracked(MJBlockEmit *be,
                                                  _PyJitRef dict_ptr,
                                                  _PyJitRef val_ref,
                                                  int val_is_known_obj,
                                                  int32_t ok_bid,
                                                  int32_t untracked_bid);
extern void _PyMethodSpecial_DisposeDictOldValue(MJBlockEmit *be,
                                                 _PyJitRef old_val,
                                                 MJDictOldValueAction action,
                                                 int16_t out_pslot);
extern void _PyMethodSpecial_EmitDictOverwriteAt(MJBlockEmit *be,
                                                 _PyJitRef slot_addr,
                                                 int64_t disp,
                                                 _PyJitRef new_val_borrowed,
                                                 MJDictOldValueAction old_action,
                                                 int16_t old_pslot);
extern MJDictKeyKind _PyMethodSpecial_DictClassifyKey(const MJBlockEmit *be,
                                                      _PyJitRef key_ref,
                                                      PyObject **out_ko,
                                                      Py_hash_t *out_hash);
extern int _PyMethodSpecial_EmitDictProbe0(MJBlockEmit *be,
                                           const MJDictProbeSpec *spec,
                                           _PyJitRef dict_ref,
                                           _PyJitRef key_ref,
                                           _PyJitRef val_ref,
                                           MJDictKeyKind kkind,
                                           PyObject *const_ko,
                                           Py_hash_t const_hash);
extern int _PyMethodLower_TryInlineDictFirstProbe(const MJInlineSite *site,
                                                  uint16_t *next_slot,
                                                  MJBlockEmit *be,
                                                  const _PyJitRef *args,
                                                  const _PyFbHeader *fh,
                                                  int32_t hit_bid,
                                                  int16_t hit_pslot,
                                                  int32_t miss_bid);
extern int _PyMethodLower_TryInlineDictSubscriptTry(const MJInlineSite *site,
                                                    MJBlockEmit *be,
                                                    const _PyJitRef *args,
                                                    const _PyFbHeader *fh,
                                                    int32_t ok_bid,
                                                    int16_t ok_pslot,
                                                    int32_t err_bid);
extern int _PyMethodLower_TryInlineDictContains(const MJInlineSite *site,
                                                MJBlockEmit *be,
                                                const _PyJitRef *args,
                                                const _PyFbHeader *fh,
                                                int32_t found_bid,
                                                int32_t missing_bid,
                                                int32_t err_bid);
extern int _PyMethodLower_TryInlineDictStore(const MJInlineSite *site,
                                             uint16_t *next_slot,
                                             MJBlockEmit *be,
                                             const _PyJitRef *args,
                                             const _PyFbHeader *fh,
                                             int32_t ok_bid, int32_t err_bid);
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
extern int _PyMethodLower_TryInlineDictPut(const MJInlineSite *site,
                                           uint16_t *next_slot,
                                           MJBlockEmit *be,
                                           const _PyJitRef *args,
                                           int32_t ok_bid, int32_t err_bid);
#endif

/* ---- Set lowering (lower/set.c) ---- */

extern int _PyMethodLower_TryInlineFrozensetContains(const MJInlineSite *site,
                                                     uint16_t *next_slot,
                                                     MJBlockEmit *be,
                                                     uint16_t call_op,
                                                     const _PyJitRef *args,
                                                     const _PyFbHeader *fh,
                                                     int32_t found_bid,
                                                     int32_t missing_bid,
                                                     int32_t err_bid);
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
extern int _PyMethodLower_TryInlineSetAdd(const MJInlineSite *site,
                                          uint16_t *next_slot,
                                          MJBlockEmit *be,
                                          const _PyJitRef *args,
                                          int32_t ok_bid, int32_t err_bid);
extern int _PyMethodLower_TryInlineSetAddCall(const MJInlineSite *site,
                                              uint16_t *next_slot,
                                              MJBlockEmit *be,
                                              const _PyJitRef *args,
                                              const _PyFbHeader *fh,
                                              int32_t ok_bid, int16_t ok_pslot,
                                              int32_t err_bid);
#endif

/* ---- Allocation, freelist, GC tracking, and text concat (lower/alloc.c) ---- */

extern int _PyMethodSpecial_TryInlineAllocTuple(const MJInlineSite *site,
                                                MJBlockEmit *be,
                                                const _PyJitRef *args,
                                                int32_t ok_bid,
                                                int16_t ok_pslot,
                                                int32_t err_bid);
extern int _PyMethodSpecial_TryInlineBuildList(const MJInlineSite *site,
                                               uint16_t *next_slot,
                                               MJBlockEmit *be,
                                               const _PyJitRef *args,
                                               int32_t ok_bid,
                                               int16_t ok_pslot,
                                               int32_t err_bid);
extern int _PyMethodSpecial_TryInlineBuildMapEmpty(const MJInlineSite *site,
                                                   MJBlockEmit *be,
                                                   const _PyJitRef *args,
                                                   int32_t ok_bid,
                                                   int16_t ok_pslot,
                                                   int32_t err_bid);
extern int _PyMethodSpecial_TryInlineAllocSetEmpty(const MJInlineSite *site,
                                                   MJBlockEmit *be,
                                                   uint16_t call_op,
                                                   const _PyJitRef *args,
                                                   int32_t ok_bid,
                                                   int16_t ok_pslot,
                                                   int32_t err_bid);
extern int _PyMethodSpecial_TryInlineConcatText(const MJInlineSite *site,
                                                uint16_t *next_slot,
                                                MJBlockEmit *be,
                                                const _PyJitRef *args,
                                                int32_t ok_bid,
                                                int16_t ok_pslot,
                                                int32_t err_bid);
extern int _PyMethodSpecial_GuardTuple2FreelistRecycle(
    MJBlockEmit *be, _PyJitRef obj, int32_t slow_bid, MJTuple2Freelist *out);
extern void _PyMethodSpecial_CommitTuple2FreelistRecycle(
    MJBlockEmit *be, _PyJitRef obj, const MJTuple2Freelist *fl);
extern int _PyMethodSpecial_EmitAllocSlotsInit(
    MJMethod *m, uint32_t py_word, MJBlockEmit *be,
    PyTypeObject *tp, _PyJitRef cls_ptr, uint32_t alloc_word,
    int publish_ip_on_slow, int retire_operands, int16_t cls_slot,
    int16_t self_slot, int32_t post_alloc_bid, int32_t err_bid);

/* ---- L1 type-cache probe and attribute/method PIC (lower/attr.c) ---- */

extern int _PyMethodSpecial_EmitTypeCacheL1Probe(MJMethod *m, uint32_t py_word,
                                                 MJFramePhase phase,
                                                 const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be, _PyJitRef tp,
                                                 PyObject *name,
                                                 const MJL1ProbeSpec *spec,
                                                 MJL1ProbeResult *out);
extern int _PyMethodSpecial_MetatypeNameHasNoDataDescr(PyTypeObject *mtp,
                                                       PyObject *name);
extern int32_t _PyMethodSpecial_EmitTypeGetattrL1Block(const MJInlineSite *site,
                                                       MJFramePhase phase,
                                                       uint16_t *next_slot,
                                                       int obj_slot,
                                                       PyObject *name,
                                                       uint32_t custom_metaver,
                                                       int32_t ok_bid,
                                                       int16_t ok_pslot,
                                                       int32_t fallback_bid,
                                                       int use_pic);
extern int _PyMethodSpecial_EmitGetattrL1HitBlocks(const MJInlineSite *site,
                                                   MJFramePhase phase,
                                                   uint16_t *next_slot,
                                                   const MJL1ProbeResult *probe,
                                                   int obj_slot,
                                                   PyObject *name,
                                                   int32_t ok_bid,
                                                   int16_t ok_pslot,
                                                   int32_t absent_bid,
                                                   int32_t fallback_bid);
extern int _PyMethodSpecial_EmitPointerObjToOwnedValue(
    MJMethod *m, uint32_t py_word, MJFramePhase phase,
    uint16_t *next_slot, MJBlockEmit *be, _PyJitRef ptr,
    int32_t ok_bid, int16_t ok_pslot);
extern int _PyMethodSpecial_TryInlineGetattrL1(const MJInlineSite *site,
                                               uint16_t *next_slot,
                                               MJBlockEmit *be,
                                               const _PyJitRef *args,
                                               const _PyFbHeader *fh,
                                               int32_t ok_bid, int16_t ok_pslot,
                                               int32_t err_bid, int16_t err_pslot,
                                               int16_t err_sslot);
extern int _PyMethodSpecial_TryInlineGetmethodL1(const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be,
                                                 const _PyJitRef *args,
                                                 const _PyFbHeader *fh,
                                                 int32_t ok_bid, int16_t ok_pslot,
                                                 int16_t ok_sslot, int32_t err_bid,
                                                 int16_t err_pslot,
                                                 int16_t err_sslot);
extern int _PyMethodSpecial_TryInlineSetattrL1(const MJInlineSite *site,
                                               uint16_t *next_slot,
                                               MJBlockEmit *be,
                                               const _PyJitRef *args,
                                               const _PyFbHeader *fh,
                                               int32_t ok_bid, int16_t ok_pslot,
                                               int16_t ok_sslot, int32_t err_bid,
                                               int16_t err_pslot,
                                               int16_t err_sslot);
extern _PyJitRef _PyMethodSpecial_EmitHintedValuePresent(MJBlockEmit *be,
                                                         _PyJitRef dict_ref,
                                                         _PyJitRef entry_ref,
                                                         _PyJitRef ix_ref);
extern int _PyMethodSpecial_TryInlineStoreHinted(const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be,
                                                 const _PyJitRef *args,
                                                 const _PyFbHeader *fh,
                                                 int32_t hit_bid,
                                                 int16_t hit_pslot,
                                                 int32_t slow_bid);
extern int _PyMethodSpecial_TryInlineSuperLookup(const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be,
                                                 uint16_t call_op,
                                                 const _PyJitRef *args,
                                                 int is_method,
                                                 int32_t ok_bid, int16_t ok_pslot,
                                                 int16_t ok_sslot, int32_t err_bid,
                                                 int16_t err_pslot,
                                                 int16_t err_sslot);

/* ---- Unpack, numeric, predicates, and text lowering (lower/unpack.c, numeric.c) ---- */

extern int _PyMethodSpecial_ExpandUnpackSeq(MJMethod *m, uint32_t w,
                                            int is_list);
extern int _PyMethodSpecial_ExpandUnpackGeneric(MJMethod *m, uint32_t w,
                                                int32_t entry_bid,
                                                uint8_t force_cold,
                                                int32_t due_bid);
extern int _PyMethodSpecial_ExpandBinaryGeneric(MJMethod *m, uint32_t w,
                                                int is_add, int32_t entry_bid,
                                                uint8_t force_cold,
                                                int32_t due_bid);
extern int _PyMethodSpecial_ExtractConstCompactAscii(const MJBlockEmit *be,
                                                     _PyJitRef ref,
                                                     PyObject **out_obj,
                                                     Py_ssize_t *out_len,
                                                     uint8_t *out_ch0,
                                                     Py_hash_t *out_hash);
extern int _PyMethodLower_TryInlineSlotTruthDeque(const MJInlineSite *site,
                                                  uint16_t *next_slot,
                                                  MJBlockEmit *be,
                                                  const _PyJitRef *args,
                                                  const _PyFbHeader *fh,
                                                  const int32_t *succ);

/* ---- Iteration, buffer protocol, and virtual iterators (lower/iter.c, buffer.c, viter.c) ---- */

extern int _PyMethodSpecial_ExpandForIterGeneric(MJMethod *m, uint32_t w,
                                                 int32_t entry_bid,
                                                 int32_t raw_miss_bid);
extern int _PyMethodSpecial_ExpandForIterRange(MJMethod *m, uint32_t w,
                                               int32_t entry_bid);
#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
extern int _PyMethodLower_TryInlineDictItemsStep(const MJInlineSite *site,
                                                 MJBlockEmit *be,
                                                 const _PyJitRef *args,
                                                 const _PyFbHeader *fh,
                                                 int32_t next_bid,
                                                 int16_t next_pslot,
                                                 int32_t done_bid,
                                                 int16_t done_pslot,
                                                 int32_t err_bid);
extern int _PyMethodLower_TryInlineDictSlotStep(const MJInlineSite *site,
                                                uint16_t *next_slot,
                                                MJBlockEmit *be,
                                                const _PyJitRef *args,
                                                const _PyFbHeader *fh,
                                                int32_t next_bid,
                                                int16_t next_pslot,
                                                int32_t done_bid,
                                                int16_t done_pslot,
                                                int32_t err_bid);
#endif
extern int _PyMethodLower_TryInlineBufferGetitem(const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be,
                                                 const _PyJitRef *args,
                                                 const _PyFbHeader *fh,
                                                 int32_t ok_bid,
                                                 int16_t ok_pslot,
                                                 int32_t err_bid);
extern int _PyMethodLower_TryInlineBufferSetitem(const MJInlineSite *site,
                                                 uint16_t *next_slot,
                                                 MJBlockEmit *be,
                                                 const _PyJitRef *args,
                                                 const _PyFbHeader *fh,
                                                 int32_t ok_bid,
                                                 int32_t err_bid);
extern int _PyMethodSpecial_ExpandVirtualIterPrologue(MJMethod *m, uint32_t w);
extern int _PyMethodSpecial_ExpandVirtualIterHeader(MJMethod *m, uint32_t w);

/* ---- Builtin and method intrinsics (lower/intrinsics.c) ---- */

extern int _PyMethodSpecial_TryDispatchBuiltinIntrinsic(
    const MJInlineSite *site, uint16_t *next_slot, MJBlockEmit *be,
    uint16_t call_op, const _PyJitRef *args, int nargs, int ncases,
    const _PyFbHeader *fh, const int32_t *succ, const int16_t *pslot);

/* ---- Calls, frame entry, and generators (lower/calls.c, generators.c) ---- */

extern int _PyMethodLower_ExpandJumpWarm(MJMethod *m, uint32_t w);
extern int _PyMethodLower_ExpandStartFrame(MJMethod *m, uint32_t w);
extern int _PyMethodLower_ExpandResumePoll(MJMethod *m, uint32_t w);
extern int _PyMethodLower_TryInlinePushInit(const MJInlineSite *site,
                                            uint16_t *next_slot,
                                            MJBlockEmit *be,
                                            const _PyJitRef *args,
                                            const _PyFbHeader *fh,
                                            int32_t ok_bid, int16_t ok_pslot,
                                            int32_t err_bid, int16_t err_pslot);
extern int _PyMethodLower_TryInlineCallNative(const MJInlineSite *site,
                                              MJBlockEmit *be,
                                              const _PyJitRef *args,
                                              const _PyFbHeader *fh,
                                              int32_t ok_bid, int16_t ok_pslot,
                                              int32_t err_bid, int16_t err_pslot);
extern int _PyMethodSpecial_TryExpandConstCFunction(WordCtx *wc, int handler,
                                                    MJBlockEmit *ebb_be,
                                                    uint32_t ebb_next_w,
                                                    int32_t next_override_bid);
extern int _PyMethodLower_ExpandForIterGen(MJMethod *m, uint32_t w);
extern int _PyMethodLower_ExpandSendGen(MJMethod *m, uint32_t w);
extern int _PyMethodLower_ExpandSendAsyncGen(MJMethod *m, uint32_t w);
extern int _PyMethodLower_ExpandSendGeneric(MJMethod *m, uint32_t w,
                                            int32_t entry_bid,
                                            uint8_t force_cold,
                                            int32_t due_bid);
extern int _PyMethodLower_ExpandYield(MJMethod *m, uint32_t w);
extern int _PyMethodLower_ExpandReturnGenerator(MJMethod *m, uint32_t w);

#if !defined(Py_GIL_DISABLED) && !defined(Py_TRACE_REFS) && !defined(WITH_DTRACE)
#define MJ_SHARED_YIELD_GROUP_MAX 16u
extern int _PyMethodSpecial_ExpandSharedYieldGroup(MJMethod *m,
                                                   const uint32_t *ywords,
                                                   uint32_t count);
#endif

/* ---- Live-value C runtime helpers (runtime/unpack.c, runtime/viter.c) ---- */

/* Shared runtime observer-fence check for multi-word C helpers: if code
 * instrumentation is stale relative to tstate->eval_breaker, re-instrument
 * first so _PyObserver_FenceRequired and _PyEval_JitInterpret see up-to-date
 * observed state.  Returns 1 to divert to the interpreter, 0 to continue in
 * JIT mode, or -1 if re-instrumentation raised an exception. */
extern int _PyMethodRuntime_NeedsDiversion(PyThreadState *tstate,
                                           _PyInterpreterFrame *frame);

extern PyValue _PyMethodRuntime_UnpackCompactDisturb(PyValueBorrow src_v,
                                                     const PyValue *args,
                                                     Py_ssize_t nargs,
                                                     PyObject *kwnames);
extern PyValue _PyMethodRuntime_UnpackCompactNodisturb(PyValueBorrow src_v,
                                                       const PyValue *args,
                                                       Py_ssize_t nargs,
                                                       PyObject *kwnames);
extern PyValue _PyMethodRuntime_UnpackCompactRunDisturb(PyValueBorrow src_v,
                                                        const PyValue *args,
                                                        Py_ssize_t nargs,
                                                        PyObject *kwnames);
extern PyValue _PyMethodRuntime_UnpackCompactRunNodisturb(PyValueBorrow src_v,
                                                          const PyValue *args,
                                                          Py_ssize_t nargs,
                                                          PyObject *kwnames);

#if !defined(Py_GIL_DISABLED) && SIZEOF_VOID_P > 4
#define MJ_VITER_TAG_BIT   ((int64_t)1 << 46)
#define MJ_VITER_LEN2_BIT  ((int64_t)1 << 45)
#define MJ_VITER_IDX_MASK  (((int64_t)1 << 45) - 1)

extern PyValue _PyMethodRuntime_ViterPrepareAdjZip(PyValueBorrow seq_v,
                                                   const PyValue *args,
                                                   Py_ssize_t nargs,
                                                   PyObject *kwnames);
extern PyValue _PyMethodRuntime_ViterMaterializeEnum(PyValueBorrow seq_v,
                                                     const PyValue *args,
                                                     Py_ssize_t nargs,
                                                     PyObject *kwnames);
extern PyValue _PyMethodRuntime_ViterMaterializeZip2(PyValueBorrow pair_v,
                                                     const PyValue *args,
                                                     Py_ssize_t nargs,
                                                     PyObject *kwnames);
extern PyValue _PyMethodRuntime_ViterMaterializeAdjZip(PyValueBorrow seq_v,
                                                       const PyValue *args,
                                                       Py_ssize_t nargs,
                                                       PyObject *kwnames);
extern PyValue _PyMethodRuntime_ViterSnapshotListSlice(PyValueBorrow seq_v,
                                                       const PyValue *args,
                                                       Py_ssize_t nargs,
                                                       PyObject *kwnames);
extern PyValue _PyMethodRuntime_ViterMaterializeSlice(PyValueBorrow seq_v,
                                                      const PyValue *args,
                                                      Py_ssize_t nargs,
                                                      PyObject *kwnames);
#endif

/* Pit-of-success epilogue for Method-JIT lowerers: retire spent temporary
 * operands (clear + draining close) BEFORE loading old dst_slot, publishing
 * `res`, and closing old dst_slot.  Guarantees spent-operand destructors
 * observe the caller's pre-op dst_slot value and never hold a stale old_dst
 * if a finalizer mutates frame locals.
 *
 * `close_slots[0..nclose-1]` are taken/cleared and closed in order (duplicates
 * and negative entries skipped).  `clear_only_slots[0..nclear-1]` are known
 * uncounted (e.g., guarded inline int/float) and only cleared to 0. */
static inline void
mj_lower_retire_then_publish(MJBlockEmit *be,
                             const int *close_slots, int nclose,
                             const int *clear_only_slots, int nclear,
                             int dst_slot, _PyJitRef res)
{
    _PyJitRef zword = _PyMethodJit_BeConst(be, _PyJIT_REP_WORD, 0);
    _PyJitRef taken[8];
    int ntaken = 0;
    int seen[16];
    int nseen = 0;
    int dst_cleared = 0;
    assert(nclose >= 0 && nclose <= 8 && nclear >= 0 && nclose + nclear <= 16);

    for (int i = 0; i < nclose; i++) {
        int s = close_slots[i];
        if (s < 0) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nseen; j++) {
            if (seen[j] == s) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        seen[nseen++] = s;
        taken[ntaken++] = _PyMethodJit_BeLoadHome(be, s);
        _PyMethodJit_BeStoreHome(be, s, zword);
        if (s == dst_slot) {
            dst_cleared = 1;
        }
    }
    for (int i = 0; i < nclear; i++) {
        int s = clear_only_slots[i];
        if (s < 0) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < nseen; j++) {
            if (seen[j] == s) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        seen[nseen++] = s;
        if (s != dst_slot) {
            _PyMethodJit_BeStoreHome(be, s, zword);
        }
        else {
            dst_cleared = 1;
        }
    }
    for (int i = 0; i < ntaken; i++) {
        _PyMethodJit_BeClose(be, taken[i]);
    }
    _PyJitRef old_dst = dst_cleared
        ? _PyJIT_NO_REF
        : _PyMethodJit_BeLoadHome(be, dst_slot);
    _PyMethodJit_BeStoreHome(be, dst_slot, res);
    if (old_dst != _PyJIT_NO_REF) {
        _PyMethodJit_BeClose(be, old_dst);
    }
}

#endif  /* _PY_JIT_SUPPORTED */
#endif /* !Py_JIT_METHOD_LOWER_LOWER_H */
