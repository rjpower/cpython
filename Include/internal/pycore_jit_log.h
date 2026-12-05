/* Unified per-interpreter diagnostic logging for the method and tracing JITs
 * (Python/jit_log.c). */

#ifndef Py_INTERNAL_JIT_LOG_H
#define Py_INTERNAL_JIT_LOG_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdio.h>

/* Diagnostic channels */
typedef enum {
    _PyJIT_LOG_METHOD_SUMMARY = 0,
    _PyJIT_LOG_METHOD_CFG     = 1,
    _PyJIT_LOG_METHOD_IR      = 2,
    _PyJIT_LOG_METHOD_ALL     = 3,
    _PyJIT_LOG_METHOD_INLINE  = 4,
    _PyJIT_LOG_TRACE_SUMMARY  = 5,
    _PyJIT_LOG_TRACE_BASIC    = 6,
    _PyJIT_LOG_TRACE_FULL     = 7,
    _PyJIT_LOG_TRACE_PASSES   = 8,
} _PyJitLogChannel;

/* Method dump levels stored in _PyJitLogConfig.method_level */
enum {
    _PyJIT_METHOD_DUMP_NONE    = 0,
    _PyJIT_METHOD_DUMP_SUMMARY = 1,
    _PyJIT_METHOD_DUMP_CFG     = 2,
    _PyJIT_METHOD_DUMP_IR      = 3,
    _PyJIT_METHOD_DUMP_ALL     = 4,
};

/* Trace dump modes stored in _PyJitLogConfig.trace_mode */
enum {
    _PyJIT_TRACE_DUMP_NONE    = 0,
    _PyJIT_TRACE_DUMP_SUMMARY = 1,
    _PyJIT_TRACE_DUMP_BASIC   = 2,
    _PyJIT_TRACE_DUMP_FULL    = 3,
    _PyJIT_TRACE_DUMP_PASSES  = 4,
};

#define _PyJIT_LOG_FILTER_MAX 256

typedef struct _PyJitLogConfig {
    uint8_t method_level;
    uint8_t trace_mode;
    char method_filter[_PyJIT_LOG_FILTER_MAX];
    char trace_filter[_PyJIT_LOG_FILTER_MAX];
    FILE *sink;
} _PyJitLogConfig;

/* Initialize interp->ceval.jit_log from -X options and environment variables
 * (-X method_dump, -X method_filter, -X trace_dump, -X trace_filter,
 * PYTHON_METHOD_DUMP, PYTHON_METHOD_FILTER, PYTHON_TRACE_DUMP,
 * PYTHON_TRACE_FILTER).  Called once during _PyJit_InitInterpreter(). */
extern PyStatus _PyJitLog_Init(PyInterpreterState *interp);

/* Return non-zero if channel is enabled for interp and (when code != NULL)
 * code's qualname or name matches the channel's configured filter. */
extern int _PyJitLog_Enabled(const PyInterpreterState *interp,
                             _PyJitLogChannel channel,
                             const PyCodeObject *code);

/* Return the diagnostic output stream for interp (defaults to stderr). */
extern FILE *_PyJitLog_Sink(const PyInterpreterState *interp);

/* Formatted diagnostic write to interp's sink (no-op if channel is disabled
 * globally; callers filtering by code should check _PyJitLog_Enabled first). */
extern void _PyJitLog_Printf(const PyInterpreterState *interp,
                             _PyJitLogChannel channel,
                             const char *fmt, ...)
    Py_GCC_ATTRIBUTE((format(printf, 3, 4)));

/* Copy a code object's qualname (falling back to co_name or "?") into buf
 * without clobbering any active Python exception.  Returns buf. */
extern const char *_PyJitLog_CodeName(const PyCodeObject *code,
                                      char *buf, size_t sz);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_LOG_H */
