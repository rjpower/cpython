#ifndef Py_INTERNAL_TRACE_H
#define Py_INTERNAL_TRACE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_structs.h"              // _PyInstr
#include "pycore_interpframe_structs.h"  // _PyInterpreterFrame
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

/* Recording (§6.2, Python/trace_record.c).  A trace is recorded by the
 * observing evaluator: while a thread's recording bit
 * (_PyThreadStateImpl.trace_recording) is set, that evaluator's dispatch
 * sends every word to observe_word, which calls _PyTrace_RecordWord()
 * before it runs the word.  The recorder writes one entry per word of the
 * recording activation into the thread's path log, and ends recording at
 * the conditions of §6.2: the loop closes at its header, or recording
 * aborts with a cause.  The normal evaluator never reads the bit.
 *
 * The free-threaded build compiles recording out. */

#ifndef Py_GIL_DISABLED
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
/* The code of a residual entry whose callee the full table does not hold */
#define _PyTrace_NO_CODE 255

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
    uint16_t arm;               /* the handler installed when the word ran */
    uint8_t event;              /* _PyTraceEvent */
    uint8_t code;               /* the frame's code, an index of the code table;
                                   for RESIDUAL, the residual callee's, or
                                   _PyTrace_NO_CODE when the table is full */
    uint8_t depth;              /* inline depth after the event, 0 = root */
    uint8_t nfacts;
    uint8_t ncases;
    uint8_t cases[_PyTrace_CASES];  /* the case trail (IR_LOG_CASE), in order */
    _PyTraceFact facts[_PyTrace_FACTS];
} _PyTraceLogEntry;

/* How recording ended (§6.2's table) */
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
    _PyTrace_ABORT_TEMPLATE,    /* a word whose arm has no traceable template */
    _PyTrace_STATUS_COUNT,
} _PyTraceStatus;

/* A code of the log, held by a strong reference from its first entry
 * until the next recording starts or the thread state is cleared */
typedef struct {
    PyCodeObject *code;
    uint32_t func_version;      /* the function's version when entered, or 0 */
} _PyTraceCode;

/* The thread's path log: valid from the end of one recording to the start
 * of the next */
typedef struct {
    int status;                 /* _PyTraceStatus */
    uint32_t header;            /* the loop header's word in the root code (code 0) */
    int nentries;
    int ncodes;
    _PyTraceCode codes[_PyTrace_MAX_CODES];
    _PyTraceLogEntry entries[_PyTrace_MAX_ENTRIES];
} _PyTraceLog;

/* Arm a loop recording that closes at header in frame, for the current
 * activation.  0 when armed; -1 when refused (the thread records, the code
 * is observed, no memory), with no exception set.  The caller then runs the
 * frame at header in the observing evaluator: a tail call of
 * _PyEval_EnterObserving(), or _PyEval_SwitchAt() from a poll. */
PyAPI_FUNC(int) _PyTrace_StartRecording(PyThreadState *tstate,
                                        _PyInterpreterFrame *frame,
                                        _PyInstr *header);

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

/* process_error in the observing evaluator, with the recording bit set,
 * after the unwind: a raise in the recording activation aborts, unless a
 * residual callee handled it (handled: a handler was found) */
PyAPI_FUNC(void) _PyTrace_RecordRaise(PyThreadState *tstate, int handled);

/* IR_EXIT in the observing evaluator, with the recording bit set: the end
 * of the recording activation (its root returned to C, or a raise left it)
 * aborts the recording */
PyAPI_FUNC(void) _PyTrace_RecordExit(PyThreadState *tstate);

/* The end of a recording: the log is closed or aborted.  Writes the
 * -X trace_log file and the -X trace_dump lines. */
extern void _PyTrace_Recorded(PyThreadState *tstate, const _PyTraceLog *log);

/* The test trigger: the next backward Jump.Poll or Jump.Warm that polls on
 * this thread starts a recording at its target (_PyRop_HandlePoll()).
 * Posts the request through the loop-switch bit, which costs the normal
 * path nothing. */
PyAPI_FUNC(void) _PyTrace_RequestRecording(PyThreadState *tstate);

/* The poll's part of the trigger, when a request is pending: 1 when the
 * poll at site is a backward jump's and recording is armed at its target,
 * *header, where the poll sends the frame through the switch word; 0
 * otherwise, with the request and the loop-switch bit posted again */
PyAPI_FUNC(int) _PyTrace_ServeRequest(PyThreadState *tstate,
                                      _PyInterpreterFrame *frame,
                                      _PyInstr *site, _PyInstr **header);

/* The thread's last log, or NULL */
PyAPI_FUNC(const _PyTraceLog *) _PyTrace_LastLog(PyThreadState *tstate);

/* The name of a status, for dumps and tests */
PyAPI_FUNC(const char *) _PyTrace_StatusName(int status);

/* Write the log's text form (the -X trace_log format) to out */
PyAPI_FUNC(int) _PyTrace_WriteLog(FILE *out, const _PyTraceLog *log);

/* Free the thread's recorder (PyThreadState_Clear) */
extern void _PyTrace_ClearThread(PyThreadState *tstate);

/* Compilation from the log (§6.3, Python/trace_compile.c).  Each logged
 * word's template, generated from its arm's .rop body
 * (Python/generated_trace_templates.h), is expanded with abstract values;
 * every edge the log did not take becomes a guard.  A loop's homes are
 * loaded and their kinds guarded before trace.Loop, and each home the loop
 * writes is carried by a phi whose entry value takes the home's count. */

/* Whether the recorder logs a word that handler runs: its template is
 * traceable, it is a generic arm with candidates, or it calls Python, whose
 * frames the recorder logs as events.  Recording aborts at any other word
 * (_PyTrace_ABORT_TEMPLATE). */
PyAPI_FUNC(int) _PyTrace_Recordable(int handler);

#ifdef _PY_JIT_SUPPORTED
struct _PyTraceIR;

/* Why handler's arm is not traceable ("" if it is) */
PyAPI_FUNC(const char *) _PyTrace_TemplateReason(int handler);

/* Compile a closed log of a loop with no frame events into a verified
 * trace, or return NULL with the cause in why (no exception is set) */
PyAPI_FUNC(struct _PyTraceIR *) _PyTrace_CompileLog(PyThreadState *tstate,
                                                    const _PyTraceLog *log,
                                                    char *why, size_t size);

/* Write the trace compiled from log: collapsed, one line per log entry
 * with the instructions it gave, or full, one line per instruction with
 * its macro chain (-X trace_dump, -X trace_dump=full) */
PyAPI_FUNC(int) _PyTrace_WriteTrace(FILE *out, const _PyTraceLog *log,
                                    const struct _PyTraceIR *ir, int full);

/* The evaluation mode: run the template of the word at index word of
 * frame's words on the frame's homes.  0: the word went on to *next; 1: it
 * missed or failed a check, and the family's generic arm runs it; -1: the
 * template could not run it (a row without an out-of-line copy, an exit it
 * does not model), with the cause in why. */
PyAPI_FUNC(int) _PyTrace_EvalTemplate(PyThreadState *tstate,
                                      struct _PyInterpreterFrame *frame, uint32_t word,
                                      uint32_t *next, char *why, size_t size);
#endif

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_H */
