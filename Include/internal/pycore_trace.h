#ifndef Py_INTERNAL_TRACE_H
#define Py_INTERNAL_TRACE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_intrusive_list.h"       // _PyListHead, _PyListNode
#include "pycore_structs.h"              // _PyInstr
#include "pycore_interpframe_structs.h"  // _PyInterpreterFrame
#include "pycore_ir.h"              // _PyCodeExec, _PyIRWord
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED, _PyJitCode
#include "pycore_jit_unwind.h"      // _PyJitUnwindEntry
#include "pycore_jit_ir.h"        // _PyJitIR

/* The tracing JIT (jit.md section 6).  Each part of it has a section here.

   The trace manager (Python/trace_manager.c, Python/trace_policy.c,
   Python/trace_tree.c, Python/trace_telemetry.c)

   The method JIT's lowered backedge word (py.Jump.Warm) counts its
   executions in a slot and, when the slot reaches zero, calls the manager
   (_PyTrace_Hot(), from _PyEval_JitTraceHot()).  The manager keeps one
   entry per (code, backedge word) in a table.  An entry is COUNTING until
   the loop is hot, RECORDING while the recorder follows an iteration,
   COMPILED while a trace is linked at the OSR site and BLACKLISTED after the
   fourth abort.  A linked trace is entered through the unit's backedge OSR
   site, which the manager patches; unlinking restores the original site.

   Only the thread that holds the GIL runs a unit or patches one.  A thread
   that released the GIL in a call out of a unit returns after the call
   and reaches the patched gate at its next backedge.  An unlinked trace
   waits on the interpreter's dead list until no thread can be inside it: no
   thread is in a departure window and no activation's running frame is a
   frame of one of the trace's codes (_PyTrace_Reclaim()).

   Tracing is compiled out where the method JIT is (the free-threaded
   build and other platforms): the manager then does nothing. */

/* PYTHON_TRACE (-X trace), honoured only with the method JIT on.  The
 * stress modes (jit.md 6.1, 7) trace as always does and make every exit
 * happen: under exits, every guard of a trace compiled in the mode also
 * fails on a seeded pseudo-random schedule; under deopt, every guard fails
 * the first time it is reached, so each snapshot point that runs exits
 * once.  A forced exit is sound: a guard's snapshot holds whether or not
 * its test fails. */
typedef enum {
    _PyTRACE_OFF,
    _PyTRACE_ON,
    _PyTRACE_ALWAYS,        // every threshold is 1
    _PyTRACE_EXITS,
    _PyTRACE_DEOPT,
} _PyTraceMode;

#define _PyTrace_IsStress(mode) ((mode) >= _PyTRACE_EXITS)

/* Backedges in method-JIT code before a loop is recorded, and exits of a
 * trace before a side trace is recorded: parameters to measure, not to
 * tune per benchmark */
#define _PyTRACE_T_LOOP         500
#define _PyTRACE_T_SIDE         40
/* The fourth abort of a loop blacklists it, as the fourth failed side
 * recording blacklists an exit */
#define _PyTRACE_MAX_ABORTS     4
/* In the default mode, the second abort in a row of a loop at a return
 * blacklists it until its code is re-specialised (a new method unit): a
 * loop that ends before it reaches its header again will do so again, and
 * each recording costs the observing evaluator for a whole iteration.  The
 * causes that repeat, and how, are declared in one table
 * (Python/trace_policy.c). */
#define _PyTRACE_MAX_RETURN_ABORTS 2
/* Side traces of one root, and the depth of a side trace below its root.
 * Default mode uses tighter caps to bound icache and compile-time blowup;
 * test/stress modes (always/exits/deopt) keep wider limits. */
#define _PyTRACE_MAX_SIDES           24
#define _PyTRACE_MAX_SIDE_DEPTH      4
#define _PyTRACE_TEST_MAX_SIDES      100
#define _PyTRACE_TEST_MAX_SIDE_DEPTH 8
/* Global and per-tree trace machine-code byte budgets (default mode;
 * PYTHON_TRACE_CODE_BUDGET overrides the global budget in any mode). */
#define _PyTRACE_CODE_BUDGET         (2 * 1024 * 1024)
#define _PyTRACE_TREE_CODE_BUDGET    (128 * 1024)
/* Exits of a tree to the interpreter/method unit between two looks at its
 * iterations, and the passes of the root's header that each such exit must
 * have earned over the window: a tree below that ratio costs more in exits
 * than its trace saves over the method JIT, and is retired (default mode).
 * Linked exits that stay in compiled code (into a side trace or back to the
 * root) do not count toward thrash. */
#define _PyTRACE_THRASH_WINDOW  256
#define _PyTRACE_THRASH_ITERS   8
/* A retired loop counts again from a threshold twice its last one (the
 * method JIT's warm-up before the next recording), so a loop whose behaviour
 * changed returns to a trace, and one that thrashes costs its recordings
 * once per doubling; the second retirement blacklists it. */
#define _PyTRACE_MAX_RETIREMENTS 2

typedef enum {
    _PyTRACE_COUNTING,
    _PyTRACE_RECORDING,
    _PyTRACE_COMPILED,
    _PyTRACE_BLACKLISTED,
} _PyTraceState;

/* How a recording ended, which is also why a recording failed: the log's
 * status, the cause of _PyTrace_Abort() and the dumps' word (§6.2's table).
 * A closed log fails when the log compiler refuses it (Python/trace_loop.c,
 * its cause in -X trace_dump) or the backend does not compile its trace. */
typedef enum {
    _PyTrace_RECORDING = 0,     /* not ended */
    _PyTrace_CLOSED,            /* the root frame reached the header at depth 0 */
    _PyTrace_ABORT_RETURN,      /* the root frame returned */
    _PyTrace_ABORT_RAISE,       /* an exception was raised in the activation */
    _PyTrace_ABORT_GENERATOR,   /* a switch into or out of a generator frame */
    _PyTrace_ABORT_OBSERVED,    /* a frame of observed code was entered */
    _PyTrace_ABORT_LENGTH,      /* more than _PyTrace_MAX_ENTRIES entries */
    _PyTrace_ABORT_MONITORING,  /* the instrumentation version moved */
    _PyTrace_ABORT_PENDING,     /* a GIL drop request, a signal or a loop switch */
    _PyTrace_ABORT_CASES,       /* more than _PyTrace_CASES case writes in a word */
    _PyTrace_ABORT_LEAVES,      /* a root recording reached a word before its header */
    _PyTrace_ABORT_DECLINED,    /* the recorder did not start */
    _PyTrace_ABORT_REFUSED,     /* the log compiler refused the closed log */
    _PyTrace_ABORT_BACKEND,     /* the backend did not compile its trace */
    _PyTrace_ABORT_FRAME,       /* the trace's frame is over a page (OverflowError) */
    _PyTrace_ABORT_THRASH,      /* default mode: the loop's tree exits more than it iterates */
    _PyTrace_STATUS_COUNT,
} _PyTraceStatus;

typedef enum {
    _PyTRACE_UNLINK_ROOT_DEAD = 0,      // the root code is being freed
    _PyTRACE_UNLINK_INLINED_OBSERVED,   // a code the trace inlines is monitored
    _PyTRACE_UNLINK_SUPERSEDED,         // the root's unit has no such backedge now
    _PyTRACE_UNLINK_EXITS,              // too many exits per entry
    _PyTRACE_UNLINK_HOOKED,             // a PEP 523 hook was installed
    _PyTRACE_UNLINK_EVICT,              // evicted as cold to stay within code budget
    _PyTRACE_UNLINK_ROOT_OBSERVED,      // the root code is monitored
    _PyTRACE_UNLINK_COUNT,
} _PyTraceUnlink;

/* Explicit side-trace lifecycle state of a compiled trace exit
 * (_PyTraceExitInfo.side_state), replacing overloaded side_count == 0. */
typedef enum {
    _PyTRACE_SIDE_INELIGIBLE = 0,       // cannot grow a side trace (kind/depth/cap/budget/off)
    _PyTRACE_SIDE_COUNTING,             // counting down side_count toward a side recording
    _PyTRACE_SIDE_RECORDING,            // side recording currently in flight
    _PyTRACE_SIDE_LINKED,               // linked to a side trace or tree root (info->link != NULL)
    _PyTRACE_SIDE_BLACKLISTED,          // too many aborts or immediate-blacklist cause
    _PyTRACE_SIDE_UNLINKED,             // parent trace's tree was unlinked
    _PyTRACE_SIDE_STATE_COUNT,
} _PyTraceSideState;

/* bits of _PyCodeExec.trace_flags */
#define _PyTRACE_F_RESIDUAL     1   // a callee dominated an aborted log

/* A backedge's counter, in a unit's counter block (never sealed).  The
 * copy decrements count and calls the manager at zero; the manager finds
 * the backedge from word. */
typedef struct {
    int32_t count;
    uint32_t word;                  // the py.Jump.Warm word's index
} _PyTraceSlot;

/* Arch-neutral saved bytes of a patched JIT site (used by _PyJitTarget_*
 * patching hooks in pycore_jit_target.h). */
typedef struct {
    uint8_t bytes[16];
    uint8_t len;
} _PyJitPatchSaved;

/* A backedge OSR site of a compiled method-JIT unit: its counter slot, the
 * trampoline's final jump patch site, the hot backedge gate patched to
 * branch to trampoline when a trace is linked, and the trampoline (which
 * pops the method JIT's native frame and transfers to the trace). */
typedef struct {
    _PyTraceSlot *slot;
    uint8_t *jump;
    uint8_t *gate;
    uint8_t *trampoline;
} _PyTraceSite;

/* The header of a compiled trace, which the backend embeds.  entry is a
 * Py_IR_TAIL_CC function that the copy's backedge jumps to, and that the
 * manager never calls otherwise.  The words of the root code and of every
 * inlined code say which frames can run the trace.  free releases the
 * trace's memory and its references; the manager calls it once no thread
 * can be inside.
 *
 * A linked trace is a node of a tree (jit.md 6.11): a root trace, linked
 * at a backedge copy, and the side traces that grew from hot exits, each
 * entered through its parent's exit and ending with a link to the root.
 * The manager links and unlinks a tree as a whole. */
typedef struct _PyTrace {
    const void *entry;
    void (*free)(struct _PyTrace *trace);
    const _PyIRWord *const *words;
    Py_ssize_t nwords;
    struct _PyTrace *older;         // the dead list
    struct _PyTrace *tree;          // the root of its tree while linked, else NULL
    struct _PyTraceEntry *owner;    // a root while linked: the manager's entry
    struct _PyTrace *sides;         // a root: its side traces, through next_side
    struct _PyTrace *next_side;
    _PyListNode active_node;        // a root: link in mgr->active_roots
    const void *loop_reentry;       // peeled root: secondary entry to trace.Loop, or NULL
    uint64_t peel_deps[_PyJIT_FIELD_WORDS];   // root: heap fields read by invariant peel slice/guards
    uint64_t writes_mask[_PyJIT_FIELD_WORDS]; // side: heap fields written by side trace
    uint64_t peel_slot_reads;       // root: invariant root-frame slots (0..63) read before trace.Loop
    uint64_t slot_writes;           // side: root-frame slots (0..63) written by side trace
    uint16_t nsides;                // a root: the side traces of the tree
    uint8_t depth;                  // 0 for a root; a side trace's parent's + 1
    uint8_t from_peeled;            // side: descends from a peeled exit of its root
    uint8_t has_inlined;            // a root: any trace in the tree has nwords > 1
    uint8_t has_mat_residual;       // a root: loop materializes a frame AND calls call.Native*
    size_t tree_code_bytes;         // a root: live code bytes of root + sides + fast-links
    uint64_t last_iters;            // eviction: completed iterations at last scan
    uint64_t last_exits;            // eviction: linked exits at last scan
    uint64_t evict_epoch;           // eviction: compile/activity epoch
} _PyTrace;

/* Maximum root-local call sites demoted to residual on thrash per loop entry. */
#define _PyTRACE_MAX_RESIDUAL_SITES 4

typedef struct _PyTraceEntry {
    struct _PyTraceEntry *next;     // the table's chain
    struct _PyTraceEntry *code_prev; // per-_PyCodeExec intrusive doubly-linked chain
    struct _PyTraceEntry *code_next;
    _PyCodeExec *exec;
    uint32_t word;                  // the backedge word
    uint32_t header;                // target loop-header word, or UINT32_MAX until hot
    uint8_t state;                  // _PyTraceState
    uint8_t aborts;
    uint8_t return_aborts;          // the aborts in a row at a return
    uint8_t retired;                // the times the thrash rule has unlinked its tree
    uint8_t linked;                 // the copy's jump goes to trace
    uint8_t short_trips;            // consecutive <3-trip samples in pre-filter
    uint8_t nresidual_words;        // root call words demoted to residual on thrash
    uint32_t residual_words[_PyTRACE_MAX_RESIDUAL_SITES];
    int32_t threshold;              // what the slot is armed with
    _PyTrace *trace;
    _PyTraceSite site;              // the current unit's OSR site, or NULL
    _PyJitPatchSaved saved_osr;     // saved OSR site bytes while no trace is linked
    uint32_t tree;                  // the number of the last trace installed, which
                                    // a side recording checks its tree by
} _PyTraceEntry;

/* What the evaluator does after the manager's decision */
typedef enum {
    _PyTRACE_RESUME,                // go on at the target (unit or evaluator)
    _PyTRACE_ENTER,                 // enter the trace
    _PyTRACE_RECORD,                // go on at the target in the observing evaluator
} _PyTraceAction;

/* Per-interpreter state for _PyTrace_TestArm() / _PyTrace_TestDisarm()
 * (Python/trace_exit.c), kept on _PyTraceManager for subinterpreter safety. */
struct _PyCompiledTrace;
typedef struct {
    struct _PyCompiledTrace *trace;
    void *entry_code;               // direct entry code (when gate_slot == NULL)
    void *jump_slot;                // OSR trampoline jump slot (when gate_slot != NULL)
    void *gate_slot;                // OSR gate slot (NULL when arming an entry directly)
    _PyJitPatchSaved saved;
    int armed;
    int entered;
} _PyTraceTestArmed;

typedef struct _PyTraceManager {
    int mode;                       // _PyTraceMode
    int32_t t_loop;
    int32_t t_side;
    uint32_t rng;
    _PyTraceEntry **buckets;
    Py_ssize_t nbuckets;
    Py_ssize_t nentries;
    _PyTrace *dead;                 // unlinked traces that a thread may be in
    _PyListHead active_roots;       // intrusive list of active compiled root trees
    size_t inlined_trees;           // active root trees with has_inlined != 0
    /* The counter slots of every unit of the interpreter: whole pages of
     * the JIT's reservation, which stay read-write so compiled units
     * reach and update them directly */
    struct _PyTraceSlab *slabs;
    _PyTraceSlot *free_slots;
    /* Recordings that failed, by cause (the manager's _PyTrace_Abort()) */
    uint64_t aborts[_PyTrace_STATUS_COUNT];
    /* Trees unlinked, by _PyTraceUnlink cause */
    uint64_t unlinks_by_cause[_PyTRACE_UNLINK_COUNT];
    /* Exits of linked traces: to the method unit (or evaluator), and through a
     * link into a side trace or a tree's root; side traces installed */
    uint64_t exits_to_copy;
    uint64_t exits_linked;
    uint64_t sides_installed;
    /* Unlinked exits from inside an inlined frame (nframes > 1) that returned
     * to the method unit or evaluator */
    uint64_t side_inlined;
    /* Policy & observability */
    uint8_t use_heat_gate;          // gate side recordings on exit-rate heat ratio
    uint8_t use_depth_scale;        // scale side thresholds by depth and peeled duplicates
    uint8_t perf_map;               // -X jit_perf_map / PYTHON_JIT_PERF_MAP / -X perf
    uint8_t dump_summary;           // -X trace_dump=summary
    uint8_t code_budget_explicit;   // PYTHON_TRACE_CODE_BUDGET explicitly configured
    size_t code_budget;             // global live trace code-byte budget
    size_t trace_code_bytes;        // live machine-code bytes across active trees
    size_t trace_code_bytes_peak;   // peak trace_code_bytes
    uint64_t roots_compiled;        // cumulative root traces installed
    uint64_t sides_compiled;        // cumulative side traces installed
    uint64_t trees_unlinked;        // cumulative trees unlinked
    uint64_t trees_evicted;         // cumulative cold trees evicted for budget
    uint64_t evict_epoch;           // monotonic compile/eviction epoch
    uint64_t compile_ns;            // cumulative _PyTrace_Compile() time in ns
    void *summary_retired;          // top retired trees when dump_summary != 0
    _PyTraceTestArmed test_armed;   // per-interpreter test entry arming state
} _PyTraceManager;

/* Whether JIT units and traces write /tmp/perf-PID.map entries: true for
 * -X perf (perf_profiling == 1), -X jit_perf_map, or PYTHON_JIT_PERF_MAP=1. */
extern int _PyJit_PerfMapEnabled(PyInterpreterState *interp);

/* The mode requested by -X trace or PYTHON_TRACE for the current interpreter
 * (before clamping to off when jit=off), for backend stress modes. */
PyAPI_FUNC(_PyTraceMode) _PyTrace_RequestedMode(void);

/* Read -X trace and PYTHON_TRACE into interp->ceval.trace (after the
 * method JIT's mode is known).  An unknown value is an error; with the
 * method JIT off the mode is _PyTRACE_OFF. */
extern PyStatus _PyTrace_InitInterpreter(PyInterpreterState *interp);
extern void _PyTrace_FiniInterpreter(PyInterpreterState *interp);

/* Free the dead traces that no thread can be in (called with the method JIT's
 * reclamation); free all of them at finalization */
extern void _PyTrace_Reclaim(PyInterpreterState *interp);

#ifdef _PY_JIT_SUPPORTED

/* A slot for a backedge OSR site, or NULL if the JIT's memory is exhausted;
 * it is returned when the unit is freed. */
extern _PyTraceSlot *_PyTrace_SlotAlloc(PyInterpreterState *interp);
extern void _PyTrace_SlotFree(PyInterpreterState *interp, _PyTraceSlot *slot);

/* The manager's decision at a hot backedge: slot reached zero in the OSR site
 * of word slot->word of the frame's code.  *trace is set for ENTER. */
extern _PyTraceAction _PyTrace_Hot(PyThreadState *tstate,
                                   struct _PyInterpreterFrame *frame,
                                   _PyInstr *target, _PyTraceSlot *slot,
                                   _PyTrace **trace);

/* The recorder's results: the recording of entry failed with cause (counted
 * in the manager's aborts), or compiled to trace.  A trace is linked at
 * once.  residual, if not NULL, is the code of a callee that dominates the
 * aborted log. */
PyAPI_FUNC(void) _PyTrace_Abort(PyInterpreterState *interp, _PyTraceEntry *entry,
                           _PyTraceStatus cause, _PyCodeExec *residual);
PyAPI_FUNC(int) _PyTrace_Install(PyInterpreterState *interp, _PyTraceEntry *entry,
                            _PyTrace *trace);

/* Withdraw entry's trace (no-op if none): the OSR site is restored and the
 * trace waits for reclamation, recording cause in mgr->unlinks_by_cause. */
PyAPI_FUNC(void) _PyTrace_Unlink(PyInterpreterState *interp, _PyTraceEntry *entry,
                            _PyTraceUnlink cause);

/* Atomic unit-publish transition (Python/jit.c): detaches any previous unit's
 * sites on exec, binds the new unit's sites (re-enabling return-blacklisted
 * entries per policy and re-linking any live trace), and unlinks traces whose
 * backedges no longer exist in the new unit. */
extern void _PyTrace_UnitTransition(PyInterpreterState *interp, _PyCodeExec *exec,
                                    const _PyTraceSite *sites, uint32_t nsites);
extern void _PyTrace_CodeDied(PyInterpreterState *interp, _PyCodeExec *exec);
/* A PEP 523 hook was installed: every trace leaves its entry */
extern void _PyTrace_UnlinkAll(PyInterpreterState *interp);
extern void _PyTrace_CodeObserved(PyInterpreterState *interp, _PyCodeExec *exec);

/* Trace policy helpers (Python/trace_policy.c) */
PyAPI_FUNC(void) _PyTracePolicy_Configure(_PyTraceManager *mgr,
                                          int32_t t_loop, int32_t t_side);
PyAPI_FUNC(const char *) _PyTrace_UnlinkName(int cause);
PyAPI_FUNC(const char *) _PyTrace_SideStateName(int state);
extern _PyTraceStatus _PyTracePolicy_ClassifyCompileError(void);
extern int _PyTracePolicy_CalleeMarkedResidual(PyInterpreterState *interp,
                                               const _PyCodeExec *exec);
extern int _PyTracePolicy_KeepOpaqueUninlinable(PyInterpreterState *interp);
extern int _PyTracePolicy_AllowResidualRetry(PyInterpreterState *interp);
extern int _PyTracePolicy_MaxInlineDepth(PyInterpreterState *interp);
extern int _PyTracePolicy_MaxInlineCodes(PyInterpreterState *interp);
extern int _PyTracePolicy_ShouldInlineCall(PyInterpreterState *interp, int arm,
                                           const _PyIRWord *words,
                                           const _PyInstr *word, int depth);
extern int _PyTracePolicy_ShouldPeel(PyInterpreterState *interp,
                                     uint32_t carry_length, int carry_flushes);
extern void _PyTracePolicy_OnRootUnprofitable(PyInterpreterState *interp,
                                              _PyTraceEntry *entry);

PyAPI_FUNC(_PyTraceEntry *) _PyTrace_Lookup(PyInterpreterState *interp,
                                      _PyCodeExec *exec, uint32_t word);

/* Side traces (jit.md 6.11).  Exit number exit of trace, a node of a linked
 * tree, ran out of its count in _PyTrace_Exit(), which has written its
 * homes: start a side recording at the exit's word.  1 when the recording
 * started (the frame resumes in the observing evaluator); else 0, with the
 * exit's count re-armed, or left at 0 when the tree's limits or the exit's
 * kind forbid a side trace. */
struct _PyCompiledTrace;
struct _PyTraceLog;
PyAPI_FUNC(int) _PyTrace_SideHot(PyThreadState *tstate,
                                 struct _PyInterpreterFrame *const *frames,
                                 uint32_t nframes,
                                 struct _PyCompiledTrace *trace, uint32_t exit);
/* The parent of a side log's recording if its tree is still the one the
 * recording started in and the exit has no link yet, else NULL */
PyAPI_FUNC(struct _PyCompiledTrace *) _PyTrace_SideParent(PyInterpreterState *interp,
                                                        const struct _PyTraceLog *log);
/* The side recording from exit of parent failed with cause: the exit is
 * charged as a loop is (_PyTrace_Abort()), and blacklisted at the fourth */
PyAPI_FUNC(void) _PyTrace_SideAbort(PyInterpreterState *interp,
                                    struct _PyCompiledTrace *parent, uint32_t exit,
                                    _PyTraceStatus cause);
/* Link side, compiled from the side log of exit of parent, into parent's
 * tree: its end exits go to the root, then the parent's exit goes to it */
PyAPI_FUNC(void) _PyTrace_SideInstall(PyInterpreterState *interp,
                                      struct _PyCompiledTrace *parent, uint32_t exit,
                                      struct _PyCompiledTrace *side);

#endif  // _PY_JIT_SUPPORTED

/* Recording (§6.2, Python/trace_record.c).  A trace is recorded by the
 * observing evaluator: while a thread's recording bit
 * (_PyThreadStateImpl.trace_recording) is set, that evaluator's dispatch
 * sends every word to observe_word, which calls _PyTrace_RecordWord()
 * before it runs the word.  The recorder writes one entry per word of the
 * recording activation into the thread's path log, and ends recording at
 * the conditions of §6.2: the loop closes at its header, or recording
 * aborts with a cause.  The normal evaluator never reads the bit.
 *
 * Recording is built wherever the trace manager is, which is where the method
 * JIT is: the free-threaded build and other platforms compile it out. */

#ifdef _PY_JIT_SUPPORTED
#  define _Py_TRACE_RECORDING 1
#else
#  define _Py_TRACE_RECORDING 0
#endif

/* The bounds of a log: entries (§6.2), operands with facts per entry (the
 * generator refuses an arm that logs more), case-trail writes per entry,
 * the inline depth below the root, and distinct codes */
#define _PyTrace_MAX_ENTRIES 2000
#define _PyTrace_FACTS 2
#define _PyTrace_CASES 4
#define _PyTrace_MAX_DEPTH 8
#define _PyTrace_MAX_CODES 16
/* The callee records of a log (_PyTraceLog.callees) */
#define _PyTrace_MAX_CALLEES 16
/* The code of a residual entry whose callee the full table does not hold */
#define _PyTrace_NO_CODE 255
/* The homes whose kinds a side log's entry facts give */
#define _PyTrace_MAX_KINDS 256

/* The tag class of a logged value (pyvalue.md): the word's kind, which a
 * trace guards at a first read of the home */
typedef enum {
    _PyTrace_TAG_ABSENT = 0,    /* an optional operand that the word omits */
    _PyTrace_TAG_NULL,
    _PyTrace_TAG_INT,           /* inline int */
    _PyTrace_TAG_FLOAT,         /* inline float */
    _PyTrace_TAG_INDEX,         /* tagged index */
    _PyTrace_TAG_IMMORTAL,      /* immortal object */
    _PyTrace_TAG_OBJECT,        /* counted object */
} _PyTraceTag;

/* The facts of one operand that the arm's guards test, read before the word
 * runs */
typedef struct {
    uintptr_t type;             /* ob_type of an object (identity only), else 0 */
    uint32_t type_version;      /* its tp_version_tag, or 0 */
    uint8_t operand;            /* the operand's position in its family */
    uint8_t tag;                /* _PyTraceTag */
    uint16_t shape;             /* InlineValues.shape + 1 where the arm guards
                                   a shape and the object has one, else 0 */
    uint32_t versioned;         /* bit f: versioned fact f (of the type at
                                   type_version) holds of the object */
} _PyTraceFact;

/* The frame event of an entry, against the previous entry's frame */
typedef enum {
    _PyTrace_EVENT_NONE = 0,
    _PyTrace_EVENT_ENTER,       /* the first word of a callee entered in place */
    _PyTrace_EVENT_RETURN,      /* the caller's word after its callee returned */
    _PyTrace_EVENT_RESIDUAL,    /* the caller's word after a residual callee ran
                                   unrecorded (§6.6); code names the callee */
} _PyTraceEvent;

/* One word of the path log */
typedef struct {
    uint32_t word;              /* index of the word in its executing copy */
    uint32_t next;              /* the edge: the next entry's word, in its frame */
    uint16_t arm;               /* the handler that ran the word: the installed
                                   arm, or the generic arm after a miss */
    uint8_t event;              /* _PyTraceEvent */
    uint8_t code;               /* the frame's code, an index of the code table;
                                   for RESIDUAL, the residual callee's, or
                                   _PyTrace_NO_CODE when the table is full */
    uint8_t depth;              /* inline depth after the event, 0 = root */
    uint8_t nfacts;
    uint8_t ncases;
    uint8_t missed;             /* the installed arm missed (JUMP_TO_PREDICTED)
                                   and arm, the generic arm, ran the word */
    uint8_t callee;             /* 1 + the index in the log's callees of the
                                   record that stands for the feedback entry
                                   of a generic call word whose log entered
                                   its callee (arm is then the exact arm that
                                   the record describes), else 0 */
    uint8_t cases[_PyTrace_CASES];  /* the case trail (IR_LOG_CASE), in order */
    _PyTraceFact facts[_PyTrace_FACTS];
} _PyTraceLogEntry;

/* The name of operand position of the arm at handler, as a log names a
 * fact's operand: its family operand's, or args[k] for element k of a
 * call's argument list.  buf holds size bytes. */
PyAPI_FUNC(const char *) _PyTrace_FactOperandName(int handler, int position, char *buf,
                                                  size_t size);

/* A code of the log, held by a strong reference from its first entry
 * until the next recording starts or the thread state is cleared */
typedef struct {
    PyCodeObject *code;
    uint32_t func_version;      /* the function's version when entered, or 0 */
} _PyTraceCode;

/* A pre-existing inlined frame (1..side_depth) on the stack when a side
 * recording starts inside an inlined callee: its code index in log->codes,
 * and its caller's waiting call site */
typedef struct {
    uint8_t code;
    uint16_t complete;          /* completion template index, or 0 */
    uint16_t return_slot;       /* caller->return_slot */
    uint32_t call_word;         /* caller's waiting call word */
    uint32_t ret_word;          /* caller's return word (when !complete) */
} _PyTraceSideFrame;

/* The thread's path log: valid from the end of one recording to the start
 * of the next.  A side trace's log (jit.md 6.11) starts at its parent's exit
 * word (at inline depth side_depth) and closes at the root's header; it names
 * the parent trace and exit, the root entry's tree number when it started
 * (the parent is alive while the entry's number is the same), any pre-existing
 * inlined frames side_frames[0..side_depth-1], and the entry facts: the kind
 * (_PyTraceKind) that the parent proves of each listed home at the exit. */
typedef struct _PyTraceLog {
    int status;                 /* _PyTraceStatus */
    uint32_t header;            /* the loop header's word in the root code (code 0) */
    uint32_t backedge;          /* the backedge word that started the recording,
                                   the manager's key of the loop */
    int nentries;
    int ncodes;
    uint8_t side;               /* a side trace's log */
    uint8_t side_depth;         /* initial inline depth (0.._PyTrace_MAX_DEPTH) */
    uint32_t side_exit;
    uint32_t side_tree;
    struct _PyCompiledTrace *side_parent;
    _PyTraceSideFrame side_frames[_PyTrace_MAX_DEPTH];
    int nkinds;
    struct {
        uint16_t slot;
        uint8_t frame;
        uint8_t kind;
    } kinds[_PyTrace_MAX_KINDS];
    _PyTraceCode codes[_PyTrace_MAX_CODES];
    /* The feedback entries that the generic call words with a callee record
     * stand on (_PyTraceLogEntry.callee): what the call's classification
     * (call.ClassifyLogged) made of the callee the word entered */
    int ncallees;
    _PyFbCall callees[_PyTrace_MAX_CALLEES];
    _PyTraceLogEntry entries[_PyTrace_MAX_ENTRIES];
} _PyTraceLog;

/* The exact arm that the generic call word (arm) at word of frame stands for
 * when it enters a callee that the log compiler can inline, with the feedback
 * entry that describes the callee in *entry, or 0 (Python/trace_reduce.c;
 * pure: it only fills *entry) */
extern uint16_t _PyTrace_ClassifyLogged(int arm, _PyInterpreterFrame *frame,
                                        const _PyInstr *word, _PyFbCall *entry);

/* Arm a loop recording that closes at header in frame, for the current
 * activation; backedge is the word of the manager's entry that asks.  0 when armed; -1 when refused (the thread records, the code
 * is observed, no memory), with no exception set.  The caller (the manager's
 * _PyTrace_Hot()) then runs the frame at header in the observing evaluator,
 * by a tail call of _PyEval_EnterObserving(). */
PyAPI_FUNC(int) _PyTrace_StartRecording(PyThreadState *tstate,
                                        _PyInterpreterFrame *frame,
                                        _PyInstr *header, uint32_t backedge);

/* Arm a side recording from materialized stack frames[0..nframes-1] (frames[0]
 * is the root loop frame, frames[nframes-1] resumes at the exit's word), which
 * closes at the root's header at depth 0; backedge is the root entry's word.
 * Returns the log, whose side part the caller (the manager's _PyTrace_SideHot())
 * fills, or NULL when refused as _PyTrace_StartRecording() refuses. */
PyAPI_FUNC(_PyTraceLog *) _PyTrace_StartSide(PyThreadState *tstate,
                                             _PyInterpreterFrame *const *frames,
                                             uint32_t nframes,
                                             _PyInstr *header, uint32_t backedge);

/* The recorder's hook, before the word at next_instr of frame runs in the
 * observing evaluator with the recording bit set.  0 goes on recording or
 * the word is not the recording's; 1 means recording ended at this word
 * (the bit is clear). */
PyAPI_FUNC(int) _PyTrace_RecordWord(PyThreadState *tstate,
                                    _PyInterpreterFrame *frame,
                                    _PyInstr *next_instr);

/* IR_LOG_CASE(k) in the observing evaluator: append case k to the trail of
 * the word that runs, if it is the recording's */
PyAPI_FUNC(void) _PyTrace_LogCase(PyThreadState *tstate, int k);

/* JUMP_TO_PREDICTED(arm) in the observing evaluator, with the recording
 * bit set: the arm the log names for the word that runs missed, and the
 * family's generic arm runs the word.  The log's arm is the arm that ran:
 * the entry names the generic arm, with its case trail and operand facts. */
PyAPI_FUNC(void) _PyTrace_RecordMiss(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                     const _PyInstr *word, int arm);

/* process_error in the observing evaluator, with the recording bit set,
 * after the unwind: a raise in the recording activation aborts, unless a
 * residual callee handled it (handled: a handler was found) */
PyAPI_FUNC(void) _PyTrace_RecordRaise(PyThreadState *tstate, int handled);

/* IR_EXIT in the observing evaluator, with the recording bit set: the end
 * of the recording activation (its root returned to C, or a raise left it)
 * aborts the recording */
PyAPI_FUNC(void) _PyTrace_RecordExit(PyThreadState *tstate);

/* The end of a recording: the log is closed or aborted.  Writes the
 * -X trace_log file and the -X trace_dump lines, then reports the end to
 * the manager: an abort with the log's cause; a closed log is compiled
 * (_PyTrace_CompileLog(), _PyTrace_Compile()) and installed, or aborted
 * with _PyTrace_ABORT_REFUSED or _PyTrace_ABORT_BACKEND. */
extern void _PyTrace_Recorded(PyThreadState *tstate, const _PyTraceLog *log);

/* The thread's last log, or NULL */
PyAPI_FUNC(const _PyTraceLog *) _PyTrace_LastLog(PyThreadState *tstate);

/* The memory of the thread's compilations, which its recorder keeps between
 * them, or NULL (pycore_jit_zone.h) */
struct _PyJitZone;
PyAPI_FUNC(const struct _PyJitZone *) _PyTrace_Zone(PyThreadState *tstate);

/* The name of a status, for dumps and tests */
PyAPI_FUNC(const char *) _PyTrace_StatusName(int status);

/* Write the log's text form (the -X trace_log format) to out */
PyAPI_FUNC(int) _PyTrace_WriteLog(FILE *out, const _PyTraceLog *log);

/* Free the thread's recorder (PyThreadState_Clear) */
extern void _PyTrace_ClearThread(PyThreadState *tstate);

/* Compilation from the log (§6.3, Python/trace_loop.c).  Each logged
 * word's template, generated from its arm's .rop body
 * (Python/generated_trace_templates.h), is expanded with abstract values;
 * every edge the log did not take becomes a guard.  A loop's homes are
 * loaded and their kinds guarded before trace.Loop, and each home the loop
 * writes is carried by a phi whose entry value takes the home's count. */

#ifdef _PY_JIT_SUPPORTED
struct _PyJitIR;
struct _PyJitZone;

/* Why handler's arm is not traceable ("" if it is); *calls is whether it
 * calls a row that runs Python or enters a frame, which the recorder logs as
 * frame events.  A log holding a word of an untraceable arm is refused. */
PyAPI_FUNC(const char *) _PyTrace_TemplateReason(int handler, int *calls);

/* Compile a closed log of a loop with no frame events into a verified
 * trace, or return NULL with the cause in why (no exception is set).  The
 * trace and everything the compilation makes live in zone, until the
 * caller resets it. */
PyAPI_FUNC(struct _PyJitIR *) _PyTrace_CompileLog(struct _PyJitZone *zone,
                                                    const _PyTraceLog *log,
                                                    char *why, size_t size);

/* Write the trace compiled from log: collapsed, one line per log entry
 * with the instructions it gave, or full, one line per instruction with
 * its macro chain (-X trace_dump, -X trace_dump=full) */
PyAPI_FUNC(int) _PyTrace_WriteTrace(FILE *out, const _PyTraceLog *log,
                                    const struct _PyJitIR *ir, int full);

/* The evaluation mode (Python/trace_eval.c): run the template of the word
 * at index word of frame's words on the frame's homes.  0: the word went on
 * to *next; 1: it missed or failed a check, and the family's generic arm
 * runs it; -1: the template could not run it (a row without an out-of-line
 * copy, an exit it does not model), with the cause in why. */
PyAPI_FUNC(int) _PyTrace_EvalTemplate(PyThreadState *tstate,
                                      struct _PyInterpreterFrame *frame, uint32_t word,
                                      uint32_t *next, char *why, size_t size);

/* The most template values a continuation names */
#define _PyTRACE_MAX_CONT_VALUES 128

/* The evaluation mode from inside a word, for a continuation exit
 * (_PyTraceCont, Include/internal/pycore_jit_ir.h): run the template of
 * handler on the word at index word of frame from op (block, op), started
 * as start (_PyTraceContStart) says with the case index and payload, the
 * template value indices[i] being values[i].  A RETURNED start binds payload2,
 * the word at the call's out slot, as the second payload word of an edge
 * that has two.  0: the word went on to
 * *next; 2: it raised at the error entry *entry with origin word *next; 3:
 * the frame's control moved while the word ran, and it goes on at its
 * return_pc (IR_REDIRECT(): after a loop switch, the switch word, which
 * lies in no executing copy); 1 and -1 as for _PyTrace_EvalTemplate(). */
PyAPI_FUNC(int) _PyTrace_EvalContinuation(PyThreadState *tstate,
                                          struct _PyInterpreterFrame *frame, uint32_t word,
                                          int handler, int block, int op, int start,
                                          uint64_t index, uint64_t payload,
                                          uint64_t payload2, const uint16_t *indices, const uint64_t *values,
                                          uint32_t nvalues, uint32_t *next, uint32_t *entry,
                                          char *why, size_t size);
/* Whether the word at index word of code's executing copy is a call word,
 * where a caller of an inlined frame waits: its arm declares an enter exit
 * (the template's enters) */
PyAPI_FUNC(int) _PyTrace_IsCallWord(PyCodeObject *code, uint32_t word);
#endif

/* The backend (§6.8-6.10, Python/trace_ir.c, Python/trace_backend.c,
 * Python/trace_alloc.c, Python/trace_x64.c, Python/trace_exit.c;
 * pycore_jit_target.h) */

#ifdef _PY_JIT_SUPPORTED

struct _PyJitUnit;

/* ---- Compiled traces (Python/trace_backend.c, Python/trace_exit.c) ----

   A compiled trace is machine code in the JIT's code memory: an entry, the
   body, a stub per exit and one exit handler, then its unwind frame.  It is
   entered by a tail call in Py_IR_TAIL_CC with (tstate, frame, next_instr,
   word), and leaves only through its exits: the handler saves the
   registers in an exit state on the trace's frame and calls
   _PyTrace_Exit(), which writes the snapshot's homes and returns the code
   to tail-call.  A trace holds strong references only to the codes it
   inlines; its root code is borrowed, and the root's death unlinks and
   frees it (the trace manager).  Its header is the manager's _PyTrace: the
   entry, the free function, and the ir_words of the root and each inlined
   code, which reclamation compares running frames with. */

/* Where a value is at an exit */
typedef struct {
    uint8_t where;          // _PyJIT_LOC_*
    uint8_t reg;            // GPR or FPR number (pycore_jit_target.h)
    uint16_t spill;         // spill slot, outgoing slot or constant
} _PyJitLoc;

/* _PyJIT_LOC_ARG is a call layout's slot of the outgoing area, [sp + 8 *
 * spill] at the call (pycore_jit_target.h); no value or exit has one.
 * _PyJIT_LOC_CONST is a constant, entry spill of the trace's constants
 * (_PyCompiledTrace.consts): a trace.Const has no register or slot. */
enum { _PyJIT_LOC_NONE, _PyJIT_LOC_GPR, _PyJIT_LOC_FPR, _PyJIT_LOC_SPILL,
       _PyJIT_LOC_ARG, _PyJIT_LOC_CONST };

/* A dirty home an exit writes */
typedef struct {
    uint16_t slot;          // the home's index in its frame's slots
    uint8_t frame;          // its frame: an index in the exit's frames
    uint8_t restore;        // how the value becomes the slot's word
                            // (_PyTraceRestore; never KEEP)
    uint8_t kind;           // the kind of the word written (_PyTraceKind): a
                            // side trace's entry fact
    _PyJitLoc loc;
} _PyTraceExitHome;

/* A continuation exit's start (_PyTraceCont): where its payload and its
 * template values are; a RETURNED start's case and payload are decoded from
 * the parts the call left (_PyTrace_CallOutcome) */
typedef struct {
    uint16_t handler, block, op;
    uint8_t start;          // _PyTraceContStart
    uint8_t ncase;          // CASE: the case
    uint16_t call_op;       // RETURNED: the op called
    _PyJitLoc parts[_PyTRACE_NPARTS];     // RETURNED: where each part is,
                            // or _PyJIT_LOC_NONE
    _PyJitLoc payload;    // CASE: _PyJIT_LOC_NONE if it has none
    _PyJitLoc out;        // RETURNED: the call's out slot's address, whose
                            // word is the second payload, or _PyJIT_LOC_NONE
    uint32_t nvalues;
    uint16_t *index;        // the template values
    _PyJitLoc *values;    // where each is
} _PyTraceExitCont;

/* A frame of an exit's stack.  A real frame's pointer is at frame (the
 * root's is the trace's frame, which the exit has: _PyJIT_LOC_NONE).  A
 * virtual frame (exec not NULL) has none: the exit materializes it under its
 * caller from exec and its function (a home of slot _PyTRACE_SLOT_FUNC), and
 * links the caller to it, which waits at call_word, its result going to
 * return_slot and its return head the word ret_word or, for a completing
 * call, the completion word. */
typedef struct {
    _PyJitLoc frame;
    const struct _PyCodeExec *exec;
    uint32_t call_word, ret_word;
    uint16_t return_slot;
    uint16_t complete;
} _PyTraceExitFrame;

typedef struct {
    uint8_t kind;           // _PyTraceSnapKind
    uint32_t word;          // the innermost frame's word to resume at, or the
                            // raising word
    uint32_t raise_entry;
    uint32_t nframes;       // the snapshot's frames, the root first (1 or more)
    uint32_t nhomes;
    uint32_t nreleases;
    /* The frames, the root first: a real one's pointer, a virtual one's
     * materialization */
    _PyTraceExitFrame *frames;
    _PyTraceExitHome *homes;    // the dirty homes: a committed one is not stored
    _PyJitLoc *releases;
    _PyTraceExitCont *cont;     // CONT
    uint64_t count;         // the exits taken
    /* Linking (jit.md 6.11): the trace the exit goes on in after it has
     * written the homes, or NULL.  A side trace's entry, set when one grows
     * from the exit; for an end exit (trace.Link), the tree root's entry. */
    const void *link;
    /* Direct side-trace linking: patchable head of this exit's stub in
     * trace->code (nop when unlinked, branch to fast_link when fast-linked),
     * and the generated fast-link trampoline (freed with the trace) */
    uint8_t *stub;
    _PyJitCode fast_link;
    /* Side-trace lifecycle state (_PyTraceSideState), countdown until the next
     * side recording while COUNTING, armed threshold, and abort counters */
    int32_t side_count;
    int32_t side_threshold;
    uint8_t side_state;         // _PyTraceSideState
    uint8_t side_aborts;
    uint8_t side_return_aborts; // consecutive RETURN aborts of this exit
    uint8_t end;                // a trace.Link exit
    uint8_t peeled;             // exit is before trace.Loop (peeled prefix / entry guards)
    uint8_t peeled_dup;         // peeled exit duplicating a steady-state exit at the same word
    uint8_t peel_incomplete;    // peeled exit before the last loop-invariant peel guard
} _PyTraceExitInfo;

/* The stress state that the code reads: exits' countdown and PRNG, deopt's
 * byte per exit (taken[nexits]) */
typedef struct {
    uint32_t countdown;
    uint32_t seed;
    uint8_t *taken;
} _PyTraceStress;

/* A compiled trace is one block (PyMem_Raw): this header and its name, the
 * root's words, the exits and their homes, releases and continuations, and
 * the stress state.  _PyCompiledTrace_Free() frees it with its code. */
typedef struct _PyCompiledTrace {
    _PyTrace base;          // entry, free, the words of its codes
    _PyJitCode code;        // hot trace body (in hot RX pool)
    _PyJitCode cold_code;   // cold closes, exit stubs/handler, constants (in cold RX pool)
    _PyJitUnwindEntry unwind;
    PyCodeObject *root;     // borrowed
    PyCodeObject **inlined; // strong: the codes it inlines (in the block)
    _PyFbCall *callees;     // the entries of its observed callees, which its code reads
                            // (_PyJitZone_AllocOwned); the codes in inlined own what
                            // they name.  Freed with the trace.
    uint32_t ninlined;
    uint32_t anchor;        // the word it starts at: a loop's header, a side
                            // trace's first word
    uint32_t out_bytes;     // outgoing call area bytes in the trace's frame
    uint32_t frame_size;    // bytes below the entry's stack pointer
    uint32_t nspills;       // stack spill slots allocated by trace_alloc
    uint32_t code_len;      // exact emitted machine-code bytes (before .eh_frame padding)
    uint32_t nexits;
    _PyTraceExitInfo *exits;
    uint64_t *consts;       // the bits of its constants (_PyJIT_LOC_CONST)
    uint8_t kernel;         // the frameless test form
    /* A root's loop header counts its passes in iterations (a slot inside
     * the JIT's reservation); the manager reads them against the
     * tree's exits (_PyTrace_Exit()).  seen_iters is the count at the last
     * look and window_exits the exits of the tree since. */
    _PyTraceSlot *iterations;
    uint64_t seen_iters;
    uint32_t window_exits;
    uint8_t stress;         // the _PyTraceMode it was compiled under
    _PyTraceStress *stress_state;
    char name[];            // "py::trace:<qualname>:<filename>:<word>"
} _PyCompiledTrace;

extern int _PyTracePolicy_AcceptCompiledRoot(PyInterpreterState *interp,
                                             _PyCompiledTrace *trace,
                                             const _PyJitIR *ir);
extern int _PyTracePolicy_CanLinkMethodExit(const _PyTraceManager *mgr,
                                            const _PyCompiledTrace *trace,
                                            const _PyTraceExitInfo *info);
extern void _PyTrace_AccountExitCode(_PyTraceManager *mgr,
                                     _PyCompiledTrace *trace, size_t added);

/* Secondary loop-reentry entry point helpers for peeled roots (trace_x64.c). */
struct _PyJitCodegen;
extern void _PyTraceTarget_ReentryPrologue(struct _PyJitCodegen *c);
extern void _PyTraceTarget_LoadReentryPhi(struct _PyJitCodegen *c,
                                          uint16_t slot, _PyJitLoc dst,
                                          uint8_t rep, uint8_t own,
                                          uint64_t facts, int fail_label);

/* Compile ir, a verified trace whose root code is root and that starts at
 * word anchor of it (NULL and 0 for a kernel), under the process's stress
 * mode.  Returns NULL with an exception set if the trace does not verify,
 * holds an op that is not lowered, or does not fit the code memory. */
PyAPI_FUNC(_PyCompiledTrace *) _PyTrace_Compile(const _PyJitIR *ir, PyCodeObject *root,
                                                uint32_t anchor);
/* Unregister and free a trace that no thread runs (base.free) */
PyAPI_FUNC(void) _PyCompiledTrace_Free(_PyCompiledTrace *trace);

/* An unlinked exit of trace (root or side): accounts exits_to_copy and, when
 * thrash detection applies (default mode with a live tree), retires the tree
 * at the end of a window if exits outran iterations (_PyTRACE_THRASH_ITERS).
 * Returns 1 when it retired the tree. */
extern int _PyTrace_TreeExit(PyInterpreterState *interp, _PyCompiledTrace *trace);

/* The registers of a trace at an exit, sized by the target
 * (pycore_jit_target.h) */
typedef struct _PyTraceExitState _PyTraceExitState;

/* Exit number exit of trace, from frame (the trace's, the root of the
 * snapshot's frames): write each frame's dirty homes by their restore
 * actions, set the innermost frame's instr_ptr and make it the current
 * frame, close the releases, count the exit, and return the code to
 * tail-call in the innermost frame with state->out_*: the word's entry in
 * its code's unit if the unit is published, else the evaluator
 * (_PyEval_JitDispatch), or for a raise exit the error routine
 * (_PyEval_JitProcessError). */
PyAPI_FUNC(const void *) _PyTrace_Exit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                       _PyCompiledTrace *trace, uint32_t exit,
                                       _PyTraceExitState *state);

/* The zero path of own.Close in a trace: deallocate op; returns whether the
 * finalizer queue has entries, when the trace exits at the close's point
 * for the interpreter to drain (jit.md 6.5).  The deallocation runs no
 * Python: the queue never runs an entry inside a release. */
PyAPI_FUNC(int) _PyTrace_Dealloc(PyObject *op);
/* A row took a case other than the one its trace follows: close payload
 * if the case (index) is in owned, the cases whose payload is an owner.
 * The finalizers that the close queues run at the exit, after the homes
 * are written. */
PyAPI_FUNC(void) _PyTrace_DropPayload(int64_t index, uint64_t payload, uint32_t owned);
/* _PyTrace_DropPayload() of the case that a call of op took, decoded from
 * its result registers r0 and r1 and its result area (a trace's call site) */
PyAPI_FUNC(void) _PyTrace_DropCall(uint64_t r0, uint64_t r1, const uint64_t *area,
                                   uint32_t op, uint32_t owned);
/* own.Dup and own.Close in a build that counts references (Py_REF_DEBUG),
 * where their machine form would not keep the total.  _PyTrace_RefDup gives
 * back its word: the register that held it does not survive the call */
PyAPI_FUNC(uint64_t) _PyTrace_RefDup(uint64_t word);
PyAPI_FUNC(int) _PyTrace_RefClose(uint64_t word);
/* The words of the log compiler's evaluation mode (_PyTrace_EvalTemplate),
 * which holds values as the rows' evaluation adapters take them: a home's
 * word, read or taken, a word written to a home, a known object's address, and
 * the object of an owner word or NULL (_PyValue_ObjectOwnerSteal(), the
 * store of an owner into an owning pointer field) */
PyAPI_FUNC(uint64_t) _PyTrace_HomeWord(const PyValue *home);
PyAPI_FUNC(uint64_t) _PyTrace_TakeHomeWord(struct _PyInterpreterFrame *frame, PyValue *home);
/* The temporaries among the n listed homes of frame (the slots, and
 * whether each is a local) taken and closed in order, with the exception
 * set aside: retire_failed_call over a list of operands */
PyAPI_FUNC(void) _PyTrace_RetireFailed(_PyInterpreterFrame *frame, const uint32_t *slots,
                                       const uint8_t *local, int n);
PyAPI_FUNC(void) _PyTrace_WriteHomeWord(struct _PyInterpreterFrame *frame, PyValue *home,
                                        uint64_t word);
PyAPI_FUNC(uint64_t) _PyTrace_ObjectOfWord(uint64_t word);
PyAPI_FUNC(uint64_t) _PyTrace_OwnedObjectOfWord(uint64_t word);

/* ---- Test entry ------------------------------------------------------- */

/* Make the next run of the backward jump at word jump of exec's unit
 * enter trace once: its copy jumps to _PyTrace_TestEnter, which restores
 * the copy, unpublishes the unit if the JIT is off (so that the trace's
 * exits go to the evaluator), and tail-calls the trace.  -1 if the copy
 * cannot be patched. */
PyAPI_FUNC(int) _PyTrace_TestArm(_PyCompiledTrace *trace, struct _PyJitUnit *unit,
                                 uint32_t jump);
/* Whether the armed trace has been entered, and disarm it */
PyAPI_FUNC(int) _PyTrace_TestDisarm(void);

/* Summary dict of trace manager stats and top active trees (_testinternalcapi) */
PyAPI_FUNC(PyObject *) _PyTrace_Summary(PyInterpreterState *interp);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_H */
