/*
 * Startup option parsing for JIT, Trace, RegCFG, and diagnostic logging
 * flags into per-interpreter _PyJitConfig.
 *
 * Called during interpreter initialization (_PyJitConfig_Init), this file
 * reads -X options and environment variables (honoring
 * config->use_environment), validates integer bounds and named modes, and
 * computes the initial log channel bitmask. Invalid values fail closed with
 * a PyStatus error.
 *
 * Runtime tier admission and diagnostic formatting live in core/policy.c
 * and core/log.c.
 */

#include "Python.h"
#include "pycore_initconfig.h"      // _Py_GetEnv(), _Py_get_xoption(), _PyStatus_ERR()
#include "pycore_interp.h"          // PyInterpreterState
#include "pycore_ir.h"              // IR_MAX_SLOTS
#include "pycore_jit.h"             // _PyJIT_*, _PyJit_IsAvailable()
#include "pycore_jit_config.h"
#include "jit_trace_pass.h"      // _PyTRACE_PASS_ALL

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static int
jit_mode_named(const char *value)
{
    if (strcmp(value, "off") == 0 || strcmp(value, "0") == 0) {
        return _PyJIT_OFF;
    }
    if (strcmp(value, "on") == 0 || strcmp(value, "1") == 0) {
        return _PyJIT_ON;
    }
    if (strcmp(value, "always") == 0) {
        return _PyJIT_ALWAYS;
    }
    return -1;
}

static int
trace_mode_named(const char *value)
{
    static const struct {
        const char *name;
        _PyTraceMode mode;
    } modes[] = {
        {"off", _PyTRACE_OFF},
        {"on", _PyTRACE_ON},
        {"always", _PyTRACE_ALWAYS},
        {"exits", _PyTRACE_EXITS},
        {"deopt", _PyTRACE_DEOPT},
    };
    for (size_t i = 0; i < Py_ARRAY_LENGTH(modes); i++) {
        if (strcmp(value, modes[i].name) == 0) {
            return modes[i].mode;
        }
    }
    return -1;
}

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
    if (strcmp(val, "inline") == 0) {
        return _PyJIT_METHOD_DUMP_INLINE;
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
    return -1;
}

/* Parse an unsigned decimal integer in [lo, hi]:
 * 1 if valid (stored in *value), -1 if invalid. */
static int
parse_uint64_range(const char *text, uint64_t lo, uint64_t hi, uint64_t *value)
{
    char *end = NULL;
    errno = 0;
    unsigned long long n = isdigit((unsigned char)text[0])
                           ? strtoull(text, &end, 10) : 0;
    if (end == NULL || *end != '\0' || errno != 0 || n < lo || n > hi) {
        return -1;
    }
    *value = n;
    return 1;
}

/* Parse an unsigned decimal integer in [lo, hi] from env var name:
 * 1 if set and valid (stored in *value), 0 if unset, -1 if invalid. */
static int
env_number(const PyConfig *config, const char *name, uint64_t lo, uint64_t hi,
           uint64_t *value)
{
    const char *text = _Py_GetEnv(config->use_environment, name);
    if (text == NULL) {
        return 0;
    }
    return parse_uint64_range(text, lo, hi, value);
}

static void
copy_ascii_wide(const wchar_t *src, char *dst, size_t cap)
{
    if (cap == 0) {
        return;
    }
    size_t n = 0;
    while (src[n] != L'\0' && n + 1 < cap) {
        dst[n] = (src[n] >= 0 && src[n] < 128) ? (char)src[n] : '?';
        n++;
    }
    dst[n] = '\0';
}

/* Encode wide string to UTF-8 into dst[0..cap-1] (always NUL-terminated). */
static void
copy_utf8_wide(const wchar_t *src, char *dst, size_t cap)
{
    if (cap == 0) {
        return;
    }
    size_t pos = 0;
    for (size_t i = 0; src[i] != L'\0'; i++) {
        uint32_t cp = (uint32_t)src[i];
        char tmp[4];
        size_t len;
        if (cp < 0x80u) {
            tmp[0] = (char)cp;
            len = 1;
        }
        else if (cp < 0x800u) {
            tmp[0] = (char)(0xC0u | (cp >> 6));
            tmp[1] = (char)(0x80u | (cp & 0x3Fu));
            len = 2;
        }
        else if (cp < 0x10000u) {
            tmp[0] = (char)(0xE0u | (cp >> 12));
            tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            tmp[2] = (char)(0x80u | (cp & 0x3Fu));
            len = 3;
        }
        else if (cp <= 0x10FFFFu) {
            tmp[0] = (char)(0xF0u | (cp >> 18));
            tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            tmp[3] = (char)(0x80u | (cp & 0x3Fu));
            len = 4;
        }
        else {
            tmp[0] = '?';
            len = 1;
        }
        if (pos + len >= cap) {
            break;
        }
        memcpy(dst + pos, tmp, len);
        pos += len;
    }
    dst[pos] = '\0';
}

static void
copy_cstr(const char *src, char *dst, size_t cap)
{
    if (cap == 0) {
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void
read_string_option(const PyConfig *config, const wchar_t *xname,
                   const char *envname, int utf8, char *dst, size_t cap)
{
    dst[0] = '\0';
    const wchar_t *opt = _Py_get_xoption(&config->xoptions, xname);
    if (opt != NULL) {
        const wchar_t *sep = wcschr(opt, L'=');
        if (sep != NULL) {
            if (utf8) {
                copy_utf8_wide(sep + 1, dst, cap);
            }
            else {
                copy_ascii_wide(sep + 1, dst, cap);
            }
        }
        return;
    }
    const char *env = _Py_GetEnv(config->use_environment, envname);
    if (env != NULL) {
        copy_cstr(env, dst, cap);
    }
}

uint32_t
_PyJitConfig_ComputeLogMask(const _PyJitLogConfig *log, int regcfg_dump)
{
    uint32_t mask = 0;
    switch (log->method_level) {
        case _PyJIT_METHOD_DUMP_SUMMARY:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_SUMMARY);
            break;
        case _PyJIT_METHOD_DUMP_CFG:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_SUMMARY) |
                    _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_CFG);
            break;
        case _PyJIT_METHOD_DUMP_IR:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_SUMMARY) |
                    _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_CFG) |
                    _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_IR);
            break;
        case _PyJIT_METHOD_DUMP_INLINE:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_INLINE);
            break;
        case _PyJIT_METHOD_DUMP_ALL:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_SUMMARY) |
                    _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_CFG) |
                    _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_IR) |
                    _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_ALL) |
                    _PyJIT_LOG_BIT(_PyJIT_LOG_METHOD_INLINE);
            break;
        default:
            break;
    }
    switch (log->trace_mode) {
        case _PyJIT_TRACE_DUMP_SUMMARY:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_TRACE_SUMMARY);
            break;
        case _PyJIT_TRACE_DUMP_BASIC:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_TRACE_BASIC);
            break;
        case _PyJIT_TRACE_DUMP_FULL:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_TRACE_BASIC) |
                    _PyJIT_LOG_BIT(_PyJIT_LOG_TRACE_FULL);
            break;
        case _PyJIT_TRACE_DUMP_PASSES:
            mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_TRACE_PASSES);
            break;
        default:
            break;
    }
    if (regcfg_dump) {
        mask |= _PyJIT_LOG_BIT(_PyJIT_LOG_REGCFG);
    }
    return mask;
}

/* Parse an unsigned decimal integer in [lo, hi] from -X xname or envname:
 * 1 if set and valid (*value updated), 0 if unset, -1 if invalid (*from_xopt
 * indicates whether the invalid value came from -X). */
static int
read_uint64_option(const PyConfig *config, const wchar_t *xname,
                   const char *envname, uint64_t lo, uint64_t hi,
                   uint64_t *value, int *from_xopt)
{
    *from_xopt = 0;
    const wchar_t *opt = _Py_get_xoption(&config->xoptions, xname);
    if (opt != NULL) {
        *from_xopt = 1;
        const wchar_t *sep = wcschr(opt, L'=');
        char buf[32] = "";
        if (sep != NULL && wcslen(sep + 1) < sizeof(buf)) {
            copy_ascii_wide(sep + 1, buf, sizeof(buf));
        }
        if (sep == NULL || parse_uint64_range(buf, lo, hi, value) < 0) {
            return -1;
        }
        return 1;
    }
    return env_number(config, envname, lo, hi, value);
}

static PyStatus
init_tiering_knobs(const PyConfig *config, _PyJitConfig *cfg)
{
    int jit_mode = cfg->jit;
    cfg->jit_tier1_warmup = (jit_mode == _PyJIT_ON) ? _PyJIT_TIER1_WARMUP : 0;
    cfg->jit_tier2_promote = _PyJIT_TIER2_PROMOTE;
    cfg->jit_tier1_code_budget = (jit_mode == _PyJIT_ON)
                                 ? _PyJIT_TIER1_CODE_BUDGET : UINT64_MAX;
    cfg->jit_tier1_explicit = 0;

    uint64_t value = 0;
    int from_x = 0;
    int rc = read_uint64_option(config, L"jit_tier1_warmup",
                                "PYTHON_JIT_TIER1_WARMUP",
                                0, INT32_MAX, &value, &from_x);
    if (rc < 0) {
        return _PyStatus_ERR(from_x
            ? "-X jit_tier1_warmup: expected an integer in 0..2**31-1"
            : "PYTHON_JIT_TIER1_WARMUP: expected an integer in 0..2**31-1");
    }
    if (rc > 0 && jit_mode == _PyJIT_ON) {
        cfg->jit_tier1_warmup = (uint32_t)value;
        cfg->jit_tier1_explicit = 1;
    }

    rc = read_uint64_option(config, L"jit_tier2_promote",
                            "PYTHON_JIT_TIER2_PROMOTE",
                            1, INT32_MAX, &value, &from_x);
    if (rc < 0) {
        return _PyStatus_ERR(from_x
            ? "-X jit_tier2_promote: expected an integer in 1..2**31-1"
            : "PYTHON_JIT_TIER2_PROMOTE: expected an integer in 1..2**31-1");
    }
    if (rc > 0) {
        cfg->jit_tier2_promote = (uint32_t)value;
    }

    rc = read_uint64_option(config, L"jit_tier1_code_budget",
                            "PYTHON_JIT_TIER1_CODE_BUDGET",
                            0, UINT64_MAX, &value, &from_x);
    if (rc < 0) {
        return _PyStatus_ERR(from_x
            ? "-X jit_tier1_code_budget: expected an integer in 0..2**64-1"
            : "PYTHON_JIT_TIER1_CODE_BUDGET: expected an integer in 0..2**64-1");
    }
    if (rc > 0 && jit_mode == _PyJIT_ON) {
        cfg->jit_tier1_code_budget = (value == 0) ? UINT64_MAX : value;
    }
    return _PyStatus_OK();
}

static int
read_perf_map(const PyConfig *config)
{
    if (config->perf_profiling == 1) {
        return 1;
    }
    const wchar_t *opt = _Py_get_xoption(&config->xoptions, L"jit_perf_map");
    if (opt != NULL) {
        const wchar_t *sep = wcschr(opt, L'=');
        if (sep == NULL || wcscmp(sep + 1, L"0") != 0) {
            return 1;
        }
        return 0;
    }
    const char *env = _Py_GetEnv(config->use_environment, "PYTHON_JIT_PERF_MAP");
    if (env != NULL && env[0] != '\0' && strcmp(env, "0") != 0) {
        return 1;
    }
    return 0;
}

PyStatus
_PyJitConfig_Init(PyInterpreterState *interp)
{
    const PyConfig *config = &interp->config;
    _PyJitConfig *cfg = &interp->ceval.jit_config;
    memset(cfg, 0, sizeof(*cfg));
    cfg->log.sink = stderr;

    /* Per-interpreter mutable defaults */
    cfg->trace_passes = _PyTRACE_PASS_ALL;
    cfg->regcfg_keep_across_code = 0;
    cfg->regcfg_max_slots = IR_MAX_SLOTS;

    /* The process-global W^X code allocator (Python/jit/core/memory.c) flips
     * shared 4 KiB slabs and 2 MiB THP chunks between RX and RW assuming a
     * single GIL; keep JIT and trace disabled in non-main subinterpreters
     * immediately without re-reading or validating live os.environ. */
    if (!_Py_IsMainInterpreter(interp)) {
        cfg->jit = _PyJIT_OFF;
        cfg->jit_warmup_base = _PyJIT_WARMUP;
        cfg->jit_warmup_over = _PyJIT_WARMUP_OVER;
        cfg->jit_code_budget = UINT64_MAX;
        cfg->jit_tier1_warmup = 0;
        cfg->jit_tier2_promote = _PyJIT_TIER2_PROMOTE;
        cfg->jit_tier1_code_budget = UINT64_MAX;
        cfg->jit_max_deopts = _PyJIT_MAX_DEOPTS_ON;
        cfg->trace_mode = _PyTRACE_OFF;
        cfg->trace_code_budget = _PyTRACE_CODE_BUDGET;
#ifdef Py_DEBUG
        cfg->regcfg_verify = 1;
#endif
        return _PyStatus_OK();
    }

    /* -X jit / PYTHON_JIT */
    int jit_mode = _PyJIT_OFF;
    const wchar_t *jopt = _Py_get_xoption(&config->xoptions, L"jit");
    if (jopt != NULL) {
        const wchar_t *sep = wcschr(jopt, L'=');
        char value[16] = "";
        if (sep != NULL && wcslen(sep + 1) < sizeof(value)) {
            copy_ascii_wide(sep + 1, value, sizeof(value));
        }
        jit_mode = jit_mode_named(value);
        if (jit_mode < 0) {
            return _PyStatus_ERR("-X jit: expected off, on or always");
        }
    }
    else {
        const char *jenv = _Py_GetEnv(config->use_environment, "PYTHON_JIT");
        if (jenv != NULL) {
            jit_mode = jit_mode_named(jenv);
            if (jit_mode < 0) {
                return _PyStatus_ERR("PYTHON_JIT: expected off, on, always, 0 or 1");
            }
        }
    }
    if (jit_mode != _PyJIT_OFF && !_PyJit_IsAvailable()) {
        jit_mode = _PyJIT_OFF;
    }
    cfg->jit = jit_mode;
    cfg->jit_warmup_base = (jit_mode == _PyJIT_ALWAYS) ? 1 : _PyJIT_WARMUP;
    cfg->jit_warmup_over = _PyJIT_WARMUP_OVER;
    cfg->jit_code_budget = (jit_mode == _PyJIT_ON) ? _PyJIT_CODE_BUDGET : UINT64_MAX;
    cfg->jit_max_deopts = (jit_mode == _PyJIT_ALWAYS)
                          ? _PyJIT_MAX_COMPILES : _PyJIT_MAX_DEOPTS_ON;

    /* Measurement knobs: PYTHON_JIT_WARMUP, PYTHON_JIT_WARMUP_OVER,
     * PYTHON_JIT_CODE_BUDGET */
    uint64_t value = 0;
    int rc = env_number(config, "PYTHON_JIT_WARMUP", 1, UINT32_MAX, &value);
    if (rc < 0) {
        return _PyStatus_ERR("PYTHON_JIT_WARMUP: expected an integer in 1..2**32-1");
    }
    if (rc > 0 && jit_mode == _PyJIT_ON) {
        cfg->jit_warmup_base = (uint32_t)value;
    }

    rc = env_number(config, "PYTHON_JIT_WARMUP_OVER", 1, UINT32_MAX, &value);
    if (rc < 0) {
        return _PyStatus_ERR("PYTHON_JIT_WARMUP_OVER: expected an integer in 1..2**32-1");
    }
    if (rc > 0) {
        cfg->jit_warmup_over = (uint32_t)value;
    }

    const wchar_t *bopt = _Py_get_xoption(&config->xoptions, L"jit_code_budget");
    if (bopt != NULL) {
        const wchar_t *sep = wcschr(bopt, L'=');
        char bval[32] = "";
        if (sep != NULL && wcslen(sep + 1) < sizeof(bval)) {
            copy_ascii_wide(sep + 1, bval, sizeof(bval));
        }
        if (sep == NULL || parse_uint64_range(bval, 0, UINT64_MAX, &value) < 0) {
            return _PyStatus_ERR("-X jit_code_budget: expected an integer in 0..2**64-1");
        }
        if (jit_mode == _PyJIT_ON) {
            cfg->jit_code_budget = (value == 0) ? UINT64_MAX : value;
        }
    }
    else {
        rc = env_number(config, "PYTHON_JIT_CODE_BUDGET", 0, UINT64_MAX, &value);
        if (rc < 0) {
            return _PyStatus_ERR("PYTHON_JIT_CODE_BUDGET: expected an integer in 0..2**64-1");
        }
        if (rc > 0 && jit_mode == _PyJIT_ON) {
            cfg->jit_code_budget = (value == 0) ? UINT64_MAX : value;
        }
    }

    PyStatus tier_status = init_tiering_knobs(config, cfg);
    if (PyStatus_Exception(tier_status)) {
        return tier_status;
    }

    /* -X trace / PYTHON_TRACE (default ON; _PyTrace_InitInterpreter clamps to
     * OFF when jit == _PyJIT_OFF) */
    int trace_mode = _PyTRACE_ON;
    const wchar_t *topt = _Py_get_xoption(&config->xoptions, L"trace");
    if (topt != NULL) {
        const wchar_t *sep = wcschr(topt, L'=');
        char tval[16] = "";
        if (sep != NULL && wcslen(sep + 1) < sizeof(tval)) {
            copy_ascii_wide(sep + 1, tval, sizeof(tval));
        }
        trace_mode = trace_mode_named(tval);
        if (trace_mode < 0) {
            return _PyStatus_ERR("-X trace: expected off, on, always, exits or deopt");
        }
    }
    else {
        const char *tenv = _Py_GetEnv(config->use_environment, "PYTHON_TRACE");
        if (tenv != NULL) {
            trace_mode = trace_mode_named(tenv);
            if (trace_mode < 0) {
                return _PyStatus_ERR("PYTHON_TRACE: expected off, on, always, exits or deopt");
            }
        }
    }
    cfg->trace_mode = (uint8_t)trace_mode;

    /* PYTHON_TRACE_CODE_BUDGET (validated) */
    cfg->trace_code_budget = _PyTRACE_CODE_BUDGET;
    cfg->trace_code_budget_explicit = 0;
    rc = env_number(config, "PYTHON_TRACE_CODE_BUDGET", 0, SIZE_MAX, &value);
    if (rc < 0) {
        return _PyStatus_ERR("PYTHON_TRACE_CODE_BUDGET: expected a non-negative integer");
    }
    if (rc > 0) {
        cfg->trace_code_budget = (size_t)value;
        cfg->trace_code_budget_explicit = 1;
    }

    /* -X trace_log / PYTHON_TRACE_LOG */
    read_string_option(config, L"trace_log", "PYTHON_TRACE_LOG", 1,
                       cfg->trace_log_dir, sizeof(cfg->trace_log_dir));

    /* -X jit_perf_map / PYTHON_JIT_PERF_MAP / -X perf */
    cfg->perf_map = (uint8_t)read_perf_map(config);

    /* -X method_dump / PYTHON_METHOD_DUMP + filter */
    int mlevel = _PyJIT_METHOD_DUMP_NONE;
    const wchar_t *mopt = _Py_get_xoption(&config->xoptions, L"method_dump");
    if (mopt != NULL) {
        const wchar_t *sep = wcschr(mopt, L'=');
        char val[16] = "";
        if (sep == NULL) {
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
            return _PyStatus_ERR(
                "-X method_dump: expected summary, cfg, ir, inline, all or off");
        }
    }
    else {
        const char *menv = _Py_GetEnv(config->use_environment, "PYTHON_METHOD_DUMP");
        if (menv != NULL) {
            mlevel = method_dump_level_named(menv);
            if (mlevel < 0) {
                return _PyStatus_ERR(
                    "PYTHON_METHOD_DUMP: expected summary, cfg, ir, inline, all or off");
            }
        }
    }
    cfg->log.method_level = (uint8_t)mlevel;
    read_string_option(config, L"method_filter", "PYTHON_METHOD_FILTER", 0,
                       cfg->log.method_filter, sizeof(cfg->log.method_filter));

    /* -X trace_dump / PYTHON_TRACE_DUMP + filter (validated!) */
    int tdmode = _PyJIT_TRACE_DUMP_NONE;
    const wchar_t *tdopt = _Py_get_xoption(&config->xoptions, L"trace_dump");
    if (tdopt != NULL) {
        const wchar_t *sep = wcschr(tdopt, L'=');
        if (sep == NULL) {
            tdmode = _PyJIT_TRACE_DUMP_BASIC;
        }
        else {
            char val[16] = "";
            if (wcslen(sep + 1) < sizeof(val)) {
                copy_ascii_wide(sep + 1, val, sizeof(val));
            }
            else {
                strcpy(val, "?");
            }
            tdmode = trace_dump_mode_named(val);
            if (tdmode < 0) {
                return _PyStatus_ERR(
                    "-X trace_dump: expected summary, basic, full, passes or off");
            }
        }
    }
    else {
        const char *tdenv = _Py_GetEnv(config->use_environment, "PYTHON_TRACE_DUMP");
        if (tdenv != NULL) {
            tdmode = trace_dump_mode_named(tdenv);
            if (tdmode < 0) {
                return _PyStatus_ERR(
                    "PYTHON_TRACE_DUMP: expected summary, basic, full, passes or off");
            }
        }
    }
    cfg->log.trace_mode = (uint8_t)tdmode;
    read_string_option(config, L"trace_filter", "PYTHON_TRACE_FILTER", 0,
                       cfg->log.trace_filter, sizeof(cfg->log.trace_filter));

    /* PYTHONREGCFGDUMP & PYTHONREGCFGVERIFY (honoring config->use_environment) */
    const char *rdump = _Py_GetEnv(config->use_environment, "PYTHONREGCFGDUMP");
    cfg->regcfg_dump = (rdump != NULL && rdump[0] != '\0' && strcmp(rdump, "0") != 0)
                       ? 1 : 0;
#ifdef Py_DEBUG
    cfg->regcfg_verify = 1;
#else
    cfg->regcfg_verify = (_Py_GetEnv(config->use_environment, "PYTHONREGCFGVERIFY") != NULL)
                         ? 1 : 0;
#endif

    cfg->log.enabled_mask = _PyJitConfig_ComputeLogMask(&cfg->log, cfg->regcfg_dump);
    return _PyStatus_OK();
}
