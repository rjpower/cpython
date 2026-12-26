/*
 * Pure immutable bytecode source metadata (_PyBcFacts) and static bytecode
 * queries derived solely from co_code, co_linetable, and co_exceptiontable.
 *
 * This module sits strictly on the source-bytecode side of the compiler
 * boundary: it has zero dependencies on Register IR (_PyCode_IR*, _co_exec,
 * _PyCode_OffsetWord, _PyCode_WordOffset, or _PyIR_*).  All static questions
 * upstream CPython answers from bytecode (co_branches(), runtime branch/jump
 * coordinates, async-for topology, YIELD_VALUE anchors, line starts, and
 * f_lineno stack-shape target selection) route through this single source of
 * truth so lowered/pruned IR can never hide or distort bytecode metadata.
 *
 * _PyBcFacts is packed into a single flat buffer (typically trailing inside
 * _PyCoMonitoringData) so unmonitored code pays zero allocation cost and
 * code deallocation frees it automatically with zero leaks.
 */

#ifndef Py_INTERNAL_BYTECODE_SOURCE_H
#define Py_INTERNAL_BYTECODE_SOURCE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pycore_structs.h"       // _Py_CODEUNIT

/* Typed bytecode coordinate in co_code code units (2 bytes per unit).
 * Prevents accidental mixing of byte offsets, code-unit offsets, and IR words. */
typedef struct {
    int32_t unit;
} PyBcPC;

#define _PyBc_NO_PC ((PyBcPC){-1})

static inline bool
_PyBc_IsValid(PyBcPC pc)
{
    return pc.unit >= 0;
}

static inline int
_PyBc_ToBytes(PyBcPC pc)
{
    return pc.unit < 0 ? -1 : pc.unit * (int)sizeof(_Py_CODEUNIT);
}

static inline PyBcPC
_PyBc_FromBytes(int byte_offset)
{
    return byte_offset < 0
        ? _PyBc_NO_PC
        : (PyBcPC){byte_offset / (int)sizeof(_Py_CODEUNIT)};
}

typedef enum {
    _PY_BC_BRANCH_COND = 0,
    _PY_BC_BRANCH_FOR_ITER = 1,
    _PY_BC_BRANCH_ASYNC_FOR = 2,
} _PyBcBranchKind;

/* Upstream co_branches() triple in code-unit coordinates, paired with the
 * instruction unit that emitted it (END_ASYNC_FOR for async-for branches). */
typedef struct {
    PyBcPC inst;      /* bytecode instruction unit owning this branch */
    PyBcPC src;       /* reported source unit (co_branches()[0]) */
    PyBcPC left;      /* fallthrough target unit (co_branches()[1]) */
    PyBcPC right;     /* taken target unit (co_branches()[2]) */
    uint8_t has_left; /* 1 if NOT_TAKEN / BRANCH_LEFT exists (0 for async comps) */
    uint8_t kind;     /* _PyBcBranchKind */
} _PyBcBranch;

typedef enum {
    _PY_BC_ANCHOR_YIELD_VALUE = 1,
    _PY_BC_ANCHOR_JUMP = 2,
} _PyBcAnchorKind;

/* Static bytecode anchor (YIELD_VALUE or monitored JUMP_FORWARD/JUMP_BACKWARD). */
typedef struct {
    PyBcPC start;     /* first unit, including any leading EXTENDED_ARG */
    PyBcPC op;        /* opcode unit */
    PyBcPC target;    /* jump destination unit (for JUMP), or _PyBc_NO_PC */
    uint8_t kind;     /* _PyBcAnchorKind */
} _PyBcAnchor;

/* Immutable per-code bytecode facts built once into a single flat buffer. */
typedef struct _PyBcFacts {
    _PyBcBranch *branches;  /* ascending by inst.unit (co_branches() order) */
    uint32_t nbranches;
    _PyBcAnchor *anchors;   /* ascending by start.unit */
    uint32_t nanchors;
    int32_t *line_starts;   /* sorted, deduplicated line numbers from co_linetable */
    uint32_t nlines;
} _PyBcFacts;

/* Pure bytecode jump-target selection result (stage 1 of frame.f_lineno). */
typedef struct {
    bool analyzed;       /* true if bytecode stack model succeeded */
    bool accepted;       /* true if upstream accepted a target on new_lineno */
    bool stack_too_deep; /* true if current stack exceeded max analysis depth */
    bool error;          /* true if an exception (e.g. MemoryError) was set */
    PyBcPC best;         /* chosen target instruction (may be END_FOR) */
    PyBcPC landing;      /* post-END_FOR/POP_ITER landing unit (or best) */
} _PyBcJumpTarget;

/* Optional caller predicate for walking back across elided leading loads
 * within the same lowered execution span without exposing IR types here. */
typedef bool (*_PyBc_SameSpanFn)(PyCodeObject *code, PyBcPC pc, void *ctx);

/* ---- Flat-buffer construction ---- */

extern int _PyBc_FactsMeasure(PyCodeObject *code, size_t *size_out);
extern _PyBcFacts *_PyBc_FactsInitInPlace(PyCodeObject *code,
                                          void *buf, size_t buf_size);

/* ---- Static branch, jump, yield, and line queries ---- */

extern bool _PyBc_NextBranch(PyCodeObject *code, int32_t *cursor_unit,
                             _PyBcBranch *out);

extern const _PyBcBranch *_PyBc_FindBranchInSpan(const _PyBcFacts *facts,
                                                 PyBcPC start, PyBcPC end);
extern const _PyBcBranch *_PyBc_FindAsyncForInSpan(const _PyBcFacts *facts,
                                                   PyBcPC start, PyBcPC end);
extern bool _PyBc_ResolveBranchInSpan(PyCodeObject *code,
                                      const _PyBcFacts *facts,
                                      PyBcPC start, PyBcPC end,
                                      bool is_send, bool is_end_async_for,
                                      _PyBcBranch *out);

extern bool _PyBc_IsMonitoredJump(PyCodeObject *code, const _PyBcFacts *facts,
                                  PyBcPC start);
extern PyBcPC _PyBc_JumpDest(PyCodeObject *code, const _PyBcFacts *facts,
                             PyBcPC start);
extern PyBcPC _PyBc_FindYieldInSpan(PyCodeObject *code, const _PyBcFacts *facts,
                                    PyBcPC start, PyBcPC end);
extern int _PyBc_FirstLineAtOrAfter(PyCodeObject *code, const _PyBcFacts *facts,
                                    int lineno);

/* ---- Pure bytecode f_lineno target selection ---- */

extern _PyBcJumpTarget _PyBc_SelectJumpTarget(PyCodeObject *code,
                                              PyBcPC anchor,
                                              bool anchor_exact,
                                              int new_lineno,
                                              _PyBc_SameSpanFn same_span,
                                              void *same_span_ctx);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_BYTECODE_SOURCE_H */
