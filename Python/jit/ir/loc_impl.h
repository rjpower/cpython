/*
 * Private concrete layout of JitLocTable owned exclusively by
 * Python/jit/ir/loc.c.
 *
 * Non-owner translation units see JitLocTable as an incomplete opaque type
 * through ir/api/jit_loc.h and access entries, counts, borrowed code
 * pointers, and error state through _PyJitLocTable_* accessors.
 */

#ifndef Py_JIT_IR_LOC_IMPL_H
#define Py_JIT_IR_LOC_IMPL_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef PYJIT_ALLOW_LOC_IMPL
#  error "ir/loc_impl.h is private to Python/jit/ir/loc.c"
#endif

#include "jit_loc.h"

struct JitLocTable {
    _PyJitZone  *zone;
    JitLocEntry *entries;     /* zone-allocated; entries[0] is JIT_LOC_NONE */
    uint32_t     n, cap;
    void       **codes;       /* borrowed PyCodeObject *, [0] = root */
    uint32_t     ncodes, codes_cap;
    uint8_t      macros;      /* record tpl/macro granularity only when dump or annotate is on */
    uint8_t      error;       /* sticky allocation-failure flag */
};

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_IR_LOC_IMPL_H */
