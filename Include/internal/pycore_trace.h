#ifndef Py_INTERNAL_TRACE_H
#define Py_INTERNAL_TRACE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_ir.h"              // _PyCodeExec, _PyIRWord
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED

/* The tracing JIT (jit.md section 6).  Each part of it has a section here.

   The trace manager (Python/trace_manager.c)

   The baseline's copy of a backedge word (py.Jump.Warm) counts its
   executions in a slot and, when the slot reaches zero, calls the manager
   (_PyTrace_Hot(), from _PyEval_JitTraceHot()).  The manager keeps one
   entry per (code, backedge word) in a table.  An entry is COUNTING until
   the loop is hot, RECORDING while the recorder follows an iteration,
   COMPILED while a trace is linked at the copy and BLACKLISTED after the
   fourth abort.  A linked trace is entered through the copy's backedge
   jump, which the manager rewrites; unlinking writes the original target
   back.

   Only the thread that holds the GIL runs a copy or patches one.  A thread
   that released the GIL in a call out of the copy returns after the call
   and reaches the patched jump at its next backedge.  An unlinked trace
   waits on the interpreter's dead list until no thread can be inside it: no
   thread is in a departure window and no activation's running frame is a
   frame of one of the trace's codes (_PyTrace_Reclaim()).

   Tracing is compiled out where the baseline JIT is (the free-threaded
   build and other platforms): the manager then does nothing. */

/* PYTHON_TRACE (-X trace), honoured only with the baseline JIT on */
enum {
    _PyTRACE_OFF,
    _PyTRACE_ON,
    _PyTRACE_ALWAYS,        // every threshold is 1
};

/* Backedges in baseline code before a loop is recorded, and exits of a
 * trace before a side trace is recorded: parameters to measure, not to
 * tune per benchmark */
#define _PyTRACE_T_LOOP         500
#define _PyTRACE_T_SIDE         20
/* The fourth abort of a loop blacklists it */
#define _PyTRACE_MAX_ABORTS     4

typedef enum {
    _PyTRACE_COUNTING,
    _PyTRACE_RECORDING,
    _PyTRACE_COMPILED,
    _PyTRACE_BLACKLISTED,
} _PyTraceState;

/* Why a recording or a trace ended unsuccessfully or was withdrawn */
typedef enum {
    _PyTRACE_ABORT_DECLINED,    // the recorder did not start
    _PyTRACE_ABORT_RECORDING,   // the recorder gave up (its own causes)
} _PyTraceAbort;

typedef enum {
    _PyTRACE_UNLINK_ROOT_DEAD,          // the root code is being freed
    _PyTRACE_UNLINK_INLINED_OBSERVED,   // a code the trace inlines is monitored
    _PyTRACE_UNLINK_SUPERSEDED,         // the root's unit has no such backedge now
    _PyTRACE_UNLINK_EXITS,              // too many exits per entry
} _PyTraceUnlink;

/* bits of _PyCodeExec.trace_flags */
#define _PyTRACE_F_RESIDUAL     1   // a callee dominated an aborted log

/* A backedge's counter, in a unit's counter block (never sealed).  The
 * copy decrements count and calls the manager at zero; the manager finds
 * the backedge from word. */
typedef struct {
    int32_t count;
    uint32_t word;                  // the py.Jump.Warm word's index
} _PyTraceSlot;

/* A backedge copy of a unit: its slot and the rel32 field of the copy's
 * final jump to the target's copy */
typedef struct {
    _PyTraceSlot *slot;
    uint8_t *jump;
} _PyTraceSite;

/* The header of a compiled trace, which the backend embeds.  entry is a
 * Py_IR_TAIL_CC function that the copy's backedge jumps to, and that the
 * manager never calls otherwise.  The words of the root code and of every
 * inlined code say which frames can run the trace.  free releases the
 * trace's memory and its references; the manager calls it once no thread
 * can be inside. */
typedef struct _PyTrace {
    const void *entry;
    void (*free)(struct _PyTrace *trace);
    const _PyIRWord *const *words;
    Py_ssize_t nwords;
    struct _PyTrace *older;         // the dead list
} _PyTrace;

typedef struct _PyTraceEntry {
    struct _PyTraceEntry *next;     // the table's chain
    _PyCodeExec *exec;
    uint32_t word;                  // the backedge word
    uint8_t state;                  // _PyTraceState
    uint8_t aborts;
    uint8_t linked;                 // the copy's jump goes to trace
    int32_t threshold;              // what the slot is armed with
    _PyTrace *trace;
    _PyTraceSite site;              // the current unit's copy, or NULL
    int32_t plain_rel;              // the jump's rel32 while no trace is linked
} _PyTraceEntry;

/* What the evaluator does after the manager's decision */
typedef enum {
    _PyTRACE_RESUME,                // go on at the target (unit or evaluator)
    _PyTRACE_ENTER,                 // enter the trace
    _PyTRACE_RECORD,                // go on at the target in the observing evaluator
} _PyTraceAction;

/* Start recording the loop at target: set the thread's recording bit and
 * return 1, or return 0 to decline.  Unit TR provides it; until then
 * tests set it. */
typedef int (*_PyTraceStartFn)(PyThreadState *tstate,
                               struct _PyInterpreterFrame *frame,
                               _PyInstr *target, _PyTraceEntry *entry);

typedef struct _PyTraceManager {
    int mode;                       // _PyTRACE_*
    int32_t t_loop;
    int32_t t_side;
    uint32_t rng;
    _PyTraceStartFn start;
    _PyTraceEntry **buckets;
    Py_ssize_t nbuckets;
    Py_ssize_t nentries;
    _PyTrace *dead;                 // unlinked traces that a thread may be in
    /* The counter slots of every unit of the interpreter: whole pages of
     * the JIT's reservation, which stay read-write so that the copies
     * reach and write them by rel32 */
    struct _PyTraceSlab *slabs;
    _PyTraceSlot *free_slots;
} _PyTraceManager;

/* Read -X trace and PYTHON_TRACE into interp->ceval.trace (after the
 * baseline's mode is known).  An unknown value is an error; with the
 * baseline off the mode is _PyTRACE_OFF. */
extern PyStatus _PyTrace_InitInterpreter(PyInterpreterState *interp);
extern void _PyTrace_FiniInterpreter(PyInterpreterState *interp);

/* Free the dead traces that no thread can be in (called with the baseline's
 * reclamation); free all of them at finalization */
extern void _PyTrace_Reclaim(PyInterpreterState *interp);

#ifdef _PY_JIT_SUPPORTED

/* A slot for a backedge copy, or NULL if the JIT's memory is exhausted; it
 * is returned when the copy's unit is freed. */
extern _PyTraceSlot *_PyTrace_SlotAlloc(PyInterpreterState *interp);
extern void _PyTrace_SlotFree(PyInterpreterState *interp, _PyTraceSlot *slot);

/* The manager's decision at a hot backedge: slot reached zero in the copy
 * of word slot->word of the frame's code.  *trace is set for ENTER. */
extern _PyTraceAction _PyTrace_Hot(PyThreadState *tstate,
                                   struct _PyInterpreterFrame *frame,
                                   _PyInstr *target, _PyTraceSlot *slot,
                                   _PyTrace **trace);

/* The recorder's results: the recording of entry failed, or compiled to
 * trace.  A trace is linked at once.  residual, if not NULL, is the code
 * of a callee that dominates the aborted log. */
PyAPI_FUNC(void) _PyTrace_Abort(PyInterpreterState *interp, _PyTraceEntry *entry,
                           _PyTraceAbort cause, _PyCodeExec *residual);
PyAPI_FUNC(int) _PyTrace_Install(PyInterpreterState *interp, _PyTraceEntry *entry,
                            _PyTrace *trace);

/* Withdraw entry's trace (no-op if none): the copy's jump goes back to the
 * target and the trace waits for reclamation */
PyAPI_FUNC(void) _PyTrace_Unlink(PyInterpreterState *interp, _PyTraceEntry *entry,
                            _PyTraceUnlink cause);

/* The baseline's events (Python/jit.c) */
extern void _PyTrace_UnitPublished(PyInterpreterState *interp, _PyCodeExec *exec,
                                   const _PyTraceSite *sites, uint32_t nsites);
extern void _PyTrace_UnitSuperseded(PyInterpreterState *interp, _PyCodeExec *exec);
/* After the superseding unit's _PyTrace_UnitPublished() */
extern void _PyTrace_UnitBound(PyInterpreterState *interp, _PyCodeExec *exec);
extern void _PyTrace_CodeDied(PyInterpreterState *interp, _PyCodeExec *exec);
extern void _PyTrace_CodeObserved(PyInterpreterState *interp, _PyCodeExec *exec);

PyAPI_FUNC(_PyTraceEntry *) _PyTrace_Lookup(PyInterpreterState *interp,
                                      _PyCodeExec *exec, uint32_t word);

/* The null trace: counts its entries, then goes on at the target as an
 * exit does.  For tests, until the backend lands. */
PyAPI_FUNC(const void *) _PyTrace_NullEntryFn(void);
PyAPI_FUNC(uint64_t) _PyTrace_NullEntries(void);

#endif  // _PY_JIT_SUPPORTED

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_H */
