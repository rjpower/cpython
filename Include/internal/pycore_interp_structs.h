/* This file contains the struct definitions for interpreter state
 * and other necessary structs */

#ifndef Py_INTERNAL_INTERP_STRUCTS_H
#define Py_INTERNAL_INTERP_STRUCTS_H
#ifdef __cplusplus
extern "C" {
#endif

#include "pycore_ast_state.h"     // struct ast_state
#include "pycore_jit_config.h"    // _PyJitConfig
#include "pycore_llist.h"         // struct llist_node
#include "pycore_opcode_utils.h"  // NUM_COMMON_CONSTANTS
#include "pycore_pymath.h"        // _PY_SHORT_FLOAT_REPR
#include "pycore_structs.h"       // PyHamtObject
#include "pycore_tstate.h"        // _PyThreadStateImpl
#include "pycore_typedefs.h"      // _PyRuntimeState

#define CODE_MAX_WATCHERS 8
#define CONTEXT_MAX_WATCHERS 8
#define FUNC_MAX_WATCHERS 8
#define TYPE_MAX_WATCHERS 8


#ifdef Py_GIL_DISABLED
// This should be prime but otherwise the choice is arbitrary. A larger value
// increases concurrency at the expense of memory.
#  define NUM_WEAKREF_LIST_LOCKS 127
#endif

typedef int (*_Py_pending_call_func)(void *);

struct _pending_call {
    _Py_pending_call_func func;
    void *arg;
    int flags;
};

#define PENDINGCALLSARRAYSIZE 300

struct _pending_calls {
    PyThreadState *handling_thread;
    PyMutex mutex;
    /* Request for running pending calls. */
    int32_t npending;
    /* The maximum allowed number of pending calls.
       If the queue fills up to this point then _PyEval_AddPendingCall()
       will return _Py_ADD_PENDING_FULL. */
    int32_t max;
    /* We don't want a flood of pending calls to interrupt any one thread
       for too long, so we keep a limit on the number handled per pass.
       A value of 0 means there is no limit (other than the maximum
       size of the list of pending calls). */
    int32_t maxloop;
    struct _pending_call calls[PENDINGCALLSARRAYSIZE];
    int first;
    int next;
};

typedef enum {
    PERF_STATUS_FAILED = -1,  // Perf trampoline is in an invalid state
    PERF_STATUS_NO_INIT = 0,  // Perf trampoline is not initialized
    PERF_STATUS_OK = 1,       // Perf trampoline is ready to be executed
} perf_status_t;

#ifdef PY_HAVE_PERF_TRAMPOLINE
struct code_arena_st;

struct trampoline_api_st {
    void* (*init_state)(void);
    void (*write_state)(void* state, const void *code_addr,
                        size_t code_size, PyCodeObject* code);
    int (*free_state)(void* state);
    void *state;
    Py_ssize_t code_padding;
    Py_ssize_t code_alignment;
};
#endif


struct _ceval_runtime_state {
    struct {
#ifdef PY_HAVE_PERF_TRAMPOLINE
        perf_status_t status;
        int perf_trampoline_type;
        Py_ssize_t extra_code_index;
        struct code_arena_st *code_arena;
        struct trampoline_api_st trampoline_api;
        FILE *map_file;
        Py_ssize_t persist_after_fork;
        _PyFrameEvalFunction prev_eval_frame;
        Py_ssize_t trampoline_refcount;
        int code_watcher_id;
#else
        int _not_used;
#endif
    } perf;
    /* Pending calls to be made only on the main thread. */
    // The signal machinery falls back on this
    // so it must be especially stable and efficient.
    // For example, we use a preallocated array
    // for the list of pending calls.
    struct _pending_calls pending_mainthread;
};


struct _ceval_state {
    /* This variable holds the global instrumentation version. When a thread is
       running, this value is overlaid onto PyThreadState.eval_breaker so that
       changes in the instrumentation version will trigger the eval breaker. */
    uintptr_t instrumentation_version;
    /* The version whose re-instrumentation of executing code stopped at an
       error, or 0 once a later one completes.  Until then, the code of a
       running frame that the walk did not reach stays older than it
       (instrument_all_executing_code_objects). */
    uintptr_t instrumentation_failed_version;
    int recursion_limit;
    struct _gil_runtime_state *gil;
    int own_gil;
    struct _pending_calls pending;
    /* Single-owner per-interpreter PyJIT/Trace/RegCFG/logging configuration
       (Python/jit_config.c). */
    _PyJitConfig jit_config;
    /* Effective warm-up events before a code object compiles: starts at
       jit_config.jit_warmup_base, rises to jit_config.jit_warmup_over while
       live hot/cold bytes exceed the configured budgets (Python/jit.c). */
    uint32_t jit_warmup;
    /* Interpreter-local monotonic 64-bit policy generation (>= 1; 0 means
       uncached in _PyCodeExec.jit_policy_gen) and last observed pressure band
       (C11/C12, widened in P1-3 to eliminate 32-bit wraparound collision). */
    uint64_t jit_policy_gen;
    uint32_t jit_policy_band;
    /* Live _PyEvalActivation records across all threads and suspended
       C-stack fibers (e.g. greenlet).  Compared against activations visible
       on tstate->eval_activation chains during JIT unit/trace reclamation
       and execution-image upgrades (Python/frame.c, Python/jit/core/jit.c). */
    uint32_t eval_activations;
    /* Code objects detached from functions while suspended activations hid
       frames from _PyFrame_OwnCodeOfFunction(); retained until every
       activation is visible again (Python/frame.c). */
    struct _PySuspendedCodeNode *suspended_codes;
    uint64_t jit_live_hot_bytes;
    uint64_t jit_live_cold_bytes;
    uint64_t jit_live_tier1_hot_bytes;
    /* Code objects compiled, compiles (with recompiles) and the words they
       compiled, since startup (_testinternalcapi.jit_stats()) */
    uint64_t jit_compiled_codes;
    uint64_t jit_compiles;
    uint64_t jit_compiled_words;
    /* The bytes of the compiled units those compiles made: hot and cold
       machine code */
    uint64_t jit_hot_bytes;
    uint64_t jit_cold_bytes;
    /* Hand-offs from the evaluator into a unit (IR_JIT_EVENT(),
       IR_JIT_SWITCH() in Python/ceval_macros.h): each follows compiled code
       falling back to the evaluator, or a first entry.  With Py_STATS, frame
       switches made by compiled code.  Since startup. */
    uint64_t jit_handoffs;
    /* Exits from compiled code into the evaluator, by kind
       (_PyJIT_EXIT_MISS ..., pycore_jit.h), counted on the exit paths
       only (Python/ceval_evaluator.h) */
    uint64_t jit_exits[16];
#ifdef Py_STATS
    uint64_t jit_switches;
#endif
    /* Units of dead codes, and units that a recompile superseded, chained
       by older, that a thread may still run; each is freed once no thread
       can (Python/jit.c, _PyJit_Reclaim()) */
    struct _PyJitUnit *jit_dead;
    /* The tracing JIT's manager (Python/trace_manager.c), allocated at
       interpreter initialisation */
    struct _PyTraceManager *trace;
    /* Method-JIT watched globals/builtins dict invalidation registry
       (Python/method_jit.c), lazily allocated on first baked global */
    struct _PyMJGlobalWatchState *mj_globals;
    /* Per-interpreter JIT intrinsic descriptor/builtin cache
       (Python/jit/ir/intrinsics.c), lazily allocated and freed on fini */
    struct _PyJitIntrinsicCache *jit_intrinsics;
};


//###############
// runtime atexit

typedef void (*atexit_callbackfunc)(void);

struct _atexit_runtime_state {
    PyMutex mutex;
#define NEXITFUNCS 32
    atexit_callbackfunc callbacks[NEXITFUNCS];
    int ncallbacks;
};


//###################
// interpreter atexit

typedef struct atexit_callback {
    atexit_datacallbackfunc func;
    void *data;
    struct atexit_callback *next;
} atexit_callback;

struct atexit_state {
#ifdef Py_GIL_DISABLED
    PyMutex ll_callbacks_lock;
#endif
    atexit_callback *ll_callbacks;

    // XXX The rest of the state could be moved to the atexit module state
    // and a low-level callback added for it during module exec.
    // For the moment we leave it here.

    // List containing tuples with callback information.
    // e.g. [(func, args, kwargs), ...]
    PyObject *callbacks;
};


/****** Garbage collector **********/

/* GC information is stored BEFORE the object structure. */
typedef struct {
    // Tagged pointer to next object in the list.
    // 0 means the object is not tracked
    _Py_ALIGNED_DEF(_PyObject_MIN_ALIGNMENT, uintptr_t) _gc_next;

    // Tagged pointer to previous object in the list.
    // Lowest two bits are used for flags documented later.
    // Those bits are made available by the struct's minimum alignment.
    uintptr_t _gc_prev;
} PyGC_Head;

#define _PyGC_Head_UNUSED PyGC_Head

struct gc_generation {
    PyGC_Head head;
    int threshold; /* collection threshold */
    int count; /* count of allocations or collections of younger
                  generations */
};

/* Running stats per generation */
struct gc_generation_stats {
    PyTime_t ts_start;
    PyTime_t ts_stop;
    /* total number of collections */
    Py_ssize_t collections;
    /* total number of collected objects */
    Py_ssize_t collected;
    /* total number of uncollectable objects (put into gc.garbage) */
    Py_ssize_t uncollectable;
    // Total number of objects considered for collection and traversed:
    Py_ssize_t candidates;
    // Total duration of the collection in seconds:
    double duration;
    /* heap_size on the start of the collection */
    Py_ssize_t heap_size;
};

#ifdef Py_GIL_DISABLED
#define GC_YOUNG_STATS_SIZE 1
#define GC_OLD_STATS_SIZE 1
#else
#define GC_YOUNG_STATS_SIZE 11
#define GC_OLD_STATS_SIZE 3
#endif
struct gc_young_stats_buffer {
    struct gc_generation_stats items[GC_YOUNG_STATS_SIZE];
    int8_t index;
};

struct gc_old_stats_buffer {
    struct gc_generation_stats items[GC_OLD_STATS_SIZE];
    int8_t index;
};

/* If we change this, we need to change the default value in the
   signature of gc.collect and change the size of PyStats.gc_stats */
#define NUM_GENERATIONS 3

struct gc_stats {
    struct gc_young_stats_buffer young;
    struct gc_old_stats_buffer old[2];
    uint32_t update_seq;
};

struct _gc_scratch_buf {
    PyObject **items;
    Py_ssize_t capacity;
};

struct _gc_runtime_state {
    /* Is automatic collection enabled? */
    int enabled;
    int debug;
    /* linked lists of container objects */
#ifndef Py_GIL_DISABLED
    struct gc_generation generations[NUM_GENERATIONS];
#else
    struct gc_generation young;
    struct gc_generation old[2];
#endif
    /* a permanent generation which won't be collected */
    struct gc_generation permanent_generation;
    struct gc_stats *generation_stats;
#ifdef Py_GIL_DISABLED
    /* Protects generation_stats between gc_get_stats_impl() (reader) and
       gc_collect_main() (writer); both resolve the stats slot (buffer index)
       under this lock so they agree on which slot to touch (gh-151646). */
    PyMutex stats_mutex;
#endif
    /* true if we are currently running the collector */
    int collecting;
    // The frame that started the current collection. It might be NULL even when
    // collecting (if no Python frame is running):
    _PyInterpreterFrame *frame;
    /* list of uncollectable objects */
    PyObject *garbage;
    /* a list of callbacks to be invoked when collection is performed */
    PyObject *callbacks;

    /* The number of live objects. */
    Py_ssize_t heap_size;

    /* This is the number of objects that survived the last full
       collection. It approximates the number of long lived objects
       tracked by the GC.

       (by "full collection", we mean a collection of the oldest
       generation). */
    Py_ssize_t long_lived_total;
    /* This is the number of objects that survived all "non-full"
       collections, and are awaiting to undergo a full collection for
       the first time. */
    Py_ssize_t long_lived_pending;

#ifdef Py_GIL_DISABLED
    /* True if gc.freeze() has been used. */
    int freeze_active;
#else
    PyGC_Head *generation0;
#endif

    /* The tracing verifier (Python/gc_verify.c): when to run it, and its
       registered static types and last results. */
    int trace_mode;
    struct _gc_trace_state *trace;
    struct _PyGCRoot *trace_roots;

    /* Interpreter-local reusable scratch buffers for cyclic GC candidate
       gathering and reachability BFS (owned by this interpreter; never
       requires a cross-interpreter lock during reachability analysis). */
    struct _gc_scratch_buf scratch_candidates;
    struct _gc_scratch_buf scratch_bfs;

};

#if !defined(Py_GIL_DISABLED)
#define GC_GENERATION_INIT \
    .generations = { \
        { .threshold = 2000, }, \
        { .threshold = 10, }, \
        { .threshold = 10, }, \
    }, \
    .heap_size = 0,
#else
#define GC_GENERATION_INIT \
    .young = { .threshold = 2000, }, \
    .old = { \
        { .threshold = 10, }, \
        { .threshold = 10, }, \
    },
#endif

#include "pycore_gil.h"           // struct _gil_runtime_state

/**** Import ********/

struct _import_runtime_state {
    /* The builtin modules (defined in config.c). */
    struct _inittab *inittab;
    /* The most recent value assigned to a PyModuleDef.m_base.m_index.
       This is incremented each time PyModuleDef_Init() is called,
       which is just about every time an extension module is imported.
       See PyInterpreterState.modules_by_index for more info. */
    Py_ssize_t last_module_index;
    struct {
        /* A lock to guard the cache. */
        PyMutex mutex;
        /* The actual cache of (filename, name, PyModuleDef) for modules.
           Only legacy (single-phase init) extension modules are added
           and only if they support multiple initialization (m_size >= 0)
           or are imported in the main interpreter.
           This is initialized lazily in fix_up_extension() in import.c.
           Modules are added there and looked up in _imp.find_extension(). */
        struct _Py_hashtable_t *hashtable;
    } extensions;
};

struct _import_state {
    /* cached sys.modules dictionary */
    PyObject *modules;
    /* This is the list of module objects for all legacy (single-phase init)
       extension modules ever loaded in this process (i.e. imported
       in this interpreter or in any other).  Py_None stands in for
       modules that haven't actually been imported in this interpreter.

       A module's index (PyModuleDef.m_base.m_index) is used to look up
       the corresponding module object for this interpreter, if any.
       (See PyState_FindModule().)  When any extension module
       is initialized during import, its moduledef gets initialized by
       PyModuleDef_Init(), and the first time that happens for each
       PyModuleDef, its index gets set to the current value of
       a global counter (see _PyRuntimeState.imports.last_module_index).
       The entry for that index in this interpreter remains unset until
       the module is actually imported here.  (Py_None is used as
       a placeholder.)  Note that multi-phase init modules always get
       an index for which there will never be a module set.

       This is initialized lazily in PyState_AddModule(), which is also
       where modules get added. */
    PyObject *modules_by_index;
    /* importlib module._bootstrap */
    PyObject *importlib;
    /* override for config->use_frozen_modules (for tests)
       (-1: "off", 1: "on", 0: no override) */
    int override_frozen_modules;
    int override_multi_interp_extensions_check;
#ifdef HAVE_DLOPEN
    int dlopenflags;
#endif
    PyObject *import_func;
    PyObject *lazy_import_func;
    int lazy_imports_mode;
    PyObject *lazy_imports_filter;
    // The set stored in sys.lazy_modules if values that have been
    // lazily imported. This value is only for debugging/introspection
    // purposes and is not used by the runtime.
    PyObject *lazy_modules;
    // Package names map to pending children: declarations for plain imports,
    // or None for from-import names that may be ordinary attributes.
    PyObject *lazy_pending_submodules;
    // Avoid pending-child work for ordinary cached imports.
    int has_lazy_submodules;
#ifdef Py_GIL_DISABLED
    PyMutex lazy_mutex;
#endif
    /* The global import lock. */
    _PyRecursiveMutex lock;
    /* diagnostic info in PyImport_ImportModuleLevelObject() */
    struct {
        int import_level;
        PyTime_t accumulated;
        int header;
    } find_and_load;
};



/********** Interpreter state **************/

#include "pycore_object_state.h"  // struct _py_object_state
#include "pycore_crossinterp.h"   // _PyXI_state_t


struct _Py_long_state {
    int max_str_digits;
};

struct codecs_state {
    // A list of callable objects used to search for codecs.
    PyObject *search_path;

    // A dict mapping codec names to codecs returned from a callable in
    // search_path.
    PyObject *search_cache;

    // A dict mapping error handling strategies to functions to implement them.
    PyObject *error_registry;

#ifdef Py_GIL_DISABLED
    // Used to safely delete a specific item from search_path.
    PyMutex search_path_mutex;
#endif

    // Whether or not the rest of the state is initialized.
    int initialized;
};

// Support for stop-the-world events. This exists in both the PyRuntime struct
// for global pauses and in each PyInterpreterState for per-interpreter pauses.
struct _stoptheworld_state {
    PyMutex mutex;       // Serializes stop-the-world attempts.

    // NOTE: The below fields are protected by HEAD_LOCK(runtime), not by the
    // above mutex.
    bool requested;      // Set when a pause is requested.
    bool world_stopped;  // Set when the world is stopped.
    bool is_global;      // Set when contained in PyRuntime struct.

    PyEvent stop_event;  // Set when thread_countdown reaches zero.
    Py_ssize_t thread_countdown;  // Number of threads that must pause.

    PyThreadState *requester; // Thread that requested the pause (may be NULL).
};

/* Tracks some rare events per-interpreter. */
typedef struct _rare_events {
    /* Setting an object's class, obj.__class__ = ... */
    uint8_t set_class;
    /* Setting the bases of a class, cls.__bases__ = ... */
    uint8_t set_bases;
    /* Setting the PEP 523 frame eval function, _PyInterpreterState_SetFrameEvalFunc() */
    uint8_t set_eval_frame_func;
    /* Modifying the builtins,  __builtins__.__dict__[var] = ... */
    uint8_t builtin_dict;
    /* Modifying a function, e.g. func.__defaults__ = ..., etc. */
    uint8_t func_modification;
} _rare_events;

// Optimization configuration for the interpreter.
typedef struct _PyOptimizationConfig {
    bool specialization_enabled;
} _PyOptimizationConfig;

struct
Bigint {
    struct Bigint *next;
    int k, maxwds, sign, wds;
    uint32_t x[1];
};

#if defined(Py_USING_MEMORY_DEBUGGER) || _PY_SHORT_FLOAT_REPR == 0

struct _dtoa_state {
    int _not_used;
};

#else  // !Py_USING_MEMORY_DEBUGGER && _PY_SHORT_FLOAT_REPR != 0

/* The size of the Bigint freelist */
#define Bigint_Kmax 7

/* The size of the cached powers of 5 array */
#define Bigint_Pow5size 8

#ifndef PRIVATE_MEM
#define PRIVATE_MEM 2304
#endif
#define Bigint_PREALLOC_SIZE \
    ((PRIVATE_MEM+sizeof(double)-1)/sizeof(double))

struct _dtoa_state {
    // p5s is an array of powers of 5 of the form:
    // 5**(2**(i+2)) for 0 <= i < Bigint_Pow5size
    struct Bigint *p5s[Bigint_Pow5size];
    // XXX This should be freed during runtime fini.
    struct Bigint *freelist[Bigint_Kmax+1];
    double preallocated[Bigint_PREALLOC_SIZE];
    double *preallocated_next;
};

#endif  // !Py_USING_MEMORY_DEBUGGER

struct _py_code_state {
    PyMutex mutex;
    // Interned constants from code objects. Used by the free-threaded build.
    struct _Py_hashtable_t *constants;
};

#define FUNC_VERSION_CACHE_SIZE (1<<12)  /* Must be a power of 2 */

struct _func_version_cache_item {
    PyFunctionObject *func;
    PyObject *code;
};

struct _py_func_state {
#ifdef Py_GIL_DISABLED
    // Protects next_version
    PyMutex mutex;
#endif

    uint32_t next_version;
    // Borrowed references to function and code objects whose
    // func_version % FUNC_VERSION_CACHE_SIZE
    // once was equal to the index in the table.
    // They are cleared when the function or code object is deallocated.
    struct _func_version_cache_item func_version_cache[FUNC_VERSION_CACHE_SIZE];
};

#include "pycore_dict_state.h"    // struct _Py_dict_state
#include "pycore_exceptions.h"    // struct _Py_exc_state


/****** type state *********/

/* For now we hard-code this to a value for which we are confident
   all the static builtin types will fit (for all builds).
   If you add a new static type to the standard library, you may have to
   update one of these numbers.
   */
#define _Py_NUM_MANAGED_PREINITIALIZED_TYPES 120
#define _Py_MAX_MANAGED_STATIC_BUILTIN_TYPES \
    (_Py_NUM_MANAGED_PREINITIALIZED_TYPES + 83)
#define _Py_MAX_MANAGED_STATIC_EXT_TYPES 10
#define _Py_MAX_MANAGED_STATIC_TYPES \
    (_Py_MAX_MANAGED_STATIC_BUILTIN_TYPES + _Py_MAX_MANAGED_STATIC_EXT_TYPES)

struct _types_runtime_state {
    /* Used to set PyTypeObject.tp_version_tag for core static types. */
    // bpo-42745: next_version_tag remains shared by all interpreters
    // because of static types.
    unsigned int next_version_tag;

    struct {
        struct {
            PyTypeObject *type;
            int64_t interp_count;
        } types[_Py_MAX_MANAGED_STATIC_TYPES];
    } managed_static;
};


typedef struct {
    PyTypeObject *type;
    int isbuiltin;
    int readying;
    int ready;
    // XXX tp_dict can probably be statically allocated,
    // instead of dynamically and stored on the interpreter.
    PyObject *tp_dict;
    PyObject *tp_subclasses;
    /* We never clean up weakrefs for static builtin types since
       they will effectively never get triggered.  However, there
       are also some diagnostic uses for the list of weakrefs,
       so we still keep it. */
    PyObject *tp_weaklist;
    /* Per-interpreter attribute lookup cache (struct type_cache *).
       For static builtin types the cache must be per-interpreter
       because tp_dict and the values it stores are per-interpreter. */
    void *_tp_cache;
} managed_static_type_state;

#define TYPE_VERSION_CACHE_SIZE (1<<13)  /* Must be a power of 2 (2-way = 16,384 entries) */

/* 3-way set-associative SoA L1 global megamorphic type-attribute cache.
 * Each 3-way set is exactly 64 bytes (1x 64B cache line, 64B-aligned):
 *   bytes  0..11: unsigned int version_tag[3]
 *   bytes 12..14: uint8_t meta[3] (packed inst_kind + descr_kind + slot ix)
 *   byte      15: uint8_t _pad
 *   bytes 16..39: PyObject *name[3] (full 64-bit pointers, LA57-safe)
 *   bytes 40..63: uintptr_t value_bits[3] (full 64-bit _PyValueGuarded.bits)
 * 1024 sets x 64 bytes = 64 KiB total (3,072 entries, zero cache-line splits). */
#define _Py_TYPECACHE_L1_SET_LOG2 10
#define _Py_TYPECACHE_L1_SETS (1u << _Py_TYPECACHE_L1_SET_LOG2)
#define _Py_TYPECACHE_L1_WAYS 3u
#define _Py_TYPECACHE_L1_SIZE (_Py_TYPECACHE_L1_SETS * _Py_TYPECACHE_L1_WAYS)

/* Unpacked handler flags used in _PyTypeCacheResult.inst_kind (8 bits):
 *   bits 0..1: instance dict layout for (type, name)
 *   bits 2..4: immutable descriptor kind of cached value_bits */
#define _Py_TYPECACHE_INST_MASK        0x03u
#define _Py_TYPECACHE_INST_UNKNOWN     0u  /* General/dict or uncomputed */
#define _Py_TYPECACHE_INST_INLINE_SLOT 1u  /* INLINE_VALUES & name at ht_cached_keys[inst_ix] */
#define _Py_TYPECACHE_INST_NOT_IN_KEYS 2u  /* INLINE_VALUES & name absent from ht_cached_keys */
#define _Py_TYPECACHE_INST_NO_DICT     3u  /* No instance dict (tp_dictoffset == 0) */

#define _Py_TYPECACHE_DESCR_SHIFT      2u
#define _Py_TYPECACHE_DESCR_MASK       0x1Cu
#define _Py_TYPECACHE_DESCR_UNKNOWN    (0u << 2) /* Mutable/unknown descr type */
#define _Py_TYPECACHE_DESCR_NONE       (1u << 2) /* NULL, inline, or immutable non-descriptor */
#define _Py_TYPECACHE_DESCR_FUNC       (2u << 2) /* Exact PyFunction_Type */
#define _Py_TYPECACHE_DESCR_METHOD     (3u << 2) /* Exact PyMethodDescr_Type */
#define _Py_TYPECACHE_DESCR_DATA       (4u << 2) /* Immutable data descriptor (get & set) */

#define _Py_TYPECACHE_INST_KIND(flags)  ((flags) & _Py_TYPECACHE_INST_MASK)
#define _Py_TYPECACHE_DESCR_KIND(flags) ((flags) & _Py_TYPECACHE_DESCR_MASK)

/* Compact 8-bit L1 per-way metadata byte (`meta[w]`), encoding inst_kind,
 * descr_kind, inline-values slot index (0..31), and tp_basicsize == sizeof(PyObject):
 *
 *   0x00..0x1F : INST_INLINE_SLOT | DESCR_NONE, basicsize == sizeof(PyObject), ix = meta
 *   0x20..0x3F : INST_INLINE_SLOT | DESCR_NONE, general basicsize,             ix = meta & 0x1F
 *   0x40..0x5F : INST_INLINE_SLOT | DESCR_METHOD,                              ix = meta & 0x1F
 *   0x60..0x7F : INST_INLINE_SLOT | DESCR_FUNC,                                ix = meta & 0x1F
 *   0x80..0x83 : non-inline DESCR_FUNC    (low 2 bits = inst_kind)
 *   0x84..0x87 : non-inline DESCR_METHOD  (low 2 bits = inst_kind)
 *   0x88..0x8B : non-inline DESCR_NONE    (low 2 bits = inst_kind)
 *   0x8C       : DESCR_DATA (data descriptor shadows instance dict)
 *   0x90..0x93 : non-inline DESCR_UNKNOWN (low 2 bits = inst_kind)
 *   0xA0..0xBF : INST_INLINE_SLOT | DESCR_UNKNOWN,                             ix = meta & 0x1F
 */
#define _Py_TYPECACHE_META_IX_MASK              0x1Fu
#define _Py_TYPECACHE_META_INLINE_NONE_16_BASE  0x00u
#define _Py_TYPECACHE_META_INLINE_NONE_16_END   0x20u
#define _Py_TYPECACHE_META_INLINE_NONE_GEN_BASE 0x20u
#define _Py_TYPECACHE_META_INLINE_NONE_END      0x40u
#define _Py_TYPECACHE_META_INLINE_METHOD_BASE   0x40u
#define _Py_TYPECACHE_META_INLINE_FUNC_BASE     0x60u
#define _Py_TYPECACHE_META_NONINLINE_FUNC_BASE  0x80u
#define _Py_TYPECACHE_META_NONINLINE_METH_BASE  0x84u
#define _Py_TYPECACHE_META_NONINLINE_NONE_BASE  0x88u
#define _Py_TYPECACHE_META_NOT_IN_KEYS_NONE     0x8Au /* 0x88 | INST_NOT_IN_KEYS */
#define _Py_TYPECACHE_META_NO_DICT_NONE         0x8Bu /* 0x88 | INST_NO_DICT */
#define _Py_TYPECACHE_META_DESCR_DATA           0x8Cu
#define _Py_TYPECACHE_META_CLASS_DIRECT_END     0x8Cu /* meta < 0x8C iff NONE|FUNC|METHOD */
#define _Py_TYPECACHE_META_NONINLINE_UNK_BASE   0x90u
#define _Py_TYPECACHE_META_INLINE_UNK_BASE      0xA0u
#define _Py_TYPECACHE_META_GETMETHOD_MASK       0xFAu
#define _Py_TYPECACHE_META_GETMETHOD_VAL        0x82u /* non-inline FUNC|METHOD & (NOT_IN_KEYS|NO_DICT) */
#define _Py_TYPECACHE_META_GETMETHOD_NODICT_BIT 0x01u
#define _Py_TYPECACHE_META_FUNC_RANGE_BASE      0x60u
#define _Py_TYPECACHE_META_FUNC_RANGE_LEN       0x24u /* 0x60..0x83: all DESCR_FUNC */

struct _type_cache_l1_set {
    unsigned int version_tag[_Py_TYPECACHE_L1_WAYS]; /* Nonzero tp_version_tag; 0 = empty */
    uint8_t meta[_Py_TYPECACHE_L1_WAYS];             /* Packed _Py_TYPECACHE_META_* */
    uint8_t _pad;                                    /* Align name[] to offset 16 */
    PyObject *name[_Py_TYPECACHE_L1_WAYS];           /* Interned exact str (kept alive by L2) */
    uintptr_t value_bits[_Py_TYPECACHE_L1_WAYS];     /* _PyValueGuarded.bits (0 = cached miss) */
#if SIZEOF_VOID_P == 4
    uint32_t _pad32[6];                              /* Keep 64B cache-line set size on 32-bit */
#endif
};

struct types_state {
    /* Cache/guard admission is closed across live mutation. */
    unsigned int mutation_depth;

    /* Used to set PyTypeObject.tp_version_tag.
       It starts at _Py_MAX_GLOBAL_TYPE_VERSION_TAG + 1,
       where all those lower numbers are used for core static types. */
    unsigned int next_version_tag;

    /* Monotonic epoch bumped on every type version invalidation
       (set_version_unlocked(tp, 0)) and __class__ reassignment
       (object_set_class_object).  Initialized to 1; never 0 while running. */
    uint64_t type_epoch;

    /* Every static builtin type is initialized for each interpreter
       during its own initialization, including for the main interpreter
       during global runtime initialization.  This is done by calling
       _PyStaticType_InitBuiltin().

       The first time a static builtin type is initialized, all the
       normal PyType_Ready() stuff happens.  The only difference from
       normal is that there are three PyTypeObject fields holding
       objects which are stored here (on PyInterpreterState) rather
       than in the corresponding PyTypeObject fields.  Those are:
       tp_dict (cls.__dict__), tp_subclasses (cls.__subclasses__),
       and tp_weaklist.

       When a subinterpreter is initialized, each static builtin type
       is still initialized, but only the interpreter-specific portion,
       namely those three objects.

       Those objects are stored in the PyInterpreterState.types.builtins
       array, at the index corresponding to each specific static builtin
       type.  That index (a size_t value) is stored in the tp_subclasses
       field.  For static builtin types, we re-purposed the now-unused
       tp_subclasses to avoid adding another field to PyTypeObject.
       In all other cases tp_subclasses holds a dict like before.
       (The field was previously defined as PyObject*, but is now void*
       to reflect its dual use.)

       The index for each static builtin type isn't statically assigned.
       Instead it is calculated the first time a type is initialized
       (by the main interpreter).  The index matches the order in which
       the type was initialized relative to the others.  The actual
       value comes from the current value of num_builtins_initialized,
       as each type is initialized for the main interpreter.

       num_builtins_initialized is incremented once for each static
       builtin type.  Once initialization is over for a subinterpreter,
       the value will be the same as for all other interpreters.  */
    struct {
        size_t num_initialized;
        managed_static_type_state initialized[_Py_MAX_MANAGED_STATIC_BUILTIN_TYPES];
    } builtins;
    /* We apply a similar strategy for managed extension modules. */
    struct {
        size_t num_initialized;
        size_t next_index;
        managed_static_type_state initialized[_Py_MAX_MANAGED_STATIC_EXT_TYPES];
    } for_extensions;
    PyMutex mutex;

    // Borrowed references to type objects in a 2-way set-associative cache
    // indexed by tp_version_tag & (TYPE_VERSION_CACHE_SIZE - 1).
    // Way 0 (type_version_cache) holds the MRU entry; way 1 holds the victim.
    // Both ways are cleared when the type's version tag changes or on dealloc.
    PyTypeObject *type_version_cache[TYPE_VERSION_CACHE_SIZE];
    PyTypeObject *type_version_cache_way1[TYPE_VERSION_CACHE_SIZE];

    /* 3-way set-associative 64B-aligned single-line SoA L1 megamorphic attribute
     * lookup cache fronting per-type L2 caches (Python/typecache.c). Heap-allocated
     * per interpreter (64 KiB); type_cache_l1_raw holds the unaligned pointer. */
    struct _type_cache_l1_set *type_cache_l1;
    void *type_cache_l1_raw;

    /* Per-interpreter direct-mapped super() descriptor lookup cache
     * (512 x 32B = 16 KiB, heap-allocated alongside type_cache_l1). */
    struct _super_lookup_entry *super_cache;

    /* 3x64-bit partitioned Bloom filter (~2% FP) over data-descriptor names on
     * PyType_Type (including object.__class__). Zero until initialized once
     * PyType_Type is ready; lets _Py_type_getattro_impl skip the redundant L1
     * probe on PyType_Type in 4-10 instructions with zero string-data loads. */
    uint64_t pytype_data_descr_bloom0;
    uint64_t pytype_data_descr_bloom1;
    uint64_t pytype_data_descr_bloom2;
};

/* Insert or refresh (tp, version) into the 2-way set-associative
 * type_version_cache, keeping the invariant that tp never occupies both ways
 * of a bucket simultaneously. */
static inline void
_PyType_CacheVersionTag(struct types_state *types, PyTypeObject *tp,
                        unsigned int version)
{
    if (version == 0) {
        return;
    }
    size_t idx = version & (TYPE_VERSION_CACHE_SIZE - 1);
    PyTypeObject *w0 = types->type_version_cache[idx];
    if (w0 == tp) {
        return;
    }
    types->type_version_cache[idx] = tp;
    if (w0 != NULL) {
        types->type_version_cache_way1[idx] = w0;
    }
    else if (types->type_version_cache_way1[idx] == tp) {
        types->type_version_cache_way1[idx] = NULL;
    }
}

/* Remove tp from both ways of its type_version_cache bucket without evicting
 * unrelated colliding types. */
static inline void
_PyType_ClearVersionCache(struct types_state *types, PyTypeObject *tp,
                          unsigned int version)
{
    if (version == 0) {
        return;
    }
    size_t idx = version & (TYPE_VERSION_CACHE_SIZE - 1);
    if (types->type_version_cache[idx] == tp) {
        types->type_version_cache[idx] = types->type_version_cache_way1[idx];
        types->type_version_cache_way1[idx] = NULL;
    }
    else if (types->type_version_cache_way1[idx] == tp) {
        types->type_version_cache_way1[idx] = NULL;
    }
}

struct _warnings_runtime_state {
    /* Both 'filters' and 'onceregistry' can be set in warnings.py;
       get_warnings_attr() will reset these variables accordingly. */
    PyObject *filters;  /* List */
    PyObject *once_registry;  /* Dict */
    PyObject *default_action; /* String */
    _PyRecursiveMutex lock;
#ifdef HAVE_FORK
    // Whether the thread calling fork() owns the warnings lock.
    bool lock_held_at_fork;
#endif
    long filters_version;
    PyObject *context;
};

struct _Py_managed_weakref_entry {
    PyObject *key;
    struct _PyWeakReference *head;
};

struct _Py_managed_weakref_table {
    struct _Py_managed_weakref_entry *entries;
    size_t mask;
    size_t used;
};

typedef void (*_Py_post_gc_fini_func)(void *);

struct _Py_post_gc_fini_node {
    _Py_post_gc_fini_func func;
    void *arg;
    struct _Py_post_gc_fini_node *next;
};

struct _Py_mem_interp_free_queue {
    int has_work;   // true if the queue is not empty
    PyMutex mutex;  // protects the queue
    struct llist_node head;  // queue of _mem_work_chunk items
};


/****** Unicode state *********/

typedef enum {
    _Py_ERROR_UNKNOWN=0,
    _Py_ERROR_STRICT,
    _Py_ERROR_SURROGATEESCAPE,
    _Py_ERROR_REPLACE,
    _Py_ERROR_IGNORE,
    _Py_ERROR_BACKSLASHREPLACE,
    _Py_ERROR_SURROGATEPASS,
    _Py_ERROR_XMLCHARREFREPLACE,
    _Py_ERROR_OTHER
} _Py_error_handler;

struct _Py_unicode_runtime_ids {
    PyMutex mutex;
    // next_index value must be preserved when Py_Initialize()/Py_Finalize()
    // is called multiple times: see _PyUnicode_FromId() implementation.
    Py_ssize_t next_index;
};

struct _Py_unicode_runtime_state {
    struct _Py_unicode_runtime_ids ids;
};

/* fs_codec.encoding is initialized to NULL.
   Later, it is set to a non-NULL string by _PyUnicode_InitEncodings(). */
struct _Py_unicode_fs_codec {
    char *encoding;   // Filesystem encoding (encoded to UTF-8)
    int utf8;         // encoding=="utf-8"?
    char *errors;     // Filesystem errors (encoded to UTF-8)
    _Py_error_handler error_handler;
};

struct _Py_unicode_ids {
    Py_ssize_t size;
    PyObject **array;
};

#include "pycore_ucnhash.h"       // _PyUnicode_Name_CAPI

struct _Py_unicode_state {
    struct _Py_unicode_fs_codec fs_codec;

    _PyUnicode_Name_CAPI *ucnhash_capi;

    // Unicode identifiers (_Py_Identifier): see _PyUnicode_FromId()
    struct _Py_unicode_ids ids;
};

// Borrowed references to common callables:
struct callable_cache {
    PyObject *object__getattribute__;
};

/* Length of array of slotdef pointers used to store slots with the
   same __name__.  There should be at most MAX_EQUIV-1 slotdef entries with
   the same __name__, for any __name__. Since that's a static property, it is
   appropriate to declare fixed-size arrays for this. */
#define MAX_EQUIV 10

typedef struct wrapperbase pytype_slotdef;


struct _Py_interp_cached_objects {
#ifdef Py_GIL_DISABLED
    PyMutex interned_mutex;
#endif
    PyObject *interned_strings;

    /* object.__reduce__ */
    PyObject *objreduce;

    /* TypeVar and related types */
    PyTypeObject *generic_type;
    PyTypeObject *typevar_type;
    PyTypeObject *typevartuple_type;
    PyTypeObject *paramspec_type;
    PyTypeObject *paramspecargs_type;
    PyTypeObject *paramspeckwargs_type;
    PyTypeObject *constevaluator_type;

    /* Descriptors for __dict__ and __weakref__ */
#ifdef Py_GIL_DISABLED
    PyMutex descriptor_mutex;
#endif
    PyObject *dict_descriptor;
    PyObject *weakref_descriptor;
};

struct _Py_interp_static_objects {
    struct {
        int _not_used;
        // hamt_empty is here instead of global because of its weakreflist.
        _PyGC_Head_UNUSED _hamt_empty_gc_not_used;
        PyHamtObject hamt_empty;
        PyBaseExceptionObject last_resort_memory_error;
    } singletons;
};

#include "pycore_instruments.h"   // PY_MONITORING_TOOL_IDS


#ifdef Py_GIL_DISABLED

// A min-heap of indices
typedef struct _PyIndexHeap {
    int32_t *values;

    // Number of items stored in values
    Py_ssize_t size;

    // Maximum number of items that can be stored in values
    Py_ssize_t capacity;
} _PyIndexHeap;

// An unbounded pool of indices. Indices are allocated starting from 0. They
// may be released back to the pool once they are no longer in use.
typedef struct _PyIndexPool {
    PyMutex mutex;

    // Min heap of indices available for allocation
    _PyIndexHeap free_indices;

    // Next index to allocate if no free indices are available
    int32_t next_index;

    // Generation counter incremented on thread creation/destruction
    // Used for TLBC cache invalidation in remote debugging
    uint32_t tlbc_generation;
} _PyIndexPool;

typedef union _Py_unique_id_entry {
    // Points to the next free type id, when part of the freelist
    union _Py_unique_id_entry *next;

    // Stores the object when the id is assigned
    PyObject *obj;
} _Py_unique_id_entry;

struct _Py_unique_id_pool {
    PyMutex mutex;

    // combined table of object with allocated unique ids and unallocated ids.
    _Py_unique_id_entry *table;

    // Next entry to allocate inside 'table' or NULL
    _Py_unique_id_entry *freelist;

    // size of 'table'
    Py_ssize_t size;
};

#endif

#define _PyInterpreterGuard_GUARDS_NOT_ALLOWED UINTPTR_MAX

/* PyInterpreterState holds the global state for one of the runtime's
   interpreters.  Typically the initial (main) interpreter is the only one.

   The PyInterpreterState typedef is in Include/pytypedefs.h.
   */
struct _is {

    /* This struct contains the eval_breaker,
     * which is by far the hottest field in this struct
     * and should be placed at the beginning. */
    struct _ceval_state ceval;

    PyInterpreterState *next;

    int64_t id;
    Py_ssize_t id_refcount;
    int requires_idref;

    long _whence;

    /* Has been initialized to a safe state.

       In order to be effective, this must be set to 0 during or right
       after allocation. */
    int _initialized;
    /* Has been fully initialized via pylifecycle.c. */
    int _ready;
    int finalizing;
    /* Set when clearing begins at finalization, which makes some immortal
       objects mortal again (_PyValue_ClearingImmortals()). */
    int clearing_immortals;

    uintptr_t last_restart_version;
    struct pythreads {
        uint64_t next_unique_id;
        /* The linked list of threads, newest first. */
        PyThreadState *head;
        _PyThreadStateImpl *preallocated;
        /* The thread currently executing in the __main__ module, if any. */
        PyThreadState *main;
        /* Used in Modules/_threadmodule.c. */
        Py_ssize_t count;
        /* Support for runtime thread stack size tuning.
           A value of 0 means using the platform's default stack size
           or the size specified by the THREAD_STACK_SIZE macro. */
        /* Used in Python/thread.c. */
        size_t stacksize;
    } threads;

    /* Reference to the _PyRuntime global variable. This field exists
       to not have to pass runtime in addition to tstate to a function.
       Get runtime from tstate: tstate->interp->runtime. */
    _PyRuntimeState *runtime;

    /* Set by Py_EndInterpreter().

       Use _PyInterpreterState_GetFinalizing()
       and _PyInterpreterState_SetFinalizing()
       to access it, don't access it directly. */
    PyThreadState* _finalizing;
    /* The ID of the OS thread in which we are finalizing. */
    unsigned long _finalizing_id;

    struct _gc_runtime_state gc;

    /* The following fields are here to avoid allocation during init.
       The data is exposed through PyInterpreterState pointer fields.
       These fields should not be accessed directly outside of init.

       All other PyInterpreterState pointer fields are populated when
       needed and default to NULL.

       For now there are some exceptions to that rule, which require
       allocation during init.  These will be addressed on a case-by-case
       basis.  Also see _PyRuntimeState regarding the various mutex fields.
       */

    // Dictionary of the sys module
    PyObject *sysdict;

    // Dictionary of the builtins module
    PyObject *builtins;

    struct _import_state imports;

    /* The per-interpreter GIL, which might not be used. */
    struct _gil_runtime_state _gil;

    uint64_t _code_object_generation;

     /* ---------- IMPORTANT ---------------------------
     The fields above this line are declared as early as
     possible to facilitate out-of-process observability
     tools. */

    struct codecs_state codecs;

    PyConfig config;
    unsigned long feature_flags;

    PyObject *dict;  /* Stores per-interpreter state */

    PyObject *sysdict_copy;
    PyObject *builtins_copy;
    // Initialized to _PyEval_EvalFrameDefault().
    _PyFrameEvalFunction eval_frame;
    int eval_frame_allow_specialization;
    /* The executing copies of the interpreter's code objects
     * (_PyCodeExec.registry), under HEAD_LOCK */
    _PyCodeExecLink code_execs;

    PyFunction_WatchCallback func_watchers[FUNC_MAX_WATCHERS];
    // One bit is set for each non-NULL entry in func_watchers
    uint8_t active_func_watchers;

    Py_ssize_t co_extra_user_count;
    freefunc co_extra_freefuncs[MAX_CO_EXTRA_USERS];

    /* cross-interpreter data and utils */
    _PyXI_state_t xi;

#ifdef HAVE_FORK
    PyObject *before_forkers;
    PyObject *after_forkers_parent;
    PyObject *after_forkers_child;
#endif

    struct _warnings_runtime_state warnings;
    struct atexit_state atexit;
    /* Post-GC interpreter shutdown callbacks (Python/pystate.c), run in LIFO
     * order after final GC, warnings teardown, sysdict/builtins clearing, and
     * finalizer drains, before common_constants_clear(). */
    struct {
#ifdef Py_GIL_DISABLED
        PyMutex mutex;
#endif
        struct _Py_post_gc_fini_node *head;
    } post_gc_fini;
    struct _stoptheworld_state stoptheworld;
    struct _qsbr_shared qsbr;

#if defined(WITH_MIMALLOC)
    struct _mimalloc_interp_state mimalloc;
#endif
#if defined(Py_GIL_DISABLED)
    struct _brc_state brc;  // biased reference counting state
    struct _Py_unique_id_pool unique_ids;  // object ids for per-thread refcounts
    PyMutex weakref_locks[NUM_WEAKREF_LIST_LOCKS];
    _PyIndexPool tlbc_indices;
#endif
    // Per-interpreter list of tasks, any lingering tasks from thread
    // states gets added here and removed from the corresponding
    // thread state's list.
    struct llist_node asyncio_tasks_head;
    // `asyncio_tasks_lock` is used when tasks are moved
    // from thread's list to interpreter's list.
    PyMutex asyncio_tasks_lock;

    // Per-interpreter state for the obmalloc allocator.  For the main
    // interpreter and for all interpreters that don't have their
    // own obmalloc state, this points to the static structure in
    // obmalloc.c obmalloc_state_main.  For other interpreters, it is
    // heap allocated by _PyMem_init_obmalloc() and freed when the
    // interpreter structure is freed.  In the case of a heap allocated
    // obmalloc state, it is not safe to hold on to or use memory after
    // the interpreter is freed. The obmalloc state corresponding to
    // that allocated memory is gone.  See free_obmalloc_arenas() for
    // more comments.
    struct _obmalloc_state *obmalloc;

    PyObject *audit_hooks;
    PyType_WatchCallback type_watchers[TYPE_MAX_WATCHERS];
    PyCode_WatchCallback code_watchers[CODE_MAX_WATCHERS];
    PyContext_WatchCallback context_watchers[CONTEXT_MAX_WATCHERS];
    // One bit is set for each non-NULL entry in code_watchers
    uint8_t active_code_watchers;
    uint8_t active_context_watchers;

    struct _py_object_state object_state;
    struct _Py_unicode_state unicode;
    struct _Py_long_state long_state;
    struct _dtoa_state dtoa;
    struct _py_func_state func_state;
    struct _py_code_state code_state;

    /* Per-interpreter memoization state for _PyCode_PrelowerCallableGraph()
     * (Python/ir.c). The table is allocated lazily via PyMem_RawCalloc and
     * freed during interpreter teardown (Python/pystate.c). */
    struct {
        uint64_t code_epoch;
        uint64_t dict_epoch;
        struct _PyPrelowerCache *table;
        uint8_t disabled;
    } prelower_cache;

    struct _Py_dict_state dict_state;
    struct _Py_exc_state exc_state;
    struct _Py_mem_interp_free_queue mem_free_queue;
    /* Per-interpreter FIFO for OOM-deferred Py_buffer releases
     * (Objects/memoryobject.c). */
    struct {
#ifdef Py_GIL_DISABLED
        PyMutex mutex;
#endif
        void *head;
        void *tail;
    } mbuf_raw_deferred;
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    /* Out-of-line table mapping PyObject* -> PyWeakReference* head for all
     * Py_TPFLAGS_MANAGED_WEAKREF types (Objects/weakrefobject.c). */
    struct _Py_managed_weakref_table weakrefs;
#endif

    struct ast_state ast;
    struct types_state types;
    struct callable_cache callable_cache;
    /* Canonical homes of immortal objects: LOAD_COMMON_CONSTANT stores them
     * without publication. */
    PyValue common_consts[NUM_COMMON_CONSTANTS];

    _PyOptimizationConfig opt_config;
    _rare_events rare_events;
    PyDict_WatchCallback builtins_dict_watcher;

    _Py_GlobalMonitors monitors;
    _PyOnceFlag sys_profile_once_flag;
    _PyOnceFlag sys_trace_once_flag;
    Py_ssize_t sys_profiling_threads; /* Count of threads with c_profilefunc set */
    Py_ssize_t sys_tracing_threads; /* Count of threads with c_tracefunc set */
    PyObject *monitoring_callables[PY_MONITORING_TOOL_IDS][_PY_MONITORING_EVENTS];
    PyObject *monitoring_tool_names[PY_MONITORING_TOOL_IDS];
    uintptr_t monitoring_tool_versions[PY_MONITORING_TOOL_IDS];

    struct _Py_interp_cached_objects cached_objects;
    struct _Py_interp_static_objects static_objects;

    Py_ssize_t _interactive_src_count;


#ifdef Py_STATS
    // true if recording of pystats is on, this is used when new threads
    // are created to decide if recording should be on for them
    int pystats_enabled;
    // allocated when (and if) stats are first enabled
    PyStats *pystats_struct;
    // the owners of the boxes (Python/pystats.c), allocated at the first box
    struct _PyBoxOwners *box_owners;
#ifdef Py_GIL_DISABLED
    // held when pystats related interpreter state is being updated
    PyMutex pystats_mutex;
#endif
#endif

    // The number of remaining finalization guards.
    // If this is _PyInterpreterGuard_GUARDS_NOT_ALLOWED, then finalization
    // guards can no longer be created.
    uintptr_t finalization_guards;

    /* the initial PyInterpreterState.threads.head */
    _PyThreadStateImpl _initial_thread;
    // _initial_thread should be the last field of PyInterpreterState.
    // See https://github.com/python/cpython/issues/127117.
};


#ifdef __cplusplus
}
#endif
#endif /* Py_INTERNAL_INTERP_STRUCTS_H */
