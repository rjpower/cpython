/*
 * Shared pass-descriptor metadata (_PyJitPassMeta), enable-flag constants,
 * and enablement predicates embedded as the first struct member by RegCFG,
 * Method JIT, and Trace JIT pass tables.
 *
 * Required passes (_PyJIT_PASS_F_REQUIRED) and passes with bit == 0 always
 * run even when the tier pass mask is zero; each tier keeps its own typed
 * pass callback signature, analysis bitmasks, and driver loop.
 */

#ifndef Py_JIT_CORE_API_PIPELINE_H
#define Py_JIT_CORE_API_PIPELINE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdint.h>

enum {
    _PyJIT_PASS_F_REQUIRED     = 1u << 0, /* runs even in fast-lower / mask==0 */
    _PyJIT_PASS_F_RULES        = 1u << 1, /* emit-time rule group (not a walk) */
    _PyJIT_PASS_F_MODIFIES_CFG = 1u << 2, /* triggers post-pass verify/dump */
    _PyJIT_PASS_F_COST_NLOGN   = 1u << 3, /* else linear (for scaling tests) */
};

typedef struct {
    const char *name;       /* canonical snake_case id, e.g. "copy_prop", "pea" */
    uint32_t    bit;        /* optional enable bitmask; 0 if REQUIRED */
    uint16_t    flags;      /* _PyJIT_PASS_F_* */
    uint16_t    requires;   /* tier-defined analysis bitmask */
    uint16_t    preserves;  /* tier-defined analyses kept valid on edit */
} _PyJitPassMeta;

static inline int
_PyJitPassMeta_IsRequired(const _PyJitPassMeta *m)
{
    return (m->flags & _PyJIT_PASS_F_REQUIRED) != 0;
}

static inline int
_PyJitPassMeta_IsRules(const _PyJitPassMeta *m)
{
    return (m->flags & _PyJIT_PASS_F_RULES) != 0;
}

static inline int
_PyJitPassMeta_IsNLogN(const _PyJitPassMeta *m)
{
    return (m->flags & _PyJIT_PASS_F_COST_NLOGN) != 0;
}

static inline int
_PyJitPassMeta_Enabled(const _PyJitPassMeta *m, uint32_t mask)
{
    return _PyJitPassMeta_IsRequired(m) || m->bit == 0 || (mask & m->bit) != 0;
}

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_PIPELINE_H */
