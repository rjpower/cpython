/*
 * Shared pass-descriptor metadata (_PyJitPassMeta), enable-flag constants,
 * change bitmasks (JitChange), analysis cache state (JitAnalysisState),
 * debug preservation honesty checks, and pass-registry/ordering validation
 * embedded by RegCFG, Method JIT, and Trace JIT pass drivers.
 *
 * Required passes (_PyJIT_PASS_F_REQUIRED) and passes with bit == 0 always
 * run even when the tier pass mask is zero; each tier keeps its own typed
 * pass callback signature, analysis bitmasks, and driver loop.
 *
 * _PyJitPassMeta distinguishes mandatory driver-built analyses (`requires`)
 * from opportunistic analyses consumed only when already valid
 * (`optional_requires`) and monotonic pipeline `stage` ordinals.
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
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    _PyJIT_PASS_F_REQUIRED     = 1u << 0, /* runs even in fast-lower / mask==0 */
    _PyJIT_PASS_F_RULES        = 1u << 1, /* emit-time rule group (not a walk) */
    _PyJIT_PASS_F_MODIFIES_CFG = 1u << 2, /* triggers post-pass verify/dump */
    _PyJIT_PASS_F_COST_NLOGN   = 1u << 3, /* else linear (for scaling tests) */
};

typedef struct {
    const char *name;              /* canonical snake_case id, e.g. "copy_prop", "pea" */
    uint32_t    bit;               /* optional enable bitmask; 0 if REQUIRED */
    uint16_t    flags;             /* _PyJIT_PASS_F_* */
    uint16_t    requires;          /* tier-defined analyses required before run */
    uint16_t    preserves;         /* tier-defined analyses kept valid on edit */
    uint16_t    optional_requires; /* tier-defined analyses consumed if already valid */
    uint8_t     stage;             /* monotonic tier-defined pipeline stage ordinal */
} _PyJitPassMeta;

static_assert(sizeof(_PyJitPassMeta) <= 24,
              "_PyJitPassMeta must remain compact (<= 24 bytes)");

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

static inline uint16_t
_PyJitPassMeta_AllConsumed(const _PyJitPassMeta *m)
{
    return (uint16_t)(m->requires | m->optional_requires);
}

/* ---- Thin shared pass contract (changes, analysis state, debug checks) ---- */

/* Categories of IR/CFG state mutated by a pass invocation. */
typedef enum {
    JIT_CHANGE_NONE      = 0,
    JIT_CHANGE_INSNS     = 1u << 0, /* instructions edited or rewritten */
    JIT_CHANGE_CFG       = 1u << 1, /* blocks, edges, or terminators changed */
    JIT_CHANGE_SNAPSHOTS = 1u << 2, /* guard snapshots or homes changed */
    JIT_CHANGE_OWNERSHIP = 1u << 3, /* RC ops or ownership annotations changed */
    JIT_CHANGE_ERROR     = 1u << 15, /* commit failed (OOM or boundary error) */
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

/* ---- Pass-registry and pipeline-ordering validation ---- */

typedef enum {
    _PyJIT_ORDER_BEFORE_IF_BOTH = 0, /* if both enabled, idx(before) < idx(after) */
    _PyJIT_ORDER_MUST_BE_FIRST  = 1, /* `before` enabled and at index 0 */
    _PyJIT_ORDER_MUST_BE_LAST   = 2, /* `before` enabled and at index count - 1 */
    _PyJIT_ORDER_REQUIRES_PASS  = 3, /* if `after` enabled, `before` enabled before it */
} _PyJitPassOrderKind;

typedef struct {
    const char *before;
    const char *after;   /* NULL for MUST_BE_FIRST / MUST_BE_LAST */
    uint8_t     kind;    /* _PyJitPassOrderKind */
} _PyJitPassOrderRule;

typedef struct {
    const void *table;                   /* array whose element starts with _PyJitPassMeta */
    size_t      count;                   /* number of rows in table */
    size_t      stride;                  /* sizeof(element) >= sizeof(_PyJitPassMeta) */
    uint32_t    valid_bits;              /* union of all valid optional enable bits */
    uint32_t    shared_bits;             /* enable bits legitimately shared by >1 row */
    uint16_t    known_analyses;          /* all valid tier analysis bits */
    uint16_t    buildable_analyses;      /* analyses constructible on demand by driver */
    uint16_t    cfg_invalidated_analyses;/* analyses that MODIFIES_CFG cannot preserve */
    uint8_t     max_stage;               /* maximum valid stage ordinal (0 = unchecked) */
    const _PyJitPassOrderRule *rules;
    size_t      nrules;
} _PyJitPassRegistrySpec;

static inline const _PyJitPassMeta *
_PyJitPassRegistry_At(const _PyJitPassRegistrySpec *spec, size_t idx)
{
    return (const _PyJitPassMeta *)((const char *)spec->table + idx * spec->stride);
}

static inline int
_PyJitPassRegistry_Find(const _PyJitPassRegistrySpec *spec, const char *name)
{
    if (name == NULL) {
        return -1;
    }
    for (size_t i = 0; i < spec->count; i++) {
        const _PyJitPassMeta *m = _PyJitPassRegistry_At(spec, i);
        if (m->name != NULL && strcmp(m->name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* Validate per-row static contracts (names, bits, analyses, stages) and
 * mask-forbidden required analyses. Returns 0 on success or <0 on violation. */
static inline int
_PyJitPassRegistry_ValidateRows(const _PyJitPassRegistrySpec *spec,
                                uint32_t mask,
                                uint16_t forbidden_requires)
{
    uint32_t seen_bits = 0;
    uint8_t prev_stage = 0;
    for (size_t i = 0; i < spec->count; i++) {
        const _PyJitPassMeta *m = _PyJitPassRegistry_At(spec, i);
        if (m->name == NULL || m->name[0] == '\0') {
            return -2;
        }
        for (size_t j = 0; j < i; j++) {
            if (strcmp(_PyJitPassRegistry_At(spec, j)->name, m->name) == 0) {
                return -3;
            }
        }
        if (_PyJitPassMeta_IsRequired(m)) {
            if (m->bit != 0) {
                return -4;
            }
        }
        else {
            if (m->bit == 0 || (m->bit & ~spec->valid_bits) != 0 ||
                (m->bit & (m->bit - 1u)) != 0)
            {
                return -5;
            }
            if ((seen_bits & m->bit) != 0 && (spec->shared_bits & m->bit) == 0) {
                return -6;
            }
            seen_bits |= m->bit;
        }
        if ((m->requires & ~spec->known_analyses) != 0 ||
            (m->preserves & ~spec->known_analyses) != 0 ||
            (m->optional_requires & ~spec->known_analyses) != 0)
        {
            return -7;
        }
        if ((m->requires & m->optional_requires) != 0) {
            return -8;
        }
        if ((m->requires & ~spec->buildable_analyses) != 0) {
            return -9;
        }
        if ((m->flags & _PyJIT_PASS_F_MODIFIES_CFG) != 0 &&
            (m->preserves & spec->cfg_invalidated_analyses) != 0)
        {
            return -10;
        }
        if (i > 0 && m->stage < prev_stage) {
            return -11;
        }
        if (spec->max_stage > 0 && m->stage > spec->max_stage) {
            return -12;
        }
        prev_stage = m->stage;
        if (_PyJitPassMeta_Enabled(m, mask) &&
            (m->requires & forbidden_requires) != 0)
        {
            return -13;
        }
    }
    return 0;
}

/* Validate mandatory and conditional ordering rules for `mask`. */
static inline int
_PyJitPassRegistry_ValidateOrder(const _PyJitPassRegistrySpec *spec,
                                 uint32_t mask)
{
    for (size_t r = 0; r < spec->nrules; r++) {
        const _PyJitPassOrderRule *rule = &spec->rules[r];
        int ib = _PyJitPassRegistry_Find(spec, rule->before);
        if (ib < 0) {
            return -14;
        }
        int en_b = _PyJitPassMeta_Enabled(_PyJitPassRegistry_At(spec, (size_t)ib), mask);
        if (rule->kind == _PyJIT_ORDER_MUST_BE_FIRST) {
            if (ib != 0 || !en_b) {
                return -15;
            }
            continue;
        }
        if (rule->kind == _PyJIT_ORDER_MUST_BE_LAST) {
            if ((size_t)ib != spec->count - 1u || !en_b) {
                return -16;
            }
            continue;
        }
        int ia = _PyJitPassRegistry_Find(spec, rule->after);
        if (ia < 0) {
            return -17;
        }
        int en_a = _PyJitPassMeta_Enabled(_PyJitPassRegistry_At(spec, (size_t)ia), mask);
        if (rule->kind == _PyJIT_ORDER_BEFORE_IF_BOTH) {
            if (en_b && en_a && ib >= ia) {
                return -18;
            }
        }
        else if (rule->kind == _PyJIT_ORDER_REQUIRES_PASS) {
            if (en_a && (!en_b || ib >= ia)) {
                return -20;
            }
        }
        else {
            return -21;
        }
    }
    return 0;
}

/* Validate a tier pass registry and an enabled pass mask against structural,
 * analysis, stage-progression, and conditional-ordering invariants.
 * Returns 0 on success or a negative error code on contract violation. */
static inline int
_PyJitPassRegistry_ValidateMask(const _PyJitPassRegistrySpec *spec,
                                uint32_t mask,
                                uint16_t forbidden_requires)
{
    if (spec == NULL || spec->table == NULL || spec->count == 0 ||
        spec->stride < sizeof(_PyJitPassMeta))
    {
        return -1;
    }
    int rc = _PyJitPassRegistry_ValidateRows(spec, mask, forbidden_requires);
    if (rc != 0) {
        return rc;
    }
    return _PyJitPassRegistry_ValidateOrder(spec, mask);
}

#if !defined(NDEBUG) || defined(Py_DEBUG)
static inline void
_PyJitPassRegistry_AssertValid(const _PyJitPassRegistrySpec *spec,
                               uint32_t mask,
                               uint16_t forbidden_requires)
{
    int rc = _PyJitPassRegistry_ValidateMask(spec, mask, forbidden_requires);
    assert(rc == 0);
    (void)rc;
}
#else
static inline void
_PyJitPassRegistry_AssertValid(const _PyJitPassRegistrySpec *spec,
                               uint32_t mask,
                               uint16_t forbidden_requires)
{
    (void)spec;
    (void)mask;
    (void)forbidden_requires;
}
#endif

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_PIPELINE_H */
