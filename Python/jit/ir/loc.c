/*
 * Append-only JitLocTable storage, lazy JitLocCursor emission with
 * adjacent-duplicate suppression, and inline-chain formatting for IR dumps.
 *
 * All entries and code tables are allocated from the compilation _PyJitZone
 * and become invalid when that zone resets. Code pointers in tab->codes are
 * borrowed for the duration of compilation.
 */

#include "Python.h"
#include "pycore_ir.h"              // _PyCodeIR
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#define PYJIT_ALLOW_LOC_IMPL 1
#include "loc_impl.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

#ifndef NDEBUG
static inline void
loc_assert_word_bounds(const JitLocTable *tab, const JitLocEntry *entry)
{
    if (tab == NULL || entry == NULL ||
        entry->kind != (uint8_t)JIT_LOC_BODY ||
        entry->cw == JIT_LOC_NO_CW ||
        entry->code >= tab->ncodes ||
        tab->codes[entry->code] == NULL)
    {
        return;
    }
    const PyCodeObject *co = (const PyCodeObject *)tab->codes[entry->code];
    if (co->_co_ir != NULL) {
        assert(entry->cw < co->_co_ir->nwords);
    }
}
#endif

static inline int
loc_entry_equal(const JitLocEntry *a, const JitLocEntry *b)
{
    return a->parent == b->parent &&
           a->cw == b->cw &&
           a->aux == b->aux &&
           a->code == b->code &&
           a->tpl == b->tpl &&
           a->macro == b->macro &&
           a->kind == b->kind &&
           a->flags == b->flags;
}

/* ---- Table lifecycle and queries ---- */

int
_PyJitLocTable_Init(JitLocTable *tab, _PyJitZone *zone,
                    void *root_code, int macros)
{
    memset(tab, 0, sizeof(*tab));
    tab->zone = zone;
    tab->macros = (uint8_t)(macros != 0);
    if (_PyJitZone_Reserve(zone, (void **)&tab->entries, &tab->cap,
                           0, 1, sizeof(JitLocEntry)) < 0)
    {
        tab->error = 1;
        return -1;
    }
    tab->entries[0] = (JitLocEntry){
        .parent = JIT_LOC_NONE,
        .cw = JIT_LOC_NO_CW,
        .aux = JIT_LOC_NO_AUX,
        .code = 0,
        .tpl = JIT_LOC_NO_TPL,
        .macro = 0,
        .kind = (uint8_t)JIT_LOC_SYNTHETIC,
        .flags = 0,
    };
    tab->n = 1;
    if (root_code != NULL) {
        if (_PyJitLocTable_AddCode(tab, root_code) == JIT_LOC_NO_CODE) {
            return -1;
        }
    }
    return 0;
}

JitLocTable *
_PyJitLocTable_New(_PyJitZone *zone, void *root_code, int macros)
{
    JitLocTable *tab = _PyJitZone_Alloc(zone, sizeof(JitLocTable));
    if (tab == NULL) {
        return NULL;
    }
    if (_PyJitLocTable_Init(tab, zone, root_code, macros) < 0) {
        return NULL;
    }
    return tab;
}

uint16_t
_PyJitLocTable_AddCode(JitLocTable *tab, void *code)
{
    if (tab == NULL || tab->error) {
        return JIT_LOC_NO_CODE;
    }
    for (uint32_t i = 0; i < tab->ncodes; i++) {
        if (tab->codes[i] == code) {
            return (uint16_t)i;
        }
    }
    if (tab->ncodes >= JIT_LOC_NO_CODE ||
        _PyJitZone_Reserve(tab->zone, (void **)&tab->codes, &tab->codes_cap,
                           tab->ncodes, 1, sizeof(void *)) < 0)
    {
        tab->error = 1;
        return JIT_LOC_NO_CODE;
    }
    uint16_t idx = (uint16_t)tab->ncodes++;
    tab->codes[idx] = code;
    return idx;
}

JitLocId
_PyJitLocTable_Append(JitLocTable *tab, const JitLocEntry *entry)
{
    if (tab == NULL || tab->error || entry == NULL) {
        return JIT_LOC_NONE;
    }
    assert(entry->parent < tab->n);
    if (tab->n > 1 && loc_entry_equal(&tab->entries[tab->n - 1], entry)) {
        return (JitLocId)(tab->n - 1);
    }
    if (tab->n == UINT32_MAX ||
        _PyJitZone_Reserve(tab->zone, (void **)&tab->entries, &tab->cap,
                           tab->n, 1, sizeof(JitLocEntry)) < 0)
    {
        tab->error = 1;
        return JIT_LOC_NONE;
    }
    JitLocId id = (JitLocId)tab->n++;
    tab->entries[id] = *entry;
    return id;
}

JitLocId
_PyJitLoc_Derive(JitLocTable *tab, JitLocId base, uint8_t flags)
{
    if (tab == NULL || tab->error || base == JIT_LOC_NONE || base >= tab->n) {
        return base;
    }
    JitLocEntry derived = tab->entries[base];
    if ((derived.flags & flags) == flags) {
        return base;
    }
    derived.flags |= flags;
    JitLocId id = _PyJitLocTable_Append(tab, &derived);
    return id != JIT_LOC_NONE ? id : base;
}

const JitLocEntry *
_PyJitLocTable_Get(const JitLocTable *tab, JitLocId id)
{
    if (tab == NULL || id == JIT_LOC_NONE || id >= tab->n) {
        return NULL;
    }
    return &tab->entries[id];
}

uint32_t
_PyJitLocTable_Count(const JitLocTable *tab)
{
    return tab != NULL ? tab->n : 0u;
}

uint32_t
_PyJitLocTable_CodeCount(const JitLocTable *tab)
{
    return tab != NULL ? tab->ncodes : 0u;
}

void *
_PyJitLocTable_Code(const JitLocTable *tab, uint32_t idx)
{
    if (tab == NULL || idx >= tab->ncodes) {
        return NULL;
    }
    return tab->codes[idx];
}

int
_PyJitLocTable_HasError(const JitLocTable *tab)
{
    return tab != NULL && tab->error != 0;
}

/* ---- Cursor and scoped transitions ---- */

void
_PyJitLocCursor_Init(JitLocCursor *c, JitLocTable *tab,
                     uint16_t code, uint32_t cw)
{
    c->tab = tab;
    c->cur = (JitLocEntry){
        .parent = JIT_LOC_NONE,
        .cw = cw,
        .aux = JIT_LOC_NO_AUX,
        .code = code,
        .tpl = JIT_LOC_NO_TPL,
        .macro = 0,
        .kind = (uint8_t)JIT_LOC_BODY,
        .flags = 0,
    };
    c->id = JIT_LOC_NONE;
#ifndef NDEBUG
    loc_assert_word_bounds(c->tab, &c->cur);
#endif
}

void
_PyJitLoc_SetWord(JitLocCursor *c, uint32_t cw)
{
    if (c->cur.cw == cw &&
        c->cur.kind == (uint8_t)JIT_LOC_BODY &&
        c->cur.aux == JIT_LOC_NO_AUX &&
        c->cur.tpl == JIT_LOC_NO_TPL &&
        c->cur.macro == 0)
    {
#ifndef NDEBUG
        loc_assert_word_bounds(c->tab, &c->cur);
#endif
        return;
    }
    c->cur.cw = cw;
    c->cur.aux = JIT_LOC_NO_AUX;
    c->cur.tpl = JIT_LOC_NO_TPL;
    c->cur.macro = 0;
    c->cur.kind = (uint8_t)JIT_LOC_BODY;
    c->id = JIT_LOC_NONE;
#ifndef NDEBUG
    loc_assert_word_bounds(c->tab, &c->cur);
#endif
}

void
_PyJitLoc_SetEntry(JitLocCursor *c, uint32_t cw, uint32_t aux, uint16_t tpl)
{
    if (c->cur.cw == cw &&
        c->cur.aux == aux &&
        c->cur.tpl == tpl &&
        c->cur.macro == 0 &&
        c->cur.kind == (uint8_t)JIT_LOC_BODY)
    {
#ifndef NDEBUG
        loc_assert_word_bounds(c->tab, &c->cur);
#endif
        return;
    }
    c->cur.cw = cw;
    c->cur.aux = aux;
    c->cur.tpl = tpl;
    c->cur.macro = 0;
    c->cur.kind = (uint8_t)JIT_LOC_BODY;
    c->id = JIT_LOC_NONE;
#ifndef NDEBUG
    loc_assert_word_bounds(c->tab, &c->cur);
#endif
}

void
_PyJitLoc_SetMacro(JitLocCursor *c, uint16_t tpl, uint16_t macro)
{
    if (c->tab == NULL || !c->tab->macros) {
        return;
    }
    if (c->cur.tpl == tpl && c->cur.macro == macro) {
        return;
    }
    c->cur.tpl = tpl;
    c->cur.macro = macro;
    c->id = JIT_LOC_NONE;
}

JitLocScope
_PyJitLoc_Enter(JitLocCursor *c, JitLocKind kind, uint32_t aux)
{
    JitLocScope saved = {
        .saved = c->cur,
        .saved_id = c->id,
    };
    c->cur.kind = (uint8_t)kind;
    c->cur.aux = aux;
    c->cur.tpl = JIT_LOC_NO_TPL;
    c->cur.macro = 0;
    c->id = JIT_LOC_NONE;
    return saved;
}

void
_PyJitLoc_Leave(JitLocCursor *c, JitLocScope scope)
{
    c->cur = scope.saved;
    c->id = scope.saved_id;
}

JitLocScope
_PyJitLoc_PushInline(JitLocCursor *c, uint16_t callee_code, uint32_t callee_cw)
{
    /* Materialize the caller's call-site entry before entering the callee so
     * parent IDs are strictly smaller than child IDs (acyclic by construction). */
    JitLocId call_loc = _PyJitLoc_Id(c);
    JitLocScope saved = {
        .saved = c->cur,
        .saved_id = call_loc,
    };
    c->cur = (JitLocEntry){
        .parent = call_loc,
        .cw = callee_cw,
        .aux = JIT_LOC_NO_AUX,
        .code = callee_code,
        .tpl = JIT_LOC_NO_TPL,
        .macro = 0,
        .kind = (uint8_t)JIT_LOC_BODY,
        .flags = 0,
    };
    c->id = JIT_LOC_NONE;
#ifndef NDEBUG
    loc_assert_word_bounds(c->tab, &c->cur);
#endif
    return saved;
}

JitLocId
_PyJitLoc_Id(JitLocCursor *c)
{
    if (c == NULL || c->tab == NULL || c->tab->error) {
        return JIT_LOC_NONE;
    }
#ifndef NDEBUG
    loc_assert_word_bounds(c->tab, &c->cur);
#endif
    if (c->id != JIT_LOC_NONE) {
        return c->id;
    }
    c->id = _PyJitLocTable_Append(c->tab, &c->cur);
    return c->id;
}

/* ---- Formatting ---- */

const char *
_PyJitLocKind_Name(JitLocKind kind)
{
    switch (kind) {
        case JIT_LOC_BODY:          return "body";
        case JIT_LOC_CLOSE_TAIL:    return "close_tail";
        case JIT_LOC_DRAIN:         return "drain";
        case JIT_LOC_MATERIALIZE:   return "materialize";
        case JIT_LOC_INLINE_RETURN: return "inline_return";
        case JIT_LOC_SYNTHETIC:     return "synthetic";
    }
    return "unknown";
}

static const char *
loc_code_name(const JitLocTable *tab, uint16_t code_idx)
{
    if (tab == NULL || code_idx >= tab->ncodes || tab->codes[code_idx] == NULL) {
        return NULL;
    }
    PyCodeObject *co = (PyCodeObject *)tab->codes[code_idx];
    PyObject *name = co->co_qualname != NULL ? co->co_qualname : co->co_name;
    if (name != NULL && PyUnicode_Check(name)) {
        const char *utf8 = PyUnicode_AsUTF8(name);
        if (utf8 != NULL) {
            return utf8;
        }
        PyErr_Clear();
    }
    return NULL;
}

int
_PyJitLoc_Format(FILE *out, const JitLocTable *tab, JitLocId id)
{
    const JitLocEntry *e = _PyJitLocTable_Get(tab, id);
    if (e == NULL) {
        return fputs("<none>", out) == EOF ? -1 : 0;
    }
    int depth = 0;
    while (e != NULL && depth < 64) {
        if (depth > 0 && fputs(" <- ", out) == EOF) {
            return -1;
        }
        const char *cname = loc_code_name(tab, e->code);
        if (cname != NULL) {
            if (fprintf(out, "%s:", cname) < 0) {
                return -1;
            }
        }
        else if (e->code != 0) {
            if (fprintf(out, "c%u:", (unsigned)e->code) < 0) {
                return -1;
            }
        }
        if (e->kind == (uint8_t)JIT_LOC_SYNTHETIC) {
            if (e->cw != JIT_LOC_NO_CW) {
                if (fprintf(out, "synthetic@w%u", (unsigned)e->cw) < 0) {
                    return -1;
                }
            }
            else if (fputs("synthetic", out) == EOF) {
                return -1;
            }
        }
        else {
            if (e->cw != JIT_LOC_NO_CW) {
                if (fprintf(out, "w%u", (unsigned)e->cw) < 0) {
                    return -1;
                }
            }
            else if (fputs("w?", out) == EOF) {
                return -1;
            }
            if (e->kind != (uint8_t)JIT_LOC_BODY) {
                if (fprintf(out, "(%s", _PyJitLocKind_Name((JitLocKind)e->kind)) < 0) {
                    return -1;
                }
                if (e->aux != JIT_LOC_NO_AUX &&
                    fprintf(out, "->w%u", (unsigned)e->aux) < 0)
                {
                    return -1;
                }
                if (fputc(')', out) == EOF) {
                    return -1;
                }
            }
        }
        if ((e->flags & JIT_LOC_F_HOISTED) != 0 && fputs("+hoisted", out) == EOF) {
            return -1;
        }
        if ((e->flags & JIT_LOC_F_CLONED) != 0 && fputs("+cloned", out) == EOF) {
            return -1;
        }
        if (e->parent == JIT_LOC_NONE || e->parent >= id) {
            break;
        }
        id = e->parent;
        e = _PyJitLocTable_Get(tab, id);
        depth++;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
