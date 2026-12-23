/*
 * Uniform source, template, and inline-call-stack provenance for shared JIT IR.
 *
 * JitLocTable is an append-only, zone-allocated table of 20-byte JitLocEntry
 * records indexed by JitLocId (stored in _PyJitIR.locs[] so _PyJitIns remains
 * 24 bytes). Entry 0 is reserved for JIT_LOC_NONE; every non-zero entry's
 * parent is strictly smaller than its own ID, guaranteeing acyclic inline
 * call-site chains.
 *
 * JitLocCursor lazily appends entries with adjacent-duplicate suppression on
 * demand via _PyJitLoc_Id(). Sub-word template/macro granularity is recorded
 * only when tab->macros is set (full dumps or annotation capture).
 */

#ifndef Py_JIT_IR_API_LOC_H
#define Py_JIT_IR_API_LOC_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "jit_zone.h"

typedef uint32_t JitLocId;
#define JIT_LOC_NONE    ((JitLocId)0)
#define JIT_LOC_NO_TPL  UINT16_MAX
#define JIT_LOC_NO_CW   UINT32_MAX
#define JIT_LOC_NO_AUX  UINT32_MAX
#define JIT_LOC_NO_CODE UINT16_MAX

typedef enum {
    JIT_LOC_BODY = 0,       /* ordinary expansion of word cw (guards included) */
    JIT_LOC_CLOSE_TAIL,     /* own.Close ending cw; aux = resume cw */
    JIT_LOC_DRAIN,          /* frame.DrainFinalizers; aux = resume cw */
    JIT_LOC_MATERIALIZE,    /* vframe materialization; cw = origin, aux = resume */
    JIT_LOC_INLINE_RETURN,  /* callee result committed in caller; cw = call_w, aux = ret_w */
    JIT_LOC_SYNTHETIC,      /* prologue, loop header, adapters */
} JitLocKind;

enum {
    JIT_LOC_F_HOISTED = 1u << 0,
    JIT_LOC_F_CLONED  = 1u << 1,
};

typedef struct {
    JitLocId parent;  /* inlined-at: call site's loc in caller; JIT_LOC_NONE at root */
    uint32_t cw;      /* word index in codes[code], or JIT_LOC_NO_CW */
    uint32_t aux;     /* kind-specific; Trace BODY: log entry index; CLOSE_TAIL/DRAIN: resume_cw */
    uint16_t code;    /* index in JitLocTable.codes; 0 = root */
    uint16_t tpl;     /* _PyJit_Templates index or JIT_LOC_NO_TPL */
    uint16_t macro;   /* macro instance in tpl; 0 = none */
    uint8_t  kind;    /* JitLocKind */
    uint8_t  flags;   /* JIT_LOC_F_* */
} JitLocEntry;
static_assert(sizeof(JitLocEntry) == 20, "JitLocEntry layout");

typedef struct JitLocTable {
    _PyJitZone  *zone;
    JitLocEntry *entries;     /* zone-allocated; entries[0] is JIT_LOC_NONE */
    uint32_t     n, cap;
    void       **codes;       /* borrowed PyCodeObject *, [0] = root */
    uint32_t     ncodes, codes_cap;
    uint8_t      macros;      /* record tpl/macro granularity only when dump or annotate is on */
    uint8_t      error;       /* sticky allocation-failure flag */
} JitLocTable;

typedef struct {
    JitLocTable *tab;
    JitLocEntry  cur;         /* current location key */
    JitLocId     id;          /* materialized id, or JIT_LOC_NONE if cur changed since */
} JitLocCursor;

typedef struct {
    JitLocEntry saved;
    JitLocId    saved_id;
} JitLocScope;

/* ---- Table lifecycle and queries ---- */

PyAPI_FUNC(int) _PyJitLocTable_Init(JitLocTable *tab, _PyJitZone *zone,
                                    void *root_code, int macros);
PyAPI_FUNC(JitLocTable *) _PyJitLocTable_New(_PyJitZone *zone,
                                             void *root_code, int macros);
PyAPI_FUNC(uint16_t) _PyJitLocTable_AddCode(JitLocTable *tab, void *code);
PyAPI_FUNC(JitLocId) _PyJitLocTable_Append(JitLocTable *tab,
                                           const JitLocEntry *entry);
PyAPI_FUNC(JitLocId) _PyJitLoc_Derive(JitLocTable *tab, JitLocId base,
                                      uint8_t flags);

/* ---- Cursor and scoped transitions ---- */

PyAPI_FUNC(void) _PyJitLocCursor_Init(JitLocCursor *c, JitLocTable *tab,
                                      uint16_t code, uint32_t cw);
PyAPI_FUNC(void) _PyJitLoc_SetWord(JitLocCursor *c, uint32_t cw);
PyAPI_FUNC(void) _PyJitLoc_SetEntry(JitLocCursor *c, uint32_t cw,
                                    uint32_t aux, uint16_t tpl);
PyAPI_FUNC(void) _PyJitLoc_SetMacro(JitLocCursor *c, uint16_t tpl,
                                    uint16_t macro);
PyAPI_FUNC(JitLocScope) _PyJitLoc_Enter(JitLocCursor *c, JitLocKind kind,
                                        uint32_t aux);
PyAPI_FUNC(void) _PyJitLoc_Leave(JitLocCursor *c, JitLocScope scope);
PyAPI_FUNC(JitLocScope) _PyJitLoc_PushInline(JitLocCursor *c,
                                             uint16_t callee_code,
                                             uint32_t callee_cw);
PyAPI_FUNC(JitLocId) _PyJitLoc_Id(JitLocCursor *c);

/* ---- Formatting ---- */

PyAPI_FUNC(const char *) _PyJitLocKind_Name(JitLocKind kind);
PyAPI_FUNC(int) _PyJitLoc_Format(FILE *out, const JitLocTable *tab,
                                 JitLocId id);

static inline const JitLocEntry *
_PyJitLocTable_Get(const JitLocTable *tab, JitLocId id)
{
    if (tab == NULL || id == JIT_LOC_NONE || id >= tab->n) {
        return NULL;
    }
    return &tab->entries[id];
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_API_LOC_H */
