/*
 * Private concrete layout of _PyJitFacts and _PyJitFactRoot shared
 * exclusively by the value-fact analysis owner (Python/jit/ir/facts.c).
 *
 * All other translation units treat _PyJitFacts as an opaque type through
 * ir/api/jit_facts.h and allocate or query instances via _PyJitFacts_New(),
 * _PyJitFacts_BuildNew(), _PyJitFacts_Has(), _PyJitFacts_MaskAt(), and the
 * remaining public query helpers.
 */

#ifndef Py_JIT_IR_FACTS_IMPL_H
#define Py_JIT_IR_FACTS_IMPL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef PYJIT_ALLOW_FACTS_IMPL
#  error "ir/facts_impl.h is private to Python/jit/ir/facts.c"
#endif

#include "jit_facts.h"

/* What is known of one root, and where each fact starts */
typedef struct _PyJitFactRoot {
    _PyJitFactSet facts;
    uint8_t truth;                          // a Bool: 0 unknown, 1 false, 2 true
    uint32_t at[_PyJIT_FACT_COUNT];         // the instruction that establishes fact f
    uint32_t truth_at;
    uint32_t type_version;                  // Type.version guarded equal to nonzero imm
    uint32_t type_version_at;
    const void *type;                       // EXACT: the type object
} _PyJitFactRoot;

struct _PyJitFacts {
    const _PyJitIR *ir;
    uint32_t n, cap;                        // the instructions added, the capacity
    _PyJitRef *root;                        // each value's root
    _PyJitFactRoot *of;                     // by root
    uint32_t loop;                          // trace.Loop, or UINT32_MAX
    uint8_t or_guard_n;                     // leaves of most recent guarded Bool arith.Or (<= 8)
    _PyJitRef or_guard[8];
};

struct _PyJitFactsScratch {
    _PyJitZone *zone;
    _PyJitFacts facts;
    uint8_t in_use;
};

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_FACTS_IMPL_H */
