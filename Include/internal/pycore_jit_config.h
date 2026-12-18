/*
 * Owns per-interpreter configuration structs and option definitions for all JIT tiers.
 * Layer 2 — centralizes -X and environment settings consumed by Method, Trace, and RegCFG.
 * Invariant — _PyJitConfig_Init parses and validates all options once per interpreter startup.
 * Excludes option parsing logic, which lives in Python/jit/core/config.c.
 */

/* Single-owner per-interpreter configuration for the Method JIT, Trace JIT,
 * Register CFG compiler, and diagnostic logger (Python/jit/core/config.c).
 *
 * All PyJIT/Trace/RegCFG -X options and PYTHON_* environment variables are
 * parsed and validated once during interpreter initialization in
 * _PyJitConfig_Init().  No other compiler, trace, regcfg, or runtime module
 * should call getenv(), _Py_GetEnv(), or _Py_get_xoption(). */

#ifndef Py_INTERNAL_JIT_CONFIG_H
#define Py_INTERNAL_JIT_CONFIG_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#if !defined(_PY_JIT_SUPPORTED) && (defined(__linux__) || defined(__APPLE__)) && \
    (defined(__x86_64__) || defined(__aarch64__)) && !defined(Py_GIL_DISABLED)
#  define _PY_JIT_SUPPORTED 1
#endif

/* The jit modes (-X jit, PYTHON_JIT) */
enum {
    _PyJIT_OFF,
    _PyJIT_ON,          // compile a code object after warm-up
    _PyJIT_ALWAYS,      // compile a code object at its first warm-up event
};

/* The trace modes (-X trace, PYTHON_TRACE) */
typedef enum {
    _PyTRACE_OFF,
    _PyTRACE_ON,
    _PyTRACE_ALWAYS,        // every threshold is 1
    _PyTRACE_EXITS,
    _PyTRACE_DEOPT,
} _PyTraceMode;

#define _PyTrace_IsStress(mode) ((mode) >= _PyTRACE_EXITS)

/* Global trace machine-code byte budget default (Python/jit/core/config.c) */
#define _PyTRACE_CODE_BUDGET         (2 * 1024 * 1024)

/* Diagnostic channels (bit positions in _PyJitLogConfig.enabled_mask) */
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
    _PyJIT_LOG_REGCFG         = 9,
} _PyJitLogChannel;

#define _PyJIT_LOG_BIT(ch) (1u << (unsigned)(ch))

/* Method dump levels stored in _PyJitLogConfig.method_level */
enum {
    _PyJIT_METHOD_DUMP_NONE    = 0,
    _PyJIT_METHOD_DUMP_SUMMARY = 1,
    _PyJIT_METHOD_DUMP_CFG     = 2,
    _PyJIT_METHOD_DUMP_IR      = 3,
    _PyJIT_METHOD_DUMP_INLINE  = 4,
    _PyJIT_METHOD_DUMP_ALL     = 5,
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
#define _PyJIT_LOG_PATH_MAX   1024

/* Optional dynamically grown in-memory log buffer (for testing / capture). */
typedef struct _PyJitLogBuf {
    char *data;
    size_t len;
    size_t cap;
} _PyJitLogBuf;

typedef struct _PyJitLogConfig {
    uint32_t enabled_mask;
    uint8_t method_level;
    uint8_t trace_mode;
    char method_filter[_PyJIT_LOG_FILTER_MAX];
    char trace_filter[_PyJIT_LOG_FILTER_MAX];
    FILE *sink;
    _PyJitLogBuf *mem_buf;
} _PyJitLogConfig;

/* Per-interpreter configuration owned by interp->ceval.jit_config. */
typedef struct _PyJitConfig {
    /* Method JIT (-X jit, PYTHON_JIT, PYTHON_JIT_WARMUP*, PYTHON_JIT_CODE_BUDGET,
     * PYTHON_JIT_TIER1_*, PYTHON_JIT_TIER2_*) */
    int jit;
    uint32_t jit_warmup_base;
    uint32_t jit_warmup_over;
    uint64_t jit_code_budget;
    uint32_t jit_tier1_warmup;
    uint32_t jit_tier2_promote;
    uint64_t jit_tier1_code_budget;
    uint8_t jit_tier1_explicit;
    uint32_t jit_max_deopts;

    /* Trace JIT (-X trace, PYTHON_TRACE, PYTHON_TRACE_CODE_BUDGET,
     * -X trace_log / PYTHON_TRACE_LOG, -X jit_perf_map / PYTHON_JIT_PERF_MAP) */
    uint8_t trace_mode;                 // requested _PyTraceMode (before jit==off clamp)
    uint8_t trace_code_budget_explicit; // 1 if PYTHON_TRACE_CODE_BUDGET was set
    uint8_t perf_map;                   // 1 if perf map output is enabled
    uint8_t regcfg_dump;                // PYTHONREGCFGDUMP
    uint8_t regcfg_verify;              // PYTHONREGCFGVERIFY (always 1 in Py_DEBUG)
    uint8_t cpu_has_sse41;              // cached SSE4.1 CPUID support (for roundsd)
    size_t trace_code_budget;
    char trace_log_dir[_PyJIT_LOG_PATH_MAX];

    /* Per-interpreter mutable compiler/optimizer knobs (also test hooks) */
    unsigned trace_passes;              // _PyTraceOpt_Passes() bitmask
    int regcfg_keep_across_code;        // _PyRegPass_SetKeepAcrossCode()
    int regcfg_max_slots;               // register allocator slot limit

    /* Diagnostic logging state */
    _PyJitLogConfig log;
} _PyJitConfig;

/* Parse and validate all PyJIT/Trace/RegCFG -X options and environment
 * variables once into interp->ceval.jit_config. */
extern PyStatus _PyJitConfig_Init(PyInterpreterState *interp);

/* Compute the precomputed channel bitmask from log levels and regcfg_dump. */
extern uint32_t _PyJitConfig_ComputeLogMask(const _PyJitLogConfig *log,
                                            int regcfg_dump);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_CONFIG_H */
