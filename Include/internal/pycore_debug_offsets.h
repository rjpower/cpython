#ifndef Py_INTERNAL_DEBUG_OFFSETS_H
#define Py_INTERNAL_DEBUG_OFFSETS_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <stddef.h>                // offsetof
#include "pycore_genobject.h"      // _PyGenDelegation

#define _Py_Debug_Cookie "pyjitdbg"
#define _Py_Debug_OffsetsSchema 2
/* Schema 2 adds retained-generator authority. Format 1 describes register IR
 * and the current tagged PyValue representation. */
#define _Py_Debug_OffsetsABI (UINT64_C(1) << 32 | \
    (uint64_t)SIZEOF_VOID_P << 16 | (uint64_t)sizeof(PyValue) << 8 | \
    (uint64_t)PY_BIG_ENDIAN)

#if defined(__APPLE__)
#  include <mach-o/loader.h>
#endif

// Macros to burn global values in custom sections so out-of-process
// profilers can locate them easily.
#define GENERATE_DEBUG_SECTION(name, declaration)     \
   _GENERATE_DEBUG_SECTION_WINDOWS(name)            \
   _GENERATE_DEBUG_SECTION_APPLE(name)              \
   declaration                                      \
   _GENERATE_DEBUG_SECTION_LINUX(name)

// Please note that section names are truncated to eight bytes
// on Windows!
#if defined(MS_WINDOWS)
#define _GENERATE_DEBUG_SECTION_WINDOWS(name)                       \
   _Pragma(Py_STRINGIFY(section(Py_STRINGIFY(name), read, write))) \
   __declspec(allocate(Py_STRINGIFY(name)))
#else
#define _GENERATE_DEBUG_SECTION_WINDOWS(name)
#endif

#if defined(__APPLE__)
#define _GENERATE_DEBUG_SECTION_APPLE(name) \
   __attribute__((section(SEG_DATA "," Py_STRINGIFY(name))))      \
   __attribute__((used))
#else
#define _GENERATE_DEBUG_SECTION_APPLE(name)
#endif

#if defined(__linux__) && (defined(__GNUC__) || defined(__clang__))
#define _GENERATE_DEBUG_SECTION_LINUX(name) \
   __attribute__((section("." Py_STRINGIFY(name))))               \
   __attribute__((used))
#else
#define _GENERATE_DEBUG_SECTION_LINUX(name)
#endif

#ifdef Py_GIL_DISABLED
# define _Py_Debug_gilruntimestate_enabled offsetof(struct _gil_runtime_state, enabled)
# define _Py_Debug_Free_Threaded 1
# define _Py_Debug_code_object_co_tlbc offsetof(PyCodeObject, co_tlbc)
# define _Py_Debug_interpreter_frame_tlbc_index offsetof(_PyInterpreterFrame, tlbc_index)
# define _Py_Debug_interpreter_state_tlbc_generation offsetof(PyInterpreterState, tlbc_indices.tlbc_generation)
#else
# define _Py_Debug_gilruntimestate_enabled 0
# define _Py_Debug_Free_Threaded 0
# define _Py_Debug_code_object_co_tlbc 0
# define _Py_Debug_interpreter_frame_tlbc_index 0
# define _Py_Debug_interpreter_state_tlbc_generation 0
#endif

// The register IR has no thread-local bytecode.
# undef _Py_Debug_code_object_co_tlbc
# define _Py_Debug_code_object_co_tlbc 0


/* Validate this fixed prefix before copying any remote descriptor body. */
#define _Py_DEBUG_OFFSETS_PREFIX_FIELDS \
    char cookie[8] _Py_NONSTRING; \
    uint64_t schema; \
    uint64_t descriptor_size; \
    uint64_t version; \
    uint64_t abi; \
    uint64_t free_threaded;

typedef struct {
    _Py_DEBUG_OFFSETS_PREFIX_FIELDS
} _Py_DebugOffsetsPrefix;

typedef struct _Py_DebugOffsets {
    _Py_DEBUG_OFFSETS_PREFIX_FIELDS
    // Runtime state offset;
    struct _runtime_state {
        uint64_t size;
        uint64_t finalizing;
        uint64_t interpreters_head;
    } runtime_state;

    // Interpreter state offset;
    struct _interpreter_state {
        uint64_t size;
        uint64_t id;
        uint64_t next;
        uint64_t threads_head;
        uint64_t threads_main;
        uint64_t gc;
        uint64_t imports_modules;
        uint64_t sysdict;
        uint64_t builtins;
        uint64_t ceval_gil;
        uint64_t gil_runtime_state;
        uint64_t gil_runtime_state_enabled;
        uint64_t gil_runtime_state_locked;
        uint64_t gil_runtime_state_holder;
        uint64_t code_object_generation;
        uint64_t tlbc_generation;
    } interpreter_state;

    // Thread state offset;
    struct _thread_state{
        uint64_t size;
        uint64_t prev;
        uint64_t next;
        uint64_t interp;
        uint64_t current_frame;
        uint64_t base_frame;
        uint64_t last_profiled_frame;
        uint64_t last_profiled_frame_seq;
        uint64_t thread_id;
        uint64_t native_thread_id;
        uint64_t datastack_chunk;
        uint64_t status;
        uint64_t holds_gil;
        uint64_t gil_requested;
        uint64_t current_exception;
        uint64_t exc_state;
    } thread_state;

    // Exception stack item offset
    struct {
        uint64_t exc_value;
    } err_stackitem;

    // InterpreterFrame offset;
    struct _interpreter_frame {
        uint64_t size;
        uint64_t previous;
        uint64_t executable;
        uint64_t instr_ptr;
        uint64_t ir_words;
        uint64_t owned_slots;
        uint64_t owner;
        uint64_t return_slot;
        uint64_t phase_state;
        uint64_t tlbc_index;
    } interpreter_frame;

    // Code object offset;
    struct _code_object {
        uint64_t size;
        uint64_t filename;
        uint64_t name;
        uint64_t qualname;
        uint64_t linetable;
        uint64_t firstlineno;
        uint64_t argcount;
        uint64_t nlocalsplus;
        uint64_t stacksize;
        uint64_t localsplusnames;
        uint64_t localspluskinds;
        // The 8-byte IR words as the compiler emitted them; a frame runs
        // a copy, whose first word interpreter_frame.ir_words points to, so
        // (instr_ptr - ir_words) / 8 is the word index that the line table
        // and the exception table use.
        uint64_t co_words;
        uint64_t co_tlbc;
        uint64_t exec;
        uint64_t nwords;
    } code_object;

    struct {
        uint64_t size;
        uint64_t words;
        uint64_t nwords;
        uint64_t semantic_plan;
        uint64_t nlocalsplus;
    } code_exec;

    // PyObject offset;
    struct _pyobject {
        uint64_t size;
        uint64_t ob_type;
    } pyobject;

    // PyTypeObject object offset;
    struct _type_object {
        uint64_t size;
        uint64_t tp_name;
        uint64_t tp_repr;
        uint64_t tp_flags;
        uint64_t tp_basicsize;
        uint64_t tp_dictoffset;
    } type_object;

    // PyHeapTypeObject offset;
    struct _heap_type_object {
        uint64_t size;
        uint64_t ht_cached_keys;
    } heap_type_object;

    // PyTuple object offset;
    struct _tuple_object {
        uint64_t size;
        uint64_t ob_item;
        uint64_t ob_size;
    } tuple_object;

    // PyList object offset;
    struct _list_object {
        uint64_t size;
        uint64_t ob_item;
        uint64_t ob_size;
    } list_object;

    // PySet object offset;
    struct _set_object {
        uint64_t size;
        uint64_t used;
        uint64_t table;
        uint64_t mask;
    } set_object;

    // PyDict object offset;
    struct _dict_object {
        uint64_t size;
        uint64_t ma_keys;
        uint64_t ma_values;
    } dict_object;

    // PyFloat object offset;
    struct _float_object {
        uint64_t size;
        uint64_t ob_fval;
    } float_object;

    // PyLong object offset;
    struct _long_object {
        uint64_t size;
        uint64_t lv_tag;
        uint64_t ob_digit;
    } long_object;

    // PyBytes object offset;
    struct _bytes_object {
        uint64_t size;
        uint64_t ob_size;
        uint64_t ob_sval;
    } bytes_object;

    // Unicode object offset;
    struct _unicode_object {
        uint64_t size;
        uint64_t state;
        uint64_t length;
        uint64_t asciiobject_size;
        uint64_t compactunicodeobject_size;
    } unicode_object;

    // GC runtime state offset;
    struct _gc {
        uint64_t size;
        uint64_t collecting;
        uint64_t frame;
        uint64_t generation_stats_size;
        uint64_t generation_stats;
    } gc;

    // Generator object offset;
    struct _gen_object {
        uint64_t size;
        uint64_t gi_name;
        uint64_t gi_iframe;
        uint64_t gi_frame_state;
        uint64_t gi_delegation;
    } gen_object;

    struct {
        uint64_t size;
        uint64_t root;
        uint64_t leaf;
        uint64_t links;
        uint64_t external_frame;
        uint64_t external_exc;
        uint64_t instrumentation_version;
        uint64_t evaluator_version;
        uint64_t sequence;
        uint64_t count;
        uint64_t capacity;
        uint64_t recursion_debt;
        uint64_t state;
        uint64_t flags;
    } gen_delegation;
    struct {
        uint64_t size;
        uint64_t generator;
        uint64_t loop;
    } delegation_link;
    struct {
        uint64_t size;
        uint64_t send;
        uint64_t yield;
        uint64_t resume;
        uint64_t backedge;
        uint64_t first;
        uint64_t count;
        uint64_t receiver;
        uint64_t transfer;
        uint64_t resume_input;
        uint64_t flags;
    } delegation_loop;
    struct {
        uint64_t size;
        uint64_t nsites;
        uint64_t nphases;
        uint64_t nranges;
        uint64_t nloops;
    } code_plan;
    struct {
        uint64_t max_members;
        uint64_t suspended;
        uint64_t entering;
        uint64_t running;
        uint64_t null_control;
        uint64_t phase_size;
        uint64_t range_size;
    } delegation_constants;

    struct _llist_node {
        uint64_t next;
        uint64_t prev;
    } llist_node;

    struct _debugger_support {
        uint64_t eval_breaker;
        uint64_t remote_debugger_support;
        uint64_t remote_debugging_enabled;
        uint64_t debugger_pending_call;
        uint64_t debugger_script_path;
        uint64_t debugger_script_path_size;
    } debugger_support;

    // The encoding of a PyValue word, the element of frames, tuples, lists,
    // dicts and sets ("Encoding" in Include/internal/pycore_value.h). A word
    // below ptr_limit is null_bits or a pointer with tag_bits as tags; one
    // in [index_base, double_offset) is an index; one at or above int_base
    // is an int, (int64)(word << int_shift) >> int_shift; any other is a
    // float, whose IEEE bits are word - double_offset.
    struct _pyvalue {
        uint64_t size;
        uint64_t null_bits;
        uint64_t tag_bits;
        uint64_t ptr_limit;
        uint64_t index_base;
        uint64_t double_offset;
        uint64_t int_base;
        uint64_t int_shift;
    } pyvalue;
    struct {
        uint64_t size;
        uint64_t previous;
        uint64_t chunk_size;
        uint64_t data;
    } stack_chunk;
} _Py_DebugOffsets;
#undef _Py_DEBUG_OFFSETS_PREFIX_FIELDS

static_assert(sizeof(_Py_DebugOffsetsPrefix) == 48, "fixed remote prefix");
static_assert(offsetof(_Py_DebugOffsets, runtime_state) == 48,
              "remote descriptor starts with its fixed prefix");

static inline int
_PyDebugOffsets_ValidatePrefix(const _Py_DebugOffsetsPrefix *prefix)
{
    if (memcmp(prefix->cookie, _Py_Debug_Cookie, 8) != 0 ||
        prefix->schema != _Py_Debug_OffsetsSchema ||
        prefix->descriptor_size != sizeof(_Py_DebugOffsets) ||
        prefix->version != PY_VERSION_HEX ||
        prefix->abi != _Py_Debug_OffsetsABI ||
        prefix->free_threaded != _Py_Debug_Free_Threaded)
    {
        PyErr_SetString(PyExc_RuntimeError,
                        "Incompatible PyJIT remote layout descriptor");
        return -1;
    }
    return 0;
}


static inline int
_PyDebugOffsets_Validate(const _Py_DebugOffsets *offsets)
{
    _Py_DebugOffsetsPrefix prefix;
    memcpy(&prefix, offsets, sizeof(prefix));
    return _PyDebugOffsets_ValidatePrefix(&prefix);
}


#define _Py_DebugOffsets_INIT(debug_cookie) { \
    .cookie = debug_cookie, \
    .schema = _Py_Debug_OffsetsSchema, \
    .descriptor_size = sizeof(_Py_DebugOffsets), \
    .abi = _Py_Debug_OffsetsABI, \
    .version = PY_VERSION_HEX, \
    .free_threaded = _Py_Debug_Free_Threaded, \
    .runtime_state = { \
        .size = sizeof(_PyRuntimeState), \
        .finalizing = offsetof(_PyRuntimeState, _finalizing), \
        .interpreters_head = offsetof(_PyRuntimeState, interpreters.head), \
    }, \
    .interpreter_state = { \
        .size = sizeof(PyInterpreterState), \
        .id = offsetof(PyInterpreterState, id), \
        .next = offsetof(PyInterpreterState, next), \
        .threads_head = offsetof(PyInterpreterState, threads.head), \
        .threads_main = offsetof(PyInterpreterState, threads.main), \
        .gc = offsetof(PyInterpreterState, gc), \
        .imports_modules = offsetof(PyInterpreterState, imports.modules), \
        .sysdict = offsetof(PyInterpreterState, sysdict), \
        .builtins = offsetof(PyInterpreterState, builtins), \
        .ceval_gil = offsetof(PyInterpreterState, ceval.gil), \
        .gil_runtime_state = offsetof(PyInterpreterState, _gil), \
        .gil_runtime_state_enabled = _Py_Debug_gilruntimestate_enabled, \
        .gil_runtime_state_locked = offsetof(PyInterpreterState, _gil.locked), \
        .gil_runtime_state_holder = offsetof(PyInterpreterState, _gil.last_holder), \
        .code_object_generation = offsetof(PyInterpreterState, _code_object_generation), \
        .tlbc_generation = _Py_Debug_interpreter_state_tlbc_generation, \
    }, \
    .thread_state = { \
        .size = sizeof(PyThreadState), \
        .prev = offsetof(PyThreadState, prev), \
        .next = offsetof(PyThreadState, next), \
        .interp = offsetof(PyThreadState, interp), \
        .current_frame = offsetof(PyThreadState, current_frame), \
        .base_frame = offsetof(PyThreadState, base_frame), \
        .last_profiled_frame = offsetof(PyThreadState, last_profiled_frame), \
        .last_profiled_frame_seq = offsetof(PyThreadState, last_profiled_frame_seq), \
        .thread_id = offsetof(PyThreadState, thread_id), \
        .native_thread_id = offsetof(PyThreadState, native_thread_id), \
        .datastack_chunk = offsetof(PyThreadState, datastack_chunk), \
        .status = offsetof(PyThreadState, _status), \
        .holds_gil = offsetof(PyThreadState, holds_gil), \
        .gil_requested = offsetof(PyThreadState, gil_requested), \
        .current_exception = offsetof(PyThreadState, current_exception), \
        .exc_state = offsetof(PyThreadState, exc_state), \
    }, \
    .err_stackitem = { \
        .exc_value = offsetof(_PyErr_StackItem, exc_value), \
    }, \
    .interpreter_frame = { \
        .size = sizeof(_PyInterpreterFrame), \
        .previous = offsetof(_PyInterpreterFrame, previous), \
        .executable = offsetof(_PyInterpreterFrame, f_executable), \
        .instr_ptr = offsetof(_PyInterpreterFrame, instr_ptr), \
        .ir_words = offsetof(_PyInterpreterFrame, ir_words), \
        .owned_slots = offsetof(_PyInterpreterFrame, owned_slots), \
        .owner = offsetof(_PyInterpreterFrame, owner), \
        .return_slot = offsetof(_PyInterpreterFrame, return_slot), \
        .phase_state = offsetof(_PyInterpreterFrame, phase_state), \
        .tlbc_index = _Py_Debug_interpreter_frame_tlbc_index, \
    }, \
    .code_object = { \
        .size = sizeof(PyCodeObject), \
        .filename = offsetof(PyCodeObject, co_filename), \
        .name = offsetof(PyCodeObject, co_name), \
        .qualname = offsetof(PyCodeObject, co_qualname), \
        .linetable = offsetof(PyCodeObject, co_linetable), \
        .firstlineno = offsetof(PyCodeObject, co_firstlineno), \
        .argcount = offsetof(PyCodeObject, co_argcount), \
        .nlocalsplus = offsetof(PyCodeObject, co_nlocalsplus), \
        .stacksize = offsetof(PyCodeObject, co_stacksize), \
        .localsplusnames = offsetof(PyCodeObject, co_localsplusnames), \
        .localspluskinds = offsetof(PyCodeObject, co_localspluskinds), \
        .co_words = offsetof(PyCodeObject, co_words), \
        .co_tlbc = _Py_Debug_code_object_co_tlbc, \
        .exec = offsetof(PyCodeObject, _co_exec), \
        .nwords = offsetof(PyVarObject, ob_size), \
    }, \
    .code_exec = { \
        .size = sizeof(_PyCodeExec), \
        .words = offsetof(_PyCodeExec, words), \
        .nwords = offsetof(_PyCodeExec, nwords), \
        .semantic_plan = offsetof(_PyCodeExec, semantic_plan), \
        .nlocalsplus = offsetof(_PyCodeExec, nlocalsplus), \
    }, \
    .pyobject = { \
        .size = sizeof(PyObject), \
        .ob_type = offsetof(PyObject, ob_type), \
    }, \
    .type_object = { \
        .size = sizeof(PyTypeObject), \
        .tp_name = offsetof(PyTypeObject, tp_name), \
        .tp_repr = offsetof(PyTypeObject, tp_repr), \
        .tp_flags = offsetof(PyTypeObject, tp_flags), \
        .tp_basicsize = offsetof(PyTypeObject, tp_basicsize), \
        .tp_dictoffset = offsetof(PyTypeObject, tp_dictoffset), \
    }, \
    .heap_type_object = { \
        .size = sizeof(PyHeapTypeObject), \
        .ht_cached_keys = offsetof(PyHeapTypeObject, ht_cached_keys), \
    }, \
    .tuple_object = { \
        .size = sizeof(PyTupleObject), \
        .ob_item = offsetof(PyTupleObject, ob_item), \
        .ob_size = offsetof(PyTupleObject, ob_base.ob_size), \
    }, \
    .list_object = { \
        .size = sizeof(PyListObject), \
        .ob_item = offsetof(PyListObject, ob_item), \
        .ob_size = offsetof(PyListObject, ob_base.ob_size), \
    }, \
    .set_object = { \
        .size = sizeof(PySetObject), \
        .used = offsetof(PySetObject, used), \
        .table = offsetof(PySetObject, table), \
        .mask = offsetof(PySetObject, mask), \
    }, \
    .dict_object = { \
        .size = sizeof(PyDictObject), \
        .ma_keys = offsetof(PyDictObject, ma_keys), \
        .ma_values = offsetof(PyDictObject, ma_values), \
    }, \
    .float_object = { \
        .size = sizeof(PyFloatObject), \
        .ob_fval = offsetof(PyFloatObject, ob_fval), \
    }, \
    .long_object = { \
        .size = sizeof(PyLongObject), \
        .lv_tag = offsetof(PyLongObject, long_value.lv_tag), \
        .ob_digit = offsetof(PyLongObject, long_value.ob_digit), \
    }, \
    .bytes_object = { \
        .size = sizeof(PyBytesObject), \
        .ob_size = offsetof(PyBytesObject, ob_base.ob_size), \
        .ob_sval = offsetof(PyBytesObject, ob_sval), \
    }, \
    .unicode_object = { \
        .size = sizeof(PyUnicodeObject), \
        .state = offsetof(PyUnicodeObject, _base._base.state), \
        .length = offsetof(PyUnicodeObject, _base._base.length), \
        .asciiobject_size = sizeof(PyASCIIObject), \
        .compactunicodeobject_size = sizeof(PyCompactUnicodeObject), \
    }, \
    .gc = { \
        .size = sizeof(struct _gc_runtime_state), \
        .collecting = offsetof(struct _gc_runtime_state, collecting), \
        .frame = offsetof(struct _gc_runtime_state, frame), \
        .generation_stats_size = sizeof(struct gc_stats), \
        .generation_stats = offsetof(struct _gc_runtime_state, generation_stats), \
    }, \
    .gen_object = { \
        .size = sizeof(PyGenObject), \
        .gi_name = offsetof(PyGenObject, gi_name), \
        .gi_iframe = offsetof(PyGenObject, gi_iframe), \
        .gi_frame_state = offsetof(PyGenObject, gi_frame_state), \
        .gi_delegation = offsetof(PyGenObject, gi_delegation), \
    }, \
    .gen_delegation = { \
        .size = sizeof(_PyGenDelegation), \
        .root = offsetof(_PyGenDelegation, root), \
        .leaf = offsetof(_PyGenDelegation, leaf), \
        .links = offsetof(_PyGenDelegation, links), \
        .external_frame = offsetof(_PyGenDelegation, external_frame), \
        .external_exc = offsetof(_PyGenDelegation, external_exc), \
        .instrumentation_version = offsetof(_PyGenDelegation, instrumentation_version), \
        .evaluator_version = offsetof(_PyGenDelegation, evaluator_version), \
        .sequence = offsetof(_PyGenDelegation, sequence), \
        .count = offsetof(_PyGenDelegation, count), \
        .capacity = offsetof(_PyGenDelegation, capacity), \
        .recursion_debt = offsetof(_PyGenDelegation, recursion_debt), \
        .state = offsetof(_PyGenDelegation, state), \
        .flags = offsetof(_PyGenDelegation, flags), \
    }, \
    .delegation_link = { \
        .size = sizeof(_PyGenDelegationLink), \
        .generator = offsetof(_PyGenDelegationLink, generator), \
        .loop = offsetof(_PyGenDelegationLink, loop), \
    }, \
    .delegation_loop = { \
        .size = sizeof(_PyIRDelegationLoop), \
        .send = offsetof(_PyIRDelegationLoop, send), \
        .yield = offsetof(_PyIRDelegationLoop, yield), \
        .resume = offsetof(_PyIRDelegationLoop, resume), \
        .backedge = offsetof(_PyIRDelegationLoop, backedge), \
        .first = offsetof(_PyIRDelegationLoop, first), \
        .count = offsetof(_PyIRDelegationLoop, count), \
        .receiver = offsetof(_PyIRDelegationLoop, receiver), \
        .transfer = offsetof(_PyIRDelegationLoop, transfer), \
        .resume_input = offsetof(_PyIRDelegationLoop, resume_input), \
        .flags = offsetof(_PyIRDelegationLoop, flags), \
    }, \
    .code_plan = { \
        .size = sizeof(_PyIRCodePlan), \
        .nsites = offsetof(_PyIRCodePlan, nsites), \
        .nphases = offsetof(_PyIRCodePlan, nphases), \
        .nranges = offsetof(_PyIRCodePlan, nranges), \
        .nloops = offsetof(_PyIRCodePlan, nloops), \
    }, \
    .delegation_constants = { \
        .max_members = _Py_GEN_DELEGATION_MAX_MEMBERS, \
        .suspended = _Py_GEN_DELEGATION_SUSPENDED, \
        .entering = _Py_GEN_DELEGATION_ENTERING, \
        .running = _Py_GEN_DELEGATION_RUNNING, \
        .null_control = _PyIR_DELEGATION_NULL_CONTROL, \
        .phase_size = sizeof(_PyIRPhaseSite), \
        .range_size = sizeof(_PyIRPhaseRange), \
    }, \
    .llist_node = { \
        .next = offsetof(struct llist_node, next), \
        .prev = offsetof(struct llist_node, prev), \
    }, \
    .debugger_support = { \
        .eval_breaker = offsetof(PyThreadState, eval_breaker), \
        .remote_debugger_support = offsetof(PyThreadState, remote_debugger_support),  \
        .remote_debugging_enabled = offsetof(PyInterpreterState, config.remote_debug),  \
        .debugger_pending_call = offsetof(_PyRemoteDebuggerSupport, debugger_pending_call),  \
        .debugger_script_path = offsetof(_PyRemoteDebuggerSupport, debugger_script_path),  \
        .debugger_script_path_size = _Py_MAX_SCRIPT_PATH_SIZE, \
    }, \
    .pyvalue = { \
        .size = sizeof(PyValue), \
        .null_bits = PyValue_NULL_BITS, \
        .tag_bits = Py_TAG_BITS, \
        .ptr_limit = Py_PTR_LIMIT, \
        .index_base = Py_INDEX_BASE, \
        .double_offset = Py_DOUBLE_OFFSET, \
        .int_base = Py_INT_BASE, \
        .int_shift = Py_INT_SHIFT, \
    }, \
    .stack_chunk = { \
        .size = sizeof(_PyStackChunk), \
        .previous = offsetof(_PyStackChunk, previous), \
        .chunk_size = offsetof(_PyStackChunk, size), \
        .data = offsetof(_PyStackChunk, data), \
    }, \
}


#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_DEBUG_OFFSETS_H */
