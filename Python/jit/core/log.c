/*
 * Per-interpreter diagnostic log formatting, code-filter matching, and
 * FILE * or _PyJitLogBuf output sinks implementing core/api/jit_log.h.
 *
 * _PyJitLog_VPrintf() formats standard printf specifiers alongside PyJIT's
 * %C (code qualname), %W (IR word handler), %R (SSA ref), and %B (block ID)
 * extensions into either an in-memory _PyJitLogBuf or the configured stream.
 * Formatting code names saves and restores any active Python exception so
 * diagnostics never clobber live error state.
 *
 * Startup option parsing and inline channel bitmask checks live in
 * core/config.c and core/api/jit_log.h.
 */

#include "Python.h"
#include "pycore_code.h"
#include "pycore_interp.h"
#include "pycore_ir.h"              // _PyIRWord, IR_HANDLER
#include "pycore_ir_metadata.h"     // _PyIR_HandlerName, IR_NUM_HANDLERS
#include "jit_log.h"
#include "pycore_pystate.h"         // _PyThreadState_GET()
#include "jit_ir.h"        // _PyJIT_NO_REF

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Output sink adapter (FILE * or dynamically grown _PyJitLogBuf) ---- */

typedef struct {
    FILE *sink;
    _PyJitLogBuf *buf;
    int err;
} log_writer;

static void
log_write_bytes(log_writer *w, const char *s, size_t n)
{
    if (n == 0) {
        return;
    }
    if (w->buf != NULL) {
        _PyJitLogBuf *b = w->buf;
        if (n > SIZE_MAX - 1 - b->len) {
            w->err = 1;
            return;
        }
        size_t need = b->len + n + 1;
        if (need > b->cap) {
            size_t cap = b->cap ? b->cap : 256;
            while (cap < need) {
                if (cap > SIZE_MAX / 2) {
                    cap = need;
                    break;
                }
                cap *= 2;
            }
            char *next = PyMem_RawRealloc(b->data, cap);
            if (next == NULL) {
                w->err = 1;
                return;
            }
            b->data = next;
            b->cap = cap;
        }
        memcpy(b->data + b->len, s, n);
        b->len += n;
        b->data[b->len] = '\0';
        return;
    }
    if (fwrite(s, 1, n, w->sink) != n) {
        w->err = 1;
    }
}

static inline void
log_write_char(log_writer *w, char c)
{
    log_write_bytes(w, &c, 1);
}

static inline void
log_write_str(log_writer *w, const char *s)
{
    log_write_bytes(w, s, strlen(s));
}

static void
log_write_pad(log_writer *w, char pad, int count)
{
    if (count <= 0) {
        return;
    }
    char chunk[32];
    memset(chunk, pad, sizeof(chunk));
    while (count > 0) {
        int take = count < (int)sizeof(chunk) ? count : (int)sizeof(chunk);
        log_write_bytes(w, chunk, (size_t)take);
        count -= take;
    }
}

/* ---- PyErr-safe Unicode and code-object writers ---- */

static int
write_unicode_safe(log_writer *w, PyObject *obj)
{
    if (obj == NULL || !PyUnicode_Check(obj)) {
        return 0;
    }
    int has_tstate = (_PyThreadState_GET() != NULL);
    PyObject *exc = has_tstate ? PyErr_GetRaisedException() : NULL;
    Py_ssize_t len = 0;
    const char *s = PyUnicode_AsUTF8AndSize(obj, &len);
    int wrote = 0;
    if (s != NULL) {
        log_write_bytes(w, s, (size_t)len);
        wrote = 1;
    }
    if (has_tstate) {
        PyErr_Clear();
        PyErr_SetRaisedException(exc);
    }
    return wrote;
}

static void
write_code_name_to(log_writer *w, const PyCodeObject *code)
{
    if (code != NULL) {
        if (write_unicode_safe(w, code->co_qualname)) {
            return;
        }
        if (write_unicode_safe(w, code->co_name)) {
            return;
        }
    }
    log_write_char(w, '?');
}

static void
write_code_file_to(log_writer *w, const PyCodeObject *code)
{
    if (code != NULL && write_unicode_safe(w, code->co_filename)) {
        return;
    }
    log_write_char(w, '?');
}

int
_PyJitLog_WriteCodeName(FILE *out, const PyCodeObject *code)
{
    log_writer w = {.sink = out, .buf = NULL, .err = 0};
    write_code_name_to(&w, code);
    return w.err ? -1 : 0;
}

int
_PyJitLog_WriteCodeFile(FILE *out, const PyCodeObject *code)
{
    log_writer w = {.sink = out, .buf = NULL, .err = 0};
    write_code_file_to(&w, code);
    return w.err ? -1 : 0;
}

const char *
_PyJitLog_CodeName(const PyCodeObject *code, char *buf, size_t sz)
{
    if (sz == 0) {
        return "";
    }
    buf[0] = '?';
    if (sz > 1) {
        buf[1] = '\0';
    }
    if (code == NULL) {
        return buf;
    }
    int has_tstate = (_PyThreadState_GET() != NULL);
    PyObject *exc = has_tstate ? PyErr_GetRaisedException() : NULL;
    const char *s = NULL;
    if (code->co_qualname != NULL && PyUnicode_Check(code->co_qualname)) {
        s = PyUnicode_AsUTF8(code->co_qualname);
    }
    if (s == NULL) {
        if (has_tstate) {
            PyErr_Clear();
        }
        if (code->co_name != NULL && PyUnicode_Check(code->co_name)) {
            s = PyUnicode_AsUTF8(code->co_name);
        }
    }
    if (s != NULL) {
        size_t len = strlen(s);
        if (len >= sz) {
            len = sz - 1;
        }
        memcpy(buf, s, len);
        buf[len] = '\0';
    }
    if (has_tstate) {
        PyErr_Clear();
        PyErr_SetRaisedException(exc);
    }
    return buf;
}

void
_PyJitLog_FormatCodeSymbol(char *buf, size_t sz, const char *prefix,
                           const PyCodeObject *code,
                           int has_anchor, uint32_t anchor)
{
    if (sz == 0) {
        return;
    }
    PyOS_snprintf(buf, sz, "%s", prefix);
    if (code == NULL) {
        return;
    }
    int has_tstate = (_PyThreadState_GET() != NULL);
    PyObject *exc = has_tstate ? PyErr_GetRaisedException() : NULL;
    const char *qualname = (code->co_qualname != NULL && PyUnicode_Check(code->co_qualname))
                           ? PyUnicode_AsUTF8(code->co_qualname) : NULL;
    const char *filename = (code->co_filename != NULL && PyUnicode_Check(code->co_filename))
                           ? PyUnicode_AsUTF8(code->co_filename) : NULL;
    if (qualname != NULL && filename != NULL) {
        if (has_anchor) {
            PyOS_snprintf(buf, sz, "%s:%s:%s:%u",
                          prefix, qualname, filename, (unsigned)anchor);
        }
        else {
            PyOS_snprintf(buf, sz, "%s:%s:%s", prefix, qualname, filename);
        }
    }
    if (has_tstate) {
        PyErr_Clear();
        PyErr_SetRaisedException(exc);
    }
}

/* ---- Channel filter matching and sink control ---- */

static const char *
channel_filter(const _PyJitLogConfig *log, _PyJitLogChannel channel)
{
    switch (channel) {
        case _PyJIT_LOG_METHOD_SUMMARY:
        case _PyJIT_LOG_METHOD_CFG:
        case _PyJIT_LOG_METHOD_IR:
        case _PyJIT_LOG_METHOD_ALL:
        case _PyJIT_LOG_METHOD_INLINE:
            return log->method_filter;
        case _PyJIT_LOG_TRACE_SUMMARY:
        case _PyJIT_LOG_TRACE_BASIC:
        case _PyJIT_LOG_TRACE_FULL:
        case _PyJIT_LOG_TRACE_PASSES:
            return log->trace_filter;
        default:
            return "";
    }
}

int
_PyJitLog_CodeMatches(const PyInterpreterState *interp,
                      _PyJitLogChannel channel,
                      const PyCodeObject *code)
{
    const char *filter = channel_filter(&interp->ceval.jit_config.log, channel);
    if (filter[0] == '\0') {
        return 1;
    }
    if (code == NULL) {
        return 0;
    }
    int has_tstate = (_PyThreadState_GET() != NULL);
    PyObject *exc = has_tstate ? PyErr_GetRaisedException() : NULL;
    int matched = 0;
    if (code->co_qualname != NULL && PyUnicode_Check(code->co_qualname)) {
        const char *q = PyUnicode_AsUTF8(code->co_qualname);
        if (q != NULL && strstr(q, filter) != NULL) {
            matched = 1;
        }
        else if (q == NULL && has_tstate) {
            PyErr_Clear();
        }
    }
    if (!matched && code->co_name != NULL && PyUnicode_Check(code->co_name)) {
        const char *n = PyUnicode_AsUTF8(code->co_name);
        if (n != NULL && strstr(n, filter) != NULL) {
            matched = 1;
        }
        else if (n == NULL && has_tstate) {
            PyErr_Clear();
        }
    }
    if (has_tstate) {
        PyErr_Clear();
        PyErr_SetRaisedException(exc);
    }
    return matched;
}

void
_PyJitLog_SetSink(PyInterpreterState *interp, FILE *sink)
{
    if (interp != NULL) {
        interp->ceval.jit_config.log.sink = sink != NULL ? sink : stderr;
    }
}

void
_PyJitLog_SetMemBuf(PyInterpreterState *interp, _PyJitLogBuf *buf)
{
    if (interp != NULL) {
        interp->ceval.jit_config.log.mem_buf = buf;
    }
}

void
_PyJitLogBuf_Fini(_PyJitLogBuf *buf)
{
    if (buf != NULL) {
        PyMem_RawFree(buf->data);
        buf->data = NULL;
        buf->len = 0;
        buf->cap = 0;
    }
}

/* ---- Custom formatter (%C, %W, %R, %B + standard printf specifiers) ---- */

enum {
    LEN_NONE = 0,
    LEN_HH,
    LEN_H,
    LEN_L,
    LEN_LL,
    LEN_Z,
    LEN_T,
    LEN_J,
};

static size_t
build_spec(char *spec, size_t cap, int flags_minus, int flags_plus,
           int flags_space, int flags_hash, int flags_zero,
           int has_width, int width, int has_prec, int prec,
           int length, char conv)
{
    size_t pos = 0;
    spec[pos++] = '%';
    if (flags_minus && pos + 1 < cap) spec[pos++] = '-';
    if (flags_plus && pos + 1 < cap) spec[pos++] = '+';
    if (flags_space && pos + 1 < cap) spec[pos++] = ' ';
    if (flags_hash && pos + 1 < cap) spec[pos++] = '#';
    if (flags_zero && pos + 1 < cap) spec[pos++] = '0';
    if (has_width && pos + 16 < cap) {
        pos += (size_t)snprintf(spec + pos, cap - pos, "%d", width);
    }
    if (has_prec && pos + 16 < cap) {
        pos += (size_t)snprintf(spec + pos, cap - pos, ".%d", prec);
    }
    switch (length) {
        case LEN_HH:
            if (pos + 2 < cap) { spec[pos++] = 'h'; spec[pos++] = 'h'; }
            break;
        case LEN_H:
            if (pos + 1 < cap) { spec[pos++] = 'h'; }
            break;
        case LEN_L:
            if (pos + 1 < cap) { spec[pos++] = 'l'; }
            break;
        case LEN_LL:
            if (pos + 2 < cap) { spec[pos++] = 'l'; spec[pos++] = 'l'; }
            break;
        case LEN_Z:
            if (pos + 1 < cap) { spec[pos++] = 'z'; }
            break;
        case LEN_T:
            if (pos + 1 < cap) { spec[pos++] = 't'; }
            break;
        case LEN_J:
            if (pos + 1 < cap) { spec[pos++] = 'j'; }
            break;
        default:
            break;
    }
    if (pos + 1 < cap) {
        spec[pos++] = conv;
    }
    spec[pos] = '\0';
    return pos;
}

#define LOG_EMIT_SNPRINTF(w, spec, val)                                      \
    do {                                                                     \
        char _tmp[128];                                                      \
        int _n = snprintf(_tmp, sizeof(_tmp), (spec), (val));                \
        if (_n > 0) {                                                        \
            if ((size_t)_n < sizeof(_tmp)) {                                 \
                log_write_bytes((w), _tmp, (size_t)_n);                      \
            }                                                                \
            else {                                                           \
                char *_dyn = PyMem_RawMalloc((size_t)_n + 1);                \
                if (_dyn != NULL) {                                          \
                    int _n2 = snprintf(_dyn, (size_t)_n + 1, (spec), (val)); \
                    if (_n2 > 0) {                                           \
                        log_write_bytes((w), _dyn, (size_t)_n2);             \
                    }                                                        \
                    PyMem_RawFree(_dyn);                                     \
                }                                                            \
            }                                                                \
        }                                                                    \
    } while (0)

static int
format_custom_spec(log_writer *w, char conv, va_list *ap)
{
    switch (conv) {
        case 'C': {
            const PyCodeObject *code = va_arg(*ap, const PyCodeObject *);
            write_code_name_to(w, code);
            return 1;
        }
        case 'W': {
            _PyIRWord word = va_arg(*ap, _PyIRWord);
            int handler = IR_HANDLER(word);
            const char *name = (handler >= 0 && handler < IR_NUM_HANDLERS)
                               ? _PyIR_HandlerName(handler) : "?";
            log_write_str(w, name);
            return 1;
        }
        case 'R': {
            unsigned ref = va_arg(*ap, unsigned);
            if (ref == _PyJIT_NO_REF) {
                log_write_str(w, "none");
            }
            else {
                char tmp[24];
                int n = snprintf(tmp, sizeof(tmp), "%%%u", ref);
                if (n > 0) {
                    log_write_bytes(w, tmp, (size_t)n);
                }
            }
            return 1;
        }
        case 'B': {
            int bid = va_arg(*ap, int);
            if (bid < 0) {
                log_write_str(w, "B?");
            }
            else {
                char tmp[24];
                int n = snprintf(tmp, sizeof(tmp), "B%d", bid);
                if (n > 0) {
                    log_write_bytes(w, tmp, (size_t)n);
                }
            }
            return 1;
        }
        default:
            return 0;
    }
}

static int
format_numeric_spec(log_writer *w, const char *spec, int length,
                    char conv, va_list *ap)
{
    if (conv == 'd' || conv == 'i') {
        switch (length) {
            case LEN_L: {
                long v = va_arg(*ap, long);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            case LEN_LL: {
                long long v = va_arg(*ap, long long);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            case LEN_Z: {
                Py_ssize_t v = va_arg(*ap, Py_ssize_t);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            case LEN_T: {
                ptrdiff_t v = va_arg(*ap, ptrdiff_t);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            case LEN_J: {
                intmax_t v = va_arg(*ap, intmax_t);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            default: {
                int v = va_arg(*ap, int);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
        }
    }
    if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
        switch (length) {
            case LEN_L: {
                unsigned long v = va_arg(*ap, unsigned long);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            case LEN_LL: {
                unsigned long long v = va_arg(*ap, unsigned long long);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            case LEN_Z: {
                size_t v = va_arg(*ap, size_t);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            case LEN_T: {
                ptrdiff_t v = va_arg(*ap, ptrdiff_t);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            case LEN_J: {
                uintmax_t v = va_arg(*ap, uintmax_t);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
            default: {
                unsigned int v = va_arg(*ap, unsigned int);
                LOG_EMIT_SNPRINTF(w, spec, v);
                return 1;
            }
        }
    }
    if (conv == 'p') {
        const void *v = va_arg(*ap, const void *);
        LOG_EMIT_SNPRINTF(w, spec, v);
        return 1;
    }
    if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
        conv == 'g' || conv == 'G') {
        double v = va_arg(*ap, double);
        LOG_EMIT_SNPRINTF(w, spec, v);
        return 1;
    }
    return 0;
}

static void
format_to_writer(log_writer *w, const char *fmt, va_list ap)
{
    va_list args;
    va_copy(args, ap);
    const char *p = fmt;
    while (*p != '\0') {
        const char *lit = p;
        while (*p != '\0' && *p != '%') {
            p++;
        }
        if (p > lit) {
            log_write_bytes(w, lit, (size_t)(p - lit));
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        p++;  /* skip '%' */
        if (*p == '%') {
            log_write_char(w, '%');
            p++;
            continue;
        }

        /* Flags */
        int f_minus = 0, f_plus = 0, f_space = 0, f_hash = 0, f_zero = 0;
        for (;;) {
            if (*p == '-') f_minus = 1;
            else if (*p == '+') f_plus = 1;
            else if (*p == ' ') f_space = 1;
            else if (*p == '#') f_hash = 1;
            else if (*p == '0') f_zero = 1;
            else break;
            p++;
        }

        /* Width */
        int has_width = 0, width = 0;
        if (*p == '*') {
            has_width = 1;
            width = va_arg(args, int);
            if (width < 0) {
                f_minus = 1;
                width = width == INT_MIN ? INT_MAX : -width;
            }
            p++;
        }
        else if (*p >= '0' && *p <= '9') {
            has_width = 1;
            while (*p >= '0' && *p <= '9') {
                if (width < 1000000) {
                    width = width * 10 + (*p - '0');
                }
                p++;
            }
        }

        /* Precision */
        int has_prec = 0, prec = 0;
        if (*p == '.') {
            p++;
            if (*p == '*') {
                prec = va_arg(args, int);
                if (prec >= 0) {
                    has_prec = 1;
                }
                p++;
            }
            else {
                has_prec = 1;
                while (*p >= '0' && *p <= '9') {
                    if (prec < 1000000) {
                        prec = prec * 10 + (*p - '0');
                    }
                    p++;
                }
            }
        }

        /* Length modifier */
        int length = LEN_NONE;
        if (*p == 'h') {
            p++;
            if (*p == 'h') { length = LEN_HH; p++; }
            else { length = LEN_H; }
        }
        else if (*p == 'l') {
            p++;
            if (*p == 'l') { length = LEN_LL; p++; }
            else { length = LEN_L; }
        }
        else if (*p == 'z') { length = LEN_Z; p++; }
        else if (*p == 't') { length = LEN_T; p++; }
        else if (*p == 'j') { length = LEN_J; p++; }

        char conv = *p;
        if (conv == '\0') {
            log_write_bytes(w, start, (size_t)(p - start));
            break;
        }
        p++;

        /* Custom PyJIT domain specifiers */
        if (length == LEN_NONE && format_custom_spec(w, conv, &args)) {
            continue;
        }

        /* Standard string & char specifiers (unbounded, zero truncation) */
        if (conv == 's') {
            const char *s = va_arg(args, const char *);
            if (s == NULL) {
                s = "(null)";
            }
            size_t slen = has_prec ? strnlen(s, (size_t)prec) : strlen(s);
            int pad = (has_width && (size_t)width > slen) ? width - (int)slen : 0;
            if (!f_minus && pad > 0) {
                log_write_pad(w, ' ', pad);
            }
            log_write_bytes(w, s, slen);
            if (f_minus && pad > 0) {
                log_write_pad(w, ' ', pad);
            }
            continue;
        }
        if (conv == 'c') {
            char ch = (char)va_arg(args, int);
            int pad = (has_width && width > 1) ? width - 1 : 0;
            if (!f_minus && pad > 0) {
                log_write_pad(w, ' ', pad);
            }
            log_write_char(w, ch);
            if (f_minus && pad > 0) {
                log_write_pad(w, ' ', pad);
            }
            continue;
        }

        /* Standard numeric & pointer specifiers */
        char spec[64];
        build_spec(spec, sizeof(spec), f_minus, f_plus, f_space, f_hash, f_zero,
                   has_width, width, has_prec, prec, length, conv);
        if (format_numeric_spec(w, spec, length, conv, &args)) {
            continue;
        }

        /* Unknown specifier: emit literally */
        log_write_bytes(w, start, (size_t)(p - start));
    }
    va_end(args);
}

void
_PyJitLog_VPrintf(const PyInterpreterState *interp,
                  _PyJitLogChannel channel,
                  const char *fmt, va_list ap)
{
    if (!_PyJitLog_ChannelOn(interp, channel)) {
        return;
    }
    log_writer w = {
        .sink = _PyJitLog_Sink(interp),
        .buf = interp->ceval.jit_config.log.mem_buf,
        .err = 0,
    };
    format_to_writer(&w, fmt, ap);
}

void
_PyJitLog_Printf(const PyInterpreterState *interp,
                 _PyJitLogChannel channel,
                 const char *fmt, ...)
{
    if (!_PyJitLog_ChannelOn(interp, channel)) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    _PyJitLog_VPrintf(interp, channel, fmt, ap);
    va_end(ap);
}
