/*
 * CPython-runtime facade for Method-JIT units, warm-up policy, and quiescent
 * reclamation, bridging _PyCodeExec and evaluator transfer hooks to
 * Python/jit/core/ and Python/jit/method/.
 *
 * Frames enter a unit only through published _PyCodeExec.jit_entries, and
 * retired units are reclaimed only after every active departure window closes.
 * Method-JIT IR expansion and native code generation live in Python/jit/method/.
 */

#ifndef Py_INTERNAL_JIT_H
#define Py_INTERNAL_JIT_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_interpframe_structs.h" // _PyInterpreterFrame
#include "pycore_ir.h"              // _PyCodeExec
#include "pycore_jit_memory.h"      // _PyJitCode, _PY_JIT_SUPPORTED
#include "pycore_jit_unwind.h"      // _PyJitUnwindEntry

struct _PyTraceSite;

/* The method JIT (Python/jit/core/jit.c, Python/jit/method/jit.c).

   A unit is the native machine code of one executing copy (_PyCodeExec),
   compiled directly from .rop templates through flat-CFG SSA IR and
   target lowering (Python/jit/method/expand.c, Python/jit/method/codegen.c,
   Python/jit/backends/x86_64/method.c).
   Units run in the evaluator's tail-call convention on the driver's native
   frame; exits to the evaluator go through _PyEval_JitDispatch() and the
   other exits in Python/ceval_evaluator.h.

   The transfer protocol is one rule: a frame switch goes to the target
   frame's word through its executing copy's entry table,
   _PyCodeExec.jit_entries, which is the entry table of the code's newest
   unit while that unit is valid, else NULL (Python/jit/core/jit.c, publish()).  So
   a frame runs compiled whenever its code has live entries.  Compiled code
   switches through _PyEval_JitDispatch(); the evaluator tests the table at
   its own switches (IR_JIT_SWITCH()) and its warm-up events (Resume.Warm,
   Jump.Warm: IR_JIT_EVENT()), and enters the unit by a tail call of the
   word's entry.  The switch word has no entry and stays with the evaluator.

   A guard miss of a word that had missed when its unit compiled runs the
   unit's copy of its family's generic arm, and the frame stays compiled.
   Any other miss runs the generic arm in the evaluator at the word, and an
   error the evaluator's process_error; the frame then goes on in the
   evaluator until a warm-up event or a switch enters the unit again.  A
   word whose arm specialisation rewrites marks the unit stale, and its copy
   in each of the code's units now leaves for the evaluator at its start
   (_PyJit_MarkWordChanged()): an arm reads the feedback of the arm that it
   was compiled for, which a frame still in the copy, as a loop is, must not
   meet.  Compiled code tests nothing, and the next warm-up event
   recompiles.

   A unit outlives its code while a thread may still run it.  A departing
   word (a return or a yield) clears its frame, which may drop the code's
   last reference, and the copy runs on until it leaves the unit: the
   thread is in a departure window.  The word opens it by setting the
   thread's jit_departing flag (frame.MarkDeparture in Python/jit/method/expand.c);
   every exit into the evaluator closes it.  A dead code's unit waits on the
   interpreter's dead list (_PyJit_FreeUnits()), which is freed once no
   thread is in a window (_PyJit_Reclaim()): at a compile, when a thread
   leaves its outermost activation, and at finalization.

   A code has one unit.  A unit that a recompile supersedes is freed once
   no thread can run it: no thread is in a departure window, and no
   activation's running frame (the frame that runs a copy while the copy
   calls C) is a frame of the code, other than the frame whose warm-up
   event recompiles, which runs in the evaluator.  A frame elsewhere on a
   frame chain re-enters compiled code only through the published entries.
   Until then the unit waits on the dead list with every copy diverted
   (_PyJit_MarkWordChanged() no longer reaches it).  A thread that
   releases the GIL is quiescent for this purpose only once it has left the
   unit's code, which its cleared flag records.  On a free-threaded build
   the list would be a QSBR deferral (Python/qsbr.c) whose detaches and
   polls count as quiescent only while the flag is clear.

   The JIT runs in the GIL build on Linux x86-64 (_PY_JIT_SUPPORTED). */

/* Method JIT compilation tier */
typedef enum {
    _PyJIT_TIER_BASELINE = 1,   // fast-compile compact Tier-1 baseline unit
    _PyJIT_TIER_OPT      = 2,   // full-optimization Tier-2 unit
} _PyJitTier;

/* _PyJitUnit.invalid, which compiled code tests */
#define _PyJIT_STALE    1   // compiled code found a word whose handler changed
#define _PyJIT_RETIRED  2   // the code is monitored: leave at once
#define _PyJIT_DEMOTED  4   // unit demoted for sustained high exit rate

/* Warm-up events (frame entries and backward transfers) before jit=on
 * compiles a code object.  A stale unit recompiles after as many more
 * (Python/jit/core/jit.c, _PyJit_Event()).  A code repays its copy by passes over
 * it, so the count is of passes, whatever the code's size.  On application
 * code the copies cost fetch stalls and iTLB walks, not instructions
 * (the evaluator's arms are shared; every unit is its own footprint), so
 * only code that runs hot compiles: at 32 events a held-out benchmark
 * compiled 6 to 33 MB, at 1024 it compiles 0.6 to 10 MB and the code
 * compiled still runs 93 to 99.9% of the events (InternalDocs/jit.md).
 * Once live hot compiled bytes exceed _PyJIT_CODE_BUDGET (or live cold
 * bytes exceed the separate _PyJIT_COLD_BUDGET cap), the warm-up rises to
 * _PyJIT_WARMUP_OVER: cold guards/slow paths live in a separate RX arena
 * and hot slabs use 2 MiB THP, so cold code does not starve hot code.
 * -X jit_code_budget, PYTHON_JIT_WARMUP, PYTHON_JIT_WARMUP_OVER and
 * PYTHON_JIT_CODE_BUDGET configure these for measurement.
 * Words that change their arm make the
 * unit stale at most twice under on (V8 stops optimising a function after
 * repeated deoptimisations), and up to the cap under always, a test mode. */
#define _PyJIT_WARMUP               1024
#define _PyJIT_WARMUP_OVER          16384
#define _PyJIT_CODE_BUDGET          (2 * 1024 * 1024)
#define _PyJIT_COLD_BUDGET          (32 * 1024 * 1024)
/* Two-tier Method JIT defaults: default 0 compiles directly to Tier-2 at
 * _PyJIT_WARMUP (avoiding Tier-1->Tier-2 double-compilation and stranded
 * Tier-1 units); explicit -X jit_tier1_warmup=N / PYTHON_JIT_TIER1_WARMUP=N
 * enables compact Tier-1 baseline units capped at _PyJIT_TIER1_CODE_BUDGET
 * hot bytes and _PyJIT_TIER1_MAX_WORDS words, promoting to Tier-2 after
 * _PyJIT_TIER2_PROMOTE compiled entries/backedges. */
#define _PyJIT_TIER1_WARMUP         0
#define _PyJIT_TIER2_PROMOTE        2048
#define _PyJIT_TIER1_CODE_BUDGET    (1 * 1024 * 1024)
#define _PyJIT_TIER1_MAX_WORDS      512
#define _PyJIT_MAX_DEOPTS_ON        2
#define _PyJIT_MAX_COMPILES         8
/* Tighter per-code compile cap under default jit=on so polymorphic functions
 * stabilize onto generic/diverted arms instead of compile-storm thrashing. */
#define _PyJIT_MAX_COMPILES_ON      4
/* Exponential guard-miss backoff before a live unit is marked stale in jit=on
 * mode: require (_PyJIT_MISS_BACKOFF_BASE << min(compiles, MAX_SHIFT)) misses
 * so isolated cold misses never discard a hot compiled unit. */
#define _PyJIT_MISS_BACKOFF_BASE      16u
#define _PyJIT_MISS_BACKOFF_MAX_SHIFT 5u
/* The recompiles per code that words newly missing in compiled code ask for
 * (_PyJit_MissReached()), apart from the deopts */
#define _PyJIT_MAX_MISS_RECOMPILES  3
/* Bounded rate-based repair for hot _PyEval_JitInterpret exits: sample every
 * _PyJIT_INTERPRET_SAMPLE_STRIDE (power-of-2) interpret exits into per-word
 * profiles inside core/policy.c so newly warm cold-pruned or arm-drifted words
 * trigger a bounded repair recompile while genuinely unrepairable words silence
 * cleanly with zero steady-state overhead. */
#define _PyJIT_MAX_INTERPRET_REPAIRS   2u
#define _PyJIT_INTERPRET_REPAIR_HITS   512u
#define _PyJIT_INTERPRET_SAMPLE_STRIDE 64u
#define _PyJIT_INTERPRET_SAMPLE_MASK   (_PyJIT_INTERPRET_SAMPLE_STRIDE - 1u)
/* Post-compile execution entries required before a burst-downgraded
 * COMPACT/NORMAL Tier-2 unit promotes once to FULL effort. */
#define _PyJIT_EFFORT_PROMOTE_HEAT   4096
/* _PyJitUnit.stale_reason values distinguishing specialized transitions from
 * hot miss/interpret/divert repair triggers. */
#define _PyJIT_STALE_REASON_NONE      0u
#define _PyJIT_STALE_REASON_MISS      1u
#define _PyJIT_STALE_REASON_INTERPRET 2u
#define _PyJIT_STALE_REASON_DIVERT    3u
/* Bounded evidence-based diversion repair under jit=on: when a live unit at
 * the compile cap accumulates sustained dynamic exits via _PyEval_JitDiverted,
 * grant up to _PyJIT_MAX_DIVERT_REPAIRS extra compiles so hot steady-state
 * functions repair diverted sites instead of exiting forever. */
#define _PyJIT_MAX_DIVERT_REPAIRS   2u
#define _PyJIT_DIVERT_REPAIR_HITS   512u
/* Warm-up heat threshold to lazily upgrade a cold FAST-lowered CO_OPTIMIZED
 * function to full OPT RegCFG lowering before Method-JIT compilation. */
#define _PyJIT_OPT_UPGRADE_WARMUP   128u

/* The exits from compiled code into the evaluator, by kind
 * (interp->ceval.jit_exits, Python/ceval_evaluator.h) */
enum {
    _PyJIT_EXIT_MISS,       // a guard failed: the family's generic arm
    _PyJIT_EXIT_DIVERTED,   // the copy of a word that changed its arm
    _PyJIT_EXIT_SWITCH,     // a frame switch to code without entries
    _PyJIT_EXIT_ERROR,      // an error: process_error
    _PyJIT_EXIT_INTERPRET,  // a redirect, or a word again under a new arm
    /* Not an exit: an outlined region that a word's copy or its arm ran went
     * back to the frame's unit at its next word (IR_JIT_REJOIN()) */
    _PyJIT_EXIT_REJOIN,
    _PyJIT_EXIT_KINDS
};

typedef struct _PyJitUnit {
    /* 0 or _PyJIT_STALE | _PyJIT_RETIRED, which _PyJit_Event() reads;
     * compiled code reads neither */
    uint8_t invalid;
    /* Its compile rewrote the code's Resume.Warm heads to Resume.Poll, which
     * publish() and unpublish() keep in step with the entries
     * (Python/jit/core/jit.c) */
    uint8_t warm_heads;
    /* Set when a lowered word without an internal body gate changed its arm:
     * this unit must never be reprieved at the compile cap. */
    uint8_t stale_nongated;
    /* Compilation tier (_PyJIT_TIER_BASELINE or _PyJIT_TIER_OPT) */
    uint8_t tier;
    /* Optimization effort selected for this unit (_PyJIT_EFFORT_*) */
    uint8_t effort;
    /* Reason the unit was marked stale (_PyJIT_STALE_REASON_*) */
    uint8_t stale_reason;
    /* 1 if compiled below its band-0 effort during a spend-band burst and
     * eligible for one bounded promotion to FULL once hot. */
    uint8_t burst_downgraded;
    /* Sampling counter for _PyEval_JitInterpret exits (UINT16_MAX = silenced). */
    uint16_t interpret_hits;
    /* Wall-clock compile duration for this unit in microseconds (clamped). */
    uint32_t compile_us;
    uint32_t nwords;
    const _PyIRWord *words;         // word 0 of the exec
    /* The bytes of the copies' hot parts, and of their cold parts and jump
     * tables */
    uint32_t hot_bytes;
    uint32_t cold_bytes;
    /* The generic copies that misses go to, in the cold bytes */
    uint32_t miss_copies;
    /* The arm that each head word's copy is a copy of, by word index */
    uint16_t *arms;
#ifdef _PY_JIT_SUPPORTED
    _PyJitCode code;                // hot executable code (in hot RX pool)
    _PyJitCode cold_code;           // cold stubs/trampolines/consts (in cold RX pool)
    /* The unit's heap-allocated .eh_frame covering hot and cold ranges so
     * backtrace() and gdb walk through the unit without polluting RX pages. */
    _PyJitUnwindEntry unwind;
#endif
    /* The backedge copies (Jump.Warm) and their counters, which the trace
     * manager binds (Python/jit/trace/manager.c); the slots are the
     * interpreter's, returned when the unit is freed */
    struct _PyTraceSite *sites;
    uint32_t nsites;
    /* Heap-allocated dispatch pointer table (one address per word): a head
     * word's entry (in hot or cold RX code), or _PyEval_JitBadEntry. */
    const void *const *entries;
    /* Saved native word-0 entry while entries[0] holds the burst-promotion
     * countdown trampoline (_PyEval_JitPromoteEntryAddr()), or NULL. */
    const void *entry0_saved;
    /* Direct native call/ret entry points for single-value and 2-tuple returns,
     * or NULL if this unit is not eligible. */
    const void *fast_entry;
    const void *fast_entry_tuple2;
    const void *leaf_entry;
    uint8_t leaf_pure;
    /* Number of Trace-JIT entries currently linked to this unit's OSR sites.
     * Maintained by trace/manager.c so _PyJit_RepublishExec() suppresses
     * exec->jit_leaf_entry while traces are linked without mutating the
     * unit's compiled leaf_entry metadata. */
    uint16_t nlinked_traces;
    /* Bitset of words whose entries[w] is a live compiled native entry
     * (lowered EBB head, not an interpret/diverted stub).  Points to
     * &rejoin_inline for nwords <= 64, or a heap buffer for larger units. */
    uint64_t rejoin_inline;
    uint64_t *rejoin_bits;
    /* A recompile replaced it: it waits on the dead list until no frame
     * of its code runs (Python/jit/core/jit.c, may_run()) */
    uint8_t superseded;
    /* Private method-JIT metadata (Python/jit/method/jit.c), or NULL */
    void *method_meta;
    struct _PyJitUnit *older;       // the next unit on the dead list
} _PyJitUnit;

static inline int
_PyJitUnit_CanRejoin(const _PyJitUnit *unit, uint32_t idx)
{
    assert(unit != NULL && idx < unit->nwords);
    return unit->rejoin_bits != NULL &&
           ((unit->rejoin_bits[idx >> 6] >> (idx & 63)) & 1u) != 0;
}

/* Initialize interp->ceval.jit_config and method-JIT warm-up state from -X
 * options and environment variables (Python/jit/core/config.c).  An unknown value
 * is an error; a mode other than off on a process whose code memory cannot be
 * reserved leaves the JIT off. */
extern PyStatus _PyJit_InitInterpreter(PyInterpreterState *interp);

/* Whether `co` should use fast 1-pass RegCFG lowering (Python/jit/core/policy.c). */
extern int _PyJit_UseFastLowering(const PyInterpreterState *interp,
                                  const PyCodeObject *co);

/* Whether the JIT can run in this process (its code memory is reserved). */
PyAPI_FUNC(int) _PyJit_IsAvailable(void);

/* A warm-up event of frame: the frame enters or resumes its code, or jumps
 * back (Resume.Warm, Jump.Warm, a unit's backward jump when it is invalid),
 * or switches to code whose unit is invalid.  Returns the code's valid
 * unit; otherwise counts the event, and compiles the code when it is warm
 * or recompiles a stale unit.  Returns the unit to run, or NULL to run the
 * frame in the evaluator.  Declared in every build; defined where the JIT is
 * supported. */
extern _PyJitUnit *_PyJit_Event(PyThreadState *tstate,
                                struct _PyInterpreterFrame *frame);

/* Bump interp->ceval.jit_policy_gen (skipping 0, which means uncached in
 * _PyCodeExec.jit_policy_gen) whenever pressure bands, budgets, or dynamic
 * warmup settings change (Python/jit/core/policy.c). */
PyAPI_FUNC(void) _PyJit_BumpPolicyGen(PyInterpreterState *interp);

/* Classify whether the current warm-up event is a frame entry/resume
 * (Resume.Warm) rather than a loop backedge (Jump.Warm).  Both handlers
 * publish frame->instr_ptr to their own word before invoking _PyJit_TryEnter. */
static inline int
_PyJit_IsWarmupEntry(const struct _PyInterpreterFrame *frame)
{
    if (frame == NULL || frame->instr_ptr == NULL) {
        return 0;
    }
    int h = IR_HANDLER(*frame->instr_ptr);
    return h >= 0 && h < IR_NUM_HANDLERS &&
           _PyIR_HandlerFamily[h] == IR_FAMILY_Resume;
}

/* During cold pre-compile warmup (exec->jit_unit == NULL), reuse the
 * otherwise-unused jit_miss_count field to count Resume.Warm frame entries on
 * looping code objects so benefit-rate sampling can distinguish in-invocation
 * loop backedges from inter-call arrival spacing. */
static inline void
_PyJit_RecordWarmupEntry(_PyCodeExec *exec)
{
    if (exec->jit_unit == NULL && exec->jit_has_loop &&
        exec->jit_miss_count < UINT16_MAX)
    {
        exec->jit_miss_count++;
    }
}

static inline uint32_t
_PyJit_WarmupEntries(const _PyCodeExec *exec)
{
    return (exec != NULL && exec->jit_unit == NULL)
        ? (uint32_t)exec->jit_miss_count : 0u;
}

static inline void
_PyJit_ResetWarmupEntries(_PyCodeExec *exec)
{
    if (exec != NULL && exec->jit_unit == NULL) {
        exec->jit_miss_count = 0;
    }
}

/* Fast-path warm-up check: suppresses heat accumulation when suppress_heat
 * is set (for example during imports under jit=on), increments cold or
 * demoted-code heat inline up to the cached effective threshold when the
 * interpreter's policy generation matches, and delegates compilation/policy
 * to _PyJit_Event(). */
static inline _PyJitUnit *
_PyJit_TryEnter(PyThreadState *tstate, struct _PyInterpreterFrame *frame,
                _PyCodeExec *exec, uint64_t policy_gen, int suppress_heat)
{
    if (exec->jit_entries == NULL) {
        if (suppress_heat && exec->jit_unit == NULL) {
            return NULL;
        }
        if (policy_gen != 0ULL && exec->jit_policy_gen == policy_gen) {
            uint32_t limit = exec->jit_eff_warmup;
            if (limit > 1u && exec->jit_heat < limit - 1u) {
                exec->jit_heat++;
                if (exec->jit_unit == NULL && exec->jit_has_loop &&
                    _PyJit_IsWarmupEntry(frame))
                {
                    _PyJit_RecordWarmupEntry(exec);
                }
                return NULL;
            }
        }
    }
    return _PyJit_Event(tstate, frame);
}

#ifdef _PY_JIT_SUPPORTED

/* Promote a hot Tier-1 baseline unit to a full Tier-2 optimized unit,
 * publishing Tier-2 and superseding (synchronously reclaiming when safe)
 * the Tier-1 unit. */
extern _PyJitUnit *_PyJit_PromoteTier2(PyThreadState *tstate,
                                       struct _PyInterpreterFrame *frame);

/* Warm backedge re-entry policy (Python/jit/core/jit.c): when a published unit has an
 * unlowered word in the loop body, re-enter at the backedge word itself so its
 * OSR counter advances; otherwise fall back to _PyJit_Event() at next_instr. */
extern _PyJitUnit *_PyJit_WarmBackedge(PyThreadState *tstate,
                                       struct _PyInterpreterFrame *frame,
                                       _PyInstr *this_instr,
                                       _PyInstr *next_instr,
                                       _PyInstr **resume_at);

/* Synchronize exec->jit_entry0 with exec's current publish/observe/words[0]
 * and rejoin_bits[0] state. */
extern void _PyJit_SyncEntry0(_PyCodeExec *exec);

/* Verify published entry pointers and promotion trampoline invariants
 * (V84: derived publication and leaf-entry suppression; V85: entry0_saved
 * agreement with entries[0]). Active in asserts builds; no-op under NDEBUG. */
#ifndef NDEBUG
extern void _PyJit_VerifyPublishedState(const _PyCodeExec *exec);
#else
static inline void
_PyJit_VerifyPublishedState(const _PyCodeExec *Py_UNUSED(exec))
{
}
#endif

/* The code of exec is monitored (Python/instrumentation.c): its entries
 * are unpublished, so no switch enters its unit, and compiled code running
 * in the unit leaves at the next test. */
PyAPI_FUNC(void) _PyJit_Retire(_PyCodeExec *exec);

/* exec is being freed: its units go to the interpreter's dead list. */
extern void _PyJit_FreeUnits(_PyCodeExec *exec);
extern void _PyJit_RetireUnitForUpgrade(_PyCodeExec *exec);

/* Whether a thread of interp may be running a frame of one of the codes
 * whose words are words[0..nwords), or be in a departure window: a trace
 * of those codes may not be freed yet (Python/jit/trace/manager.c). */
extern int _PyJit_ThreadsMayRun(PyInterpreterState *interp,
                                const _PyIRWord *const *words, Py_ssize_t nwords);

/* Free the units of the dead list that no thread of interp can run. */
PyAPI_FUNC(void) _PyJit_Reclaim(PyInterpreterState *interp);

/* Free the dead list: interp is being cleared and runs no code. */
extern void _PyJit_FiniInterpreter(PyInterpreterState *interp);

/* Word instr of exec's code now names another arm (set_opcode(),
 * Python/specialize.c): its copy in every unit of the code goes to the
 * evaluator, and the newest unit, unless at the recompile cap, is stale.
 * forward: the word's entry is polymorphic or megamorphic, so the change
 * moves the word up the feedback lattice. */
extern void _PyJit_MarkWordChanged(_PyCodeExec *exec, const _PyInstr *instr,
                                   int forward);

/* A compiled word at instr of frame's code missed to the evaluator
 * (_PyEval_JitMiss()): its next compile gives it a generic fallback. */
extern void _PyJit_MissReached(struct _PyInterpreterFrame *frame,
                               const _PyInstr *instr);

/* A compiled word diverted to the evaluator (_PyEval_JitDiverted()) ran:
 * under jit=on at the compile cap, sustained dynamic diverted exits earn a
 * bounded evidence-based repair compile. */
extern void _PyJit_DivertReached(struct _PyInterpreterFrame *frame);

/* A compiled unit exited through _PyEval_JitInterpret() at instr: sample
 * per-word interpret exits into the CompileInvestment arbiter so newly warm
 * cold-pruned or arm-drifted words repair while unrepairable words silence. */
extern void _PyJit_InterpretReached(struct _PyInterpreterFrame *frame,
                                    const _PyInstr *instr);

/* Return the evaluator tail-call trampoline for burst-downgraded effort
 * promotion (defined in Python/ceval_evaluator.h). */
extern const void *_PyEval_JitPromoteEntryAddr(void);

/* Read-only policy and effort telemetry helpers for _testinternalcapi. */
PyAPI_FUNC(uint32_t) _PyJit_GetSpendBand(const PyInterpreterState *interp);
PyAPI_FUNC(uint64_t) _PyJit_GetTotalCompileUs(const PyInterpreterState *interp);
PyAPI_FUNC(const char *) _PyJit_EffortName(uint8_t effort);

/* Whether word i's entry in unit goes to the evaluator, which
 * _PyJit_MarkWordChanged() makes it do */
PyAPI_FUNC(int) _PyJit_IsDiverted(const _PyJitUnit *unit, uint32_t i);

/* The arm that a miss of a word naming handler runs: its family's generic
 * arm, or handler itself if it has none */
extern int _PyJit_GenericOf(int handler);

/* Compile the code of exec now, whatever its warm-up: the new unit, or NULL
 * if the code cannot be compiled (monitored, or no code memory).  For
 * _testinternalcapi. */
PyAPI_FUNC(_PyJitUnit *) _PyJit_Compile(PyCodeObject *code);

/* Build a structured dict of native compiler block & memory-role annotations
 * recorded for unit (when PYTHON_JIT_ANNOTATE=1), or return None if none were
 * recorded.  For _testinternalcapi. */
PyAPI_FUNC(PyObject *) _PyMethodJit_UnitAnnotations(const _PyJitUnit *unit);

#else  /* !_PY_JIT_SUPPORTED */

static inline void _PyJit_SyncEntry0(_PyCodeExec *Py_UNUSED(exec)) {}
static inline void _PyJit_Retire(_PyCodeExec *Py_UNUSED(exec)) {}
static inline void _PyJit_FreeUnits(_PyCodeExec *Py_UNUSED(exec)) {}
static inline void _PyJit_RetireUnitForUpgrade(_PyCodeExec *Py_UNUSED(exec)) {}
static inline void _PyJit_MarkWordChanged(_PyCodeExec *Py_UNUSED(exec),
                                          const _PyInstr *Py_UNUSED(instr),
                                          int Py_UNUSED(forward)) {}
static inline void _PyJit_Reclaim(PyInterpreterState *Py_UNUSED(interp)) {}
static inline void _PyJit_FiniInterpreter(PyInterpreterState *Py_UNUSED(interp)) {}
static inline uint32_t _PyJit_GetSpendBand(const PyInterpreterState *Py_UNUSED(interp)) { return 0u; }
static inline uint64_t _PyJit_GetTotalCompileUs(const PyInterpreterState *Py_UNUSED(interp)) { return 0ULL; }
static inline const char *_PyJit_EffortName(uint8_t Py_UNUSED(effort)) { return "full"; }

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_H */
