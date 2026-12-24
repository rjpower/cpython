/* Honesty scopes: see Include/internal/pycore_honesty.h.  The scope is one
 * per OS thread, set around each extern call and checked at the events it
 * forbids.  Assert builds only. */

#include "Python.h"
#include "pycore_honesty.h"
#include "pycore_pyerrors.h"   // _Py_FatalErrorFormat()

#ifdef HAVE_EXECINFO_H
#  include <execinfo.h>
#endif
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>               // getenv()
#include <string.h>

#ifdef Py_HONESTY_SCOPES

static _Py_thread_local _PyHonestyScope current_scope;

_PyHonestyScope
_PyHonesty_Enter(uint8_t forbid, const char *name)
{
    _PyHonestyScope previous = current_scope;
    current_scope = (_PyHonestyScope){forbid, name};
    return previous;
}

_PyHonestyScope
_PyHonesty_Narrow(uint8_t forbid, const char *name)
{
    _PyHonestyScope previous = current_scope;
    current_scope.forbid |= forbid;
    current_scope.extern_name = name;
    return previous;
}

void
_PyHonesty_Leave(const _PyHonestyScope *previous)
{
    current_scope = *previous;
}

JitTlsOffset
_PyHonesty_ThreadOffset(void)
{
#if defined(__x86_64__) && defined(__linux__)
    /* The thread pointer is fs:0, the TCB's pointer to itself (ELF Variant II:
     * static TLS lies at negative 8-byte-aligned offsets below TP). */
    char *tp;
    __asm__("movq %%fs:0, %0" : "=r"(tp));
    intptr_t off = (char *)&current_scope - tp;
    if (off == 0 || off < INT32_MIN || off > INT32_MAX) {
        return JIT_TLS_OFFSET_NONE;
    }
    return (JitTlsOffset){(int32_t)off, true};
#elif defined(__aarch64__) && defined(__linux__)
    /* The thread pointer is tpidr_el0 on Linux AArch64 (ELF Variant I:
     * static TLS lies at positive 8-byte-aligned offsets above TP). */
    char *tp;
    __asm__("mrs %0, tpidr_el0" : "=r"(tp));
    intptr_t off = (char *)&current_scope - tp;
    if (off <= 0 || off > INT32_MAX) {
        return JIT_TLS_OFFSET_NONE;
    }
    return (JitTlsOffset){(int32_t)off, true};
#else
    return JIT_TLS_OFFSET_NONE;
#endif
}

/* PYTHONHONESTY=report:FILE appends each distinct violation to FILE and goes
 * on, for a sweep of a test suite: the default is a fatal error. */
#define REPORTED_MAX 512

static const char *
report_file(void)
{
    static const char *path = (const char *)-1;
    if (path == (const char *)-1) {
        const char *env = getenv("PYTHONHONESTY");
        path = env != NULL && strncmp(env, "report:", 7) == 0 ? env + 7 : NULL;
    }
    return path;
}

/* Whether (name, event, site) was reported already */
static bool
reported(const char *name, uint8_t event, const char *site)
{
    static struct { const char *name, *site; uint8_t event; } seen[REPORTED_MAX];
    static int count;
    for (int i = 0; i < count; i++) {
        if (seen[i].name == name && seen[i].site == site && seen[i].event == event) {
            return true;
        }
    }
    if (count < REPORTED_MAX) {
        seen[count].name = name;
        seen[count].site = site;
        seen[count].event = event;
        count++;
    }
    return false;
}

void
_PyHonesty_Check(uint8_t event, const char *site)
{
    if (!(current_scope.forbid & event)) {
        return;
    }
    const char *what = event == _PyHonesty_PYTHON ? "run no Python"
                     : event == _PyHonesty_ALLOC ? "allocate nothing"
                     : "raise nothing";
    const char *path = report_file();
    if (path != NULL) {
        if (!reported(current_scope.extern_name, event, site)) {
            FILE *f = fopen(path, "a");
            if (f != NULL) {
                fprintf(f, "extern %s is declared to %s, but it reached %s\n",
                        current_scope.extern_name, what, site);
#ifdef HAVE_EXECINFO_H
                void *frames[12];
                int n = backtrace(frames, 12);
                fflush(f);
                backtrace_symbols_fd(frames, n, fileno(f));
#endif
                fclose(f);
            }
        }
        return;
    }
    _Py_FatalErrorFormat(__func__, "dishonest extern %s: declared to %s, "
                         "but it reached %s", current_scope.extern_name, what,
                         site);
}

#endif
