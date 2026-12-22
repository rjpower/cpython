/*
 * Shared pass-descriptor metadata (_PyJitPassMeta), enable-flag constants,
 * change bitmasks (JitChange), analysis cache state (JitAnalysisState), and
 * debug preservation honesty checks embedded by RegCFG, Method JIT, and
 * Trace JIT pass drivers.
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

#include <assert.h>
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

/* ---- Thin shared pass contract (changes, analysis state, debug checks) ---- */

/* Categories of IR/CFG state mutated by a pass invocation. */
typedef enum {
    JIT_CHANGE_NONE      = 0,
    JIT_CHANGE_INSNS     = 1u << 0, /* instructions edited or rewritten */
    JIT_CHANGE_CFG       = 1u << 1, /* blocks, edges, or terminators changed */
    JIT_CHANGE_SNAPSHOTS = 1u << 2, /* guard snapshots or homes changed */
    JIT_CHANGE_OWNERSHIP = 1u << 3, /* RC ops or ownership annotations changed */
} JitChange;

/* Tier-neutral analysis validity and monotonic edit-epoch tracker. */
typedef struct {
    uint16_t valid;      /* tier-defined bitmask of currently valid analyses */
    uint16_t requested;  /* tier-defined bitmask of analyses demanded */
    uint32_t epoch;      /* monotonic counter incremented on non-NONE change */
} JitAnalysisState;

static inline void
_PyJitAnalysis_Init(JitAnalysisState *st)
{
    st->valid = 0;
    st->requested = 0;
    st->epoch = 0;
}

static inline void
_PyJitAnalysis_MarkValid(JitAnalysisState *st, uint16_t mask)
{
    st->valid |= mask;
    st->requested |= mask;
}

static inline void
_PyJitAnalysis_ApplyChange(JitAnalysisState *st, const _PyJitPassMeta *meta,
                           unsigned changes)
{
    if (changes == JIT_CHANGE_NONE) {
        return;
    }
    st->epoch++;
    st->valid &= meta->preserves;
}

/* Debug honesty check verifying that a pass's reported change mask matches its
 * _PyJitPassMeta flags and that any analysis it claims to preserve remains
 * valid in `still_valid`. Compiles to a no-op in release builds. */
#ifndef NDEBUG
static inline void
_PyJitPass_CheckPreservation(const _PyJitPassMeta *meta,
                             unsigned changes,
                             uint16_t valid_before,
                             uint16_t still_valid)
{
    assert(meta != NULL);
    if ((changes & JIT_CHANGE_CFG) != 0) {
        assert((meta->flags & _PyJIT_PASS_F_MODIFIES_CFG) != 0);
    }
    if (changes != JIT_CHANGE_NONE) {
        uint16_t claimed = (uint16_t)(valid_before & meta->preserves);
        assert((claimed & ~still_valid) == 0);
    }
}
#else
static inline void
_PyJitPass_CheckPreservation(const _PyJitPassMeta *meta,
                             unsigned changes,
                             uint16_t valid_before,
                             uint16_t still_valid)
{
    (void)meta;
    (void)changes;
    (void)valid_before;
    (void)still_valid;
}
#endif

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_PIPELINE_H */
