/*
 * Internal Trace-JIT manager, path-log recorder, compiler, and exit contracts,
 * shared between Python/jit/core/jit.c, Python/jit/trace/, and white-box
 * Modules/_testinternalcapi/trace_*.c tests.
 *
 * Defines _PyTraceManager, _PyTraceEntry, _PyTraceLog, and the recording,
 * compilation, evaluation, and test-arming entry points. Keep
 * _PyTraceManager.dead at offset 0 for _PyTrace_HasDead(). Pass-pipeline
 * internals live in jit_trace_pass.h and log-compiler state lives in build.h.
 */

#ifndef Py_JIT_TRACE_API_H
#define Py_JIT_TRACE_API_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_intrusive_list.h"       // _PyListHead, _PyListNode
#include "pycore_interpframe_structs.h"  // _PyInterpreterFrame
#include "pycore_ir.h"                   // _PyCodeExec, _PyIRWord
#include "pycore_jit_memory.h"           // _PY_JIT_SUPPORTED, _PyJitCode
#include "pycore_jit_trace.h"            // runtime facade (_PyTraceMode, _PyTraceAction, ...)
#include "pycore_structs.h"              // _PyInstr
#include "jit_ir.h"                      // _PyJitIR
#include "jit_osr.h"                     // _PyTraceSlot, _PyTraceSite, _PyJitPatchSaved
#include "jit_target.h"                  // _PyJitLoc, _PyTraceExitState
#include "jit_trace_target.h"            // _PyTrace, _PyCompiledTrace, _PyTraceExitInfo

#define _PyTRACE_T_LOOP         500
#define _PyTRACE_T_SIDE         40
#define _PyTRACE_MAX_ABORTS     4
#define _PyTRACE_MAX_RETURN_ABORTS 2
#define _PyTRACE_MAX_SIDES           24
#define _PyTRACE_MAX_SIDE_DEPTH      4
#define _PyTRACE_TEST_MAX_SIDES      100
#define _PyTRACE_TEST_MAX_SIDE_DEPTH 8
#define _PyTRACE_TREE_CODE_BUDGET    (64 * 1024)
#define _PyTRACE_THRASH_ITERS   8
#define _PyTRACE_MAX_RETIREMENTS 2

typedef enum {
    _PyTRACE_COUNTING,
    _PyTRACE_RECORDING,
    _PyTRACE_COMPILED,
    _PyTRACE_BLACKLISTED,
} _PyTraceState;

/* Explicit sub-state when _PyTraceEntry.state == _PyTRACE_BLACKLISTED,
 * separating temporary cooldowns and reprieve-eligible return streaks from
 * permanent blacklists without changing the coarse _PyTraceState values. */
typedef enum {
    _PyTRACE_BL_NONE = 0,               /* state != _PyTRACE_BLACKLISTED */
    _PyTRACE_BL_COOLDOWN_SHORT_TRIP,    /* temporary short-trip resample sleep/probe */
    _PyTRACE_BL_COOLDOWN_THRASH,        /* temporary exponential-backoff thrash cooldown */
    _PyTRACE_BL_RETURN_REPRIEVE,        /* return-streak: bypass live gate, reprieve on republish */
    _PyTRACE_BL_OBSERVED_PAUSED,        /* monitoring abort: re-arm on unobserve */
    _PyTRACE_BL_PERM,                   /* permanently blacklisted: bypass gate & elide site */
} _PyTraceBlacklistState;

/* Explicit root rejection reason: separates temporary dynamic unprofitability
 * (short-trip warmup inputs that may later lengthen) from permanent structural
 * incompatibility or semantic barriers. */
typedef enum {
    _PyTRACE_REJECT_NONE = 0,
    _PyTRACE_REJECT_SHORT_TRIP,        /* temporary: short trip / low mean trip */
    _PyTRACE_REJECT_UNSTABLE_FEEDBACK, /* temporary: unstable feedback */
    _PyTRACE_REJECT_UNSUPPORTED,       /* permanent: generator/yield/mega/fanout/size/abort */
    _PyTRACE_REJECT_SEMANTIC_BARRIER,  /* permanent: 2D buffer opt / method-inlined / thrash */
} _PyTraceRejectReason;

#define _PyTRACE_SHORT_TRIP_MAX_RESAMPLES 3u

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
    _PyTrace_ABORT_FIBER_SWITCH,/* a C stack/fiber switch (e.g. greenlet.switch()) */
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
    uint8_t blacklist_state;        // _PyTraceBlacklistState (non-zero iff _PyTRACE_BLACKLISTED)
    uint8_t aborts;
    uint8_t return_aborts;          // the aborts in a row at a return
    uint8_t observed_aborted;       // aborted due to observed callee/root; re-arm on unobserve
    uint8_t retired;                // the times the thrash rule has unlinked its tree
    uint8_t linked;                 // the copy's jump goes to trace
    uint8_t gate_bypassed;          // the OSR gate is patched to bypass the counter
    uint8_t short_trips;            // consecutive short-trip samples in ForIter pre-filter
    uint8_t short_mean_windows;     // consecutive short mean-trip counting windows
    uint8_t reject_reason;          // _PyTraceRejectReason
    uint8_t temp_resamples;         // temporary-rejection resamples taken
    uint8_t short_trip_probing;     // 1 while running a fresh post-sleep mean-trip probe
    uint8_t nresidual_words;        // root call words demoted to residual on thrash
    uint32_t residual_words[_PyTRACE_MAX_RESIDUAL_SITES];
    int32_t threshold;              // what the slot is armed with
    int32_t armed_count;            // count last written to site.slot->count
    uint32_t window_backedges;      // accumulated backedges in current counting window
    uint32_t window_entries;        // accumulated preheader entries in current counting window
    struct _PyTrace *trace;
    _PyTraceSite site;              // the current unit's OSR site, or NULL
    _PyJitPatchSaved saved_osr;     // saved OSR site bytes while no trace is linked
    uint32_t tree;                  // the number of the last trace installed
} _PyTraceEntry;

typedef struct {
    struct _PyCompiledTrace *trace;
    void *entry_code;               // direct entry code (when gate_slot == NULL)
    void *jump_slot;                // OSR trampoline jump slot (when gate_slot != NULL)
    void *gate_slot;                // OSR gate slot (NULL when arming an entry directly)
    _PyJitPatchSaved saved;
    int armed;
    int entered;
} _PyTraceTestArmed;

/* Opaque Trace-JIT manager state; concrete layout lives in private
 * trace/manager_impl.h (owned by trace/{manager,policy,tree,telemetry}.c).
 * Offset 0 is pinned to `struct _PyTrace *dead` for _PyTrace_HasDead(). */
typedef struct _PyTraceManager _PyTraceManager;

#ifdef _PY_JIT_SUPPORTED

/* Manager lifecycle & unit integration (called by core/jit.c & _testinternalcapi) */
PyAPI_FUNC(void) _PyTrace_Abort(PyInterpreterState *interp, _PyTraceEntry *entry,
                                _PyTraceStatus cause, _PyCodeExec *residual);
PyAPI_FUNC(int) _PyTrace_Install(PyInterpreterState *interp, _PyTraceEntry *entry,
                                 _PyTrace *trace);
PyAPI_FUNC(void) _PyTrace_Unlink(PyInterpreterState *interp, _PyTraceEntry *entry,
                                 _PyTraceUnlink cause);
extern void _PyTrace_UnitTransition(PyInterpreterState *interp, _PyCodeExec *exec,
                                    const _PyTraceSite *sites, uint32_t nsites);
extern void _PyTrace_CodeDied(PyInterpreterState *interp, _PyCodeExec *exec);

PyAPI_FUNC(void) _PyTracePolicy_Configure(_PyTraceManager *mgr,
                                          int32_t t_loop, int32_t t_side);
PyAPI_FUNC(int) _PyTracePolicy_LoopStaticallyDeclined(
    const PyInterpreterState *interp, const _PyCodeExec *exec,
    uint32_t header_word, uint32_t backedge_word);
PyAPI_FUNC(const char *) _PyTrace_UnlinkName(int cause);
PyAPI_FUNC(const char *) _PyTrace_SideStateName(int state);
PyAPI_FUNC(_PyTraceEntry *) _PyTrace_Lookup(PyInterpreterState *interp,
                                            _PyCodeExec *exec, uint32_t word);
PyAPI_FUNC(int) _PyTrace_Mode(const _PyTraceManager *mgr);
PyAPI_FUNC(void) _PyTrace_GetInfo(const _PyTraceManager *mgr, int *mode,
                                  int32_t *t_loop, Py_ssize_t *dead);
PyAPI_FUNC(void) _PyTrace_GetSideStats(const _PyTraceManager *mgr,
                                       uint64_t *exits_to_copy,
                                       uint64_t *exits_linked,
                                       uint64_t *sides_installed,
                                       uint64_t *side_inlined);
PyAPI_FUNC(uint64_t) _PyTrace_GetAbortCount(const _PyTraceManager *mgr, int cause);
PyAPI_FUNC(_PyTraceEntry *) _PyTrace_FindBestLinked(PyInterpreterState *interp,
                                                    _PyCodeExec *exec);
typedef int (*_PyTraceEntryVisitFn)(const _PyTraceEntry *entry, void *ctx);
PyAPI_FUNC(int) _PyTrace_ForEachEntry(PyInterpreterState *interp,
                                      _PyCodeExec *exec,
                                      _PyTraceEntryVisitFn visit, void *ctx);

struct _PyTraceLog;
PyAPI_FUNC(int) _PyTrace_SideHot(PyThreadState *tstate,
                                 struct _PyInterpreterFrame *const *frames,
                                 uint32_t nframes,
                                 struct _PyCompiledTrace *trace, uint32_t exit);
PyAPI_FUNC(struct _PyCompiledTrace *) _PyTrace_SideParent(PyInterpreterState *interp,
                                                          const struct _PyTraceLog *log);
PyAPI_FUNC(void) _PyTrace_SideAbort(PyInterpreterState *interp,
                                    struct _PyCompiledTrace *parent, uint32_t exit,
                                    _PyTraceStatus cause);
PyAPI_FUNC(void) _PyTrace_SideInstall(PyInterpreterState *interp,
                                      struct _PyCompiledTrace *parent, uint32_t exit,
                                      struct _PyCompiledTrace *side);

#endif  // _PY_JIT_SUPPORTED

/* Path log definitions */
#define _PyTrace_MAX_ENTRIES 2000
#define _PyTrace_FACTS 2
#define _PyTrace_CASES 4
#define _PyTrace_MAX_DEPTH _PyJIT_MAX_FRAME_DEPTH
#define _PyTrace_MAX_CODES 16
#define _PyTrace_MAX_CALLEES 16
#define _PyTrace_NO_CODE 255
#define _PyTrace_MAX_KINDS 256

typedef enum {
    _PyTrace_TAG_ABSENT = 0,
    _PyTrace_TAG_NULL,
    _PyTrace_TAG_INT,
    _PyTrace_TAG_FLOAT,
    _PyTrace_TAG_INDEX,
    _PyTrace_TAG_IMMORTAL,
    _PyTrace_TAG_OBJECT,
} _PyTraceTag;

/* Auxiliary per-type logged hints in _PyTraceFact.aux (0 = none). */
enum {
    _PyTrace_AUX_NONE      = 0,
    _PyTrace_AUX_ASCII_STR = 1,  /* PyUnicode_Type: compact ASCII */
    _PyTrace_AUX_MV_F64    = 1,  /* PyMemoryView_Type: 'd' (8B) */
    _PyTrace_AUX_MV_I64    = 2,  /* PyMemoryView_Type: 'q'/'l' (8B) */
    _PyTrace_AUX_MV_I32    = 3,  /* PyMemoryView_Type: 'i' (4B) */
    _PyTrace_AUX_MV_U8     = 4,  /* PyMemoryView_Type: 'B' (1B) */
};

/* Type metadata flags in _PyTraceFact.type_flags (0 = none). */
enum {
    _PyTrace_TF_NONE          = 0,
    _PyTrace_TF_STATIC        = 1u << 0, /* immortal static type, never freed */
    _PyTrace_TF_DICT_SUBCLASS = 1u << 1, /* non-exact dict subclass */
};

typedef struct {
    uintptr_t type;
    uint32_t type_version;
    uint8_t operand;
    uint8_t tag;
    uint16_t shape;
    uint32_t versioned;
    uint8_t aux;
    uint8_t type_flags;
} _PyTraceFact;

typedef enum {
    _PyTrace_EVENT_NONE = 0,
    _PyTrace_EVENT_ENTER,
    _PyTrace_EVENT_RETURN,
    _PyTrace_EVENT_RESIDUAL,
} _PyTraceEvent;

typedef struct {
    uint32_t word;
    uint32_t next;
    uint16_t arm;
    uint8_t event;
    uint8_t code;
    uint8_t depth;
    uint8_t nfacts;
    uint8_t ncases;
    uint8_t missed;
    uint8_t callee;
    uint8_t cases[_PyTrace_CASES];
    _PyTraceFact facts[_PyTrace_FACTS];
} _PyTraceLogEntry;

PyAPI_FUNC(const char *) _PyTrace_FactOperandName(int handler, int position,
                                                  char *buf, size_t size);

typedef struct {
    PyCodeObject *code;
    uint32_t func_version;
} _PyTraceCode;

typedef struct {
    uint8_t code;
    uint16_t complete;
    uint16_t return_slot;
    uint32_t call_word;
    uint32_t ret_word;
} _PyTraceSideFrame;

typedef struct _PyTraceLog {
    int status;                 /* _PyTraceStatus */
    uint32_t header;
    uint32_t backedge;
    uint64_t record_ns;         /* monotonic recording duration in nanoseconds */
    int nentries;
    int ncodes;
    uint8_t side;
    uint8_t side_depth;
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
    int ncallees;
    _PyFbCall callees[_PyTrace_MAX_CALLEES];
    _PyTraceLogEntry entries[_PyTrace_MAX_ENTRIES];
} _PyTraceLog;

PyAPI_FUNC(int) _PyTrace_StartRecording(PyThreadState *tstate,
                                        _PyInterpreterFrame *frame,
                                        _PyInstr *header, uint32_t backedge);
PyAPI_FUNC(_PyTraceLog *) _PyTrace_StartSide(PyThreadState *tstate,
                                             _PyInterpreterFrame *const *frames,
                                             uint32_t nframes,
                                             _PyInstr *header, uint32_t backedge);
PyAPI_FUNC(const _PyTraceLog *) _PyTrace_LastLog(PyThreadState *tstate);
struct _PyJitZone;
PyAPI_FUNC(const struct _PyJitZone *) _PyTrace_Zone(PyThreadState *tstate);
PyAPI_FUNC(const char *) _PyTrace_StatusName(int status);
PyAPI_FUNC(int) _PyTrace_WriteLog(FILE *out, const _PyTraceLog *log);

#ifdef _PY_JIT_SUPPORTED
struct _PyJitIR;
struct _PyJitZone;
struct _PyJitUnit;

PyAPI_FUNC(const char *) _PyTrace_TemplateReason(int handler, int *calls);
PyAPI_FUNC(struct _PyJitIR *) _PyTrace_CompileLog(struct _PyJitZone *zone,
                                                  const _PyTraceLog *log,
                                                  char *why, size_t size);
PyAPI_FUNC(struct _PyJitIR *) _PyTrace_CompileLogEx(struct _PyJitZone *zone,
                                                    const _PyTraceLog *log,
                                                    int record_macros,
                                                    char *why, size_t size);
PyAPI_FUNC(int) _PyTrace_WriteTrace(FILE *out, const _PyTraceLog *log,
                                    const struct _PyJitIR *ir, int full);
PyAPI_FUNC(int) _PyTrace_EvalTemplate(PyThreadState *tstate,
                                      struct _PyInterpreterFrame *frame,
                                      uint32_t word, uint32_t *next,
                                      char *why, size_t size);

#define _PyTRACE_MAX_CONT_VALUES 128

PyAPI_FUNC(int) _PyTrace_EvalContinuation(PyThreadState *tstate,
                                          struct _PyInterpreterFrame *frame,
                                          uint32_t word, int handler, int block,
                                          int op, int start, uint64_t index,
                                          uint64_t payload, uint64_t payload2,
                                          const uint16_t *indices,
                                          const uint64_t *values,
                                          uint32_t nvalues, uint32_t *next,
                                          uint32_t *entry, char *why,
                                          size_t size);

/* Evaluation-mode word helpers */
PyAPI_FUNC(uint64_t) _PyTrace_HomeWord(const PyValue *home);
PyAPI_FUNC(uint64_t) _PyTrace_TakeHomeWord(struct _PyInterpreterFrame *frame,
                                           PyValue *home);
PyAPI_FUNC(void) _PyTrace_RetireFailed(_PyInterpreterFrame *frame,
                                       const uint32_t *slots,
                                       const uint8_t *local, int n);
PyAPI_FUNC(void) _PyTrace_WriteHomeWord(struct _PyInterpreterFrame *frame,
                                        PyValue *home, uint64_t word);
PyAPI_FUNC(uint64_t) _PyTrace_ObjectOfWord(uint64_t word);
PyAPI_FUNC(uint64_t) _PyTrace_OwnedObjectOfWord(uint64_t word);

/* Test entry & summary hooks */
PyAPI_FUNC(int) _PyTrace_TestArm(_PyCompiledTrace *trace,
                                 struct _PyJitUnit *unit, uint32_t jump);
PyAPI_FUNC(int) _PyTrace_TestDisarm(void);
PyAPI_FUNC(PyObject *) _PyTrace_Summary(PyInterpreterState *interp);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TRACE_API_H */
