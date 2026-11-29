/* The tracing JIT's interface (pyjit/design/jit.md §6).
 *
 * Recording (§6.2, Python/trace_record.c).  A trace is recorded by the
 * observing evaluator: while a thread's recording bit
 * (_PyThreadStateImpl.trace_recording) is set, that evaluator's dispatch
 * sends every word to observe_word, which calls _PyTrace_RecordWord()
 * before it runs the word.  The recorder writes one entry per word of the
 * recording activation into the thread's path log, and ends recording at
 * the conditions of §6.2: the loop closes at its header, or recording
 * aborts with a cause.  The normal evaluator never reads the bit.
 *
 * The free-threaded build compiles tracing out. */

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

#ifdef __cplusplus
}
#endif
#endif   /* !Py_INTERNAL_TRACE_H */
