/*
 * Implementation of the shared native annotation collector (JitAnnotBuilder),
 * self-contained persistent storage (JitUnitAnnot), and Python/JSON serializers.
 *
 * _PyJitAnnot_Finish() copies JitLocTable entries and resolves each word's
 * Python source line via PyCode_Addr2Line(code, _PyCode_WordOffset(code, cw))
 * while the code objects are guaranteed alive during compilation. Serializers
 * walk loc -> parent -> ... to emit complete inline call stacks without
 * touching compilation-zone memory or PyCodeObject references.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_code.h"            // PyCodeObject
#include "pycore_ir.h"              // _PyCode_WordOffset()
#include "pycore_list.h"            // PyList_SET_VALUE
#include "pycore_value.h"           // PyValue_PrepareOwned
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_annot.h"

#ifdef _PY_JIT_SUPPORTED

#include <stdlib.h>
#include <string.h>

static char *
dup_utf8_or_empty(PyObject *obj)
{
    const char *src = "";
    Py_ssize_t len = 0;
    if (obj != NULL && PyUnicode_Check(obj)) {
        const char *utf8 = PyUnicode_AsUTF8AndSize(obj, &len);
        if (utf8 != NULL) {
            src = utf8;
        }
        else {
            PyErr_Clear();
            len = 0;
        }
    }
    char *copy = PyMem_RawMalloc((size_t)len + 1);
    if (copy == NULL) {
        return NULL;
    }
    if (len > 0) {
        memcpy(copy, src, (size_t)len);
    }
    copy[len] = '\0';
    return copy;
}

static int32_t
resolve_code_line(PyCodeObject *code, uint32_t cw)
{
    if (code == NULL || cw == JIT_LOC_NO_CW || code->_co_ir == NULL ||
        cw >= code->_co_ir->nwords)
    {
        return -1;
    }
    int off = _PyCode_WordOffset(code, (int)cw);
    if (off < 0 || off >= _PyCode_NBYTES(code)) {
        return -1;
    }
    return (int32_t)PyCode_Addr2Line(code, off);
}

static const char *
tier_name(uint8_t tier)
{
    switch ((JitAnnotTier)tier) {
        case JIT_ANNOT_TIER_TRACE:           return "trace";
        case JIT_ANNOT_TIER_METHOD_BASELINE: return "method_baseline";
        case JIT_ANNOT_TIER_METHOD_OPT:      return "method_opt";
    }
    return "unknown";
}

/* ---- Builder lifecycle ---- */

int
_PyJitAnnot_Enabled(void)
{
    const char *env = getenv("PYTHON_JIT_ANNOTATE");
    return env != NULL && env[0] != '\0' && strcmp(env, "0") != 0;
}

void
_PyJitAnnot_Init(JitAnnotBuilder *ab)
{
    memset(ab, 0, sizeof(*ab));
}

void
_PyJitAnnot_BeginCold(JitAnnotBuilder *ab, uint32_t hot_bytes)
{
    if (ab == NULL) {
        return;
    }
    ab->hot_base = hot_bytes;
    ab->in_cold = 1;
}

void
_PyJitAnnot_PushSpan(JitAnnotBuilder *ab, int32_t bid,
                     uint32_t off_start, uint32_t off_end,
                     JitLocId loc, uint16_t op, int16_t slot, uint8_t role)
{
    if (ab == NULL || ab->failed || off_end <= off_start) {
        return;
    }
    if (ab->nspans == ab->spans_cap) {
        uint32_t cap = ab->spans_cap ? ab->spans_cap * 2u : 128u;
        JitAsmSpan *next = PyMem_RawRealloc(
            ab->spans, (size_t)cap * sizeof(JitAsmSpan));
        if (next == NULL) {
            ab->failed = 1;
            return;
        }
        ab->spans = next;
        ab->spans_cap = cap;
    }
    ab->spans[ab->nspans++] = (JitAsmSpan){
        .off_start = off_start,
        .off_end = off_end,
        .loc = loc,
        .bid = bid,
        .op = op,
        .slot = slot,
        .is_cold = ab->in_cold,
        .role = role,
        .pad = {0, 0},
    };
}

uint8_t
_PyJitAnnot_ClassifyIns(const _PyJitIR *ir, uint32_t k, int16_t *out_slot)
{
    const _PyJitIns *ins = &ir->ins[k];
    uint16_t op = ins->op;
    if (out_slot != NULL) {
        *out_slot = -1;
    }
    if (_PyJitOp_IsFrameSlotOp(op)) {
        if (out_slot != NULL && ins->imm >= 0 && ins->imm <= INT16_MAX) {
            *out_slot = (int16_t)ins->imm;
        }
        return (uint8_t)JIT_SPAN_FRAME_SYNC;
    }
    if (_PyJitOp_IsTplSlot(op)) {
        if (out_slot != NULL && ins->imm >= 0 && ins->imm <= INT16_MAX) {
            *out_slot = (int16_t)ins->imm;
        }
        return (uint8_t)JIT_SPAN_TEMPLATE_SLOT;
    }
    if (_PyJitOp_IsGuard(op)) {
        return (uint8_t)JIT_SPAN_GUARD;
    }
    if (_PyJitOp_IsRc(op)) {
        return (uint8_t)JIT_SPAN_RC;
    }
    if (_PyJitOp_IsFieldOp(op)) {
        return (uint8_t)JIT_SPAN_FIELD;
    }
    if (op < _PyJIT_OP_COUNT && _PyJit_Ops[op].lowering == _PyJIT_LOWER_CALL) {
        return (uint8_t)JIT_SPAN_CALL;
    }
    if (op < _PyJIT_OP_COUNT && _PyJitOp_Namespace(op) == _PyJIT_NS_ARITH &&
        _PyJit_Ops[op].lowering == _PyJIT_LOWER_MACHINE)
    {
        return (uint8_t)JIT_SPAN_ARITH;
    }
    return (uint8_t)JIT_SPAN_BODY;
}

void
_PyJitAnnot_Abort(JitAnnotBuilder *ab)
{
    if (ab == NULL) {
        return;
    }
    PyMem_RawFree(ab->spans);
    ab->spans = NULL;
    ab->nspans = 0;
    ab->spans_cap = 0;
    ab->failed = 1;
}

JitUnitAnnot *
_PyJitAnnot_Finish(JitAnnotBuilder *ab, const JitLocTable *loctab,
                   uint32_t hot_bytes, uint32_t cold_bytes, uint8_t tier)
{
    if (ab == NULL) {
        return NULL;
    }
    if (ab->failed) {
        _PyJitAnnot_Abort(ab);
        return NULL;
    }
    JitUnitAnnot *ua = PyMem_RawCalloc(1, sizeof(JitUnitAnnot));
    if (ua == NULL) {
        _PyJitAnnot_Abort(ab);
        return NULL;
    }
    ua->spans = ab->spans;
    ua->nspans = ab->nspans;
    ua->hot_bytes = hot_bytes;
    ua->cold_bytes = cold_bytes;
    ua->tier = tier;
    ab->spans = NULL;
    ab->nspans = 0;
    ab->spans_cap = 0;

    uint32_t nlocs = _PyJitLocTable_Count(loctab);
    if (loctab != NULL && !_PyJitLocTable_HasError(loctab) && nlocs > 0) {
        uint32_t ncodes = _PyJitLocTable_CodeCount(loctab);
        if (ncodes > 0) {
            ua->codes = PyMem_RawCalloc(ncodes, sizeof(JitAnnotCode));
            if (ua->codes == NULL) {
                _PyJitAnnot_Free(ua);
                return NULL;
            }
            ua->ncodes = ncodes;
            for (uint32_t i = 0; i < ncodes; i++) {
                PyCodeObject *co = (PyCodeObject *)_PyJitLocTable_Code(loctab, i);
                PyObject *qn = co != NULL
                    ? (co->co_qualname != NULL ? co->co_qualname : co->co_name)
                    : NULL;
                PyObject *fn = co != NULL ? co->co_filename : NULL;
                ua->codes[i].qualname = dup_utf8_or_empty(qn);
                ua->codes[i].filename = dup_utf8_or_empty(fn);
                if (ua->codes[i].qualname == NULL || ua->codes[i].filename == NULL) {
                    _PyJitAnnot_Free(ua);
                    return NULL;
                }
            }
        }
        ua->locs = PyMem_RawCalloc(nlocs, sizeof(JitAnnotLoc));
        if (ua->locs == NULL) {
            _PyJitAnnot_Free(ua);
            return NULL;
        }
        ua->nlocs = nlocs;
        for (uint32_t i = 0; i < nlocs; i++) {
            const JitLocEntry *src = _PyJitLocTable_Get(loctab, (JitLocId)i);
            if (src == NULL) {
                ua->locs[i] = (JitAnnotLoc){
                    .parent = JIT_LOC_NONE,
                    .cw = JIT_LOC_NO_CW,
                    .aux = JIT_LOC_NO_AUX,
                    .line = -1,
                    .code = 0,
                    .tpl = JIT_LOC_NO_TPL,
                    .macro = 0,
                    .kind = (uint8_t)JIT_LOC_SYNTHETIC,
                    .flags = 0,
                };
                continue;
            }
            PyCodeObject *co = (PyCodeObject *)_PyJitLocTable_Code(loctab, src->code);
            ua->locs[i] = (JitAnnotLoc){
                .parent = src->parent,
                .cw = src->cw,
                .aux = src->aux,
                .line = resolve_code_line(co, src->cw),
                .code = src->code,
                .tpl = src->tpl,
                .macro = src->macro,
                .kind = src->kind,
                .flags = src->flags,
            };
        }
    }
    return ua;
}

void
_PyJitAnnot_Free(JitUnitAnnot *ua)
{
    if (ua == NULL) {
        return;
    }
    if (ua->codes != NULL) {
        for (uint32_t i = 0; i < ua->ncodes; i++) {
            PyMem_RawFree(ua->codes[i].qualname);
            PyMem_RawFree(ua->codes[i].filename);
        }
        PyMem_RawFree(ua->codes);
    }
    PyMem_RawFree(ua->locs);
    PyMem_RawFree(ua->spans);
    PyMem_RawFree(ua);
}

/* ---- Serialization ---- */

const char *
_PyJitAnnot_RoleName(uint8_t role)
{
    switch ((JitSpanRole)role) {
        case JIT_SPAN_BODY:          return "body";
        case JIT_SPAN_GUARD:         return "guard";
        case JIT_SPAN_PROLOGUE:      return "prologue";
        case JIT_SPAN_EPILOGUE:      return "epilogue";
        case JIT_SPAN_LOOP_EDGE:     return "loop_edge";
        case JIT_SPAN_COLD_CLOSE:    return "cold_close";
        case JIT_SPAN_EXIT_STUB:     return "exit_stub";
        case JIT_SPAN_FRAME_SYNC:    return "frame_sync";
        case JIT_SPAN_TEMPLATE_SLOT: return "template_slot";
        case JIT_SPAN_RC:            return "rc";
        case JIT_SPAN_ARITH:         return "arith";
        case JIT_SPAN_FIELD:         return "field";
        case JIT_SPAN_CALL:          return "call";
        case JIT_SPAN_SPILL:         return "spill";
        case JIT_SPAN_RELOAD:        return "reload";
        case JIT_SPAN_EDGE_COPY:     return "edge_copy";
        case JIT_SPAN_MATERIALIZE:   return "materialize";
        case JIT_SPAN_TRAMPOLINE:    return "trampoline";
        case JIT_SPAN_OTHER:         return "other";
    }
    return "other";
}

static PyObject *
build_loc_stack(const JitUnitAnnot *ua, JitLocId loc)
{
    PyObject *stack = PyList_New(0);
    if (stack == NULL) {
        return NULL;
    }
    if (loc == JIT_LOC_NONE || ua->locs == NULL || loc >= ua->nlocs) {
        return stack;
    }
    JitLocId cur = loc;
    for (int depth = 0; depth < 64 && cur != JIT_LOC_NONE && cur < ua->nlocs; depth++) {
        const JitAnnotLoc *al = &ua->locs[cur];
        const char *qn = (al->code < ua->ncodes && ua->codes[al->code].qualname != NULL)
            ? ua->codes[al->code].qualname : "";
        const char *fn = (al->code < ua->ncodes && ua->codes[al->code].filename != NULL)
            ? ua->codes[al->code].filename : "";
        int cw = al->cw == JIT_LOC_NO_CW ? -1 : (int)al->cw;
        PyObject *frame = Py_BuildValue(
            "(ssiis)",
            qn, fn, (int)al->line, cw,
            _PyJitLocKind_Name((JitLocKind)al->kind));
        if (frame == NULL) {
            Py_DECREF(stack);
            return NULL;
        }
        int rc = PyList_AppendValue(stack, PyValue_FromObjectBorrow(frame));
        Py_DECREF(frame);
        if (rc < 0) {
            Py_DECREF(stack);
            return NULL;
        }
        if (al->parent >= cur) {
            break;
        }
        cur = al->parent;
    }
    return stack;
}

PyObject *
_PyJitAnnot_ToPyDict(const JitUnitAnnot *ua, uintptr_t hot_addr,
                     uintptr_t cold_addr)
{
    if (ua == NULL) {
        Py_RETURN_NONE;
    }
    PyObject *spans = PyList_New((Py_ssize_t)ua->nspans);
    if (spans == NULL) {
        return NULL;
    }
    for (uint32_t i = 0; i < ua->nspans; i++) {
        const JitAsmSpan *sa = &ua->spans[i];
        const char *opname = (sa->op < _PyJIT_OP_COUNT)
            ? _PyJit_Ops[sa->op].name : "";
        unsigned int flags = (sa->loc != JIT_LOC_NONE && ua->locs != NULL &&
                              sa->loc < ua->nlocs)
            ? (unsigned int)ua->locs[sa->loc].flags : 0u;
        PyObject *stack = build_loc_stack(ua, sa->loc);
        if (stack == NULL) {
            Py_DECREF(spans);
            return NULL;
        }
        PyObject *sdict = Py_BuildValue(
            "{sisOsIsIsssssisIsIsN}",
            "bid", (int)sa->bid,
            "is_cold", sa->is_cold ? Py_True : Py_False,
            "off_start", sa->off_start,
            "off_end", sa->off_end,
            "role", _PyJitAnnot_RoleName(sa->role),
            "op", opname,
            "slot", (int)sa->slot,
            "loc", sa->loc,
            "flags", flags,
            "stack", stack);
        if (sdict == NULL) {
            Py_DECREF(spans);
            return NULL;
        }
        PyList_SET_VALUE(spans, (Py_ssize_t)i, PyValue_PrepareOwned(sdict));
    }
    return Py_BuildValue(
        "{siss sKsIsKsI sIsI sN}",
        "schema_version", 1,
        "tier", tier_name(ua->tier),
        "hot_addr", (unsigned long long)hot_addr,
        "hot_bytes", ua->hot_bytes,
        "cold_addr", (unsigned long long)cold_addr,
        "cold_bytes", ua->cold_bytes,
        "nspans", ua->nspans,
        "nlocs", ua->nlocs,
        "spans", spans);
}

static int
write_json_str(FILE *out, const char *s)
{
    if (fputc('"', out) == EOF) {
        return -1;
    }
    for (const unsigned char *p = (const unsigned char *)(s != NULL ? s : "");
         *p != '\0'; p++)
    {
        unsigned char ch = *p;
        if (ch == '"' || ch == '\\') {
            if (fputc('\\', out) == EOF || fputc((int)ch, out) == EOF) {
                return -1;
            }
        }
        else if (ch == '\n') {
            if (fputs("\\n", out) == EOF) { return -1; }
        }
        else if (ch == '\r') {
            if (fputs("\\r", out) == EOF) { return -1; }
        }
        else if (ch == '\t') {
            if (fputs("\\t", out) == EOF) { return -1; }
        }
        else if (ch < 0x20) {
            if (fprintf(out, "\\u%04x", (unsigned)ch) < 0) { return -1; }
        }
        else if (fputc((int)ch, out) == EOF) {
            return -1;
        }
    }
    return fputc('"', out) == EOF ? -1 : 0;
}

int
_PyJitAnnot_WriteJson(FILE *out, const JitUnitAnnot *ua,
                      uintptr_t hot_addr, uintptr_t cold_addr)
{
    if (out == NULL || ua == NULL) {
        return -1;
    }
    if (fprintf(out,
                "{\"schema_version\":1,\"tier\":\"%s\","
                "\"hot_addr\":%llu,\"hot_bytes\":%u,"
                "\"cold_addr\":%llu,\"cold_bytes\":%u,"
                "\"spans\":[",
                tier_name(ua->tier),
                (unsigned long long)hot_addr, (unsigned)ua->hot_bytes,
                (unsigned long long)cold_addr, (unsigned)ua->cold_bytes) < 0)
    {
        return -1;
    }
    for (uint32_t i = 0; i < ua->nspans; i++) {
        const JitAsmSpan *sa = &ua->spans[i];
        const char *opname = (sa->op < _PyJIT_OP_COUNT)
            ? _PyJit_Ops[sa->op].name : "";
        if (i > 0 && fputc(',', out) == EOF) {
            return -1;
        }
        if (fprintf(out,
                    "{\"bid\":%d,\"is_cold\":%s,\"off_start\":%u,\"off_end\":%u,"
                    "\"role\":\"%s\",\"op\":\"%s\",\"slot\":%d,\"loc\":%u,\"stack\":[",
                    (int)sa->bid, sa->is_cold ? "true" : "false",
                    (unsigned)sa->off_start, (unsigned)sa->off_end,
                    _PyJitAnnot_RoleName(sa->role), opname,
                    (int)sa->slot, (unsigned)sa->loc) < 0)
        {
            return -1;
        }
        JitLocId cur = sa->loc;
        for (int d = 0; d < 64 && cur != JIT_LOC_NONE && ua->locs != NULL && cur < ua->nlocs; d++) {
            const JitAnnotLoc *al = &ua->locs[cur];
            const char *qn = (al->code < ua->ncodes && ua->codes[al->code].qualname != NULL)
                ? ua->codes[al->code].qualname : "";
            const char *fn = (al->code < ua->ncodes && ua->codes[al->code].filename != NULL)
                ? ua->codes[al->code].filename : "";
            int cw = al->cw == JIT_LOC_NO_CW ? -1 : (int)al->cw;
            if (d > 0 && fputc(',', out) == EOF) {
                return -1;
            }
            if (fputc('[', out) == EOF ||
                write_json_str(out, qn) < 0 || fputc(',', out) == EOF ||
                write_json_str(out, fn) < 0 ||
                fprintf(out, ",%d,%d,\"%s\"]",
                        (int)al->line, cw,
                        _PyJitLocKind_Name((JitLocKind)al->kind)) < 0)
            {
                return -1;
            }
            if (al->parent >= cur) {
                break;
            }
            cur = al->parent;
        }
        if (fputs("]}", out) == EOF) {
            return -1;
        }
    }
    return fputs("]}\n", out) == EOF ? -1 : 0;
}

#endif  /* _PY_JIT_SUPPORTED */
