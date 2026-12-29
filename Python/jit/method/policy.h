/*
 * Compile-time budgets, table limits, and heuristic caps shared across Method
 * JIT planning (plan.c), EBB and inline expansion, optimization passes, and
 * codegen. Keeps transient per-block and per-method tables finite and bounded.
 *
 * Runtime adaptive warmup thresholds and target-specific ABI limits live in
 * jit_policy.h and jit_method_target.h rather than here.
 */

#ifndef Py_JIT_METHOD_POLICY_H
#define Py_JIT_METHOD_POLICY_H

#include <stdint.h>

/* ---- Expansion cost and optimization effort levels ---- */

/* Static per-word or per-template expansion cost descriptor used by plan.c
 * to predict CFG block counts and native code size without allocating IR. */
typedef struct {
    uint16_t blocks;
    uint16_t insns;
    uint16_t hot_bytes;
    uint16_t cold_bytes;
} MJExpansionCost;

/* Method-JIT optimization effort level selected before dominator build in
 * passes/pass.c. Values match _PyJitCompileEffort in jit_policy.h. */
typedef enum {
    MJ_EFFORT_LIGHT = 0, /* linear O(N) passes + pinned/fwd/known_zero/loop-annot */
    MJ_EFFORT_FULL  = 1, /* full optimization pipeline (MJ_PASS_ALL) */
} MJCompileEffort;

/* ---- Plan and EBB expansion caps ---- */

/* Maximum IR words fused into one EBB (full vs baseline tier). */
#define MJ_MAX_EBB_WORDS          64
#define MJ_MAX_EBB_WORDS_BASELINE 16

/* Maximum guard/checked-op side exits inside one MJBlock. */
#define MJ_MAX_BLOCK_GUARDS 128

/* Maximum template blocks supported by the method-JIT template expander. */
#define MJ_MAX_TPL_BLOCKS 128

/* Intra-EBB value, fact, field, and expression forwarding table caps. */
#define MJ_EBB_MAX_SLOTS  64
#define MJ_EBB_MAX_TPL    64
#define MJ_EBB_MAX_REFS   1024
#define MJ_EBB_MAX_FIELDS 128
#define MJ_EBB_MAX_EXPRS  128

/* Maximum deferred guard-fixup entries tracked per optimization pass. */
#define MJ_MAX_GUARD_FIXUPS 64

/* Maximum virtual-iterator loops lowered per compiled method. */
#define MJ_MAX_VITER_LOOPS 8

/* Inline unpack expansion budget: methods whose total lowered Unpack
 * elements exceed MJ_UNPACK_INLINE_BUDGET (or single unpacks wider than
 * MJ_UNPACK_SINGLE_INLINE_MAX) lower local-destination unpacks via a
 * compact polymorphic helper call to keep hot code within L1i. */
#define MJ_UNPACK_INLINE_BUDGET     128u
#define MJ_UNPACK_SINGLE_INLINE_MAX 12

/* ---- Entrypoint and leaf-compilation caps ---- */

/* Maximum C-stack frame bytes (above + frame_size) for a fast_entry callee. */
#define MJ_FAST_ENTRY_MAX_FRAME 512

/* Maximum IR words for a fast_entry callee. */
#define MJ_FAST_ENTRY_MAX_WORDS 1024

/* Speculative frameless register-arg leaf_entry limits. */
#define MJ_LEAF_MAX_WORDS  96
#define MJ_LEAF_MAX_LOCALS 12
#define MJ_LEAF_MAX_SLOTS  20
#define MJ_LEAF_MAX_BLOCKS 32
#define MJ_LEAF_MAX_FRAME  256

/* ---- Inliner budgets and caps (inline_{plan,vframe,call}.c) ---- */

#define MJ_INLINE_MAX_WORDS       384
#define MJ_INLINE_MAX_LOOP_WORDS   24
#define MJ_INLINE_MAX_HOT_WORDS   160
#define MJ_INLINE_PEA_BONUS        64
#define MJ_INLINE_POLY_HOT_WORDS  220
#define MJ_INLINE_MAX_SLOTS        64
#define MJ_INLINE_MAX_ARGS         12
#define MJ_INLINE_MAX_FREEVARS      8
#define MJ_INLINE_MAX_DEPTH         3
#define MJ_INLINE_MAX_WRITES        4
#define MJ_INLINE_CALLER_BUDGET   640
#define MJ_INLINE_MAX_CALLER_BLKS 2560
#define MJ_INLINE_NONLOOP_MAX_HOT_WORDS   24
#define MJ_INLINE_NONLOOP_CALLER_BUDGET  160
#define MJ_INLINE_NONLOOP_MAX_BLKS       384
#define MJ_INLINE_NONLOOP_POLY_HOT_WORDS  48
#define MJ_INLINE_MAX_TPL_BLOCKS  MJ_MAX_TPL_BLOCKS

/* L1i-aware hot-code byte ceilings for small-callee inlining (inline_plan.c).
 * Keeps compiled hot bodies within the 32 KB L1 instruction cache while
 * continuing to inline compact leaf helpers that cost no more than a call. */
#define MJ_INLINE_L1I_HOT_CEILING        28672u
#define MJ_INLINE_L1I_LARGE_CALLER_BYTES 14336u
#define MJ_INLINE_L1I_LARGE_SITE_MAX      1024u
#define MJ_INLINE_L1I_LARGE_PEA_MAX       1536u
#define MJ_INLINE_L1I_FULL_PEA_MAX         512u
#define MJ_INLINE_L1I_FULL_LEAF_MAX        384u
#define MJ_INLINE_L1I_HEAVY_WORD_MIN_B      80u
#define MJ_INLINE_L1I_HEAVY_LOOP_MAX      2048u

/* ---- Optimization pass caps (dom, licm, pea, rc) ---- */

/* Dominator analysis & cross-block fact tracking limits. */
#define MJ_DOM_MAX_SLOTS        64
#define MJ_DOM_MAX_LOOPS        64
#define MJ_DOM_MAX_TRACKED      16
#define MJ_DOM_MAX_EPOCH_CHECKS 4
#define MJ_DOM_MAX_HOT_SUCCS    (MJ_MAX_CASES + 32)

/* Loop-invariant code motion chain/use/guard/block caps (passes/licm.c). */
#define MJ_LICM_MAX_CHAINS     24
#define MJ_LICM_MAX_NODES      96
#define MJ_LICM_MAX_USES       256
#define MJ_LICM_MAX_FGUARDS    32
#define MJ_LICM_MAX_DOM_BLKS   64
#define MJ_LICM_MAX_MV2D       8
#define MJ_LICM_MAX_MV2D_ROWS  16
#define MJ_LICM_MAX_MV2D_USES  32

/* Partial escape analysis (PEA) object, CFG, and cloning budgets (passes/pea.c). */
#define MJ_PEA_MAX_ELEMS       4
#define MJ_PEA_MAX_ATTRS       6
#define MJ_PEA_MAX_BLOCKS     64
#define MJ_PEA_MAX_ALIASES     4
#define MJ_PEA_MAX_CTPL       32
#define MJ_PEA_MAX_CLONES     48
#define MJ_PEA_MAX_EXTRA_EXCL 16
#define MJ_PEA_MAX_CLONE_INSNS 2048u
#define MJ_PEA_MAX_EXITS      256

/* Virtual temporary promotion block/load tracking caps (passes/rc.c). */
#define MJ_REG_MAX_BLOCKS 16
#define MJ_REG_MAX_LOADS   8

/* ---- Codegen and register-allocation caps (codegen.c) ---- */

/* Maximum C-stack frame size (bytes) permitted for a compiled method. */
#define MJ_MAX_FRAME 65536

/* Maximum cross-block carried GPRs/FPRs, phi predecessors, and carry candidates. */
#define MJ_MAX_CARRY       8
#define MJ_MAX_PHI_PREDS   6
#define MJ_MAX_CARRY_CANDS (MJ_MAX_CARRY * 2)

/* Maximum SSA refs owned by a single block terminator (internal.h). */
#define MJ_MAX_TERM_REFS (_PyJIT_MAX_ARGS + 2)

#endif /* !Py_JIT_METHOD_POLICY_H */
