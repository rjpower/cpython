#ifndef Py_INTERNAL_TRACE_H
#define Py_INTERNAL_TRACE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED, _PyJitCode
#include "pycore_structs.h"         // _PyInstr
#include "pycore_typedefs.h"        // _PyInterpreterFrame
#include "pycore_jit_unwind.h"      // _PyJitUnwindEntry
#include "pycore_trace_ir.h"        // _PyTraceIR

/* The tracing JIT (pyjit/design/jit.md section 6). */

/* ---- Modes ------------------------------------------------------------

   PYTHON_TRACE: off, on and always (the trace manager's), and the two
   stress modes of the backend, which make every exit happen (jit.md 6.1,
   7).  Under exits, every guard of a trace compiled in the mode also fails
   on a seeded pseudo-random schedule; under deopt, every guard fails the
   first time it is reached, so each snapshot point that runs exits once.
   A forced exit is sound: a guard's snapshot holds whether or not its test
   fails. */
typedef enum {
    _PyTRACE_MODE_OFF,
    _PyTRACE_MODE_ON,
    _PyTRACE_MODE_ALWAYS,
    _PyTRACE_MODE_EXITS,
    _PyTRACE_MODE_DEOPT,
} _PyTraceMode;

/* The stress mode that PYTHON_TRACE names: _PyTRACE_MODE_EXITS,
 * _PyTRACE_MODE_DEOPT, or _PyTRACE_MODE_OFF for any other value.  Read once
 * per process. */
PyAPI_FUNC(_PyTraceMode) _PyTrace_StressMode(void);

#ifdef _PY_JIT_SUPPORTED

struct _PyJitUnit;

/* ---- Compiled traces (Python/trace_x64.c, Python/trace_exit.c) --------

   A compiled trace is machine code in the JIT's code memory: an entry, the
   body, a stub per exit and one exit handler, then its unwind frame.  It is
   entered by a tail call in Py_IR_TAIL_CC with (tstate, frame, next_instr,
   word), and leaves only through its exits: the handler saves the
   registers in an exit state on the trace's frame and calls
   _PyTrace_Exit(), which writes the snapshot's homes and returns the code
   to tail-call.  A trace holds strong references only to the codes it
   inlines; its root code is borrowed, and the root's death unlinks and
   frees it (the trace manager).  words lists the ir_words of the root and
   each inlined code, which reclamation compares running frames with. */

/* Where a value is at an exit */
typedef struct {
    uint8_t where;          // _PyTRACE_LOC_*
    uint8_t reg;            // GPR or XMM number
    uint16_t spill;         // spill slot
} _PyTraceLoc;

enum { _PyTRACE_LOC_NONE, _PyTRACE_LOC_GPR, _PyTRACE_LOC_XMM, _PyTRACE_LOC_SPILL };

typedef struct {
    uint16_t slot;          // the home's index in the frame's slots
    uint8_t rep;            // how the value becomes a word (_PyTraceRep)
    uint8_t own;            // _PyTraceOwn: a borrow is duplicated
    _PyTraceLoc loc;
} _PyTraceExitHome;

typedef struct {
    uint8_t kind;           // _PyTraceSnapKind
    uint32_t word;          // the word to resume at, or the raising word
    uint32_t raise_entry;
    uint32_t nhomes;
    uint32_t nreleases;
    _PyTraceExitHome *homes;
    _PyTraceLoc *releases;
    uint64_t count;         // the exits taken
} _PyTraceExitInfo;

typedef struct _PyTraceCode {
    const void *entry;      // the Py_IR_TAIL_CC entry
    _PyJitCode code;        // the block: code, then the unwind frame
    _PyJitUnwindEntry unwind;
    PyCodeObject *root;     // borrowed
    PyCodeObject **inlined; // strong: the codes it inlines
    uint32_t ninlined;
    const _PyInstr **words; // ir_words of the root, then of each inlined code
    uint32_t nwords;
    uint32_t frame_size;    // bytes below the entry's stack pointer
    uint32_t nexits;
    _PyTraceExitInfo *exits;
    uint8_t kernel;         // the frameless test form
    uint8_t stress;         // _PyTraceMode it was compiled under
    /* The stress state that the code reads: exits' countdown and PRNG,
     * deopt's byte per exit (taken[nexits]) */
    struct {
        uint32_t countdown;
        uint32_t seed;
        uint8_t *taken;
    } *stress_state;
    char name[];            // "py::trace:<qualname>:<filename>:<word>"
} _PyTraceCode;

/* Compile ir, a verified trace whose root code is root and that starts at
 * word anchor of it (NULL and 0 for a kernel), under the process's stress
 * mode.  Returns NULL with an exception set if the trace does not verify,
 * holds an op that is not lowered, or does not fit the code memory. */
PyAPI_FUNC(_PyTraceCode *) _PyTrace_Compile(const _PyTraceIR *ir, PyCodeObject *root,
                                            uint32_t anchor);
/* Unregister and free a trace that no thread runs */
PyAPI_FUNC(void) _PyTraceCode_Free(_PyTraceCode *trace);

static inline const void *
_PyTraceCode_Entry(const _PyTraceCode *trace)
{
    return trace->entry;
}

/* The registers of a trace at an exit, which its handler saves, and what
 * _PyTrace_Exit() hands back to the handler */
typedef struct {
    uint64_t gpr[16];       // by hardware number
    uint64_t xmm[16];       // the low halves
    uint64_t *spills;       // the trace's spill slots
    _PyInterpreterFrame *out_frame;
    _PyInstr *out_next;
    uint64_t out_word;
} _PyTraceExitState;

/* Exit number exit of trace, from frame: write the snapshot's homes (inline
 * numbers boxed, borrows duplicated), set instr_ptr and the current frame,
 * close the releases, count the exit, and return the code to tail-call
 * with state->out_*: the word's entry in its code's unit if the unit is
 * published, else the evaluator (_PyEval_JitDispatch), or for a raise exit
 * the error routine (_PyEval_JitProcessError). */
PyAPI_FUNC(const void *) _PyTrace_Exit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                       _PyTraceCode *trace, uint32_t exit,
                                       _PyTraceExitState *state);

/* The zero path of own.Close in a trace: deallocate op; returns whether the
 * finalizer queue has entries, when the trace exits at the close's point
 * for the interpreter to drain (jit.md 6.5) */
PyAPI_FUNC(int) _PyTrace_Dealloc(PyObject *op);
/* A row called out of line took a case other than the one its trace
 * follows: close payload if the case (index) is in owned, the cases whose
 * payload is an owner.  The finalizers that the close queues run at the
 * exit, after the homes are written. */
PyAPI_FUNC(void) _PyTrace_DropPayload(int64_t index, uint64_t payload, uint32_t owned);
/* own.Dup and own.Close in a build that counts references (Py_REF_DEBUG),
 * where their machine form would not keep the total */
PyAPI_FUNC(void) _PyTrace_RefDup(uint64_t word);
PyAPI_FUNC(int) _PyTrace_RefClose(uint64_t word);

/* ---- Test entry ------------------------------------------------------- */

/* Make the next run of the backward jump at word jump of exec's unit
 * enter trace once: its copy jumps to _PyTrace_TestEnter, which restores
 * the copy, unpublishes the unit if the JIT is off (so that the trace's
 * exits go to the evaluator), and tail-calls the trace.  -1 if the copy
 * cannot be patched. */
PyAPI_FUNC(int) _PyTrace_TestArm(_PyTraceCode *trace, struct _PyJitUnit *unit,
                                 uint32_t jump);
/* Whether the armed trace has been entered, and disarm it */
PyAPI_FUNC(int) _PyTrace_TestDisarm(void);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_TRACE_H */
