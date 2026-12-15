#ifndef Py_INTERNAL_COLLECTIONS_H
#define Py_INTERNAL_COLLECTIONS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdint.h>

/* Genuine per-interpreter collections.deque metadata exported from
 * Modules/_collectionsmodule.c for the Method JIT fast paths (append,
 * popleft, pop, and truthiness).  Guards on the never-reused heap-type
 * tp_version_tag rather than a raw PyTypeObject * so compiled code cannot
 * dangle if the _collections module is unloaded, and exports exact struct
 * offsets directly from _collectionsmodule.c. */
typedef struct _PyCollectionsDequeAppendInfo {
    uint32_t deque_type_version;
    PyCFunction append_meth;
    const PyMethodDef *append_ml;
    uintptr_t append_descr_word;
    uintptr_t popleft_descr_word;
    uintptr_t pop_descr_word;
    int (*reserve_right)(PyObject *);
    int32_t blocklen;
    int32_t off_rightblock;
    int32_t off_rightindex;
    int32_t off_maxlen;
    int32_t off_state;
    int32_t off_block_data;
} _PyCollectionsDequeAppendInfo;

/* Populate *out for the genuine _collections module in `interp` (verifying
 * PyModule_GetDef() == &_collectionsmodule and reading state->deque_type
 * directly from module state rather than trusting sys.modules["_collections"]
 * attributes).  Returns 1 on success, 0 if _collections is not loaded or not
 * eligible. */
extern int _PyCollections_GetDequeAppendInfo(
    PyInterpreterState *interp,
    _PyCollectionsDequeAppendInfo *out);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_COLLECTIONS_H */
