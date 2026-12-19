/*
 * Per-interpreter diagnostic logging channels, code-object filters, and
 * PyErr-safe formatters shared across RegCFG, Method JIT, and Trace JIT.
 *
 * Callers guard logging with JIT_LOG() or _PyJitLog_Enabled(), which
 * short-circuit on a single inline bitmask load when the channel is off
 * without evaluating format arguments. Custom %C, %W, %R, and %B specifiers
 * format code objects, IR words, SSA refs, and block IDs without clobbering
 * any active Python exception.
 *
 * Startup flag parsing and enable-mask computation live in core/config.c.
 */

#ifndef Py_JIT_CORE_API_LOG_H
#define Py_JIT_CORE_API_LOG_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_interp_structs.h"  // PyInterpreterState
#include "pycore_jit_config.h"      // _PyJitLogChannel, _PyJitLogConfig, _PyJitLogBuf

#include <stdarg.h>
#include <stdio.h>

/* Fast O(1) inline bitmask check: is this diagnostic channel active? */
static inline int
_PyJitLog_ChannelOn(const PyInterpreterState *interp, _PyJitLogChannel channel)
{
    return interp != NULL &&
           (interp->ceval.jit_config.log.enabled_mask & _PyJIT_LOG_BIT(channel)) != 0;
}

/* Out-of-line code filter match helper (called only when channel is active). */
extern int _PyJitLog_CodeMatches(const PyInterpreterState *interp,
                                 _PyJitLogChannel channel,
                                 const PyCodeObject *code);

/* Return non-zero if channel is enabled for interp and code matches the
 * channel's configured filter (or if no filter is set).  Zero function call
 * overhead when logging is disabled. */
static inline int
_PyJitLog_Enabled(const PyInterpreterState *interp,
                  _PyJitLogChannel channel,
                  const PyCodeObject *code)
{
    if (!_PyJitLog_ChannelOn(interp, channel)) {
        return 0;
    }
    return _PyJitLog_CodeMatches(interp, channel, code);
}

/* Return the diagnostic output stream for interp (defaults to stderr). */
static inline FILE *
_PyJitLog_Sink(const PyInterpreterState *interp)
{
    if (interp != NULL && interp->ceval.jit_config.log.sink != NULL) {
        return interp->ceval.jit_config.log.sink;
    }
    return stderr;
}

/* Redirect diagnostic output to sink (NULL restores stderr) or an in-memory
 * buffer (NULL disables memory capture and writes to sink). */
extern void _PyJitLog_SetSink(PyInterpreterState *interp, FILE *sink);
extern void _PyJitLog_SetMemBuf(PyInterpreterState *interp, _PyJitLogBuf *buf);
extern void _PyJitLogBuf_Fini(_PyJitLogBuf *buf);

/* Formatted diagnostic write to interp's mem_buf (if set) or sink.  No-op if
 * channel is disabled globally; callers filtering by code should use JIT_LOG()
 * or check _PyJitLog_Enabled() first.
 *
 * Custom domain format specifiers supported by _PyJitLog_Printf / JIT_LOG:
 *   %C  (const PyCodeObject *) -> qualname (fallback co_name or "?"), PyErr-safe
 *   %W  (_PyIRWord)            -> IR handler name (or "?")
 *   %R  (unsigned/_PyJitRef)   -> "%u" (or "none" for _PyJIT_NO_REF)
 *   %B  (int)                  -> "B%d" (or "B?" if < 0)
 * Plus standard printf specifiers (%d, %i, %u, %x, %X, %o, %p, %s, %c, %f,
 * %g, %e, width/precision/flags, length modifiers h/hh/l/ll/z/t/j, %%). */
extern void _PyJitLog_VPrintf(const PyInterpreterState *interp,
                              _PyJitLogChannel channel,
                              const char *fmt, va_list ap);
extern void _PyJitLog_Printf(const PyInterpreterState *interp,
                             _PyJitLogChannel channel,
                             const char *fmt, ...);

/* Single-statement guarded diagnostic log: arguments are evaluated ONLY when
 * _PyJitLog_Enabled(interp, ch, code) is true. */
#define JIT_LOG(interp, ch, code, ...)                                       \
    do {                                                                     \
        const PyInterpreterState *_jit_log_interp = (interp);                \
        _PyJitLogChannel _jit_log_ch = (ch);                                 \
        if (_PyJitLog_Enabled(_jit_log_interp, _jit_log_ch, (code))) {       \
            _PyJitLog_Printf(_jit_log_interp, _jit_log_ch, __VA_ARGS__);     \
        }                                                                    \
    } while (0)

/* Continuation write inside an already-enabled guard (checks only the inline
 * bitmask, avoiding repeated code-filter matching). */
#define JIT_LOG_CONT(interp, ch, ...)                                        \
    do {                                                                     \
        const PyInterpreterState *_jit_log_interp = (interp);                \
        _PyJitLogChannel _jit_log_ch = (ch);                                 \
        if (_PyJitLog_ChannelOn(_jit_log_interp, _jit_log_ch)) {             \
            _PyJitLog_Printf(_jit_log_interp, _jit_log_ch, __VA_ARGS__);     \
        }                                                                    \
    } while (0)

/* Write a code object's qualname (fallback co_name or "?") or co_filename
 * (fallback "?") directly to out without clobbering any active Python
 * exception.  Returns 0 on success, -1 on I/O error. */
extern int _PyJitLog_WriteCodeName(FILE *out, const PyCodeObject *code);
extern int _PyJitLog_WriteCodeFile(FILE *out, const PyCodeObject *code);

/* Copy a code object's qualname (falling back to co_name or "?") into buf
 * without clobbering any active Python exception.  Returns buf. */
extern const char *_PyJitLog_CodeName(const PyCodeObject *code,
                                      char *buf, size_t sz);

/* Format a perf-map / DWARF symbol name "<prefix>:<qualname>:<filename>" (or
 * with ":<anchor>" when has_anchor != 0) into buf without clobbering any
 * active Python exception.  Falls back to "<prefix>" if code is NULL or
 * UTF-8 conversion fails. */
extern void _PyJitLog_FormatCodeSymbol(char *buf, size_t sz,
                                       const char *prefix,
                                       const PyCodeObject *code,
                                       int has_anchor, uint32_t anchor);

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_LOG_H */
