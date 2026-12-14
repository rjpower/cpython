#ifndef Py_INTERNAL_FREELIST_DEFS_H
#define Py_INTERNAL_FREELIST_DEFS_H

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

/* Single-source X-macro registry for uncounted GC freelists.
 *
 * Each entry X(name, maxfreelist) generates:
 *   - Py_<name>_MAXFREELIST in Include/internal/pycore_freelist_state.h
 *   - struct _Py_freelist <name> in struct _Py_freelists
 *   - clear_freelist(&freelists-><name>, is_finalization,
 *                    free_object_uncounted_gc) in Objects/object.c
 */
#define PY_UNCOUNTED_GC_FREELIST_LIST(X) \
    X(lists, 80)                         \
    X(embedded_lists, 80)                \
    X(dicts, 80)                         \
    X(sets, 80)                          \
    X(base_exceptions, 32)               \
    X(attr_errors, 32)                   \
    X(stop_iterations, 16)               \
    X(generators_small, 64)              \
    X(generators_med, 32)

#endif /* !Py_INTERNAL_FREELIST_DEFS_H */
