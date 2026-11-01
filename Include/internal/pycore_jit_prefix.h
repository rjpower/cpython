#ifndef Py_INTERNAL_JIT_PREFIX_H
#define Py_INTERNAL_JIT_PREFIX_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_ir.h"

#define _PY_JIT_PREFIX_MAX_WORDS 16
#define _PY_JIT_PREFIX_MAX_VALUES (2 + _PY_JIT_PREFIX_MAX_WORDS)
#define _PY_JIT_PREFIX_SCRATCH_VALUES (_PY_JIT_PREFIX_MAX_VALUES + 2)
#define _PY_JIT_PREFIX_MAX_INPUTS 2
#define _PY_JIT_PREFIX_MAX_OUTPUTS 2
#define _PY_JIT_PREFIX_THRESHOLD 64
#define _PY_JIT_PREFIX_PLAN_VERSION 2

enum {
    _PY_JIT_PREFIX_INT32 = 1,
    _PY_JIT_PREFIX_FLOAT64,
};

enum {
    _PY_JIT_PREFIX_CONST_INT = 1,
    _PY_JIT_PREFIX_ADD,
    _PY_JIT_PREFIX_SUBTRACT,
    _PY_JIT_PREFIX_MULTIPLY,
    _PY_JIT_PREFIX_FLOOR_TWO,
};

typedef struct {
    uint8_t kind;
    uint8_t dst;
    uint8_t lhs;
    uint8_t rhs;
    int32_t immediate;
} _PyJitPrefixOp;

typedef struct {
    uint16_t home;
    uint8_t kind;
    uint8_t value;
    /* IEEE-754 bits, not a stackref encoding; used only for FLOAT64. */
    uint64_t literal_bits;
} _PyJitPrefixOutput;

typedef struct _PyJitPrefixPlan {
    uint32_t version;
    uint32_t first_word;
    uint32_t continuation_word;
    uint16_t nslots;
    uint16_t nlocalsplus;
    uint8_t ninputs;
    uint8_t nwritable;
    uint8_t noutputs;
    uint8_t nops;
    uint8_t nvalues;
    uint8_t arithmetic_ops;
    uint16_t input_homes[_PY_JIT_PREFIX_MAX_INPUTS];
    uint16_t writable_homes[_PY_JIT_PREFIX_MAX_WORDS];
    _PyJitPrefixOutput outputs[_PY_JIT_PREFIX_MAX_OUTPUTS];
    _PyJitPrefixOp ops[_PY_JIT_PREFIX_MAX_WORDS];
} _PyJitPrefixPlan;

typedef struct {
    /* Entry i is meaningful only for an INT32 output and Run success. */
    int32_t integers[_PY_JIT_PREFIX_MAX_OUTPUTS];
} _PyJitPrefixResult;

enum {
    _PY_JIT_PREFIX_FAULT_NONE,
    _PY_JIT_PREFIX_FAULT_OWNER,
    _PY_JIT_PREFIX_FAULT_MAP,
    _PY_JIT_PREFIX_FAULT_PROTECT,
    _PY_JIT_PREFIX_FAULT_CAPACITY,
};

typedef struct {
    uintptr_t address;
    size_t mapping_size;
    size_t code_size;
    size_t owner_size;
    unsigned int spills;
} _PyJitPrefixNativeInfo;

/* Cold scalar-only owner construction; NULL does not set a Python error.
 * Run and GetNativeInfo require an owned Plan, never a Probe stack candidate. */
PyAPI_FUNC(_PyJitPrefixPlan *) _PyJitPrefix_CompilePlan(
    const _PyJitPrefixPlan *plan, int fault_stage);
PyAPI_FUNC(void) _PyJitPrefix_FreePlan(_PyJitPrefixPlan *plan);
PyAPI_FUNC(int) _PyJitPrefix_GetNativeInfo(const _PyJitPrefixPlan *plan,
    _PyJitPrefixNativeInfo *info);

/* Pure lowest-site discovery; never patches, owns or increments a site.
 * No allocation or Python error manipulation. A view points to candidate or
 * exec-owned immutable storage; never retain the caller's candidate. */
PyAPI_FUNC(int) _PyJitPrefix_Probe(PyCodeObject *co, _PyCodeExec *exec,
    _PyJitPrefixPlan *candidate, const _PyJitPrefixPlan **view);

/* Call only at the owned selected head after all live-entry guards pass.
 * Count eligible calls and compile the candidate at the threshold. */
PyAPI_FUNC(int) _PyJitPrefix_NoteEligible(PyCodeObject *co, _PyCodeExec *exec,
    const _PyJitPrefixPlan *view, const _PyJitPrefixPlan **active);

/* The native leaf has no Python/frame pointers, calls, allocation, owner
 * operations or error manipulation. Scratch may change on decline; outputs
 * are usable only when the return value is 1. */
PyAPI_FUNC(int) _PyJitPrefix_Run(const _PyJitPrefixPlan *plan,
    const int32_t inputs[_PY_JIT_PREFIX_MAX_INPUTS],
    int32_t scratch[_PY_JIT_PREFIX_SCRATCH_VALUES], _PyJitPrefixResult *result);

extern void _PyJitPrefix_Disable(_PyCodeExec *exec);
extern int _PyJitPrefix_HasMonitoring(PyCodeObject *code);
extern void _PyJitPrefix_Clear(_PyCodeExec *exec);
extern size_t _PyJitPrefix_SizeOf(const _PyCodeExec *exec);
extern void _PyJitPrefix_NoteSuccess(_PyCodeExec *exec);
extern void _PyJitPrefix_NoteDecline(_PyCodeExec *exec);
/* Internal one-shot fault for the cold allocation branch, never entry policy. */
PyAPI_FUNC(int) _PyJitPrefix_FailNextAllocation(_PyCodeExec *exec, int fault_stage);
PyAPI_FUNC(void) _PyJitPrefix_GetStats(const _PyCodeExec *exec,
    uint64_t *successes, uint64_t *declines, unsigned int *eligible,
    int *active, int *success_seen, int *counters_available);

struct _PyInterpreterFrame;
/* Entry is the selected interior head, with original homes and instr_ptr.
 * NULL declines without changing the caller's PC. A continuation is returned
 * only after the frame-home transaction has committed successfully. */
PyAPI_FUNC(_PyIRWord *) _PyJitPrefix_TryEntry(PyThreadState *tstate,
    struct _PyInterpreterFrame *frame, _PyIRWord *next_instr);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_PREFIX_H */
