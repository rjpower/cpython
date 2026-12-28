#ifndef Py_INTERNAL_TSTATE_H
#define Py_INTERNAL_TSTATE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_typedefs.h"      // _Py_valuetracefunc
#include "pycore_brc.h"             // struct _brc_thread_state
#include "pycore_freelist_state.h"  // struct _Py_freelists
#include "pycore_interpframe_structs.h"  // _PyInterpreterFrame
#include "pycore_mimalloc.h"        // struct _mimalloc_thread_state
#include "pycore_qsbr.h"            // struct qsbr
#include "pycore_structs.h"

#ifdef Py_GIL_DISABLED
struct _gc_thread_state {
    /* Thread-local allocation count. */
    Py_ssize_t alloc_count;
};
#endif

// The borrow stack (Python/borrow.c, pycore_borrow.h): owned references
// that back borrowed results handed out by the argument parsers.  The types
// live here because _PyThreadStateImpl embeds the stack.
typedef struct _PyBorrowChunk {
    struct _PyBorrowChunk *previous;
    PyObject **previous_top;    // previous chunk's top when this one opened
    PyObject **end;
    Py_ssize_t base_depth;      // entries in the chunks below this one
    // The slots follow the header; see _PyBorrowChunk_Slots().
} _PyBorrowChunk;

static inline PyObject **
_PyBorrowChunk_Slots(const _PyBorrowChunk *chunk)
{
    return (PyObject **)(chunk + 1);
}

// The slots of the first chunk, which the thread state embeds.  The first
// scope of a thread, which is also the outermost one, then opens without
// allocating or growing the stack.
#define _PY_BORROW_BASE_SLOTS 1024

typedef struct {
    _PyBorrowChunk chunk;       // its slots are base_slots, which follow it
    PyObject *base_slots[_PY_BORROW_BASE_SLOTS];
} _PyBorrowBase;

typedef struct {
    PyObject **top;             // next free slot
    PyObject **end;             // end of the current chunk
    PyObject **eval_floor;      // top when the innermost eval loop was
                                // entered; NULL outside any eval loop
    int in_call;                // a native call's scope (_PyBorrowCall_Enter)
                                // is innermost: its pushes need no request
    _PyBorrowChunk *chunk;      // initially base.chunk
    _PyBorrowChunk *spare;      // one cached chunk
    _PyBorrowBase base;
} _PyBorrowStack;


// The finalizer queue (Python/finalizer_queue.c, pycore_finalizer_queue.h):
// the entries that deallocations queued instead of running Python, the
// first length of an array of size.  The types live here because
// _PyThreadStateImpl embeds the queue.
typedef enum {
    _PyFinalizer_FINALIZE,      // a: the object
    _PyFinalizer_CALLBACK,      // a: the weak reference, b: the callback
    _PyFinalizer_CALL,          // fn(a, b)
} _PyFinalizerKind;

// An entry waits, runs (a drain copied it out and calls it; it stays in the
// array, holding its references, until it returns) or is done (its
// references are gone).  A thread state cleared by another thread hands on
// only its waiting entries.
typedef enum {
    _PyFinalizer_WAITING,
    _PyFinalizer_RUNNING,
    _PyFinalizer_DONE,
} _PyFinalizerState;

typedef struct {
    _PyFinalizerKind kind;
    _PyFinalizerState state;
    void (*fn)(PyObject *, PyObject *);
    PyObject *a;
    PyObject *b;
} _PyFinalizerEntry;

typedef struct {
    // The entries above floor, which a drain point runs; the drain points
    // test it
    Py_ssize_t count;
    // Below floor: the entries of the drains in progress, run or waiting
    Py_ssize_t floor;
    Py_ssize_t length;
    Py_ssize_t size;
    _PyFinalizerEntry *items;
    // The object whose finalize entry the drain is releasing
    PyObject *releasing;
    // The spill: the entries that the array had no room for, linked through
    // their own objects.  Dying GC objects, through their GC header's prev
    // word; cleared weak references (the callback in wr_callback), through
    // wr_next.
    PyObject *dying_head;
    PyObject *dying_tail;
#if !defined(Py_GIL_DISABLED) && !defined(_Py_NO_GC_HEAD)
    // Spilled dying GC objects whose PyRefTracer_DESTROY was already emitted
    // in py_dealloc_invoke() before tp_dealloc deferred finalization.
    PyObject *dying_tracked_head;
    PyObject *dying_tracked_tail;
#endif
    PyObject *callbacks_head;
    PyObject *callbacks_tail;
    // The reserve: a fixed array, allocated with the thread state, for the
    // entries that have no link of their own when the array cannot grow;
    // the waiting ones are [reserve_head, reserve_tail).  NULL if its
    // allocation failed.
    _PyFinalizerEntry *reserve;
    Py_ssize_t reserve_head;
    Py_ssize_t reserve_tail;
    // The reserved and spilled entries that drains are running: roots of
    // the tracing verifier
    struct _PyFinalizerRunning *running;
    // Entries that could be neither stored nor spilled, not yet reported
    Py_ssize_t lost;
    // The most entries the array holds: PY_SSIZE_T_MAX, lowered by tests
    Py_ssize_t limit;
    // Active _PyFinalizerQueue_Drain() nesting depth on this thread
    int draining;
    // Bookmarked Python frame, eval activation, draining depth, and releasing
    // pointer at C shutdown teardown entry (when sync_teardown_active != 0).
    // Allows synchronous teardown finalizers even when Py_FinalizeEx() /
    // Py_Exit() was invoked beneath an active Python frame or finalizer drain,
    // while still deferring Py_DECREF inside any Python frame or nested drain
    // pushed by a teardown finalizer.
    struct _PyInterpreterFrame *sync_teardown_frame;
    struct _PyEvalActivation *sync_teardown_activation;
    PyObject *sync_teardown_releasing;
    int sync_teardown_draining;
    int sync_teardown_active;
} _PyFinalizerQueue;

// A reserved or spilled entry while it runs, on the drain's C stack
typedef struct _PyFinalizerRunning {
    _PyFinalizerEntry entry;
    struct _PyFinalizerRunning *outer;
} _PyFinalizerRunning;

typedef struct _PyPendingCallDisable {
    struct _PyInterpreterFrame *frame;
    _PyInstr *instr;
    uint8_t tools;
} _PyPendingCallDisable;

#define _Py_PENDING_CALL_DISABLE_INLINE_CAP 64

typedef struct _PyBinarySavedOperands {
    struct _PyInterpreterFrame *frame;
    PyValue lhs;
    PyValue rhs;
} _PyBinarySavedOperands;

#define _Py_BINARY_SAVED_INLINE_CAP 16

// Every PyThreadState is actually allocated as a _PyThreadStateImpl. The
// PyThreadState fields are exposed as part of the C API, although most fields
// are intended to be private. The _PyThreadStateImpl fields not exposed.
typedef struct _PyThreadStateImpl {
    // semi-public fields are in PyThreadState.
    PyThreadState base;

    // Embedded base frame - sentinel at the bottom of the frame stack.
    // Used by profiling/sampling to detect incomplete stack traces.
    _PyInterpreterFrame base_frame;

    // The reference count field is used to synchronize deallocation of the
    // thread state during runtime finalization.
    Py_ssize_t refcount;

    // These are addresses, but we need to convert to ints to avoid UB.
    uintptr_t c_stack_top;
    uintptr_t c_stack_soft_limit;
    uintptr_t c_stack_hard_limit;

    // PyUnstable_ThreadState_ResetStackProtection() values
    uintptr_t c_stack_init_base;
    uintptr_t c_stack_init_top;

    PyObject *asyncio_running_loop; // Strong reference
    PyObject *asyncio_running_task; // Strong reference

    // Reused for the thread's lifetime; owns placeholders while they resolve.
    PyObject *lazy_imports;

    _PyBorrowStack borrow;

    // The innermost activation of the evaluation loop (pycore_ceval.h,
    // _PyEvalActivation), or NULL.  Stack-switching code saves and restores
    // it with current_frame.
    struct _PyEvalActivation *eval_activation;
    // The finalizer queue, which the drain points test
    _PyFinalizerQueue finalizers;
    /* Set while this thread is in a baseline JIT unit's departure window:
       a departing word of compiled code cleared its frame, which may have
       dropped its code's last reference, and the unit runs on until its
       next frame switch (Python/jit.c, _PyJit_Reclaim()).  Cleared by that
       switch and by the driver after each native call; an activation
       saves it and starts clear. */
    uint8_t jit_departing;
    /* Set while this thread records a trace (Python/trace_record.c): the
       observing evaluator's dispatch tests it with the word's observed
       bits, and the normal evaluator never reads it */
    uint8_t trace_recording;
    /* The activation that records, whose frames run in the observing
       evaluator (_PyEval_SwitchesLoop()), or NULL */
    struct _PyEvalActivation *trace_activation;
    /* The recorder and its path log, allocated at the first recording */
    struct _PyTraceRecorder *trace_recorder;
    /* The logs that -X trace_log wrote for this thread */
    int trace_logs;
    /* Frame whose observer callback is running; callback frames themselves
     * are not suspended semantic children of this frame. */
    struct _PyInterpreterFrame *observed_frame;
    /* The frames of this thread that monitoring sent to the switch word
     * (IR_H_SWITCH, _PyEval_SwitchLoop() in Python/ceval.c): the frame's
     * return_pc is the switch word and real is the word it stands for.  An
     * entry is removed when its frame goes on at the switch word, or is
     * unwound or handles an exception; a monitoring change drops the entries
     * of frames no longer on the stack. */
    struct {
        struct _PyEvalSwitch {
            struct _PyInterpreterFrame *frame;
            _PyInstr *real;
        } *items;
        int count;
        int size;
    } eval_switches;

    /* Pending monitoring CALL->C_RETURN/C_RAISE disables for this thread
     * (Python/instrumentation.c). Stored on _PyThreadStateImpl so thread
     * teardown deterministically frees any heap overflow buffer. */
    struct {
        _PyPendingCallDisable inline_entries[_Py_PENDING_CALL_DISABLE_INLINE_CAP];
        _PyPendingCallDisable *heap_entries;
        int count;
        int cap;
    } pending_call_disables;

    /* Owned pre-call (lhs, rhs) operands saved across framed Binary/Add
     * Python dunder calls when either operand lives in a mutable local slot
     * (Python/rop_externs_ops.c). Popped in Binary.Returned/Add.Returned or
     * dropped on exception unwind in Python/ceval.c. */
    struct {
        _PyBinarySavedOperands inline_entries[_Py_BINARY_SAVED_INLINE_CAP];
        _PyBinarySavedOperands *heap_entries;
        int count;
        int cap;
    } binary_saved;

    // Distinguishes between yield and return from PyEval_EvalFrame().
    // See gen_send_ex2() in Objects/genobject.c
    enum {
        GENERATOR_RETURN = 0,
        GENERATOR_YIELD = 1,
    } generator_return_kind;

    /* Only the executing verifier publishes this while holding HEAD_LOCK
     * through recursive tp_traverse calls. A frame-owner hint is not a lock. */
    unsigned int head_locked_frame_walk;

    /* Head of circular linked-list of all tasks which are instances of `asyncio.Task`
       or subclasses of it used in `asyncio.all_tasks`.
    */
    struct llist_node asyncio_tasks_head;
    struct _qsbr_thread_state *qsbr;  // only used by free-threaded build
    struct llist_node mem_free_queue; // delayed free queue

#ifdef WITH_MIMALLOC
    struct _mimalloc_thread_state mimalloc;
#endif

#ifndef Py_GIL_DISABLED
    // The callee-saved registers and stack pointer of the thread when it
    // last released the GIL, for the tracing verifier's scan of its C stack
    // (Python/gc_verify.c).  "valid" is cleared when the thread attaches.
    struct {
        uintptr_t regs[24];
        uintptr_t sp;
        int valid;
    } gc_trace;
#endif

#ifdef Py_GIL_DISABLED
    struct _gc_thread_state gc;
    struct _Py_freelists freelists;
    struct _brc_thread_state brc;
    struct {
        // The per-thread refcounts
        Py_ssize_t *values;

        // Size of the refcounts array.
        Py_ssize_t size;

        // If set, don't use per-thread refcounts
        int is_finalized;
    } refcounts;

    // Index to use to retrieve thread-local bytecode for this thread
    int32_t tlbc_index;

    // When >1, code objects do not immortalize their non-string constants.
    int suppress_co_const_immortalization;

#ifdef Py_STATS
     // per-thread stats, will be merged into interp->pystats_struct
     PyStats *pystats_struct; // allocated by _PyStats_ThreadInit()
#endif

#endif // Py_GIL_DISABLED

#if defined(Py_REF_DEBUG) && defined(Py_GIL_DISABLED)
    Py_ssize_t reftotal;  // this thread's total refcount operations
#endif

    // The functions that the event handlers call (set with
    // c_tracefunc/c_profilefunc, which stay for readers of the public
    // fields): non-NULL if and only if the public one is.
    _Py_valuetracefunc value_tracefunc;
    _Py_valuetracefunc value_profilefunc;

#ifdef Py_GIL_DISABLED
    // gh-144438: Add padding to ensure that the fields above don't share a
    // cache line with other allocations.
    char __padding[_Py_QSBR_CACHE_LINE_SIZE];
#endif
} _PyThreadStateImpl;

#if SIZEOF_VOID_P == 8
/* The cold traversal guard occupies the padding after the return-kind enum. */
static_assert(offsetof(_PyThreadStateImpl, asyncio_tasks_head) ==
              offsetof(_PyThreadStateImpl, generator_return_kind) + 8,
              "cold traversal guard occupies existing padding");
#endif

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TSTATE_H */
