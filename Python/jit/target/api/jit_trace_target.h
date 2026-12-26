/*
 * Trace-JIT compilation and runtime contract shared between Python/jit/trace/,
 * target/backend.c, and backends/<arch>/trace.c: defines _PyTrace,
 * _PyCompiledTrace, exit snapshot metadata (_PyTraceExitInfo), runtime
 * exit/drop helpers, and direct side-trace linking hooks.
 *
 * _PyTrace.entry must stay at _PyTRACE_ENTRY_OFFSET and _PyTrace must remain
 * the leading field of _PyCompiledTrace so generated code and entry
 * trampolines index both directly. Trace recording, optimization passes, and
 * tree eviction policy live in Python/jit/trace/.
 */

#ifndef Py_JIT_TARGET_API_TRACE_TARGET_H
#define Py_JIT_TARGET_API_TRACE_TARGET_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_intrusive_list.h"       // _PyListNode
#include "pycore_interpframe_structs.h"  // _PyInterpreterFrame
#include "pycore_ir.h"                   // _PyCodeExec, _PyIRWord
#include "pycore_jit_memory.h"           // _PY_JIT_SUPPORTED, _PyJitCode
#include "pycore_jit_trace.h"            // _PyTraceMode, _PyTRACE_ENTRY_OFFSET
#include "pycore_jit_unwind.h"           // _PyJitUnwindEntry
#include "jit_ir.h"                      // _PyJitIR, _PyJIT_FIELD_WORDS, _PyTRACE_NPARTS
#include "jit_osr.h"                     // _PyTraceSlot
#include "jit_target.h"                  // _PyJitLoc, _PyJitCodegen, _PyTraceExitState

#include <stddef.h>
#include <stdint.h>

#ifdef _PY_JIT_SUPPORTED

#define _PyTRACE_THRASH_WINDOW  256

struct _PyTraceEntry;
struct _PyTraceManager;
struct JitUnitAnnot;

/* The header of a compiled trace, which the backend embeds.  entry is a
 * Py_IR_TAIL_CC function at offset 0 (matched by _PyTrace_Entry() in
 * Include/internal/pycore_jit_trace.h). */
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
    uint8_t l3_trace_frames;        // a root: saturated materialized frames (Method-vs-Trace gate)
    uint8_t l3_residual_calls;      // a root: saturated residual Python calls (Method-vs-Trace gate)
    size_t tree_code_bytes;         // a root: live code bytes of root + sides + fast-links
    uint64_t last_iters;            // eviction: completed iterations at last scan
    uint64_t last_exits;            // eviction: linked exits at last scan
    uint64_t evict_epoch;           // eviction: compile/activity epoch
    uint64_t record_ns;             // a root: recording duration in nanoseconds
    uint64_t mat_frames;            // a root: virtual frames materialized on exits
    uint32_t method_links;          // a root: direct method-exit links installed
    uint32_t side_eligible_exits;   // a root: exits armed as side-eligible
} _PyTrace;

static_assert(offsetof(_PyTrace, entry) == _PyTRACE_ENTRY_OFFSET,
              "_PyTrace.entry must stay at _PyTRACE_ENTRY_OFFSET");

/* A dirty home an exit writes */
typedef struct {
    uint16_t slot;          // the home's index in its frame's slots
    uint8_t frame;          // its frame: an index in the exit's frames
    uint8_t restore;        // how the value becomes the slot's word
                            // (_PyJitRestore; never KEEP)
    uint8_t kind;           // the kind of the word written (_PyJitKind): a
                            // side trace's entry fact
    _PyJitLoc loc;
} _PyTraceExitHome;

/* A continuation exit's start (_PyTraceCont) */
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

/* A frame of an exit's stack */
typedef struct {
    _PyJitLoc frame;
    const struct _PyCodeExec *exec;
    uint32_t call_word, ret_word;
    uint16_t return_slot;
    uint16_t complete;
} _PyTraceExitFrame;

typedef struct {
    uint8_t kind;           // _PyJitSnapKind
    uint16_t npre_releases; // prefix of releases closed non-draining before finalizer drain
    uint32_t word;          // the innermost frame's word to resume at, or the
                            // raising word
    uint32_t raise_entry;
    uint32_t nframes;       // the snapshot's frames, the root first (1 or more)
    uint32_t nhomes;
    uint32_t nreleases;
    _PyTraceExitFrame *frames;
    _PyTraceExitHome *homes;    // the dirty homes: a committed one is not stored
    _PyJitLoc *releases;
    _PyTraceExitCont *cont;     // CONT
    uint64_t count;         // the exits taken
    const void *link;
    uint8_t *stub;
    _PyJitCode fast_link;
    int32_t side_count;
    int32_t side_threshold;
    uint8_t side_state;         // _PyTraceSideState
    uint8_t side_aborts;
    uint8_t side_return_aborts; // consecutive RETURN aborts of this exit
    uint8_t end;                // a trace.Link exit
    uint8_t peeled;             // exit is before trace.Loop (peeled prefix / entry guards)
    uint8_t peeled_dup;         // peeled exit duplicating a steady-state exit at the same word
    uint8_t peel_incomplete;    // peeled exit before the last loop-invariant peel guard
    uint8_t sync_enum;          // sync unescaped enumerate en->en_result on cold exit
} _PyTraceExitInfo;

/* The stress state that the code reads: exits' countdown and PRNG, deopt's
 * byte per exit (taken[nexits]) */
typedef struct {
    uint32_t countdown;
    uint32_t seed;
    uint8_t *taken;
} _PyTraceStress;

/* A compiled trace (Python/jit/target/backend.c, Python/jit/trace/exit.c). */
typedef struct _PyCompiledTrace {
    _PyTrace base;          // entry, free, the words of its codes
    _PyJitCode code;        // hot trace body (in hot RX pool)
    _PyJitCode cold_code;   // cold closes, exit stubs/handler, constants (in cold RX pool)
    _PyJitUnwindEntry unwind;
    PyCodeObject *root;     // borrowed
    PyCodeObject **inlined; // strong: the codes it inlines (in the block)
    _PyFbCall *callees;     // the entries of its observed callees, which its code reads
    uint32_t ninlined;
    uint32_t anchor;        // the word it starts at: a loop's header, a side
                            // trace's first word
    uint32_t out_bytes;     // outgoing call area bytes in the trace's frame
    uint32_t frame_size;    // bytes below the entry's stack pointer
    uint32_t nspills;       // stack spill slots allocated by target/alloc.c
    uint32_t code_len;      // exact emitted machine-code bytes (before .eh_frame padding)
    uint32_t nexits;
    _PyTraceExitInfo *exits;
    uint64_t *consts;       // the bits of its constants (_PyJIT_LOC_CONST)
    uint8_t kernel;         // the frameless test form
    int16_t enum_sync_slot; // root slot for cold-exit enumerate en_result sync (-1 if none)
    _PyTraceSlot *iterations;
    uint64_t seen_iters;
    uint64_t seen_linked;
    uint32_t window_exits;
    uint8_t stress;         // the _PyTraceMode it was compiled under
    _PyTraceStress *stress_state;
    struct JitUnitAnnot *annot; // opt-in native annotations (NULL unless PYTHON_JIT_ANNOTATE=1)
    char name[];            // "py::trace:<qualname>:<filename>:<word>"
} _PyCompiledTrace;

/* Trace compilation & teardown (Python/jit/target/backend.c) */
PyAPI_FUNC(_PyCompiledTrace *) _PyTrace_Compile(const _PyJitIR *ir,
                                                PyCodeObject *root,
                                                uint32_t anchor);
PyAPI_FUNC(void) _PyCompiledTrace_Free(_PyCompiledTrace *trace);
PyAPI_FUNC(PyObject *) _PyTrace_UnitAnnotations(const _PyCompiledTrace *trace);

/* Requested stress mode & accounting hooks (Python/jit/trace/manager.c, policy.c) */
PyAPI_FUNC(_PyTraceMode) _PyTrace_RequestedMode(void);
extern void _PyTrace_AccountCompileNs(PyInterpreterState *interp, uint64_t ns);
extern void _PyTrace_GetLinkCounters(struct _PyTraceManager *mgr, int *mode,
                                     uint64_t **exits_to_copy,
                                     uint64_t **exits_linked);
extern int _PyTracePolicy_CanLinkMethodExit(const struct _PyTraceManager *mgr,
                                            const _PyCompiledTrace *trace,
                                            const _PyTraceExitInfo *info);
extern void _PyTrace_AccountExitCode(struct _PyTraceManager *mgr,
                                     _PyCompiledTrace *trace, size_t added);

/* Runtime trace-exit helpers called by generated trace code
 * (Python/jit/trace/exit.c, Python/jit/trace/tree.c). */
extern int _PyTrace_TreeExit(PyInterpreterState *interp,
                             _PyCompiledTrace *trace);
PyAPI_FUNC(const void *) _PyTrace_Exit(PyThreadState *tstate,
                                       _PyInterpreterFrame *frame,
                                       _PyCompiledTrace *trace, uint32_t exit,
                                       _PyTraceExitState *state);
PyAPI_FUNC(int) _PyTrace_Dealloc(PyObject *op);
PyAPI_FUNC(void) _PyTrace_DropPayload(int64_t index, uint64_t payload,
                                      uint32_t owned);
PyAPI_FUNC(void) _PyTrace_DropCall(uint64_t r0, uint64_t r1,
                                   const uint64_t *area, uint32_t op,
                                   uint32_t owned);
PyAPI_FUNC(uint64_t) _PyTrace_RefDup(uint64_t word);
PyAPI_FUNC(int) _PyTrace_RefClose(uint64_t word);

/* Target-neutral address-folding analysis shared by x86-64 and AArch64. */
typedef struct {
    _PyJitRef base;          /* base SSA ref, or _PyJIT_NO_REF if const_base_valid */
    _PyJitRef index;         /* scaled index SSA ref, or _PyJIT_NO_REF */
    uint64_t const_base;     /* folded constant base pointer when const_base_valid */
    int32_t disp;            /* accumulated byte displacement */
    uint8_t scale;           /* 1, 2, 4, or 8 */
    uint8_t const_base_valid;
} _PyJitAddrPlan;

typedef struct {
    int32_t min_disp;
    int32_t max_disp;
    uint8_t allow_scaled_index; /* 1 if backend folds dynamic [base + idx*scale + disp] */
    uint8_t allow_const_base;   /* 1 if backend supports const-base + disp cache */
} _PyJitAddrCaps;

extern int _PyJitCodegen_IsFoldedInlineMember(const _PyJitCodegen *c, _PyJitRef r,
                                              const _PyJitAddrCaps *caps);
extern int _PyJitCodegen_IsFoldedAddrOffsetAlu(const _PyJitCodegen *c, _PyJitRef r,
                                               const _PyJitAddrCaps *caps,
                                               int64_t *delta_out);
extern int _PyJitCodegen_IsFoldedAddressAt(const _PyJitCodegen *c, _PyJitRef r,
                                           const _PyJitAddrCaps *caps);
extern int _PyJitCodegen_TryFoldConstIndex(const _PyJitCodegen *c,
                                           _PyJitRef idx_ref, int scale,
                                           int32_t *disp_io,
                                           const _PyJitAddrCaps *caps);
extern void _PyJitCodegen_FoldAddrBase(const _PyJitCodegen *c, _PyJitRef addr,
                                       _PyJitRef idx, int scale,
                                       int32_t extra_disp,
                                       const _PyJitAddrCaps *caps,
                                       _PyJitAddrPlan *out);

/* Target-neutral trace fast-link eligibility, constant-home bit folding, and
 * method-exit link precondition check (Python/jit/target/backend.c). */
extern int _PyTraceCodegen_FastLinkEligible(const _PyCompiledTrace *trace,
                                            const _PyTraceExitInfo *info,
                                            int sp_reg);
extern uint64_t _PyTraceCodegen_FoldConstHome(uint64_t raw_bits,
                                              uint8_t restore);
extern int _PyTraceCodegen_CanLinkMethodExit(const _PyCompiledTrace *trace,
                                             uint32_t exit,
                                             const _PyCodeExec *exec,
                                             const void *target);

/* Target-specific trace exit linking & peeled loop reentry
 * (shared lifecycle in target/lower_plan.c, arch hooks in backends/<arch>/trace.c). */
extern void _PyTraceTarget_ReentryPrologue(_PyJitCodegen *c);
extern void _PyTraceTarget_LoadReentryPhi(_PyJitCodegen *c,
                                          uint16_t slot, _PyJitLoc dst,
                                          uint8_t rep, uint8_t own,
                                          uint64_t facts, JitLabel fail_label);
extern void _PyTraceTarget_EmitExitLink(struct _PyTraceManager *mgr,
                                        _PyCompiledTrace *trace, uint32_t exit,
                                        _PyCodeExec *exec, const void *target);
extern int _PyTraceTarget_PatchExitNop(void *stub);
extern void _PyTraceTarget_CommitExitLink(_PyJitAsm *a, _PyJitZone *zone,
                                          _PyTraceExitInfo *info,
                                          int (*patch_fn)(void *, const void *));
extern void _PyTraceTarget_LinkExit(struct _PyTraceManager *mgr,
                                    _PyCompiledTrace *trace,
                                    uint32_t exit, const void *target);
extern void _PyTraceTarget_LinkMethodExit(struct _PyTraceManager *mgr,
                                          _PyCompiledTrace *trace,
                                          uint32_t exit,
                                          _PyCodeExec *exec,
                                          const void *target);
extern void _PyTraceTarget_UnlinkExit(_PyCompiledTrace *trace, uint32_t exit);

#endif  /* _PY_JIT_SUPPORTED */

#ifdef __cplusplus
}
#endif
#endif /* !Py_JIT_TARGET_API_TRACE_TARGET_H */
