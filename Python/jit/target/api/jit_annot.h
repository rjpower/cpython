/*
 * Unified native code-to-source annotation builder (JitAnnotBuilder), span
 * table (JitAsmSpan), persistent unit storage (JitUnitAnnot), and Python/JSON
 * serializers for Trace-JIT and Method-JIT compiled units.
 *
 * JitAnnotBuilder collects half-open [off_start, off_end) spans in hot and
 * cold code streams when PYTHON_JIT_ANNOTATE is enabled, with zero runtime
 * cost when disabled (builder == NULL). _PyJitAnnot_Finish() snapshots
 * JitLocTable entries and resolves PyCode_Addr2Line() + UTF-8 code names into
 * self-contained PyMem_Raw storage so JitUnitAnnot holds neither compilation-
 * zone pointers nor PyCodeObject references (preventing reference cycles).
 */

#ifndef Py_JIT_TARGET_API_ANNOT_H
#define Py_JIT_TARGET_API_ANNOT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "jit_ir.h"
#include "jit_loc.h"

typedef enum {
    JIT_SPAN_BODY = 0,
    JIT_SPAN_GUARD,
    JIT_SPAN_PROLOGUE,
    JIT_SPAN_EPILOGUE,
    JIT_SPAN_LOOP_EDGE,
    JIT_SPAN_COLD_CLOSE,
    JIT_SPAN_EXIT_STUB,
    JIT_SPAN_FRAME_SYNC,
    JIT_SPAN_TEMPLATE_SLOT,
    JIT_SPAN_RC,
    JIT_SPAN_ARITH,
    JIT_SPAN_FIELD,
    JIT_SPAN_CALL,
    JIT_SPAN_SPILL,
    JIT_SPAN_RELOAD,
    JIT_SPAN_EDGE_COPY,
    JIT_SPAN_MATERIALIZE,
    JIT_SPAN_TRAMPOLINE,
    JIT_SPAN_OTHER,
} JitSpanRole;

typedef enum {
    JIT_ANNOT_TIER_TRACE = 0,
    JIT_ANNOT_TIER_METHOD_BASELINE = 1,
    JIT_ANNOT_TIER_METHOD_OPT = 2,
} JitAnnotTier;

typedef struct {
    uint32_t off_start;
    uint32_t off_end;
    JitLocId loc;
    int32_t  bid;       /* IR instruction index (Trace) or block ID (Method) */
    uint16_t op;        /* _PyJitOpId or UINT16_MAX for synthetic spans */
    int16_t  slot;      /* frame/template slot index, or -1 */
    uint8_t  is_cold;
    uint8_t  role;      /* JitSpanRole */
    uint8_t  pad[2];
} JitAsmSpan;
static_assert(sizeof(JitAsmSpan) == 24, "JitAsmSpan layout");

typedef struct {
    char *qualname;     /* PyMem_RawMalloc UTF-8 copy */
    char *filename;     /* PyMem_RawMalloc UTF-8 copy */
} JitAnnotCode;

typedef struct {
    JitLocId parent;
    uint32_t cw;
    uint32_t aux;
    int32_t  line;      /* 1-based line from PyCode_Addr2Line, or -1 */
    uint16_t code;      /* index into JitUnitAnnot.codes */
    uint16_t tpl;       /* _PyJit_Templates index or JIT_LOC_NO_TPL */
    uint16_t macro;
    uint8_t  kind;      /* JitLocKind */
    uint8_t  flags;     /* JIT_LOC_F_* */
} JitAnnotLoc;

typedef struct JitUnitAnnot {
    JitAsmSpan   *spans;
    uint32_t      nspans;
    JitAnnotLoc  *locs;
    uint32_t      nlocs;
    JitAnnotCode *codes;
    uint32_t      ncodes;
    uint32_t      hot_bytes;
    uint32_t      cold_bytes;
    uint8_t       tier;       /* JitAnnotTier */
} JitUnitAnnot;

typedef struct {
    JitAsmSpan *spans;
    uint32_t    nspans;
    uint32_t    spans_cap;
    uint32_t    hot_base;
    uint8_t     in_cold;
    uint8_t     failed;
} JitAnnotBuilder;

/* ---- Builder lifecycle ---- */

PyAPI_FUNC(int) _PyJitAnnot_Enabled(void);
PyAPI_FUNC(void) _PyJitAnnot_Init(JitAnnotBuilder *ab);
PyAPI_FUNC(void) _PyJitAnnot_BeginCold(JitAnnotBuilder *ab, uint32_t hot_bytes);
PyAPI_FUNC(void) _PyJitAnnot_PushSpan(JitAnnotBuilder *ab, int32_t bid,
                                      uint32_t off_start, uint32_t off_end,
                                      JitLocId loc, uint16_t op, int16_t slot,
                                      uint8_t role);
PyAPI_FUNC(uint8_t) _PyJitAnnot_ClassifyIns(const _PyJitIR *ir, uint32_t k,
                                            int16_t *out_slot);
PyAPI_FUNC(JitUnitAnnot *) _PyJitAnnot_Finish(JitAnnotBuilder *ab,
                                              const JitLocTable *loctab,
                                              uint32_t hot_bytes,
                                              uint32_t cold_bytes,
                                              uint8_t tier);
PyAPI_FUNC(void) _PyJitAnnot_Abort(JitAnnotBuilder *ab);
PyAPI_FUNC(void) _PyJitAnnot_Free(JitUnitAnnot *ua);

/* ---- Serialization ---- */

PyAPI_FUNC(const char *) _PyJitAnnot_RoleName(uint8_t role);
PyAPI_FUNC(PyObject *) _PyJitAnnot_ToPyDict(const JitUnitAnnot *ua,
                                            uintptr_t hot_addr,
                                            uintptr_t cold_addr);
PyAPI_FUNC(int) _PyJitAnnot_WriteJson(FILE *out, const JitUnitAnnot *ua,
                                      uintptr_t hot_addr, uintptr_t cold_addr);

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TARGET_API_ANNOT_H */
