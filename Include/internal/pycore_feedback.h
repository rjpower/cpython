#ifndef Py_INTERNAL_FEEDBACK_H
#define Py_INTERNAL_FEEDBACK_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_backoff.h"     // _Py_BackoffCounter
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_UINT16_RELAXED
#include "pycore_pymem.h"       // _PyMem_NoScanFree()
#include "pycore_value.h"       // _PyValueGuarded
#include "opcode_ids.h"         // RESUME, LOAD_ATTR, ...
#include "ir_handler_ids.h"     // IR_H_*

/* Typed feedback.
 *
 * Every instruction of a family below, and every conditional branch, owns
 * one feedback entry unless the vector is full.  The assembler places the
 * entries in 8-byte units, entry 0 last, each ending by entry 0, and
 * stores in the IR word the field at which its entry starts, counted up
 * toward entry 0 (Include/internal/pycore_ir.h).  The code object keeps one
 * 32-bit initialiser per entry, in order of address: its kind, its unit and
 * the operand that does not fit the word (_PyIR_FBINIT).  At the first call
 * the executing copy is allocated with the entries before the words:
 *
 *     | entries | entry 0 | _PyFbBlock | _PyCodeExec | words |
 *
 * Entry 0 is shared by every instruction that has no entry of its own: the
 * instructions past the limit of the vector.  It never
 * specialises, because its counter never triggers.  dis reads the entries of the executing copy for
 * show_caches and adaptive.
 *
 * Each entry begins with a 16-byte header.  The entry type of each family,
 * and so its kind and size, is the family's schema in
 * Tools/cases_generator/rop_catalog.py (FB_LAYOUT), from which the
 * instruction contract's fb_kind and fb_size (Include/internal/pycore_ir.h)
 * come.  Entry 0 is a header of kind COUNTER.
 *
 * The truth families (Truth, BranchTruth) have UNARY entries: the counter drives
 * adaptation, and no oparg is kept.
 *
 * Fields carry the names of the cache effects of the stack ops, such as
 * type_version.
 *
 * Writers: the generic instruction advances the counter, and
 * Python/specialize.c writes everything else.  A specialisation starts its
 * counter at the cooldown value and every deoptimisation advances it, so the
 * counter already holds the misses since the last specialisation, and no
 * fast path writes misses.
 *
 * Specialisation re-specialises to the newest observation, as before, and
 * keeps up to four observations of a site that changes type in a
 * polymorphic table (state POLY); a fifth sets state MEGA.  Poly tables are
 * allocated on demand in an array owned by the block.
 */

typedef enum {
    FB_COUNTER,
    FB_UNARY,
    FB_BINARY,
    FB_ATTR,
    FB_GLOBAL,
    FB_CALL,
    FB_COMPARE,
    FB_CONTAINS,
} _PyFbKind;

typedef enum {
    FB_COLD,        // never specialised
    FB_MONO,        // specialised for one observation
    FB_POLY,        // the poly table holds two to four observations
    FB_MEGA,        // more than four observations
    FB_OFF,         // specialisation disabled; not entered yet
} _PyFbState;

#define FB_POLY_SIZE 4

typedef struct {
    uint8_t kind;                   // _PyFbKind
    uint8_t state;                  // _PyFbState
    _Py_BackoffCounter counter;     // warmup, cooldown and backoff
    /* The specialised arm (declared) that the word held before its current
     * specialised arm, or 0: a word whose specialisation would return to it
     * goes to its generic arm for good (specialize.c, toward_generic()) */
    uint16_t prior;
    /* 1 once a JIT stub of the word was reached: the word has run, even if
     * its generic arm did not move the counter (Python/jit.c) */
    uint8_t jit_reached;
    /* 1 once a compiled word missed to the evaluator: the next
     * compile gives the word a generic fallback (Python/jit.c) */
    uint8_t jit_missed;
    uint32_t arg;                   // the oparg, for IR formats that keep it here
    uint32_t poly;                  // 0, or the byte offset of the site's poly table plus
                                    // sizeof(_PyFbPoly): see _PyFb_PolyOf()
} _PyFbHeader;

// TO_BOOL, UNPACK_SEQUENCE, FOR_ITER, GET_ITER, SEND
typedef struct {
    _PyFbHeader h;
    uint32_t type_version;          // operand type; guarded by TO_BOOL_ALWAYS_TRUE
    uint32_t container_shape;       // observed _Py_FB_CSHAPE_* bits (0 if unobserved)
} _PyFbUnary;

// BINARY_OP, STORE_SUBSCR
typedef struct {
    _PyFbHeader h;
    uint32_t lhs_version;           // operand types; the PyMethod arm guards them
    uint32_t rhs_version;
    const void *descr;              // _PyBinaryOpSpecializationDescr for BINARY_OP_EXTEND
    PyFunctionObject *method;       // the PyMethod arms' function, non-owning: it is the
                                    // left type's dunder, which the type's version keeps
    uint32_t func_version;          // the function's version
    union {
        uint32_t rhs_kind;          // the PyMethod arms' right operand: 0 an object, 1 an inline
                                    // int, 2 an inline float
        uint32_t container_shape;   // GetItem/SetItem observed _Py_FB_CSHAPE_* bits
    };
} _PyFbBinary;

/* LOAD_ATTR, STORE_ATTR, LOAD_SUPER_ATTR.  The shape fields are used with
 * Py_SHAPES (Include/internal/pycore_dict.h). */
typedef struct {
    _PyFbHeader h;
    uint32_t type_version;          // Py_TYPE(owner)
    union {
        uint32_t dict_version;      // LOAD_ATTR_MODULE: keys version of the module dict
        uint32_t func_version;      // property getter or __getattribute__
        uint32_t class_version;     // owner, for loads from a class
        uint32_t shape;             // the owner's shape index
    };
    union {
        uint32_t index;
        uint32_t offset;
        uint32_t hint;
        uint32_t dictoffset;
    };
    uint32_t read_kind;             // checked indexed-read nomination, or zero
    union {                         // non-owning; valid while the versions match
        PyObject *descr;
        PyObject *fget;
        PyObject *getattribute;
        uint32_t shape_to;          // STORE_ATTR_SHAPE_ADD: the shape after the store
    };
    // A guarded word must not share storage with native pointer/shape fields.
    // Instance class values and methods use type_version; direct class values use
    // class_version and, when required, the metaclass type_version guard.
    _PyValueGuarded class_value;
} _PyFbAttr;

static_assert(sizeof(_PyFbAttr) == 48,
              "attribute feedback size changed");

#define _Py_FB_READ_SHAPE 1u

// LOAD_GLOBAL
typedef struct {
    _PyFbHeader h;
    uint32_t globals_version;       // keys versions of globals and builtins
    uint32_t builtins_version;
    uint32_t index;
    uint32_t _pad;
} _PyFbGlobal;

// CALL, CALL_KW, CALL_FUNCTION_EX
#define _Py_CALL_BIND_KEYWORD_CAPACITY 3

/* How the call at a site fills the frame of the Python function it calls.
 * Everything here follows from the function's code and the
 * shape of the site (the number of positional operands, whether the self
 * operand is skipped, the keyword names), which the guarded function version
 * fixes; the function's own mutable parts are read at the call:
 * __defaults__ for the parameters named by default_mask (its length must
 * reach need), and __kwdefaults__ for the keyword-only parameters named by
 * kwonly_mask.  The plan is an input of the binder in Python/ceval.c, which
 * fills the frame from it without searching or counting; calls that no plan
 * describes (flags without _Py_CALL_BIND_VALID) take the generic binder.
 *
 * A site keeps the plan in its feedback.  The calls that cannot (an
 * unspecialized CALL, a CALL_FUNCTION_EX whose tuple has any length) build
 * one on the stack with _PyBindPlan_Init() and bind through the same code. */
typedef struct {
    /* Where each keyword name goes: a parameter's slot, or
     * _Py_CALL_BIND_TO_KWARGS for a name that **kwargs takes. */
    uint16_t keyword_dest[_Py_CALL_BIND_KEYWORD_CAPACITY];
    uint16_t flags;                 // _Py_CALL_BIND_*
    uint16_t default_mask;          // positional slots that __defaults__ fills
    uint16_t kwonly_mask;           // keyword-only parameters (bit j: the
                                    // j-th) that __kwdefaults__ fills
    uint8_t positional;             // operands that are positional arguments
    uint8_t filled;                 // those that named parameters take
    uint8_t need;                   // the defaults the function must have
    uint8_t keywords;               // keyword operands (a CALL_KW)
} _PyBindPlan;

#define _Py_CALL_BIND_VALID 1       // the plan describes the call
#define _Py_CALL_BIND_SKIP 2        // the self operand is NULL: skipped
#define _Py_CALL_BIND_VARARGS 4     // the code has *args
#define _Py_CALL_BIND_NEW_KWARGS 8  // **kwargs is a new dict (else see VIRTUAL)
#define _Py_CALL_BIND_VIRTUAL_KWARGS 16 // the callee's **kwargs stays pending
#define _Py_CALL_BIND_GENERATOR 32  // the call creates the generator that
                                    // holds the arguments (_PyGen_NewCall)
#define _Py_CALL_BIND_LEAD 128      // the receiver of an expanded bound method
                                    // is the first positional argument
#define _Py_CALL_BIND_GENERAL 64    // the call needs more than the straight
                                    // line: *args, **kwargs, keyword-only
                                    // defaults or a generator
#define _Py_CALL_BIND_TO_KWARGS UINT16_MAX

/* The most positional parameters and keyword-only parameters a plan
 * describes (its masks), and the most extra positional arguments for *args
 * that the in-place binding gathers. */
#define _Py_CALL_BIND_SLOTS_MAX 16
#define _Py_CALL_BIND_EXTRAS_MAX 8

/* The facts of an exact call's callee (Call.Exact, Call.BoundExact,
 * Call.Generator) and of the site, which follow from the callee's code and
 * the word: a function's version is its code's (co_version, unique to the
 * code), so they hold while the site's version guard passes, and the
 * function keeps the code and its executing copy alive.  Classification
 * checked co_argcount against the site's operands, with the self operand
 * present or not as self_present says, which the guards test again. */
typedef struct {
    const struct _PyCodeExec *exec; // the code's executing copy
    uint16_t nslots;                // the frame's slots
    uint16_t operands;              // the operands the callee takes ...
    uint8_t first;                  // ... from this one (1: past a NULL self)
    uint8_t closure;                // the code has free variables
    uint8_t self_present;
    uint8_t _pad;
} _PyFbCallee;

static_assert(sizeof(_PyFbCallee) == sizeof(_PyBindPlan),
              "the callee's facts share the plan's storage");

/* A bound call's binding and its function's method definition
 * (pycore_rop_bind.h), written together: py.Call.Bound<n> guards that the
 * callable's definition is def, then calls the binding */
typedef struct {
    const struct _PyRopBinding *binding;
    const PyMethodDef *def;
} _PyFbBound;

static_assert(sizeof(_PyFbBound) <= sizeof(_PyBindPlan),
              "the binding shares the plan's storage");

/* What the generic call arms (Call.Generic, CallKw.Generic) saw called at a
 * site, kept apart from the fields above: a specialised arm that misses runs
 * the generic arm on the same entry and still needs them.
 *
 * last is the callable that the site called most recently, as its word
 * (_PyValue_Word: each value has one encoding).  The arms test only that,
 * and count a repeat: the target is unchanged.  key names the target and is worked out of line when last
 * differs: _PyFbCallKey_NONE (nothing seen), the function version of a Python
 * function that has one (so two closures of one code are one target),
 * _PyFbCallKey_OBJECT (any other callable, which last then identifies), or
 * _PyFbCallKey_MEGA (a second, different target was seen).  count saturates.
 *
 * The entry holds no reference.  last is only compared, never dereferenced,
 * and the callable may be freed and its address reused, so the entry is a
 * hint: a consumer guards what it relies on (the function version, the
 * type) at the site, as every specialised arm does. */
typedef struct {
    uintptr_t last;
    uint32_t key;
    uint32_t count;
} _PyFbCallTarget;

#define _PyFbCallKey_NONE 0
#define _PyFbCallKey_OBJECT 1
#define _PyFbCallKey_MEGA UINT32_MAX    // a function version never reaches it

typedef struct {
    _PyFbHeader h;
    union {
        uint32_t func_version;      // the callee's, or Call.Init's cached __init__'s
        uint32_t container_shape;   // Call.DescriptorFast/BuiltinFast observed _Py_FB_CSHAPE_* bits
    };
    union {
        uint32_t callable_type_version; // recorded but not guarded
        uint32_t type_version;      // Call.Init: the class, which it guards
    };
    // A general call's plan, or an exact call's callee
    union {
        _PyBindPlan plan;
        _PyFbCallee callee;
        _PyFbBound bound;
    };
    _PyFbCallTarget seen;           // the generic arms' record; kept by a respecialisation
} _PyFbCall;

// The callable differs from `last`: record its key and make it `last` (Python/specialize.c)
PyAPI_FUNC(void) _PyRop_RecordCallTargetChange(_PyFbCallTarget *seen, PyValueBorrow fn);
PyAPI_FUNC(int) _PyRop_ClassifyCallLogged(_PyInstr *site, _PyFbCall *fb, PyValueBorrow fn,
                                          const _PyIRWord *head);

// The part of the entry that a specialiser rewrites: all but `seen`
#define _PyFbCall_SPECIALISED_SIZE \
    (offsetof(_PyFbCall, seen) - sizeof(_PyFbHeader))

// COMPARE_OP: the arm the operand types selected (Python/register_ops/tests.rop)
typedef struct {
    _PyFbHeader h;
    uint32_t kind;
    uint32_t container_shape;       // TestBranch.{Dict,Set} observed _Py_FB_CSHAPE_* bits
} _PyFbCompare;

// CONTAINS_OP: the arm the container's type selected, and that type's version
typedef struct {
    _PyFbHeader h;
    union {
        uint32_t kind;
        uint32_t container_shape;   // Contains.{Dict,Set} observed _Py_FB_CSHAPE_* bits
    };
    uint32_t type_version;
} _PyFbContains;

static_assert(sizeof(_PyFbUnary) == sizeof(_PyFbHeader) + 8,
              "unary feedback size changed");
static_assert(sizeof(_PyFbBinary) == sizeof(_PyFbHeader) + 16 + 2 * sizeof(void *),
              "binary feedback size changed");
static_assert(sizeof(_PyFbCompare) == sizeof(_PyFbHeader) + 8,
              "compare feedback size changed");
static_assert(sizeof(_PyFbContains) == sizeof(_PyFbHeader) + 8,
              "contains feedback size changed");
static_assert(sizeof(_PyFbCall) == sizeof(_PyFbHeader) + 24 + sizeof(_PyFbCallTarget),
              "call feedback size changed");

/* Observed container shape bitmask stored in existing padding or mutually
 * exclusive union fields of _PyFbUnary, _PyFbBinary, _PyFbCompare,
 * _PyFbContains, and _PyFbCall (zero extra memory).  Bits accumulate
 * monotonically across observations so Method-JIT container planning can
 * distinguish monomorphic vs polymorphic key kinds, dict index widths, and
 * dict key-table layouts. */
#define _Py_FB_CSHAPE_KEY_STR      (1u << 0)  /* exact str key */
#define _Py_FB_CSHAPE_KEY_INT51    (1u << 1)  /* inline int51 key (!= -1) */
#define _Py_FB_CSHAPE_KEY_PTR      (1u << 2)  /* PyObject_GenericHash object key */
#define _Py_FB_CSHAPE_KEY_OTHER    (1u << 3)  /* any other key (tuple, float, -1, etc.) */
#define _Py_FB_CSHAPE_KEY_MASK     0x0Fu

#define _Py_FB_CSHAPE_IDX_U8       (1u << 4)  /* dict dk_log2_size <= 7 */
#define _Py_FB_CSHAPE_IDX_U16      (1u << 5)  /* dict 8 <= dk_log2_size <= 15 */
#define _Py_FB_CSHAPE_IDX_U32      (1u << 6)  /* dict dk_log2_size >= 16 */
#define _Py_FB_CSHAPE_IDX_MASK     0x70u

#define _Py_FB_CSHAPE_DK_UNICODE   (1u << 7)  /* combined DICT_KEYS_UNICODE */
#define _Py_FB_CSHAPE_DK_GENERAL   (1u << 8)  /* combined DICT_KEYS_GENERAL */
#define _Py_FB_CSHAPE_DK_SPLIT     (1u << 9)  /* split dict (ma_values != NULL) */
#define _Py_FB_CSHAPE_DK_MASK      0x380u

#define _Py_FB_CSHAPE_VALID        (1u << 31)

static inline uint32_t
_PyFb_ContainerShape(const _PyFbHeader *h)
{
    if (h == NULL || h->kind == FB_COUNTER) {
        return 0;
    }
    uint32_t raw = 0;
    switch (h->kind) {
        case FB_UNARY:
            raw = ((const _PyFbUnary *)h)->container_shape;
            break;
        case FB_BINARY:
            raw = ((const _PyFbBinary *)h)->container_shape;
            break;
        case FB_COMPARE:
            raw = ((const _PyFbCompare *)h)->container_shape;
            break;
        case FB_CONTAINS:
            raw = ((const _PyFbContains *)h)->container_shape;
            break;
        case FB_CALL:
            raw = ((const _PyFbCall *)h)->container_shape;
            break;
        default:
            return 0;
    }
    return (raw & _Py_FB_CSHAPE_VALID) ? raw : 0;
}

/* Describe a call of code that passes positional operands (the receiver of
 * an expanded method, lead, counts among them), skips the self operand if
 * skip, and has kwcount keywords at the destinations dests.  Returns 0
 * (the plan is not valid) for a call that only the generic binder takes.
 * Does not copy dests: a site's plan keeps up to
 * _Py_CALL_BIND_KEYWORD_CAPACITY of them. */
extern int _PyBindPlan_Init(_PyBindPlan *plan, PyCodeObject *code,
                            int positional, int skip, int lead,
                            const uint16_t *dests, int kwcount);

/* _PyBindPlan_Init() for a call without keywords, from the executing copy of
 * code when it holds the plan of the same shape, which it keeps for the next
 * call: the generic CALL and CALL_FUNCTION_EX of a site that does not hold a
 * plan (a polymorphic callee) derive it once per code and shape. */
extern int _PyBindPlan_ForCall(_PyBindPlan *plan, PyCodeObject *code,
                               int positional, int skip, int lead);

/* One row per observation.  type_version[i] is the first version of the
 * observation and aux[i] the second: the operand types for BINARY, the
 * receiver type and the dict, function or class version for ATTR, the
 * function and callable type versions for CALL. index[i] and payload[i] hold
 * the entry's index and non-owning payload, interpreted by handler[i]. */
typedef struct {
    union {
        struct {
            union {
                const void *descr;
                uint32_t shape_to;
                uint32_t read_kind;         // scalar SHAPE-read capability, never a pointer
            };
            _PyValueGuarded class_value;
        };
        _PyFbCallee callee;
    };
} _PyFbPayload;

static_assert(sizeof(_PyFbPayload) == 16, "feedback payload size changed");

typedef struct {
    uint32_t type_version[FB_POLY_SIZE];
    uint32_t aux[FB_POLY_SIZE];
    uint32_t index[FB_POLY_SIZE];
    uint16_t handler[FB_POLY_SIZE];
    _PyFbPayload payload[FB_POLY_SIZE];
} _PyFbPoly;

static_assert(sizeof(_PyFbPoly) == 120, "polymorphic feedback size changed");

typedef struct _PyFbBlock {
    uint32_t size;          // bytes from the first entry to the end of the block
    uint32_t npoly;         // poly tables in use; capacity is npoly rounded up to a power of 2
    _PyFbPoly *poly;
} _PyFbBlock;

/* The poly table of a site whose header has H->poly set.  The header holds the
 * table's byte offset plus one table size, so that zero means none and the
 * evaluator's read is one add with the subtraction folded into the load. */
static inline _PyFbPoly *
_PyFb_PolyOf(_PyFbBlock *block, const _PyFbHeader *h)
{
    assert(h->poly >= sizeof(_PyFbPoly));
    return (_PyFbPoly *)((char *)block->poly + h->poly - sizeof(_PyFbPoly));
}

/* The entry type and kind of each family (_PyFb_LOAD_ATTR and so on) are
 * in the instruction contract: Include/internal/pycore_ir_metadata.h, from
 * the schemas in Tools/cases_generator/rop_catalog.py. */

/* Free the poly tables of a block whose bytecode copy is being freed. */
static inline void
_PyFb_Clear(_PyFbBlock *block)
{
    _PyMem_NoScanFree(block->poly);
    block->poly = NULL;
    block->npoly = 0;
}

/* Adaptive specialization counter helpers and feedback state queries.
 *
 * A value of 1 means that we attempt to specialize the *second* time each
 * instruction is executed. Executing twice is a much better indicator of
 * "hotness" than executing once, while keeping warmup latency minimal. */
#define ADAPTIVE_WARMUP_VALUE 1
#define ADAPTIVE_WARMUP_BACKOFF 1

/* A value of 52 means that we attempt to re-specialize after 53 misses (a prime
 * number, useful for avoiding artifacts if every nth value is a different type).
 * Setting backoff to 0 resets the counter to the same state as a warming-up
 * instruction (value == 1, backoff == 1) after deoptimization. */
#define ADAPTIVE_COOLDOWN_VALUE 52
#define ADAPTIVE_COOLDOWN_BACKOFF 0

static inline _Py_BackoffCounter
adaptive_counter_bits(uint16_t value, uint16_t backoff)
{
    return make_backoff_counter(value, backoff);
}

static inline _Py_BackoffCounter
adaptive_counter_warmup(void)
{
    return adaptive_counter_bits(ADAPTIVE_WARMUP_VALUE,
                                 ADAPTIVE_WARMUP_BACKOFF);
}

static inline _Py_BackoffCounter
adaptive_counter_cooldown(void)
{
    return adaptive_counter_bits(ADAPTIVE_COOLDOWN_VALUE,
                                 ADAPTIVE_COOLDOWN_BACKOFF);
}

static inline _Py_BackoffCounter
adaptive_counter_backoff(_Py_BackoffCounter counter)
{
    return restart_backoff_counter(counter);
}

/* Whether a specialized site has missed at least once since its current
 * specialization was installed (cooled down from the initial cooldown counter,
 * recorded a JIT miss, or transitioned to polymorphic/megamorphic). */
static inline int
_PySpec_FbHasMissed(const _PyFbHeader *h)
{
    if (h == NULL) {
        return 0;
    }
    return h->state == FB_POLY || h->state == FB_MEGA || h->jit_missed ||
           FT_ATOMIC_LOAD_UINT16_RELAXED(h->counter.value_and_backoff) !=
               adaptive_counter_cooldown().value_and_backoff;
}

/* Whether a generic site has already attempted adaptation and backed off past
 * the initial warmup backoff (or has no dedicated entry / is megamorphic). */
static inline int
_PySpec_FbTriedAdapting(const _PyFbHeader *h)
{
    if (h == NULL || h->kind == FB_COUNTER || h->state == FB_MEGA) {
        return 1;
    }
    uint16_t backoff =
        FT_ATOMIC_LOAD_UINT16_RELAXED(h->counter.value_and_backoff) & BACKOFF_MASK;
    return backoff > ADAPTIVE_WARMUP_BACKOFF;
}

/* Residual call/attr/item helpers and Span<O> builders
 * (defined in Python/ceval_call.c). */
struct _PyInterpreterFrame;
PyAPI_FUNC(PyValue) _PyRop_CallResidualPython(PyThreadState *tstate,
                                              struct _PyInterpreterFrame *frame,
                                              PyValueBorrow fn,
                                              const uint64_t *head);
PyAPI_FUNC(PyValue) _PyRop_CallResidualPythonEx(PyThreadState *tstate,
                                                struct _PyInterpreterFrame *frame,
                                                PyValueBorrow fn,
                                                const uint64_t *head);
PyAPI_FUNC(PyValue) _PyRop_CallResidualInit(PyThreadState *tstate,
                                            struct _PyInterpreterFrame *frame,
                                            PyValueBorrow cls,
                                            const uint64_t *head);
PyAPI_FUNC(PyValue) _PyRop_CallNativeExDirect(PyThreadState *tstate,
                                              struct _PyInterpreterFrame *frame,
                                              PyValueBorrow fn,
                                              const uint64_t *head);
PyAPI_FUNC(PyValue) _PyRop_ResidualGetAttr(struct _PyInterpreterFrame *frame,
                                           PyValueBorrow obj, PyObject *name,
                                           const uint64_t *head);
PyAPI_FUNC(PyValue) _PyRop_ResidualGetItem(struct _PyInterpreterFrame *frame,
                                           PyValueBorrow obj,
                                           PyValueBorrow key,
                                           const uint64_t *head);
PyAPI_FUNC(PyValue) _PyRop_ResidualBinary(struct _PyInterpreterFrame *frame,
                                          PyValueBorrow lhs,
                                          PyValueBorrow rhs,
                                          int64_t op,
                                          const uint64_t *head);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_FEEDBACK_H */
