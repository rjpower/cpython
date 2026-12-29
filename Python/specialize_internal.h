/* Private header shared between Python/specialize.c, Python/specialize_attr.c,
 * and Python/specialize_call.c. */
#ifndef Py_SPECIALIZE_INTERNAL_H
#define Py_SPECIALIZE_INTERNAL_H

#include "Python.h"

#include "opcode.h"

#include "pycore_attr_recipe.h"   // _PyAttrRecipe
#include "pycore_bytesobject.h"   // _PyBytes_Concat
#include "pycore_call.h"          // _Py_METH_CALL_FLAGS
#include "pycore_code.h"
#include "pycore_critical_section.h"
#include "pycore_descrobject.h"   // _PyMethodWrapper_Type
#include "pycore_dict.h"          // DICT_KEYS_UNICODE
#include "pycore_fb_poly.h"       // _PyFbPoly_Snapshot()
#include "pycore_function.h"      // _PyFunction_GetVersionForCurrentState()
#include "pycore_global_recipe.h" // _PyGlobalRecipe
#include "pycore_interpframe.h"   // FRAME_SPECIALS_SIZE
#include "pycore_jit.h"           // _PyJit_MarkWordChanged()
#include "pycore_lazyimportobject.h" // PyLazyImport_CheckExact
#include "pycore_list.h"          // _PyListIterObject, _PyList_Concat
#include "pycore_long_value.h"    // _PyValue_IntAsSsize_t()
#include "pycore_tuple.h"         // _PyTuple_Concat
#include "pycore_long.h"          // _PyLong_IsNonNegativeCompact()
#include "pycore_moduleobject.h"
#include "pycore_object.h"
#include "pycore_opcode_utils.h"  // RESUME_AT_FUNC_START
#include "pycore_pylifecycle.h"   // _PyOS_URandomNonblock()
#include "pycore_rop_macros.h"    // _PyAttr_AdmittedRecipe()
#include "pycore_rop_rows.h"      // _PyRop_Install()
#include "pycore_runtime.h"       // _Py_ID()
#include "pycore_unicodeobject.h" // _PyUnicodeASCIIIter_Type
#include "pycore_typecache.h"     // _PyTypeCache_Lookup()
#include "pycore_value_ops.h"     // _PyObject_GenericGetAttrValue()
#include "pycore_value_slots.h"   // _PyType_VALUE_SLOT()

#include <stdlib.h> // rand()

/* For guidance on adding or extending families of instructions see
 * InternalDocs/interpreter.md `Specialization` section.
 */

#if Py_STATS
/* family is an IR_FAMILY_ number */
#define SPECIALIZATION_FAIL(family, kind) \
do { \
    PyStats *s = _PyStats_GET(); \
    if (s) { \
        int _kind = (kind); \
        assert(_kind < SPECIALIZATION_FAILURE_KINDS); \
        s->family_stats[family].failure_kinds[_kind]++; \
    } \
} while (0)
#else
#  define SPECIALIZATION_FAIL(family, kind) ((void)0)
#endif  // Py_STATS


typedef enum {
    SIMPLE_SIGNATURE,
    GENERAL_SIGNATURE,
    UNOPTIMIZED_SIGNATURE,
} FunctionSignature;

/* Common */

#define SPEC_FAIL_OTHER 0
#define SPEC_FAIL_NO_DICT 1
#define SPEC_FAIL_OVERRIDDEN 2
#define SPEC_FAIL_OUT_OF_VERSIONS 3
#define SPEC_FAIL_OUT_OF_RANGE 4
#define SPEC_FAIL_EXPECTED_ERROR 5
#define SPEC_FAIL_WRONG_NUMBER_ARGUMENTS 6
#define SPEC_FAIL_CODE_COMPLEX_PARAMETERS 7
#define SPEC_FAIL_CODE_NOT_OPTIMIZED 8

#define SPEC_FAIL_LOAD_GLOBAL_NON_DICT 17
#define SPEC_FAIL_LOAD_GLOBAL_NON_STRING_OR_SPLIT 18


/* Super */

#define SPEC_FAIL_SUPER_BAD_CLASS 9
#define SPEC_FAIL_SUPER_SHADOWED 10

/* Attributes */

#define SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR 9
#define SPEC_FAIL_ATTR_NON_OVERRIDING_DESCRIPTOR 10
#define SPEC_FAIL_ATTR_NOT_DESCRIPTOR 11
#define SPEC_FAIL_ATTR_METHOD 12
#define SPEC_FAIL_ATTR_MUTABLE_CLASS 13
#define SPEC_FAIL_ATTR_PROPERTY 14
#define SPEC_FAIL_ATTR_NON_OBJECT_SLOT 15
#define SPEC_FAIL_ATTR_READ_ONLY 16
#define SPEC_FAIL_ATTR_AUDITED_SLOT 17
#define SPEC_FAIL_ATTR_NOT_MANAGED_DICT 18
#define SPEC_FAIL_ATTR_NON_STRING 19
#define SPEC_FAIL_ATTR_MODULE_ATTR_NOT_FOUND 20
#define SPEC_FAIL_ATTR_SHADOWED 21
#define SPEC_FAIL_ATTR_BUILTIN_CLASS_METHOD 22
#define SPEC_FAIL_ATTR_CLASS_METHOD_OBJ 23
#define SPEC_FAIL_ATTR_OBJECT_SLOT 24
#define SPEC_FAIL_ATTR_MODULE_LAZY_VALUE 25

#define SPEC_FAIL_ATTR_INSTANCE_ATTRIBUTE 26
#define SPEC_FAIL_ATTR_METACLASS_ATTRIBUTE 27
#define SPEC_FAIL_ATTR_PROPERTY_NOT_PY_FUNCTION 28
#define SPEC_FAIL_ATTR_NOT_IN_KEYS 29
#define SPEC_FAIL_ATTR_NOT_IN_DICT 30
#define SPEC_FAIL_ATTR_CLASS_ATTR_SIMPLE 31
#define SPEC_FAIL_ATTR_CLASS_ATTR_DESCRIPTOR 32
#define SPEC_FAIL_ATTR_BUILTIN_CLASS_METHOD_OBJ 33
#define SPEC_FAIL_ATTR_METACLASS_OVERRIDDEN 34
#define SPEC_FAIL_ATTR_SPLIT_DICT 35
#define SPEC_FAIL_ATTR_DESCR_NOT_DEFERRED 36
#define SPEC_FAIL_ATTR_SLOT_AFTER_ITEMS 37

/* Binary subscr and store subscr */

#define SPEC_FAIL_SUBSCR_ARRAY_INT 9
#define SPEC_FAIL_SUBSCR_ARRAY_SLICE 10
#define SPEC_FAIL_SUBSCR_LIST_SLICE 11
#define SPEC_FAIL_SUBSCR_BUFFER_INT 12
#define SPEC_FAIL_SUBSCR_BUFFER_SLICE 13

/* Store subscr */
#define SPEC_FAIL_SUBSCR_BYTEARRAY_INT 18
#define SPEC_FAIL_SUBSCR_BYTEARRAY_SLICE 19
#define SPEC_FAIL_SUBSCR_PY_SIMPLE 20
#define SPEC_FAIL_SUBSCR_PY_OTHER 21
#define SPEC_FAIL_SUBSCR_DICT_SUBCLASS_NO_OVERRIDE 22
#define SPEC_FAIL_SUBSCR_NOT_HEAP_TYPE 23

/* Binary op */

#define SPEC_FAIL_BINARY_OP_ADD_DIFFERENT_TYPES          9
#define SPEC_FAIL_BINARY_OP_ADD_OTHER                   10
#define SPEC_FAIL_BINARY_OP_AND_DIFFERENT_TYPES         11
#define SPEC_FAIL_BINARY_OP_AND_INT                     12
#define SPEC_FAIL_BINARY_OP_AND_OTHER                   13
#define SPEC_FAIL_BINARY_OP_FLOOR_DIVIDE                14
#define SPEC_FAIL_BINARY_OP_LSHIFT                      15
#define SPEC_FAIL_BINARY_OP_MATRIX_MULTIPLY             16
#define SPEC_FAIL_BINARY_OP_MULTIPLY_DIFFERENT_TYPES    17
#define SPEC_FAIL_BINARY_OP_MULTIPLY_OTHER              18
#define SPEC_FAIL_BINARY_OP_OR                          19
#define SPEC_FAIL_BINARY_OP_POWER                       20
#define SPEC_FAIL_BINARY_OP_REMAINDER                   21
#define SPEC_FAIL_BINARY_OP_RSHIFT                      22
#define SPEC_FAIL_BINARY_OP_SUBTRACT_DIFFERENT_TYPES    23
#define SPEC_FAIL_BINARY_OP_SUBTRACT_OTHER              24
#define SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_DIFFERENT_TYPES 25
#define SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_FLOAT           26
#define SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_OTHER           27
#define SPEC_FAIL_BINARY_OP_XOR                         28
#define SPEC_FAIL_BINARY_OP_OR_INT                      29
#define SPEC_FAIL_BINARY_OP_OR_DIFFERENT_TYPES          30
#define SPEC_FAIL_BINARY_OP_XOR_INT                     31
#define SPEC_FAIL_BINARY_OP_XOR_DIFFERENT_TYPES         32
#define SPEC_FAIL_BINARY_OP_SUBSCR                      33
#define SPEC_FAIL_BINARY_OP_SUBSCR_LIST_SLICE           34
#define SPEC_FAIL_BINARY_OP_SUBSCR_TUPLE_SLICE          35
#define SPEC_FAIL_BINARY_OP_SUBSCR_STRING_SLICE         36
#define SPEC_FAIL_BINARY_OP_SUBSCR_NOT_HEAP_TYPE        37
#define SPEC_FAIL_BINARY_OP_SUBSCR_OTHER_SLICE          38
#define SPEC_FAIL_BINARY_OP_SUBSCR_MAPPINGPROXY         39
#define SPEC_FAIL_BINARY_OP_SUBSCR_RE_MATCH             40
#define SPEC_FAIL_BINARY_OP_SUBSCR_ARRAY                41
#define SPEC_FAIL_BINARY_OP_SUBSCR_DEQUE                42
#define SPEC_FAIL_BINARY_OP_SUBSCR_ENUMDICT             43
#define SPEC_FAIL_BINARY_OP_SUBSCR_STACKSUMMARY         44
#define SPEC_FAIL_BINARY_OP_SUBSCR_DEFAULTDICT          45
#define SPEC_FAIL_BINARY_OP_SUBSCR_COUNTER              46
#define SPEC_FAIL_BINARY_OP_SUBSCR_ORDEREDDICT          47
#define SPEC_FAIL_BINARY_OP_SUBSCR_BYTES                48
#define SPEC_FAIL_BINARY_OP_SUBSCR_STRUCTTIME           49
#define SPEC_FAIL_BINARY_OP_SUBSCR_RANGE                50

/* Calls */

#define SPEC_FAIL_CALL_INSTANCE_METHOD 11
#define SPEC_FAIL_CALL_CMETHOD 12
#define SPEC_FAIL_CALL_CFUNC_VARARGS 13
#define SPEC_FAIL_CALL_CFUNC_VARARGS_KEYWORDS 14
#define SPEC_FAIL_CALL_CFUNC_NOARGS 15
#define SPEC_FAIL_CALL_CFUNC_METHOD_FASTCALL_KEYWORDS 16
#define SPEC_FAIL_CALL_METH_DESCR_VARARGS 17
#define SPEC_FAIL_CALL_METH_DESCR_VARARGS_KEYWORDS 18
#define SPEC_FAIL_CALL_METH_DESCR_METHOD_FASTCALL_KEYWORDS 19
#define SPEC_FAIL_CALL_BAD_CALL_FLAGS 20
#define SPEC_FAIL_CALL_INIT_NOT_PYTHON 21
#define SPEC_FAIL_CALL_PEP_523 22
#define SPEC_FAIL_CALL_BOUND_METHOD 23
#define SPEC_FAIL_CALL_VECTORCALL 24
#define SPEC_FAIL_CALL_CLASS_MUTABLE 26
#define SPEC_FAIL_CALL_METHOD_WRAPPER 28
#define SPEC_FAIL_CALL_OPERATOR_WRAPPER 29
#define SPEC_FAIL_CALL_INIT_NOT_SIMPLE 30
#define SPEC_FAIL_CALL_METACLASS 31
#define SPEC_FAIL_CALL_INIT_NOT_INLINE_VALUES 32

/* FOR_ITER and SEND */
#define SPEC_FAIL_ITER_GENERATOR 10
#define SPEC_FAIL_ITER_COROUTINE 11
#define SPEC_FAIL_ITER_ASYNC_GENERATOR 12
#define SPEC_FAIL_ITER_LIST 13
#define SPEC_FAIL_ITER_TUPLE 14
#define SPEC_FAIL_ITER_SET 15
#define SPEC_FAIL_ITER_STRING 16
#define SPEC_FAIL_ITER_BYTES 17
#define SPEC_FAIL_ITER_RANGE 18
#define SPEC_FAIL_ITER_ITERTOOLS 19
#define SPEC_FAIL_ITER_DICT_KEYS 20
#define SPEC_FAIL_ITER_DICT_ITEMS 21
#define SPEC_FAIL_ITER_DICT_VALUES 22
#define SPEC_FAIL_ITER_ENUMERATE 23
#define SPEC_FAIL_ITER_MAP 24
#define SPEC_FAIL_ITER_ZIP 25
#define SPEC_FAIL_ITER_SEQ_ITER 26
#define SPEC_FAIL_ITER_REVERSED_LIST 27
#define SPEC_FAIL_ITER_CALLABLE 28
#define SPEC_FAIL_ITER_ASCII_STRING 29
#define SPEC_FAIL_ITER_ASYNC_GENERATOR_SEND 30
#define SPEC_FAIL_ITER_SELF 31

// UNPACK_SEQUENCE

#define SPEC_FAIL_UNPACK_SEQUENCE_ITERATOR 9
#define SPEC_FAIL_UNPACK_SEQUENCE_SEQUENCE 10

// TO_BOOL
#define SPEC_FAIL_TO_BOOL_MAPPING     13
#define SPEC_FAIL_TO_BOOL_NUMBER      15
#define SPEC_FAIL_TO_BOOL_SEQUENCE    16

/* Instruction access.  instr is the instruction being specialised: a word
 * of the executing copy of the current frame's code object. */

static inline _PyInterpreterFrame *
current_frame(void)
{
    return _PyThreadState_GET()->current_frame;
}

/* The family of the word's handler: the index of the family statistics */
static inline int
instr_family(_PyInstr *instr)
{
    return _PyIR_HandlerFamily[IR_HANDLER(FT_ATOMIC_LOAD_UINT64_RELAXED(*instr))];
}


static inline _PyFbHeader *
instr_fb(_PyInstr *instr)
{
    _PyInterpreterFrame *frame = current_frame();
    return _PyIR_InstrFeedback(_PyFrame_GetCode(frame), _PyFrame_Exec(frame),
                               instr);
}

/* Whether h is entry 0, the header that the sites without an entry share and
 * which never specialises */
static inline int
is_shared_entry(const _PyFbHeader *h)
{
    return h == _PyIR_FbEntry(_PyFrame_Exec(current_frame())->words, IR_FB_SHARED);
}

static inline void *
instr_entry(_PyInstr *instr)
{
    _PyFbHeader *h = instr_fb(instr);
    assert(h != NULL);
    // The specialisers write the fields past the header
    assert(!is_shared_entry(h));
    return h;
}

/* The one writer of an executing word's handler.  An arm with slot-class
 * members (`over(locals: ...)`) installs the member that the word's flags
 * select, which never change. */
static inline int
set_opcode(_PyInstr *instr, int opcode)
{
#ifdef Py_GIL_DISABLED
    _PyIRWord old = _Py_atomic_load_uint64_relaxed(instr);
    opcode = _PyIR_LocalsArm(opcode, old);
    _PyIRWord new = (old & ~(_PyIRWord)IR_HANDLER_MASK) | (_PyIRWord)opcode;
    if (!_Py_atomic_compare_exchange_uint64(instr, &old, new)) {
        /* Another thread rewrote the word */
        return 0;
    }
    return 1;
#else
    _PyIR_SetHandler(instr, _PyIR_LocalsArm(opcode, *instr));
    /* The units of the code compiled the word's old arm (Python/jit.c).  The
     * word is the current frame's. */
#ifdef _PY_JIT_SUPPORTED
    _PyCodeExec *exec = _PyFrame_Exec(current_frame());
    _PyJitPolicy_NoteFeedbackChange(exec);
    if (exec->jit_unit != NULL) {
        _PyFbHeader *h = instr_fb(instr);
        _PyJit_MarkWordChanged(exec, instr, h != NULL && h->state >= FB_POLY);
    }
#endif
    return 1;
#endif
}

static inline void
set_counter(_PyFbHeader *h, _Py_BackoffCounter value)
{
    FT_ATOMIC_STORE_UINT16_RELAXED(h->counter.value_and_backoff,
                                   value.value_and_backoff);
}

static inline _Py_BackoffCounter
load_counter(_PyFbHeader *h)
{
    _Py_BackoffCounter result = {
        .value_and_backoff =
            FT_ATOMIC_LOAD_UINT16_RELAXED(h->counter.value_and_backoff)};
    return result;
}

/* Whether the word runs a specialisation: any handler but the generic one
 * of the code object */
static inline int
instr_is_specialized(_PyInstr *instr)
{
    _PyInterpreterFrame *frame = current_frame();
    int generic = _PyCode_InstrHandler(_PyFrame_GetCode(frame),
                                       _PyFrame_InstrOffset(frame, instr));
    return IR_HANDLER(FT_ATOMIC_LOAD_UINT64_RELAXED(*instr)) != generic;
}


/* The operand types that UNARY, BINARY and CALL entries record, as type
 * versions, which are 0 for types that have none yet. */
static inline uint32_t
fb_type_version(PyTypeObject *tp)
{
    return FT_ATOMIC_LOAD_UINT_RELAXED(tp->tp_version_tag);
}

/* Core feedback lattice and shared specialization helpers (Python/specialize.c) */
_PyFbBlock *_PySpec_FbBlock(_PyInstr *instr);
_PyFbHeader *_PySpec_FbBegin(_PyInstr *instr);
_PyFbPoly *_PySpec_FbPolyAlloc(_PyInstr *instr, _PyFbHeader *h, bool may_allocate);
bool _PySpec_FbTypeVersionLive(uint32_t ver, uint32_t keep_version);
int _PySpec_FbPolyPruneDeadTypes(_PyFbPoly *poly, uint32_t keep_version);
void _PySpec_FbRecord(_PyInstr *instr, _PyFbHeader *h, int opcode);
int _PySpec_FbShapeReadSet(_PyInstr *instr, _PyFbHeader *h);
int _PySpec_FbMethodPolySet(_PyInstr *instr, _PyFbHeader *h);
int _PySpec_TowardGeneric(_PyInstr *instr, _PyFbHeader *h, int handler);

FunctionSignature _PySpec_FunctionSignature(PyCodeObject *code);
bool _PySpec_CodeCreatesGenerator(PyCodeObject *code);
bool _PySpec_PrepareFunctionExec(PyCodeObject *code);
bool _PySpec_PrepareFunctionForInline(PyCodeObject *code);
bool _PySpec_FunctionCheckArgs(PyObject *o, int expected_argcount, int family);
uint32_t _PySpec_FunctionGetVersion(PyObject *o, int family);

#endif /* !Py_SPECIALIZE_INTERNAL_H */
