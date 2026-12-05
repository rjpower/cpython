/* Unified per-interpreter diagnostic logging for the method and tracing JITs
 * (Include/internal/pycore_jit_log.h). */

#include "Python.h"
#include "pycore_code.h"
#include "pycore_initconfig.h"      // _Py_GetEnv(), _Py_get_xoption()
#include "pycore_interp.h"
#include "pycore_jit_log.h"
#include "pycore_pystate.h"

#include <stdarg.h>
#include <string.h>
#include <wchar.h>

static int
method_dump_level_named(const char *val)
{
    if (strcmp(val, "off") == 0 || strcmp(val, "none") == 0 || val[0] == '\0') {
        return _PyJIT_METHOD_DUMP_NONE;
    }
    if (strcmp(val, "summary") == 0) {
        return _PyJIT_METHOD_DUMP_SUMMARY;
    }
    if (strcmp(val, "cfg") == 0) {
        return _PyJIT_METHOD_DUMP_CFG;
    }
    if (strcmp(val, "ir") == 0) {
        return _PyJIT_METHOD_DUMP_IR;
    }
    if (strcmp(val, "all") == 0) {
        return _PyJIT_METHOD_DUMP_ALL;
    }
    return -1;
}

static int
trace_dump_mode_named(const char *val)
{
    if (strcmp(val, "off") == 0 || strcmp(val, "none") == 0 || val[0] == '\0') {
        return _PyJIT_TRACE_DUMP_NONE;
    }
    if (strcmp(val, "summary") == 0) {
        return _PyJIT_TRACE_DUMP_SUMMARY;
    }
    if (strcmp(val, "basic") == 0 || strcmp(val, "1") == 0) {
        return _PyJIT_TRACE_DUMP_BASIC;
    }
    if (strcmp(val, "full") == 0) {
        return _PyJIT_TRACE_DUMP_FULL;
    }
    if (strcmp(val, "passes") == 0) {
        return _PyJIT_TRACE_DUMP_PASSES;
    }
    return _PyJIT_TRACE_DUMP_BASIC;
}

static void
copy_ascii_wide(const wchar_t *src, char *dst, size_t cap)
{
    if (cap == 0) {
        return;
    }
    size_t n = 0;
    while (src[n] != L'\0' && n + 1 < cap) {
        dst[n] = src[n] < 128 ? (char)src[n] : '?';
        n++;
    }
    dst[n] = '\0';
}

static void
read_filter(const PyConfig *config, const wchar_t *xname, const char *envname,
            char *dst, size_t cap)
{
    dst[0] = '\0';
    const wchar_t *fopt = _Py_get_xoption(&config->xoptions, xname);
    if (fopt != NULL) {
        const wchar_t *sep = wcschr(fopt, L'=');
        if (sep != NULL) {
            copy_ascii_wide(sep + 1, dst, cap);
        }
        return;
    }
    const char *fenv = _Py_GetEnv(config->use_environment, envname);
    if (fenv != NULL) {
        size_t n = strlen(fenv);
        if (n >= cap) {
            n = cap - 1;
        }
        memcpy(dst, fenv, n);
        dst[n] = '\0';
    }
}

PyStatus
_PyJitLog_Init(PyInterpreterState *interp)
{
    const PyConfig *config = &interp->config;
    _PyJitLogConfig *log = &interp->ceval.jit_log;
    memset(log, 0, sizeof(*log));
    log->sink = stderr;

    /* -X method_dump / PYTHON_METHOD_DUMP */
    int mlevel = _PyJIT_METHOD_DUMP_NONE;
    const wchar_t *mopt = _Py_get_xoption(&config->xoptions, L"method_dump");
    if (mopt != NULL) {
        const wchar_t *sep = wcschr(mopt, L'=');
        char val[16] = "";
        if (sep == NULL) {
            /* Bare -X method_dump defaults to summary */
            strcpy(val, "summary");
        }
        else if (wcslen(sep + 1) < sizeof(val)) {
            copy_ascii_wide(sep + 1, val, sizeof(val));
        }
        else {
            strcpy(val, "?");
        }
        mlevel = method_dump_level_named(val);
        if (mlevel < 0) {
            return _PyStatus_ERR("-X method_dump: expected summary, cfg, ir, all or off");
        }
    }
    else {
        const char *menv = _Py_GetEnv(config->use_environment, "PYTHON_METHOD_DUMP");
        if (menv != NULL) {
            mlevel = method_dump_level_named(menv);
            if (mlevel < 0) {
                return _PyStatus_ERR("PYTHON_METHOD_DUMP: expected summary, cfg, ir, all or off");
            }
        }
    }
    log->method_level = (uint8_t)mlevel;
    read_filter(config, L"method_filter", "PYTHON_METHOD_FILTER",
                log->method_filter, sizeof(log->method_filter));

    /* -X trace_dump / PYTHON_TRACE_DUMP */
    int tmode = _PyJIT_TRACE_DUMP_NONE;
    const wchar_t *topt = _Py_get_xoption(&config->xoptions, L"trace_dump");
    if (topt != NULL) {
        const wchar_t *sep = wcschr(topt, L'=');
        if (sep == NULL) {
            tmode = _PyJIT_TRACE_DUMP_BASIC;
        }
        else {
            char val[16] = "";
            if (wcslen(sep + 1) < sizeof(val)) {
                copy_ascii_wide(sep + 1, val, sizeof(val));
            }
            tmode = trace_dump_mode_named(val);
        }
    }
    else {
        const char *tenv = _Py_GetEnv(config->use_environment, "PYTHON_TRACE_DUMP");
        if (tenv != NULL) {
            tmode = trace_dump_mode_named(tenv);
        }
    }
    log->trace_mode = (uint8_t)tmode;
    read_filter(config, L"trace_filter", "PYTHON_TRACE_FILTER",
                log->trace_filter, sizeof(log->trace_filter));

    return _PyStatus_OK();
}

static int
channel_active(const _PyJitLogConfig *log, _PyJitLogChannel channel)
{
    switch (channel) {
        case _PyJIT_LOG_METHOD_SUMMARY:
            return log->method_level >= _PyJIT_METHOD_DUMP_SUMMARY;
        case _PyJIT_LOG_METHOD_CFG:
            return log->method_level >= _PyJIT_METHOD_DUMP_CFG;
        case _PyJIT_LOG_METHOD_IR:
            return log->method_level >= _PyJIT_METHOD_DUMP_IR;
        case _PyJIT_LOG_METHOD_ALL:
        case _PyJIT_LOG_METHOD_INLINE:
            return log->method_level >= _PyJIT_METHOD_DUMP_ALL;
        case _PyJIT_LOG_TRACE_SUMMARY:
            return log->trace_mode == _PyJIT_TRACE_DUMP_SUMMARY;
        case _PyJIT_LOG_TRACE_BASIC:
            return log->trace_mode == _PyJIT_TRACE_DUMP_BASIC ||
                   log->trace_mode == _PyJIT_TRACE_DUMP_FULL;
        case _PyJIT_LOG_TRACE_FULL:
            return log->trace_mode == _PyJIT_TRACE_DUMP_FULL;
        case _PyJIT_LOG_TRACE_PASSES:
            return log->trace_mode == _PyJIT_TRACE_DUMP_PASSES;
        default:
            return 0;
    }
}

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
        default:
            return log->trace_filter;
    }
}

static int
code_matches_filter(const PyCodeObject *code, const char *filter)
{
    if (filter[0] == '\0' || code == NULL) {
        return 1;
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

int
_PyJitLog_Enabled(const PyInterpreterState *interp,
                  _PyJitLogChannel channel,
                  const PyCodeObject *code)
{
    if (interp == NULL) {
        return 0;
    }
    const _PyJitLogConfig *log = &interp->ceval.jit_log;
    if (!channel_active(log, channel)) {
        return 0;
    }
    return code_matches_filter(code, channel_filter(log, channel));
}

FILE *
_PyJitLog_Sink(const PyInterpreterState *interp)
{
    if (interp != NULL && interp->ceval.jit_log.sink != NULL) {
        return interp->ceval.jit_log.sink;
    }
    return stderr;
}

void
_PyJitLog_Printf(const PyInterpreterState *interp,
                 _PyJitLogChannel channel,
                 const char *fmt, ...)
{
    if (interp == NULL || !channel_active(&interp->ceval.jit_log, channel)) {
        return;
    }
    FILE *sink = _PyJitLog_Sink(interp);
    va_list ap;
    va_start(ap, fmt);
    (void)vfprintf(sink, fmt, ap);
    va_end(ap);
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
