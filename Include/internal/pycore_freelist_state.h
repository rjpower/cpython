#ifndef Py_INTERNAL_FREELIST_STATE_H
#define Py_INTERNAL_FREELIST_STATE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#  define PyTuple_MAXSAVESIZE 20     // Largest tuple to save on freelist
#  define Py_tuple_MAXFREELIST 2000  // Maximum number of tuples of each size to save
#  define Py_lists_MAXFREELIST 80
#  define Py_embedded_lists_MAXFREELIST 80
#  define Py_list_iters_MAXFREELIST 10
#  define Py_tuple_iters_MAXFREELIST 10
#  define Py_dicts_MAXFREELIST 80
#  define Py_dictkeys_MAXFREELIST 80
#  define Py_sets_MAXFREELIST 80
#  define Py_settables_MAXFREELIST 64
#  define Py_floats_MAXFREELIST 100
#  define Py_complexes_MAXFREELIST 100
#  define Py_ints_MAXFREELIST 100
#  define Py_slices_MAXFREELIST 1
#  define Py_ranges_MAXFREELIST 6
#  define Py_range_iters_MAXFREELIST 6
#  define Py_contexts_MAXFREELIST 255
#  define Py_async_gens_MAXFREELIST 80
#  define Py_async_gen_asends_MAXFREELIST 80
#  define Py_futureiters_MAXFREELIST 255
#  define Py_object_stack_chunks_MAXFREELIST 4
#  define Py_unicode_writers_MAXFREELIST 1
#  define Py_bytes_writers_MAXFREELIST 1
#  define Py_pycfunctionobject_MAXFREELIST 64
#  define Py_pycmethodobject_MAXFREELIST 16
#  define Py_pymethodobjects_MAXFREELIST 64
#  define Py_inline_instances_MAXFREELIST 64
#  define _PY_INLINE_INST_NUM_BUCKETS 3
#  define Py_ascii_short_MAXFREELIST 64
#  define Py_functions_MAXFREELIST 64
#  define Py_generators_MAXFREELIST 64
#  define Py_generators_MAXSLOTS 31
#  define Py_base_exceptions_MAXFREELIST 32
#  define Py_attr_errors_MAXFREELIST 32
#  define Py_stop_iterations_MAXFREELIST 16

// A generic freelist of either PyObjects or other data structures.
struct _Py_freelist {
    // Entries are linked together using the first word of the object.
    // For PyObjects, this overlaps with the `ob_refcnt` field or the `ob_tid`
    // field.
    void *freelist;

    // The number of items in the free list or -1 if the free list is disabled
    Py_ssize_t size;
};

struct _Py_freelists {
    struct _Py_freelist floats;
    struct _Py_freelist complexes;
    struct _Py_freelist ints;
    struct _Py_freelist tuples[PyTuple_MAXSAVESIZE];
    struct _Py_freelist lists;
    struct _Py_freelist embedded_lists;
    struct _Py_freelist list_iters;
    struct _Py_freelist tuple_iters;
    struct _Py_freelist dicts;
    struct _Py_freelist dictkeys;
    struct _Py_freelist sets;
    struct _Py_freelist settables;
    struct _Py_freelist slices;
    struct _Py_freelist ranges;
    struct _Py_freelist range_iters;
    struct _Py_freelist contexts;
    struct _Py_freelist async_gens;
    struct _Py_freelist async_gen_asends;
    struct _Py_freelist futureiters;
    struct _Py_freelist object_stack_chunks;
    struct _Py_freelist unicode_writers;
    struct _Py_freelist bytes_writers;
    struct _Py_freelist pycfunctionobject;
    struct _Py_freelist pycmethodobject;
    struct _Py_freelist pymethodobjects;
    struct _Py_freelist inline_instances[_PY_INLINE_INST_NUM_BUCKETS];
    struct _Py_freelist ascii_48;
    struct _Py_freelist ascii_64;
    struct _Py_freelist functions;
    struct _Py_freelist generators;
    struct _Py_freelist base_exceptions;
    struct _Py_freelist attr_errors;
    struct _Py_freelist stop_iterations;
};

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FREELIST_STATE_H */
