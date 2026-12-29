/*
 * Shared OSR backedge counter slots (_PyTraceSlot), patch-site records
 * (_PyTraceSite), and cross-tier OSR query hooks bridging Method JIT, Trace
 * JIT, Target backends, and core/jit.c without coupling Method and Trace
 * internals.
 *
 * Method codegen records each backedge's permanently-RW counter slot, hot
 * gate, trampoline, bypass address, and loop optimization flags before code
 * sealing so trace/manager.c can arm or bypass OSR exits safely.
 *
 * Trace admission policy, slot allocation, and trace linking live in
 * trace/manager.c and trace/policy.c.
 */

#ifndef Py_JIT_CORE_API_OSR_H
#define Py_JIT_CORE_API_OSR_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_ir.h"              // _PyCodeExec
#include "pycore_jit_config.h"      // _PY_JIT_SUPPORTED

#include <stdint.h>

/* A backedge's counter, in a unit's counter block (never sealed).  The
 * copy decrements count and calls the manager at zero; the manager finds
 * the backedge from word.  Loop preheaders increment entries once per loop
 * entry so pre-admission policy knows exact mean trip count (backedges /
 * entries) before ever recording or compiling a trace. */
typedef struct _PyTraceSlot {
    int32_t count;                  // offset 0: backedge countdown (or trace iteration counter)
    uint32_t word;                  // offset 4: the py.Jump.Warm word's index
    uint32_t entries;               // offset 8: loop preheader entry count
    uint32_t header;                // offset 12: target loop-header word index (UINT32_MAX if unused)
} _PyTraceSlot;

/* Arch-neutral saved bytes of a patched JIT site (used by _PyJitTarget_*
 * patching hooks in Python/jit/target/api/jit_target.h). */
typedef struct {
    uint8_t bytes[16];
    uint8_t len;
} _PyJitPatchSaved;

/* Compiler-derived per-loop Method-JIT optimization flags exposed to Trace
 * admission policy on _PyTraceSite (avoiding brittle bytecode-name heuristics). */
#define _PyJIT_OSR_LOOP_OPT_BUFFER       1u  /* Tier-2 loop has 2D buffer/lease/PEA fast paths */
#define _PyJIT_OSR_LOOP_FRAMELESS_INLINE 2u  /* Tier-2 loop framelessly inlined >=1 call site */

/* Authoritative trip-count evidence source recorded by Method codegen on
 * each _PyTraceSite so trace policy never guesses whether a preheader entry
 * counter was emitted. */
typedef enum {
    _PyJIT_TRIP_UNKNOWN = 0, /* no entry counter emitted or not yet annotated */
    _PyJIT_TRIP_PEEK    = 1, /* known-length ForIter inspected directly at OSR */
    _PyJIT_TRIP_COUNTER = 2, /* preheader loop_entry_slot increment emitted */
} _PyJitTripSource;

/* A backedge OSR site of a compiled method-JIT unit: its counter slot, the
 * trampoline's final jump patch site, the hot backedge gate patched to
 * branch to trampoline when a trace is linked, and the trampoline (which
 * pops the method JIT's native frame and transfers to the trace). */
typedef struct _PyTraceSite {
    _PyTraceSlot *slot;
    uint8_t *jump;
    uint8_t *gate;
    uint8_t *trampoline;
    uint8_t *bypass;
    uint8_t mj_loop_flags;
    uint8_t mj_uninlined_py_calls; /* uninlined Python call sites in [header, backedge) */
    uint8_t trip_source;           /* _PyJitTripSource */
    uint8_t has_entry_counter;     /* 1 iff preheader loop_entry_slot increment emitted */
} _PyTraceSite;

#ifdef _PY_JIT_SUPPORTED

/* Allocate/free an OSR counter slot inside the JIT reservation
 * (defined in Python/jit/trace/manager.c). */
extern _PyTraceSlot *_PyTrace_SlotAlloc(PyInterpreterState *interp);
extern void _PyTrace_SlotFree(PyInterpreterState *interp, _PyTraceSlot *slot);

/* Whether backedge `word` of `exec` currently has a compiled or recording
 * trace (defined in Python/jit/trace/manager.c; queried by Method JIT
 * inliner/leaf-entry without importing Trace internals). */
extern int _PyJitOsr_BackedgeHasActiveTrace(const _PyCodeExec *exec,
                                            uint32_t word);

/* Whether backedge `word` (or any backedge targeting a loop header in
 * [header_word, done_word)) of `exec` is permanently blacklisted by the
 * Trace JIT (defined in Python/jit/trace/manager.c). */
extern int _PyJitOsr_BackedgeIsPermanentlyBlacklisted(const _PyCodeExec *exec,
                                                      uint32_t word);
extern int _PyJitOsr_LoopIsPermanentlyBlacklisted(const _PyCodeExec *exec,
                                                  uint32_t header_word,
                                                  uint32_t done_word);
extern int _PyJitOsr_HeatGateEnabled(const PyInterpreterState *interp);

/* Deterministically re-derive and publish exec's jit_* entry pointers from
 * its current unit state, promotion countdown, linked trace count, and
 * observation flags, re-syncing direct call sites when fast/leaf targets
 * change (defined in Python/jit/core/jit.c). */
extern void _PyJit_RepublishExec(_PyCodeExec *exec);

/* Unlink any fast-link trace method-exits targeting exec's unit without
 * withdrawing live OSR trace links (defined in Python/jit/trace/manager.c;
 * called when a unit is marked stale or retired). */
extern void _PyTrace_UnlinkMethodExits(PyInterpreterState *interp,
                                       _PyCodeExec *exec);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_CORE_API_OSR_H */
